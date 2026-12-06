/*
 * The cores a thread may run on (dmosi-freertos with an SMP kernel; a single core ignores it).
 *
 * dmosi_thread_create() lets the kernel run the thread on any core its configuration allows (configTASK_DEFAULT_CORE_AFFINITY). The
 * functions here are for a thread that must not move between the cores - the work-around for code that does not survive it (the state
 * of the FPU stays in the core that used it; the port pins a thread that uses the FPU by itself, at its first switch out, but the
 * code that keeps something of the core in its registers may need it earlier).
 */
#ifndef DMOSI_FREERTOS_SMP_H
#define DMOSI_FREERTOS_SMP_H

#include <stdint.h>
#include <stddef.h>
#include "dmosi.h"

/** The default of the kernel (configTASK_DEFAULT_CORE_AFFINITY) */
#define DMOSI_FREERTOS_CORES_DEFAULT    0U
/** The core of the caller: the thread stays on it for good */
#define DMOSI_FREERTOS_CORES_CURRENT    0x80000000U

/** Creates a thread that may run on the cores of the mask (bit n: core n); DMOSI_FREERTOS_CORES_CURRENT pins it to the caller's core */
dmosi_thread_t dmosi_freertos_thread_create_on_cores(dmosi_thread_entry_t entry, void* arg, int priority, size_t stack_size, const char* name, dmosi_process_t process, uint32_t core_mask);

/** Sets the cores a thread (NULL: the caller) may run on: a mask, DMOSI_FREERTOS_CORES_CURRENT (the core it runs on now) or 0 (all) */
int dmosi_freertos_thread_set_cores(dmosi_thread_t thread, uint32_t core_mask);

/** The mask of the cores a thread (NULL: the caller) may run on */
uint32_t dmosi_freertos_thread_get_cores(dmosi_thread_t thread);

#endif /* DMOSI_FREERTOS_SMP_H */
