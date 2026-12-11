/*
 * Architecture-specific FreeRTOS configuration for the port riscv32_clic (portable/riscv32_clic): a 32-bit RISC-V core with a
 * CLIC and without the machine timer of a CLINT (e.g. the ESP32-P4). Included by the assembly of the port too.
 */
#ifndef FREERTOS_CONFIG_ARCH_H
#define FREERTOS_CONFIG_ARCH_H

#ifndef DMOSI_TICK_TYPE_WIDTH_IN_BITS
    #define DMOSI_TICK_TYPE_WIDTH_IN_BITS    TICK_TYPE_WIDTH_32_BITS
#endif

/* No mtime/mtimecmp: the firmware gives the tick (vPortSetupTimerInterrupt, freertos_risc_v_application_interrupt_handler) */
#define configMTIME_BASE_ADDRESS            ( 0 )
#define configMTIMECMP_BASE_ADDRESS         ( 0 )

/* The registers of the FPU are part of the context of a task when the ABI has them (the profile imafc-ilp32f does): the port
 * saves them when mstatus.FS says they were written */
#if defined( __riscv_flen )
    #define configENABLE_FPU                1
#else
    #define configENABLE_FPU                0
#endif

/* The stack of the interrupt handlers, in words: one for all of them (they do not nest) */
#ifndef DMOSI_ISR_STACK_SIZE_WORDS
    #define DMOSI_ISR_STACK_SIZE_WORDS      1024
#endif
#define configISR_STACK_SIZE_WORDS          DMOSI_ISR_STACK_SIZE_WORDS

#endif /* FREERTOS_CONFIG_ARCH_H */
