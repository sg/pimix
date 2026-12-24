// The kernel's numbers for these are passed straight through by the library, which is only
// right for as long as picolibc's headers give the same ones.

#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <spawn.h>
#include <stddef.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include <pimix/abi.h>

#define SAME(name) _Static_assert(name == PIMIX_##name, #name " differs between picolibc and the kernel")

SAME(O_ACCMODE);
SAME(O_RDONLY);
SAME(O_WRONLY);
SAME(O_RDWR);
SAME(O_APPEND);
SAME(O_CREAT);
SAME(O_TRUNC);
SAME(O_EXCL);
SAME(O_NONBLOCK);
SAME(O_NOCTTY);
SAME(O_CLOEXEC);
SAME(O_NOFOLLOW);
SAME(O_DIRECTORY);
SAME(F_DUPFD);
SAME(F_GETFD);
SAME(F_SETFD);
SAME(F_GETFL);
SAME(F_SETFL);
SAME(F_DUPFD_CLOEXEC);
SAME(FD_CLOEXEC);
SAME(CLOCK_REALTIME);
SAME(CLOCK_MONOTONIC);
SAME(PATH_MAX);
SAME(NAME_MAX);

_Static_assert(SEEK_SET == 0 && SEEK_CUR == 1 && SEEK_END == 2, "lseek() is passed these as they are");
_Static_assert(F_OK == 0 && X_OK == 1 && W_OK == 2 && R_OK == 4, "access() is passed these as they are");
_Static_assert(sizeof(((DIR *)0)->buf) >= sizeof(struct pimix_dirent) + NAME_MAX + 1 + 3,
               "a directory entry with the longest name must fit the buffer readdir() reads into");

SAME(AT_FDCWD);
SAME(AT_EACCESS);
SAME(AT_SYMLINK_NOFOLLOW);
SAME(AT_SYMLINK_FOLLOW);
SAME(AT_REMOVEDIR);
// picolibc gives this one only to programs that ask for GNU extensions
_Static_assert(PIMIX_AT_EMPTY_PATH == 0x10, "AT_EMPTY_PATH differs between picolibc and the kernel");
SAME(UTIME_NOW);
SAME(UTIME_OMIT);
SAME(HOST_NAME_MAX);
_Static_assert(sizeof(struct pimix_utsname) == sizeof(struct utsname), "struct utsname differs from the kernel's");

SAME(NSIG);
_Static_assert(SIG_DFL == (_sig_func_ptr)PIMIX_SIG_DFL && SIG_IGN == (_sig_func_ptr)PIMIX_SIG_IGN,
               "SIG_DFL or SIG_IGN differs from the kernel's");
SAME(SA_NOCLDSTOP);
SAME(SA_RESETHAND);
SAME(SA_RESTART);
SAME(SA_SIGINFO);
SAME(SA_NODEFER);
SAME(SIG_SETMASK);
SAME(SIG_BLOCK);
SAME(SIG_UNBLOCK);
SAME(SIGHUP);
SAME(SIGINT);
SAME(SIGQUIT);
SAME(SIGILL);
SAME(SIGTRAP);
SAME(SIGABRT);
SAME(SIGBUS);
SAME(SIGFPE);
SAME(SIGKILL);
SAME(SIGUSR1);
SAME(SIGSEGV);
SAME(SIGUSR2);
SAME(SIGPIPE);
SAME(SIGALRM);
SAME(SIGTERM);
SAME(SIGSTKFLT);
SAME(SIGCHLD);
SAME(SIGCONT);
SAME(SIGSTOP);
SAME(SIGTSTP);
SAME(SIGTTIN);
SAME(SIGTTOU);
SAME(SIGURG);
SAME(SIGXCPU);
SAME(SIGXFSZ);
SAME(SIGVTALRM);
SAME(SIGPROF);
SAME(SIGWINCH);
SAME(SIGIO);
SAME(SIGPWR);
SAME(SIGSYS);
SAME(WNOHANG);
SAME(WUNTRACED);
SAME(WCONTINUED);
SAME(TOSTOP);
_Static_assert(POSIX_SPAWN_SETPGROUP == PIMIX_SPAWN_SETPGROUP && POSIX_SPAWN_SETSIGDEF == PIMIX_SPAWN_SETSIGDEF &&
                   POSIX_SPAWN_SETSIGMASK == PIMIX_SPAWN_SETSIGMASK && POSIX_SPAWN_SETSID == PIMIX_SPAWN_SETSID &&
                   POSIX_SPAWN_TCSETPGROUP == PIMIX_SPAWN_TCSETPGRP && POSIX_SPAWN_SETMEMORY_NP == PIMIX_SPAWN_MEMORY,
               "the spawn flags differ from the kernel's");
_Static_assert(WIFSTOPPED(0x127f) && WSTOPSIG(0x127f) == 0x12, "a stopped child is reported as the kernel reports it");

SAME(NCCS);
SAME(VEOF);
SAME(VEOL);
SAME(VERASE);
SAME(VINTR);
SAME(VKILL);
SAME(VMIN);
SAME(VQUIT);
SAME(VSTART);
SAME(VSTOP);
SAME(VSUSP);
SAME(VTIME);
SAME(ICRNL);
SAME(IGNCR);
SAME(INLCR);
SAME(ISTRIP);
SAME(IXON);
SAME(OPOST);
SAME(ONLCR);
SAME(CS8);
SAME(CREAD);
SAME(CLOCAL);
SAME(ECHO);
SAME(ECHOE);
SAME(ECHOK);
SAME(ECHONL);
SAME(ICANON);
SAME(IEXTEN);
SAME(ISIG);
SAME(NOFLSH);
SAME(TIOCGWINSZ);
SAME(TIOCSWINSZ);

_Static_assert(TCSANOW == 0 && TCSADRAIN == 1 && TCSAFLUSH == 2, "tcsetattr() adds these to the request it makes");
_Static_assert(TCIFLUSH == 1 && TCOFLUSH == 2 && TCIOFLUSH == 3, "tcflush() is passed these as they are");

#define SAME_FIELD(ours, theirs)                                                                 \
    _Static_assert(offsetof(struct pimix_termios, ours) == offsetof(struct termios, theirs) &&  \
                       sizeof(((struct pimix_termios *)0)->ours) == sizeof(((struct termios *)0)->theirs), \
                   #theirs " is not where the kernel has it")

_Static_assert(sizeof(struct pimix_termios) == sizeof(struct termios), "struct termios differs from the kernel's");
SAME_FIELD(iflag, c_iflag);
SAME_FIELD(oflag, c_oflag);
SAME_FIELD(cflag, c_cflag);
SAME_FIELD(lflag, c_lflag);
SAME_FIELD(cc, c_cc);
SAME_FIELD(ispeed, c_ispeed);
SAME_FIELD(ospeed, c_ospeed);
_Static_assert(sizeof(struct pimix_winsize) == sizeof(struct winsize) &&
                   offsetof(struct pimix_winsize, col) == offsetof(struct winsize, ws_col),
               "struct winsize differs from the kernel's");
_Static_assert(sizeof(gid_t) == 4 && sizeof(uid_t) == 4, "the group calls pass these to the kernel as 32-bit numbers");
