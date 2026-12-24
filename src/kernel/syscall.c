/* syscall.c — the system call interface for user programs.
 *
 * Files: open() reads the whole file into a kernel buffer (for reading) or
 * starts an empty buffer (for writing). Writes go into the buffer and are
 * saved to the disk by close(), so a crash mid-program leaves the old file.
 * Every open is checked against the calling process's user ID. */
#include "amdroid/syscall.h"
#include "amdroid/console.h"
#include "amdroid/sched.h"
#include "amdroid/timer.h"
#include "amdroid/vm.h"
#include "amdroid/fat32.h"
#include "amdroid/auth.h"
#include "amdroid/heap.h"
#include "amdroid/keyboard.h"
#include "amdroid/net.h"
#include "amdroid/serial.h"
#include "amdroid/types.h"
#include <string.h>

#define FD_MAX 16

/* Shared pipe state (both ends point at one pipebuf_t). */
typedef struct {
    u8 buf[65536];
    u32 head, tail, count;
    int readers, writers;
} pipebuf_t;

/* UDP datagram queue (kind7 fds): fixed ring, filled from the network
 * callback, drained by recvfrom. */
#define UDPQ_MSGS 8
#define UDPQ_MAXLEN 2048
typedef struct { u32 srcip; u16 sport; u16 len; u8 data[UDPQ_MAXLEN]; } udpmsg_t;
typedef struct { udpmsg_t msgs[UDPQ_MSGS]; int head, tail, count; } udpqueue_t;

/* fd kinds: 0 regular file (buf/size/pos), 1 directory (path+pos index),
 * 2 pipe (pipebuf_t*, pipe_read end), 3 stdio clone (sfd = 0/1/2),
 * 5 socketpair endpoint (pipe = rx buffer, pipe2 = tx buffer),
 * 6 AF_INET socket (tsock = kernel TCP handle, -1 = not connected). */
typedef struct {
    int used, write, kind;
    char path[80];
    u8 *buf;
    u32 size, cap, pos;
    pipebuf_t *pipe;
    pipebuf_t *pipe2;
    int pipe_read;
    int sfd;
    int tsock;              /* kind6: kernel TCP socket (-1 none) */
    int listening;          /* kind6: listen() called */
    u16 lport;              /* kind6/7: bound port */
    u32 bind_ip;            /* kind6: bound address (host order) */
    udpqueue_t *udpq;       /* kind7: datagram receive queue */
    u32 peer_ip;            /* kind7: connected peer (host order) */
    u16 peer_port;          /* kind7: connected peer port, 0 = none */
    u64 evfd_val;           /* kind8: eventfd counter */
    int nonblock;           /* O_NONBLOCK (fcntl F_SETFL) */
    int conn_state;         /* kind6: 0 idle, 1 connecting, 2 connected, 3 failed */
    int conn_err;           /* kind6: pending SO_ERROR value */
} fd_t;

/* Per-process fd table, shared between threads (CLONE_FILES): one
 * allocated table per process group, refcounted on thread create/exit.
 * dup2 onto stdio targets live in the table too (stdio[0..2] -> target fd,
 * stored +1, 0 = none) so threads share redirections like real fds. */
typedef struct {
    fd_t fds[FD_MAX];
    int refs;
    int stdio_tgt[3];
} fdtab_t;
static fdtab_t *fd_tabs[MAX_PROCS];

static fdtab_t *fdtab_of(int pid){
    if(pid < 0 || pid >= MAX_PROCS) return NULL;
    if(!fd_tabs[pid]){
        fdtab_t *t = kmalloc(sizeof *t);
        if(!t) return NULL;
        memset(t, 0, sizeof *t);
        t->refs = 1;
        fd_tabs[pid] = t;
    }
    return fd_tabs[pid];
}

/* User pointers must lie in the user region; kernel memory is never readable
 * through a system call. */
static int user_range(u64 p, u64 n){
    /* Lower bound is 0x10000, not VM_USER_BASE: Linux ET_EXEC images keep
       their link addresses (0x400000+) with LINUX_BIAS 0, so their .rodata
       literals and BSS buffers live below VM_USER_BASE while stack/heap do
       not. Anything not actually mapped still fails in vm_copy_* (demand
       paging only serves registered regions), and the upper LIMIT keeps
       kernel addresses out of reach. */
    return p >= 0x10000ULL && n <= VM_USER_LIMIT && p + n <= VM_USER_LIMIT && p + n >= p;
}

/* Copies a NUL-terminated path from the caller, upper-cased (FAT names). */
static int user_path(u64 va, char *out, int max){
    u64 cr3 = vm_read_cr3();
    for(int i = 0; i < max; i++){
        if(!user_range(va + i, 1)) return -1;
        char c;
        if(vm_copy_from_user(cr3, va + i, &c, 1) != 0) return -1;
        if(c == 0){ out[i] = 0; return i; }
        out[i] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
    }
    return -1;
}

static fd_t *fd_get(int pid, u64 fd){
    if(fd < 3 || fd >= 3 + FD_MAX) return 0;
    if(pid < 0 || pid >= MAX_PROCS || !fd_tabs[pid]) return 0;
    fd_t *f = &fd_tabs[pid]->fds[fd - 3];
    return f->used ? f : 0;
}

/* UDP socket registry: bound port -> owning fd (for the net callback). */
static struct { u16 port; fd_t *f; } udp_regs[8];
static void udp_reg_add(u16 port, fd_t *f){
    for(int i = 0; i < 8; i++) if(!udp_regs[i].f){ udp_regs[i].port = port; udp_regs[i].f = f; return; }
}
static void udp_reg_del(fd_t *f){
    for(int i = 0; i < 8; i++) if(udp_regs[i].f == f){ udp_regs[i].f = NULL; udp_regs[i].port = 0; }
}
static void udp_sock_input(u32 src, u16 sport, u16 dport, const u8 *d, u32 n){
    fd_t *f = NULL;
    for(int i = 0; i < 8; i++) if(udp_regs[i].f && udp_regs[i].port == dport){ f = udp_regs[i].f; break; }
    if(!f || !f->udpq) return;
    udpqueue_t *q = f->udpq;
    if(q->count >= UDPQ_MSGS || n > UDPQ_MAXLEN) return;
    udpmsg_t *m = &q->msgs[q->tail];
    m->srcip = src; m->sport = sport; m->len = (u16)n;
    memcpy(m->data, d, n);
    q->tail = (q->tail + 1) % UDPQ_MSGS;
    q->count++;
}

static void fd_free(fd_t *f){
    if(f->kind == 7){
        if(f->lport) udp_unbind(f->lport);
        udp_reg_del(f);
        if(f->udpq){ kfree(f->udpq); f->udpq = NULL; }
    }
    if(f->kind == 6 && f->tsock >= 0){ tcp_close(f->tsock); f->tsock = -1; }
    if(f->kind == 5){
        if(f->pipe){ f->pipe->readers--; if(f->pipe->readers <= 0 && f->pipe->writers <= 0) kfree(f->pipe); f->pipe = NULL; }
        if(f->pipe2){ f->pipe2->writers--; if(f->pipe2->readers <= 0 && f->pipe2->writers <= 0) kfree(f->pipe2); f->pipe2 = NULL; }
    } else if(f->kind == 2 && f->pipe){
        if(f->pipe_read) f->pipe->readers--; else f->pipe->writers--;
        if(f->pipe->readers <= 0 && f->pipe->writers <= 0) kfree(f->pipe);
        f->pipe = NULL;
    } else if(f->buf){
        kfree(f->buf);
    }
    memset(f, 0, sizeof *f);
}

static int fd_slot_free(int pid, int minfd){
    fdtab_t *t = fdtab_of(pid);
    if(!t) return -1;
    for(int i = 0; i < FD_MAX; i++)
        if(!t->fds[i].used && i + 3 >= minfd) return i;
    return -1;
}

/* Effective fd after a dup2 onto stdio (single step; -1 = none). */
int lfile_stdio_target(int pid, int fd){
    if(fd < 0 || fd > 2 || pid < 0 || pid >= MAX_PROCS || !fd_tabs[pid]) return -1;
    int t = fd_tabs[pid]->stdio_tgt[fd];
    return t ? t - 1 : -1;
}
void lfile_stdio_clear(int pid, int fd){
    if(fd >= 0 && fd <= 2 && pid >= 0 && pid < MAX_PROCS && fd_tabs[pid])
        fd_tabs[pid]->stdio_tgt[fd] = 0;
}

/* Saves a file opened for writing. Returns 0 on success. */
static int fd_flush(int pid, fd_t *f){
    if(!f->write || f->kind != 0) return 0;
    int rc = fat32_write_path(f->path, f->buf, f->size);
    if(rc == 0) auth_claim_as(proc_uid(pid), f->path);
    return rc;
}

void syscall_release(int pid){
    if(pid < 0 || pid >= MAX_PROCS) return;
    fdtab_t *t = fd_tabs[pid];
    if(!t) return;
    fd_tabs[pid] = NULL;
    if(--t->refs > 0) return;      /* shared with live threads: stays open */
    for(int i = 0; i < FD_MAX; i++){
        fd_t *f = &t->fds[i];
        if(f->used){ fd_flush(pid, f); fd_free(f); }
    }
    kfree(t);
}

static void noop_cb(const char *name, int is_dir, u32 size){
    (void)name; (void)is_dir; (void)size;
}

static u64 do_open_path(int pid, const char *path, int write){
    fdtab_t *tab = fdtab_of(pid);
    if(!tab) return (u64)-1;
    int slot = -1;
    for(int i = 0; i < FD_MAX; i++) if(!tab->fds[i].used){ slot = i; break; }
    if(slot < 0) return (u64)-1;
    fd_t *f = &tab->fds[slot];
    memset(f, 0, sizeof *f);
    strcpy(f->path, path);
    f->used = 1;
    f->write = write;
    if(write){
        f->cap = 512;
        f->buf = kmalloc(f->cap);
        if(!f->buf){ memset(f, 0, sizeof *f); return (u64)-1; }
    } else {
        u32 size = 0;
        if(fat32_read_path(path, NULL, 0, &size) != 0){
            /* not a file: a directory? ("" = root) */
            if(fat32_list_path(path, noop_cb) == 0){
                f->kind = 1;                 /* directory fd: path + pos index */
                f->write = 0;
                return (u64)(slot + 3);
            }
            memset(f, 0, sizeof *f); return (u64)-1;
        }
        f->buf = kmalloc(size + 1);
        if(!f->buf){ memset(f, 0, sizeof *f); return (u64)-1; }
        u32 got = 0;
        if(fat32_read_path(path, f->buf, size, &got) != 0){ fd_free(f); return (u64)-1; }
        f->size = got;
    }
    return (u64)(slot + 3);
}

static u64 do_open(int pid, u64 path_va, u64 flags){
    char path[80];
    if(user_path(path_va, path, sizeof path) < 0) return (u64)-1;
    int write = flags != 0;
    if(!auth_may_as(proc_uid(pid), path, write)) return (u64)-1;
    return do_open_path(pid, path, write);
}

static u64 pipe_read(pipebuf_t *p, u64 cr3, u64 va, u64 len){
    u64 n = len < p->count ? len : p->count;
    u64 done = 0;
    while(done < n){
        u32 seg = 65536 - p->tail;
        if(seg > n - done) seg = (u32)(n - done);
        if(vm_copy_to_user(cr3, va + done, p->buf + p->tail, seg) != 0 && done == 0) return (u64)-1;
        p->tail = (p->tail + seg) % 65536;
        p->count -= seg;
        done += seg;
    }
    return done;
}
static u64 pipe_write(pipebuf_t *p, u64 cr3, u64 va, u64 len){
    u64 space = 65536 - p->count;
    u64 n = len < space ? len : space;
    u64 done = 0;
    while(done < n){
        u32 seg = 65536 - p->head;
        if(seg > n - done) seg = (u32)(n - done);
        if(vm_copy_from_user(cr3, va + done, p->buf + p->head, seg) != 0 && done == 0) return (u64)-1;
        p->head = (p->head + seg) % 65536;
        p->count += seg;
        done += seg;
    }
    return done;
}

/* UDP datagram core (kind7). Returns bytes, or (u64)-1. */
static u16 udp_ephemeral_next = 40000;
static int udp_ensure_bound(fd_t *f){
    if(f->lport) return 0;
    if(!f->udpq){
        f->udpq = kmalloc(sizeof *f->udpq);
        if(!f->udpq) return -1;
        memset(f->udpq, 0, sizeof *f->udpq);
    }
    u16 port = udp_ephemeral_next++;
    if(udp_ephemeral_next > 60000) udp_ephemeral_next = 40000;
    if(udp_bind(port, udp_sock_input) != 0) return -1;
    f->lport = port;
    udp_reg_add(port, f);
    return 0;
}
static u64 udp_send_fd(fd_t *f, u64 va, u64 len, u32 ip, u16 port){
    if(len > 1392 || !user_range(va, len)) return (u64)-1;
    if(udp_ensure_bound(f) != 0) return (u64)-1;
    u8 kb[1400];
    if(vm_copy_from_user(vm_read_cr3(), va, kb, len) != 0) return (u64)-1;
    if(udp_send(ip, port, f->lport, kb, (u32)len) != 0) return (u64)-1;
    return len;
}
static u64 udp_recv_fd(fd_t *f, u64 va, u64 len, u32 *peer_ip, u16 *peer_port){
    if(!user_range(va, len)) return (u64)-1;
    if(udp_ensure_bound(f) != 0) return (u64)-1;
    udpqueue_t *q = f->udpq;
    if(f->nonblock && q->count == 0) return (u64)-2;   /* EAGAIN */
    while(q->count == 0){ net_poll(); proc_yield(); }
    udpmsg_t *m = &q->msgs[q->head];
    u32 n = len < m->len ? (u32)len : m->len;
    if(peer_ip) *peer_ip = m->srcip;
    if(peer_port) *peer_port = m->sport;
    u16 mlen = m->len;
    (void)mlen;
    if(vm_copy_to_user(vm_read_cr3(), va, m->data, n) != 0) return (u64)-1;
    q->head = (q->head + 1) % UDPQ_MSGS;
    q->count--;
    return n;
}

/* AF_INET socket data path (kind6): chunked copies to/from the kernel TCP
 * socket. Returns bytes transferred, 0 = EOF (recv), or (u64)-1. */
static u64 sock_send(int tsock, u64 va, u64 len){
    u8 kb[4096];
    u64 done = 0;
    while(done < len){
        u32 n = (u32)(len - done > sizeof kb ? sizeof kb : len - done);
        if(vm_copy_from_user(vm_read_cr3(), va + done, kb, n) != 0) return (u64)-1;
        if(tcp_send(tsock, kb, n) != 0) return done ? done : (u64)-1;
        done += n;
    }
    return done;
}
static u64 sock_recv(int tsock, u64 va, u64 len, int nb){
    u8 kb[4096];
    if(nb){
        int got = tcp_recv(tsock, kb, (u32)(len > sizeof kb ? sizeof kb : len), 0);
        if(got > 0){
            if(vm_copy_to_user(vm_read_cr3(), va, kb, (u64)got) != 0) return (u64)-1;
            return (u64)got;
        }
        if(got < 0) return (u64)-1;
        return tcp_closed(tsock) ? 0 : (u64)-2;   /* -2 = EAGAIN */
    }
    for(;;){
        int got = tcp_recv(tsock, kb, (u32)(len > sizeof kb ? sizeof kb : len), 10000);
        if(got > 0){
            if(vm_copy_to_user(vm_read_cr3(), va, kb, (u64)got) != 0) return (u64)-1;
            return (u64)got;
        }
        if(got < 0) return (u64)-1;
        if(tcp_closed(tsock)) return 0;      /* peer closed, drained: EOF */
    }
}

static u64 do_write(int pid, u64 fd, u64 va, u64 len){
    if(fd < 3){ int t = lfile_stdio_target(pid, (int)fd); if(t >= 0 && (u64)t != fd) fd = (u64)t; }
    if(fd == 1 || fd == 2){
        if(!user_range(va, len)) return (u64)-1;
        u64 cr3 = vm_read_cr3();
        for(u64 i = 0; i < len; i++){
            char c;
            vm_copy_from_user(cr3, va + i, &c, 1);
            console_putc(c);
        }
        console_puts("");
        return len;
    }
    fd_t *f = fd_get(pid, fd);
    if(!f) return (u64)-1;
    if(f->kind == 3) return do_write(pid, (u64)f->sfd, va, len);
    if(f->kind == 8){   /* eventfd write: add user u64 to the counter */
        if(len < 8 || !user_range(va, len)) return (u64)-1;
        u64 v = 0;
        if(vm_copy_from_user(vm_read_cr3(), va, &v, 8) != 0) return (u64)-1;
        f->evfd_val += v;
        return 8;
    }
    if(f->kind == 7){
        if(!f->peer_port) return (u64)-1;
        return udp_send_fd(f, va, len, f->peer_ip, f->peer_port);
    }
    if(f->kind == 6){
        if(f->tsock < 0 || f->listening || !user_range(va, len)) return (u64)-1;
        return sock_send(f->tsock, va, len);
    }
    if(f->kind == 5 && f->pipe2){
        if(!user_range(va, len)) return (u64)-1;
        return pipe_write(f->pipe2, vm_read_cr3(), va, len);
    }
    if(f->kind == 2 && f->pipe && !f->pipe_read){
        if(!user_range(va, len)) return (u64)-1;
        return pipe_write(f->pipe, vm_read_cr3(), va, len);
    }
    if(!f->write || f->kind != 0 || !user_range(va, len)) return (u64)-1;
    /* seekable write at f->pos (zip/tar rewrite headers in place) */
    u64 off = f->pos;
    if(off + len > f->cap){
        u32 nc = (u32)((off + len) * 2 + 64);
        u8 *nb = kmalloc(nc);
        if(!nb) return (u64)-1;
        if(f->buf) memcpy(nb, f->buf, f->size);
        if(f->buf) kfree(f->buf);
        f->buf = nb;
        f->cap = nc;
    }
    if(off > f->size && f->buf) memset(f->buf + f->size, 0, (size_t)(off - f->size));
    if(vm_copy_from_user(vm_read_cr3(), va, f->buf + off, len) != 0) return (u64)-1;
    if(off + len > f->size) f->size = (u32)(off + len);
    f->pos = (u32)(off + len);
    return len;
}

static u64 do_read(int pid, u64 fd, u64 va, u64 len){
    if(!user_range(va, len)) return (u64)-1;
    if(fd < 3){ int t = lfile_stdio_target(pid, (int)fd); if(t >= 0 && (u64)t != fd) fd = (u64)t; }
    u64 cr3 = vm_read_cr3();
    if(fd == 0){
        /* wait for at least one key; then take what is there */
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
    fd_t *f = fd_get(pid, fd);
    if(!f) return (u64)-1;
    if(f->kind == 3) return do_read(pid, (u64)f->sfd, va, len);
    if(f->kind == 8){   /* eventfd read: return counter and reset (blocks) */
        if(len < 8 || !user_range(va, len)) return (u64)-1;
        while(f->evfd_val == 0) proc_yield();
        u64 v = f->evfd_val;
        f->evfd_val = 0;
        if(vm_copy_to_user(cr3, va, &v, 8) != 0) return (u64)-1;
        return 8;
    }
    if(f->kind == 7) return udp_recv_fd(f, va, len, NULL, NULL);
    if(f->kind == 6){
        if(f->tsock < 0 || f->listening) return (u64)-1;
        return sock_recv(f->tsock, va, len, f->nonblock);
    }
    if(f->kind == 5 && f->pipe) return pipe_read(f->pipe, cr3, va, len);
    if(f->kind == 2 && f->pipe && f->pipe_read) return pipe_read(f->pipe, cr3, va, len);
    if(f->kind != 0 || f->write) return (u64)-1;
    u64 avail = f->size - f->pos;
    u64 n = len < avail ? len : avail;
    if(n && vm_copy_to_user(cr3, va, f->buf + f->pos, n) != 0) return (u64)-1;
    f->pos += (u32)n;
    return n;
}

/* ---- shared fd layer (Linux ABI) ---- */
u64 lfile_open(int pid, const char *fatpath, int write){
    return do_open_path(pid, fatpath, write);
}
u64 lfile_read(int pid, u64 fd, u64 va, u64 len){
    fd_t *f = fd_get(pid, fd);
    if(!f) return (u64)-1;
    if(f->kind == 3) return do_read(pid, (u64)f->sfd, va, len);
    if(f->kind == 8){
        if(len < 8 || !user_range(va, len)) return (u64)-1;
        while(f->evfd_val == 0) proc_yield();
        u64 v = f->evfd_val;
        f->evfd_val = 0;
        if(vm_copy_to_user(vm_read_cr3(), va, &v, 8) != 0) return (u64)-1;
        return 8;
    }
    if(f->kind == 7) return udp_recv_fd(f, va, len, NULL, NULL);
    if(f->kind == 6){
        if(f->tsock < 0 || f->listening) return (u64)-1;
        return sock_recv(f->tsock, va, len, f->nonblock);
    }
    if(f->kind == 5 && f->pipe){
        if(!user_range(va, len)) return (u64)-1;
        return pipe_read(f->pipe, vm_read_cr3(), va, len);
    }
    if(f->kind == 2 && f->pipe && f->pipe_read){
        if(!user_range(va, len)) return (u64)-1;
        return pipe_read(f->pipe, vm_read_cr3(), va, len);
    }
    if(f->kind != 0 || f->write) return (u64)-1;
    if(!user_range(va, len)) return (u64)-1;
    u64 avail = f->size - f->pos;
    u64 n = len < avail ? len : avail;
    if(n && vm_copy_to_user(vm_read_cr3(), va, f->buf + f->pos, n) != 0) return (u64)-1;
    f->pos += (u32)n;
    return n;
}
u64 lfile_write(int pid, u64 fd, u64 va, u64 len){
    return do_write(pid, fd, va, len);
}
u64 lfile_close(int pid, u64 fd){
    fd_t *f = fd_get(pid, fd);
    if(!f) return (u64)-1;
    int rc = fd_flush(pid, f);
    fd_free(f);
    return rc == 0 ? 0 : (u64)-1;
}
u64 lfile_size(int pid, u64 fd){
    fd_t *f = fd_get(pid, fd);
    if(!f) return (u64)-1;
    return f->kind == 0 ? (u64)f->size : 0;
}
int lfile_kind(int pid, u64 fd){
    fd_t *f = fd_get(pid, fd);
    return f ? f->kind : -1;
}
/* 0 open mode for fcntl F_GETFL: O_RDONLY=0, O_WRONLY=1, O_RDWR=2; -1 bad fd. */
int lfile_access(int pid, u64 fd){
    if(fd < 3){
        int t = lfile_stdio_target(pid, (int)fd);
        if(t >= 0) fd = (u64)t;
        else return fd == 0 ? 0 : 1;
    }
    fd_t *f = fd_get(pid, fd);
    if(!f) return -1;
    if(f->kind == 3) return f->sfd == 0 ? 0 : 1;
    if(f->kind == 5 || f->kind == 6 || f->kind == 7 || f->kind == 8) return 2 | (f->nonblock ? 0x800 : 0);   /* O_RDWR */
    if(f->kind == 2) return f->pipe_read ? 0 : 1;
    if(f->kind == 1) return 0;
    return (f->write ? 1 : 0) | (f->nonblock ? 0x800 : 0);
}
/* Pipe introspection for poll(): 0 = pipe (*is_read set), -1 = not a pipe. */
int lfile_pipe_info(int pid, u64 fd, int *count, int *writers, int *is_read){
    fd_t *f = fd_get(pid, fd);
    if(!f || f->kind != 2 || !f->pipe) return -1;
    if(count) *count = (int)f->pipe->count;
    if(writers) *writers = f->pipe->writers;
    if(is_read) *is_read = f->pipe_read;
    return 0;
}
int lfile_valid(int pid, u64 fd){
    return fd_get(pid, fd) != 0;
}
u64 lfile_pread(int pid, u64 fd, u64 va, u64 len, u64 off){
    fd_t *f = fd_get(pid, fd);
    if(!f || f->write || f->kind != 0) return (u64)-1;
    if(!user_range(va, len)) return (u64)-1;
    if(off >= f->size) return 0;
    u64 avail = f->size - off;
    u64 n = len < avail ? len : avail;
    if(n && vm_copy_to_user(vm_read_cr3(), va, f->buf + off, n) != 0) return (u64)-1;
    return n;
}
u64 lfile_seek(int pid, u64 fd, i64 off, int whence){
    fd_t *f = fd_get(pid, fd);
    if(!f) return (u64)-1;
    if(f->kind == 1 || f->kind == 4){    /* directory/vdir: pos is the entry index */
        i64 base = whence == 0 ? 0 : whence == 1 ? (i64)f->pos : -1;
        if(base < 0) return (u64)-1;
        i64 np = base + off;
        if(np < 0) return (u64)-1;
        f->pos = (u32)np;
        return (u64)np;
    }
    if(f->kind != 0) return (u64)-1;     /* pipe/stdio: ESPIPE */
    i64 base = whence == 0 ? 0 : whence == 1 ? (i64)f->pos : whence == 2 ? (i64)f->size : -1;
    if(base < 0) return (u64)-1;
    i64 np = base + off;
    if(np < 0) return (u64)-1;
    f->pos = (u32)np;
    return (u64)np;
}
/* Stable per-path inode (FNV-1a): the Linux ABI reports it in stat/fstat so
 * a dynamic loader's file-id dedup does not think every file is the same. */
u64 lfile_ino_of(const char *fatpath){
    u64 h = 1469598103934665603ULL;
    if(!fatpath) return 1;
    for(const char *p = fatpath; *p; p++){ h ^= (u8)*p; h *= 1099511628211ULL; }
    return h ? h : 1;
}
u64 lfile_ino(int pid, u64 fd){
    fd_t *f = fd_get(pid, fd);
    return f ? lfile_ino_of(f->path) : 0;
}
int lfile_read_at(int pid, u64 fd, u64 off, void *kbuf, u32 len){
    fd_t *f = fd_get(pid, fd);
    if(!f || f->write || f->kind != 0) return -1;
    if(off >= f->size) return 0;
    u32 avail = f->size - (u32)off;
    u32 n = len < avail ? len : avail;
    memcpy(kbuf, f->buf + off, n);
    return (int)n;
}

/* ftruncate/pwrite on a regular write fd. */
int lfile_truncate(int pid, u64 fd, u64 len){
    fd_t *f = fd_get(pid, fd);
    if(!f || f->kind != 0 || !f->write) return -1;
    if(len > f->cap){
        u32 nc = (u32)(len * 2 + 64);
        u8 *nb = kmalloc(nc);
        if(!nb) return -1;
        if(f->buf) memcpy(nb, f->buf, f->size);
        if(f->buf) kfree(f->buf);
        f->buf = nb; f->cap = nc;
    }
    if(len > f->size && f->buf) memset(f->buf + f->size, 0, (size_t)(len - f->size));
    f->size = (u32)len;
    return 0;
}
u64 lfile_pwrite(int pid, u64 fd, u64 va, u64 len, u64 off){
    fd_t *f = fd_get(pid, fd);
    if(!f || f->kind != 0 || !f->write || !user_range(va, len)) return (u64)-1;
    if(off + len > f->cap){
        u32 nc = (u32)((off + len) * 2 + 64);
        u8 *nb = kmalloc(nc);
        if(!nb) return (u64)-1;
        if(f->buf) memcpy(nb, f->buf, f->size);
        if(f->buf) kfree(f->buf);
        f->buf = nb; f->cap = nc;
    }
    if(off > f->size && f->buf) memset(f->buf + f->size, 0, (size_t)(off - f->size));
    if(vm_copy_from_user(vm_read_cr3(), va, f->buf + off, len) != 0) return (u64)-1;
    if(off + len > f->size) f->size = (u32)(off + len);
    return len;
}

/* ---- dup / pipe / getdents (Linux ABI) ---- */
static int fd_copy_into_tab(fdtab_t *dst, fd_t *src, int slot){
    fd_t *n = &dst->fds[slot];
    memset(n, 0, sizeof *n);
    *n = *src;
    n->used = 1;
    if(src->kind == 0 && src->buf){
        u32 cap = src->cap ? src->cap : src->size + 1;
        n->buf = kmalloc(cap);
        if(!n->buf){ memset(n, 0, sizeof *n); return -1; }
        memcpy(n->buf, src->buf, src->size);
        n->cap = cap;
    } else if(src->kind == 2 && src->pipe){
        if(src->pipe_read) src->pipe->readers++; else src->pipe->writers++;
    } else if(src->kind == 5){
        if(src->pipe) src->pipe->readers++;
        if(src->pipe2) src->pipe2->writers++;
    }
    return slot + 3;
}

static int fd_stdio_clone(int pid, int sfd, int minfd){
    fdtab_t *tab = fdtab_of(pid);
    if(!tab) return -1;
    int slot = fd_slot_free(pid, minfd < 3 ? 3 : minfd);
    if(slot < 0) return -1;
    fd_t *n = &tab->fds[slot];
    memset(n, 0, sizeof *n);
    n->used = 1; n->kind = 3; n->sfd = sfd; n->write = (sfd != 0);
    return slot + 3;
}

int lfile_dup(int pid, int oldfd, int minfd){
    if(oldfd < 0) return -1;
    if(oldfd < 3) return fd_stdio_clone(pid, oldfd, minfd);
    fd_t *o = fd_get(pid, (u64)oldfd);
    if(!o) return -1;
    fdtab_t *tab = fdtab_of(pid);
    if(!tab) return -1;
    int slot = fd_slot_free(pid, minfd);
    if(slot < 0) return -1;
    return fd_copy_into_tab(tab, o, slot);
}

int lfile_dup2(int pid, int oldfd, int newfd){
    if(oldfd < 0 || newfd < 0) return -1;
    if(oldfd == newfd){
        if(oldfd < 3) return newfd;
        return fd_get(pid, (u64)oldfd) ? newfd : -1;
    }
    fd_t *o = NULL;
    if(oldfd >= 3){
        o = fd_get(pid, (u64)oldfd);
        if(!o) return -1;
    }
    fdtab_t *tab = fdtab_of(pid);
    if(!tab) return -1;
    if(newfd < 3){
        tab->stdio_tgt[newfd] = oldfd + 1;
        return newfd;
    }
    if(newfd >= 3 + FD_MAX) return -1;
    int slot = newfd - 3;
    fd_t *n = &tab->fds[slot];
    if(n->used){ fd_flush(pid, n); fd_free(n); }
    if(oldfd < 3){
        memset(n, 0, sizeof *n);
        n->used = 1; n->kind = 3; n->sfd = oldfd; n->write = (oldfd != 0);
        return newfd;
    }
    return fd_copy_into_tab(tab, o, slot);
}

int lfile_pipe(int pid, int *rfd, int *wfd){
    fdtab_t *tab = fdtab_of(pid);
    if(!tab) return -1;
    int s1 = fd_slot_free(pid, 3);
    if(s1 < 0) return -1;
    tab->fds[s1].used = 1;
    int s2 = fd_slot_free(pid, 3);
    if(s2 < 0){ tab->fds[s1].used = 0; return -1; }
    pipebuf_t *p = kmalloc(sizeof *p);
    if(!p){ tab->fds[s1].used = 0; return -1; }
    memset(p, 0, sizeof *p);
    p->readers = 1; p->writers = 1;
    fd_t *r = &tab->fds[s1], *w = &tab->fds[s2];
    memset(r, 0, sizeof *r);
    memset(w, 0, sizeof *w);
    r->used = 1; r->kind = 2; r->pipe = p; r->pipe_read = 1; r->write = 0;
    w->used = 1; w->kind = 2; w->pipe = p; w->pipe_read = 0; w->write = 1;
    *rfd = s1 + 3;
    *wfd = s2 + 3;
    return 0;
}

/* socketpair: two connected stream endpoints. Each direction is a
 * pipebuf_t; endpoint A reads bufBA/writes bufAB, B the reverse. */
int lfile_socketpair(int pid, int *afd, int *bfd){
    fdtab_t *tab = fdtab_of(pid);
    if(!tab) return -1;
    int s1 = fd_slot_free(pid, 3);
    if(s1 < 0) return -1;
    tab->fds[s1].used = 1;
    int s2 = fd_slot_free(pid, 3);
    if(s2 < 0){ tab->fds[s1].used = 0; return -1; }
    pipebuf_t *ab = kmalloc(sizeof *ab), *ba = kmalloc(sizeof *ba);
    if(!ab || !ba){ kfree(ab); kfree(ba); tab->fds[s1].used = 0; return -1; }
    memset(ab, 0, sizeof *ab); memset(ba, 0, sizeof *ba);
    ab->readers = 1; ab->writers = 1;
    ba->readers = 1; ba->writers = 1;
    fd_t *a = &tab->fds[s1], *b = &tab->fds[s2];
    memset(a, 0, sizeof *a); memset(b, 0, sizeof *b);
    a->used = 1; a->kind = 5; a->pipe = ba; a->pipe2 = ab; a->write = 1;
    b->used = 1; b->kind = 5; b->pipe = ab; b->pipe2 = ba; b->write = 1;
    *afd = s1 + 3; *bfd = s2 + 3;
    return 0;
}

/* Poll readiness for a socketpair endpoint: 1=in, 4=out, 0x10=hup.
 * -1 not a socketpair fd. */
int lfile_sock_ready(int pid, u64 fd){
    fd_t *f = fd_get(pid, fd);
    if(!f || f->kind != 5 || !f->pipe || !f->pipe2) return -1;
    int m = 0;
    if(f->pipe->count > 0) m |= 1;
    if(f->pipe->writers <= 0) m |= 0x11;          /* peer closed: EOF + HUP */
    if(f->pipe2->count < 65536 && f->pipe2->readers > 0) m |= 4;
    return m;
}

/* ---- AF_INET sockets (kind6) over the kernel TCP stack ---- */
int lfile_inet_create(int pid){
    fdtab_t *tab = fdtab_of(pid);
    if(!tab) return -1;
    int slot = fd_slot_free(pid, 3);
    if(slot < 0) return -1;
    fd_t *f = &tab->fds[slot];
    memset(f, 0, sizeof *f);
    f->used = 1; f->kind = 6; f->tsock = -1; f->write = 1;
    return slot + 3;
}
static fd_t *fd_inet(int pid, u64 fd){
    fd_t *f = fd_get(pid, fd);
    return (f && f->kind == 6) ? f : NULL;
}
int lfile_inet_bind(int pid, u64 fd, u32 ip, u16 port){
    fd_t *f = fd_inet(pid, fd);
    if(!f || f->tsock >= 0) return -1;
    f->bind_ip = ip; f->lport = port;
    return 0;
}
int lfile_inet_listen(int pid, u64 fd){
    fd_t *f = fd_inet(pid, fd);
    if(!f || f->tsock >= 0 || f->listening) return -1;
    int t = tcp_listen(f->lport);
    if(t < 0) return -1;
    f->tsock = t; f->listening = 1;
    return 0;
}
int lfile_inet_connect(int pid, u64 fd, u32 ip, u16 port){
    fd_t *f = fd_inet(pid, fd);
    if(!f || f->tsock >= 0 || f->listening) return -1;
    int t = tcp_connect(ip, port);          /* sleeps in proc_yield until up or refused */
    if(t < 0) return -1;
    f->tsock = t;
    f->conn_state = 2;
    return 0;
}
int lfile_inet_connect_nb(int pid, u64 fd, u32 ip, u16 port){
    fd_t *f = fd_inet(pid, fd);
    if(!f || f->tsock >= 0 || f->listening) return -1;
    int t = tcp_open(ip, port);             /* non-blocking: sends SYN only */
    if(t < 0) return -1;
    f->tsock = t;
    f->conn_state = 1;
    f->conn_err = 0;
    return 0;
}
int lfile_inet_conn_err(int pid, u64 fd){
    fd_t *f = fd_inet(pid, fd);
    if(!f) return -1;
    if(f->conn_state == 1 && f->tsock >= 0){
        int r = tcp_open_poll(f->tsock);
        if(r > 0) f->conn_state = 2;
        else if(r < 0){ f->conn_state = 3; f->conn_err = 111; f->tsock = -1; }
    }
    int e = f->conn_err;
    f->conn_err = 0;                        /* SO_ERROR is cleared on read */
    return e;
}
int lfile_set_nonblock(int pid, u64 fd, int on){
    fd_t *f = fd_get(pid, fd);
    if(!f) return -1;
    f->nonblock = on ? 1 : 0;
    return 0;
}
int lfile_inet_accept(int pid, u64 fd, int *newfd, u32 *peer_ip){
    fd_t *f = fd_inet(pid, fd);
    if(!f || !f->listening || f->tsock < 0) return -1;
    int t;
    while((t = tcp_accept(f->tsock, 30000)) < 0) { /* blocking accept */ }
    fdtab_t *tab = fdtab_of(pid);
    if(!tab){ tcp_close(t); return -1; }
    int slot = fd_slot_free(pid, 3);
    if(slot < 0){ tcp_close(t); return -1; }
    fd_t *n = &tab->fds[slot];
    memset(n, 0, sizeof *n);
    n->used = 1; n->kind = 6; n->tsock = t; n->write = 1;
    if(peer_ip) *peer_ip = tcp_peer_ip(t);
    *newfd = slot + 3;
    return 0;
}
int lfile_inet_peer(int pid, u64 fd, u32 *peer_ip){
    fd_t *f = fd_inet(pid, fd);
    if(!f || f->tsock < 0) return -1;
    if(peer_ip) *peer_ip = tcp_peer_ip(f->tsock);
    return 0;
}
int lfile_inet_ready(int pid, u64 fd){
    fd_t *f = fd_inet(pid, fd);
    if(!f) return -1;
    if(f->tsock < 0) return 0;
    if(f->conn_state == 1){                 /* non-blocking connect in flight */
        int r = tcp_open_poll(f->tsock);
        if(r > 0) f->conn_state = 2;
        else if(r < 0){ f->conn_state = 3; f->conn_err = 111; f->tsock = -1; return 0x18; }
        else return 0;                      /* still connecting: not yet writable */
    }
    if(f->conn_state == 3) return 0x18;
    return tcp_ready_mask(f->tsock);
}

/* ---- UDP datagram sockets (kind7) ---- */
int lfile_udp_create(int pid){
    fdtab_t *tab = fdtab_of(pid);
    if(!tab) return -1;
    int slot = fd_slot_free(pid, 3);
    if(slot < 0) return -1;
    fd_t *f = &tab->fds[slot];
    memset(f, 0, sizeof *f);
    f->used = 1; f->kind = 7; f->tsock = -1; f->write = 1;
    return slot + 3;
}
static fd_t *fd_udp(int pid, u64 fd){
    fd_t *f = fd_get(pid, fd);
    return (f && f->kind == 7) ? f : NULL;
}
int lfile_udp_bind(int pid, u64 fd, u32 ip, u16 port){
    (void)ip;
    fd_t *f = fd_udp(pid, fd);
    if(!f || f->lport) return -1;
    if(port == 0) return udp_ensure_bound(f);
    if(!f->udpq){
        f->udpq = kmalloc(sizeof *f->udpq);
        if(!f->udpq) return -1;
        memset(f->udpq, 0, sizeof *f->udpq);
    }
    if(udp_bind(port, udp_sock_input) != 0) return -1;
    f->lport = port;
    udp_reg_add(port, f);
    return 0;
}
int lfile_udp_connect(int pid, u64 fd, u32 ip, u16 port){
    fd_t *f = fd_udp(pid, fd);
    if(!f) return -1;
    if(udp_ensure_bound(f) != 0) return -1;
    f->peer_ip = ip; f->peer_port = port;
    return 0;
}
int lfile_udp_peer(int pid, u64 fd, u32 *ip, u16 *port){
    fd_t *f = fd_udp(pid, fd);
    if(!f || !f->peer_port) return -1;
    if(ip) *ip = f->peer_ip;
    if(port) *port = f->peer_port;
    return 0;
}
u64 lfile_udp_send(int pid, u64 fd, u64 va, u64 len, u32 ip, u16 port){
    fd_t *f = fd_udp(pid, fd);
    if(!f) return (u64)-1;
    return udp_send_fd(f, va, len, ip, port);
}
u64 lfile_udp_recv(int pid, u64 fd, u64 va, u64 len, u32 *peer_ip, u16 *peer_port){
    fd_t *f = fd_udp(pid, fd);
    if(!f) return (u64)-1;
    return udp_recv_fd(f, va, len, peer_ip, peer_port);
}
int lfile_udp_ready(int pid, u64 fd){
    fd_t *f = fd_udp(pid, fd);
    if(!f) return -1;
    if(!f->udpq) return 4;
    return f->udpq->count > 0 ? 5 : 4;
}

int lfile_eventfd(int pid, u64 initial){
    fdtab_t *tab = fdtab_of(pid);
    if(!tab) return -1;
    int slot = fd_slot_free(pid, 3);
    if(slot < 0) return -1;
    fd_t *f = &tab->fds[slot];
    memset(f, 0, sizeof *f);
    f->used = 1; f->kind = 8; f->write = 1; f->evfd_val = initial;
    return slot + 3;
}
int lfile_eventfd_ready(int pid, u64 fd){
    fd_t *f = fd_get(pid, fd);
    if(!f || f->kind != 8) return -1;
    return f->evfd_val ? 5 : 4;
}

/* getdents64 over a directory fd: "." ".." then the FAT listing (8.3 names).
 * fd pos is the entry index; returns bytes written or (u64)-1. */
static char dent_names[1024][13];
static int dent_isdir[1024];
static int dent_nd;
static void dent_cb(const char *name, int is_dir, u32 size){
    (void)size;
    if(dent_nd >= 1024) return;
    u32 i = 0;
    while(name[i] && i < 12){ dent_names[dent_nd][i] = name[i]; i++; }
    dent_names[dent_nd][i] = 0;
    dent_isdir[dent_nd] = is_dir;
    dent_nd++;
}
u64 lfile_getdents(int pid, u64 fd, u64 va, u64 len){
    fd_t *f = fd_get(pid, fd);
    if(!f || f->kind != 1) return (u64)-1;
    dent_nd = 0;
    fat32_list_path(f->path, dent_cb);
    u64 cr3 = vm_read_cr3();
    u64 off = 0;
    u32 idx = f->pos;
    while(idx < (u32)(dent_nd + 2)){
        const char *name;
        int isdir;
        u64 ino;
        if(idx == 0){ name = "."; isdir = 1; ino = lfile_ino_of(f->path); }
        else if(idx == 1){ name = ".."; isdir = 1; ino = lfile_ino_of(f->path) ^ 0x5EEDULL; }
        else {
            name = dent_names[idx - 2];
            isdir = dent_isdir[idx - 2];
            char full[96];
            u32 k = 0;
            while(f->path[k] && k < sizeof full - 14) k++;
            memcpy(full, f->path, k);
            if(k && full[k-1] != '/') full[k++] = '/';
            u32 j = 0;
            while(name[j] && k < sizeof full - 1) full[k++] = name[j++];
            full[k] = 0;
            ino = lfile_ino_of(full);
        }
        u32 nl = (u32)strlen(name);
        u32 reclen = (19 + nl + 1 + 7) & ~7u;
        if(off + reclen > len) break;
        u8 ty = isdir ? 4 : 8;              /* DT_DIR / DT_REG */
        u16 rl = (u16)reclen;
        u64 doff = idx + 1;
        if(vm_copy_to_user(cr3, va + off, &ino, 8) != 0) return (u64)-1;
        vm_copy_to_user(cr3, va + off + 8, &doff, 8);
        vm_copy_to_user(cr3, va + off + 16, &rl, 2);
        vm_copy_to_user(cr3, va + off + 18, &ty, 1);
        vm_copy_to_user(cr3, va + off + 19, name, nl + 1);
        off += reclen;
        idx++;
    }
    f->pos = idx;
    return off;
}

/* Opens a virtual directory fd (kind 4): path is the Linux-style prefix
 * (e.g. usr/lib/python3.11/lib-dynload); listings come from INDEX.TXT. */
int lfile_open_vdir(int pid, const char *norm){
    fdtab_t *tab = fdtab_of(pid);
    if(!tab) return -1;
    int slot = fd_slot_free(pid, 3);
    if(slot < 0) return -1;
    fd_t *f = &tab->fds[slot];
    memset(f, 0, sizeof *f);
    f->used = 1;
    f->kind = 4;
    f->write = 0;
    u32 i = 0;
    while(norm[i] && i < sizeof f->path - 1){ f->path[i] = norm[i]; i++; }
    f->path[i] = 0;
    return slot + 3;
}
/* Sets up the child's fd table at clone/fork time. share=1 (CLONE_FILES):
 * the child shares the parent's table (refcounted). share=0: deep copy. */
int lfile_fork_table(int parent, int child, int share){
    if(parent < 0 || parent >= MAX_PROCS || child < 0 || child >= MAX_PROCS) return -1;
    fdtab_t *pt = fdtab_of(parent);
    if(!pt) return -1;
    if(share){
        fd_tabs[child] = pt;
        pt->refs++;
        return 0;
    }
    fdtab_t *nt = kmalloc(sizeof *nt);
    if(!nt) return -1;
    memset(nt, 0, sizeof *nt);
    nt->refs = 1;
    for(int i = 0; i < 3; i++) nt->stdio_tgt[i] = pt->stdio_tgt[i];
    for(int i = 0; i < FD_MAX; i++)
        if(pt->fds[i].used) fd_copy_into_tab(nt, &pt->fds[i], i);
    fd_tabs[child] = nt;
    return 0;
}

const char *lfile_path(int pid, u64 fd){
    fd_t *f = fd_get(pid, fd);
    return f ? f->path : NULL;
}

extern u64 *linux_syscall_dispatch(u64 *frame);   /* linux_abi.c */

u64 *syscall_dispatch(u64 *frame){
    net_poll();                                         /* drain the NIC so packets are not lost */
    int pid = proc_current();
    if(proc_is_linux(pid)) return linux_syscall_dispatch(frame);
    u64 num = frame[14];                                   /* rax */
    u64 a1 = frame[9], a2 = frame[10], a3 = frame[11];     /* rdi, rsi, rdx */
    switch(num){
        case SYS_WRITE:
            frame[14] = do_write(pid, a1, a2, a3);
            break;
        case SYS_EXIT:
            return proc_exit(frame, (int)a1);
        case SYS_YIELD:
            frame[14] = 0;
            return sched_switch(frame);
        case SYS_SLEEP:
            proc_sleep_ticks(a1);       /* real sleep: no CPU while waiting */
            frame[14] = 0;
            break;
        case SYS_GETPID:
            frame[14] = (u64)pid;
            break;
        case SYS_TICKS:
            frame[14] = timer_ticks();
            break;
        case SYS_OPEN:
            frame[14] = do_open(pid, a1, a2);
            break;
        case SYS_READ:
            frame[14] = do_read(pid, a1, a2, a3);
            break;
        case SYS_CLOSE: {
            fd_t *f = fd_get(pid, a1);
            if(!f){ frame[14] = (u64)-1; break; }
            int rc = fd_flush(pid, f);
            fd_free(f);
            frame[14] = rc == 0 ? 0 : (u64)-1;
            break;
        }
        case SYS_UNLINK: {
            char path[80];
            if(user_path(a1, path, sizeof path) < 0 || !auth_may_as(proc_uid(pid), path, 1)){
                frame[14] = (u64)-1; break;
            }
            frame[14] = fat32_delete_path(path) == 0 ? 0 : (u64)-1;
            break;
        }
        case SYS_SIZE: {
            fd_t *f = fd_get(pid, a1);
            frame[14] = f ? (u64)(f->write ? f->size : f->size) : (u64)-1;
            break;
        }
        case SYS_GETUID:
            frame[14] = (u64)(u32)proc_uid(pid);
            break;
        case SYS_SIGACTION:
            frame[14] = proc_sig_handler_set((int)a1, a2) == 0 ? 0 : (u64)-1;
            break;
        case SYS_KILL:
            frame[14] = proc_signal((int)a1, (int)a2) == 0 ? 0 : (u64)-1;
            break;
        case SYS_SIGRETURN:
            if(proc_sigreturn(frame) != 0) return proc_exit(frame, -11);
            return frame;                  /* rax comes back from the saved state */
        default:
            console_printf("[syscall] unknown %llu\n", (unsigned long long)num);
            frame[14] = (u64)-1;
    }
    /* a signal may have arrived for this process while it was in the kernel */
    u64 *resume = proc_deliver_current(frame);
    if(!resume) return sched_switch(frame);
    return resume;
}
