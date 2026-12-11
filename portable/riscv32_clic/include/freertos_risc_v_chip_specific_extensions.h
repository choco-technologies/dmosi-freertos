/*
 * riscv32_clic: the chip specific extensions of the RISC-V port of FreeRTOS (see portContext.h of the kernel's
 * portable/GCC/RISC-V) for a core with a CLIC and without the machine timer of a CLINT.
 *
 * - No mtime/mtimecmp: the tick is an interrupt of a timer of the chip, which the firmware sets up in
 *   vPortSetupTimerInterrupt() and handles in freertos_risc_v_application_interrupt_handler() (with
 *   portYIELD_FROM_ISR( xTaskIncrementTick() )).
 * - No registers besides the ones of the ISA are saved with a task: the vendor extensions of a core (e.g. the PIE and the
 *   hardware loops of the ESP32-P4) are kept off by the firmware.
 */
#ifndef FREERTOS_RISC_V_CHIP_SPECIFIC_EXTENSIONS_H
#define FREERTOS_RISC_V_CHIP_SPECIFIC_EXTENSIONS_H

#define portasmHAS_MTIME                  0
#define portasmHAS_SIFIVE_CLINT           0
#define portasmADDITIONAL_CONTEXT_SIZE    0

.macro portasmSAVE_ADDITIONAL_REGISTERS
    .endm

.macro portasmRESTORE_ADDITIONAL_REGISTERS
    .endm

#endif /* FREERTOS_RISC_V_CHIP_SPECIFIC_EXTENSIONS_H */
