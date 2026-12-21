# The system as it is shipped, with the programs and scripts added to its files that the tests
# of the whole system run from its shell.

pimix_program(CRASH_FILE crash
    ${CMAKE_SOURCE_DIR}/tests/proc/user/crash.c ${CMAKE_SOURCE_DIR}/tests/proc/user/crash_asm.S)

pimix_program(CALLS_FILE calls ${CMAKE_CURRENT_LIST_DIR}/user/calls.c)
pimix_program(SOCKETS_FILE sockets ${CMAKE_CURRENT_LIST_DIR}/user/sockets.c)
pimix_program(HOG_FILE hog ${CMAKE_CURRENT_LIST_DIR}/user/hog.c)

file(GLOB SH_CASES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/sh/cases/*)
set(ADDS --add bin/crash=${CRASH_FILE} --add bin/calls=${CALLS_FILE} --add bin/sockets=${SOCKETS_FILE} --add bin/hog=${HOG_FILE})
foreach(case ${SH_CASES})
    get_filename_component(name ${case} NAME)
    list(APPEND ADDS --add test/sh/${name}=${case})
endforeach()

set(ARCHIVE ${CMAKE_CURRENT_BINARY_DIR}/bootfs.img)
add_custom_command(OUTPUT ${ARCHIVE}
    COMMAND ${CMAKE_SOURCE_DIR}/tools/mkbootfs -o ${ARCHIVE} ${PIMIX_BOOTFS_DIRECTORIES} ${ADDS}
            ${PIMIX_BOOTFS_STAGE}
    DEPENDS ${PIMIX_BOOTFS} pimix_bootfs ${CRASH_FILE} ${CALLS_FILE} ${SOCKETS_FILE} ${HOG_FILE} ${SH_CASES}
            ${CMAKE_SOURCE_DIR}/tools/mkbootfs
    VERBATIM)

add_executable(system_test ${CMAKE_SOURCE_DIR}/kernel/main.c ${CMAKE_SOURCE_DIR}/kernel/bootfs_image.S)
set_source_files_properties(${CMAKE_SOURCE_DIR}/kernel/bootfs_image.S PROPERTIES
    OBJECT_DEPENDS "${ARCHIVE}"
    COMPILE_OPTIONS "-Wa,-I${CMAKE_CURRENT_BINARY_DIR}")
pimix_kernel_image(system_test)
pimix_kernel_processes(system_test)
pimix_kernel_network(system_test)
target_compile_definitions(system_test PRIVATE PIMIX_TEST_DEVICES=1)
