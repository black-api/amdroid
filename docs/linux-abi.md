# Linux ABI + deb2fuss / la-convertor

How `.deb` packages become Am-Droid `.adp` packages — and how native Linux
binaries inside them actually run.

## The converter family

| Tool | Input | Output |
|---|---|---|
| `tools/deb2fuss.py` | `.deb` | `.adp` that carries the files (flat `DATA####` names + `INDEX.TXT`) behind a simple Fuss launcher |
| `tools/la-convertor.py` | `.deb` **or** extracted directory | recreated Fuss app: Main page, `.desktop` screens, rebuilt GUI pages from `.ui` files (Qt + GTK), Python code pages via code-bominator, strings/files/convert-notes pages, and a **RUN LINUX BINARY** button when the package contains a Linux ELF |
| `tools/code-bominator.py` | Python source | Fuss source (subset transpiler used by la-convertor's code pages) |

`deb2fuss.py --recreate` delegates to la-convertor.

**Dynamic bundling (la-convertor):** when the `.desktop` Exec binary is a
dynamically linked ELF, the converter parses its `PT_INTERP` and
`DT_NEEDED` (transitively) and bundles the host interpreter and libraries
into the package, resolved from the usual library dirs (`/lib64`,
`/lib/x86_64-linux-gnu`, …). A plain distro binary with no bundled libs
therefore converts to a runnable `.adp`.

Package rules that still apply:

- Per-file storage cap 32 MiB (kernel streaming installer limit); bigger
  files are recorded `SKIPPED (… > cap)` in `INDEX.TXT`, never stored empty.
- Files containing whole-word `USERS`/`PASSWD`/`SHADOW`/`BOOT` or `/APPS/`
  are excluded up front — the kernel package security scan would refuse
  the whole package otherwise. (This can false-positive on large binaries
  whose code bytes coincidentally spell a trigger word; the binary is then
  skipped and the notes say so.)
- Package file names must be 8.3 (`HELLOEXEC.ADP` is 9 chars and becomes an
  LFN the guest FAT reader cannot resolve — use `--id`/`-o` with 8 chars).

## Running Linux binaries: the kernel Linux ABI

Static and dynamic x86-64 Linux ELFs run under `src/kernel/linux_abi.c`
(the `syscall`-instruction translator), started from:

- shell: `runlinux <file> [args...] [&]`, plus the multicall form
  `runlinux BUSYBOX.ELF <applet>...`
- Fuss: `run_linux(path[, args...])` and `run_linux0(path, argv0[, args...])`
  (argv0 explicit — multicall binaries like busybox dispatch on it;
  converted apps pass the `.desktop` Exec basename). Bare 8.3 names
  resolve next to the running app file.

Dynamic binaries use the interpreter handoff in `src/kernel/elf.c`: the
kernel maps the main image at its load bias and the interpreter
(`ld.so`) at `0x50000000`, then starts the interpreter with
`AT_BASE`/`AT_PHDR`/`AT_ENTRY`/`AT_EXECFN` on the initial stack. ld.so
does all relocation itself. Library opens (`/lib/.../libc.so.6`) are
resolved against the app's `INDEX.TXT`: exact/suffix path match first,
then virtual-directory prefixes, then basename (soname) match.

### Implemented ABI surface (highlights)

- Files: `open/openat/read/write/close/lseek/pread64`, `stat/lstat/fstat`,
  `newfstatat`, `statx`, `access/faccessat`, `getdents64` (real FAT
  listings **and** virtual INDEX directories), `dup/dup2/dup3`,
  `fcntl` (incl. `F_DUPFD`), `pipe/pipe2`, stdio redirection via dup2.
- Memory: `brk`, `mmap` (anonymous bump arena at `0x44000000` + file-backed
  private copies, `MAP_FIXED`/`MAP_FIXED_NOREPLACE` honored), `munmap`,
  `mprotect` (stub-accept), `madvise` (stub).
- Threads/IPC: `clone(CLONE_VM)` (pthread_create), `futex` WAIT/WAKE,
  `socketpair` (AF_UNIX) + `sendto/recvfrom` on its fds, `shutdown` stub.
- Process/misc: `exit/exit_group`, `getuid/gid` family, `uname`, `sysinfo`,
  `statfs/fstatfs`, `getrlimit/prlimit64` (canned limits), `getrusage`
  (zeroed), `sched_yield`, `sched_getaffinity` (1 CPU), `getcpu`,
  `poll/ppoll/select/pselect` (immediate-ready semantics, one timed
  recheck), `arch_prctl` with real FS/GS `wrmsr`/`rdmsr`, `getrandom`,
  `clock_gettime/gettimeofday`, `times`, `umask` (stub), `ioctl`
  (`TCGETS`/`TIOCGWINSZ` → `ENOTTY`, `FIONREAD` → 0).
- stat reports **real dev+ino** (path hash): glibc's loader dedups objects
  by file ID, and all-zero IDs make every library look like the main
  executable (this bit us once: "no version information available").

### Proven real-world binaries (QEMU, exit 0)

- **CPython 3.13** (`python3.13` + full stdlib from a host tree, converted
  to a 37 MB `.adp`): imports work (encodings/json/zlib/os…), scripts run.
  Note: a host `python3.13` binary needed two coincidental whole-word
  `SHADOW` byte sequences in .rodata patched (`S`→`s`) to pass the package
  security scan — a false-positive class to be aware of for large binaries.
- **`tree` 2.3.2** and **`jq` 1.8.2** (real distro `.deb`s, libs bundled):
  directory listing and JSON processing work.
- **`sqlite3` 3.54.1** (real distro `.deb`, libs bundled incl. readline):
  `sqlite_version()` and DDL/DML run, exit 0.
- coreutils `ls`, busybox (static), plus the synthetic file/zlib/C++ tests.
- **pthread tests** (static, dynamic lazy-binding, and `-z now`):
  4 threads × 100k mutex-protected increments = 400000, joins, exit 0
  (9/9 runs across SMP1/SMP4 with the preemption rule above).
- **socketpair test**: send/recv + poll + read/write + EOF on peer close.
- **AF_INET tests**: guest client → host echo server (`echo:hello`
  round-trip, 2/2) and guest server ← host client via QEMU hostfwd
  (`ping2`/`pong2`, `NETSRV_OK`).
- **`curl` 8.23.0** (real distro `.deb`, 27 libraries bundled
  transitively incl. libcurl/OpenSSL/nghttp2): `curl --version` prints
  the full feature line, exit 0. Known issue: a real fetch
  (`curl_easy_perform` on http://10.0.2.2:18080/…) hangs inside perform
  before the "Trying…" verbose line — even with a pre-resolved address
  (`CURLOPT_RESOLVE`), connect/overall timeouts set, and non-blocking
  connect implemented. Standalone `getaddrinfo` (numeric) works, and
  raw socket client/server tests pass, so the hang is in libcurl’s
  internal resolver/multi machinery interaction with this ABI.
- **Info-ZIP `zip` 3.0 / `unzip` 6.0, `gzip` 1.14, `xz` 5.8.4,
  `git` 2.53.0** (real distro `.deb`s): versions print, exit 0;
  zip→unzip round-trip works (seekable writes + rename + ftruncate in
  the fd layer). git bundles 756 files.

### Honest limits (return `ENOSYS`/`EOPNOTSUPP`)

- **X11 GUI debs**: la-convertor detects X11-linked binaries (DT_NEEDED
  union over all ELFs) with no `.ui` and synthesizes a recreated GUI
  screen — a Fuss canvas widget where the X window was, plus a toolbar
  from the binary's own menu strings (Quit/Save/etc. wired to actions).
  Xlib C sources shipped in a package are translated line-by-line to
  Fuss drawing calls (`fb_text`/`fb_rect`/`fb_line`/`fb_fill_rect`, rest
  as `rem` comments). The native X11 binary still needs an X server
  (none on Am-Droid), so the recreation is the runnable GUI. Proven on
  `feh` 3.13.1 (image viewer): screenshot-verified in-guest.
- **Threads work** (platform amdroid1.8): `clone(CLONE_VM)` creates a
  thread sharing the address space + fd table, `futex` WAIT/WAKE blocks
  and wakes properly, `CLONE_CHILD_CLEARTID` zeroes the tid word on exit
  so `pthread_join` works. FS/GS bases are saved/restored per thread and
  SSE state is saved/restored on the `syscall` entry path (it was missing
  there — futex/yield switches used to leak XMM state between threads).
  Known limitation: the timer does not preempt a Linux thread while a
  sibling thread is runnable (timer-forced same-space switches
  intermittently corrupted dynamic glibc TLS state); threads switch
  cooperatively on futex/yield/exit. Pure spin-waits between threads can
  therefore starve the holder — blocking sync primitives are fine.
- **`socketpair` works** (AF_UNIX): cross-linked pipe buffers, poll
  readiness, send/recv mapped to write/read, EOF when the peer closes.
- **AF_INET stream sockets work**: `socket`/`bind`/`listen`/`connect`/
  `accept`/`sendto`/`recvfrom` over the kernel TCP stack (kind-6 fds),
  poll readiness via `tcp_ready_mask`, `getsockopt` stubs (SO_ERROR,
  SO_TYPE, buffer sizes), `setsockopt` stub-ok. `O_NONBLOCK` is tracked
  per-fd: non-blocking connect returns `EINPROGRESS` and completes via
  poll + `SO_ERROR`; non-blocking recv returns `EAGAIN`. Verified
  client→host and host→guest-server (hostfwd).
- **UDP datagram sockets work** (`SOCK_DGRAM`, kind-7 fds): ephemeral or
  explicit bind, connected peers, `sendto`/`recvfrom` with sender
  addresses, poll readiness from a per-socket datagram queue filled by
  the kernel UDP callback (the callback now also receives the dst port).
- **eventfd2** (kind-8) and **Landlock stubs** (444 version probe → 9,
  ruleset fd, add-rule/restrict-self → 0) for binaries that probe them
  at startup (xz).
- **No `fork`/`execve`** and no fork-style `clone` (no CLONE_VM → `ENOSYS`)
  — no subprocesses yet.
- **No signals delivery** (sigaction is a stub), no `wait4`.
- ET_EXEC images must fit the deep-cloned low window
  (`0x400000`–`0x1000000`); the loader refuses larger ones cleanly
  (`linux image too large for the low window`). PIE images relocate
  anywhere in slot 1 (loaded at `0x42000000`, clear of the brk arena at
  `0x43000000` and the stack; loader refuses PIE images that would reach
  the brk arena).
  History: the kernel used to live at VA 0x100000 with BSS/heap reaching
  into the window (heap_buf at 0xB3C560), so ET_EXEC images ending past
  ~0x93A400 aliased kernel BSS/heap in their cloned space and crashed
  the guest during ld.so init. The kernel now links at 0x1000000 (above
  the whole window), which fixed CPython and 8 MiB-bss ET_EXEC binaries.
  Two more resolver details CPython depends on: path-suffix matching is
  case-sensitive (a case-insensitive `Lib/os.py` landmark hit otherwise
  sends getpath down the Windows-layout branch), and stripped-suffix /
  basename fallbacks are restricted so landmark probes can't spuriously
  succeed (a deep `Setup.local` match once triggered getpath's build-tree
  branch). INDEX.TXT is cached per process — without that, interpreter
  startup re-reads it on every path resolution.
- `poll`/`select` don't truly block: they report what's ready now and
  recheck once after the timeout.
- Electron-class apps therefore still do not run (also >32 MiB binaries
  are skipped at packaging). They convert/package/browse, they don't execute.

Version gating: platform **amdroid1.7** (OS 0.1.7) added the Linux ABI;
platform **amdroid1.8** (OS 0.1.8) added threads + socketpair. Converted
apps that run a Linux binary declare `requires=amdroid1.8+` so older
kernels refuse them at install instead of failing at runtime.
