# The firmware that tests processes and system calls: a kernel task starts the programs
# under user/, which are carried in the image, and checks how each one ends.

set(TEST_PROGRAMS hello args regs heap copy crash files spawn show signals ids)
# these allocate as much as 64 KB, whatever the board gives a program that does not ask
set(LARGE_PROGRAMS heap files spawn)
set(TEST_PROGRAM_FILES)
set(TEST_ARCHIVE_ADDS)
foreach(name ${TEST_PROGRAMS})
    set(sources ${CMAKE_CURRENT_LIST_DIR}/user/${name}.c)
    if(EXISTS ${CMAKE_CURRENT_LIST_DIR}/user/${name}_asm.S)
        list(APPEND sources ${CMAKE_CURRENT_LIST_DIR}/user/${name}_asm.S)
    endif()
    pimix_program(file ${name} ${sources})
    if(name IN_LIST LARGE_PROGRAMS)
        # tools/chmem changes a file in place, so it works on a copy
        set(sized ${CMAKE_CURRENT_BINARY_DIR}/sized/${name})
        add_custom_command(OUTPUT ${sized}
            COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_CURRENT_BINARY_DIR}/sized
            COMMAND ${CMAKE_COMMAND} -E copy ${file} ${sized}
            COMMAND ${CMAKE_SOURCE_DIR}/tools/chmem 64K ${sized}
            DEPENDS ${file} ${CMAKE_SOURCE_DIR}/tools/chmem
            VERBATIM)
        set(file ${sized})
    endif()
    list(APPEND TEST_PROGRAM_FILES ${file})
    list(APPEND TEST_ARCHIVE_ADDS --add bin/${name}=${file})
endforeach()

# The same programs as files under /bin, with what is under root/, for the tests that start
# programs by path.
file(GLOB_RECURSE TEST_ROOT_FILES CONFIGURE_DEPENDS LIST_DIRECTORIES true ${CMAKE_CURRENT_LIST_DIR}/root/*)
set(TEST_ARCHIVE ${CMAKE_CURRENT_BINARY_DIR}/programs/bootfs.img)
add_custom_command(OUTPUT ${TEST_ARCHIVE}
    COMMAND ${CMAKE_SOURCE_DIR}/tools/mkbootfs -o ${TEST_ARCHIVE} ${TEST_ARCHIVE_ADDS}
            ${CMAKE_CURRENT_LIST_DIR}/root
    DEPENDS ${TEST_PROGRAM_FILES} ${TEST_ROOT_FILES} ${CMAKE_SOURCE_DIR}/tools/mkbootfs
    VERBATIM)

add_executable(proc_test main.c blobs.S)
set_source_files_properties(blobs.S PROPERTIES
    OBJECT_DEPENDS "${TEST_PROGRAM_FILES};${TEST_ARCHIVE}"
    COMPILE_OPTIONS "-Wa,-I${CMAKE_CURRENT_BINARY_DIR}/sized,-I${CMAKE_CURRENT_BINARY_DIR}/programs")
pimix_kernel_image(proc_test)
pimix_kernel_processes(proc_test)
target_compile_definitions(proc_test PRIVATE PIMIX_SELFTEST_SYSCALL=1)
