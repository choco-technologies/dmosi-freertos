# ======================================================================
#               FreeRTOS port: Xtensa LX6/LX7 (ESP32, ESP32-S3), GCC
# ======================================================================
# The port of Espressif (portable/ThirdParty/GCC/Xtensa_ESP32 of FreeRTOS-Kernel), kept here with the changes it needs to
# build with the kernel of lib/freertos and without ESP-IDF (see README.md). The kernel is told FREERTOS_PORT=A_CUSTOM_PORT
# and takes the targets defined here: freertos_kernel_port and freertos_kernel_port_headers.
# Added before lib/freertos (the kernel checks that freertos_kernel_port exists).

add_library(freertos_kernel_port OBJECT
    FreeRTOS-openocd.c
    port.c
    port_smp.c
    portasm.S
    xtensa_context.S
    xtensa_init.c
    xtensa_loadstore_handler.S
    xtensa_overlay_os_hook.c
    xtensa_vector_defaults.S
    xtensa_vectors.S)

# the assembly sources include C headers: they need the preprocessor and __ASSEMBLER__
set_source_files_properties(
    portasm.S
    xtensa_context.S
    PROPERTIES COMPILE_FLAGS "-x assembler-with-cpp -D__ASSEMBLER__")

add_library(freertos_kernel_port_headers INTERFACE)
target_include_directories(freertos_kernel_port_headers INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}
    ${CMAKE_CURRENT_LIST_DIR}/include)

target_link_libraries(freertos_kernel_port
    PUBLIC
        $<$<TARGET_EXISTS:idf::esp32>:idf::esp32>
        freertos_kernel_port_headers
    PRIVATE
        freertos_kernel_include)

# The tick of the port (port_systick.c) is not built here: the firmware builds it together with what the port takes from
# ESP-IDF (the port and those functions call each other). Where it is:
set(DMOSI_FREERTOS_XTENSA_ESP32_PORT_DIR ${CMAKE_CURRENT_LIST_DIR} CACHE INTERNAL "The Xtensa ESP32 port of dmosi-freertos")
