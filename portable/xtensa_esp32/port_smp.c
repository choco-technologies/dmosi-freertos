/*
 * The part of the port that only the SMP build has (CONFIG_FREERTOS_UNICORE is not set): the two locks of the kernel, the yield
 * of another core, the start of the scheduler on the second core.
 *
 * The kernel of FreeRTOS 11 (configNUMBER_OF_CORES > 1) runs one instance of the scheduler on both cores; what it needs of the port
 * is the macros of portmacro.h and these functions. The reference is the SMP port of ESP-IDF (components/freertos/
 * FreeRTOS-Kernel-SMP/portable/xtensa), written against an earlier state of the same kernel.
 */
#include "sdkconfig.h"

#ifndef CONFIG_FREERTOS_UNICORE

#include <stdint.h>
#include "FreeRTOS.h"
#include "task.h"
#include "portmacro.h"
#include "xtensa_context.h"
#include "esp_attr.h"

/* The two locks of the kernel (the task lock: the kernel's data; the ISR lock: what an interrupt handler of the kernel touches).
 * Spinlocks use S32C1I, which works on the internal RAM only: they are statics of the firmware. */
portMUX_TYPE port_xTaskLock = portMUX_INITIALIZER_UNLOCKED;
portMUX_TYPE port_xISRLock = portMUX_INITIALIZER_UNLOCKED;

/* Set by the first core when it starts the scheduler: the second one, which waits in the firmware (app_cpu.c), starts its own then */
volatile uint32_t port_smp_scheduler_started = 0;

/* The first use of the FPU by a thread (see the handler in xtensa_vectors.S): the thread that has not been pinned yet, the count, and the last
 * threads (the TCBs: the name of the task is in it) of each core. For JTAG, and the report of the firmware. */
void * volatile port_fpu_pending[ portNUM_PROCESSORS ];
volatile uint32_t port_fpu_count[ portNUM_PROCESSORS ];
void * volatile port_fpu_log[ portNUM_PROCESSORS * 8 ];

extern void esp_crosscore_int_send_yield( int core_id );
extern void dmboot_crosscore_init( int core_id );
extern void _xt_coproc_init( void );
extern volatile unsigned port_xSchedulerRunning[ portNUM_PROCESSORS ];

void IRAM_ATTR vPortTakeLock( portMUX_TYPE * lock )
{
    spinlock_acquire( lock, portMUX_NO_TIMEOUT );
}

void IRAM_ATTR vPortReleaseLock( portMUX_TYPE * lock )
{
    spinlock_release( lock );
}

void IRAM_ATTR vPortYieldCore( BaseType_t xCoreID )
{
    esp_crosscore_int_send_yield( ( int ) xCoreID );
}

/* The second core runs its scheduler: the same as xPortStartScheduler() does for the first one, without the tick (the kernel
 * counts it on the first core only and asks this one to yield). Never returns. */
void vPortStartSchedulerOnSecondaryCore( void )
{
    portDISABLE_INTERRUPTS();

    #if XCHAL_CP_NUM > 0
        _xt_coproc_init();
    #endif

    dmboot_crosscore_init( ( int ) xPortGetCoreID() );
    port_xSchedulerRunning[ xPortGetCoreID() ] = 1;

    __asm__ volatile ( "call0    _frxt_dispatch\n" );
}

#endif /* ifndef CONFIG_FREERTOS_UNICORE */
