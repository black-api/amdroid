/* This device's identity. See include/amdroid/ident.h for what it is and why.
 *
 * IDENT.KEY: magic, version, the 16-byte seed, the short number, flags, and a SHA-256 over all
 * of that, so a half-written or damaged file is noticed and not mistaken for an identity.
 * seed -> HMAC_DRBG -> P-256 private key, so the same seed always gives the same key. */
#include "amdroid/ident.h"
#include "amdroid/rand.h"
#include "amdroid/fat32.h"
#include "amdroid/sha256.h"
#include "string.h"
#include "bearssl.h"

#define ID_FILE   "IDENT.KEY"
#define ID_MAGIC  0x44494D41u            /* "AMID" */
#define ID_VER    1u
#define F_SHOWN   1u                     /* the person has been shown the recovery code */

typedef struct {
    u32 magic, version;
    u8  seed[16];
    u32 number, flags;
    u8  check[32];                       /* SHA-256 of everything above */
} idfile_t;

static struct {
    int ready;
    int persistent;
    int disk_tried;                      /* the disk was ready when we last looked */
    idfile_t f;
    u8  priv[BR_EC_KBUF_PRIV_MAX_SIZE];
    br_ec_private_key sk;
    u8  pub[65];
    u8  fp[32];
    char id[16];
} G;

static void file_check(const idfile_t *f, u8 out[32]){
    sha256(f, (u32)__builtin_offsetof(idfile_t, check), out);
}

/* seed -> keypair. The only place a key is made, so a new identity and a recovered one match. */
static void derive(void){
    static const char tag[] = "am-droid ident v1";
    u8 in[16 + sizeof tag - 1];
    memcpy(in, G.f.seed, 16);
    memcpy(in + 16, tag, sizeof tag - 1);
    br_hmac_drbg_context rng;
    br_hmac_drbg_init(&rng, &br_sha256_vtable, in, sizeof in);
    size_t n = br_ec_keygen(&rng.vtable, &br_ec_p256_m31, &G.sk, G.priv, BR_EC_secp256r1);
    (void)n;
    br_ec_public_key pk;
    br_ec_compute_pub(&br_ec_p256_m31, &pk, G.pub, &G.sk);
    sha256(G.pub, 65, G.fp);
    static const char hx[] = "0123456789ABCDEF";
    u32 k = 0;
    for(int i = 0; i < 6; i++){
        G.id[k++] = hx[G.fp[i] >> 4];
        G.id[k++] = hx[G.fp[i] & 15];
        if(i == 1 || i == 3) G.id[k++] = '-';
    }
    G.id[k] = 0;
    memset(in, 0, sizeof in);
}

static int save(void){
    if(!fat32_ready()) return -1;
    file_check(&G.f, G.f.check);
    return fat32_write_path(ID_FILE, &G.f, sizeof G.f) == 0 ? 0 : -1;
}

static int load(idfile_t *out){
    u32 sz = 0;
    idfile_t f;
    if(!fat32_ready() || fat32_read_path(ID_FILE, &f, sizeof f, &sz) != 0 || sz != sizeof f) return -1;
    u8 c[32];
    file_check(&f, c);
    if(f.magic != ID_MAGIC || f.version != ID_VER || memcmp(c, f.check, 32) != 0) return -1;
    *out = f;
    return 0;
}

static void make_new(void){
    memset(&G.f, 0, sizeof G.f);
    G.f.magic = ID_MAGIC; G.f.version = ID_VER;
    rand_fill(G.f.seed, 16);
    derive();
}

/* Make sure there is an identity. Asked before the disk is up, it makes a guest one; when the
 * disk shows up later, that guest identity is put on it (or replaced by the one already there). */
static void ensure(void){
    if(G.ready && (G.persistent || G.disk_tried || !fat32_ready())) return;
    if(fat32_ready()){
        G.disk_tried = 1;
        idfile_t f;
        if(load(&f) == 0){
            u32 guest_number = G.persistent ? 0 : G.f.number;
            G.f = f;
            if(!G.f.number && guest_number) G.f.number = guest_number;
            derive();
            G.persistent = 1;
            G.ready = 1;
            return;
        }
        if(!G.ready) make_new();
        G.ready = 1;
        G.persistent = save() == 0;
        return;
    }
    make_new();
    G.ready = 1;
    G.persistent = 0;
}

const char *ident_id(void){ ensure(); return G.id; }
void ident_fingerprint(u8 out[32]){ ensure(); memcpy(out, G.fp, 32); }
void ident_pub(u8 out[65]){ ensure(); memcpy(out, G.pub, 65); }
int  ident_persistent(void){ ensure(); return G.persistent; }

static void ctx_hash(const char *ctx, const void *msg, u32 len, u8 out[32]){
    br_sha256_context h;
    br_sha256_init(&h);
    br_sha256_update(&h, ctx, strlen(ctx) + 1);       /* the 0 byte ends the context */
    br_sha256_update(&h, msg, len);
    br_sha256_out(&h, out);
}

int ident_sign(const char *ctx, const void *msg, u32 len, u8 sig[64]){
    ensure();
    u8 h[32];
    ctx_hash(ctx, msg, len, h);
    return br_ecdsa_i31_sign_raw(&br_ec_p256_m31, &br_sha256_vtable, h, &G.sk, sig) == 64 ? 0 : -1;
}

int ident_verify(const u8 pub[65], const char *ctx, const void *msg, u32 len, const u8 sig[64]){
    if(pub[0] != 4) return -1;
    u8 h[32];
    ctx_hash(ctx, msg, len, h);
    br_ec_public_key pk = { BR_EC_secp256r1, (unsigned char *)pub, 65 };
    return br_ecdsa_i31_vrfy_raw(&br_ec_p256_m31, h, 32, &pk, sig, 64) ? 0 : -1;
}

u32 ident_number(void){ ensure(); return G.f.number; }
void ident_set_number(u32 n){
    ensure();
    if(n > 999999999u) return;
    G.f.number = n;
    if(G.persistent) save();
}
void ident_number_text(char out[16]){
    u32 n = ident_number();
    if(!n){ memcpy(out, "none", 5); return; }
    char d[10];
    for(int i = 8; i >= 0; i--){ d[i] = (char)('0' + n % 10); n /= 10; }
    int k = 0;
    for(int i = 0; i < 9; i++){ if(i == 3 || i == 6) out[k++] = '-'; out[k++] = d[i]; }
    out[k] = 0;
}

/* ---- the recovery code: seed + 4 check bytes as 32 Crockford base32 characters ---- */
static const char B32[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";

static void code_check(const u8 seed[16], u8 out[4]){
    u8 in[16 + 17], h[32];
    memcpy(in, seed, 16);
    memcpy(in + 16, "am-droid recovery", 17);
    sha256(in, sizeof in, h);
    memcpy(out, h, 4);
}

void ident_recovery_code(char out[48]){
    ensure();
    u8 b[20];
    memcpy(b, G.f.seed, 16);
    code_check(G.f.seed, b + 16);
    u32 k = 0;
    for(int g = 0; g < 8; g++){                      /* 4 characters = 20 bits per group */
        u32 bits = 0;
        for(int i = 0; i < 20; i++) bits = (bits << 1) | ((b[(g * 20 + i) >> 3] >> (7 - ((g * 20 + i) & 7))) & 1);
        if(g) out[k++] = '-';
        for(int c = 3; c >= 0; c--) out[k++] = B32[(bits >> (c * 5)) & 31];
    }
    out[k] = 0;
    if(!(G.f.flags & F_SHOWN)){ G.f.flags |= F_SHOWN; if(G.persistent) save(); }
}

int ident_recovery_shown(void){ ensure(); return (G.f.flags & F_SHOWN) != 0; }

int ident_recover(const char *code){
    ensure();
    u8 b[20] = { 0 };
    int n = 0;
    for(const char *p = code; *p; p++){
        char c = *p;
        if(c == '-' || c == ' ') continue;
        if(c >= 'a' && c <= 'z') c = (char)(c - 32);
        if(c == 'O') c = '0';
        if(c == 'I' || c == 'L') c = '1';
        int v = -1;
        for(int i = 0; i < 32; i++) if(B32[i] == c){ v = i; break; }
        if(v < 0 || n >= 32) return -1;
        for(int i = 0; i < 5; i++){
            int bit = n * 5 + i;
            if(bit < 160 && ((v >> (4 - i)) & 1)) b[bit >> 3] |= (u8)(0x80 >> (bit & 7));
        }
        n++;
    }
    if(n != 32) return -1;
    u8 c4[4];
    code_check(b, c4);
    u8 d = 0;
    for(int i = 0; i < 4; i++) d |= (u8)(b[16 + i] ^ c4[i]);
    if(d) return -1;
    memcpy(G.f.seed, b, 16);
    G.f.number = 0;                                  /* the server gives the number back */
    G.f.flags = F_SHOWN;
    derive();
    if(G.persistent) G.persistent = save() == 0;
    return 0;
}

int ident_forget(void){
    ensure();
    if(G.persistent) fat32_delete_path(ID_FILE);
    G.ready = 0; G.persistent = 0; G.disk_tried = 0;
    ensure();
    return 0;
}
