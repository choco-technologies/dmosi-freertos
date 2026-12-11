# ======================================================================
#               FreeRTOS port: 32-bit RISC-V with a CLIC (riscv32_clic), GCC
# ======================================================================
# The RISC-V port of FreeRTOS-Kernel (portable/GCC/RISC-V), kept here with the changes a core with a CLIC needs (see
# README.md). The kernel is told FREERTOS_PORT=A_CUSTOM_PORT and takes the targets defined here: freertos_kernel_port and
# freertos_kernel_port_headers. Added before lib/freertos (the kernel checks that freertos_kernel_port exists).

add_library(freertos_kernel_port OBJECT
    port.c
    portASM.S)

# (the assembly includes C headers: it needs the preprocessor and __ASSEMBLER__)
set_source_files_properties(portASM.S PROPERTIES COMPILE_FLAGS "-x assembler-with-cpp -D__ASSEMBLER__")

add_library(freertos_kernel_port_headers INTERFACE)
target_include_directories(freertos_kernel_port_headers INTERFACE
    ${CMAKE_CURRENT_LIST_DIR}/include)

target_link_libraries(freertos_kernel_port
    PUBLIC
        freertos_kernel_port_headers
    PRIVATE
        freertos_kernel_include)
