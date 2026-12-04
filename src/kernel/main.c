#include "amdroid/logo.h"
#include "amdroid/kernel.h"
#include "amdroid/console.h"
#include "amdroid/vga.h"
#include "amdroid/serial.h"
#include "amdroid/types.h"
#include "amdroid/pmm.h"
#include "amdroid/heap.h"
#include "amdroid/idt.h"
#include "amdroid/pic.h"
#include "amdroid/timer.h"
#include "amdroid/keyboard.h"
#include "amdroid/vfs.h"
#include "amdroid/fat32.h"
#include "amdroid/sched.h"
#include "amdroid/fb.h"
#include "amdroid/gui.h"
#include "amdroid/gdt.h"
#include "amdroid/fbcon.h"
#include "amdroid/auth.h"
#include "amdroid/ext2.h"
#include "amdroid/pci.h"
#include "amdroid/blk.h"
#include "amdroid/tpm.h"
#include "amdroid/acpi.h"
#include "amdroid/smp.h"
#include "amdroid/wireless.h"
#include "amdroid/iwlwifi.h"
#include "amdroid/nic.h"
#include "amdroid/net.h"
#include "amdroid/vmm.h"

int shell_run(void); /* returns the VT the user switched to */
void shell_login(void);

/* multiboot2 tag parsing for framebuffer */
static void *fb_addr = NULL;
static const void *mb_rsdp = NULL;     /* GRUB's copy of the ACPI RSDP (tag 14 or 15) */
static u32 fb_pitch = 0, fb_w=0, fb_h=0, fb_bpp=0;

static void parse_mb2(u32 magic, u32 mbi){
    if(magic != 0x36D76289) return; /* MB2 magic */
    u8 *p = (u8*)(u64)mbi;
    u32 total = *(u32*)p;
    p += 8;
    u8 *end = (u8*)(u64)mbi + total;
    while(p < end){
        u32 type = *(u32*)p;
        u32 size = *(u32*)(p+4);
        if(size==0) break;
        if((type == 14 || type == 15) && (!mb_rsdp || type == 15)) mb_rsdp = p + 8;   /* ACPI 1.0 / 2.0+ RSDP */
        if(type==8){ /* framebuffer tag */
            fb_addr = (void*)(u64)*(u64*)(p+8);
            fb_pitch = *(u32*)(p+16);
            fb_w = *(u32*)(p+20);
            fb_h = *(u32*)(p+24);
            fb_bpp = *(u8*)(p+28);
        }
        p += (size+7)&~7;
    }
}

void kernel_main(u32 magic, u32 mbi){
    console_init();
    gdt_init();
    boot_log("\n=== am-droid OS ===\n");
    console_printf("multiboot magic: 0x%x\n", magic);

    parse_mb2(magic, mbi);

    /* memory */
    pmm_init(mbi);
    heap_init();
    boot_log("[heap] ready\n");

    /* interrupts */
    idt_init();
    pic_init();
    timer_init(100);
    keyboard_init();
    boot_log("[idt/pic/timer/kbd] ready\n");

    /* enable interrupts */
    __asm__ volatile("sti");

    /* vfs */
    vfs_init();
    boot_log("[vfs] ready\n");
    acpi_init(mb_rsdp);               /* power off / reset / power button, and the CPU list */
    smp_init();                       /* the other CPU cores, waiting for parallel jobs */
    pci_init();                       /* before the disks: SATA and NVMe controllers are PCI devices */
    blk_init();
    tpm_init();                       /* TPM 1.2 / 2.0 on the TIS bus; no-op if there is none */
    wireless_scan_pci();
    iwlwifi_probe();                  /* Intel Wi-Fi (6000-series) foundation; no-op if not present */
    if(fat32_init()==0) boot_log("[fat32] mounted\n");
    else boot_log("[fat32] no disk\n");
    fat32_autoformat_sd();        /* first boot: clear an unusable/full SD card */

    /* framebuffer: on QEMU's VGA, set the screen size (FB_W x FB_H, from the
     * build's GFXMODE; defaults to 1920x1080). */
#ifndef FB_W
#define FB_W 1920
#endif
#ifndef FB_H
#define FB_H 1080
#endif
    {
        u64 nb = 0; u32 np = 0;
        if(fb_addr && fb_bochs_set_mode(FB_W, FB_H, &nb, &np)){
            fb_addr = (void*)nb; fb_pitch = np; fb_w = FB_W; fb_h = FB_H;
        }
    }
    /* framebuffer */
    console_printf("[fb] addr=%p pitch=%u w=%u h=%u bpp=%u\n", fb_addr, fb_pitch, fb_w, fb_h, fb_bpp);
    if(fb_addr){
        /* don't draw into a framebuffer whose pages couldn't all be mapped */
        if(vmm_map_region((u64)fb_addr, (u64)fb_addr, fb_w*fb_h*4 + 0x1000) != 0){
            boot_log("[fb] framebuffer map failed (out of page tables)\n");
        } else {
            fb_init(fb_addr, fb_pitch, fb_w, fb_h, fb_bpp);
            if(fb_ready()){
                fbcon_init();
                console_printf("[fb] %ux%u %ubpp OK\n", fb_width(), fb_height(), fb_bpp);
                boot_splash();      /* the logo stays up while the rest starts */
            }
            else boot_log("[fb] init failed (bpp?)\n");
        }
    } else {
        boot_log("[fb] no framebuffer (text mode)\n");
    }

    /* scheduler */
    sched_init();
    boot_log("[sched] ready\n");

    boot_log("\nType 'help' for commands.\n");

    if(ext2_mount() == 0) boot_log("[ext2] mounted on the secondary disk\n");
    extern int xhci_init(void);
    xhci_init();
    if(nic_init() == 0){
        int how = net_init();
        if(how >= 0){
            u32 ip, gw; u8 m[6];
            net_info(&ip, &gw, m);
            console_printf("[net] up at %u.%u.%u.%u (%s)\n", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255,
                           how == 0 ? "DHCP" : "static");
        }
    }

    /* telephony: binds its UDP ports now, so a call can come in before the Phone app has
     * ever been opened (it says "no service" by itself when there is no network) */
    { extern int tel_init(void); tel_init(); }

    /* accounts: first boot creates root; then someone must log in. With a screen the boot
     * splash stays up (nothing here asks a question); the text console is for no-screen boots. */
    if(!fb_ready()) fbcon_set_active(1);
    boot_log("[boot] auth...\n");
    auth_init();
    boot_log("[boot] auth done\n");
    if(fb_ready()){
        fbcon_set_active(0);
        boot_log("[boot] gui_login...\n");
        gui_login();                /* graphical login: no password */
        boot_log("[boot] gui_login returned\n");
    }
    else shell_login();

    /* VT manager: each UI returns the VT the user asked for (1..9) */
    int current_vt = fb_ready() ? 1 : 2;
    for(;;){
        if(current_vt == 1 && fb_ready()){
            boot_log("Launching GUI (Ctrl+Alt+2 for the text shell)...\n");
            fbcon_set_active(0);
            current_vt = gui_run();
            if(current_vt == 3){                    /* sign out */
                auth_logout();
                fbcon_set_active(0);
                gui_login();
                current_vt = 1;
            }
        } else {
            console_printf("Shell on VT%d (Ctrl+Alt+1 for GUI)\n", current_vt);
            fbcon_set_active(1);
            current_vt = shell_run();
        }
        if(current_vt < 1 || current_vt > 9) current_vt = 2;
    }

    for(;;) __asm__ volatile("hlt");
}
