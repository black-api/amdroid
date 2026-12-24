#ifndef AMDROID_SYSCALL_H
#define AMDROID_SYSCALL_H
#include "amdroid/types.h"

/* System calls: int 0x80 with the number in rax and arguments in rdi, rsi,
 * rdx. The result comes back in rax (-1 on error). File descriptors 0, 1 and 2
 * are stdin, stdout and stderr; files opened with SYS_OPEN start at 3. */
#define SYS_WRITE  1   /* write(fd, buf, len) */
#define SYS_EXIT   2   /* exit(code): does not return */
#define SYS_YIELD  3   /* yield(): let other processes run */
#define SYS_GETPID 4
#define SYS_TICKS  5   /* ticks(): timer ticks since boot (100 Hz) */
#define SYS_OPEN   6   /* open(path, flags): flags 0 = read, 1 = write (create or replace) */
#define SYS_READ   7   /* read(fd, buf, len): stdin blocks until a key is pressed */
#define SYS_CLOSE  8   /* close(fd): a file opened for writing is saved to the disk here */
#define SYS_UNLINK 9   /* unlink(path) */
#define SYS_SIZE   10  /* size(fd) */
#define SYS_GETUID 11
#define SYS_SIGACTION 12  /* sigaction(sig, handler): 0 default, 1 ignore, else a function */
#define SYS_KILL 13       /* kill(pid, sig) */
#define SYS_SIGRETURN 14  /* used by the signal trampoline, not by programs */
#define SYS_SLEEP 15      /* sleep(ticks): block for N timer ticks (100 Hz) */

u64 *syscall_dispatch(u64 *frame);   /* returns the frame to resume */
void syscall_release(int pid);       /* a process ended: close its files */

/* Shared fd layer (also used by the Linux ABI translator in linux_abi.c):
 * returns (u64)-1 on error. Paths are already FAT/canonical and auth-checked
 * by the caller. */
u64 lfile_open(int pid, const char *fatpath, int write);
u64 lfile_read(int pid, u64 fd, u64 va, u64 len);
u64 lfile_write(int pid, u64 fd, u64 va, u64 len);
u64 lfile_close(int pid, u64 fd);
u64 lfile_size(int pid, u64 fd);       /* (u64)-1 if no such fd */
int lfile_valid(int pid, u64 fd);      /* 1 if fd is an open regular file */
u64 lfile_pread(int pid, u64 fd, u64 va, u64 len, u64 off);  /* like read, pos untouched */
u64 lfile_seek(int pid, u64 fd, i64 off, int whence);        /* new pos or (u64)-1 */
int lfile_read_at(int pid, u64 fd, u64 off, void *kbuf, u32 len); /* bytes read, or -1 */
u64 lfile_ino_of(const char *fatpath);   /* stable inode for a FAT path */
u64 lfile_ino(int pid, u64 fd);          /* inode of an open fd, 0 if none */
int lfile_kind(int pid, u64 fd);         /* -1 none, 0 regular, 1 dir, 2 pipe, 3 stdio clone */
int lfile_access(int pid, u64 fd);       /* O_RDONLY/O_WRONLY for F_GETFL, -1 bad fd */
int lfile_pipe_info(int pid, u64 fd, int *count, int *writers, int *is_read);
int lfile_stdio_target(int pid, int fd); /* dup2-to-stdio target fd, -1 = none */
void lfile_stdio_clear(int pid, int fd); /* forget a dup2-to-stdio redirection */
int lfile_dup(int pid, int oldfd, int minfd);
int lfile_dup2(int pid, int oldfd, int newfd);
int lfile_pipe(int pid, int *rfd, int *wfd);
int lfile_socketpair(int pid, int *afd, int *bfd); /* connected AF_UNIX endpoints */
int lfile_sock_ready(int pid, u64 fd);             /* poll mask, -1 = not a socketpair */
int lfile_inet_create(int pid);                    /* AF_INET socket fd or -1 */
int lfile_inet_bind(int pid, u64 fd, u32 ip, u16 port);
int lfile_inet_listen(int pid, u64 fd);
int lfile_inet_connect(int pid, u64 fd, u32 ip, u16 port);
int lfile_inet_accept(int pid, u64 fd, int *newfd, u32 *peer_ip);
int lfile_inet_peer(int pid, u64 fd, u32 *peer_ip);
int lfile_inet_ready(int pid, u64 fd);             /* poll mask, -1 = not an inet socket */
int lfile_inet_connect_nb(int pid, u64 fd, u32 ip, u16 port); /* start connect, EINPROGRESS */
int lfile_inet_conn_err(int pid, u64 fd);          /* SO_ERROR value (cleared on read), -1 bad fd */
int lfile_set_nonblock(int pid, u64 fd, int on);
int lfile_udp_create(int pid);                     /* AF_INET datagram socket fd or -1 */
int lfile_udp_bind(int pid, u64 fd, u32 ip, u16 port);
int lfile_udp_connect(int pid, u64 fd, u32 ip, u16 port);
int lfile_udp_peer(int pid, u64 fd, u32 *ip, u16 *port);
u64 lfile_udp_send(int pid, u64 fd, u64 va, u64 len, u32 ip, u16 port);
u64 lfile_udp_recv(int pid, u64 fd, u64 va, u64 len, u32 *peer_ip, u16 *peer_port);
int lfile_udp_ready(int pid, u64 fd);              /* poll mask, -1 = not a udp socket */
int lfile_eventfd(int pid, u64 initial);           /* eventfd2 fd or -1 */
int lfile_eventfd_ready(int pid, u64 fd);          /* poll mask, -1 = not an eventfd */
int lfile_truncate(int pid, u64 fd, u64 len);
u64 lfile_pwrite(int pid, u64 fd, u64 va, u64 len, u64 off);
u64 lfile_getdents(int pid, u64 fd, u64 va, u64 len);
int lfile_open_vdir(int pid, const char *norm);   /* virtual (INDEX) directory fd */
int lfile_fork_table(int parent, int child, int share); /* clone/fork fd-table setup */
const char *lfile_path(int pid, u64 fd);          /* fd's stored path or NULL */
#endif
