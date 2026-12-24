/* linux_abi.c — the Linux syscall ABI for static x86-64 Linux ELFs.
 *
 * Am-Droid's own user programs use int 0x80 with our syscall numbers; a
 * Linux program (statically linked glibc/musl) uses the `syscall`
 * instruction with Linux numbers and -errno returns. This file translates
 * the Linux subset static binaries actually need onto the same fd/file/
 * auth machinery syscall.c already has, so a packaged Linux ELF can run
 * instead of being stored as dead data (tools/deb2fuss.py).
 *
 * Entry is the `syscall` instruction stub (src/boot/syscall_entry.asm),
 * which builds the shared interrupt frame: rax=14 (number in, result
 * out), rdi=9, rsi=10, rdx=11, rcx=12, r8=5, r9=6. Only processes flagged
 * with proc_set_linux() reach here (syscall_dispatch routes by flag). */
#include "amdroid/syscall.h"
#include "amdroid/console.h"
#include "amdroid/sched.h"
#include "amdroid/timer.h"
#include "amdroid/vm.h"
#include "amdroid/fat32.h"
#include "amdroid/auth.h"
#include "amdroid/keyboard.h"
#include "amdroid/serial.h"
#include "amdroid/heap.h"
#include "amdroid/pmm.h"
#include "amdroid/version.h"
#include "amdroid/types.h"
#include <string.h>

/* Linux errno values (returned negated). */
#define LPERM   1
#define LNOENT  2
#define LEINTR  4
#define LEIO    5
#define ENXIO_  6
#define LE2BIG  7
#define LENOMEM 12
#define LEACCES 13
#define LEFAULT 14
#define LEBUSY  16
#define LEEXIST 17
#define LENODEV 19
#define LENOTDIR 20
#define LEISDIR 21
#define LEINVAL 22
#define LENFILE 23
#define LEMFILE 24
#define LENOSPC 28
#define LESPIPE 29
#define LENOTEMPTY 39
#define LENOSYS 38
#define LERR(e) ((u64)(-(i64)(e)))
#define EIO_ 5

static int lrange(u64 p, u64 n){
    /* Linux images live at their link addresses (0x400000+); each process
     * has private page tables, so the whole [0x400000, VM_USER_LIMIT)
     * window is fair game for a Linux process. */
    return p >= 0x400000ULL && n <= VM_USER_LIMIT && p + n <= VM_USER_LIMIT && p + n >= p;
}
static u64 lcr3(void){ return vm_read_cr3(); }

/* Copy a NUL-terminated Linux path from user memory. */
static int lpath(u64 va, char *out, int max){
    u64 cr3 = lcr3();
    for(int i = 0; i < max; i++){
        if(!lrange(va + i, 1)) return -1;
        char c;
        if(vm_copy_from_user(cr3, va + i, &c, 1) != 0) return -1;
        out[i] = c;
        if(c == 0) return i;
    }
    return -1;
}

/* ---- path resolution -----------------------------------------------------
 * A packaged app keeps its files flat (DATA####.EXT) next to the executable,
 * with INDEX.TXT mapping original paths ("./lib/.../libc.so.6 -> DATA...").
 * A dynamic loader opens libraries by their usual absolute paths
 * ("/lib/x86_64-linux-gnu/libc.so.6"), which do not exist verbatim on the
 * FAT disk, so resolution is: (1) the literal (upper-cased) FAT path when it
 * exists or the open is for writing, else (2) a basename lookup in the
 * executable's INDEX.TXT. */
static int ci_eq(const char *a, u32 alen, const char *b){
    u32 i = 0;
    while(a[i] && b[i] && i < alen){
        char ca = a[i], cb = b[i];
        if(ca >= 'a' && ca <= 'z') ca = (char)(ca - 32);
        if(cb >= 'a' && cb <= 'z') cb = (char)(cb - 32);
        if(ca != cb) return 0;
        i++;
    }
    return i == alen && b[i] == 0;
}
static int fat_exists(const char *path){
    u32 sz = 0;
    return fat32_read_path(path, NULL, 0, &sz) == 0;
}
static void lnoop_cb(const char *name, int is_dir, u32 size){
    (void)name; (void)is_dir; (void)size;
}
static int fat_is_dir(const char *path){
    return fat32_list_path(path, lnoop_cb) == 0;
}
/* Reads the running app's INDEX.TXT (next to its executable), cached per
 * pid: interpreters resolve hundreds of paths per startup and re-reading
 * the whole index from FAT every time dominates startup latency.
 * The cache owns the buffer - callers must NOT kfree it. idxpath receives
 * the full path, *dl_out the dir length. Negative results are cached too. */
static struct { char *buf; u32 len; int dl; int valid; char idxpath[96]; } idx_cache[MAX_PROCS];
static char *lread_index(int pid, u32 *got_out, char *idxpath, int idxcap, int *dl_out){
    const char *exe = proc_exepath(pid);
    int dl = 0;
    const char *sl = exe ? strrchr(exe, '/') : NULL;
    if(sl){
        dl = (int)(sl - exe) + 1;
        if(dl + 10 > idxcap) return NULL;
        memcpy(idxpath, exe, dl);
    }
    strcpy(idxpath + dl, "INDEX.TXT");
    if(pid >= 0 && pid < MAX_PROCS && idx_cache[pid].valid &&
       strcmp(idx_cache[pid].idxpath, idxpath) == 0){
        *got_out = idx_cache[pid].len;
        *dl_out = idx_cache[pid].dl;
        return idx_cache[pid].buf;
    }
    u32 sz = 0;
    char *buf = NULL;
    u32 got = 0;
    if(fat32_read_path(idxpath, NULL, 0, &sz) == 0 && sz && sz <= 4u * 1024 * 1024){
        buf = kmalloc(sz + 1);
        if(buf){
            if(fat32_read_path(idxpath, buf, sz, &got) != 0){ kfree(buf); buf = NULL; got = 0; }
            else buf[got] = 0;
        }
    }
    if(pid >= 0 && pid < MAX_PROCS){
        if(idx_cache[pid].buf) kfree(idx_cache[pid].buf);
        idx_cache[pid].buf = buf;
        idx_cache[pid].len = got;
        idx_cache[pid].dl = dl;
        idx_cache[pid].valid = 1;
        {
            u32 yl = (u32)strlen(idxpath);
            if(yl >= sizeof idx_cache[pid].idxpath) yl = sizeof idx_cache[pid].idxpath - 1;
            memcpy(idx_cache[pid].idxpath, idxpath, yl);
            idx_cache[pid].idxpath[yl] = 0;
        }
    }
    *got_out = got;
    *dl_out = dl;
    return buf;
}
/* Exact-case comparison of alen bytes against a NUL-terminated string.
 * Path-suffix matching must be case-sensitive like a real Linux FS: if
 * "Lib/os.py" (capital L, a Windows-layout landmark CPython probes for)
 * matched "usr/lib/python3.13/os.py" case-insensitively, CPython's
 * getpath would take the Windows branch and never add the real stdlib. */
static int eq_exact(const char *a, u32 alen, const char *b){
    u32 i = 0;
    while(i < alen && a[i] && b[i]){ if(a[i] != b[i]) return 0; i++; }
    return i == alen && b[i] == 0;
}
/* orig (olen bytes, "./" already stripped) equals norm or ends with "/"+norm */
static int ci_suffix_match(const char *orig, u32 olen, const char *norm, u32 nlen){
    if(olen == nlen) return eq_exact(orig, olen, norm);
    if(olen > nlen && orig[olen - nlen - 1] == '/') return eq_exact(orig + olen - nlen, nlen, norm);
    return 0;
}
/* orig starts with norm + "/" (ci): norm is a virtual directory prefix */
static int ci_prefix_match(const char *orig, u32 olen, const char *norm, u32 nlen){
    if(olen <= nlen || orig[nlen] != '/') return 0;
    return ci_eq(orig, nlen, norm);
}
/* Find norm as whole path components inside orig (ci); on hit *at_out is the
 * offset of norm within orig. Used to resolve relative probes like
 * "lib/python3.13" against packaged "usr/lib/python3.13/..." trees. */
static int ci_find_components(const char *orig, u32 olen, const char *norm, u32 nlen, u32 *at_out){
    if(!nlen || olen < nlen) return 0;
    for(u32 i = 0; i + nlen <= olen; i++){
        if(!eq_exact(orig + i, nlen, norm)) continue;
        int start_ok = (i == 0) || orig[i - 1] == '/';
        int end_ok = (i + nlen == olen) || orig[i + nlen] == '/';
        if(start_ok && end_ok){ *at_out = i; return 1; }
    }
    return 0;
}
static int lresolve(int pid, const char *norm, char *out, int max, int write){
    char up[96];
    u32 n = 0;
    while(norm[n] && n < sizeof up - 1){
        char c = norm[n];
        up[n] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
        n++;
    }
    up[n] = 0;
    if(write || fat_exists(up) || fat_is_dir(up)){
        if((int)n + 1 > max) return -1;
        strcpy(out, up);
        return 0;
    }
    /* INDEX.TXT lookup, in priority order: exact/suffix path match (the
     * proper file for /usr/lib/python3.11/encodings/__init__.py), then a
     * virtual-directory prefix (out = "\x01"+norm, opened as a vdir), then
     * basename match (library sonames). */
    char idxpath[96];
    int dl = 0;
    u32 got = 0;
    char *buf = lread_index(pid, &got, idxpath, sizeof idxpath, &dl);
    if(!buf){
        if(strstr(norm, "python3.13")){
            const char *s = "[lres-noidx] norm=";
            while(*s) serial_putc(*s++);
            for(const char *p = norm; *p; p++) serial_putc(*p);
            serial_putc('\n');
        }
        return -1;
    }
    const char *want = strrchr(norm, '/');
    want = want ? want + 1 : norm;
    u32 wlen = (u32)strlen(want);
    u32 nlen = (u32)strlen(norm);
    char stored[40];
    char vdir_full[96];
    vdir_full[0] = 0;
    int have_suffix = 0, have_base = 0, have_vdir = 0, have_strip = 0;
    char stored_strip[40];
    /* Suffix candidates of norm: strip leading components progressively so
     * exe-dir-prefixed probes (APPS/PYTEST/lib/python3.13/os.py from
     * CPython's getpath via /proc/self/exe) match packaged usr/lib/... paths. */
    const char *suff[10];
    u32 suff_len[10];
    int nsuff = 0;
    suff[nsuff] = norm; suff_len[nsuff] = nlen; nsuff++;
    for(const char *s = norm; *s && nsuff < 10; s++)
        if(*s == '/'){ suff[nsuff] = s + 1; suff_len[nsuff] = (u32)strlen(s + 1); nsuff++; }
    char *p = buf;
    while(*p){
        if(have_suffix) break;
        char *eol = strchr(p, '\n');
        u32 ll = eol ? (u32)(eol - p) : (u32)strlen(p);
        u32 arrow = 0; int has = 0;
        for(u32 i = 0; i + 4 <= ll; i++)
            if(p[i] == ' ' && p[i+1] == '-' && p[i+2] == '>' && p[i+3] == ' '){ arrow = i; has = 1; break; }
        if(has){
            u32 ostart = (arrow >= 2 && p[0] == '.' && p[1] == '/') ? 2 : 0;
            u32 olen = arrow - ostart;
            const char *orig = p + ostart;
            /* stored name (for suffix/basename candidates) */
            char stmp[40];
            u32 k = 0;
            while(arrow + 4 + k < ll && p[arrow + 4 + k] != ' ' && k < sizeof stmp - 1){
                stmp[k] = p[arrow + 4 + k]; k++;
            }
            stmp[k] = 0;
            int usable = k && strcmp(stmp, "SKIPPED") != 0;
            if(usable && ci_suffix_match(orig, olen, suff[0], suff_len[0])){
                strcpy(stored, stmp);
                have_suffix = 1;
            } else if(usable && !have_strip){
                for(int si = 1; si < nsuff && !have_strip; si++){
                    /* Stripped candidates need >= 2 components: a lone final
                     * component ("Setup.local") would spuriously match deep
                     * files and mislead landmark checks (CPython getpath
                     * took its build-tree branch from exactly that). */
                    if(!strchr(suff[si], '/')) continue;
                    if(ci_suffix_match(orig, olen, suff[si], suff_len[si])){
                        strcpy(stored_strip, stmp);
                        have_strip = 1;
                    }
                }
            }
            if(!have_suffix && !have_vdir){
                /* virtual directory: a norm suffix occurs as whole components
                 * inside orig (e.g. probe "lib/python3.13" against
                 * "usr/lib/python3.13/os.py") - carry the FULL prefix so
                 * listings and nested opens resolve correctly. */
                for(int si = 0; si < nsuff && !have_vdir; si++){
                    u32 at = 0;
                    if(ci_find_components(orig, olen, suff[si], suff_len[si], &at) && at + suff_len[si] < olen){
                        u32 fl = at + suff_len[si];
                        if(fl < sizeof vdir_full){
                            memcpy(vdir_full, orig, fl);
                            vdir_full[fl] = 0;
                            have_vdir = 1;
                        }
                    }
                }
            }
            if(!have_suffix && usable && !have_base && nlen == wlen){
                /* basename fallback only for single-component norms (bare
                 * sonames): multi-component paths must match by suffix/vdir,
                 * never by a deep basename coincidence (landmark probes). */
                u32 bl = olen;
                while(bl > 0 && orig[bl - 1] != '/') bl--;
                if(olen - bl == wlen && ci_eq(orig + bl, wlen, want)){
                    strcpy(stored, stmp);
                    have_base = 1;
                }
            }
        }
        p = eol ? eol + 1 : p + ll;
    }
    /* buf is cache-owned (lread_index): do not free */
    if(have_suffix){
        if(dl + (int)strlen(stored) + 1 > max) return -1;
        if(dl) memcpy(out, idxpath, dl);
        strcpy(out + dl, stored);
        return 0;
    }
    if(have_vdir){
        u32 fl = (u32)strlen(vdir_full);
        if((int)fl + 2 > max) return -1;
        out[0] = 1;                      /* virtual-dir marker (see lpath_fat) */
        strcpy(out + 1, vdir_full);
        return 0;
    }
    if(have_strip){
        if(dl + (int)strlen(stored_strip) + 1 > max) return -1;
        if(dl) memcpy(out, idxpath, dl);
        strcpy(out + dl, stored_strip);
        return 0;
    }
    if(have_base){
        if(dl + (int)strlen(stored) + 1 > max) return -1;
        if(dl) memcpy(out, idxpath, dl);
        strcpy(out + dl, stored);
        return 0;
    }
    return -1;
}

/* Normalize to a FAT path, resolve package-relative library paths, then
 * auth-check like Am-Droid. */
static int lpath_fat(u64 va, char *out, int max, int pid, int write){
    char raw[96];
    if(lpath(va, raw, sizeof raw) < 0) return -1;
    char *p = raw;
    while(*p == '/') p++;
    while(p[0] == '.' && p[1] == '/') p += 2;
    if(strstr(p, "..")) return -1;
    if(!write && (!*p || (p[0] == '.' && !p[1]))){ out[0] = 0; return 0; }  /* "/" or "." = FAT root */
    if(!*p) return -1;
    if(lresolve(pid, p, out, max, write) < 0) return -1;
    if(out[0] == 1) return 0;            /* virtual directory: no FAT path to auth-check */
    return auth_may_as(proc_uid(pid), out, write) ? 0 : -1;
}

static u64 do_lwrite(int pid, u64 fd, u64 va, u64 len){
    if(fd < 3){
        int t = lfile_stdio_target(pid, (int)fd);
        if(t >= 0 && (u64)t != fd){
            u64 r = lfile_write(pid, (u64)t, va, len);
            return r == (u64)-1 ? LERR(EIO_) : r;
        }
    }
    if(fd == 1 || fd == 2){
        if(!lrange(va, len)) return LERR(LEFAULT);
        u64 cr3 = lcr3();
        for(u64 i = 0; i < len; i++){
            char c;
            vm_copy_from_user(cr3, va + i, &c, 1);
            console_putc(c);
        }
        console_puts("");
        return len;
    }
    u64 r = lfile_write(pid, fd, va, len);
    if(r == (u64)-2) return LERR(11 /* EAGAIN */);
    return r == (u64)-1 ? LERR(EIO_) : r;
}
static u64 do_lread(int pid, u64 fd, u64 va, u64 len){
    if(fd < 3){
        int t = lfile_stdio_target(pid, (int)fd);
        if(t >= 0 && (u64)t != fd){
            u64 r = lfile_read(pid, (u64)t, va, len);
            return r == (u64)-1 ? LERR(EIO_) : r;
        }
    }
    if(fd == 0){
        if(!lrange(va, len)) return LERR(LEFAULT);
        u64 cr3 = lcr3();
        u64 n = 0;
        for(;;){
            int c = -1;
            if(serial_has_input()) c = serial_getc();
            else if(keyboard_has_input()) c = keyboard_getchar();
            if(c < 0){ proc_idle(); if(n) break; continue; }
            char ch = (char)c;
            if(vm_copy_to_user(cr3, va + n, &ch, 1) != 0) break;
            n++;
            if(ch == '\n' || n >= len) break;
        }
        return n;
    }
    u64 r = lfile_read(pid, fd, va, len);
    if(r == (u64)-2) return LERR(11 /* EAGAIN */);
    return r == (u64)-1 ? LERR(EIO_) : r;
}

/* ---- per-address-space brk (threads share one heap: keyed by cr3) ---- */
#define LBRK_PAGES 256u
#define LSPACE_MAX 16
static struct { u64 cr3, base, cur; int used; } brks[LSPACE_MAX];
static struct { u64 cr3, cursor; int used; } lmaps[LSPACE_MAX];
static int lspace_slot(u64 cr3, int create){
    for(int i = 0; i < LSPACE_MAX; i++)
        if(brks[i].used && brks[i].cr3 == cr3) return i;
    if(!create) return -1;
    for(int i = 0; i < LSPACE_MAX; i++)
        if(!brks[i].used){ brks[i].cr3 = cr3; brks[i].used = 1; return i; }
    return -1;
}
static int lmap_slot(u64 cr3){
    for(int i = 0; i < LSPACE_MAX; i++)
        if(lmaps[i].used && lmaps[i].cr3 == cr3) return i;
    for(int i = 0; i < LSPACE_MAX; i++)
        if(!lmaps[i].used){ lmaps[i].cr3 = cr3; lmaps[i].cursor = 0x44000000ULL; lmaps[i].used = 1; return i; }
    return -1;
}
static u64 do_lbrk(int pid, u64 addr){
    (void)pid;
    int bi = lspace_slot(lcr3(), 1);
    if(bi < 0) return LERR(LENOMEM);
    if(!brks[bi].base){
        brks[bi].base = VM_USER_BASE + 0x3000000ULL;   /* 0x43000000: clear of PIE images (0x42000000+) and stack */
        brks[bi].cur = brks[bi].base;
    }
    u64 end = brks[bi].base + (u64)LBRK_PAGES * 4096;
    if(addr == 0) return brks[bi].cur;
    if(addr < brks[bi].base || addr > end) return brks[bi].cur;
    u64 cr3 = lcr3();
    for(u64 va = brks[bi].base; va < addr; va += 4096)
        if(!vm_lookup(cr3, va)) vm_alloc_user_page(cr3, va);
    brks[bi].cur = addr;
    return brks[bi].cur;
}

/* ---- mmap arena ----------------------------------------------------------
 * Bump allocator per process in the private slot-1 region (0x44000000 up,
 * below the signal trampoline at 0x5FFF0000). Supports anonymous mappings
 * (zeroed private pages) and file mappings (pages copied from the fd's
 * buffered file at the given offset — private copies, so writes never
 * touch the disk image). MAP_FIXED places the mapping at the hint. This is
 * what a dynamic loader (ld.so) needs to map shared libraries. */
#define LMAP_END  0x5E000000ULL
static u64 do_lmmap(int pid, u64 addr, u64 len, u64 flags, u64 fd, u64 off){
    if(len == 0) len = 4096;
    if(len > 256ULL * 1024 * 1024) return LERR(LENOMEM);
    u64 pages = (len + 4095) / 4096;
    u64 need = pages * 4096;
    int fixed = (flags & 0x10) != 0 || (flags & 0x100000) != 0; /* MAP_FIXED | MAP_FIXED_NOREPLACE (glibc segment maps) */
    int anon  = (flags & 0x20) != 0;                     /* MAP_ANONYMOUS */
    u64 target;
    if(fixed && addr >= 0x400000ULL && !(addr & 4095) && addr + need <= VM_USER_LIMIT && addr + need >= addr){
        target = addr;
    } else {
        int li = lmap_slot(lcr3());      /* per-address-space bump cursor (threads share) */
        if(li < 0) return LERR(LENOMEM);
        target = lmaps[li].cursor;
        if(target + need + 4096 > LMAP_END) return LERR(LENOMEM);
        lmaps[li].cursor = target + need + 4096;
    }
    u64 cr3 = lcr3();
    for(u64 i = 0; i < pages; i++){
        u64 va = target + i * 4096;
        u64 pg = vm_lookup(cr3, va);
        if(!pg){
            pg = vm_alloc_user_page(cr3, va);           /* zeroed */
            if(!pg) return LERR(LENOMEM);
        } else if(anon || fixed){
            memset(pmm_phys_ptr(pg), 0, 4096);
        }
        if(!anon && fd >= 3){
            int r = lfile_read_at(pid, fd, off + i * 4096, pmm_phys_ptr(pg), 4096);
            if(r < 0) return LERR(LEIO);
            if((u32)r < 4096) memset(pmm_phys_ptr(pg) + r, 0, 4096 - (u32)r);
        }
    }
    return target;
}

static u64 xs_state = 0x9E3779B97F4A7C15ULL;
static u64 do_getrandom(u64 va, u64 len){
    if(!lrange(va, len)) return LERR(LEFAULT);
    u64 cr3 = lcr3();
    for(u64 i = 0; i < len; i++){
        xs_state ^= xs_state << 13; xs_state ^= xs_state >> 7; xs_state ^= xs_state << 17;
        char c = (char)(xs_state >> 56);
        if(vm_copy_to_user(cr3, va + i, &c, 1) != 0) return LERR(LEFAULT);
    }
    return len;
}

/* x86-64 struct stat (144 bytes). Fill dev/ino/mode/size/nlink/blksize/blocks.
 * dev+ino must be real: glibc's loader dedups objects by (dev,ino) file id —
 * all-zero ids make every library look like the main executable. */
static u64 do_lstat_buf(u64 buf_va, u32 size, u64 ino, u32 mode){
    u64 st[18];
    memset(st, 0, sizeof st);
    st[0] = 1;                        /* st_dev (offset 0) */
    st[1] = ino ? ino : 1;            /* st_ino (offset 8) */
    st[3] = mode;                     /* st_mode (offset 24) + st_uid (28) */
    st[6] = size;                     /* st_size (offset 48) */
    st[7] = 4096;                     /* st_blksize (offset 56) */
    st[8] = (size + 511) / 512;       /* st_blocks (offset 64) */
    st[2] = 1;
    if(!lrange(buf_va, sizeof st)) return LERR(LEFAULT);
    if(vm_copy_to_user(lcr3(), buf_va, st, sizeof st) != 0) return LERR(LEFAULT);
    return 0;
}

static u64 do_lopen(int pid, u64 path_va, u64 flags){
    char path[80];
    int write = (flags & 03) != 0;            /* O_WRONLY/O_RDWR */
    /* O_CREAT/O_TRUNC handled by the write path (buffered, saved on close) */
    if(lpath_fat(path_va, path, sizeof path, pid, write) < 0)
        return LERR(write ? LEACCES : LNOENT);
    if(path[0] == 1){                                   /* virtual directory (INDEX prefix) */
        if(write) return LERR(21 /* EISDIR */);
        int fd = lfile_open_vdir(pid, path + 1);
        return fd < 0 ? LERR(LEMFILE) : (u64)fd;
    }
    u64 r = lfile_open(pid, path, write);
    if(r == (u64)-1){
        u32 sz = 0;
        if(fat32_read_path(path, NULL, 0, &sz) != 0) return LERR(LNOENT);
        return LERR(LEACCES);
    }
    return r;
}

/* struct rlimit { u64 rlim_cur, rlim_max } for getrlimit/prlimit64. */
static void put_rlimit(u64 va, u64 resource){
    u64 cur = ~0ULL, max = ~0ULL;               /* RLIM_INFINITY */
    if(resource == 3){ cur = 8ULL << 20; max = 8ULL << 20; }        /* RLIMIT_STACK */
    else if(resource == 7){ cur = 1024; max = 1024; }               /* RLIMIT_NOFILE */
    else if(resource == 5){ cur = 0; max = 0; }                     /* RLIMIT_CORE */
    vm_copy_to_user(lcr3(), va, &cur, 8);
    vm_copy_to_user(lcr3(), va + 8, &max, 8);
}

static void put32(u64 va, u32 v){ vm_copy_to_user(lcr3(), va, &v, 4); }
static void put64(u64 va, u64 v){ vm_copy_to_user(lcr3(), va, &v, 8); }

/* clock_gettime: fill timespec (sec, nsec) from the 100 Hz tick counter. */
static u64 do_clock_gettime(u64 buf_va){
    u64 ticks = timer_ticks();
    u64 sec = ticks / 100, nsec = (ticks % 100) * 10000000ULL;
    if(!lrange(buf_va, 16)) return LERR(LEFAULT);
    if(vm_copy_to_user(lcr3(), buf_va, &sec, 8) != 0) return LERR(LEFAULT);
    if(vm_copy_to_user(lcr3(), buf_va + 8, &nsec, 8) != 0) return LERR(LEFAULT);
    return 0;
}

/* getdents64 is implemented in the fd layer (lfile_getdents, syscall.c):
 * real FAT directory listings for directory fds. */

/* uname: struct utsname { char sysname[65], nodename[65], release[65],
 * version[65], machine[65], domainname[65] } */
static void fill_uname(u64 va){
    char buf[6 * 65];
    memset(buf, 0, sizeof buf);
    strcpy(buf + 0 * 65, "Linux");
    strcpy(buf + 1 * 65, "amdroid");
    strcpy(buf + 2 * 65, AMDROID_VERSION);
    strcpy(buf + 3 * 65, "Am-Droid Linux ABI");
    strcpy(buf + 4 * 65, "x86_64");
    vm_copy_to_user(lcr3(), va, buf, sizeof buf);
}

/* sysinfo: struct sysinfo { i64 uptime; u64 loads[3]; u64 totalram; ... } */
static void fill_sysinfo(u64 va){
    u64 si[14];   /* struct sysinfo is 112 bytes; writing more smashes caller stacks */
    memset(si, 0, sizeof si);
    si[0] = timer_ticks() / 100;              /* uptime seconds */
    si[4] = 256ULL * 1024 * 1024;             /* totalram (nominal) */
    vm_copy_to_user(lcr3(), va, si, sizeof si);
}

/* readv/writev: struct iovec { void *iov_base; size_t iov_len } pairs. */
static u64 do_rwv(int pid, u64 fd, u64 iov_va, u64 cnt, int is_write){
    u64 total = 0;
    u64 cr3 = lcr3();
    for(u64 i = 0; i < cnt; i++){
        u64 base = 0, len = 0;
        vm_copy_from_user(cr3, iov_va + i * 16, &base, 8);
        vm_copy_from_user(cr3, iov_va + i * 16 + 8, &len, 8);
        if(len == 0) continue;
        u64 r = is_write ? do_lwrite(pid, fd, base, len) : do_lread(pid, fd, base, len);
        if((i64)r < 0) return total ? total : r;
        total += r;
        if(r < len) break;
    }
    return total;
}

/* readlink/readlinkat: /proc/self/exe resolves to the executable's FAT
 * path (CPython's getpath needs it); everything else: EINVAL if the path
 * exists (no symlinks on FAT), ENOENT otherwise. */
static u64 do_lreadlink(int pid, u64 path_va, u64 buf_va, u64 size){
    char raw[96];
    if(lpath(path_va, raw, sizeof raw) < 0) return LERR(LEFAULT);
    char *p = raw;
    while(*p == '/') p++;
    if(strcmp(p, "proc/self/exe") == 0){
        const char *exe = proc_exepath(pid);
        if(!exe[0]) return LERR(LNOENT);
        char full[80];
        full[0] = '/';
        u32 i = 0;
        while(exe[i] && i + 1 < sizeof full){ full[1 + i] = exe[i]; i++; }
        full[1 + i] = 0;
        u64 n = i + 1;
        if(n > size) n = size;
        if(!lrange(buf_va, n) || vm_copy_to_user(lcr3(), buf_va, full, n) != 0)
            return LERR(LEFAULT);
        return n;
    }
    char fpath[80];
    if(lpath_fat(path_va, fpath, sizeof fpath, pid, 0) == 0) return LERR(22 /* EINVAL */);
    return LERR(LNOENT);
}

/* sockaddr_in from user memory: family u16, port BE16, addr bytes a.b.c.d.
 * Returns 0 ok (host-order ip/port filled), -1 bad. */
static int parse_sockaddr_in(u64 va, u32 *ip, u16 *port){
    u8 b[16];
    if(!va || vm_copy_from_user(lcr3(), va, b, sizeof b) != 0) return -1;
    u16 fam = b[0] | (b[1] << 8);
    if(fam != 2 /* AF_INET */) return -1;
    *port = (u16)((b[2] << 8) | b[3]);
    *ip = ((u32)b[4] << 24) | ((u32)b[5] << 16) | ((u32)b[6] << 8) | b[7];
    return 0;
}
static void put_sockaddr_in(u64 va, u32 ip, u16 port){
    u8 b[16];
    memset(b, 0, sizeof b);
    b[0] = 2;
    b[2] = (u8)(port >> 8); b[3] = (u8)port;
    b[4] = (u8)(ip >> 24); b[5] = (u8)(ip >> 16); b[6] = (u8)(ip >> 8); b[7] = (u8)ip;
    vm_copy_to_user(lcr3(), va, b, sizeof b);
}

/* ---- pipe / poll / select ---- */
static u64 do_pipe(int pid, u64 fds_va){
    int rfd = -1, wfd = -1;
    if(lfile_pipe(pid, &rfd, &wfd) != 0) return LERR(LEMFILE);
    put32(fds_va, (u32)rfd);
    put32(fds_va + 4, (u32)wfd);
    return 0;
}

/* Readiness mask for poll/select: POLLIN=1, POLLOUT=4, POLLERR=8, POLLHUP=0x10. */
static int fd_ready_mask(int pid, u64 fd){
    if(fd < 3){
        int t = lfile_stdio_target(pid, (int)fd);
        if(t >= 0 && (u64)t != fd) fd = (u64)t;
        else return fd == 0 ? 1 : 4;
    }
    int kd = lfile_kind(pid, fd);
    if(kd < 0) return 0x18;                       /* POLLHUP|POLLERR */
    if(kd == 2){
        int count = 0, writers = 0, isr = 0;
        if(lfile_pipe_info(pid, fd, &count, &writers, &isr) != 0) return 0;
        if(isr) return count > 0 ? 1 : (writers > 0 ? 0 : 0x11);
        return 4;
    }
    if(kd == 3) return 5;
    if(kd == 5){
        int m = lfile_sock_ready(pid, fd);
        return m >= 0 ? m : 0x18;
    }
    if(kd == 6){
        int m = lfile_inet_ready(pid, fd);
        return m >= 0 ? m : 0x18;
    }
    if(kd == 7){
        int m = lfile_udp_ready(pid, fd);
        return m >= 0 ? m : 0x18;
    }
    if(kd == 8){
        int m = lfile_eventfd_ready(pid, fd);
        return m >= 0 ? m : 0x18;
    }
    return 1 | 4;                                  /* regular file/dir: always ready */
}

static u64 do_poll(int pid, u64 fds_va, u64 nfds, i64 timeout_ms){
    if(nfds > 256) return LERR(LEINVAL);
    if(nfds && !lrange(fds_va, nfds * 8)) return LERR(LEFAULT);
    for(int pass = 0; pass < 2; pass++){
        int ready = 0;
        for(u64 i = 0; i < nfds; i++){
            int fd = -1;
            u16 ev = 0, rev = 0;
            vm_copy_from_user(lcr3(), fds_va + i * 8, &fd, 4);
            vm_copy_from_user(lcr3(), fds_va + i * 8 + 4, &ev, 2);
            if(fd >= 0){
                int m = fd_ready_mask(pid, (u64)fd);
                rev = (u16)((m & ev) | (m & 0x18));
                if(rev) ready++;
            }
            vm_copy_to_user(lcr3(), fds_va + i * 8 + 6, &rev, 2);
        }
        if(ready || pass == 1) return (u64)ready;
        if(timeout_ms == 0) return 0;
        proc_sleep_ticks(timeout_ms > 0 ? (u32)((timeout_ms + 9) / 10) : 1);
    }
    return 0;
}

static u64 do_select(int pid, u64 nfds, u64 rset, u64 wset, u64 xset, u64 tv_va){
    if(nfds > 1024) nfds = 1024;
    u64 sets[3] = { rset, wset, xset };
    u8 inb[3][128], outb[3][128];
    for(int s = 0; s < 3; s++){
        memset(inb[s], 0, 128);
        memset(outb[s], 0, 128);
        if(sets[s] && lrange(sets[s], 128)) vm_copy_from_user(lcr3(), sets[s], inb[s], 128);
    }
    for(int pass = 0; pass < 2; pass++){
        int ready = 0;
        memset(outb, 0, sizeof outb);
        for(u64 fd = 0; fd < nfds; fd++){
            int m = fd_ready_mask(pid, fd);
            u8 bit = (u8)(1u << (fd & 7));
            int byte = (int)(fd >> 3);
            if((inb[0][byte] & bit) && (m & 1)){ outb[0][byte] |= bit; ready++; }
            if((inb[1][byte] & bit) && (m & 4)){ outb[1][byte] |= bit; ready++; }
            if((inb[2][byte] & bit) && (m & 8)){ outb[2][byte] |= bit; ready++; }
        }
        if(ready || pass == 1){
            for(int s = 0; s < 3; s++)
                if(sets[s] && lrange(sets[s], 128)) vm_copy_to_user(lcr3(), sets[s], outb[s], 128);
            return (u64)ready;
        }
        u64 ticks = 1;
        if(tv_va){
            i64 sec = 0, usec = 0;
            vm_copy_from_user(lcr3(), tv_va, &sec, 8);
            vm_copy_from_user(lcr3(), tv_va + 8, &usec, 8);
            ticks = (u64)(sec * 100 + usec / 10000);
            if(ticks == 0) return 0;
        }
        proc_sleep_ticks(ticks > 1000 ? 1000 : (u32)ticks);
    }
    return 0;
}

/* getdents64 on a virtual directory fd (kind 4): entries are the INDEX.TXT
 * paths under the dir's Linux prefix (files directly below, subdir names
 * deduplicated). pos (via lfile_seek) is the entry index. */
static u64 do_vgetdents(int pid, u64 fd, u64 va, u64 len){
    const char *vdir = lfile_path(pid, fd);
    if(!vdir) return LERR(9 /* EBADF */);
    u32 vlen = (u32)strlen(vdir);
    char idxpath[96];
    int dl = 0;
    u32 got = 0;
    char *buf = lread_index(pid, &got, idxpath, sizeof idxpath, &dl);
    if(!buf) return LERR(LNOENT);
    static char vnames[1024][64];
    static u8 visdir[1024];
    int nn = 0;
    char *p = buf;
    while(*p && nn < 1024){
        char *eol = strchr(p, '\n');
        u32 ll = eol ? (u32)(eol - p) : (u32)strlen(p);
        u32 arrow = 0; int has = 0;
        for(u32 i = 0; i + 4 <= ll; i++)
            if(p[i] == ' ' && p[i+1] == '-' && p[i+2] == '>' && p[i+3] == ' '){ arrow = i; has = 1; break; }
        if(has){
            u32 ostart = (arrow >= 2 && p[0] == '.' && p[1] == '/') ? 2 : 0;
            u32 olen = arrow - ostart;
            const char *orig = p + ostart;
            if(ci_prefix_match(orig, olen, vdir, vlen)){
                const char *rest = orig + vlen + 1;
                u32 rlen = olen - vlen - 1;
                u32 cl = 0;
                while(cl < rlen && rest[cl] != '/') cl++;
                int subdir = cl < rlen;
                u32 cn = cl < 63 ? cl : 63;
                char tmp[64];
                memcpy(tmp, rest, cn);
                tmp[cn] = 0;
                int dup = 0;
                for(int j = 0; j < nn; j++)
                    if(strcmp(vnames[j], tmp) == 0){ dup = 1; break; }
                if(!dup){
                    strcpy(vnames[nn], tmp);
                    visdir[nn] = subdir ? 1 : 0;
                    nn++;
                }
            }
        }
        p = eol ? eol + 1 : p + ll;
    }
    /* buf is cache-owned (lread_index): do not free */
    u64 pos64 = lfile_seek(pid, fd, 0, 1);
    u32 idx = pos64 == (u64)-1 ? 0 : (u32)pos64;
    u64 off = 0;
    u64 cr3 = lcr3();
    while(idx < (u32)(nn + 2)){
        const char *name;
        int isdir;
        u64 ino;
        if(idx == 0){ name = "."; isdir = 1; ino = lfile_ino_of(vdir); }
        else if(idx == 1){ name = ".."; isdir = 1; ino = lfile_ino_of(vdir) ^ 0x5EEDULL; }
        else {
            name = vnames[idx - 2];
            isdir = visdir[idx - 2];
            char full[160];
            u32 k = 0;
            while(vdir[k] && k < sizeof full - 66) k++;
            memcpy(full, vdir, k);
            if(k && full[k-1] != '/') full[k++] = '/';
            u32 j = 0;
            while(name[j] && k < sizeof full - 1) full[k++] = name[j++];
            full[k] = 0;
            ino = lfile_ino_of(full);
        }
        u32 nl = (u32)strlen(name);
        u32 reclen = (19 + nl + 1 + 7) & ~7u;
        if(off + reclen > len) break;
        u8 ty = isdir ? 4 : 8;
        u16 rl = (u16)reclen;
        u64 doff = idx + 1;
        if(vm_copy_to_user(cr3, va + off, &ino, 8) != 0) return LERR(LEFAULT);
        vm_copy_to_user(cr3, va + off + 8, &doff, 8);
        vm_copy_to_user(cr3, va + off + 16, &rl, 2);
        vm_copy_to_user(cr3, va + off + 18, &ty, 1);
        vm_copy_to_user(cr3, va + off + 19, name, nl + 1);
        off += reclen;
        idx++;
    }
    lfile_seek(pid, fd, (i64)idx, 0);
    return off;
}

/* Called by elf_spawn_linux so a reused pid slot starts with fresh
 * brk/mmap state for its (new) address space. brk/mmap state is keyed by
 * cr3 (shared across threads of a process); the INDEX cache is per-pid. */
void linux_abi_begin(int pid){
    if(pid < 0 || pid >= MAX_PROCS) return;
    u64 cr3 = proc_cr3_of(pid);
    for(int i = 0; i < LSPACE_MAX; i++){
        if(brks[i].used && brks[i].cr3 == cr3){ brks[i].used = 0; brks[i].base = 0; brks[i].cur = 0; }
        if(lmaps[i].used && lmaps[i].cr3 == cr3){ lmaps[i].used = 0; lmaps[i].cursor = 0; }
    }
    if(idx_cache[pid].buf){ kfree(idx_cache[pid].buf); idx_cache[pid].buf = NULL; }
    idx_cache[pid].valid = 0;
    idx_cache[pid].len = 0;
}

/* Thread creation: brk/mmap state is shared via the common cr3 (no reset);
 * only the INDEX cache gets a private copy for the child slot. */
void linux_abi_clone_state(int parent, int child){
    if(parent >= 0 && parent < MAX_PROCS && child >= 0 && child < MAX_PROCS){
        if(idx_cache[child].buf){ kfree(idx_cache[child].buf); idx_cache[child].buf = NULL; }
        idx_cache[child].valid = 0;
        if(idx_cache[parent].valid && idx_cache[parent].buf){
            /* copy the parent's INDEX cache (read-only contents; a private
             * copy keeps slot-reuse frees from dangling the parent) */
            char *nb = kmalloc(idx_cache[parent].len + 1);
            if(nb){
                memcpy(nb, idx_cache[parent].buf, idx_cache[parent].len + 1);
                idx_cache[child].buf = nb;
                idx_cache[child].len = idx_cache[parent].len;
                idx_cache[child].dl = idx_cache[parent].dl;
                idx_cache[child].valid = 1;
                memcpy(idx_cache[child].idxpath, idx_cache[parent].idxpath, sizeof idx_cache[child].idxpath);
            }
        }
    }
}

u64 *linux_syscall_dispatch(u64 *frame){
    int pid = proc_current();
    u64 num = frame[14];
    /* Linux syscall-arg registers: rdi rsi rdx r10 r8 r9 (the `syscall`
     * instruction puts the return RIP in rcx, so arg4 is r10, not rcx). */
    u64 a1 = frame[9], a2 = frame[10], a3 = frame[11];
    u64 a4 = frame[5];    /* r10: 4th argument */
    u64 a5 = frame[7];    /* r8:  5th argument */
    u64 a6 = frame[6];    /* r9:  6th argument */
    u64 res;
    switch(num){
        case 0:  res = do_lread(pid, a1, a2, a3); break;              /* read */
        case 1:  res = do_lwrite(pid, a1, a2, a3); break;             /* write */
        case 2:  res = do_lopen(pid, a1, a2); break;                  /* open */
        case 3:  if(a1 < 3){                                          /* close(stdio): succeed quietly */
                     lfile_stdio_clear(pid, (int)a1);
                     res = 0;
                 } else {
                     res = lfile_close(pid, a1);
                     if(res == (u64)-1) res = LERR(9 /* EBADF */);
                 }
                 break;
        case 4: case 6: {                                            /* stat, lstat */
            char path[80];
            if(lpath_fat(a1, path, sizeof path, pid, 0) < 0) res = LERR(LNOENT);
            else if(!path[0] || path[0] == 1) res = do_lstat_buf(a2, 0, lfile_ino_of(path[0] == 1 ? path + 1 : ""), 0040755u);   /* root/virtual dir */
            else if(fat_is_dir(path)) res = do_lstat_buf(a2, 0, lfile_ino_of(path), 0040755u);
            else { u32 sz = 0; res = fat32_read_path(path, NULL, 0, &sz) == 0 ? do_lstat_buf(a2, sz, lfile_ino_of(path), 0100644u) : LERR(LNOENT); }
            break; }
        case 5: {                                                    /* fstat */
            int kd = lfile_kind(pid, a1);
            if(kd < 0 && a1 >= 3) res = LERR(9);
            else {
                u32 mode = (kd == 1 || kd == 4) ? 0040755u : kd == 2 ? 0010644u : 0100644u;
                u64 sz = kd >= 0 ? lfile_size(pid, a1) : 0;
                res = do_lstat_buf(a2, (u32)(sz == (u64)-1 ? 0 : sz), lfile_ino(pid, a1), mode);
            }
            break; }
        case 262: {                                                  /* newfstatat */
            char path[80];
            if(lpath_fat(a2, path, sizeof path, pid, 0) < 0) res = LERR(LNOENT);
            else if(!path[0] || path[0] == 1) res = do_lstat_buf(a3, 0, lfile_ino_of(path[0] == 1 ? path + 1 : ""), 0040755u);
            else if(fat_is_dir(path)) res = do_lstat_buf(a3, 0, lfile_ino_of(path), 0040755u);
            else { u32 sz = 0; res = fat32_read_path(path, NULL, 0, &sz) == 0 ? do_lstat_buf(a3, sz, lfile_ino_of(path), 0100644u) : LERR(LNOENT); }
            break; }
        case 8: {                                                      /* lseek */
            u64 r = lfile_seek(pid, a1, (i64)a2, (int)a3);
            if(r == (u64)-1)
                res = LERR((a1 < 3 || lfile_kind(pid, a1) != 0) ? 29 /* ESPIPE */ : LEINVAL);
            else res = r;
            break; }
        case 9:  res = do_lmmap(pid, a1, a2, a4, a5, a6); break;        /* mmap(addr,len,prot,flags,fd,off) */
        case 10: res = 0; break;                                      /* mprotect (pages are already RW+X) */
        case 11: vm_unmap_range(lcr3(), a1, a2); res = 0; break; /* munmap */
        case 12: res = do_lbrk(pid, a1); break;                       /* brk */
        case 13: case 14: case 15: res = 0; break;                    /* rt_sigaction/sigprocmask/sigreturn stubs */
        case 16: {                                                    /* ioctl */
            if(a2 == 0x5401 || a2 == 0x5413) res = LERR(25 /* ENOTTY: no termios/winsize in the ABI */);
            else if(a2 == 0x541B){ if(a3) put32(a3, 0); res = 0; }    /* FIONREAD: nothing queued reporting */
            else res = 0;
            break; }
        case 17: {                                                     /* pread64(fd, buf, len, off in r10) */
            u64 r = lfile_pread(pid, a1, a2, a3, a4);
            res = r == (u64)-1 ? LERR(9 /* EBADF */) : r;
            break; }
        case 18: {                                                    /* pwrite64(fd,buf,len,off in r10) */
            u64 r = lfile_pwrite(pid, a1, a2, a3, a4);
            res = r == (u64)-1 ? LERR(9 /* EBADF */) : r;
            break; }
        case 19: res = do_rwv(pid, a1, a2, a3, 0); break;             /* readv */
        case 20: res = do_rwv(pid, a1, a2, a3, 1); break;             /* writev */
        case 21: {                                                    /* access */
            char path[80];
            res = lpath_fat(a1, path, sizeof path, pid, 0) == 0 ? 0 : LERR(LNOENT);
            break; }
        case 22: res = do_pipe(pid, a1); break;                       /* pipe */
        case 7:  res = do_poll(pid, a1, a2, (i64)a3); break;          /* poll */
        case 270: {                                                   /* ppoll(fds, nfds, tsp, sig) */
            i64 ms = -1;
            if(a3){
                i64 sec = 0, nsec = 0;
                vm_copy_from_user(lcr3(), a3, &sec, 8);
                vm_copy_from_user(lcr3(), a3 + 8, &nsec, 8);
                ms = sec * 1000 + nsec / 1000000;
            }
            res = do_poll(pid, a1, a2, ms);
            break; }
        case 23: res = do_select(pid, a1, a2, a3, a4, a5); break;     /* select */
        case 272: res = do_select(pid, a1, a2, a3, a4, a5); break;    /* pselect6 */
        case 28: res = 0; break;                                      /* madvise (stub: pages stay mapped) */
        case 95: res = 0; break;                                      /* umask (stub) */
        case 160: res = 0; break;                                     /* setrlimit (stub: getrlimit is canned) */
        case 24: res = 0; return sched_switch(frame);                 /* sched_yield */
        case 32: {                                                    /* dup */
            int r = lfile_dup(pid, (int)a1, 0);
            res = r < 0 ? LERR(9 /* EBADF */) : (u64)r;
            break; }
        case 33: case 289: {                                          /* dup2 / dup3 (flags ignored) */
            int r = lfile_dup2(pid, (int)a1, (int)a2);
            res = r < 0 ? LERR(9 /* EBADF */) : (u64)r;
            break; }
        case 35: {                                                    /* nanosleep */
            u64 sec = 0, nsec = 0;
            if(a1) { vm_copy_from_user(lcr3(), a1, &sec, 8); vm_copy_from_user(lcr3(), a1 + 8, &nsec, 8); }
            u64 ticks = sec * 100 + nsec / 10000000ULL;
            if(ticks) proc_sleep_ticks(ticks);
            res = 0;
            break; }
        case 39: res = (u64)pid; break;                               /* getpid */
        case 186: res = (u64)pid; break;                              /* gettid (single-threaded: tid == pid) */
        case 201: {                                                   /* time */
            u64 sec = timer_ticks() / 100;
            if(a1) put64(a1, sec);
            res = sec;
            break; }
        case 41: {                                                    /* socket(domain,type,protocol) */
            if(a1 != 2){ res = LERR(97 /* EAFNOSUPPORT: AF_INET only */); break; }
            if(a3 != 0 && a3 != 6 && a3 != 17){ res = LERR(93 /* EPROTONOSUPPORT */); break; }
            int fd;
            if((a2 & 0xf) == 1) fd = lfile_inet_create(pid);          /* SOCK_STREAM */
            else if((a2 & 0xf) == 2) fd = lfile_udp_create(pid);      /* SOCK_DGRAM */
            else { res = LERR(95 /* EOPNOTSUPP */); break; }
            res = fd < 0 ? LERR(LEMFILE) : (u64)fd;
            break; }
        case 49: {                                                    /* bind(fd,addr,len) */
            u32 ip; u16 port;
            if(parse_sockaddr_in(a2, &ip, &port) != 0){ res = LERR(22 /* EINVAL */); break; }
            res = (lfile_kind(pid, a1) == 7 ? lfile_udp_bind(pid, a1, ip, port)
                                            : lfile_inet_bind(pid, a1, ip, port)) == 0 ? 0 : LERR(9 /* EBADF */);
            break; }
        case 50: res = lfile_kind(pid, a1) == 7 ? LERR(95) : (lfile_inet_listen(pid, a1) == 0 ? 0 : LERR(9)); break;  /* listen(fd,backlog) */
        case 42: {                                                    /* connect(fd,addr,len) */
            u32 ip; u16 port;
            if(parse_sockaddr_in(a2, &ip, &port) != 0){ res = LERR(22); break; }
            if(lfile_kind(pid, a1) == 7){
                res = lfile_udp_connect(pid, a1, ip, port) == 0 ? 0 : LERR(9);
                break;
            }
            if(lfile_access(pid, a1) & 0x800){                       /* O_NONBLOCK: start + EINPROGRESS */
                res = lfile_inet_connect_nb(pid, a1, ip, port) == 0 ? LERR(115 /* EINPROGRESS */) : LERR(111);
                break;
            }
            res = lfile_inet_connect(pid, a1, ip, port) == 0 ? 0 : LERR(111 /* ECONNREFUSED */);
            break; }
        case 43: {                                                    /* accept(fd,addr,lenptr) */
            int nfd = -1; u32 peer = 0;
            if(lfile_inet_accept(pid, a1, &nfd, &peer) != 0){ res = LERR(9); break; }
            if(a2) put_sockaddr_in(a2, peer, 0);
            if(a3) put32(a3, 16);
            res = (u64)nfd;
            break; }
        case 54: res = lfile_valid(pid, a1) ? 0 : LERR(9); break;    /* setsockopt (stub ok) */
        case 55: {                                                    /* getsockopt(fd,level,optname,val,lenptr) */
            if(lfile_kind(pid, a1) != 6){ res = LERR(95); break; }
            u32 v = 0;
            if(a2 == 1 && a3 == 4){                                   /* SO_ERROR */
                int e = lfile_inet_conn_err(pid, a1);
                v = e > 0 ? (u32)e : 0;
            }
            else if(a2 == 1 && a3 == 3) v = 1;                        /* SO_TYPE = SOCK_STREAM */
            else if(a2 == 1 && (a3 == 7 || a3 == 8)) v = 65536;       /* SO_RCVBUF/SNDBUF */
            /* SO_ERROR (4) and everything else: report 0 */
            if(a4) put32(a4, v);
            if(a5) put32(a5, 4);
            res = 0;
            break; }
        case 53: {                                                    /* socketpair(domain,type,proto,fds) */
            if(a1 != 1){ res = LERR(97 /* EAFNOSUPPORT: AF_UNIX only */); break; }
            if(a4 == 0){ res = LERR(14 /* EFAULT */); break; }
            int afd = -1, bfd = -1;
            if(lfile_socketpair(pid, &afd, &bfd) != 0){ res = LERR(LEMFILE); break; }
            put32(a4, (u32)afd);
            put32(a4 + 4, (u32)bfd);
            res = 0;
            break; }
        case 44: {                                                    /* sendto(fd,buf,len,flags,addr,addrlen) */
            if(lfile_kind(pid, a1) == 7){
                u32 ip; u16 port;
                if(a5){
                    if(parse_sockaddr_in(a5, &ip, &port) != 0){ res = LERR(22); break; }
                } else if(lfile_udp_peer(pid, a1, &ip, &port) != 0){ res = LERR(89 /* EDESTADDRREQ */); break; }
                if(a3 > 1392){ res = LERR(90 /* EMSGSIZE */); break; }
                u64 r = lfile_udp_send(pid, a1, a2, a3, ip, port);
                res = r == (u64)-1 ? LERR(9) : r;
                break;
            }
            if(a4 && lfile_kind(pid, a1) == 5){ res = LERR(107 /* EISCONN */); break; }
            u64 r = lfile_write(pid, a1, a2, a3);
            res = r == (u64)-1 ? LERR(9 /* EBADF */) : r;
            break; }
        case 45: {                                                    /* recvfrom(fd,buf,len,flags,addr,addrlen) */
            if(lfile_kind(pid, a1) == 7){
                u32 sip = 0; u16 sport = 0;
                u64 r = lfile_udp_recv(pid, a1, a2, a3, &sip, &sport);
                if(r == (u64)-2){ res = LERR(11 /* EAGAIN */); break; }
                if(r == (u64)-1){ res = LERR(9); break; }
                if(a5) put_sockaddr_in(a5, sip, sport);
                if(a6) put32(a6, 16);
                res = r;
                break;
            }
            u64 r = lfile_read(pid, a1, a2, a3);
            if(r == (u64)-2){ res = LERR(11 /* EAGAIN */); break; }
            if(r == (u64)-1){ res = LERR(9 /* EBADF */); break; }
            if(a5 && lfile_kind(pid, a1) == 6){
                u32 peer = 0;
                if(lfile_inet_peer(pid, a1, &peer) == 0) put_sockaddr_in(a5, peer, 0);
                if(a6) put32(a6, 16);
            }
            res = r;
            break; }
        case 48: res = lfile_kind(pid, a1) == 5 ? 0 : LERR(95); break; /* shutdown (stub ok on socketpair) */
        case 56: {                                                    /* clone (threads only) */
            /* Supported: CLONE_VM thread creation (glibc pthread_create).
             * Fork-style clone without CLONE_VM is refused ENOSYS (there is
             * no execve for the child to run), as are unknown flag bits. */
            const u64 ALLOW = 0x100ULL | 0x200ULL | 0x400ULL | 0x800ULL | 0x10000ULL |
                              0x40000ULL | 0x80000ULL | 0x100000ULL | 0x200000ULL |
                              0x400000ULL | 0x1000000ULL | 0x100000000ULL /* CLONE_CLEAR_SIGHAND */;
            u64 fl = a1 & ~0xFFULL;                                   /* strip exit-signal byte */
            if(!(a1 & 0x100ULL)){ res = LERR(LENOSYS); break; }         /* no CLONE_VM: fork/vfork unsupported */
            if(fl & ~ALLOW){ res = LERR(LEINVAL); break; }
            if(!a2){ res = LERR(LEINVAL); break; }                    /* thread needs a stack */
            /* kernel clone arg order: (flags, stack, ptid, ctid, tls) */
            int child = proc_clone_thread(frame, a2, a5, (a1 & 0x80000ULL) != 0,
                                          (a1 & 0x200000ULL) ? a4 : 0,
                                          (a1 & 0x100000000ULL) != 0);
            if(child < 0){ res = LERR(12 /* ENOMEM */); break; }
            linux_abi_clone_state(pid, child);
            lfile_fork_table(pid, child, (a1 & 0x400ULL) != 0);
            if(a1 & 0x100000ULL) put32(a3, (u32)child);               /* CLONE_PARENT_SETTID */
            if(a1 & 0x1000000ULL) put32(a4, (u32)child);              /* CLONE_CHILD_SETTID */
            res = (u64)child;
            break; }
        case 57: case 58: case 59:
            res = LERR(LENOSYS); break;                               /* fork/vfork/execve */
        case 60: return proc_exit(frame, (int)a1);                    /* exit */
        case 61: res = LERR(LENOSYS); break;                          /* wait4 */
        case 62: res = LERR(LENOSYS); break;                          /* kill */
        case 63: fill_uname(a1); res = 0; break;                      /* uname */
        case 72: {                                                    /* fcntl */
            if(a2 == 0 || a2 == 1030){                                /* F_DUPFD / F_DUPFD_CLOEXEC */
                int r = lfile_dup(pid, (int)a1, (int)a3);
                res = r < 0 ? LERR(9 /* EBADF */) : (u64)r;
            }
            else if(a2 == 3){                                         /* F_GETFL */
                int m = lfile_access(pid, a1);
                res = m < 0 ? LERR(9) : (u64)m | 0x8000ULL;           /* + O_LARGEFILE */
            }
            else if(a2 == 4){                                         /* F_SETFL */
                res = lfile_set_nonblock(pid, a1, (a3 & 0x800) != 0) == 0 ? 0 : LERR(9);
            }
            else if(a2 == 1 || a2 == 2) res = 0;                      /* GETFD/SETFD */
            else res = LERR(LEINVAL);
            break; }
        case 73: res = 0; break;                                      /* flock */
        case 74: case 75: res = 0; break;                             /* fsync/fdatasync */
        case 77: res = lfile_truncate(pid, a1, a2) == 0 ? 0 : LERR(9 /* EBADF */); break; /* ftruncate */
        case 76: {                                                    /* truncate(path,len) */
            char path[80];
            if(lpath_fat(a1, path, sizeof path, pid, 1) < 0 || path[0] == 1){ res = LERR(LNOENT); break; }
            u64 fd = lfile_open(pid, path, 1);
            if(fd == (u64)-1){ res = LERR(LNOENT); break; }
            int rc = lfile_truncate(pid, fd, a2);
            lfile_close(pid, fd);
            res = rc == 0 ? 0 : LERR(9);
            break; }
        case 78: case 217: {                                           /* getdents/getdents64 */
            if(lfile_kind(pid, a1) == 4) res = do_vgetdents(pid, a1, a2, a3);
            else {
                u64 r = lfile_getdents(pid, a1, a2, a3);
                res = r == (u64)-1 ? LERR(lfile_valid(pid, a1) ? 20 /* ENOTDIR */ : 9 /* EBADF */) : r;
            }
            break; }
        case 79: {                                                    /* getcwd */
            const char *cwd = "/";
            if(a2 && a2 >= 2){
                if(vm_copy_to_user(lcr3(), a1, cwd, 2) == 0) res = 2; else res = LERR(LEFAULT);
            } else res = LERR(34 /* ERANGE */);
            break; }
        case 80: case 81: res = 0; break;                             /* chdir/fchdir (flat namespace) */
        case 89: res = do_lreadlink(pid, a1, a2, a3); break;          /* readlink */
        case 82: case 264: {                                          /* rename / renameat (dirfds ignored: flat) */
            u64 ova = a1, nva = a2;
            if(num == 264){ ova = a2; nva = a4; }
            char opath[80], npath[80];
            if(lpath_fat(ova, opath, sizeof opath, pid, 0) < 0 || lpath_fat(nva, npath, sizeof npath, pid, 1) < 0 ||
               opath[0] == 1 || npath[0] == 1){ res = LERR(LNOENT); break; }
            if(strcmp(opath, npath) == 0){ res = 0; break; }
            const char *oslash = strrchr(opath, '/'), *nslash = strrchr(npath, '/');
            size_t odirlen = oslash ? (size_t)(oslash - opath) : 0;
            size_t ndirlen = nslash ? (size_t)(nslash - npath) : 0;
            if(odirlen == ndirlen && strncmp(opath, npath, odirlen) == 0){
                res = fat32_rename_path(opath, npath + ndirlen + (nslash ? 1 : 0)) == 0 ? 0 : LERR(LNOENT);
                break;
            }
            u32 sz = 0;
            if(fat32_read_path(opath, NULL, 0, &sz) != 0){ res = LERR(LNOENT); break; }
            u8 *buf = kmalloc(sz ? sz : 1);
            if(!buf){ res = LERR(LEMFILE); break; }
            if(fat32_read_path(opath, buf, sz, &sz) != 0 || fat32_write_path(npath, buf, sz) != 0){
                kfree(buf); res = LERR(5 /* EIO */); break;
            }
            kfree(buf);
            fat32_delete_path(opath);
            res = 0;
            break; }
        case 87: {                                                    /* unlink(path) */
            char path[80];
            if(lpath_fat(a1, path, sizeof path, pid, 1) < 0 || path[0] == 1){ res = LERR(LNOENT); break; }
            res = fat32_delete_path(path) == 0 ? 0 : LERR(LNOENT);
            break; }
        case 83: case 84: case 85: case 86: case 88:
            res = LERR(LENOSYS); break;                               /* mkdir/rmdir/creat/link/readlinkat handled elsewhere */
        case 257: res = do_lopen(pid, a2, a3); break;                 /* openat */
        case 96:                                                      /* gettimeofday */
            put64(a1, timer_ticks() / 100);
            if(a2) put64(a2, (timer_ticks() % 100) * 10000);
            res = 0; break;
        case 97: {                                                     /* getrlimit(resource, old) */
            if(!a2) res = LERR(LEFAULT);
            else { put_rlimit(a2, a1); res = 0; }
            break; }
        case 98: {                                                    /* getrusage: zeroed rusage */
            if(a2){
                u8 z[144];
                memset(z, 0, sizeof z);
                if(!lrange(a2, sizeof z) || vm_copy_to_user(lcr3(), a2, z, sizeof z) != 0) res = LERR(LEFAULT);
                else res = 0;
            } else res = 0;
            break; }
        case 99: fill_sysinfo(a1); res = 0; break;                    /* sysinfo */
        case 100: {                                                    /* times: zeroed tms + tick count */
            if(a1){
                u8 z[32];
                memset(z, 0, sizeof z);
                if(!lrange(a1, sizeof z) || vm_copy_to_user(lcr3(), a1, z, sizeof z) != 0) res = LERR(LEFAULT);
                else res = timer_ticks();
            } else res = timer_ticks();
            break; }
        case 137: case 138: {                                          /* statfs / fstatfs */
            u64 buf_va = a2;
            u64 bs = fat32_cluster_bytes();
            u64 total = fat32_total_bytes(), freeb = fat32_free_bytes();
            u64 sf[15];
            memset(sf, 0, sizeof sf);
            sf[0] = 0x4D44ULL;                    /* f_type: 'MD' (FAT) */
            sf[1] = bs;                           /* f_bsize */
            sf[2] = bs ? total / bs : 0;          /* f_blocks */
            sf[3] = bs ? freeb / bs : 0;          /* f_bfree */
            sf[4] = sf[3];                        /* f_bavail */
            sf[5] = 0;                            /* f_files (unknown) */
            sf[6] = 0;                            /* f_ffree */
            sf[7] = 0;                            /* f_fsid */
            sf[8] = 255;                          /* f_namelen */
            sf[9] = bs;                           /* f_frsize */
            if(!lrange(buf_va, sizeof sf) || vm_copy_to_user(lcr3(), buf_va, sf, sizeof sf) != 0)
                res = LERR(LEFAULT);
            else res = 0;
            break; }
        case 102: res = (u64)proc_uid(pid); break;                    /* getuid */
        case 104: res = (u64)proc_uid(pid); break;                    /* getgid */
        case 105: res = (u64)proc_uid(pid); break;                    /* geteuid */
        case 106: res = (u64)proc_uid(pid); break;                    /* getegid */
        case 107: res = 0; break;                                     /* getgroups */
        case 108: case 109: case 110: case 117: case 119: case 121:
            res = 0; break;                                           /* set*gid/uid stubs */
        case 116: res = 0; break;                                     /* setgroups */
        case 120: case 122: res = LERR(LENOSYS); break;               /* getresuid/getresgid */
        case 135: res = 0; break;                                     /* personality */
        case 157: res = 0; break;                                     /* prctl (stub) */
        case 158: {                                                   /* arch_prctl: FS/GS bases are real MSRs */
            if(a1 == 0x1002 || a1 == 0x1001){                         /* ARCH_SET_FS / ARCH_SET_GS */
                u32 msr = a1 == 0x1002 ? 0xC0000100u : 0xC0000101u;
                __asm__ volatile("wrmsr"::"a"((u32)a2),"d"((u32)(a2 >> 32)),"c"(msr):"memory");
                res = 0;
            } else if(a1 == 0x1004 || a1 == 0x1003){                  /* ARCH_GET_FS / ARCH_GET_GS */
                u32 msr = a1 == 0x1004 ? 0xC0000100u : 0xC0000101u;
                u64 v = 0;
                __asm__ volatile("rdmsr":"=a"(*(u32*)&v),"=d"(*(u32*)((char*)&v + 4)):"c"(msr));
                if(a2 && vm_copy_to_user(lcr3(), a2, &v, 8) == 0) res = 0;
                else res = LERR(LEFAULT);
            } else if(a1 == 0x1005 || a1 == 0x1006){
                res = 0;                                              /* GET_CPUID etc: zero is fine */
            } else res = LERR(LEINVAL);
            break; }
        case 202: {                                                   /* futex */
            u32 fop = (u32)a2 & 0x7f;
            if(fop == 0 || fop == 9){                                 /* WAIT / WAIT_BITSET */
                u32 cur = 0;
                if(vm_copy_from_user(lcr3(), a1, &cur, 4) != 0){ res = LERR(LEFAULT); break; }
                if(cur != (u32)a3){ res = LERR(11 /* EAGAIN */); break; }
                /* timeout (a4/a6) ignored: block until woken (spurious wakes
                 * are reported as success; glibc rechecks the word). */
                frame[14] = 0;
                proc_futex_wait_mark(a1);
                return sched_switch(frame);
            } else if(fop == 1 || fop == 10){                         /* WAKE / WAKE_BITSET */
                res = (u64)proc_futex_wake(a1, (int)a3);
            } else res = LERR(LENOSYS);
            break; }
        case 218: res = (u64)pid; break;                              /* set_tid_address */
        case 228: res = do_clock_gettime(a2); break;                  /* clock_gettime */
        case 229: res = 0; break;                                     /* clock_nanosleep */
        case 231: return proc_exit(frame, (int)a1);                   /* exit_group */
        case 233: res = 0; break;                                     /* epoll_create1 (stub fd-less) */
        case 234: res = LERR(LENOSYS); break;                         /* epoll_ctl */
        case 235: res = 0; break;                                     /* epoll_wait (immediate timeout) */
        case 293: res = do_pipe(pid, a1); break;                      /* pipe2 (flags ignored) */
        case 290: {                                                   /* eventfd2(initial, flags) */
            int fd = lfile_eventfd(pid, a1);
            res = fd < 0 ? LERR(LEMFILE) : (u64)fd;
            break; }
        case 444: {                                                   /* landlock_create_ruleset(attr,size,flags) */
            if(a3 & 1){ res = 9; break; }                             /* VERSION query -> ABI level */
            int fd = lfile_eventfd(pid, 0);                           /* dummy ruleset fd */
            res = fd < 0 ? LERR(LEMFILE) : (u64)fd;
            break; }
        case 445: case 446: res = lfile_kind(pid, a1) == 8 ? 0 : LERR(9); break; /* landlock_add_rule / restrict_self (stub ok) */
        case 302: {                                                    /* prlimit64(pid, resource, new, old) */
            if(a4) put_rlimit(a4, a2);
            res = 0;
            break; }
        case 309: {                                                   /* getcpu */
            if(a1) put32(a1, 0);
            if(a2) put32(a2, 0);
            res = 0; break; }
        case 318: res = do_getrandom(a1, a2); break;                  /* getrandom */
        case 267: res = do_lreadlink(pid, a2, a3, a4); break;          /* readlinkat */
        case 273: res = 0; break;                                     /* set_robust_list */
        case 332: {                                                    /* statx(dirfd, path, flags, mask, buf) */
            char path[80];
            if(lpath_fat(a2, path, sizeof path, pid, 0) < 0) res = LERR(LNOENT);
            else {
                u32 sz = 0;
                int isdir = !path[0] || path[0] == 1;
                int bad = 0;
                if(!isdir && fat32_read_path(path, NULL, 0, &sz) != 0){
                    if(fat_is_dir(path)) isdir = 1;
                    else bad = 1;
                }
                if(bad) res = LERR(LNOENT);
                else {
                    /* struct statx (256 B): mask|blksize at 0, nlink/uid/gid/mode
                     * at 16, ino at 32, size at 40, blocks at 48 */
                    u8 sx[256];
                    memset(sx, 0, sizeof sx);
                    *(u32*)(sx + 0) = 0x00000FFFu;              /* mask: everything we fill */
                    *(u32*)(sx + 4) = 4096;                     /* blksize */
                    *(u32*)(sx + 16) = 1;                       /* nlink */
                    *(u16*)(sx + 28) = isdir ? 0040755u : 0100644u; /* mode */
                    *(u64*)(sx + 32) = lfile_ino_of(path);      /* ino */
                    *(u64*)(sx + 40) = sz;                      /* size */
                    *(u64*)(sx + 48) = (sz + 511) / 512;        /* blocks */
                    if(!lrange(a5, sizeof sx) || vm_copy_to_user(lcr3(), a5, sx, sizeof sx) != 0)
                        res = LERR(LEFAULT);
                    else res = 0;
                }
            }
            break; }
        case 334: res = 0; if(a1) put32(a1, 0); if(a2) put32(a2 + 4, 0); break; /* rseq (stub) */
        case 435: res = LERR(LENOSYS); break;                          /* clone3: honest ENOSYS (glibc falls back) */
        case 204: {                                                    /* sched_getaffinity(pid, size, mask) */
            if(!a2 || !a3) res = LERR(LEINVAL);
            else {
                u8 mask[8] = {1,0,0,0,0,0,0,0};                  /* one CPU */
                u64 n = a2 < 8 ? a2 : 8;
                if(vm_copy_to_user(lcr3(), a3, mask, n) != 0) res = LERR(LEFAULT);
                else res = n;
            }
            break; }
        case 269: {                                                    /* faccessat(dirfd, path, mode, flags) */
            char path[80];
            res = lpath_fat(a2, path, sizeof path, pid, 0) == 0 ? 0 : LERR(LNOENT);
            break; }
        case 436: res = 0; break;                                      /* close_range (stub) */
        default:
            console_printf("[linux] unhandled syscall %llu (pid %d)\n", (unsigned long long)num, pid);
            res = LERR(LENOSYS);
            break;
    }
    frame[14] = res;
    return frame;
}
