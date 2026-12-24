// What Dropbear would find out with its configure script, which this takes the place of.
#ifndef PIMIX_SSH_CONFIG_H
#define PIMIX_SSH_CONFIG_H

#define _GNU_SOURCE

#define BUNDLED_LIBTOM 1
#define DROPBEAR_FUZZ 0
#define DISABLE_ZLIB 1
#define DISABLE_PAM 1
// see pimix.c
#define openlog pimix_openlog

// there is no record of who is logged in
#define DISABLE_LASTLOG 1
#define DISABLE_PUTUTLINE 1
#define DISABLE_PUTUTXLINE 1
#define DISABLE_UTMP 1
#define DISABLE_UTMPX 1
#define DISABLE_WTMP 1
#define DISABLE_WTMPX 1

#define HAVE_BASENAME 1
#define HAVE_CLOCK_GETTIME 1
#define HAVE_CONST_GAI_STRERROR_PROTO 1
#define HAVE_CRYPT 1
#define HAVE_CRYPT_H 1
#define HAVE_DECL_HTOLE64 1
#define HAVE_ENDIAN_H 1
#define HAVE_EXPLICIT_BZERO 1
#define HAVE_FREEADDRINFO 1
#define HAVE_GAI_STRERROR 1
#define HAVE_GETADDRINFO 1
#define HAVE_GETPASS 1
#define HAVE_INTTYPES_H 1
#define HAVE_LIBGEN_H 1
#define HAVE_NETDB_H 1
#define HAVE_NETINET_IN_H 1
#define HAVE_NETINET_TCP_H 1
#define HAVE_OPENPTY 1
#define HAVE_PATHS_H 1
#define HAVE_PTY_H 1
#define HAVE_PUTENV 1
#define HAVE_STATIC_ASSERT 1
#define HAVE_STDINT_H 1
#define HAVE_STDIO_H 1
#define HAVE_STDLIB_H 1
#define HAVE_STRINGS_H 1
#define HAVE_STRING_H 1
#define HAVE_STRLCAT 1
#define HAVE_STRLCPY 1
#define HAVE_STRUCT_ADDRINFO 1
#define HAVE_STRUCT_SOCKADDR_STORAGE 1
#define HAVE_STRUCT_SOCKADDR_STORAGE_SS_FAMILY 1
#define HAVE_SYS_ENDIAN_H 1
#define HAVE_SYS_STAT_H 1
#define HAVE_SYS_TYPES_H 1
#define HAVE_SYS_WAIT_H 1
#define HAVE_UINT16_T 1
#define HAVE_UINT32_T 1
#define HAVE_UINT8_T 1
#define HAVE_UNDERSCORE_STATIC_ASSERT 1
#define HAVE_SETRESGID 1
#define HAVE_UNISTD_H 1
#define HAVE_U_INT16_T 1
#define HAVE_U_INT32_T 1
#define HAVE_U_INT8_T 1
#define STDC_HEADERS 1

// Pimix does not look up the name of an address, and this is as if there were none.
#define gethostbyaddr(address, size, family) NULL

// These are in pimix.c.
char *pimix_password(const char *user);
char *pimix_crypt(const char *typed, const char *kept);
int pimix_little_memory(void);

#endif
