# What the system starts with: init, the shell, the utilities and the files under root/, packed
# into the archive that the kernel image carries.

file(GLOB SH_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_LIST_DIR}/sh/*.c)
file(GLOB SH_HEADERS CONFIGURE_DEPENDS ${CMAKE_CURRENT_LIST_DIR}/sh/*.h)
pimix_program(SH_FILE sh ${SH_SOURCES} HEADERS ${SH_HEADERS})
pimix_program(INIT_FILE init ${CMAKE_CURRENT_LIST_DIR}/init/init.c HEADERS ${CMAKE_CURRENT_LIST_DIR}/bin/clockfile.h)
pimix_program(KILO_FILE kilo ${CMAKE_CURRENT_LIST_DIR}/kilo/kilo.c)
file(GLOB VI_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_LIST_DIR}/vi/*.c)
pimix_program(VI_FILE vi ${VI_SOURCES} HEADERS ${CMAKE_CURRENT_LIST_DIR}/vi/vi.h
    # it prints no fractions, for which printf would be 6 KB larger
    OPTIONS -Wl,--defsym=vfprintf=__i_vfprintf)

# Lua, whose prompt uses the shell's line editor.
set(LUA ${CMAKE_SOURCE_DIR}/third_party/lua)
if(NOT EXISTS ${LUA}/lua.c)
    message(FATAL_ERROR "third_party/lua is missing; run third_party/fetch.sh")
endif()
file(GLOB LUA_SOURCES CONFIGURE_DEPENDS ${LUA}/*.c)
# one is all the others together, and one is for Lua's authors to test it with
list(FILTER LUA_SOURCES EXCLUDE REGEX "/(onelua|ltests)\\.c$")
set(LUA_DIR ${CMAKE_CURRENT_LIST_DIR}/lua)
pimix_program(LUA_FILE lua ${LUA_SOURCES} ${LUA_DIR}/prompt.c ${LUA_DIR}/heap.c
    ${CMAKE_CURRENT_LIST_DIR}/sh/edit.c ${CMAKE_CURRENT_LIST_DIR}/sh/history.c ${CMAKE_CURRENT_LIST_DIR}/sh/util.c
    HEADERS ${LUA_DIR}/pimix.h ${SH_HEADERS}
    OPTIONS -O2 -DLUA_USE_POSIX -D_longjmp=longjmp -D_setjmp=setjmp -DLUA_USER_H=<pimix.h>
            # as many as fit in the memory it has, so that endless recursion is an error for the script to see
            -DLUAI_MAXSTACK=20000
            -I${LUA_DIR} -I${LUA} -Wl,--wrap=sbrk -lm)

# Encrypted connections, with Mbed TLS.
set(MBEDTLS ${CMAKE_SOURCE_DIR}/third_party/mbedtls)
if(NOT EXISTS ${MBEDTLS}/library/ssl_tls.c)
    message(FATAL_ERROR "third_party/mbedtls is missing; run third_party/fetch.sh")
endif()
file(GLOB MBEDTLS_SOURCES CONFIGURE_DEPENDS ${MBEDTLS}/library/*.c)
# these are for systems with other ways to reach the network, files and memory
list(FILTER MBEDTLS_SOURCES EXCLUDE REGEX "/(net_sockets|timing|threading|memory_buffer_alloc|psa_its_file)\\.c$")
pimix_program(TLS_FILE tls ${CMAKE_CURRENT_LIST_DIR}/tls/tls.c ${MBEDTLS_SOURCES}
    HEADERS ${CMAKE_CURRENT_LIST_DIR}/tls/config.h ${CMAKE_CURRENT_LIST_DIR}/bin/netutil.h
    # the quicker code is worth its 18 KB here: a connection takes seconds
    OPTIONS -O2 -isystem ${MBEDTLS}/include -isystem ${MBEDTLS}/library -I${CMAKE_CURRENT_LIST_DIR}/tls
            -DMBEDTLS_CONFIG_FILE=<config.h>)
set(AUTHORITIES ${CMAKE_SOURCE_DIR}/third_party/cacert.pem)
if(NOT EXISTS ${AUTHORITIES})
    message(FATAL_ERROR "third_party/cacert.pem is missing; run third_party/fetch.sh")
endif()

# Dropbear's ssh client, its server and its maker of keys, as one program, and its scp.
set(DROPBEAR ${CMAKE_SOURCE_DIR}/third_party/dropbear)
if(NOT EXISTS ${DROPBEAR}/src/cli-main.c)
    message(FATAL_ERROR "third_party/dropbear is missing; run third_party/fetch.sh")
endif()
file(GLOB_RECURSE DROPBEAR_SOURCES CONFIGURE_DEPENDS ${DROPBEAR}/src/*.[ch] ${DROPBEAR}/libtom*/*.[ch])
file(GLOB_RECURSE SSH_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_LIST_DIR}/ssh/*)
set(SSH_DIR ${CMAKE_CURRENT_BINARY_DIR}/ssh)
set(SSH_PROGRAMS ${SSH_DIR}/ssh ${SSH_DIR}/scp)
add_custom_command(OUTPUT ${SSH_PROGRAMS}
    COMMAND ${CMAKE_COMMAND} -E env PIMIX_SYSROOT=${PIMIX_SYSROOT} ${CMAKE_CURRENT_LIST_DIR}/ssh/build.sh ${SSH_DIR}
    DEPENDS ${DROPBEAR_SOURCES} ${SSH_SOURCES} pimix_lib pimix_libc ${PIMIX_SYSROOT}/lib/libpimix.a
            ${PIMIX_SYSROOT}/lib/libc.a ${CMAKE_SOURCE_DIR}/tools/pimix-cc
    COMMENT "Building ssh and scp for Pimix"
    VERBATIM)

# The check of a file system writes its journal back with the kernel's code for that.
set(FSCK_SHARED ${CMAKE_SOURCE_DIR}/kernel/fs/journal.c ${CMAKE_SOURCE_DIR}/kernel/core/crc.c)
pimix_program(FSCK_FILE fsck.ext2 ${CMAKE_CURRENT_LIST_DIR}/bin/fsck.ext2.c ${FSCK_SHARED}
    HEADERS ${CMAKE_CURRENT_LIST_DIR}/bin/ext2.h ${CMAKE_SOURCE_DIR}/kernel/fs/journal.h
            ${CMAKE_SOURCE_DIR}/kernel/core/crc.h
    OPTIONS -I${CMAKE_SOURCE_DIR}/kernel)

# What makes one puts the kernel's checksums on it.
pimix_program(MKFS_FILE mkfs.ext2 ${CMAKE_CURRENT_LIST_DIR}/bin/mkfs.ext2.c ${CMAKE_SOURCE_DIR}/kernel/core/crc.c
    HEADERS ${CMAKE_CURRENT_LIST_DIR}/bin/ext2.h ${CMAKE_SOURCE_DIR}/kernel/fs/journal_disk.h
            ${CMAKE_SOURCE_DIR}/kernel/core/crc.h
    OPTIONS -I${CMAKE_SOURCE_DIR}/kernel)

# Pimix's other small programs, each of one source file.
file(GLOB BIN_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_LIST_DIR}/bin/*.c)
file(GLOB BIN_HEADERS CONFIGURE_DEPENDS ${CMAKE_CURRENT_LIST_DIR}/bin/*.h)
set(BIN_FILES)
foreach(source ${BIN_SOURCES})
    # a program's name may have a dot of its own, as mkfs.ext2 has
    get_filename_component(name ${source} NAME_WLE)
    if(name IN_LIST PIMIX_LEFT_OUT OR name MATCHES "^(fsck|mkfs)[.]ext2$")
        continue()
    endif()
    pimix_program(file ${name} ${source} HEADERS ${BIN_HEADERS})
    list(APPEND BIN_FILES ${file})
endforeach()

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
    DEPENDS ${SBASE_SOURCES} ${CMAKE_CURRENT_LIST_DIR}/sbase/build.sh ${CMAKE_CURRENT_LIST_DIR}/sbase/colour.c
            ${CMAKE_CURRENT_LIST_DIR}/sbase/sums.c
            pimix_lib pimix_libc ${PIMIX_SYSROOT}/lib/libpimix.a ${PIMIX_SYSROOT}/lib/libc.a
            ${CMAKE_SOURCE_DIR}/tools/pimix-cc
    COMMENT "Building the sbase utilities for Pimix"
    VERBATIM)

# One directory with everything that goes under /bin, so that the archive tool takes whatever
# utilities were built without a list of them here.
set(STAGE ${CMAKE_CURRENT_BINARY_DIR}/stage)
# files under a board's own root/ take the place of those under root/ here
file(GLOB_RECURSE ROOT_FILES CONFIGURE_DEPENDS LIST_DIRECTORIES true ${CMAKE_CURRENT_LIST_DIR}/root/*
    ${PIMIX_BOARD_DIR}/root/* ${CMAKE_CURRENT_LIST_DIR}/scripts/*)
set(PIMIX_BOOTFS ${CMAKE_CURRENT_BINARY_DIR}/bootfs.img)
# git keeps no empty directories, so these are made when the archive is
set(EMPTY_DIRECTORIES --dir dev --dir home --dir mnt/fat --dir mnt/ram --dir mnt/sd --dir proc=555 --dir root=700 --dir tmp=1777
    --dir usr --dir var
    # only root reads the passwords, and these two programs act as root for whoever runs them
    --mode etc/shadow=600 --mode bin/su=4755 --mode bin/passwd=4755)
add_custom_command(OUTPUT ${PIMIX_BOOTFS}
    COMMAND ${CMAKE_CURRENT_LIST_DIR}/stage.sh ${STAGE} ${CMAKE_CURRENT_LIST_DIR}/root ${PIMIX_BOARD_DIR}
            ${SBASE_DIR}/bin ${SH_FILE} ${KILO_FILE} ${VI_FILE} ${LUA_FILE} ${INIT_FILE} ${TLS_FILE} ${SSH_PROGRAMS} ${FSCK_FILE} ${MKFS_FILE}
            ${BIN_FILES}
    COMMAND ${CMAKE_SOURCE_DIR}/tools/mkbootfs -o ${PIMIX_BOOTFS} ${EMPTY_DIRECTORIES} ${STAGE}
    DEPENDS ${SH_FILE} ${KILO_FILE} ${VI_FILE} ${LUA_FILE} ${INIT_FILE} ${TLS_FILE} ${AUTHORITIES} ${SSH_PROGRAMS} ${FSCK_FILE} ${MKFS_FILE} ${BIN_FILES} ${SBASE_STAMP} ${ROOT_FILES} ${CMAKE_CURRENT_LIST_DIR}/stage.sh
            ${CMAKE_CURRENT_LIST_DIR}/on-card ${PIMIX_BOARD_DIR}/memory ${PIMIX_BOARD_DIR}/board.cmake ${CMAKE_SOURCE_DIR}/tools/chmem ${CMAKE_SOURCE_DIR}/tools/mkbootfs
    VERBATIM)
add_custom_target(pimix_bootfs DEPENDS ${PIMIX_BOOTFS})
set(PIMIX_BOOTFS ${PIMIX_BOOTFS} PARENT_SCOPE)
# for an image that adds files of its own to these
set(PIMIX_BOOTFS_STAGE ${STAGE} PARENT_SCOPE)
set(PIMIX_BOOTFS_DIRECTORIES ${EMPTY_DIRECTORIES} PARENT_SCOPE)
