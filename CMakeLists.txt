# =====================================================================
#               DMOD OS Interface - FreeRTOS Integration
# =====================================================================
cmake_minimum_required(VERSION 3.10)

# ======================================================================
#               DMOD VFS
# ======================================================================
project(dmosi_freertos 
    VERSION 1.0
    DESCRIPTION "DMOD OS Interface for FreeRTOS"
    LANGUAGES C CXX)

# ======================================================================
#               For VS Code
# ======================================================================
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# ======================================================================
#               Fetch DMOD repository
# ======================================================================
include(FetchContent)

# Only fetch and build dmod if it's not already available as a target
if(NOT TARGET dmod_inc)
    FetchContent_Declare(
        dmod
        GIT_REPOSITORY https://github.com/choco-technologies/dmod.git
        GIT_TAG        develop
    )

    # ======================================================================
    #               DMOD Configuration
    # ======================================================================
    set(DMOD_MODE "DMOD_SYSTEM" CACHE STRING "DMOD build mode")
    set(DMOD_BUILD_TESTS OFF CACHE BOOL "Build tests")
    set(DMOD_BUILD_EXAMPLES OFF CACHE BOOL "Build examples")
    set(DMOD_BUILD_TOOLS OFF CACHE BOOL "Build tools")
    set(DMOD_BUILD_TEMPLATES OFF CACHE BOOL "Build templates")
    set(DMOD_EXTERNAL_REGISTRATION ON CACHE BOOL "Use external registration")
    
    # Pass coverage flags to DMOD if enabled
    if(ENABLE_COVERAGE)
        set(DMOD_ENABLE_COVERAGE ON CACHE BOOL "Enable DMOD coverage")
    endif()

    FetchContent_MakeAvailable(dmod)
    set(DMOD_DIR ${dmod_SOURCE_DIR} CACHE PATH "DMOD source directory" FORCE)
else()
    message(STATUS "dmod target already exists, skipping FetchContent")
endif()

# ======================================================================
#               Fetch DMOD OS Interface
# ======================================================================
FetchContent_Declare(
    dmosi
    GIT_REPOSITORY
    https://github.com/choco-technologies/dmosi.git
    GIT_TAG        main
)

# ======================================================================
#               DMOD OS Interface Configuration
# ======================================================================
set(DMOD_DIR ${dmod_SOURCE_DIR})
FetchContent_MakeAvailable(dmosi)

# ======================================================================
#               FreeRTOS Configuration
# ======================================================================

# Generic DMOSI build parameters for clock and tick frequencies
set(DMOSI_CPU_CLOCK_HZ 20000000 CACHE STRING "CPU clock frequency in Hz")
set(DMOSI_TICK_RATE_HZ 100 CACHE STRING "Tick rate frequency in Hz")

# ======================================================================
#               Architecture Selection
# ======================================================================
set(DMOSI_ARCH        "" CACHE STRING "Architecture of the target microcontroller (e.g. armv7)")
set(DMOSI_ARCH_FAMILY "" CACHE STRING "Microcontroller family (e.g. cortex-m7)")
set(DMOSI_COMPILER    "gcc" CACHE STRING "Compiler toolchain used for FreeRTOS port selection (default: gcc)")

# Derive FREERTOS_PORT from DMOSI_ARCH + DMOSI_ARCH_FAMILY when the user
# has supplied them but has not set FREERTOS_PORT explicitly.
# This also sets FREERTOS_ARCH_CONFIG_SUBDIR and FREERTOS_ARCH_COMPILER_FLAGS.
if(DMOSI_ARCH AND DMOSI_ARCH_FAMILY AND NOT DEFINED FREERTOS_PORT)
    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/arch_mapping.cmake)
endif()

# Fallback: use POSIX port for host/test builds when nothing was specified
if(NOT DEFINED FREERTOS_PORT)
    set(FREERTOS_PORT "GCC_POSIX" CACHE STRING "FreeRTOS port")
    message(STATUS "FREERTOS_PORT not set, using default: ${FREERTOS_PORT}")
endif()

# For the GCC_POSIX port, always set the arch config subdir (whether the port
# was derived above or supplied explicitly on the command line).
if(FREERTOS_PORT STREQUAL "GCC_POSIX" AND NOT FREERTOS_ARCH_CONFIG_SUBDIR)
    set(FREERTOS_ARCH_CONFIG_SUBDIR "posix")
endif()
# (the same for the port of a RISC-V core with a CLIC, which a chip chooses explicitly)
if(FREERTOS_PORT STREQUAL "GCC_RISC_V_CLIC" AND NOT FREERTOS_ARCH_CONFIG_SUBDIR)
    set(FREERTOS_ARCH_CONFIG_SUBDIR "riscv32_clic")
endif()

add_library(freertos_config INTERFACE)

# Include arch-specific config directory first so its FreeRTOSConfigArch.h
# is found before the fallback in config/FreeRTOSConfigArch.h.
if(FREERTOS_ARCH_CONFIG_SUBDIR)
    target_include_directories(freertos_config
        INTERFACE
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/config/arch/${FREERTOS_ARCH_CONFIG_SUBDIR}>
    )
endif()

target_include_directories(freertos_config
    INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/config>
)

target_compile_definitions(freertos_config
    INTERFACE
    DMOSI_CPU_CLOCK_HZ=${DMOSI_CPU_CLOCK_HZ}
    DMOSI_TICK_RATE_HZ=${DMOSI_TICK_RATE_HZ}
)

# Apply arch-specific compiler flags required by the selected FreeRTOS port
# (e.g. hardware FPU flags for ARM Cortex-M4F and Cortex-M7).
if(FREERTOS_ARCH_COMPILER_FLAGS)
    target_compile_options(freertos_config
        INTERFACE
        ${FREERTOS_ARCH_COMPILER_FLAGS}
    )
endif()

# Link with dmod and dmosi to get their include directories transitively
target_link_libraries(freertos_config
    INTERFACE
    dmod
    dmosi
)

# The ESP32 Xtensa FreeRTOS port requires Xtensa HAL headers (xtensa/hal.h).
# When building outside ESP-IDF component registration, add a best-effort
# fallback include path from IDF_PATH if available.
if(FREERTOS_PORT STREQUAL "GCC_XTENSA_ESP32")
    if(TARGET idf::xtensa)
        target_link_libraries(freertos_config INTERFACE idf::xtensa)
    endif()

    if(DEFINED ENV{IDF_PATH})
        set(_idf_xtensa_include "$ENV{IDF_PATH}/components/xtensa/include")
        if(EXISTS "${_idf_xtensa_include}/xtensa/hal.h")
            target_include_directories(freertos_config
                INTERFACE
                $<BUILD_INTERFACE:${_idf_xtensa_include}>
            )
        endif()
        unset(_idf_xtensa_include)
    endif()
endif()

# The Xtensa ESP32 port is this repository's (portable/xtensa_esp32): the one in FreeRTOS-Kernel does not build with this
# kernel nor without ESP-IDF. The kernel takes it as a custom port (the variable shadows the cache entry in this directory only).
if(FREERTOS_PORT STREQUAL "GCC_XTENSA_ESP32")
    add_subdirectory(portable/xtensa_esp32)
    set(FREERTOS_PORT "A_CUSTOM_PORT")
endif()

# The port of a 32-bit RISC-V core with a CLIC is this repository's too (portable/riscv32_clic): the RISC-V port of FreeRTOS-Kernel
# does not take the exception code of the CLIC mode apart. The chip says it has a CLIC (FREERTOS_PORT=GCC_RISC_V_CLIC): the
# instruction set alone (DMOSI_ARCH/DMOSI_ARCH_FAMILY) does not tell it.
if(FREERTOS_PORT STREQUAL "GCC_RISC_V_CLIC")
    add_subdirectory(portable/riscv32_clic)
    set(FREERTOS_PORT "A_CUSTOM_PORT")
endif()

# Add FreeRTOS subdirectory
add_subdirectory(lib/freertos)

# config/FreeRTOSConfig.h pulls in dmod_sal.h, so the FreeRTOS kernel targets
# compiled against it also need DMOD_CURRENT_ALLOCATOR (see dmod's
# dmod_sal.h). Set it directly on those targets rather than via
# freertos_config (INTERFACE) so it doesn't also propagate into
# dmosi_freertos's own compilation, which already sets its own value via
# dmod_set_current_allocator() below and would collide under -Werror.
target_compile_definitions(freertos_kernel PRIVATE DMOD_CURRENT_ALLOCATOR="freertos_kernel")
if(TARGET freertos_kernel_port)
    target_compile_definitions(freertos_kernel_port PRIVATE DMOD_CURRENT_ALLOCATOR="freertos_kernel")
endif()

# ======================================================================
#               DMOSI Process Management
# ======================================================================
add_subdirectory(lib/dmosi-proc)

# ======================================================================
#               DMOD VFS Library definition
# ======================================================================
add_library(dmosi_freertos STATIC
    src/dmosi_freertos.c
    src/dmosi_mutex.c
    src/dmosi_thread.c
    src/dmosi_semaphore.c
    src/dmosi_queue.c
    src/dmosi_heap.c
    src/dmosi_timer.c
    src/dmosi_time.c
    src/dmosi_interrupt.c
    src/dmosi_rand.c
)

target_include_directories(dmosi_freertos PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/inc>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/lib/freertos/include>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/config>
)

target_link_libraries(dmosi_freertos PUBLIC
    dmod
    dmosi
    dmosi_proc
    freertos_kernel
)

# dmod_sal.h requires DMOD_CURRENT_ALLOCATOR to be defined on the system side -
# see dmod's dmod_set_current_allocator() in scripts/CMakeLists.txt.
dmod_set_current_allocator(dmosi_freertos)

# Define version string for the library
target_compile_definitions(dmosi_freertos PRIVATE
    DMOSI_FREERTOS_VERSION="${PROJECT_VERSION}"
)

# Treat warnings as errors for this project's sources
target_compile_options(dmosi_freertos PRIVATE -Wall -Wextra -Werror)

# ======================================================================
#               Tests
# ======================================================================
option(DMOSI_FREERTOS_BUILD_TESTS "Build tests" OFF)

if(DMOSI_FREERTOS_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
