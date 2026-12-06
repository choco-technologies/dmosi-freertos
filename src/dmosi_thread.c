#ifdef __linux__
#define _GNU_SOURCE
#endif
#include <stdlib.h>
#include <stdbool.h>
#include <errno.h>
#include <stdint.h>
#include <limits.h>
#if defined(__unix__) || defined(__APPLE__)
#include <unistd.h>
#endif
#include "dmosi.h"
#include "dmod.h"
#include "FreeRTOS.h"
#if defined(__XTENSA__)
#include "xtensa_context.h"
#endif
#include "task.h"
#include "queue.h"
#include "dmosi_freertos_internal.h"
#include "dmosi_freertos_smp.h"
#if DMOD_USE_PTHREAD && defined(__linux__)
#include <pthread.h>
#endif

/**
 * @brief Task-local storage index for storing dmosi_thread structure
 * 
 * This index is used to store and retrieve the dmosi_thread structure
 * associated with each FreeRTOS task.
 */
#define DMOD_THREAD_TLS_INDEX    0

/**
 * @brief Sentinel TLS value marking "wrapper creation in progress" for the current task
 *
 * thread_new() allocates the dmosi_thread struct via pvPortMalloc(), which itself
 * calls dmosi_thread_get_module_name(NULL) -> dmosi_thread_current() to tag the
 * allocation. For a task whose TLS slot is still NULL (i.e. this very call is the
 * one populating it for the first time), that re-entrant call would otherwise see
 * TLS == NULL again and call thread_new() a second time, recursing forever until
 * the stack overflows. Storing this sentinel before calling thread_new() lets the
 * re-entrant call detect "already being created" and return NULL instead.
 */
#define DMOSI_THREAD_TLS_BOOTSTRAPPING    ((struct dmosi_thread*)1)

/**
 * @brief Stack size of the fault supervisor thread, in bytes
 *
 * The supervisor terminates a process on behalf of a thread that faulted or
 * overflowed its stack: it prints the report through the process's standard
 * output (file system, terminal and driver underneath), runs the exit
 * callbacks of the process and its threads and unloads its module.
 *
 * The size is what that takes, not a margin: measured on an ESP32-S3 (faulttest: an
 * invalid access, an illegal instruction, two stack overflows) the deepest use is
 * 1360 bytes. A module whose termination needs more should use less stack first
 * (what its deinit does, the callbacks it registered); only when that cannot be done
 * is this to be raised, with the module and the measured use in this comment.
 * An architecture whose frames are larger overrides it in its FreeRTOSConfigArch.h.
 */
#ifndef DMOSI_FAULT_SUPERVISOR_STACK_SIZE
#define DMOSI_FAULT_SUPERVISOR_STACK_SIZE    4096
#endif

/**
 * @brief Number of stack overflows that can wait for the fault supervisor at once
 */
#define DMOSI_FAULT_SUPERVISOR_QUEUE_LENGTH    4

/**
 * @brief Fallback process used during system initialization
 *
 * Set by dmosi_thread_set_init_process() before the first call to
 * dmosi_thread_current(), so that the lazy-init path in _thread_current
 * does not need to call dmosi_process_current() and trigger infinite
 * recursion while the scheduler has not yet associated any process with
 * the running task.
 *
 * @note This variable is only written from dmosi_freertos _init/_deinit,
 * which must be called before the FreeRTOS scheduler is started (i.e., in
 * a single-threaded context). No synchronization is therefore required.
 */
static dmosi_process_t g_init_process = NULL;

/**
 * @brief Node for a single registered thread exit callback
 *
 * Stored as a singly-linked list on struct dmosi_thread. The node pointer
 * itself is handed out as the opaque dmosi_thread_exit_callback_handle_t.
 */
struct dmosi_thread_exit_callback {
    dmosi_thread_exit_callback_t callback;     /**< Callback to invoke on thread exit */
    void* arg;                                 /**< User-provided argument for the callback */
    struct dmosi_thread_exit_callback* next;   /**< Next registration, or NULL */
};

/**
 * @brief Internal structure to wrap FreeRTOS task handle
 *
 * This structure wraps the FreeRTOS TaskHandle_t and stores thread-related
 * information needed for thread management operations.
 */
struct dmosi_thread {
    TaskHandle_t handle;              /**< FreeRTOS task handle */
    dmosi_thread_entry_t entry;       /**< Thread entry function */
    void* arg;                        /**< Argument passed to thread entry */
    bool completed;                   /**< Whether thread has completed execution */
    bool joined;                      /**< Whether thread has been joined */
    TaskHandle_t joiner;              /**< Handle of task waiting to join */
    dmosi_process_t process;          /**< Process that the thread belongs to */
    size_t stack_size;                /**< Total stack size in bytes (0 if unknown) */
    void* stack_base;                 /**< Lowest address of the stack (NULL if unknown) */
    void* stack_top;                  /**< Initial stack pointer: the stack is empty there (NULL if unknown) */
    int error_number;                 /**< errno of the thread (see dmosi_thread_get_errno_ptr) */
    bool faulted;                     /**< Whether the thread has faulted and is being terminated */
    dmosi_fault_t fault;              /**< The fault, valid when faulted is set */
    struct dmosi_thread_exit_callback* exit_callbacks; /**< Registered exit callbacks (singly-linked) */
};

/**
 * @brief Helper function to create and initialize a new thread structure
 * 
 * Allocates memory for the thread structure and initializes it.
 * 
 * @param handle FreeRTOS task handle
 * @param entry Thread entry function (can be NULL)
 * @param arg Thread argument (can be NULL)
 * @param process Process to associate the thread with (can be NULL)
 * @return Pointer to initialized thread structure, NULL on allocation failure
 */
static struct dmosi_thread* thread_new(TaskHandle_t handle, 
                                       dmosi_thread_entry_t entry, 
                                       void* arg, 
                                       dmosi_process_t process,
                                       size_t stack_size)
{
    struct dmosi_thread* thread = (struct dmosi_thread*)pvPortMalloc(sizeof(*thread));
    if (thread == NULL) {
        return NULL;
    }
    
    thread->handle = handle;
    thread->entry = entry;
    thread->arg = arg;
    thread->completed = (entry == NULL);  // Mark as completed if no entry (e.g., main thread)
    thread->joined = false;
    thread->joiner = NULL;
    thread->process = process;
    thread->stack_size = stack_size;
    thread->stack_base = NULL;
    thread->stack_top = NULL;
    thread->error_number = 0;
    thread->faulted = false;
    thread->exit_callbacks = NULL;

    return thread;
}

#if defined(__XTENSA__)
/* The port of Xtensa keeps the state of the coprocessors and the thread local variables of a task at the very top of its
 * stack (pxPortInitialiseStack): a thread that starts afresh must not use that, or the next context switch saves its
 * registers over its frames. The linker symbols are the ones the port sizes the thread local area with. */
extern int _thread_local_start, _thread_local_end;

static uintptr_t arch_initial_stack_pointer(uintptr_t top)
{
    const uintptr_t thread_local_size = ((uintptr_t)&_thread_local_end - (uintptr_t)&_thread_local_start + 0xf) & ~(uintptr_t)0xf;

    return ((top - XT_CP_SIZE - thread_local_size - XT_STK_FRMSZ) & ~(uintptr_t)0xf) + XT_STK_FRMSZ;
}
#else
/* Everywhere else the first frame of a task is below the top of the stack, and the thread that starts afresh reuses it */
static uintptr_t arch_initial_stack_pointer(uintptr_t top)
{
    return top;
}
#endif

/**
 * @brief Record where the stack of a thread starts and ends
 *
 * The top is computed the way the kernel computes the initial stack pointer
 * of a new task (prvInitialiseNewTask): the last element of the buffer,
 * aligned down as the port requires.
 *
 * @param thread Thread the stack belongs to
 * @param stack_base Buffer the kernel allocated for the stack
 * @param stack_depth Size of the buffer, in StackType_t units
 */
static void thread_set_stack_bounds(struct dmosi_thread* thread, StackType_t* stack_base, UBaseType_t stack_depth)
{
    if (stack_base == NULL || stack_depth == 0) {
        return;
    }

    uintptr_t top = (uintptr_t)&stack_base[stack_depth - 1];
    top &= ~(uintptr_t)portBYTE_ALIGNMENT_MASK;
    thread->stack_base = stack_base;
    thread->stack_top = (void*)arch_initial_stack_pointer(top);
}

/**
 * @brief Stop the memory of a thread that is ending from being owned by its module
 *
 * The stack and the control block of a thread are tagged with the name of its module (see
 * dmosi_thread_create()), so that the module is charged for them. Unloading the module frees
 * everything under its tag - and the exit callbacks of a thread, which is where the end of
 * its process unloads the module, run on that very stack, before the kernel frees it.
 * The kernel is the one to free them, so they go back to the system first.
 *
 * @param thread Thread that is ending
 * @param handle Its task (not yet deleted)
 */
static void thread_release_memory_tags(struct dmosi_thread* thread, TaskHandle_t handle)
{
    if (thread->stack_base != NULL) {
        Dmod_RetagEx(thread->stack_base, DMOSI_SYSTEM_MODULE_NAME);
    }
    if (handle != NULL) {
        Dmod_RetagEx(handle, DMOSI_SYSTEM_MODULE_NAME);
    }
}

/**
 * @brief Detach and invoke all exit callbacks registered on a thread
 *
 * Atomically detaches the callback list from the thread (so concurrent
 * dmosi_thread_register_exit_callback / dmosi_thread_unregister_exit_callback
 * calls no longer see it), then invokes and frees each node outside the
 * critical section so user callback code never runs with interrupts disabled.
 *
 * Safe to call more than once for the same thread: once detached the list is
 * empty, so a repeated call is a no-op.
 *
 * @param thread Thread that is terminating
 */
static void thread_invoke_exit_callbacks(struct dmosi_thread* thread)
{
    taskENTER_CRITICAL();
    struct dmosi_thread_exit_callback* node = thread->exit_callbacks;
    thread->exit_callbacks = NULL;
    taskEXIT_CRITICAL();

    while (node != NULL) {
        struct dmosi_thread_exit_callback* next = node->next;
        node->callback((dmosi_thread_t)thread, node->arg);
        Dmod_Free(node);
        node = next;
    }
}

/**
 * @brief Wrapper function for FreeRTOS task entry
 * 
 * This function wraps the user's thread entry function to match
 * FreeRTOS task signature and handle cleanup.
 * 
 * @param pvParameters Pointer to dmosi_thread structure
 */
static void thread_wrapper(void* pvParameters)
{
    struct dmosi_thread* thread = (struct dmosi_thread*)pvParameters;
    TaskHandle_t joiner_to_notify = NULL;

    // Wait until dmosi_thread_create() is done with the thread. A task of a
    // higher priority than its creator runs inside xTaskCreate(); one that
    // ended there - a module run detached ends with Dmod_Exit(), which kills
    // its thread and clears thread->handle - would make the creator see a
    // failed creation, free the thread and report NULL, and its caller would
    // then free what the thread had already freed (the spawn arguments).
    (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

    // Store the thread structure in task-local storage so it can be
    // retrieved by dmosi_thread_current()
    if (thread != NULL) {
        vTaskSetThreadLocalStoragePointer(NULL, DMOD_THREAD_TLS_INDEX, thread);
    }
    
    if (thread != NULL && thread->entry != NULL) {
        thread->entry(thread->arg);
    }

    // Invoke registered exit callbacks before marking the thread as completed,
    // so a joiner that wakes up on completion never observes callbacks as
    // still pending.
    if (thread != NULL) {
        thread_release_memory_tags(thread, xTaskGetCurrentTaskHandle());
        thread_invoke_exit_callbacks(thread);
    }

    // Mark thread as completed and get joiner handle atomically
    if (thread != NULL) {
        taskENTER_CRITICAL();
        thread->completed = true;
        joiner_to_notify = thread->joiner;
        taskEXIT_CRITICAL();
        
        // Clear TLS before self-deletion so thread_enumerate won't return
        // a stale handle for this completed thread.
        vTaskSetThreadLocalStoragePointer(NULL, DMOD_THREAD_TLS_INDEX, NULL);
        
        // Notify any task waiting to join (outside critical section)
        if (joiner_to_notify != NULL) {
            xTaskNotifyGive(joiner_to_notify);
        }
    }
    
    // Task will self-delete here
    // Note: After this point, the task handle becomes invalid but the
    // thread structure remains valid until destroyed
    vTaskDelete(NULL);
}

//==============================================================================
//                              THREAD API Implementation
//==============================================================================

/**
 * @brief Create a thread
 * 
 * Creates a new thread (FreeRTOS task) with the specified entry function,
 * argument, priority, and stack size.
 * 
 * @param entry Entry function for the thread
 * @param arg Argument to pass to the entry function
 * @param priority Thread priority
 * @param stack_size Stack size for the thread in bytes
 * @param name Name of the thread (cannot be NULL)
 * @param process Process to associate the thread with (NULL = current process)
 * @return dmosi_thread_t Created thread handle, NULL on failure
 */
static dmosi_thread_t thread_create_on_cores(dmosi_thread_entry_t entry, void* arg, int priority, size_t stack_size, const char* name, dmosi_process_t process, uint32_t core_mask);

DMOD_INPUT_API_DECLARATION( dmosi, 1.0, dmosi_thread_t, _thread_create, (dmosi_thread_entry_t entry, void* arg, int priority, size_t stack_size, const char* name, dmosi_process_t process) )
{
    return thread_create_on_cores(entry, arg, priority, stack_size, name, process, DMOSI_FREERTOS_CORES_DEFAULT);
}

/** The implementation of dmosi_thread_create() with the cores the thread may run on (SMP kernels; see dmosi_freertos_smp.h) */
static dmosi_thread_t thread_create_on_cores(dmosi_thread_entry_t entry, void* arg, int priority, size_t stack_size, const char* name, dmosi_process_t process, uint32_t core_mask)
{
    if (entry == NULL || stack_size == 0 || name == NULL) {
        return NULL;
    }

    // If no process provided, use the current process
    if (process == NULL) {
        process = dmosi_process_current();
    }

    struct dmosi_thread* thread = thread_new(NULL, entry, arg, process, stack_size);
    if (thread == NULL) {
        return NULL;
    }

#ifdef DMOSI_STACK_GUARD_RESERVE
    // The guard of the architecture lives in the stack buffer (see dmosi_stack_guard_select())
    stack_size += DMOSI_STACK_GUARD_RESERVE;
    thread->stack_size = stack_size;
#endif

    // FreeRTOS stack size is in words, not bytes
    // Convert bytes to words (rounding up to ensure sufficient stack)
    UBaseType_t stack_words = (stack_size + sizeof(StackType_t) - 1) / sizeof(StackType_t);
    
#if ( configNUMBER_OF_CORES > 1 ) && ( configUSE_CORE_AFFINITY == 1 )
    if (core_mask == DMOSI_FREERTOS_CORES_CURRENT) {
        core_mask = (uint32_t)1U << portGET_CORE_ID();
    }
    core_mask &= (((uint32_t)1U << configNUMBER_OF_CORES) - 1U);
    BaseType_t result;
    if (core_mask != 0U) {
        result = xTaskCreateAffinitySet(thread_wrapper, name, stack_words, thread, priority, (UBaseType_t)core_mask, &thread->handle);
    } else {
        result = xTaskCreate(thread_wrapper, name, stack_words, thread, priority, &thread->handle);
    }
#else
    (void)core_mask;
    BaseType_t result = xTaskCreate(
        thread_wrapper,
        name,
        stack_words,
        thread,
        priority,
        &thread->handle
    );
#endif

    if (result != pdPASS || thread->handle == NULL) {
        vPortFree(thread);
        return NULL;
    }
    TaskHandle_t handle = thread->handle;

    // Register the TLS association immediately, from the creating task, instead of
    // relying solely on the new task to self-register the first time it runs (see
    // thread_wrapper). thread_enumerate() (and so dmosi_process_find_by_id(),
    // dmosi_thread_get_by_process(), etc.) discovers threads/processes purely by
    // scanning FreeRTOS's task list for a non-NULL TLS slot - without this, a
    // caller that looks up the newly created thread/process before the scheduler
    // has given the new task any timeslice would not find it, even though
    // xTaskCreate() already succeeded and the task is fully valid.
    vTaskSetThreadLocalStoragePointer(thread->handle, DMOD_THREAD_TLS_INDEX, thread);

    // The stack buffer was allocated by xTaskCreate() via pvPortMalloc() a few lines up,
    // at a point where this thread had no TLS entry yet - pvPortMalloc() attributes
    // memory to dmosi_thread_get_module_name(NULL) (the *calling* thread's module, found
    // via dmosi_thread_current()), which for brand-new threads either resolves to the
    // parent's own name (wrong owner) or NULL (untagged) depending on timing. Now that
    // thread->process is set, retag the stack directly under its own module name instead
    // of leaving it stuck under someone else's name or none at all.
    TaskStatus_t taskStatus;
    vTaskGetInfo(thread->handle, &taskStatus, pdFALSE, eInvalid);
    thread_set_stack_bounds(thread, taskStatus.pxStackBase, stack_words);

    const char* stackModuleName = dmosi_thread_get_module_name((dmosi_thread_t)thread);
    if (stackModuleName != NULL) {
        if (taskStatus.pxStackBase != NULL) {
            Dmod_RetagEx(taskStatus.pxStackBase, stackModuleName);
        }

        // TaskHandle_t *is* the TCB pointer in this (dynamic allocation) configuration -
        // it was also allocated via pvPortMalloc() before TLS was set, same as the stack.
        Dmod_RetagEx(thread->handle, stackModuleName);
    }

    // Let it run (thread_wrapper waits for this) - unless it was killed meanwhile
    taskENTER_CRITICAL();
    if (thread->handle == handle) {
        xTaskNotifyGive(handle);
    }
    taskEXIT_CRITICAL();

    return (dmosi_thread_t)thread;
}

dmosi_thread_t dmosi_freertos_thread_create_on_cores(dmosi_thread_entry_t entry, void* arg, int priority, size_t stack_size, const char* name, dmosi_process_t process, uint32_t core_mask)
{
    return thread_create_on_cores(entry, arg, priority, stack_size, name, process, core_mask);
}

int dmosi_freertos_thread_set_cores(dmosi_thread_t thread, uint32_t core_mask)
{
#if ( configNUMBER_OF_CORES > 1 ) && ( configUSE_CORE_AFFINITY == 1 )
    TaskHandle_t handle = (thread == NULL) ? xTaskGetCurrentTaskHandle() : ((struct dmosi_thread*)thread)->handle;
    if (handle == NULL) {
        return -EINVAL;
    }
    if (core_mask == DMOSI_FREERTOS_CORES_CURRENT) {
        core_mask = (uint32_t)1U << portGET_CORE_ID();
    }
    core_mask &= (((uint32_t)1U << configNUMBER_OF_CORES) - 1U);
    if (core_mask == 0U) {
        core_mask = (((uint32_t)1U << configNUMBER_OF_CORES) - 1U);     /* "any": all the cores */
    }
    vTaskCoreAffinitySet(handle, (UBaseType_t)core_mask);
    return 0;
#else
    (void)thread; (void)core_mask;
    return 0;
#endif
}

uint32_t dmosi_freertos_thread_get_cores(dmosi_thread_t thread)
{
#if ( configNUMBER_OF_CORES > 1 ) && ( configUSE_CORE_AFFINITY == 1 )
    TaskHandle_t handle = (thread == NULL) ? xTaskGetCurrentTaskHandle() : ((struct dmosi_thread*)thread)->handle;
    return (handle == NULL) ? 0U : (uint32_t)vTaskCoreAffinityGet(handle);
#else
    (void)thread;
    return 1U;
#endif
}

/**
 * @brief Destroy a thread
 * 
 * Destroys a thread and frees associated resources.
 * 
 * This function clears the task-local storage pointer before freeing the
 * structure to ensure no dangling pointers remain.
 * 
 * If the thread is still running and is not the current thread, it will be
 * forcefully deleted.
 * 
 * @param thread Thread handle to destroy
 */
DMOD_INPUT_API_DECLARATION( dmosi, 1.0, void, _thread_destroy, (dmosi_thread_t thread) )
{
    if (thread == NULL) {
        return;
    }

    TaskHandle_t current = xTaskGetCurrentTaskHandle();
    
    // Only access TLS if the task has not completed (self-deleted).
    // After vTaskDelete(NULL) in thread_wrapper, the TCB may have been
    // freed by the idle task, making TLS access unsafe.
    if (thread->handle != NULL && !thread->completed) {
        // Check if the task-local storage still points to this structure
        void* stored = pvTaskGetThreadLocalStoragePointer(thread->handle, DMOD_THREAD_TLS_INDEX);
        if (stored == thread) {
            vTaskSetThreadLocalStoragePointer(thread->handle, DMOD_THREAD_TLS_INDEX, NULL);
        }
    }
    
    // Only delete the task if:
    // 1. It hasn't completed yet (completed is false)
    // 2. It's not the current thread (to avoid self-deletion)
    if (!thread->completed && thread->handle != NULL && thread->handle != current) {
        vTaskDelete(thread->handle);
    }

    // If the task never ran thread_wrapper's own completion path (e.g. it was
    // force-deleted above, or was still incomplete for another reason),
    // invoke any exit callbacks now, since destroying it is effectively the
    // thread's termination point. A no-op if thread_wrapper already ran them.
    thread_invoke_exit_callbacks(thread);

    vPortFree(thread);
}

/**
 * @brief Join a thread (wait for it to finish)
 * 
 * Waits for the specified thread to complete execution.
 * Uses FreeRTOS task notifications to be notified when the thread completes.
 * 
 * @param thread Thread handle to join
 * @return int 0 on success, negative error code on failure
 */
DMOD_INPUT_API_DECLARATION( dmosi, 1.0, int, _thread_join, (dmosi_thread_t thread) )
{
    if (thread == NULL) {
        return -EINVAL;
    }

    bool already_completed = false;
    
    // Check if already joined or set joiner atomically
    taskENTER_CRITICAL();
    
    if (thread->joined) {
        taskEXIT_CRITICAL();
        return -EINVAL;  // Already joined
    }
    
    if (thread->joiner != NULL) {
        taskEXIT_CRITICAL();
        return -EBUSY;  // Another task is already joining
    }
    
    // Check if thread already completed
    already_completed = thread->completed;
    
    if (!already_completed) {
        // Set the joiner to the current task
        thread->joiner = xTaskGetCurrentTaskHandle();
    }
    
    taskEXIT_CRITICAL();
    
    // If thread hasn't completed yet, wait for notification
    if (!already_completed) {
        // Wait for notification from the thread when it completes
        // Use portMAX_DELAY for infinite wait
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        
        // Double-check that the thread has actually completed
        // This guards against spurious notifications
        taskENTER_CRITICAL();
        while (!thread->completed) {
            taskEXIT_CRITICAL();
            // If not completed, wait again
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            taskENTER_CRITICAL();
        }
        taskEXIT_CRITICAL();
    }

    // Thread has completed, mark as joined
    taskENTER_CRITICAL();
    thread->joined = true;
    taskEXIT_CRITICAL();
    
    return 0;
}

/**
 * @brief Get current thread
 * 
 * Returns a handle to the currently executing thread.
 * 
 * This implementation uses FreeRTOS task-local storage to maintain a single
 * thread structure per task. The first time this is called for a task,
 * it allocates and stores the structure. Subsequent calls return the same
 * structure.
 * 
 * For tasks created with dmosi_thread_create, the structure is already stored
 * during creation. For other tasks (e.g., the main task or tasks created
 * directly with FreeRTOS), a structure is allocated on first call.
 * 
 * The returned handle should be passed to dmosi_thread_destroy() to free
 * the allocated structure when it's no longer needed.
 * 
 * @return dmosi_thread_t Current thread handle, or NULL if allocation fails
 */
DMOD_INPUT_API_DECLARATION( dmosi, 1.0, dmosi_thread_t, _thread_current, (void) )
{
    TaskHandle_t current_handle = xTaskGetCurrentTaskHandle();
    
    if (current_handle == NULL) {
        return NULL;
    }
    
    // Try to retrieve existing thread structure from task-local storage
    struct dmosi_thread* thread = (struct dmosi_thread*)pvTaskGetThreadLocalStoragePointer(
        current_handle, 
        DMOD_THREAD_TLS_INDEX
    );
    
    // Re-entered for this same task while its wrapper is still being created
    // (see DMOSI_THREAD_TLS_BOOTSTRAPPING) - break the recursion here instead
    // of calling thread_new() again.
    if (thread == DMOSI_THREAD_TLS_BOOTSTRAPPING) {
        return NULL;
    }

    // If no structure exists, allocate and store one
    if (thread == NULL) {
        vTaskSetThreadLocalStoragePointer(current_handle, DMOD_THREAD_TLS_INDEX, DMOSI_THREAD_TLS_BOOTSTRAPPING);

        // Use g_init_process as a fallback during system initialization to break
        // the circular dependency: _thread_current -> _process_current -> _thread_current.
        // Once init is complete, g_init_process is cleared and subsequent tasks
        // created via dmosi_thread_create already have TLS populated.
        dmosi_process_t process = (g_init_process != NULL) ? g_init_process : dmosi_process_current();
        thread = thread_new(current_handle, NULL, NULL, process, 0 /* stack_size unknown for externally created tasks */);
        if (thread == NULL) {
            vTaskSetThreadLocalStoragePointer(current_handle, DMOD_THREAD_TLS_INDEX, NULL);
            return NULL;
        }

        // Store in task-local storage for future calls
        vTaskSetThreadLocalStoragePointer(current_handle, DMOD_THREAD_TLS_INDEX, thread);
    }

    return (dmosi_thread_t)thread;
}

/**
 * @brief Sleep for a specified time in milliseconds
 * 
 * Suspends the current thread for the specified number of milliseconds.
 * 
 * @param ms Time to sleep in milliseconds
 */
DMOD_INPUT_API_DECLARATION( dmosi, 1.0, void, _thread_sleep, (uint32_t ms) )
{
    TickType_t ticks = pdMS_TO_TICKS(ms);
    
    // Ensure we delay at least 1 tick if ms > 0
    // vTaskDelay(0) just yields to equal priority tasks without blocking
    if (ms > 0 && ticks == 0) {
        ticks = 1;
    }
    
    vTaskDelay(ticks);
}

/**
 * @brief Get thread name
 * 
 * Returns the name of the specified thread, or the current thread if NULL.
 * 
 * @param thread Thread handle (if NULL, returns name of current thread)
 * @return const char* Thread name, NULL on failure
 */
/** errno of whatever is not a thread of the system (see dmosi_thread_get_errno_ptr) */
static int g_shared_error_number = 0;

DMOD_INPUT_API_DECLARATION( dmosi, 1.0, int*, _thread_get_errno_ptr, (dmosi_thread_t thread) )
{
    if (thread == NULL) {
        thread = dmosi_thread_current();
        if (thread == NULL) {
            return &g_shared_error_number;
        }
    }

    return &thread->error_number;
}

DMOD_INPUT_API_DECLARATION( dmosi, 1.0, const char*, _thread_get_name, (dmosi_thread_t thread) )
{
    // If thread is NULL, get current thread
    if (thread == NULL) {
        thread = dmosi_thread_current();
        if (thread == NULL) {
            return NULL;
        }
    }
    
    // Get name from FreeRTOS (FreeRTOS stores the name)
    return pcTaskGetName(thread->handle);
}

/**
 * @brief Get thread module name
 * 
 * Returns the module name associated with the thread by retrieving it from
 * the thread's associated process.
 * 
 * @param thread Thread handle (if NULL, returns module name of current thread)
 * @return const char* Module name of the process that owns the thread, NULL on failure
 */
DMOD_INPUT_API_DECLARATION( dmosi, 1.0, const char*, _thread_get_module_name, (dmosi_thread_t thread) )
{
    // If thread is NULL, get current thread
    if (thread == NULL) {
        thread = dmosi_thread_current();
        if (thread == NULL) {
            return NULL;
        }
    }
    
    if (thread->process == NULL) {
        return NULL;
    }
    
    return dmosi_process_get_module_name(thread->process);
}

/**
 * @brief Get thread priority
 * 
 * Returns the priority of the specified thread, or the current thread if NULL.
 * 
 * @param thread Thread handle (if NULL, returns priority of current thread)
 * @return int Thread priority, or 0 on failure
 */
DMOD_INPUT_API_DECLARATION( dmosi, 1.0, int, _thread_get_priority, (dmosi_thread_t thread) )
{
    // If thread is NULL, get current thread
    if (thread == NULL) {
        thread = dmosi_thread_current();
        if (thread == NULL) {
            return 0;
        }
    }

    return (int)uxTaskPriorityGet(thread->handle);
}

/**
 * @brief Get thread's associated process
 * 
 * Returns the process handle that the specified thread belongs to, or the
 * current thread's process if NULL.
 * 
 * @param thread Thread handle (if NULL, returns process of current thread)
 * @return dmosi_process_t Process handle that the thread belongs to, NULL on failure
 */
DMOD_INPUT_API_DECLARATION( dmosi, 1.0, dmosi_process_t, _thread_get_process, (dmosi_thread_t thread) )
{
    // If thread is NULL, get current thread
    if (thread == NULL) {
        thread = dmosi_thread_current();
        if (thread == NULL) {
            return NULL;
        }
    }

    return thread->process;
}

/**
 * @brief Kill a thread
 *
 * Forcefully terminates a thread and marks it as completed.
 *
 * @param thread Thread handle to kill
 * @param status Exit status (not observable by other threads)
 * @return int 0 on success, negative error code on failure
 */
DMOD_INPUT_API_DECLARATION( dmosi, 1.0, int, _thread_kill, (dmosi_thread_t thread, int status) )
{
    if (thread == NULL) {
        return -EINVAL;
    }

    (void)status;

    TaskHandle_t current = xTaskGetCurrentTaskHandle();

    /* Hide the task from enumeration before callbacks can wake a process
     * reaper. Keep TLS associated while callbacks run so SAL allocation and
     * logging cannot implicitly register another descriptor for this task. */
    taskENTER_CRITICAL();
    if (thread->handle == NULL || (thread->completed && thread->entry != NULL)) {
        taskEXIT_CRITICAL();
        return 0;
    }
    TaskHandle_t handle = thread->handle;
    thread->handle = NULL;
    taskEXIT_CRITICAL();

    if (handle != current) vTaskSuspend(handle);
    thread_release_memory_tags(thread, handle);
    thread_invoke_exit_callbacks(thread);
    taskENTER_CRITICAL();
    thread->completed = true;
    TaskHandle_t joiner_to_notify = thread->joiner;
    vTaskSetThreadLocalStoragePointer(handle, DMOD_THREAD_TLS_INDEX, NULL);
    taskEXIT_CRITICAL();
    if (joiner_to_notify != NULL) xTaskNotifyGive(joiner_to_notify);
    /* TCB remains owned by FreeRTOS, including delayed idle cleanup after
     * self-deletion. A repeated kill never accesses the old handle again. */
    vTaskDelete(handle == current ? NULL : handle);

    return 0;
}

//==============================================================================
//                              FAULT API Implementation
//==============================================================================

/**
 * @brief Get the dmosi thread a task is registered as, if any
 *
 * Reads the task's TLS slot only, so it is safe in interrupt context.
 *
 * @param task Task handle
 * @return Thread structure of the task, NULL if it has none
 */
static struct dmosi_thread* thread_of_task(TaskHandle_t task)
{
    if (task == NULL) {
        return NULL;
    }

    struct dmosi_thread* thread = (struct dmosi_thread*)pvTaskGetThreadLocalStoragePointer(task, DMOD_THREAD_TLS_INDEX);
    return (thread == DMOSI_THREAD_TLS_BOOTSTRAPPING) ? NULL : thread;
}

/**
 * @brief Decide whether a fault of a thread can be contained, and record it if so
 *
 * Runs with the thread unable to make progress (in the exception that
 * interrupted it, or in the context switch that takes it off the CPU), so
 * nothing here may block or allocate.
 *
 * @param thread Thread that faulted (may be NULL)
 * @param fault Description of the fault
 * @return bool true if the thread is now marked as faulted and its process
 *         can be terminated on its own, false if the fault is fatal
 */
static bool thread_fault_begin(struct dmosi_thread* thread, const dmosi_fault_t* fault)
{
    // Not a thread dmosi created (the idle or timer task, a task of a driver),
    // or one that is already being killed
    if (thread == NULL || thread->entry == NULL || thread->handle == NULL || thread->stack_top == NULL) {
        return false;
    }

    // A second fault while the first one is handled: the handling itself is broken
    if (thread->faulted) {
        return false;
    }

    if (thread->process == NULL || dmosi_freertos_is_system_process(thread->process)) {
        return false;
    }

    thread->faulted = true;
    thread->fault = *fault;
    thread->fault.thread = (dmosi_thread_t)thread;

    // Whatever the CPU reported, a stack pointer below the stack is the cause, not the symptom
    if (fault->sp != 0 && fault->sp <= (uintptr_t)thread->stack_base) {
        thread->fault.type = DMOSI_FAULT_STACK_OVERFLOW;
    }

    return true;
}

/**
 * @brief Queue of threads that faulted, waiting for the fault supervisor
 *
 * Holds struct dmosi_thread pointers. Created by dmosi_thread_fault_supervisor_start().
 */
static QueueHandle_t g_overflowed_threads = NULL;

/**
 * @brief Where a thread continues after a fault raised by the CPU
 *
 * Runs in the faulting thread itself, on its own stack rewound to the top:
 * the frames of the code that faulted are gone. The stack is the one of the
 * application, sized for what it does: reporting the fault and taking the
 * process down (printing through the terminal and the driver underneath,
 * the exit callbacks, unloading the module) is the system's work and needs
 * more than a thread is given, so it is not done here. The thread only hands
 * itself over to the fault supervisor, which does it on a stack of its own,
 * and waits there to be terminated with the rest of its process.
 *
 * @param arg The faulting thread (struct dmosi_thread)
 */
static void thread_fault_entry(void* arg)
{
    struct dmosi_thread* thread = (struct dmosi_thread*)arg;

    while (xQueueSend(g_overflowed_threads, &thread, portMAX_DELAY) != pdTRUE) {
    }

    // The supervisor terminates this thread; nothing it could still do is wanted
    for (;;) {
        vTaskSuspend(NULL);
    }
}

/**
 * @brief Report that the thread interrupted by the current exception has faulted
 *
 * See dmosi_thread_fault() in dmosi.h. The scheduler state check also covers
 * a thread that faulted with the scheduler suspended: kernel structures may
 * then be half-updated, and the thread cannot be taken away from them.
 *
 * @param fault Description of the fault
 * @param recovery Filled in when the fault is contained
 * @return bool true if the fault is contained, false if it is fatal
 */
DMOD_INPUT_API_DECLARATION( dmosi, 1.0, bool, _thread_fault, (const dmosi_fault_t* fault, dmosi_fault_recovery_t* recovery) )
{
    if (fault == NULL || recovery == NULL) {
        return false;
    }

    if (xTaskGetSchedulerState() != taskSCHEDULER_RUNNING) {
        return false;
    }

    // Nobody to take the process down: the thread cannot do it with the stack it has
    if (g_overflowed_threads == NULL) {
        return false;
    }

    struct dmosi_thread* thread = thread_of_task(xTaskGetCurrentTaskHandle());
    if (!thread_fault_begin(thread, fault)) {
        return false;
    }

    recovery->entry = thread_fault_entry;
    recovery->arg = thread;
    recovery->stack_top = thread->stack_top;
    return true;
}

/**
 * @brief The fault supervisor thread, NULL when it is not running
 */
static dmosi_thread_t g_fault_supervisor = NULL;

/**
 * @brief The process the fault supervisor runs in (kept to start its replacement in the same one)
 */
static dmosi_process_t g_fault_supervisor_process = NULL;

/**
 * @brief What is queued for the fault supervisor to be told to hand over to a new thread (see dmosi_thread_fault_supervisor_restart())
 *
 * Only its address matters: it is not a thread.
 */
static struct dmosi_thread g_fault_supervisor_handover;

static void fault_supervisor_entry(void* arg);

/**
 * @brief Start the thread that handles faults
 *
 * @param process Process the thread belongs to
 * @param predecessor The supervisor this one takes over from (it is waited for and freed), NULL for the first one
 * @return dmosi_thread_t The thread, NULL on failure
 */
static dmosi_thread_t fault_supervisor_create(dmosi_process_t process, dmosi_thread_t predecessor)
{
    return dmosi_thread_create(fault_supervisor_entry, predecessor, configMAX_PRIORITIES - 1,
                               DMOSI_FAULT_SUPERVISOR_STACK_SIZE, "fault", process);
}

/**
 * @brief Entry of the fault supervisor thread
 *
 * Terminates the processes of the threads that faulted: the ones the CPU
 * stopped (they hand themselves over from their recovery entry) and the ones
 * the kernel caught overflowing their stack. The latter is detected inside
 * a context switch, where nothing can be printed or killed, and the thread
 * is not running, and there is no telling when it would again. Neither can
 * do it on the stack it has, so it is done here, on one made for it.
 *
 * It ends when it has handed over to a new supervisor (see
 * dmosi_thread_fault_supervisor_restart()): the queue is the same, so no fault is lost.
 *
 * @param arg The supervisor this one takes over from, NULL for the first one
 */
static void fault_supervisor_entry(void* arg)
{
    dmosi_thread_t predecessor = (dmosi_thread_t)arg;
    bool handed_over = false;

    // The one before has queued nothing for this thread: it only has to finish, and its structure is freed here
    if (predecessor != NULL) {
        (void)dmosi_thread_join(predecessor);
        dmosi_thread_destroy(predecessor);
    }

    while (!handed_over) {
        struct dmosi_thread* thread = NULL;
        if (xQueueReceive(g_overflowed_threads, &thread, portMAX_DELAY) != pdTRUE || thread == NULL) {
            continue;
        }

        if (thread == &g_fault_supervisor_handover) {
            // Every fault queued before this one has been handled. If the new thread cannot be made this one goes on.
            dmosi_thread_t next = fault_supervisor_create(g_fault_supervisor_process, g_fault_supervisor);
            if (next != NULL) {
                g_fault_supervisor = next;
                handed_over = true;
            } else {
                DMOD_LOG_ERROR("Cannot start a new fault supervisor, the old one stays\n");
            }
        } else {
            dmosi_process_fault(thread->process, &thread->fault);
        }
    }
}

bool dmosi_thread_fault_supervisor_start(dmosi_process_t process)
{
    g_overflowed_threads = xQueueCreate(DMOSI_FAULT_SUPERVISOR_QUEUE_LENGTH, sizeof(struct dmosi_thread*));
    if (g_overflowed_threads == NULL) {
        return false;
    }

    g_fault_supervisor_process = process;
    g_fault_supervisor = fault_supervisor_create(process, NULL);
    if (g_fault_supervisor == NULL) {
        vQueueDelete(g_overflowed_threads);
        g_overflowed_threads = NULL;
        return false;
    }

    return true;
}

DMOD_INPUT_API_DECLARATION( dmosi, 1.0, int, _thread_fault_supervisor_restart, (void) )
{
    if (g_overflowed_threads == NULL || g_fault_supervisor == NULL) {
        return -ENOSYS;
    }

    // The supervisor does the replacing itself, when it gets here in the queue: it is never in the middle of a fault then
    struct dmosi_thread* handover = &g_fault_supervisor_handover;
    return (xQueueSend(g_overflowed_threads, &handover, 0) == pdTRUE) ? 0 : -EBUSY;
}

void dmosi_thread_fault_supervisor_stop(void)
{
    if (g_fault_supervisor != NULL) {
        dmosi_thread_destroy(g_fault_supervisor);
        g_fault_supervisor = NULL;
    }

    if (g_overflowed_threads != NULL) {
        vQueueDelete(g_overflowed_threads);
        g_overflowed_threads = NULL;
    }
}

/**
 * @brief Handle a stack overflow the kernel detected in a task
 *
 * See dmosi_freertos_internal.h. Unlike a fault raised by the CPU, the
 * overflowing thread is not executing here - it is being switched out - so
 * it is not redirected anywhere: its process is terminated by the fault
 * supervisor, which runs before the thread gets the CPU again because it
 * has the highest priority and this very context switch can select it.
 *
 * @param task Task whose stack overflowed
 * @return bool true if the overflow is contained, false if it is fatal
 */
bool dmosi_thread_stack_overflowed(TaskHandle_t task)
{
    struct dmosi_thread* thread = thread_of_task(task);

    // The kernel checks the same damaged stack at every context switch until
    // the task is deleted: once its process is being terminated, that is not news
    if (thread != NULL && thread->faulted) {
        return true;
    }

    if (g_overflowed_threads == NULL || thread == (struct dmosi_thread*)g_fault_supervisor) {
        return false;
    }

    const dmosi_fault_t fault = { .type = DMOSI_FAULT_STACK_OVERFLOW };
    if (!thread_fault_begin(thread, &fault)) {
        return false;
    }

    // No yield request (the last argument): this already is a context switch,
    // and it has not picked the next task yet
    if (xQueueSendFromISR(g_overflowed_threads, &thread, NULL) != pdTRUE) {
        thread->faulted = false;
        return false;
    }

    return true;
}

/**
 * @brief Safety margin added to the task-array allocation to guard against
 *        tasks being created between uxTaskGetNumberOfTasks() and
 *        uxTaskGetSystemState().
 */
#define THREAD_ENUM_MARGIN    4

/**
 * @brief The most tasks the registry keeps (when there are more, the enumeration goes back to uxTaskGetSystemState()).
 */
#define TASK_REGISTRY_MAX    64

/** The handles of the tasks that exist: added by the kernel's traceTASK_CREATE, removed by traceTASK_DELETE - both are called in the
 *  critical section of the kernel, as the reads of the registry are (see thread_enumerate). The task that deletes itself is removed
 *  when it is deleted, before the idle task frees it: a handle in the registry is always the one of a task that is not deleted. */
static TaskHandle_t g_task_registry[TASK_REGISTRY_MAX];
static volatile size_t g_task_registry_count = 0;
static volatile bool g_task_registry_overflow = false;

void dmosi_task_registry_add( void* task )
{
    if( g_task_registry_count < TASK_REGISTRY_MAX ) {
        g_task_registry[g_task_registry_count++] = (TaskHandle_t)task;
    } else {
        g_task_registry_overflow = true;      // (the registry is not the whole truth any more: see thread_enumerate)
    }
}

void dmosi_task_registry_remove( void* task )
{
    for( size_t i = 0; i < g_task_registry_count; i++ ) {
        if( g_task_registry[i] == (TaskHandle_t)task ) {
            g_task_registry[i] = g_task_registry[--g_task_registry_count];
            return;
        }
    }
}

/**
 * @brief Enumerate all FreeRTOS tasks that have a dmosi_thread in TLS.
 *
 * Allocates a temporary TaskStatus_t array, calls uxTaskGetSystemState(), and
 * for each task whose TLS slot 0 is non-NULL, optionally writes the handle to
 * @p threads up to @p max_count entries.
 *
 * @param process  Filter: only include threads whose process matches this value.
 *                 Pass NULL to include threads regardless of process.
 * @param threads  Output array, or NULL for a count-only query.
 * @param max_count Maximum entries to write into @p threads.
 * @return Number of matching threads found, capped at @p max_count when @p threads
 *         is non-NULL.
 */
static size_t thread_enumerate(dmosi_process_t process, dmosi_thread_t* threads, size_t max_count)
{
    if( !g_task_registry_overflow ) {
        // The tasks are in the registry: no allocation, no scan of the stacks. A task cannot be created or deleted while this runs.
        size_t found = 0;
        taskENTER_CRITICAL();
        for( size_t i = 0; i < g_task_registry_count; i++ ) {
            struct dmosi_thread* t = (struct dmosi_thread*)pvTaskGetThreadLocalStoragePointer(
                g_task_registry[i], DMOD_THREAD_TLS_INDEX);
            if( t == NULL || t == DMOSI_THREAD_TLS_BOOTSTRAPPING || t->handle == NULL ) {
                continue;
            }
            if( process != NULL && t->process != process ) {
                continue;
            }
            if( threads != NULL && found < max_count ) {
                threads[found] = (dmosi_thread_t)t;
            }
            found++;
        }
        taskEXIT_CRITICAL();
        return ( threads != NULL && found > max_count ) ? max_count : found;
    }

    // Add a small margin to guard against new tasks being created between the
    // count query and the actual enumeration call.
    UBaseType_t alloc_count = uxTaskGetNumberOfTasks() + THREAD_ENUM_MARGIN;
    TaskStatus_t* task_array = (TaskStatus_t*)pvPortMalloc(alloc_count * sizeof(TaskStatus_t));
    if (task_array == NULL) {
        return 0;
    }

    // uxTaskGetSystemState resumes the scheduler before returning. Keep it
    // suspended until all TCB/TLS reads are complete: otherwise a task may
    // exit and the idle task can free/reuse a handle from the snapshot.
    vTaskSuspendAll();
    UBaseType_t filled = uxTaskGetSystemState(task_array, alloc_count, NULL);
    size_t count = 0;

    for (UBaseType_t i = 0; i < filled; i++) {
        struct dmosi_thread* t = (struct dmosi_thread*)pvTaskGetThreadLocalStoragePointer(
            task_array[i].xHandle, DMOD_THREAD_TLS_INDEX);
        if (t == NULL || t == DMOSI_THREAD_TLS_BOOTSTRAPPING || t->handle == NULL) {
            continue;
        }
        if (process != NULL && t->process != process) {
            continue;
        }
        if (threads != NULL && count < max_count) {
            threads[count] = (dmosi_thread_t)t;
        }
        count++;
    }

    xTaskResumeAll();
    vPortFree(task_array);

    // When writing to the array, cap the return value at the number of handles written.
    if (threads != NULL && count > max_count) {
        return max_count;
    }
    return count;
}

/**
 * @brief Get an array of all threads
 *
 * Fills the provided array with handles of all existing threads by enumerating
 * FreeRTOS tasks and retrieving the dmosi_thread structure stored in TLS.
 * If @p threads is NULL, returns the total number of threads.
 *
 * @param threads Pointer to array to fill, or NULL to query count only
 * @param max_count Maximum number of handles to write (ignored when @p threads is NULL)
 * @return size_t Number of threads (count query) or number of handles written
 */
DMOD_INPUT_API_DECLARATION( dmosi, 1.0, size_t, _thread_get_all, (dmosi_thread_t* threads, size_t max_count) )
{
    return thread_enumerate(NULL, threads, max_count);
}

/**
 * @brief Get an array of threads belonging to a specific process
 *
 * Fills the provided array with handles of all threads associated with @p process
 * by enumerating FreeRTOS tasks and checking the dmosi_thread structure in TLS.
 * If @p threads is NULL, returns the number of threads in that process.
 *
 * @param process Process handle whose threads to retrieve
 * @param threads Pointer to array to fill, or NULL to query count only
 * @param max_count Maximum number of handles to write (ignored when @p threads is NULL)
 * @return size_t Number of matching threads (count query) or number of handles written
 */
DMOD_INPUT_API_DECLARATION( dmosi, 1.0, size_t, _thread_get_by_process, (dmosi_process_t process, dmosi_thread_t* threads, size_t max_count) )
{
    return thread_enumerate(process, threads, max_count);
}

/**
 * @brief Get information about a thread
 *
 * Fills the @p info structure with stack usage statistics, state, CPU usage,
 * and runtime for the given thread.  If @p thread is NULL, the current thread
 * is used.
 *
 * Stack peak/current values are derived from FreeRTOS's high-water mark
 * (minimum free stack ever observed).  CPU usage and runtime are reported as
 * zero because run-time statistics are not enabled in the default build
 * configuration.
 *
 * @param thread Thread handle (NULL = current thread)
 * @param info   Pointer to a dmosi_thread_info_t structure to fill
 * @return int 0 on success, negative error code on failure
 */
DMOD_INPUT_API_DECLARATION( dmosi, 1.0, int, _thread_get_info, (dmosi_thread_t thread, dmosi_thread_info_t* info) )
{
    if (info == NULL) {
        return -EINVAL;
    }

    if (thread == NULL) {
        thread = dmosi_thread_current();
        if (thread == NULL) {
            return -EFAULT;
        }
    }

    // If the task has already completed, return terminated state.
    // A thread is truly terminated when:
    //   - its FreeRTOS handle is NULL, OR
    //   - it was created via dmosi_thread_create (entry != NULL) and has finished
    // Lazy-init threads (entry == NULL) have completed=true but are still alive.
    if (thread->handle == NULL || (thread->entry != NULL && thread->completed)) {
        info->stack_total   = thread->stack_size;
        info->stack_current = 0;
        info->stack_peak    = 0;
        info->state         = DMOSI_THREAD_STATE_TERMINATED;
        info->cpu_usage     = 0.0f;
        info->runtime_ms    = 0;
        return 0;
    }

    TaskStatus_t task_status;
    vTaskGetInfo(thread->handle, &task_status, pdTRUE, eInvalid);

    // Map FreeRTOS task state to dmosi_thread_state_t
    dmosi_thread_state_t state;
    switch (task_status.eCurrentState) {
        case eRunning:   state = DMOSI_THREAD_STATE_RUNNING;    break;
        case eReady:     state = DMOSI_THREAD_STATE_READY;      break;
        case eBlocked:   state = DMOSI_THREAD_STATE_BLOCKED;    break;
        case eSuspended: state = DMOSI_THREAD_STATE_SUSPENDED;  break;
        case eDeleted:   state = DMOSI_THREAD_STATE_TERMINATED; break;
        default:         state = DMOSI_THREAD_STATE_TERMINATED; break;
    }

    // usStackHighWaterMark is the minimum free stack space in words (StackType_t units).
    // Peak usage = total stack - minimum free space ever observed.
    // FreeRTOS does not expose instantaneous stack usage, so stack_current is not available.
    size_t free_bytes = (size_t)task_status.usStackHighWaterMark * sizeof(StackType_t);
    size_t peak_usage = (thread->stack_size > free_bytes) ? (thread->stack_size - free_bytes) : 0;

    info->stack_total   = thread->stack_size;
    info->stack_current = 0;       // Not measurable by FreeRTOS at arbitrary call sites
    info->stack_peak    = peak_usage;
    info->state         = state;

    // Compute cpu_usage from the FreeRTOS run-time stats counter.
    // task_status.ulRunTimeCounter holds the accumulated counter ticks for this task.
    // portGET_RUN_TIME_COUNTER_VALUE() returns the current total elapsed counter value.
    // Clamp to [0, 100] because sampling the task counter and total counter at different
    // instants can make the ratio slightly exceed 100% due to scheduling jitter.
    configRUN_TIME_COUNTER_TYPE total_runtime = portGET_RUN_TIME_COUNTER_VALUE();
    if (total_runtime > 0U) {
        float usage = (float)task_status.ulRunTimeCounter / (float)total_runtime * 100.0f;
        info->cpu_usage = (usage < 100.0f) ? usage : 100.0f;
    } else {
        info->cpu_usage = 0.0f;
    }

    // Compute runtime_ms.  The counter unit depends on portGET_RUN_TIME_COUNTER_VALUE():
    // on POSIX it returns tms_utime ticks (CLK_TCK per second); convert via sysconf.
    // Divide before multiplying (seconds * 1000 + sub-second remainder * 1000 / clk_tck)
    // to avoid overflow when the counter value is large.
    // On other architectures, runtime_ms is left as 0 (counter frequency is unknown
    // without a port-specific conversion factor).
#if defined(__unix__) || defined(__APPLE__)
    {
        long clk_tck = sysconf(_SC_CLK_TCK);
        if (clk_tck > 0) {
            uint64_t counter = (uint64_t)task_status.ulRunTimeCounter;
            uint64_t freq    = (uint64_t)clk_tck;
            info->runtime_ms = (counter / freq) * 1000ULL
                               + (counter % freq) * 1000ULL / freq;
        } else {
            info->runtime_ms = 0;
        }
    }
#else
    info->runtime_ms = 0;
#endif

    return 0;
}

/**
 * @brief Register a callback to be invoked when a thread terminates
 *
 * Multiple callbacks may be registered on the same thread; all of them are
 * invoked (in most-recently-registered-first order) when the thread
 * terminates, whether it exits normally, is killed via dmosi_thread_kill(),
 * or is force-deleted via dmosi_thread_destroy().
 *
 * Registering on a thread that has already terminated fails (returns NULL):
 * its exit callbacks have already run and been discarded, so there is
 * nothing left to attach to.
 *
 * @param thread Thread handle to observe (must not be NULL)
 * @param callback Callback function to invoke on thread exit
 * @param arg User-provided argument passed to the callback
 * @return dmosi_thread_exit_callback_handle_t Handle identifying this registration, NULL on failure
 */
DMOD_INPUT_API_DECLARATION( dmosi, 1.0, dmosi_thread_exit_callback_handle_t, _thread_register_exit_callback, (dmosi_thread_t thread, dmosi_thread_exit_callback_t callback, void* arg) )
{
    if (thread == NULL || callback == NULL) {
        return NULL;
    }

    // Not pvPortMalloc(): that charges the memory to the module of the calling thread, and the end of a
    // thread is where the module of its process gets unloaded (see thread_release_memory_tags()), which
    // frees everything under that name - this node, which is still in use at that point, included.
    struct dmosi_thread_exit_callback* node =
        (struct dmosi_thread_exit_callback*)Dmod_MallocEx(sizeof(*node), DMOD_CURRENT_ALLOCATOR);
    if (node == NULL) {
        return NULL;
    }
    node->callback = callback;
    node->arg = arg;

    taskENTER_CRITICAL();
    bool already_completed = thread->completed;
    if (!already_completed) {
        node->next = thread->exit_callbacks;
        thread->exit_callbacks = node;
    }
    taskEXIT_CRITICAL();

    if (already_completed) {
        Dmod_Free(node);
        return NULL;
    }

    return (dmosi_thread_exit_callback_handle_t)node;
}

/**
 * @brief Unregister a previously registered thread exit callback
 *
 * @param thread Thread handle the callback was registered on
 * @param handle Handle returned by dmosi_thread_register_exit_callback
 * @return int 0 on success, -EINVAL if the thread/handle is invalid or the
 *         callback was already unregistered / already invoked
 */
DMOD_INPUT_API_DECLARATION( dmosi, 1.0, int, _thread_unregister_exit_callback, (dmosi_thread_t thread, dmosi_thread_exit_callback_handle_t handle) )
{
    if (thread == NULL || handle == NULL) {
        return -EINVAL;
    }

    struct dmosi_thread_exit_callback* target = (struct dmosi_thread_exit_callback*)handle;

    taskENTER_CRITICAL();
    struct dmosi_thread_exit_callback** link = &thread->exit_callbacks;
    while (*link != NULL && *link != target) {
        link = &(*link)->next;
    }
    bool found = (*link == target);
    if (found) {
        *link = target->next;
    }
    taskEXIT_CRITICAL();

    if (!found) {
        return -EINVAL;
    }

    Dmod_Free(target);
    return 0;
}

//==============================================================================
//                              Initialization helpers
//==============================================================================

/**
 * @brief Set the fallback process used during system initialization
 *
 * Must be called from dmosi_freertos _init before any other dmosi API that
 * could trigger dmosi_thread_current(), so that the lazy-init path in
 * _thread_current can associate the task with the correct process without
 * causing infinite recursion through dmosi_process_current().
 *
 * Pass NULL to clear the fallback after initialization is complete.
 *
 * @note This function is only called from _init/_deinit, which run before
 * the FreeRTOS scheduler starts (single-threaded context). No
 * synchronization is needed.
 *
 * @param process Process handle to use as fallback (NULL to clear)
 */
void dmosi_thread_set_init_process(dmosi_process_t process)
{
    g_init_process = process;
}

/**
 * @brief Unregister the current task's dmosi thread and clear TLS
 *
 * Clears the TLS entry for the running task and frees the associated
 * dmosi_thread structure.  Called from dmosi_freertos _deinit to clean
 * up the thread that was implicitly registered for the main task during
 * _init.
 */
void dmosi_thread_unregister_current(void)
{
    TaskHandle_t current_handle = xTaskGetCurrentTaskHandle();
    if (current_handle == NULL) {
        return;
    }

    struct dmosi_thread* thread = (struct dmosi_thread*)pvTaskGetThreadLocalStoragePointer(
        current_handle, DMOD_THREAD_TLS_INDEX);

    if (thread != NULL) {
        vTaskSetThreadLocalStoragePointer(current_handle, DMOD_THREAD_TLS_INDEX, NULL);
        vPortFree(thread);
    }
}

//==============================================================================
//                              Dmod SAL Implementation
//==============================================================================

/**
 * @brief Get remaining stack size of the current FreeRTOS task
 *
 * On POSIX (Linux with pthread support), FreeRTOS tasks run as real pthreads.
 * The remaining stack is measured by comparing the address of a local variable
 * (approximating the current stack pointer) with the pthread stack base
 * obtained via pthread_getattr_np().
 *
 * On embedded targets, a local variable's address is compared against the
 * FreeRTOS task stack base (pxStackBase from TaskStatus_t) to compute the
 * number of bytes still available before a stack overflow would occur.
 *
 * @return Remaining stack size in bytes, or SIZE_MAX if not determinable
 */
DMOD_INPUT_API_DECLARATION( Dmod, 1.0, size_t, _GetLeftStackSize, (void) )
{
    volatile char stack_var;

#if DMOD_USE_PTHREAD && defined(__linux__)
    /* On the POSIX FreeRTOS port each task runs as a real pthread.
     * Use pthread_getattr_np() to obtain the actual stack bounds. */
    pthread_attr_t attr;
    void *stack_addr;
    size_t stack_size;

    if (pthread_getattr_np(pthread_self(), &attr) != 0) {
        return SIZE_MAX;
    }

    if (pthread_attr_getstack(&attr, &stack_addr, &stack_size) != 0) {
        pthread_attr_destroy(&attr);
        return SIZE_MAX;
    }

    pthread_attr_destroy(&attr);

    uintptr_t current_sp = (uintptr_t)&stack_var;
    uintptr_t stack_base = (uintptr_t)stack_addr;

    if (current_sp <= stack_base) {
        return 0;
    }

    return (size_t)(current_sp - stack_base);
#else
    /* On embedded targets, use the FreeRTOS task stack base. */
    TaskHandle_t handle = xTaskGetCurrentTaskHandle();

    if (handle == NULL) {
        return SIZE_MAX;
    }

    TaskStatus_t status;
    vTaskGetInfo(handle, &status, pdFALSE, eInvalid);

    if (status.pxStackBase == NULL) {
        return SIZE_MAX;
    }

    uintptr_t current_sp = (uintptr_t)&stack_var;
    uintptr_t stack_base = (uintptr_t)status.pxStackBase;

    if (current_sp <= stack_base) {
        return 0;
    }

    return (size_t)(current_sp - stack_base);
#endif
}
