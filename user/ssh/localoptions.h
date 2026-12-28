// Which of Dropbear's features Pimix has; the rest are as in its src/default_options.h.
#ifndef PIMIX_SSH_LOCALOPTIONS_H
#define PIMIX_SSH_LOCALOPTIONS_H

// tunnels and forwarding, which are left out to save space
#define DROPBEAR_X11FWD 0
#define DROPBEAR_CLI_LOCALTCPFWD 0
#define DROPBEAR_CLI_REMOTETCPFWD 0
#define DROPBEAR_CLI_AGENTFWD 0
#define DROPBEAR_CLI_NETCAT 0
#define DROPBEAR_CLI_PROXYCMD 0
#define DROPBEAR_SVR_LOCALTCPFWD 0
#define DROPBEAR_SVR_REMOTETCPFWD 0
#define DROPBEAR_SVR_LOCALSTREAMFWD 0
#define DROPBEAR_SVR_REMOTESTREAMFWD 0
#define DROPBEAR_SVR_AGENTFWD 0
// The user's shell runs this, and with exec does not stay in memory beside it.
#define DROPBEAR_SFTPSERVER 1
#define SFTPSERVER_PATH "exec /bin/sftp-server"
#define DROPBEAR_PATH_SSH_PROGRAM "/bin/ssh"

// sshd waits for connections, and starts the server for each
#define NON_INETD_MODE 0
// /etc/profile shows it
#define DO_MOTD 0
#define DEFAULT_PATH "/bin:/usr/bin"
#define DEFAULT_ROOT_PATH DEFAULT_PATH

// Few connections are served at a time, so whoever does not log in must not keep one for long,
// and whoever is guessing passwords is slowed down.
#define AUTH_TIMEOUT 120
#define MAX_AUTH_TRIES 6
#define UNAUTH_CLOSE_DELAY 2

// The most data in a packet. All the work on a packet this small stays in the processor's cache of 16 KB,
// as going back to the board's PSRAM for each step takes longer than the steps.
#define RECV_MAX_CHANNEL_DATA_LEN 4096

// the quicker code, as a connection takes seconds
#define DROPBEAR_SMALL_CODE 0
// The client asks for this key exchange before any other, and it takes 10 s where the others take 1 or 2.
#define DROPBEAR_SNTRUP761 0

#endif
