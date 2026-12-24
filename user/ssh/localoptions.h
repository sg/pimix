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

// the quicker code, as a connection takes seconds
#define DROPBEAR_SMALL_CODE 0
// The client asks for this key exchange before any other, and it takes 10 s where the others take 1 or 2.
#define DROPBEAR_SNTRUP761 0

#endif
