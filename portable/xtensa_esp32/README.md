# FreeRTOS port: Xtensa ESP32 / ESP32-S3 (GCC)

The port of Espressif from FreeRTOS-Kernel (`portable/ThirdParty/GCC/Xtensa_ESP32`, kernel commit `6cd736cfe`; the upstream
copy has not changed since 2024 and does not build with the kernel of `lib/freertos` nor without ESP-IDF). It is used when
`FREERTOS_PORT` is `GCC_XTENSA_ESP32`: the kernel gets it as a custom port (`A_CUSTOM_PORT`), the submodule `lib/freertos`
stays as it is upstream. The files keep their licence (MIT, see the headers).

What differs from the upstream copy:

- `CMakeLists.txt` (ours): the sources of the port without `xtensa_intr_asm.S` / `xtensa_intr.c`, which the upstream list
  names but the port does not have (the firmware takes them from ESP-IDF); `portasm.S` and `xtensa_context.S` are built with
  the preprocessor; `idf::esp32` only when it exists.
- `port.c`: `pxPortInitialiseStack` takes the MPU settings that the kernel passes since V11 (the port keeps the pointer to the
  coprocessor save area there).
- `include/portmacro.h`: `PRIVILEGED_FUNCTION` / `PRIVILEGED_DATA` defined, the forced `portUSING_MPU_WRAPPERS` off,
  `xPortGetFreeHeapSize` / `xPortGetMinimumEverFreeHeapSize` are functions (not names of the functions of the heap of ESP-IDF).
- `include/xtensa_context.h`, `include/xtensa_api.h`: they forward to `<xtensa_context.h>` / `<xtensa_api.h>` of the component
  xtensa (`#include_next`) when there are such headers - ESP-IDF >= 5.2 keeps `<xtensa/...>` in a `deprecated_include`
  directory that is not on the include path. The other headers that ESP-IDF 5.2 removed or renamed are covered by
  `config/arch/xtensa_esp32/`.
- `include/xtensa_rtos.h`: includes `FreeRTOSConfig_arch.h`.
- `xtensa_loadstore_handler.S` (the emulation of the 8/16-bit loads and stores that the bus does not do): it also accepts the
  flash seen by the instruction bus (`SOC_IROM_LOW`..`SOC_IROM_HIGH`), where a 32-bit read stands in for the 8/16-bit one -
  without it, code that reads the bytes of an address of a function faults; the constants of the ESP32's APP cache (not on the
  ESP32-S3) are gone. Built in with `CONFIG_ESP32_IRAM_AS_8BIT_ACCESSIBLE_MEMORY`, it needs the symbol `_iram_text_end`.

`port_systick.c` (the tick) is not built by this directory: the firmware builds it together with what the port takes from
ESP-IDF. `DMOSI_FREERTOS_XTENSA_ESP32_PORT_DIR` says where it is.
