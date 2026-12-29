# Running position-independent programs from flash and from PSRAM. The test program is built
# outside the SDK's build rules, because it is a Pimix program and not part of the firmware that
# carries it.

set(USER_FLAGS
    -mcpu=cortex-m33 -mthumb -mfloat-abi=softfp -mfpu=fpv5-sp-d16
    -ffreestanding -fno-short-enums -Wall -Wextra
    -fPIE -msingle-pic-base -mpic-register=r9 -mno-pic-data-is-text-relative
)
set(USER_LINK_FLAGS
    -nostdlib -pie
    -Wl,--no-dynamic-linker -Wl,--no-enum-size-warning
    -Wl,-z,max-page-size=16 -Wl,-z,common-page-size=16
    -T ${CMAKE_CURRENT_LIST_DIR}/user.ld
)
set(PROBE_SOURCES
    ${CMAKE_CURRENT_LIST_DIR}/start.S
    ${CMAKE_CURRENT_LIST_DIR}/probe.c
    ${CMAKE_CURRENT_LIST_DIR}/probe_lib.c
)

set(PROBE_ELFS)
foreach(LEVEL O0 O2 Os)
    set(ELF ${CMAKE_CURRENT_BINARY_DIR}/probe_${LEVEL}.elf)
    add_custom_command(OUTPUT ${ELF}
        COMMAND ${CMAKE_C_COMPILER} ${USER_FLAGS} -${LEVEL} ${USER_LINK_FLAGS}
                ${PROBE_SOURCES} -lgcc -o ${ELF}
        DEPENDS ${PROBE_SOURCES} ${CMAKE_CURRENT_LIST_DIR}/probe.h ${CMAKE_CURRENT_LIST_DIR}/user.ld
        VERBATIM)
    list(APPEND PROBE_ELFS ${ELF})
endforeach()

set(LIBC_PROBE_SOURCES
    ${CMAKE_CURRENT_LIST_DIR}/start.S
    ${CMAKE_CURRENT_LIST_DIR}/probe_libc.c
    ${CMAKE_CURRENT_LIST_DIR}/sys_stubs.c
    ${CMAKE_SOURCE_DIR}/lib/pimix/malloc.c
)
foreach(LEVEL O2 Os)
    set(ELF ${CMAKE_CURRENT_BINARY_DIR}/probe_libc_${LEVEL}.elf)
    add_custom_command(OUTPUT ${ELF}
        COMMAND ${CMAKE_C_COMPILER} ${USER_FLAGS} -${LEVEL} ${USER_LINK_FLAGS}
                -isystem ${PIMIX_SYSROOT}/include -L${PIMIX_SYSROOT}/lib
                ${LIBC_PROBE_SOURCES} -Wl,--start-group -lc -lgcc -Wl,--end-group -o ${ELF}
        DEPENDS ${LIBC_PROBE_SOURCES} ${CMAKE_CURRENT_LIST_DIR}/user.ld
                pimix_libc ${PIMIX_SYSROOT}/lib/libc.a
        VERBATIM)
    list(APPEND PROBE_ELFS ${ELF})
endforeach()

# Trial B: the same test program compiled by the tinycc fork, when it has been built in
# third_party/tinycc, and linked by the GNU linker so that the trial loader can run it.
set(TCC ${CMAKE_SOURCE_DIR}/third_party/tinycc/armv8m-tcc)
if(EXISTS ${TCC})
    set(TCC_FLAGS -ccompat -O1 -fpic -mpic-data-is-text-relative
        -mfloat-abi=softfp -mfpu=fpv5-sp-d16 -nostdinc -nostdlib)
    set(ELF ${CMAKE_CURRENT_BINARY_DIR}/probe_tcc.elf)
    add_custom_command(OUTPUT ${ELF}
        COMMAND ${TCC} ${TCC_FLAGS} -c ${CMAKE_CURRENT_LIST_DIR}/probe.c -o probe_tcc.o
        COMMAND ${TCC} ${TCC_FLAGS} -c ${CMAKE_CURRENT_LIST_DIR}/probe_lib.c -o probe_lib_tcc.o
        COMMAND ${CMAKE_C_COMPILER} ${USER_FLAGS} -Os -nostdlib -pie
                -Wl,--no-dynamic-linker -Wl,--no-enum-size-warning
                -Wl,-z,max-page-size=16 -Wl,-z,common-page-size=16
                -T ${CMAKE_CURRENT_LIST_DIR}/user_tcc.ld
                ${CMAKE_CURRENT_LIST_DIR}/start.S ${CMAKE_CURRENT_LIST_DIR}/tcc_shim.c
                probe_tcc.o probe_lib_tcc.o -lgcc -o ${ELF}
        DEPENDS ${PROBE_SOURCES} ${CMAKE_CURRENT_LIST_DIR}/probe.h ${TCC}
                ${CMAKE_CURRENT_LIST_DIR}/user_tcc.ld ${CMAKE_CURRENT_LIST_DIR}/tcc_shim.c
        VERBATIM)
    list(APPEND PROBE_ELFS ${ELF})
    set(TRIAL_TCC 1)
endif()

add_executable(trial_pic
    main.c
    ${CMAKE_SOURCE_DIR}/kernel/core/elf.c
    entry.S
    blobs.S
)
set_source_files_properties(blobs.S PROPERTIES
    OBJECT_DEPENDS "${PROBE_ELFS}"
    COMPILE_OPTIONS "-Wa,-I${CMAKE_CURRENT_BINARY_DIR}")

pimix_kernel_image(trial_pic)
if(TRIAL_TCC)
    target_compile_definitions(trial_pic PRIVATE TRIAL_TCC=1)
endif()
