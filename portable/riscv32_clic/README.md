# FreeRTOS port: 32-bit RISC-V with a CLIC (GCC)

The RISC-V port of FreeRTOS-Kernel (`portable/GCC/RISC-V`, kernel commit `6cd736cfe`), kept here with the changes that a core
with a CLIC (Core-Local Interrupt Controller, the CLIC mode of `mtvec`) and without the machine timer of a CLINT needs. It is
used when `FREERTOS_PORT` is `GCC_RISC_V_CLIC`: the kernel gets it as a custom port (`A_CUSTOM_PORT`), the submodule
`lib/freertos` stays as it is upstream. The files keep their licence (MIT, see the headers). The first chip is the ESP32-P4.

What differs from the upstream copy:

- `portASM.S`: in the CLIC mode `mcause` of an exception has `mpil`, `mpie` and `mpp` in its upper bits, so the environment
  call (the yield) is found by the exception code, bits 11:0 (`portasmMCAUSE_CODE`) - upstream compares the whole register
  with 11 and would take a yield for another exception. The handlers of the application get the whole `mcause`.
- `portASM.S`, `port.c`, `include/portmacro.h`: `xPortIsInsideInterrupt()`, which dmosi needs; the interrupt path counts
  the handlers that run (`uxPortInterruptNesting`).
- `include/portContext.h`: includes `FreeRTOSConfig.h`, so that the assembly sees the same `configENABLE_FPU` as the C
  (upstream leaves it to the command line).
- `include/freertos_risc_v_chip_specific_extensions.h` (ours): no `mtime`, no extra registers of a vendor.

What the firmware gives (the contract of the upstream port without `mtime`):

- `mtvec` = `freertos_risc_v_trap_handler` | 3 (the CLIC mode; the handler is aligned to 256 bytes), set before the scheduler
  starts. All the interrupts are non-vectored: they and the exceptions go to that one entry.
- `vPortSetupTimerInterrupt()`: the timer of the tick; its interrupt is handled in
  `freertos_risc_v_application_interrupt_handler( mcause )` with `portYIELD_FROM_ISR( xTaskIncrementTick() )`.
- `freertos_risc_v_application_interrupt_handler( mcause )` and `freertos_risc_v_application_exception_handler( mcause )`:
  the interrupts of the chip and the faults (the weak defaults stop the core).
- The vendor extensions of the core that have state of their own (e.g. the PIE and the hardware loops of the ESP32-P4) stay
  off: that state is not saved with a task.

Configuration: `config/arch/riscv32_clic/FreeRTOSConfigArch.h` (FPU from the ABI, `DMOSI_ISR_STACK_SIZE_WORDS`).
