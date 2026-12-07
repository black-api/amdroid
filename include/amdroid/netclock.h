#ifndef AMDROID_NETCLOCK_H
#define AMDROID_NETCLOCK_H
#include "amdroid/types.h"

/* The real time, asked of a time server (SNTP, a 48-byte UDP exchange on port 123).
 *
 * The clock in the BIOS is wrong on a lot of machines: a dead coin cell puts it back to some old
 * date, or somebody set it by hand. HTTPS cannot work with it, because every certificate has dates.
 * So the OS asks a time server, but only when the BIOS clock is plainly wrong or a certificate has
 * just failed on its dates, and keeps the difference to the real time in memory. The clocks the
 * user sees (the lock screen, the island, the Clock app) are not touched, and nothing is written
 * to the BIOS clock. */

/* Seconds since 1 January 1970 of what the BIOS clock says (taken as UTC). */
i64 clock_rtc_unix(void);

/* The real time in seconds since 1970 (UTC): the BIOS clock plus the difference the time server
 * reported. When nothing has asked yet and the BIOS clock is plainly wrong (before this OS was built,
 * or years after), this asks first: it can wait a few seconds, once. A failure is not tried again for two minutes. */
i64 clock_now_unix(void);

/* The real time for things that must agree with another device to the minute (the call service
 * signs its messages with it and throws away old ones as replays). A BIOS clock that is only a time zone
 * off looks fine, so this asks a time server once, whatever the BIOS clock says; without a network it is the BIOS clock. */
i64 clock_real_unix(void);

/* Ask a time server now. 0: the real time is known. -1: nobody answered (clock_why() says why). */
int clock_sync(void);
int clock_synced(void);                 /* 1 once a time server has answered since boot */
i64 clock_offset(void);                 /* real time minus the BIOS clock, in seconds (0 until synced) */
const char *clock_server(void);         /* which server answered ("" until synced) */
const char *clock_why(void);            /* why the last try failed ("" when it did not) */

/* A certificate failed on its dates. Asks a time server unless that was done already.
 * 1: the clock was wrong and now is right, so the same connection is worth another try. */
int clock_date_failed(void);

/* Text for people: "2013-01-01 10:20" (the BIOS clock) and "4722 days behind" / "3 h ahead" / "right". */
void clock_rtc_text(char *out, u32 cap);
void clock_off_text(char *out, u32 cap);

/* The calendar, and the SNTP answer (pure functions, also run by the PC test). */
i64  clock_unix_of(int y, int mo, int d, int h, int mi, int s);
void clock_civil_of(i64 unix_secs, int *y, int *mo, int *d, int *h, int *mi, int *s);
void clock_make_request(u8 pkt[48], const u8 nonce[8]);
int  clock_parse_reply(const u8 *pkt, u32 n, const u8 nonce[8], i64 *unix_secs);   /* 0, or -1: not an answer to us */
#endif
