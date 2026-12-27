cmake_minimum_required(VERSION 3.13)

set(CMAKE_C_STANDARD 11)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(PIMIX_BOARD plus2w CACHE STRING "what Pimix is built for: a directory under boards/")
set(PIMIX_BOARD_DIR ${CMAKE_CURRENT_LIST_DIR}/boards/${PIMIX_BOARD})
if(NOT EXISTS ${PIMIX_BOARD_DIR}/board.cmake)
    message(FATAL_ERROR "PIMIX_BOARD is \"${PIMIX_BOARD}\", which is not a directory under boards/")
endif()
include(${PIMIX_BOARD_DIR}/board.cmake)

include(pico_sdk_import.cmake)

project(pimix C CXX ASM)

pico_sdk_init()

# a tagged checkout reads v0.1.0, later commits v0.1.0-5-g9e11580 and local edits add a +
set(PIMIX_VERSION "" CACHE STRING "version shown in the boot banner")
if(NOT PIMIX_VERSION)
    execute_process(COMMAND git describe --tags --always --dirty=+
        WORKING_DIRECTORY ${CMAKE_CURRENT_LIST_DIR}
        OUTPUT_VARIABLE PIMIX_VERSION OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)
endif()
if(NOT PIMIX_VERSION)
    set(PIMIX_VERSION "unversioned")
endif()

# Without this the image runs with flash as the boot ROM or a boot loader left it, which on
# the board was a 25 MHz clock. With it, the SDK's start-up code puts flash into the quad
# read mode and clock divisor given in the board's header.
option(PIMIX_XIP_SETUP "Set the flash read mode at start instead of inheriting it" ON)

# For choosing what programs are given: the kernel then sends a line on UART0 as each program
# ends, between two bytes that the tests' simulator.py looks for, which says what it used.
option(PIMIX_MEASURE "Have the kernel report what memory each program used" OFF)

# The kernel core of phase 1, so that the test and trial firmware can be built from the same
# parts as the kernel.
set(PIMIX_KERNEL_SOURCES
    ${CMAKE_SOURCE_DIR}/kernel/core/banner.c
    ${CMAKE_SOURCE_DIR}/kernel/core/fault.c
    ${CMAKE_SOURCE_DIR}/kernel/core/fault_entry.S
    ${CMAKE_SOURCE_DIR}/kernel/core/heap.c
    ${CMAKE_SOURCE_DIR}/kernel/core/irq.c
    ${CMAKE_SOURCE_DIR}/kernel/core/kmem.c
    ${CMAKE_SOURCE_DIR}/kernel/core/memmap.c
    ${CMAKE_SOURCE_DIR}/kernel/core/kprintf.c
    ${CMAKE_SOURCE_DIR}/kernel/core/pmem.c
    ${CMAKE_SOURCE_DIR}/kernel/core/sched.c
    ${CMAKE_SOURCE_DIR}/kernel/core/switch.S
    ${CMAKE_SOURCE_DIR}/kernel/core/timer.c
    ${CMAKE_SOURCE_DIR}/kernel/drivers/uart.c
    ${CMAKE_SOURCE_DIR}/kernel/drivers/uart1.c
)

# What runs programs: processes, system calls and memory protection.
set(PIMIX_PROCESS_SOURCES
    ${CMAKE_SOURCE_DIR}/kernel/core/crc.c
    ${CMAKE_SOURCE_DIR}/kernel/core/elf.c
    ${CMAKE_SOURCE_DIR}/kernel/core/ktime.c
    ${CMAKE_SOURCE_DIR}/kernel/core/mpu.c
    ${CMAKE_SOURCE_DIR}/kernel/core/process.c
    ${CMAKE_SOURCE_DIR}/kernel/core/program.c
    ${CMAKE_SOURCE_DIR}/kernel/core/sysinfo.c
    ${CMAKE_SOURCE_DIR}/kernel/core/signal.c
    ${CMAKE_SOURCE_DIR}/kernel/core/syscall.c
    ${CMAKE_SOURCE_DIR}/kernel/core/uaccess.c
    ${CMAKE_SOURCE_DIR}/kernel/core/user_entry.S
    ${CMAKE_SOURCE_DIR}/kernel/drivers/adc.c
    ${CMAKE_SOURCE_DIR}/kernel/drivers/audio.c
    ${CMAKE_SOURCE_DIR}/kernel/drivers/chipdev.c
    ${CMAKE_SOURCE_DIR}/kernel/drivers/font.c
    ${CMAKE_SOURCE_DIR}/kernel/drivers/i2cdev.c
    ${CMAKE_SOURCE_DIR}/kernel/drivers/pwmdev.c
    ${CMAKE_SOURCE_DIR}/kernel/drivers/ram0.c
    ${CMAKE_SOURCE_DIR}/kernel/drivers/gpio.c
    ${CMAKE_SOURCE_DIR}/kernel/drivers/pins.c
    ${CMAKE_SOURCE_DIR}/kernel/block/bcache.c
    ${CMAKE_SOURCE_DIR}/kernel/block/block.c
    ${CMAKE_SOURCE_DIR}/kernel/drivers/i2c.c
    ${CMAKE_SOURCE_DIR}/kernel/drivers/kbc.c
    ${CMAKE_SOURCE_DIR}/kernel/drivers/keyboard.c
    ${CMAKE_SOURCE_DIR}/kernel/drivers/lcd.c
    ${CMAKE_SOURCE_DIR}/kernel/drivers/power.c
    ${CMAKE_SOURCE_DIR}/kernel/drivers/sd.c
    ${CMAKE_SOURCE_DIR}/kernel/drivers/uart_tty.c
    ${CMAKE_SOURCE_DIR}/kernel/fs/bootfs.c
    ${CMAKE_SOURCE_DIR}/kernel/fs/dev.c
    ${CMAKE_SOURCE_DIR}/kernel/fs/logdev.c
    ${CMAKE_SOURCE_DIR}/kernel/fs/pipe.c
    ${CMAKE_SOURCE_DIR}/kernel/fs/poll.c
    ${CMAKE_SOURCE_DIR}/kernel/fs/ext2.c
    ${CMAKE_SOURCE_DIR}/kernel/fs/fat.c
    ${CMAKE_SOURCE_DIR}/kernel/fs/journal.c
    ${CMAKE_SOURCE_DIR}/kernel/fs/txn.c
    ${CMAKE_SOURCE_DIR}/kernel/fs/procfs.c
    ${CMAKE_SOURCE_DIR}/kernel/fs/tmpfs.c
    ${CMAKE_SOURCE_DIR}/kernel/fs/vfs.c
    ${CMAKE_SOURCE_DIR}/kernel/tty/job.c
    ${CMAKE_SOURCE_DIR}/kernel/tty/pty.c
    ${CMAKE_SOURCE_DIR}/kernel/tty/rows.c
    ${CMAKE_SOURCE_DIR}/kernel/tty/tty.c
    ${CMAKE_SOURCE_DIR}/kernel/tty/fb.c
    ${CMAKE_SOURCE_DIR}/kernel/tty/vt.c
)

# The network: lwIP and the radio's driver come from the SDK's copies.
set(PIMIX_NET_SOURCES
    ${CMAKE_SOURCE_DIR}/kernel/net/socket.c
    ${CMAKE_SOURCE_DIR}/kernel/net/sys_arch.c
    ${CMAKE_SOURCE_DIR}/kernel/net/wifi.c
)

function(pimix_kernel_image target)
    target_sources(${target} PRIVATE ${PIMIX_KERNEL_SOURCES})
    target_include_directories(${target} PRIVATE ${CMAKE_SOURCE_DIR}/kernel ${CMAKE_SOURCE_DIR}/include
        ${PIMIX_BOARD_DIR})
    target_compile_options(${target} PRIVATE -Wall -Wextra)
    target_compile_definitions(${target} PRIVATE
        PIMIX_VERSION="${PIMIX_VERSION}"
        PICO_PANIC_FUNCTION=kpanic
        ${PIMIX_BOARD_DEFINITIONS}
        # the stack the SDK sets up becomes the stack of every interrupt handler
        PICO_STACK_SIZE=0x1000
        # kernel messages have no use for floating point, and without it nothing in the kernel
        # does arithmetic on doubles
        PICO_PRINTF_SUPPORT_FLOAT=0
        PICO_PRINTF_SUPPORT_EXPONENTIAL=0
    )
    if(PIMIX_MEASURE)
        target_compile_definitions(${target} PRIVATE PIMIX_MEASURE=1)
    endif()
    if(PIMIX_XIP_SETUP)
        target_compile_definitions(${target} PRIVATE PICO_EMBED_XIP_SETUP=1)
    endif()
    # The SDK's own double routines use the RP2350's double coprocessor, whose state the
    # context switch does not save.
    pico_set_double_implementation(${target} compiler)
    target_link_libraries(${target}
        pico_runtime
        pico_rand
        hardware_adc
        hardware_clocks
        hardware_dma
        hardware_gpio
        hardware_i2c
        hardware_irq
        hardware_pio
        hardware_powman
        hardware_pwm
        hardware_psram
        hardware_spi
        hardware_sync
        hardware_timer
        hardware_uart
        hardware_watchdog
        pico_bootrom
    )
    pico_add_extra_outputs(${target})
endfunction()

# Adds the parts that run programs to an image made with pimix_kernel_image().
function(pimix_kernel_processes target)
    target_sources(${target} PRIVATE ${PIMIX_PROCESS_SOURCES})
endfunction()

# Adds the network to an image made with pimix_kernel_processes().
function(pimix_kernel_network target)
    target_sources(${target} PRIVATE ${PIMIX_NET_SOURCES})
    target_include_directories(${target} PRIVATE ${CMAKE_SOURCE_DIR}/kernel/net)
    target_compile_definitions(${target} PRIVATE PIMIX_NETWORK=1)
    target_link_libraries(${target}
        pico_lwip_core
        pico_lwip_core4
        pico_lwip_api
        pico_lwip_netif
        cyw43_driver
        cyw43_driver_picow
        pico_cyw43_driver_headers
    )
endfunction()

add_executable(pimix kernel/main.c kernel/bootfs_image.S)
pimix_kernel_image(pimix)
pimix_kernel_processes(pimix)
pimix_kernel_network(pimix)
set_target_properties(pimix PROPERTIES OUTPUT_NAME ${PIMIX_IMAGE})
add_custom_command(TARGET pimix POST_BUILD
    COMMAND python3 ${CMAKE_SOURCE_DIR}/tools/memreport.py $<TARGET_FILE:pimix>
    VERBATIM)

pico_set_program_name(pimix "Pimix")
pico_set_program_version(pimix "${PIMIX_VERSION}")

# The C library for Pimix programs, with its headers, in a directory laid out like /usr.
set(PIMIX_SYSROOT ${CMAKE_BINARY_DIR}/sysroot)
if(NOT EXISTS ${CMAKE_SOURCE_DIR}/third_party/picolibc/meson.build)
    message(FATAL_ERROR "third_party/picolibc is missing; run third_party/fetch.sh")
endif()
add_custom_command(OUTPUT ${PIMIX_SYSROOT}/lib/libc.a
    COMMAND ${CMAKE_COMMAND} -E env BUILD_DIR=${CMAKE_BINARY_DIR}
            ${CMAKE_SOURCE_DIR}/lib/picolibc/build.sh
    DEPENDS ${CMAKE_SOURCE_DIR}/lib/picolibc/build.sh
            ${CMAKE_SOURCE_DIR}/third_party/patches/picolibc.patch
            ${CMAKE_SOURCE_DIR}/lib/picolibc/cross-pimix.txt
    COMMENT "Building picolibc for Pimix programs")
add_custom_target(pimix_libc DEPENDS ${PIMIX_SYSROOT}/lib/libc.a)

# The Pimix part of the C library, and the programs built with it.
file(GLOB_RECURSE PIMIX_LIB_SOURCES CONFIGURE_DEPENDS
    ${CMAKE_SOURCE_DIR}/lib/pimix/*.c ${CMAKE_SOURCE_DIR}/lib/pimix/*.S ${CMAKE_SOURCE_DIR}/lib/pimix/*.h
    ${CMAKE_SOURCE_DIR}/lib/pimix/pimix.ld ${CMAKE_SOURCE_DIR}/include/pimix/*.h)
add_custom_command(OUTPUT ${PIMIX_SYSROOT}/lib/libpimix.a
    COMMAND ${CMAKE_COMMAND} -E env BUILD_DIR=${CMAKE_BINARY_DIR}
            ${CMAKE_SOURCE_DIR}/lib/pimix/build.sh
    DEPENDS ${PIMIX_LIB_SOURCES} ${CMAKE_SOURCE_DIR}/lib/pimix/build.sh ${PIMIX_SYSROOT}/lib/libc.a
    COMMENT "Building the Pimix C library layer")
add_custom_target(pimix_lib DEPENDS ${PIMIX_SYSROOT}/lib/libpimix.a)
# Both targets have a rule for libc.a, and a parallel make would otherwise run the two at once
# in one picolibc build directory, which meson refuses.
add_dependencies(pimix_lib pimix_libc)

# pimix_program(<variable> <name> <source>... [HEADERS <header>...]) builds a Pimix program
# from C and assembly sources with tools/pimix-cc and puts the path of the executable in
# <variable>. A change to one of the headers builds it again. The file that goes into an image
# has no symbols; <name>.elf beside it keeps them for a debugger.
function(pimix_program variable name)
    cmake_parse_arguments(PARSE_ARGV 2 arg "" "" "HEADERS;OPTIONS")
    set(sources ${arg_UNPARSED_ARGUMENTS})
    set(output ${CMAKE_CURRENT_BINARY_DIR}/programs/${name})
    add_custom_command(OUTPUT ${output}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_CURRENT_BINARY_DIR}/programs
        COMMAND ${CMAKE_COMMAND} -E env PIMIX_SYSROOT=${PIMIX_SYSROOT}
                ${CMAKE_SOURCE_DIR}/tools/pimix-cc -Os -Wall -Wextra ${arg_OPTIONS} -o ${output}.elf ${sources}
        COMMAND arm-none-eabi-strip -o ${output} ${output}.elf
        # the targets as well as their files, because a rule for a file reaches only as far as
        # the directory it was written in, and programs are built from other directories
        DEPENDS ${sources} ${arg_HEADERS} pimix_lib pimix_libc ${PIMIX_SYSROOT}/lib/libpimix.a
                ${PIMIX_SYSROOT}/lib/libc.a ${CMAKE_SOURCE_DIR}/tools/pimix-cc
        VERBATIM)
    set(${variable} ${output} PARENT_SCOPE)
endfunction()

# The files the system starts with, which the kernel image carries.
add_subdirectory(user)

# What goes on the SD card, laid out in build/card as Pimix sees the card, so that it can also be
# unpacked over the root of a running system: the UF2 in mnt/fat, and in mnt/sd the compiler that
# runs on Pimix, with the headers and libraries it needs, the programs that user/on-card lists and
# the manual pages. The compiler is 1.8 MB, which the kernel image has no room for. Which of sbase's
# pages go there depends on which of its utilities were built, so the archive of the system's files
# is made first.
set(PIMIX_CARD ${CMAKE_BINARY_DIR}/card)
add_custom_target(pimix_card_tree
    COMMAND ${CMAKE_COMMAND} -E env PIMIX_SYSROOT=${PIMIX_SYSROOT}
            ${CMAKE_SOURCE_DIR}/user/cc/build.sh ${CMAKE_BINARY_DIR}/cc ${PIMIX_CARD}/mnt/sd
    COMMAND ${CMAKE_COMMAND} -E rm -rf ${PIMIX_CARD}/mnt/sd/usr/bin ${PIMIX_CARD}/mnt/fat
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${PIMIX_BOOTFS_STAGE}-card/bin ${PIMIX_CARD}/mnt/sd/usr/bin
    COMMAND ${CMAKE_SOURCE_DIR}/user/man/install.sh ${PIMIX_CARD}/mnt/sd ${CMAKE_BINARY_DIR}/user/sbase/bin
    COMMAND ${CMAKE_COMMAND} -E make_directory ${PIMIX_CARD}/mnt/fat/pico2-apps ${PIMIX_CARD}/mnt/sd/home ${PIMIX_CARD}/mnt/sd/var
    COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_BINARY_DIR}/${PIMIX_IMAGE}.uf2 ${PIMIX_CARD}/mnt/fat/pico2-apps
    DEPENDS pimix pimix_lib pimix_libc pimix_bootfs
    COMMENT "Building the C compiler and laying out the files for the SD card"
    VERBATIM)
set_source_files_properties(kernel/bootfs_image.S PROPERTIES
    OBJECT_DEPENDS "${PIMIX_BOOTFS}"
    COMPILE_OPTIONS "-Wa,-I${CMAKE_BINARY_DIR}/user")
add_dependencies(pimix pimix_bootfs)

add_subdirectory(tests/kernel)
add_subdirectory(tests/proc)
add_subdirectory(tests/system)

option(PIMIX_TRIALS "Build the phase 0 trial firmware under trials/" ON)
if(PIMIX_TRIALS AND PIMIX_BOARD_HAS_PSRAM)
    add_subdirectory(trials/pic)
    add_subdirectory(trials/bench)
endif()
