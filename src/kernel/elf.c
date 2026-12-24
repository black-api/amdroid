/* elf.c — loads a static ELF64 executable (x86-64, ET_EXEC) from the disk
 * into a new address space and starts it as a process. */
#include "amdroid/elf.h"
#include "amdroid/fat32.h"
#include "amdroid/heap.h"
#include "amdroid/console.h"
#include "amdroid/sched.h"
#include "amdroid/vm.h"
#include "amdroid/pmm.h"
#include "amdroid/auth.h"
#include "amdroid/types.h"
#include <string.h>

#define PT_LOAD 1
#define PT_DYNAMIC 2
#define PT_INTERP 3
#define INTERP_BASE 0x50000000ULL   /* where the dynamic loader is mapped (slot-1 region) */
#define DT_NULL 0
#define DT_RELA 7
#define DT_RELASZ 8
#define DT_RELAENT 9
#define DT_NEEDED 1
#define R_X86_64_RELATIVE 8
#define PIE_BASE (VM_USER_BASE + 0x100000)   /* where position-independent programs are placed */
/* Linux ET_DYN images go higher: PIE_BASE + brk arena (0x40400000) + stack
 * (0x40700000) collide for images over ~3 MiB (image BSS overwrites brk/stack
 * pages and vice versa). 0x42000000 leaves room for a ~16 MiB image below
 * the brk arena at 0x43000000. */
#define LINUX_PIE_BASE (VM_USER_BASE + 0x2000000ULL)
#define PF_W 2
#define USER_STACK_PAGES 4
#define USER_STACK_TOP (VM_USER_BASE + 0x40000)
/* Linux processes get a deeper stack (dynamic-loader + libc/python import
 * recursion): 256 pages below a higher top, still inside slot 1 and clear
 * of the brk arena (0x40400000..0x40500000) and the mmap arena (0x44000000+). */
#define LINUX_STACK_PAGES 256
#define LINUX_STACK_TOP (VM_USER_BASE + 0x800000ULL)

struct elf64_hdr {
    u8 ident[16];
    u16 type, machine;
    u32 version;
    u64 entry, phoff, shoff;
    u32 flags;
    u16 ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
} __attribute__((packed));

struct elf64_phdr {
    u32 type, flags;
    u64 offset, vaddr, paddr, filesz, memsz, align;
} __attribute__((packed));

/* Linux bias (see elf_spawn_linux): ET_EXEC Linux binaries link at
 * 0x400000, below our 1 GB user region; the Linux spawn path lifts the
 * whole image by LINUX_BIAS and rebases its absolute relocations. */
#define LINUX_BIAS 0ULL   /* Linux ET_EXEC images keep their link addresses (0x400000+):
                           * each process has private page tables, so the low
                           * region is safe; glibc's own static relocations
                           * (IRELATIVE etc.) then work exactly as linked. */
static int elf_linux_bias_flag;

/* Info the Linux spawn path needs from elf_load: program-header location,
 * and for a PT_INTERP binary the interpreter handoff (kernel maps the main
 * image and the interpreter; ld.so then relocates everything itself). */
static u64 pend_phdr, pend_at_base, pend_main_entry;
static int pend_phnum, pend_dynamic;
static char pend_execfn[80];

static int fail(const char *msg){
    console_printf("[elf] %s\n", msg);
    return -1;
}

/* Maps every PT_LOAD segment of an in-memory ELF image at bias, copying the
 * file bytes. The image buffer is never mutated (local vaddr only), so the
 * guest sees pristine file bytes, program headers included. */
static int map_load_segments(u64 cr3, char *img, u32 got, u64 phoff, int phnum,
                             u64 bias, int linux_mode){
    for(int i = 0; i < phnum; i++){
        struct elf64_phdr *ph = (struct elf64_phdr*)(img + phoff + (u64)i * sizeof(struct elf64_phdr));
        if(ph->type != PT_LOAD) continue;
        /* Do NOT mutate ph->vaddr in the image buffer: the first LOAD's
         * file range contains the program headers themselves, and the guest
         * must see pristine file bytes there (ld.so reads them). The bias
         * lives only in this local. */
        u64 vaddr = ph->vaddr + bias;
        if((linux_mode ? (vaddr < 0x10000ULL) : (vaddr < VM_USER_BASE)) ||
           vaddr + ph->memsz > VM_USER_LIMIT || ph->memsz < ph->filesz){
            return fail("segment outside the user region");
        }
        /* ET_EXEC images must fit the deep-cloned low window
         * (0x400000..0x1000000, PD slots 2..7): beyond it the clone shares
         * kernel PD entries and mapping would corrupt kernel page tables.
         * (The kernel itself now lives at >= 0x1000000, clear of the whole
         * window - see linker.ld - so nothing else aliases these VAs.) */
        if(linux_mode && bias == 0 && vaddr + ph->memsz > 0x1000000ULL){
            return fail("linux image too large for the low window (needs a PIE build or a smaller image)");
        }
        /* Slot-1 Linux PIE images must stay clear of the brk arena
         * (0x43000000) and the mmap arena (0x44000000): refuse cleanly if
         * they would reach into them (image/brk/stack collisions corrupt
         * silently). Scoped to the main-image bias only - the interpreter
         * legitimately lives above this at INTERP_BASE. */
        if(linux_mode && bias == LINUX_PIE_BASE && vaddr + ph->memsz > VM_USER_BASE + 0x3000000ULL){
            return fail("linux image too large for its slot (needs a smaller image)");
        }
        if(ph->offset + ph->filesz > got) return fail("segment past end of file");
        u64 start = vaddr & ~0xFFFULL;
        u64 end = (vaddr + ph->memsz + 0xFFF) & ~0xFFFULL;
        for(u64 va = start; va < end; va += 4096){
            /* Linux spaces clone the kernel's low mappings: a present but
             * supervisor-only PTE must be replaced by a real user page. */
            if(!vm_lookup(cr3, va) || (linux_mode && !vm_pte_is_user(cr3, va))){
                if(!vm_alloc_user_page(cr3, va)) return fail("out of memory");
            }
        }
        for(u64 k = 0; k < ph->filesz; k++){
            u64 va = vaddr + k;
            u64 pa = vm_lookup(cr3, va & ~0xFFFULL) + (va & 0xFFF);
            ((u8*)pmm_phys_ptr(pa))[0] = (u8)img[ph->offset + k];
        }
    }
    return 0;
}

static int ci_eqn(const char *a, u32 alen, const char *b){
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

/* Resolves a Linux library/interpreter path ("/lib64/ld-linux-x86-64.so.2")
 * to a FAT path: the literal upper-cased path when it exists, else a
 * basename lookup in the INDEX.TXT next to the main executable (packaged
 * apps store libraries flat as DATA####.SO). 0 = found, fills out. */
static int resolve_indexed(const char *canon_main, const char *want_path, char *out, int max){
    char up[96];
    u32 n = 0;
    const char *p = want_path;
    while(*p == '/') p++;
    while(p[n] && n < sizeof up - 1){
        char c = p[n];
        up[n] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
        n++;
    }
    up[n] = 0;
    u32 sz = 0;
    if(fat32_read_path(up, NULL, 0, &sz) == 0 && (int)n + 1 <= max){ strcpy(out, up); return 0; }
    const char *want = strrchr(p, '/');
    want = want ? want + 1 : p;
    u32 wlen = (u32)strlen(want);
    char idxpath[96];
    int dl = 0;
    const char *sl = strrchr(canon_main, '/');
    if(sl){
        dl = (int)(sl - canon_main) + 1;
        if(dl + 10 > (int)sizeof idxpath) return -1;
        memcpy(idxpath, canon_main, dl);
    }
    strcpy(idxpath + dl, "INDEX.TXT");
    if(fat32_read_path(idxpath, NULL, 0, &sz) != 0 || sz == 0 || sz > 4u * 1024 * 1024) return -1;
    char *buf = kmalloc(sz + 1);
    if(!buf) return -1;
    u32 got = 0;
    if(fat32_read_path(idxpath, buf, sz, &got) != 0){ kfree(buf); return -1; }
    buf[got] = 0;
    int found = 0;
    char stored[40];
    char *lp = buf;
    while(*lp && !found){
        char *eol = strchr(lp, '\n');
        u32 ll = eol ? (u32)(eol - lp) : (u32)strlen(lp);
        u32 arrow = 0; int has = 0;
        for(u32 i = 0; i + 4 <= ll; i++)
            if(lp[i] == ' ' && lp[i+1] == '-' && lp[i+2] == '>' && lp[i+3] == ' '){ arrow = i; has = 1; break; }
        if(has){
            u32 bl = arrow;
            while(bl > 0 && lp[bl - 1] != '/') bl--;
            if(arrow - bl == wlen && ci_eqn(lp + bl, wlen, want)){
                u32 k = 0;
                while(arrow + 4 + k < ll && lp[arrow + 4 + k] != ' ' && k < sizeof stored - 1){
                    stored[k] = lp[arrow + 4 + k]; k++;
                }
                stored[k] = 0;
                if(k && strcmp(stored, "SKIPPED") != 0) found = 1;
            }
        }
        lp = eol ? eol + 1 : lp + ll;
    }
    kfree(buf);
    if(!found || dl + (int)strlen(stored) + 1 > max) return -1;
    if(dl) memcpy(out, idxpath, dl);
    strcpy(out + dl, stored);
    return 0;
}

int elf_load(const char *in_path, u64 *entry_out, u64 *cr3_out){
    /* FAT32 names are upper case: accept "hello.elf" too */
    char path[80];
    size_t n = strlen(in_path);
    int has_dot = strchr(in_path, '.') != 0;
    if(n + 5 >= sizeof path) return fail("path too long");
    for(size_t k = 0; k <= n; k++){
        char c = in_path[k];
        path[k] = (c >= 'a' && c <= 'z') ? (char)(c - 32) : c;
    }
    if(!auth_may(path, 0)) return fail("permission denied");
    char *img; u32 size = 0;
    if(fat32_read_path(path, NULL, 0, &size) != 0){
        /* "run cat" means CAT.ELF, but only when the literal name is not there
           (FCC/TCC and friends have no suffix to append to) */
        if(has_dot || n + 5 >= sizeof path) return fail("file not found");
        strcpy(path + n, ".ELF");
        if(!auth_may(path, 0) || fat32_read_path(path, NULL, 0, &size) != 0) return fail("file not found");
    }
    img = kmalloc(size + 1);
    if(!img) return fail("out of memory");
    u32 got = 0;
    if(fat32_read_path(path, img, size, &got) != 0) { kfree(img); return fail("read error"); }

    if(got < sizeof(struct elf64_hdr)) { kfree(img); return fail("file too small"); }
    struct elf64_hdr *h = (struct elf64_hdr*)img;
    if(h->ident[0] != 0x7F || h->ident[1] != 'E' || h->ident[2] != 'L' || h->ident[3] != 'F'){
        kfree(img); return fail("not an ELF file");
    }
    if(h->ident[4] != 2 || h->ident[5] != 1){ kfree(img); return fail("need a 64-bit little-endian ELF"); }
    if(h->machine != 0x3E || (h->type != 2 && h->type != 3)){
        kfree(img); return fail("need an x86-64 executable (ET_EXEC or ET_DYN)");
    }
    /* position-independent programs (ET_DYN) are placed at PIE_BASE;
     * Linux ET_EXEC binaries link at 0x400000 (busybox etc.) — below our
     * user region — so the Linux spawn path sets a bias that lifts the
     * whole image: every segment vaddr and the entry gain the bias, and
     * the absolute RELATIVE/64 relocations are rewritten to match. */
    u64 load_bias = h->type == 3 ? (elf_linux_bias_flag ? LINUX_PIE_BASE : PIE_BASE)
                                 : (elf_linux_bias_flag ? LINUX_BIAS : 0);
    if(h->phentsize != sizeof(struct elf64_phdr) || (u64)h->phoff + (u64)h->phnum * h->phentsize > got){
        kfree(img); return fail("bad program headers");
    }

    u64 cr3 = elf_linux_bias_flag ? vm_new_space_linux() : vm_new_space();
    if(!cr3){ kfree(img); return fail("out of memory"); }

    /* pending Linux-spawn info (reset for every load) */
    pend_phdr = 0; pend_at_base = 0; pend_main_entry = 0;
    pend_phnum = h->phnum; pend_dynamic = 0;
    {   /* canonical (upper-cased) path, for AT_EXECFN and INDEX.TXT lookup */
        size_t pn = strlen(path);
        if(pn >= sizeof pend_execfn) pn = sizeof pend_execfn - 1;
        memcpy(pend_execfn, path, pn);
        pend_execfn[pn] = 0;
    }
    /* PT_INTERP: a dynamically linked Linux binary. The kernel maps the
     * main image (as the real kernel does) plus the interpreter at
     * INTERP_BASE, then starts the interpreter with AT_BASE/AT_ENTRY/
     * AT_PHDR/AT_EXECFN on the stack; ld.so does all relocation itself.
     * Without the Linux ABI flag this stays a clear refusal. */
    char interp_path[96];
    interp_path[0] = 0;
    for(int i = 0; i < h->phnum; i++){
        struct elf64_phdr *ph = (struct elf64_phdr*)(img + h->phoff + (u64)i * h->phentsize);
        if(ph->type == PT_INTERP && ph->offset + ph->filesz <= got && ph->filesz < sizeof interp_path){
            memcpy(interp_path, img + ph->offset, ph->filesz);
            interp_path[ph->filesz < sizeof interp_path ? ph->filesz : sizeof interp_path - 1] = 0;
        }
        if(ph->type == PT_LOAD && !pend_phdr)
            pend_phdr = load_bias + ph->vaddr + h->phoff;   /* (pre-bias vaddr; first LOAD) */
    }
    if(interp_path[0] && !elf_linux_bias_flag){ kfree(img); return fail("dynamic binaries need the Linux ABI (runlinux)"); }

    if(map_load_segments(cr3, img, got, h->phoff, h->phnum, load_bias, elf_linux_bias_flag) != 0){
        kfree(img); return -1;
    }

    /* stack: pages below the stack top (Linux processes get LINUX_STACK_PAGES) */
    {
        u64 stop = elf_linux_bias_flag ? LINUX_STACK_TOP : USER_STACK_TOP;
        int npages = elf_linux_bias_flag ? LINUX_STACK_PAGES : USER_STACK_PAGES;
        for(int i = 0; i < npages; i++){
            u64 va = stop - (u64)(i + 1) * 4096;
            if(!vm_alloc_user_page(cr3, va)){ kfree(img); return fail("out of memory (stack)"); }
        }
    }

    if(interp_path[0]){
        /* resolve and map the interpreter (ld.so), then hand off to it */
        char ipath[96];
        if(resolve_indexed(path, interp_path, ipath, sizeof ipath) != 0){
            kfree(img);
            return fail("interpreter not found in package (ld-linux)");
        }
        u32 isize = 0;
        if(fat32_read_path(ipath, NULL, 0, &isize) != 0){ kfree(img); return fail("interpreter not found"); }
        char *iimg = kmalloc(isize + 1);
        if(!iimg){ kfree(img); return fail("out of memory"); }
        u32 igot = 0;
        if(fat32_read_path(ipath, iimg, isize, &igot) != 0){ kfree(iimg); kfree(img); return fail("interpreter read error"); }
        if(igot < sizeof(struct elf64_hdr)){ kfree(iimg); kfree(img); return fail("interpreter too small"); }
        struct elf64_hdr *ih = (struct elf64_hdr*)iimg;
        if(ih->ident[0] != 0x7F || ih->machine != 0x3E || ih->type != 3 ||
           ih->phentsize != sizeof(struct elf64_phdr) ||
           (u64)ih->phoff + (u64)ih->phnum * ih->phentsize > igot){
            kfree(iimg); kfree(img); return fail("bad interpreter image");
        }
        if(map_load_segments(cr3, iimg, igot, ih->phoff, ih->phnum, INTERP_BASE, 1) != 0){
            kfree(iimg); kfree(img); return -1;
        }
        pend_dynamic = 1;
        pend_at_base = INTERP_BASE;
        pend_main_entry = h->entry + load_bias;
        *entry_out = INTERP_BASE + ih->entry;
        kfree(iimg);
        kfree(img);
        *cr3_out = cr3;
        return 0;
    }
    /* Relocations. Am-Droid native: only RELATIVE (PIE). Linux biased
     * ET_EXEC: RELATIVE plus absolute 64-bit (type 1, static glibc emits
     * these for its own data pointers); PC32/JUMP_SLOT/GLOB_DAT appear
     * only in dynamic links and are refused with a clear message. */
    if(load_bias){
        int linux_mode = elf_linux_bias_flag && h->type == 2;
        for(int i = 0; i < h->phnum; i++){
            struct elf64_phdr *dp = (struct elf64_phdr*)(img + h->phoff + (u64)i * h->phentsize);
            if(dp->type != PT_DYNAMIC) continue;
            u64 rela = 0, relasz = 0, relaent = 24;
            struct { u64 tag, val; } *dyn = (void*)(img + dp->offset);
            for(u64 k = 0; (k + 1) * 16 <= dp->filesz; k++){
                if(dyn[k].tag == DT_NULL) break;
                if(dyn[k].tag == DT_RELA){ rela = dyn[k].val; }
                if(dyn[k].tag == DT_RELASZ) relasz = dyn[k].val;
                if(dyn[k].tag == DT_RELAENT) relaent = dyn[k].val;
                if(dyn[k].tag == DT_NEEDED){
                    kfree(img); return fail("dynamic binary without an interpreter (PT_INTERP missing)");
                }
            }
            if(!rela) continue;
            /* DT_RELA is a link-time virtual address: find its file offset
             * through the (unbiased, pristine) segment table. */
            u64 rela_off = 0; int found = 0;
            for(int j = 0; j < h->phnum && !found; j++){
                struct elf64_phdr *lp = (struct elf64_phdr*)(img + h->phoff + (u64)j * h->phentsize);
                u64 lv = lp->vaddr;
                if(lp->type == PT_LOAD && rela >= lv && rela < lv + lp->filesz){
                    rela_off = lp->offset + (rela - lv); found = 1;
                }
            }
            if(!found || relaent != 24){ kfree(img); return fail("bad relocation table"); }
            for(u64 r = 0; r + 24 <= relasz; r += 24){
                struct { u64 off, info; i64 add; } *e = (void*)(img + rela_off + r);
                u32 rtype = (u32)(e->info & 0xFFFFFFFFu);
                u64 target;
                if(e->off >= load_bias) target = e->off;
                else target = e->off + load_bias;
                if(rtype == R_X86_64_RELATIVE){
                    u64 val = (u64)((i64)load_bias + e->add);
                    if(vm_copy_to_user(cr3, target, &val, 8) != 0){ kfree(img); return fail("relocation outside the image"); }
                } else if(linux_mode && rtype == 1){   /* R_X86_64_64 */
                    u64 cur = 0;
                    if(vm_copy_from_user(cr3, target, &cur, 8) != 0){ kfree(img); return fail("relocation outside the image"); }
                    /* the stored word is an old absolute pointer (already
                     * includes its addend in most static links); rebase it */
                    u64 val = cur + load_bias;
                    if(vm_copy_to_user(cr3, target, &val, 8) != 0){ kfree(img); return fail("relocation outside the image"); }
                } else {
                    kfree(img); return fail("unsupported relocation (dynamic binary?)");
                }
            }
        }
    }
    { u64 e = h->entry + load_bias; kfree(img); *entry_out = e; }
    *cr3_out = cr3;
    return 0;
}

/* Builds argc/argv on the top of a new user stack. Returns the stack pointer
 * to start with; argv_va receives the address of the argv array. */
static u64 build_args(u64 cr3, int argc, char **argv, u64 *argv_va){
    u64 sp = USER_STACK_TOP - 64;
    u64 ptrs[16];
    if(argc > 15) argc = 15;
    for(int i = argc - 1; i >= 0; i--){
        u64 n = strlen(argv[i]) + 1;
        sp -= n;
        vm_copy_to_user(cr3, sp, argv[i], n);
        ptrs[i] = sp;
    }
    sp &= ~7ULL;
    sp -= 8 * (u64)(argc + 1);
    *argv_va = sp;
    for(int i = 0; i < argc; i++) vm_copy_to_user(cr3, sp + 8 * (u64)i, &ptrs[i], 8);
    u64 zero = 0;
    vm_copy_to_user(cr3, sp + 8 * (u64)argc, &zero, 8);
    return sp & ~15ULL;
}

/* Builds a Linux initial stack: argc, argv[], NULL, envp[1]={NULL}, auxv.
 * auxv carries AT_PHDR/AT_PHENT/AT_PHNUM/AT_PAGESZ/AT_ENTRY/AT_RANDOM/
 * AT_UID/AT_EUID/AT_GID/AT_EGID/AT_HWCAP/AT_CLKTCK and, for a dynamically
 * linked binary started through its interpreter, AT_BASE (the load bias of
 * ld.so) and AT_EXECFN (the executable's path as given). AT_ENTRY is the
 * main program's entry; `entry` is where execution actually starts (the
 * interpreter's entry for dynamic binaries). */
static u64 build_linux_args(u64 cr3, u64 entry, u64 phdr_va, int phnum,
                            int argc, char **argv, u64 at_base, u64 at_entry,
                            const char *execfn){
    u64 sp = LINUX_STACK_TOP - 64;
    u64 ptrs[16];
    if(argc > 15) argc = 15;
    for(int i = argc - 1; i >= 0; i--){
        u64 n = strlen(argv[i]) + 1;
        sp -= n;
        vm_copy_to_user(cr3, sp, argv[i], n);
        ptrs[i] = sp;
    }
    sp &= ~7ULL;
    /* random bytes on the stack for AT_RANDOM */
    u64 rnd_va = sp - 16;
    u64 rnd = 0xA11CE5EED1234567ULL;
    vm_copy_to_user(cr3, rnd_va, &rnd, 8);
    vm_copy_to_user(cr3, rnd_va + 8, &rnd, 8);
    /* AT_EXECFN string (dynamic only) */
    u64 execfn_va = 0;
    if(execfn && execfn[0]){
        u64 n = strlen(execfn) + 1;
        execfn_va = rnd_va - n;
        vm_copy_to_user(cr3, execfn_va, execfn, n);
    }
    u64 env1_va = 0;   /* no environment by default (ld.so reads none) */
    /* baseline x86-64 HWCAP: FPU CX8 CMOV MMX FXSR SSE SSE2 (no AVX etc.,
     * so glibc ifuncs pick the generic implementations) */
    u64 hwcap = (1ULL << 0) | (1ULL << 8) | (1ULL << 15) | (1ULL << 23) |
                (1ULL << 24) | (1ULL << 25) | (1ULL << 26);
    struct { u64 type, val; } aux[20];
    int na = 0;
#define AUX(t_, v_) do { aux[na].type = (u64)(t_); aux[na].val = (u64)(v_); na++; } while(0)
    AUX(3, phdr_va);                              /* AT_PHDR */
    AUX(4, 56);                                   /* AT_PHENT */
    AUX(5, (u64)phnum);                           /* AT_PHNUM */
    AUX(6, 4096);                                 /* AT_PAGESZ */
    if(at_base) AUX(7, at_base);                  /* AT_BASE */
    AUX(8, 0);                                    /* AT_FLAGS */
    AUX(9, at_entry ? at_entry : entry);          /* AT_ENTRY */
    AUX(11, 0);                                   /* AT_UID */
    AUX(12, 0);                                   /* AT_EUID */
    AUX(13, 0);                                   /* AT_GID */
    AUX(14, 0);                                   /* AT_EGID */
    AUX(16, hwcap);                               /* AT_HWCAP */
    AUX(17, 100);                                 /* AT_CLKTCK */
    AUX(25, rnd_va);                              /* AT_RANDOM */
    if(execfn_va) AUX(31, execfn_va);             /* AT_EXECFN */
    AUX(0, 0);
#undef AUX
    int nenv = env1_va ? 1 : 0;
    u64 total = 8 /*argc*/ + (u64)(argc + 1) * 8 + (u64)(nenv + 1) * 8 + (u64)na * 16;
    /* the fixed-size frame must sit BELOW every string placed above
     * (argv strings, AT_RANDOM, AT_EXECFN, env) or the writes below would
     * overwrite them: the lowest string placed is env1/execfn/rnd */
    u64 str_base = env1_va ? env1_va : execfn_va ? execfn_va : rnd_va;
    sp = (str_base - total) & ~15ULL;
    u64 p = sp;
    u64 v = (u64)argc;
    vm_copy_to_user(cr3, p, &v, 8); p += 8;
    for(int i = 0; i < argc; i++){ vm_copy_to_user(cr3, p, &ptrs[i], 8); p += 8; }
    v = 0; vm_copy_to_user(cr3, p, &v, 8); p += 8;      /* argv NULL */
    if(env1_va){ v = env1_va; vm_copy_to_user(cr3, p, &v, 8); p += 8; }
    v = 0; vm_copy_to_user(cr3, p, &v, 8); p += 8;      /* envp NULL */
    vm_copy_to_user(cr3, p, aux, (u64)na * 16);
    return sp;
}

/* Loads and starts a program with arguments, as the current user. */
int elf_spawn_args(const char *path, int argc, char **argv){
    u64 entry, cr3;
    if(elf_load(path, &entry, &cr3) != 0) return -1;
    u64 argv_va = 0;
    u64 sp = build_args(cr3, argc, argv, &argv_va);
    int pid = proc_create_user(path, entry, sp, cr3, (u64)argc);
    if(pid < 0){ fail("no process slot"); return -1; }
    proc_set_args(pid, (u64)argc, argv_va);
    return pid;
}

/* Loads and starts a Linux static ELF: same loader, Linux stack layout, and
 * the process flagged for the Linux syscall translator. */
int elf_spawn_linux(const char *path, int argc, char **argv){
    u64 entry, cr3;
    elf_linux_bias_flag = 1;
    int rc = elf_load(path, &entry, &cr3);
    elf_linux_bias_flag = 0;
    if(rc != 0) return -1;
    /* phdr/interpreter info recorded by elf_load for the auxv */
    u64 phdr_va = pend_phdr; int phnum = pend_phnum;
    u64 at_base = pend_dynamic ? pend_at_base : 0;
    u64 main_entry = pend_dynamic ? pend_main_entry : entry;
    const char *execfn = pend_dynamic ? pend_execfn : 0;
    /* BusyBox-style multicall binaries dispatch on argv[0]'s basename:
     * normalize "BUSYBOX.ECHO" / "busybox" / "echo" so argv[0] is the applet
     * name busybox expects. The loader already upper-cases the path. */
    char arg0[48];
    {
        const char *b = path;
        for(const char *s = path; *s; s++) if(*s == '/' || *s == '\\') b = s + 1;
        /* strip a trailing .ELF */
        u32 n = 0;
        while(b[n] && n < sizeof arg0 - 1) arg0[n++] = b[n];
        arg0[n] = 0;
        if(n > 4 && strcmp(arg0 + n - 4, ".ELF") == 0) arg0[n - 4] = 0;
        /* lower-case for applet matching */
        for(u32 i = 0; arg0[i]; i++)
            if(arg0[i] >= 'A' && arg0[i] <= 'Z') arg0[i] = (char)(arg0[i] + 32);
        /* BUSYBOX (no applet) stays "busybox" */
        if(strcmp(arg0, "busybox") != 0){
            /* "busybox.elf" filename carrying an applet name in argv[0] was
             * already handled above; nothing else to normalize */
        }
    }
    char *largv[16];
    for(int i = 0; i < argc && i < 16; i++) largv[i] = argv[i];
    /* keep a caller-supplied multicall argv[0] (e.g. shell's applet name);
     * only normalize when argv[0] is the file path itself */
    if(argc > 0 && strcmp(argv[0], path) == 0) largv[0] = arg0;
    u64 sp = build_linux_args(cr3, entry, phdr_va, phnum, argc, largv,
                              at_base, main_entry, execfn);
    int pid = proc_create_user(path, entry, sp, cr3, (u64)argc);
    if(pid < 0){ fail("no process slot"); return -1; }
    proc_set_args(pid, (u64)argc, sp + 8);
    proc_set_linux(pid, 1);
    proc_set_exepath(pid, pend_execfn[0] ? pend_execfn : path);
    linux_abi_begin(pid);
    {   /* first user process ever: no switch has set the slot yet */
        extern u64 linux_kstack_top;
        if(!linux_kstack_top) linux_kstack_top = proc_kstack_top(pid);
    }
    {   /* sanity: LSTAR + stack slot must be live before first entry */
        extern u64 linux_kstack_top;
        u64 lstar = 0;
        __asm__ volatile("rdmsr":"=a"(*(u32*)&lstar),"=d"(*(u32*)((char*)&lstar + 4)):"c"(0xC0000082u));
        u64 star = 0;
        __asm__ volatile("rdmsr":"=a"(*(u32*)&star),"=d"(*(u32*)((char*)&star + 4)):"c"(0xC0000081u));
        console_printf("[elf] linux %s pid %d lstar=%llx star=%llx kstack=%llx linux=%d\n",
                       path, pid, (unsigned long long)lstar, (unsigned long long)star,
                       (unsigned long long)linux_kstack_top, proc_is_linux(pid));
    }
    return pid;
}

/* Loads and runs a program from the disk, waiting for it to exit. */
int elf_run_args(const char *path, int argc, char **argv){
    int pid = elf_spawn_args(path, argc, argv);
    if(pid < 0) return -1;
    int code = proc_wait(pid);
    console_printf("[elf] %s exited with %d\n", path, code);
    return code;
}

/* Loads and starts a program without waiting for it (run <file> &). */
int elf_spawn(const char *path){
    char *argv[1] = { (char*)path };
    int pid = elf_spawn_args(path, 1, argv);
    if(pid >= 0) proc_detach(pid);
    return pid;
}
