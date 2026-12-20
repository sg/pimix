#ifndef PIMIX_OVERLAY_SYS_UTSNAME_H
#define PIMIX_OVERLAY_SYS_UTSNAME_H

#ifdef __cplusplus
extern "C" {
#endif

// Laid out as the kernel's struct pimix_utsname is.
struct utsname {
    char sysname[65];
    char nodename[65];
    char release[65];
    char version[65];
    char machine[65];
};

int uname(struct utsname *name);

#ifdef __cplusplus
}
#endif

#endif
