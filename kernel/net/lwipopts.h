#ifndef PIMIX_NET_LWIPOPTS_H
#define PIMIX_NET_LWIPOPTS_H

#include "board.h"

// lwIP runs on kernel tasks, and one lock (net_lock) guards it and the radio's driver together.
#define NO_SYS                          0
#define SYS_LIGHTWEIGHT_PROT            1
#define LWIP_TCPIP_CORE_LOCKING         1
// a received frame is handled by the task that took it from the radio, which holds the lock
#define LWIP_TCPIP_CORE_LOCKING_INPUT   1
#define LWIP_NETCONN                    1
#define LWIP_SOCKET                     0
#define LWIP_ERRNO_STDINCLUDE           1
#define LWIP_TIMEVAL_PRIVATE            0
#define LWIP_STATS                      0

#define MEM_ALIGNMENT                   4
#define MEM_SIZE                        BOARD_NET_HEAP
#define MEMP_NUM_PBUF                   24
#define MEMP_NUM_RAW_PCB                4
#define MEMP_NUM_UDP_PCB                8
#define MEMP_NUM_TCP_PCB                12
#define MEMP_NUM_TCP_PCB_LISTEN         6
#define MEMP_NUM_TCP_SEG                48
#define MEMP_NUM_NETBUF                 16
#define MEMP_NUM_NETCONN                20
#define MEMP_NUM_TCPIP_MSG_API          16
#define MEMP_NUM_TCPIP_MSG_INPKT        16
#define PBUF_POOL_SIZE                  BOARD_PACKETS

#define LWIP_IPV4                       1
#define LWIP_IPV6                       0
#define LWIP_ARP                        1
#define LWIP_ETHERNET                   1
#define LWIP_ICMP                       1
#define LWIP_RAW                        1
#define LWIP_UDP                        1
#define LWIP_TCP                        1
#define LWIP_DHCP                       1
#define LWIP_DNS                        1
#define LWIP_IGMP                       0
#define DNS_TABLE_SIZE                  4
#define DNS_MAX_SERVERS                 2
#define LWIP_DHCP_DOES_ACD_CHECK        0

#define TCP_MSS                         1460
#define TCP_WND                         (BOARD_WINDOW * TCP_MSS)
#define TCP_SND_BUF                     (4 * TCP_MSS)
#define TCP_SND_QUEUELEN                ((4 * TCP_SND_BUF) / TCP_MSS)
#define TCP_LISTEN_BACKLOG              1
#define LWIP_TCP_KEEPALIVE              1
#define SO_REUSE                        1
#define LWIP_SO_RCVBUF                  1
#define RECV_BUFSIZE_DEFAULT            (8 * 1024)

#define LWIP_NETIF_HOSTNAME             1
#define LWIP_NETIF_STATUS_CALLBACK      1
#define LWIP_NETIF_LINK_CALLBACK        1
#define LWIP_NETIF_TX_SINGLE_PBUF       1
// 127.0.0.1, which works with no network joined
#define LWIP_HAVE_LOOPIF                1
#define LWIP_NETIF_LOOPBACK             1
#define LWIP_LOOPBACK_MAX_PBUFS         16

#define TCPIP_THREAD_NAME               "tcpip"
#define TCPIP_THREAD_STACKSIZE          3072
#define TCPIP_THREAD_PRIO               1
#define TCPIP_MBOX_SIZE                 16
#define DEFAULT_THREAD_STACKSIZE        2048
#define DEFAULT_RAW_RECVMBOX_SIZE       8
#define DEFAULT_UDP_RECVMBOX_SIZE       12
// more than the window's full packets, as a sender may send smaller ones
#define DEFAULT_TCP_RECVMBOX_SIZE       (BOARD_WINDOW + 8)
#define DEFAULT_ACCEPTMBOX_SIZE         8

#define LWIP_CHKSUM_ALGORITHM           3

#endif
