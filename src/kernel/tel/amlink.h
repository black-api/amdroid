#ifndef AMDROID_AMLINK_H
#define AMDROID_AMLINK_H
/* The link to the AMTEL/2 service (the Cloudflare Worker in worker/): proves who this device is,
 * gets its number, and keeps one WebSocket open to pass sealed messages to other devices.
 * Never blocks the GUI for long: amlink_tick() takes one small step per call. The only waits are
 * a DNS lookup (up to 4 s, then a long back-off) and the blocking send of a short message. */
#include "amdroid/types.h"

enum { AML_OFF = 0, AML_CONNECTING, AML_ONLINE };

typedef struct {
    char host[64];
    u16  port;
    int  secure;             /* https/wss; 0 only for testing against `wrangler dev` */
    char cand[24];           /* "a.b.c.d:port": a media address to advertise instead of our own (testing) */
} am_cfg_t;

const am_cfg_t *amlink_cfg(void);
int  amlink_configure(const char *host, u16 port, int secure, const char *cand);  /* saved to AMTEL.CFG */
int  amlink_state(void);
const char *amlink_text(void);           /* one line for the UI */
void amlink_tick(void);

/* messages to another number: body is text without quotes or backslashes, up to ~3000 bytes.
 * id comes back in the ack callback. 0 = sent. */
int  amlink_send(const char *to, const char *body, const char *id);
void amlink_on_msg(void (*fn)(const char *from, const char *body));
void amlink_on_ack(void (*fn)(const char *id, int ok, const char *why));

/* a number's public key: amlink_key() has it from the cache (1) or asks the service (0: call again) */
int  amlink_key(const char *number, u8 pub[65]);
void amlink_block(const char *number, int on);
void amlink_reconnect(void);             /* drop the connection and sign in again (the identity changed) */
#endif
