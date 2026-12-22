# What the system starts with: init, the shell, the utilities and the files under root/, packed
# into the archive that the kernel image carries.

file(GLOB SH_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_LIST_DIR}/sh/*.c)
file(GLOB SH_HEADERS CONFIGURE_DEPENDS ${CMAKE_CURRENT_LIST_DIR}/sh/*.h)
pimix_program(SH_FILE sh ${SH_SOURCES} HEADERS ${SH_HEADERS})
pimix_program(INIT_FILE init ${CMAKE_CURRENT_LIST_DIR}/init/init.c)

# The editor holds the whole of the file being edited in its heap.
pimix_program(KILO_FILE kilo ${CMAKE_CURRENT_LIST_DIR}/kilo/kilo.c)
set(KILO_SIZED ${CMAKE_CURRENT_BINARY_DIR}/sized/kilo)
add_custom_command(OUTPUT ${KILO_SIZED}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_CURRENT_BINARY_DIR}/sized
    COMMAND ${CMAKE_COMMAND} -E copy ${KILO_FILE} ${KILO_SIZED}
    COMMAND ${CMAKE_SOURCE_DIR}/tools/chmem 1M ${KILO_SIZED}
    DEPENDS ${KILO_FILE} ${CMAKE_SOURCE_DIR}/tools/chmem
    VERBATIM)

# Pimix's own small programs, each of one source file. Some are given more memory than most:
# fsck.ext2 keeps a bit for every block and a byte for every inode, which comes to 2 MB for a
# file system of 40 GB; mkfs.ext2 keeps 32 bytes for every group of blocks; ld keeps every
# object file it links and the index of every library, ar the whole of an archive, more the
# whole of the text it shows, so that it can go back through it, and man a page's tables and
# macros, and the files and macros it is reading within each other.
file(GLOB BIN_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_LIST_DIR}/bin/*.c)
file(GLOB BIN_HEADERS CONFIGURE_DEPENDS ${CMAKE_CURRENT_LIST_DIR}/bin/*.h)
set(BIN_MEMORY_fsck.ext2 2M)
set(BIN_MEMORY_mkfs.ext2 128K)
set(BIN_MEMORY_ld 1M)
set(BIN_MEMORY_ar 1M)
set(BIN_MEMORY_more 512K)
set(BIN_MEMORY_man 256K)
set(BIN_FILES)
foreach(source ${BIN_SOURCES})
    # a program's name may have a dot of its own, as mkfs.ext2 has
    get_filename_component(name ${source} NAME_WLE)
    pimix_program(file ${name} ${source} HEADERS ${BIN_HEADERS})
    if(DEFINED BIN_MEMORY_${name})
        set(sized ${CMAKE_CURRENT_BINARY_DIR}/sized/${name})
        add_custom_command(OUTPUT ${sized}
            COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_CURRENT_BINARY_DIR}/sized
            COMMAND ${CMAKE_COMMAND} -E copy ${file} ${sized}
            COMMAND ${CMAKE_SOURCE_DIR}/tools/chmem ${BIN_MEMORY_${name}} ${sized}
            DEPENDS ${file} ${CMAKE_SOURCE_DIR}/tools/chmem
            VERBATIM)
        set(file ${sized})
    endif()
    list(APPEND BIN_FILES ${file})
endforeach()

# The shell needs more room than most programs for the commands it has read and the depth to
# which they nest. tools/chmem changes the file in place, so it works on a copy of its own.
set(SH_SIZED ${CMAKE_CURRENT_BINARY_DIR}/sized/sh)
add_custom_command(OUTPUT ${SH_SIZED}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_CURRENT_BINARY_DIR}/sized
    COMMAND ${CMAKE_COMMAND} -E copy ${SH_FILE} ${SH_SIZED}
    COMMAND ${CMAKE_SOURCE_DIR}/tools/chmem 128K ${SH_SIZED}
    DEPENDS ${SH_FILE} ${CMAKE_SOURCE_DIR}/tools/chmem
    VERBATIM)

if(NOT EXISTS ${CMAKE_SOURCE_DIR}/third_party/sbase/libutil/eprintf.c)
    message(FATAL_ERROR "third_party/sbase is missing; run third_party/fetch.sh")
endif()
file(GLOB_RECURSE SBASE_SOURCES CONFIGURE_DEPENDS
    ${CMAKE_SOURCE_DIR}/third_party/sbase/*.c ${CMAKE_SOURCE_DIR}/third_party/sbase/*.h)
set(SBASE_DIR ${CMAKE_CURRENT_BINARY_DIR}/sbase)
set(SBASE_STAMP ${SBASE_DIR}/built)
add_custom_command(OUTPUT ${SBASE_STAMP}
    COMMAND ${CMAKE_COMMAND} -E env PIMIX_SYSROOT=${PIMIX_SYSROOT}
            ${CMAKE_CURRENT_LIST_DIR}/sbase/build.sh ${SBASE_DIR}
    COMMAND ${CMAKE_COMMAND} -E touch ${SBASE_STAMP}
    DEPENDS ${SBASE_SOURCES} ${CMAKE_CURRENT_LIST_DIR}/sbase/build.sh
            pimix_lib pimix_libc ${PIMIX_SYSROOT}/lib/libpimix.a ${PIMIX_SYSROOT}/lib/libc.a
            ${CMAKE_SOURCE_DIR}/tools/pimix-cc
    COMMENT "Building the sbase utilities for Pimix"
    VERBATIM)

# One directory with everything that goes under /bin, so that the archive tool takes whatever
# utilities were built without a list of them here.
set(STAGE ${CMAKE_CURRENT_BINARY_DIR}/stage)
file(GLOB_RECURSE ROOT_FILES CONFIGURE_DEPENDS LIST_DIRECTORIES true ${CMAKE_CURRENT_LIST_DIR}/root/*)
set(PIMIX_BOOTFS ${CMAKE_CURRENT_BINARY_DIR}/bootfs.img)
# git keeps no empty directories, so these are made when the archive is
set(EMPTY_DIRECTORIES --dir dev --dir home --dir mnt/fat --dir mnt/ram --dir mnt/sd --dir proc=555 --dir root=700 --dir tmp=1777
    --dir usr --dir var
    # only root reads the passwords, and these two programs act as root for whoever runs them
    --mode etc/shadow=600 --mode bin/su=4755 --mode bin/passwd=4755)
add_custom_command(OUTPUT ${PIMIX_BOOTFS}
    COMMAND ${CMAKE_CURRENT_LIST_DIR}/stage.sh ${STAGE} ${CMAKE_CURRENT_LIST_DIR}/root
            ${SBASE_DIR}/bin ${SH_SIZED} ${KILO_SIZED} ${INIT_FILE} ${BIN_FILES}
    COMMAND ${CMAKE_SOURCE_DIR}/tools/mkbootfs -o ${PIMIX_BOOTFS} ${EMPTY_DIRECTORIES} ${STAGE}
    DEPENDS ${SH_SIZED} ${KILO_SIZED} ${INIT_FILE} ${BIN_FILES} ${SBASE_STAMP} ${ROOT_FILES} ${CMAKE_CURRENT_LIST_DIR}/stage.sh
            ${CMAKE_SOURCE_DIR}/tools/mkbootfs
    VERBATIM)
add_custom_target(pimix_bootfs DEPENDS ${PIMIX_BOOTFS})
set(PIMIX_BOOTFS ${PIMIX_BOOTFS} PARENT_SCOPE)
# for an image that adds files of its own to these
set(PIMIX_BOOTFS_STAGE ${STAGE} PARENT_SCOPE)
set(PIMIX_BOOTFS_DIRECTORIES ${EMPTY_DIRECTORIES} PARENT_SCOPE)
