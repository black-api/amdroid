#ifndef AMDROID_TEL_H
#define AMDROID_TEL_H
/* Telephony for Am-Droid Touch.
 *
 * There is no cellular modem in this machine, so there is no cellular service and the
 * code never pretends otherwise: tel_caps() says what actually exists and
 * tel_service_text() is what the UI shows. What is real is LAN calling — a call is
 * placed to another Am-Droid machine over UDP:
 *
 *   signalling   UDP 5060, one text line per message ("AMTEL/1 INVITE id=.. from=..")
 *   audio        UDP 5004, 20 ms of 8 kHz mono 16-bit PCM per packet, from the
 *                microphone (hda_capture_*) and into the speaker (hda_stream_*)
 *
 * Everything the in-call screen offers acts on that stream: mute stops sending the
 * microphone, speaker/earpiece changes the playback gain, hold stops both directions
 * and tells the other side, and the duration is counted from the tick the call was
 * answered. A control that cannot work on this hardware is not offered.
 *
 * Numbers. A device's own number is its IPv4 address written as twelve digits
 * (10.0.2.15 -> 010000002015), so a number can be dialled on a keypad and really
 * reaches a machine. A shorter number works when a contact gives it an address.
 *
 * Contacts and the call log are kept in this service (not in the UI) and are saved to
 * the disk, so they survive a reboot.
 */
#include "amdroid/types.h"

#define TEL_NAME_MAX   40
#define TEL_NUM_MAX    24
#define TEL_CONTACT_MAX 128
#define TEL_LOG_MAX     64

/* ---- what this machine can actually do ---- */
enum {
    TEL_CAP_NET   = 1 << 0,     /* a network interface is up: calls can be placed */
    TEL_CAP_SPK   = 1 << 1,     /* a sound card to play the other side through */
    TEL_CAP_MIC   = 1 << 2,     /* a capture path to send */
    TEL_CAP_CELL  = 1 << 3,     /* a cellular modem (never set: there is no driver) */
    TEL_CAP_ONLINE= 1 << 4,     /* the calling service is reachable: this device has its number */
};
int tel_caps(void);
/* One line for the UI: "LAN calling - 010000002015", "No network", "No sound card". */
const char *tel_service_text(void);
const char *tel_my_number(void);          /* this device's number, or "" without a network */

/* ---- call state ---- */
enum { TEL_IDLE = 0, TEL_DIALING, TEL_RINGING, TEL_INCOMING, TEL_ACTIVE, TEL_ENDED };
/* why a call ended, for the UI and the log */
enum { TEL_END_NONE = 0, TEL_END_LOCAL, TEL_END_REMOTE, TEL_END_REJECTED,
       TEL_END_UNREACHABLE, TEL_END_NOANSWER, TEL_END_BUSY };
/* tel_dial / tel_answer results */
enum { TEL_OK = 0, TEL_ENOSERVICE = -1, TEL_EBUSY = -2, TEL_EBADNUM = -3,
       TEL_ENOROUTE = -4, TEL_ENOAUDIO = -5 };

typedef struct {
    int  state;                      /* TEL_* */
    int  outgoing;                   /* 1 we placed it, 0 it came in */
    char number[TEL_NUM_MAX];
    char name[TEL_NAME_MAX];         /* from the contact book, or "" */
    u32  peer_ip;
    u64  began;                      /* tick the call started (dial or ring) */
    u64  answered;                   /* tick it was answered; 0 while it has not been */
    int  mute, speaker, hold;
    int  end_reason;                 /* TEL_END_* once state is TEL_ENDED */
    u32  tx_packets, rx_packets;     /* audio packets actually sent / received */
    u32  jit_drops, jit_plc_frames;  /* playout diagnostics: overflow drops, concealed frames */
    u32  jit_min, jit_max;           /* buffered samples seen (after playout started) */
    int  contact;                    /* contact index, or -1 */
    u16  peer_port;                  /* where the other side's audio comes from */
    int  media;                      /* 1 once an authentic audio packet has come through */
    int  unknown;                    /* an incoming call from a number that is not in the contacts: a request */
    int  key_changed;                /* this number's key is not the one we saw before: warn */
    char safety[24];                 /* "1234 5678 9012 3456": both people read it out; it must match */
} tel_call_t;

const tel_call_t *tel_call(void);
int  tel_dial(const char *number);        /* TEL_OK, or a TEL_E* reason */
int  tel_answer(void);
int  tel_reject(void);
int  tel_block(const char *number);
int  tel_service_configured(void);       /* 0: this build has no calling server (config/services.conf, AMTEL.CFG) */
int  tel_blocked_count(void);            /* the numbers this device has blocked, in the order they were blocked */
const char *tel_blocked(int i);          /* 9 digits, or "" */
int  tel_unblock(const char *number);    /* the service delivers that number's calls again */
void tel_identity_changed(void);         /* the key behind this device's number was replaced: reconnect to the service */       /* the service stops delivering that number's calls to us */
int  tel_hangup(void);
void tel_set_mute(int on);
void tel_set_speaker(int on);
void tel_set_hold(int on);
int  tel_dtmf(char digit);                /* plays the tone and sends the digit */
const char *tel_dtmf_sent(void);          /* the digits typed during this call */
u32  tel_duration_s(void);                /* seconds since the call was answered */
int  tel_level_tx(void);                  /* 0..255: how loud the microphone is right now */
int  tel_level_rx(void);                  /* 0..255: how loud the other side is */
const char *tel_end_text(int reason);
/* 1 while a call needs the whole screen (incoming, or in a call) */
int  tel_call_ui_wanted(void);

/* ---- contacts (saved to CONTACTS.DB) ---- */
typedef struct {
    char name[TEL_NAME_MAX];
    char number[TEL_NUM_MAX];
    u32  addr;                 /* the machine this number reaches; 0 = work it out from the number */
    u8   favorite;
    u8   accent;               /* 0..5: which avatar colour */
    u8   pad[2];
} tel_contact_t;

int  tel_contact_count(void);
const tel_contact_t *tel_contact(int i);                 /* sorted by name; NULL when out of range */
int  tel_contact_add(const tel_contact_t *c);            /* the new index, or -1 */
int  tel_contact_set(int i, const tel_contact_t *c);     /* the index it moved to after re-sorting, or -1 */
int  tel_contact_delete(int i);
void tel_contact_favorite(int i, int on);
int  tel_contact_by_number(const char *number);          /* index, or -1 */
/* The contacts whose number starts with these digits, or whose name's initials match the
 * letters those digits stand for on a keypad (2 = abc, ...). Writes indices into out. */
int  tel_contact_match(const char *digits, int *out, int max);
int  tel_contact_search(const char *text, int *out, int max);   /* name or number contains text */
int  tel_favorites(int *out, int max);
const char *tel_name_for(const char *number);            /* a contact's name, or "" */

/* ---- call log (saved to CALLLOG.DB) ---- */
enum { TEL_LOG_IN = 0, TEL_LOG_OUT, TEL_LOG_MISSED };
typedef struct {
    char name[TEL_NAME_MAX];
    char number[TEL_NUM_MAX];
    u32  dur_s;
    u16  year; u8 month, day, hour, min;
    u8   kind;                 /* TEL_LOG_* */
    u8   pad[2];
} tel_log_t;

int  tel_log_count(void);
const tel_log_t *tel_log_at(int i);         /* 0 is the newest */
void tel_log_remove(int i);
void tel_log_clear(void);
int  tel_log_missed(void);                  /* missed calls not yet looked at */
void tel_log_seen(void);                    /* the user opened Recents */

/* ---- phone settings (saved to PHONE.CFG) ---- */
typedef struct {
    int ringtone;            /* 0..3: which ring pattern */
    int ring_volume;         /* 0..100 */
    int earpiece_gain;       /* 0..100: playback gain with the speaker off */
    int speaker_gain;        /* 0..100: ...and with it on */
    int dtmf_tones;          /* play a tone when a key is pressed */
    int auto_keypad;         /* the Phone app opens on the keypad */
    int show_my_number;      /* show it at the top of the keypad */
} tel_prefs_t;
extern tel_prefs_t tel_prefs;
void tel_prefs_changed(void);

/* ---- service ---- */
int  tel_init(void);         /* binds the UDP ports and loads the saved data; 0 on success */
void tel_tick(void);         /* called every GUI turn: moves audio and signalling along */
void tel_flush(void);        /* write contacts, log and settings now (before power off) */

#endif
