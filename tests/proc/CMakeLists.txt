# The firmware that tests processes and system calls: a kernel task starts the programs
# under user/, which are carried in the image, and checks how each one ends.

set(TEST_PROGRAMS hello args regs heap crash)
set(TEST_PROGRAM_FILES)
foreach(name ${TEST_PROGRAMS})
    set(sources ${CMAKE_CURRENT_LIST_DIR}/user/${name}.c)
    if(EXISTS ${CMAKE_CURRENT_LIST_DIR}/user/${name}_asm.S)
        list(APPEND sources ${CMAKE_CURRENT_LIST_DIR}/user/${name}_asm.S)
    endif()
    pimix_program(file ${name} ${sources})
    list(APPEND TEST_PROGRAM_FILES ${file})
endforeach()

add_executable(proc_test main.c blobs.S)
set_source_files_properties(blobs.S PROPERTIES
    OBJECT_DEPENDS "${TEST_PROGRAM_FILES}"
    COMPILE_OPTIONS "-Wa,-I${CMAKE_CURRENT_BINARY_DIR}/programs")
pimix_kernel_image(proc_test)
pimix_kernel_processes(proc_test)
target_compile_definitions(proc_test PRIVATE PIMIX_SELFTEST_SYSCALL=1)
