#ifndef AMDROID_TLS_H
#define AMDROID_TLS_H
#include "amdroid/types.h"

/* HTTPS: TLS 1.2 in the kernel (BearSSL), laid over a TCP socket from net.h. The server's
 * certificate is checked against the built-in list of authorities, its name and its dates.
 *
 * The stream_* calls work on any TCP socket: plain until tls_start() has succeeded on it,
 * encrypted afterwards. So one piece of code can speak HTTP and HTTPS. */

/* The handshake on a connected socket, for the server called host. Blocks (at most 15 s).
 * 0 on success; -1 and tls_error() says why (the socket is closed then). */
int  tls_start(int sock, const char *host);

/* The same handshake without blocking: tls_begin once, then tls_step every turn until it
 * returns 1 (done) or -1 (failed; the socket is closed and tls_error() says why). */
int  tls_begin(int sock, const char *host);
int  tls_step(int sock);

/* tcp_open + wait + tls_start when secure is set. -1 on failure. */
int  stream_connect(u32 ip, u16 port, const char *host, int secure);

int  stream_send(int sock, const void *data, u32 len);           /* 0 when all of it went */
int  stream_recv(int sock, void *buf, u32 max, u32 timeout_ms);  /* bytes read; 0 none (yet) */
int  stream_closed(int sock);                                    /* the other side is done */
void stream_close(int sock);

const char *tls_error(void);                      /* why the last tls_start failed */
#endif
