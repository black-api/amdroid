#ifndef AMDROID_NET_H
#define AMDROID_NET_H
#include "amdroid/types.h"
#include "amdroid/nic.h"

/* IPv4 addresses are u32 in network order as bytes: 10.0.2.2 == 0x0A000202 (big-endian value). */
#define IP(a,b,c,d) (((u32)(a) << 24) | ((u32)(b) << 16) | ((u32)(c) << 8) | (u32)(d))

int  net_init(void);                              /* finds a NIC; DHCP for the address (0 = DHCP, 1 = static fallback) */
int  net_up(void);
void net_attach(nic_t *n);                        /* use this interface from now on (0 = the wired one); the address is asked for again */
nic_t *net_nic(void);                             /* the interface the stack is using now */
int  net_renew(void);                             /* ask for an address now: 0 up, -1 no answer, -2 no cable, -3 no card */
void net_watch(void);                             /* about once a second: gets an address by itself when a cable shows up */
void net_poll(void);                              /* handle frames that have arrived */
int  net_ping(u32 ip, u32 timeout_ms, u32 *rtt_ms);
void net_info(u32 *ip, u32 *gw, u8 mac[6]);

/* TCP. Sockets are small integers; -1 means failure. */
int  tcp_connect(u32 ip, u16 port);
int  tcp_open(u32 ip, u16 port);                   /* non-blocking connect: sends the SYN, returns the socket */
int  tcp_open_poll(int sock);                      /* 1 connected, 0 still trying, -1 failed (socket freed) */
int  tcp_listen(u16 port);                        /* a listening socket */
int  tcp_accept(int lsock, u32 timeout_ms);       /* the next connection, or -1 */
int  tcp_send(int sock, const void *data, u32 len);
int  tcp_recv(int sock, void *buf, u32 max, u32 timeout_ms);   /* bytes read, 0 at end of stream */
u32  tcp_peer_ip(int sock);                       /* the other end's address (0 if unknown) */
int  tcp_closed(int sock);                        /* 1 once the peer closed and all data was read */
int  tcp_ready_mask(int sock);                    /* poll mask: 1=in 4=out 0x10=hup */
void tcp_close(int sock);

/* DNS and UDP */
int  net_resolve(const char *name, u32 *ip, u32 server, u16 port);   /* server 0 = net_dns() */
u32  net_dns(void);                              /* the DNS server in use */
u32  net_dns_auto(void);                         /* the one the network handed out (DHCP) */
u32  net_dns_chosen(void);                       /* the user's own choice; 0 = automatic */
void net_dns_choose(u32 ip);                     /* 0 = automatic; kept in DNS.CFG */
int  net_parse_ip(const char *s, u32 *ip);       /* "a.b.c.d" -> 0, anything else -1 */
int  udp_bind(u16 port, void (*fn)(u32 src, u16 sport, u16 dport, const u8 *d, u32 n));
void udp_unbind(u16 port);
int  udp_send(u32 ip, u16 dport, u16 sport, const void *data, u32 len);
#endif
