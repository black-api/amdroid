#ifndef AMDROID_PKG_H
#define AMDROID_PKG_H
/* The Am-Droid package manager. Installs ".adp" packages (built with
 * tools/adp-build.py) onto the FAT32 disk under /APPS/<ID>/, lists what is
 * installed, launches apps and removes them. An installed app is a Fuss
 * program that draws with the fb_* builtins and reads input with poll_key(). */
#include "amdroid/types.h"

#define PKG_MAX_APPS   32          /* most installed apps we enumerate */
#define PKG_ID_MAX     12
#define PKG_NAME_MAX   48
#define PKG_ART_MAX    3072         /* the icon drawing (ICON file), see gui/appicon.c: room for ~190 shapes */

/* This build's platform version. A package's "requires" field is checked
 * against it (e.g. "amdroid1+", "amdroid.any", "amdroid2.5"). */
#define AMD_VER_MAJOR  1
#define AMD_VER_MINOR  10   /* platform version = OS version without the leading 0 (OS 0.1.10 = amdroid1.10), bumped together in version.h. History: 1.4 (OS 0.1.4) first had m3d_*; 1.5 adds fullscreen windows + cursor_hide; 1.6 adds m3d_tri/m3d_seg + the mesh_* file loader; 1.7 adds the Linux ABI (static ELFs + dynamic loader handoff via run_linux) and streaming installs; 1.8 adds Linux threads (clone/futex, FS/GS + FXSAVE on the syscall path); 1.9 adds the Fuss GUI upgrade (fb_line/fb_disc/fb_ring/fb_rrect/fb_arc/fb_bezier curves + ui_tween/ui_glide/ui_ease/ui_gauge/ui_spinner animations). 1.10 adds Fuss GUI freedom (per-widget styles and fb_grad/fb_rrect_b/fb_shadow/fb_clip/fb_alpha_rect + ui_style/ui_clip/ui_canvas). Packages pin their floor (Longshot: amdroid1.5+, Bender: amdroid1.6+) so older kernels refuse at install instead of dying on an unknown function */

typedef struct {
    char id[PKG_ID_MAX];           /* 8.3 dir name, e.g. "HELLO" */
    char name[PKG_NAME_MAX];       /* human name */
    char version[16];
    char author[32];
    char desc[96];
    char perms[64];                /* comma-separated, e.g. "framebuffer,storage" */
    char requires[16];             /* platform version, e.g. "amdroid1+" */
    char devices[32];              /* build flavours it targets, comma list e.g. "e6430,touch"; "" = any */
    char entry[16];                /* 8.3 program file, e.g. "MAIN.FAS" */
    int  icon;                     /* UI_ICO_* index to show */
    u32  color;                    /* its tile colour from the store, 0 if it never had one */
    char art[PKG_ART_MAX];         /* its ICON file (a drawing), empty if it has none */
} pkg_meta_t;

/* The result of inspecting a package before install: structural integrity,
 * platform-version compatibility and a security scan of its code. */
typedef struct {
    int  ok;                       /* 1 if the package is safe to install */
    int  blocking;                 /* 1 if install must be refused */
    char error[104];               /* structural/version problem, or "" */
    int  version_ok;
    int  dangerous;                /* requests or uses a dangerous capability */
    int  nfindings;                /* number of security findings */
    char findings[256];            /* newline-separated security findings */
} pkg_report_t;

/* Parse just the header of a .adp blob into *meta. 0 on success, -1 on a bad blob. */
int pkg_parse_header(const char *data, u32 len, pkg_meta_t *meta);

/* Inspect a package: structural validity, version compatibility and a security
 * scan. Fills *meta and *rep. Returns 0 if safe to install, -1 otherwise. */
int pkg_check(const char *data, u32 len, pkg_meta_t *meta, pkg_report_t *rep);

/* Install a .adp blob to /APPS/<ID>/. 0 on success; on failure returns -1 and
 * writes a reason into err (if err != NULL). Fills *out on success. */
int pkg_install(const char *data, u32 len, pkg_meta_t *out, char *err, u32 errcap);

/* Read a .adp file from the FAT32 disk (e.g. "HELLO.ADP") and install it. */
int pkg_install_file(const char *fat_path, pkg_meta_t *out, char *err, u32 errcap);

/* Download a .adp over HTTP from host:port/path and install it. host may be a
 * name (resolved by DNS) or a dotted IP. 0 on success. */
int pkg_install_url(const char *host, u16 port, const char *path, pkg_meta_t *out, char *err, u32 errcap);

/* Fill out[] with the installed apps (scans /APPS). Returns the count (<= max). */
int pkg_list(pkg_meta_t *out, int max);

/* Fill names[] with the .adp files on the disk root. Returns the count (<= max). */
int pkg_available(char names[][16], int max);

/* Build "APPS/<ID>/<ENTRY>" for launching. 0 on success. */
int pkg_entry_path(const char *id, char *out, u32 n);

/* 1 if an app with this id is installed. */
int pkg_installed(const char *id);

/* This build's flavour — its machine version, beside the platform version:
 * "e6430" (1366x768 Dell build), "touch" (phone), else "generic". Mirrors
 * the asset-name mapping in net/update.c. The store compares a catalog
 * entry's device= against this when listing, the same way requires= is
 * checked against AMD_VER at install. */
const char *pkg_flavour(void);

/* The colour of an installed app's tile, the same wherever it is shown. */
u32 pkg_color(const pkg_meta_t *m);
void pkg_set_color(const char *id, u32 rgb);

/* Changes with every install and removal (never 0). */
u32 pkg_generation(void);

/* Remove an installed app and its files. 0 on success. */
int pkg_remove(const char *id);

#endif
