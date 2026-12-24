CC = gcc
AS = as
LD = ld
CFLAGS = -std=gnu11 -ffreestanding -O2 -Wall -Wextra -fno-stack-protector -fno-pie -mno-red-zone -m64 -Iinclude -MMD -MP
ASFLAGS = --64
LDFLAGS = -T linker.ld -nostdlib -z max-page-size=0x1000

# Service addresses (calling, store, STUN): config/services.conf, which is not in git. Without it
# the OS is built with no calling service and no store (see config/services.example.conf).
-include config/services.conf
SVC_GEN = include/amdroid/services_gen.h
$(shell sh tools/svc-gen.sh "$(AMTEL_SERVER)" "$(STORE_URL)" "$(STUN_SERVER)" $(SVC_GEN))

# SBB (Shimba Bominater), the security layer: config/sbb.conf, which is not in git.
# Without it SBB is off (config/sbb.example.conf is the template).
-include config/sbb.conf
SBB_GEN = include/amdroid/sbb_gen.h
$(shell sh tools/sbb-gen.sh "$(SBB_ENABLE)" "$(SBB_STRICT)" "$(SBB_TAG)" $(SBB_GEN))

# Auto-bump build number on every build (not clean). version.h includes buildver.h.
BUILDVER = include/amdroid/buildver.h
ifneq ($(filter clean,$(MAKECMDGOALS)),)
# no bump on clean
else
$(shell sh tools/bump-build.sh $(BUILDVER) out/.buildnum)
endif

KERNEL = out/amdroid.elf
ISO = out/amdroid.iso

# Framebuffer mode requested from GRUB, as WIDTHxHEIGHTxBPP (bpp must be 32).
# The QEMU window is as big as this mode, so it defaults to about 85% of the host screen
# (tools/screen-fit.sh): the window fits on the display instead of covering all of it.
# Override on the command line, e.g.: make GFXMODE=1920x1080x32
GFXMODE ?= $(shell sh tools/screen-fit.sh)

# The kernel forces this exact mode on QEMU's VGA; keep it in sync with GFXMODE.
# More modes for GRUB to try, in order, when GFXMODE is not on offer (the BIOS decides), and the mode of the safe-mode entry.
GFXEXTRA ?=
GFXSAFE ?= $(GFXMODE)
GFX_W := $(word 1,$(subst x, ,$(GFXMODE)))
GFX_H := $(word 2,$(subst x, ,$(GFXMODE)))
CFLAGS += -DFB_W=$(GFX_W) -DFB_H=$(GFX_H)

# PHONE=1: the phone build. QEMU's std VGA does not actually take a 600x800 mode
# (the framebuffer stays 800x600), so the phone build runs at 800x600 but enables
# the phone-shaped layout (full-width windows, full-width Start menu, OSK).
ifdef BYPASS
CFLAGS += -DBYPASS
endif
ifdef PHONE
CFLAGS += -DPHONE
endif

# make PERF_LOG=1: the GUI writes its redraw counts and times to the serial port every second.
ifdef PERF_LOG
CFLAGS += -DGUI_PERF_LOG
endif

# make WIFI_MOCK=1: a made-up Wi-Fi chip with made-up networks (src/kernel/net/wifimock.c), to try the Wi-Fi screens in an emulator.
# Never part of a shipped OS: build it in a separate copy of the tree (the flags change, so everything is compiled again).
ifdef WIFI_MOCK
CFLAGS += -DWIFI_MOCK
ifdef WIFI_MOCK_FW
CFLAGS += -DWIFI_MOCK_FW
endif
endif

# Am-Droid OS layer: the GUI core in src/os/gui/, and every app in apps/.
# (src/kernel/ is the fuss kernel: boot, memory, drivers, scheduling, the
# framebuffer primitives and the in-kernel Fuss interpreter it runs apps with.
# See docs/architecture.md.)
GUI_SRCS = $(wildcard src/os/gui/*.c) $(wildcard apps/*.c)

# The Husser renderer: the web engine (HTML, CSS, layout, images) and the JavaScript
# engine, built for ring 3 as a blob that the kernel embeds and starts as a process.
#
# JS_ENGINE picks the JavaScript backend:
#   qjs    (default) the vendored quickjs-ng port (jsdom_qjs.c + out/quickjs sources)
#   legacy           the hand-written interpreter (jsdom.c + src/kernel/js/js.c, regex.c)
JS_ENGINE ?= qjs

QJS_DIR  = out/quickjs/src/quickjs-0.18.0
QJS_DONE = out/quickjs/.done
QJS_CORE = quickjs libregexp libunicode dtoa
QJS_OBJS = $(addprefix out/husser/qjs/,$(addsuffix .o,$(QJS_CORE)))
# The vendored engine compiles freestanding against the shim in shim/qjs (which must win
# over include/), with CONFIG_ATOMICS off (no threads) and NDEBUG (no asserts/dumps).
QJS_CFLAGS = -std=gnu11 -ffreestanding -O2 -fno-stack-protector -fno-pie -mno-red-zone -m64 -w \
             -DNDEBUG -D__STDC_NO_ATOMICS__=1 -D_GNU_SOURCE \
             -Wno-error=implicit-function-declaration -Wno-error=implicit-int \
             -Isrc/user/husser/shim/qjs -Isrc/user/husser/shim -Iinclude -I$(QJS_DIR) -MMD -MP

HUSSER_WEB = src/kernel/web/html.c src/kernel/web/css.c src/kernel/web/layout.c src/kernel/web/image.c src/kernel/web/svg.c src/kernel/web/webp.c src/kernel/web/canvas.c

ifeq ($(JS_ENGINE),legacy)
HUSSER_ENGINE     = $(HUSSER_WEB) src/kernel/web/jsdom.c src/kernel/js/js.c src/kernel/js/regex.c
HUSSER_EXTRA_OBJS =
else
HUSSER_ENGINE     = $(HUSSER_WEB) src/kernel/web/jsdom_qjs.c
HUSSER_EXTRA_OBJS = $(QJS_OBJS) out/husser/qjs_shim.o
endif

HUSSER_SRCS = src/user/husser/husser.c src/user/husser/heap_shim.c src/user/husser/painter.c $(HUSSER_ENGINE) src/lib/string.c src/lib/klib.c src/lib/kmath.c
HUSSER_OBJS = $(addprefix out/husser/,$(notdir $(HUSSER_SRCS:.c=.o))) $(HUSSER_EXTRA_OBJS)
HUSSER_CFLAGS = -std=gnu11 -ffreestanding -O2 -fno-stack-protector -fno-pie -mno-red-zone -m64 -w -Isrc/user/husser/shim -Iinclude -MMD -MP

C_SRCS = \
 src/kernel/main.c \
 src/kernel/idt.c \
 src/kernel/bootguard.c \
 src/kernel/cpuboost.c \
 src/kernel/memory/pmm.c \
 src/kernel/memory/heap.c \
 src/kernel/memory/vmm.c \
 src/kernel/fs/vfs.c \
 src/kernel/sched/sched.c \
 src/kernel/shell.c \
 src/kernel/netscreen.c \
 src/kernel/drivers/serial.c \
 src/kernel/drivers/vga.c \
 src/kernel/drivers/pic.c \
 src/kernel/drivers/timer.c \
 src/kernel/drivers/keyboard.c \
 src/kernel/drivers/ata.c \
 src/kernel/drivers/fb.c \
 src/kernel/drivers/mouse.c \
 $(GUI_SRCS) \
 src/kernel/fs/fat32.c \
 src/kernel/pkg/pkg.c \
 src/kernel/syscall.c \
 src/kernel/linux_abi.c \
 src/lib/console.c \
 src/lib/string.c \
 src/lib/klib.c \
 src/lib/kmath.c \
 src/lib/markdown.c \
 src/kernel/fuss/front.c \
 src/kernel/fuss/eval.c \
 src/kernel/fuss/lib.c \
 src/kernel/fuss/run.c \
 src/kernel/fuss/gc.c \
 src/kernel/fuss/task.c \
 src/kernel/fuss/r3d.c \
 src/kernel/fuss/snd.c \
 src/kernel/fuss/fnet.c \
 src/kernel/fuss/ui.c \
 src/kernel/fuss/quirc_glue.c \
 src/kernel/fuss/quirc/quirc.c \
 src/kernel/fuss/quirc/identify.c \
 src/kernel/fuss/quirc/decode.c \
 src/kernel/fuss/quirc/version_db.c \
 src/kernel/fuss/m3d.c \
 src/kernel/fuss/mesh.c \
 src/kernel/fuss/aw.c \
 src/kernel/gdt.c \
 src/kernel/memory/vm.c \
 src/kernel/userdemo.c \
 src/kernel/husser_bridge.c \
 src/kernel/elf.c \
 src/kernel/drivers/rtc.c \
 src/kernel/drivers/fbcon.c \
 src/kernel/auth.c \
 src/kernel/sbb/sbb.c \
 src/kernel/fs/ext2.c \
 src/kernel/drivers/pci.c \
 src/kernel/drivers/hda.c \
 src/kernel/drivers/hdapath.c \
 src/kernel/drivers/e1000.c \
 src/kernel/drivers/iwlwifi.c \
 src/kernel/drivers/iwl_fw.c \
 src/kernel/drivers/iwl_fwdisk.c \
 src/kernel/drivers/virtio_net.c \
 src/kernel/drivers/rtl8169.c \
 src/kernel/drivers/rtl8139.c \
 src/kernel/drivers/blk.c \
 src/kernel/acpi.c \
 src/kernel/smp.c \
 src/kernel/drivers/ahci.c \
 src/kernel/drivers/nvme.c \
 src/kernel/drivers/tpm.c \
 src/kernel/drivers/sdhci.c \
 src/kernel/drivers/xhci.c \
 src/kernel/drivers/uvc.c \
 src/kernel/net/nic.c \
 src/kernel/net/wireless.c \
 src/kernel/net/wifidrv.c \
 src/kernel/net/wifimock.c \
 src/kernel/net/ieee80211.c \
 src/kernel/net/wpa_sm.c \
 src/kernel/net/ccmp.c \
 src/kernel/net/wifi.c \
 src/kernel/net/net.c \
 src/kernel/net/tls.c \
 src/kernel/net/netclock.c \
 src/kernel/net/ident.c \
 src/kernel/net/fetch.c \
 src/kernel/net/update.c \
 src/kernel/mp3/mp3.c \
 src/kernel/tel/tel.c \
 src/kernel/tel/micagc.c \
 src/kernel/tel/telstore.c \
 src/kernel/tel/amcrypto.c \
 src/kernel/tel/amlink.c \
 src/kernel/crypto/sha256.c \
 src/kernel/crypto/sha1.c \
 src/kernel/crypto/aes.c \
 src/kernel/web/image.c \
 src/kernel/web/svg.c \
 src/kernel/web/webp.c \
 src/kernel/reel_bridge.c

ASM_SRCS = \
 src/boot/syscall_entry.asm \
 src/boot/boot.asm \
 src/boot/isr_stubs.asm \
 src/boot/ap.asm \
 src/user/hello.asm \
 src/user/busy.asm \
 src/user/husser/husser_blob.asm \
 src/user/reel/reel_blob.asm

OBJS = $(C_SRCS:.c=.o) $(ASM_SRCS:.asm=.o)

# The Intel Wi-Fi firmware (the 6000 series: Ultimate-N 6300 and Advanced-N 6200) is Intel's file, kept out of the repository:
# drop iwlwifi-6000-4.ucode (from linux-firmware) into firmware/ and it is built into every variant of the OS (tools/dell/get-wifi-firmware.sh
# fetches it and checks it); without it the OS still builds, and the Wi-Fi driver looks for IWL6000.UCO on the data disk instead
# (or downloads it: `wifi firmware`, or Settings > Network).
IWL_FW = firmware/iwlwifi-6000-4.ucode
ifneq ($(wildcard $(IWL_FW)),)
OBJS += src/kernel/drivers/iwl_fw_blob.o
src/kernel/drivers/iwl_fw_blob.o: $(IWL_FW)
endif

# RAM for the VM. 1G is enough for ultra mode (the browser's big caches and script heap).
MEM ?= 1G
# sound for MVP (the video player) and beep: an HD Audio card on PulseAudio
QEMU_AUDIO = -audiodev pa,id=snd0 -device intel-hda -device hda-duplex,audiodev=snd0
# QEMU's window: GTK, zoomed down to fit the screen if the guest mode is still bigger than
# it. `make run QEMU_DISPLAY="-display none -serial stdio"` for no window, `-display sdl`
# for SDL.
QEMU_DISPLAY ?= -display gtk,zoom-to-fit=on
# Hardware virtualization when the host has it (/dev/kvm usable): the OS runs at near
# native speed instead of being emulated instruction by instruction (TCG). `make run KVM=0`
# forces emulation. KVM needs VT-x/AMD-V switched on in the BIOS/UEFI and the kvm module
# loaded (sudo modprobe kvm_intel); `make kvm` says what this machine is missing.
KVM_OK := $(shell test -r /dev/kvm -a -w /dev/kvm && echo 1)
ifeq ($(KVM),0)
QEMU_ACCEL := -accel tcg,thread=multi
else ifeq ($(KVM_OK),1)
QEMU_ACCEL := -accel kvm -cpu host
else
QEMU_ACCEL := -accel tcg,thread=multi
endif

all: $(ISO)

# Programs for the disk (run them with `run NAME.ELF` in the OS).
USER_PROGS = hello spin cat echo fwrite whoami sigtest
USER_ELFS = $(addprefix out/user/,$(addsuffix .elf,$(USER_PROGS)))

# The husser blob must exist before its asm file is assembled.
src/user/husser/husser_blob.o: src/user/husser/husser_blob.asm out/user/husser.bin out/user/husser_defs.inc

# The husser renderer: ET_EXEC at VM_USER_BASE, flattened for embedding.
vpath %.c src/kernel/web src/kernel/js src/lib src/user/husser
out/husser/%.o: %.c
	@mkdir -p out/husser
	$(CC) $(HUSSER_CFLAGS) -c $< -o $@

# quickjs-ng is vendored (downloaded + checksummed) by tools/quickjs/fetch.sh.
$(QJS_DONE):
	bash tools/quickjs/fetch.sh

# The vendored core sources, compiled freestanding against the qjs shim.
out/husser/qjs/%.o: $(QJS_DIR)/%.c $(QJS_DONE)
	@mkdir -p out/husser/qjs
	$(CC) $(QJS_CFLAGS) -c $< -o $@

# The QuickJS DOM backend and libc gap-fill also use the qjs shim (shim/qjs first).
out/husser/jsdom_qjs.o: HUSSER_CFLAGS := $(QJS_CFLAGS)
out/husser/jsdom_qjs.o: $(QJS_DONE)
out/husser/qjs_shim.o:  HUSSER_CFLAGS := $(QJS_CFLAGS)
out/husser/qjs_shim.o:  $(QJS_DONE)

out/user/husser.elf: $(HUSSER_OBJS) src/user/husser/linker.ld
	@mkdir -p out/user
	$(LD) -T src/user/husser/linker.ld -nostdlib -static -o $@ $(HUSSER_OBJS)

# verify the entry and flatten the image
out/user/husser.bin: out/user/husser.elf
	objcopy -O binary $< $@

out/user/husser_defs.inc: out/user/husser.elf
	@nm $< | awk '$$NF=="__husser_end"{print ".global husser_bss_end\nhusser_bss_end = 0x" $$1 ";"} $$NF=="_start"{print ".global husser_entry\nhusser_entry = 0x" $$1 ";"}' > $@
	@grep -q husser_entry $@ || { echo "husser: _start not found"; exit 1; }
	@test -s $@ || { echo "husser: __husser_end not found"; exit 1; }

# Reel, the media process: demuxing (src/media), the vendored decoders and colour
# conversion, built with musl for ring 3 and embedded like Husser. The decoders come from
# tools/codecs/build.sh (FFmpeg's libavcodec, dav1d, musl; downloaded once, checksummed).
CODECS = out/codecs
CODECS_DONE = $(CODECS)/.done
REEL_CC = $(CODECS)/musl/bin/musl-gcc
REEL_CFLAGS = -std=gnu11 -O2 -fno-pie -fno-stack-protector -fno-asynchronous-unwind-tables -w \
 -Iinclude -Isrc/media -I$(CODECS)/src/ffmpeg-7.1.2 -I$(CODECS)/ffbuild \
 -I$(CODECS)/src/dav1d-1.5.1/include -I$(CODECS)/src/dav1d-1.5.1/build/include
REEL_SRCS = src/user/reel/reel.c src/media/sbuf.c src/media/codec.c src/media/yuv.c
REEL_OBJS = $(addprefix out/reel/,$(notdir $(REEL_SRCS:.c=.o))) out/reel/glue.o
REEL_LIBS = $(CODECS)/lib/libavcodec.a $(CODECS)/lib/libswresample.a $(CODECS)/lib/libavutil.a \
 $(CODECS)/lib/libdav1d.a $(CODECS)/lib/libc-musl.a
LIBGCC := $(shell $(CC) -print-libgcc-file-name)

$(CODECS_DONE):
	bash tools/codecs/build.sh

out/reel/reel.o: src/user/reel/reel.c $(CODECS_DONE) include/amdroid/reel_proto.h src/media/media.h
	@mkdir -p out/reel
	$(REEL_CC) $(REEL_CFLAGS) -c $< -o $@
out/reel/%.o: src/media/%.c $(CODECS_DONE) src/media/media.h
	@mkdir -p out/reel
	$(REEL_CC) $(REEL_CFLAGS) -c $< -o $@
# the allocator replaces malloc: the compiler must not assume what malloc/free do
out/reel/glue.o: src/user/reel/glue.c $(CODECS_DONE)
	@mkdir -p out/reel
	$(REEL_CC) $(REEL_CFLAGS) -fno-builtin -ffreestanding -c $< -o $@

out/user/reel.elf: $(REEL_OBJS) $(CODECS_DONE) src/user/reel/linker.ld
	@mkdir -p out/user
	$(LD) -T src/user/reel/linker.ld -static -nostdlib --no-warn-rwx-segments -o $@ $(REEL_OBJS) $(REEL_LIBS) $(LIBGCC)

out/user/reel.bin: out/user/reel.elf
	objcopy -O binary $< $@

out/user/reel_defs.inc: out/user/reel.elf
	@nm $< | awk '$$NF=="__reel_end"{print ".global reel_bss_end\nreel_bss_end = 0x" $$1 ";"} $$NF=="_start"{print ".global reel_entry\nreel_entry = 0x" $$1 ";"}' > $@
	@grep -q reel_entry $@ || { echo "reel: _start not found"; exit 1; }
	@grep -q reel_bss_end $@ || { echo "reel: __reel_end not found"; exit 1; }

src/user/reel/reel_blob.o: src/user/reel/reel_blob.asm out/user/reel.bin out/user/reel_defs.inc

# The media pipeline on the host, against real files: make mediatest; out/mtest/mediatest FILE
mediatest: $(CODECS_DONE)
	@mkdir -p out/mtest
	$(REEL_CC) -O2 -static -no-pie -fno-pie $(filter-out -w,$(REEL_CFLAGS)) -Wall -o out/mtest/mediatest \
	  tools/harness/mediatest.c src/media/sbuf.c src/media/codec.c src/media/yuv.c \
	  $(CODECS)/lib/libavcodec.a $(CODECS)/lib/libswresample.a $(CODECS)/lib/libavutil.a $(CODECS)/lib/libdav1d.a -lm

userprogs: $(USER_ELFS)

# BearSSL (TLS for HTTPS) is vendored (downloaded + checksummed) by tools/bearssl/fetch.sh and
# built freestanding into a library; the kernel links only what it uses. Its platform helpers
# (host RNG, host clock) and its x86 intrinsics are switched off.
BEAR_DONE   = out/bearssl/.done
BEAR_DIR    = out/bearssl/src/bearssl-0.6
BEAR_LIB    = out/bearssl/libbearssl.a
BEAR_CFLAGS = $(filter-out -Wall -Wextra,$(CFLAGS)) -w -I$(BEAR_DIR)/inc -I$(BEAR_DIR)/src \
              -DBR_RDRAND=0 -DBR_USE_URANDOM=0 -DBR_USE_GETENTROPY=0 -DBR_USE_WIN32_RAND=0 \
              -DBR_USE_UNIX_TIME=0 -DBR_USE_WIN32_TIME=0 -DBR_AES_X86NI=0 -DBR_SSE2=0 -DBR_POWER8=0

$(BEAR_DONE):
	bash tools/bearssl/fetch.sh

# one library from all its sources (listed after the download, so a recursive shell does it)
$(BEAR_LIB): $(BEAR_DONE)
	@mkdir -p out/bearssl/obj
	@echo "bearssl: compiling"
	@set -e; for f in $$(find $(BEAR_DIR)/src -name '*.c'); do \
	    $(CC) $(BEAR_CFLAGS) -c $$f -o out/bearssl/obj/$$(basename $$f .c).o; done
	@rm -f $@ && ar rcs $@ out/bearssl/obj/*.o

src/kernel/net/tls.o: CFLAGS += -I$(BEAR_DIR)/inc
src/kernel/net/ident.o: CFLAGS += -I$(BEAR_DIR)/inc
src/kernel/tel/amcrypto.o: CFLAGS += -I$(BEAR_DIR)/inc
src/kernel/tel/amcrypto.o: $(BEAR_DONE)
src/kernel/net/ident.o: $(BEAR_DONE)
src/kernel/net/tls.o: $(BEAR_DONE) src/kernel/net/tls_roots.inc

$(KERNEL): $(OBJS) out/user/husser.bin out/user/husser_defs.inc out/user/reel.bin out/user/reel_defs.inc $(BEAR_LIB)
	$(LD) $(LDFLAGS) $(OBJS) $(BEAR_LIB) -o $(KERNEL)
ifeq ($(SBB_ENABLE),1)
	python3 tools/sbb-stamp.py $(KERNEL)
endif

out/user/%.elf: src/user/c/%.c src/user/c/ulib.c src/user/c/ulib.h src/user/c/linker.ld
	@mkdir -p out/user
	$(CC) -std=gnu11 -ffreestanding -O2 -fno-stack-protector -fno-pie -mno-red-zone -m64 -Wall -c src/user/c/ulib.c -o out/user/ulib.o
	$(CC) -std=gnu11 -ffreestanding -O2 -fno-stack-protector -fno-pie -mno-red-zone -m64 -Wall -c $< -o out/user/$*.o
	$(LD) -T src/user/c/linker.ld -nostdlib -static -o $@ out/user/ulib.o out/user/$*.o

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

# The interpreter is hot code: build it optimised.
src/kernel/fuss/%.o: CFLAGS += -O2

# Vendored quirc (QR decoder): asserts off (no __assert_fail in the kernel).
src/kernel/fuss/quirc/%.o: CFLAGS += -DNDEBUG -O2

# Drawing code is hot too.
src/os/gui/%.o: CFLAGS += -O2
apps/%.o: CFLAGS += -O2
src/kernel/drivers/fb.o: CFLAGS += -O2
# The video player's path: decoding frames, reading the disk, streaming sound.
src/kernel/web/image.o: CFLAGS += -O2
src/kernel/web/svg.o: CFLAGS += -O2
src/kernel/web/webp.o: CFLAGS += -O2
src/kernel/fs/fat32.o: CFLAGS += -O2
src/kernel/drivers/ata.o: CFLAGS += -O2
src/kernel/drivers/hda.o: CFLAGS += -O2
src/lib/kmath.o: CFLAGS += -O2
src/lib/markdown.o: CFLAGS += -O2
# the TCP/IP stack handles every packet: optimized (the rest of the kernel stays -O0)
src/kernel/net/net.o: CFLAGS += -O2
# Reel's kernel side: it copies the sound and the pictures for every frame
src/kernel/reel_bridge.o: CFLAGS += -O2

# A change of build options (GFXMODE, PERF_LOG) rebuilds what the old ones compiled.
FLAGS_STAMP = out/.flags
$(FLAGS_STAMP): FORCE
	@mkdir -p out
	@echo '$(CFLAGS)' | cmp -s - $@ || echo '$(CFLAGS)' > $@
$(OBJS): $(FLAGS_STAMP)
FORCE:

%.o: %.asm
	$(AS) $(ASFLAGS) $< -o $@

$(ISO): $(KERNEL) grub.cfg
	mkdir -p out/iso/boot/grub
	cp $(KERNEL) out/iso/boot/amdroid.elf
	sed -e 's/^set gfxpayload=.*/set gfxpayload=$(GFXMODE)$(GFXEXTRA)/' -e 's/@SAFE@/$(GFXSAFE)/' grub.cfg > out/iso/boot/grub/grub.cfg
	grub-mkrescue -o $(ISO) out/iso 2>/dev/null

# The two shipped boots.
#   amdroid-desktop.iso — the normal desktop (800x600).
#   amdroid-touch.iso   — the phone build: portrait boot (600x800) with the phone
#                         layout (full-width windows and the Start menu).
amdroid-desktop.iso:
	$(MAKE) out/amdroid.iso GFXMODE=800x600x32
	cp out/amdroid.iso out/amdroid-desktop.iso

amdroid-touch.iso:
	$(MAKE) out/amdroid.iso GFXMODE=600x800x32 PHONE=1
	cp out/amdroid.iso out/amdroid-touch.iso

# The Dell Latitude E6430 (1366x768 panel): the desktop build with fallback screen modes, and a safe mode at 1024x768.
# See docs/dell-e6430.md.
DELL_GFX = GFXMODE=1366x768x32 GFXEXTRA=,1280x800x32,1024x768x32,auto GFXSAFE=1024x768x32,auto
amdroid-e6430.iso:
	$(MAKE) out/amdroid.iso $(DELL_GFX)
	cp out/amdroid.iso out/amdroid-e6430.iso

# The per-flavour kernel ELFs the in-OS updater downloads (see src/kernel/net/update.c).
# Built one flavour at a time on purpose: they share object files, so never in one make -j.
# Attach these to the GitHub release (the updater finds them by name and checks SHA-256).
release-elfs:
	@mkdir -p out/upd
	$(MAKE) out/amdroid.elf GFXMODE=800x600x32
	cp out/amdroid.elf out/upd/amdroid-desktop.elf
	$(MAKE) out/amdroid.elf GFXMODE=600x800x32 PHONE=1
	cp out/amdroid.elf out/upd/amdroid-touch.elf
	$(MAKE) out/amdroid.elf $(DELL_GFX)
	cp out/amdroid.elf out/upd/amdroid-e6430.elf
	@echo "kernels in out/upd/: attach amdroid-*.elf to the release"

# The touch build with no first-boot setup and no lock (for testing). Build it on its own, never in the
# same make -j as amdroid-touch.iso or amdroid-desktop.iso: they share out/amdroid.iso.
amdroid-bypass.iso:
	$(MAKE) out/amdroid.iso GFXMODE=600x800x32 PHONE=1 BYPASS=1
	cp out/amdroid.iso out/amdroid-bypass.iso

# QEMU's std VGA does not display a 600x800 mode; the Bochs display device does.
# `make run-touch` opens the phone build in a real portrait window.
run-touch: amdroid-touch.iso
	qemu-system-x86_64 $(QEMU_ACCEL) $(QEMU_DISPLAY) -vga none \
	  -device bochs-display,xres=600,yres=800,xmax=600,ymax=800 \
	  -cdrom out/amdroid-touch.iso -serial stdio -m $(MEM) $(QEMU_AUDIO)

# `make run-phone` is run-touch set up for actually using the phone: the virtual disk
# (so contacts, the call log and settings survive a reboot), a network card, and the two
# telephony ports forwarded in from the host so tools/phone/peer.py can ring the phone.
#   python3 tools/phone/peer.py answer                 pick up a call from the phone
#   python3 tools/phone/peer.py call 127.0.0.1 \
#           --sig-port 15060 --aud-port 15004          ring the phone from here
# The phone's own number is shown on its keypad; this computer is 010000002002.
run-phone: amdroid-touch.iso
	qemu-system-x86_64 $(QEMU_ACCEL) $(QEMU_DISPLAY) -vga none -boot d \
	  -device bochs-display,xres=600,yres=800,xmax=600,ymax=800 \
	  -cdrom out/amdroid-touch.iso -serial stdio -m $(MEM) $(QEMU_AUDIO) \
	  -drive file=disk.img,format=raw,if=ide \
	  -netdev user,id=n0,hostfwd=udp::15060-:5060,hostfwd=udp::15004-:5004 \
	  -device e1000,netdev=n0

clean:
	rm -f $(OBJS) $(OBJS:.o=.d) $(KERNEL) $(ISO) $(FLAGS_STAMP)
	rm -rf out/iso out/husser out/user/husser.elf out/user/husser.bin out/user/husser_defs.inc

run: $(ISO)
	qemu-system-x86_64 $(QEMU_ACCEL) $(QEMU_DISPLAY) -cdrom $(ISO) -serial stdio -m $(MEM) $(QEMU_AUDIO)

run-hd: $(KERNEL)
	qemu-system-x86_64 $(QEMU_ACCEL) $(QEMU_DISPLAY) -kernel $(KERNEL) -serial stdio -m $(MEM)

# ---- app packages (.adp) and a FAT32 disk image to install them from ----
# `make pkgs`  builds the sample packages in out/pkg/
# `make disk`  builds disk.img (FAT32) with the packages in its root
# `make run-disk` boots the ISO with that disk attached (so the App Store sees them)
PKG_OUT = out/pkg
ADP_FILES = $(PKG_OUT)/HELLO.ADP $(PKG_OUT)/BARS.ADP $(PKG_OUT)/SKETCHY.ADP $(PKG_OUT)/MDVIEW.ADP \
            $(PKG_OUT)/SNAKE.ADP $(PKG_OUT)/TILES.ADP $(PKG_OUT)/LIFE.ADP $(PKG_OUT)/STARS.ADP \
            $(PKG_OUT)/GALLERY.ADP $(PKG_OUT)/MUSIC.ADP $(PKG_OUT)/MOUSEPAD.ADP \
            $(PKG_OUT)/TIMER.ADP $(PKG_OUT)/DICE.ADP $(PKG_OUT)/ORBIT.ADP

# the newer apps: examples/apps/<lowercase id> -> out/pkg/<ID>.ADP
STORE_APPS = snake tiles life stars gallery music longshot bender remote mousepad widzoo qterm timer dice orbit
$(foreach a,$(STORE_APPS),$(eval $(PKG_OUT)/$(shell echo $(a) | tr a-z A-Z).ADP: examples/apps/$(a)/app.manifest examples/apps/$(a)/MAIN.FAS $$(wildcard examples/apps/$(a)/ICON) tools/adp-build.py ; @mkdir -p $(PKG_OUT) && python3 tools/adp-build.py examples/apps/$(a) -o $$@))

$(PKG_OUT)/HELLO.ADP: examples/apps/hello/app.manifest examples/apps/hello/MAIN.FAS examples/apps/hello/ICON tools/adp-build.py
	@mkdir -p $(PKG_OUT)
	python3 tools/adp-build.py examples/apps/hello -o $@

$(PKG_OUT)/BARS.ADP: examples/apps/bars/app.manifest examples/apps/bars/MAIN.FAS examples/apps/bars/ICON tools/adp-build.py
	@mkdir -p $(PKG_OUT)
	python3 tools/adp-build.py examples/apps/bars -o $@

$(PKG_OUT)/SKETCHY.ADP: examples/apps/sketchy/app.manifest examples/apps/sketchy/MAIN.FAS tools/adp-build.py
	@mkdir -p $(PKG_OUT)
	python3 tools/adp-build.py examples/apps/sketchy -o $@

$(PKG_OUT)/MDVIEW.ADP: examples/apps/mdview/app.manifest examples/apps/mdview/MAIN.FAS examples/apps/mdview/ICON tools/adp-build.py
	@mkdir -p $(PKG_OUT)
	python3 tools/adp-build.py examples/apps/mdview -o $@

# A deliberately corrupt package, to show the installer rejecting bad input.
$(PKG_OUT)/BROKEN.ADP: $(PKG_OUT)/HELLO.ADP
	head -c 200 $(PKG_OUT)/HELLO.ADP > $@

pkgs: $(ADP_FILES) $(PKG_OUT)/BROKEN.ADP

# The App Store server: the catalog and packages the App Store app downloads (from the guest,
# QEMU's user network reaches it at 10.0.2.2:8642). Apps with a store.meta are listed.
store-server:
	python3 tools/store-server.py

store-export:
	python3 tools/store-export.py

disk.img: $(ADP_FILES) $(PKG_OUT)/BROKEN.ADP
	@rm -f $@
	mkfs.fat -C -F 32 -S 512 -s 1 $@ 65536
	mcopy -o -i $@ $(ADP_FILES) $(PKG_OUT)/BROKEN.ADP ::/
	@mkdir -p out
	@if [ -n "$(strip $(STORE_URL))" ]; then echo "$(strip $(STORE_URL))" > out/STORE.CFG; mcopy -o -i $@ out/STORE.CFG ::/; fi

disk: disk.img

# format=raw is not cosmetic: with a guessed format QEMU refuses writes to the start of the
# image, which is where the FAT and its FSInfo sector live, so the OS could read the disk but
# never save a file (downloads, YouTube videos).
run-disk: $(ISO) disk.img
	qemu-system-x86_64 $(QEMU_ACCEL) $(QEMU_DISPLAY) -cdrom $(ISO) \
		-drive file=disk.img,format=raw,if=ide,index=0,media=disk \
		-boot d -serial stdio -m $(MEM) $(QEMU_AUDIO)

# ---- run the OS on a phone (Termux + QEMU, screen over VNC) ----
# `make run-vnc` serves the desktop on vnc://127.0.0.1:5901 instead of opening a window.
# `make phone-bundle` packs the ISO with tools/phone/ for adb push to the phone.
VNC_DISPLAY ?= 1
run-vnc: $(ISO)
	qemu-system-x86_64 $(QEMU_ACCEL) -m $(MEM) -smp 1 -cdrom $(ISO) -boot d -vga std \
		-display vnc=127.0.0.1:$(VNC_DISPLAY) -serial file:out/qemu-serial.log -monitor none \
		-device qemu-xhci -device usb-tablet \
		-netdev user,id=n0 -device e1000,netdev=n0

# Copy the current kernel to the update volume of a stick made by tools/dell/make-usb.sh.
# The stick keeps its boot image; only /boot/amdroid.elf on it changes.
#   make usb-update USB=/dev/sdX
usb-update:
	@[ -n "$(USB)" ] || { echo "usage: make usb-update USB=/dev/sdX"; exit 1; }
	$(MAKE) out/amdroid.elf $(DELL_GFX)
	sudo tools/dell/update-usb.sh "$(USB)" "$(KERNEL)"

# The phone as the emulator's screen over USB: QEMU runs here, the phone's browser
# shows the screen and sends touches/keys through `adb reverse` (no app to install).
usb-display: $(ISO)
	sh tools/phone/usb-display.sh

phone-bundle: $(ISO)
	rm -rf out/phone
	mkdir -p out/phone/amdroid
	cp $(ISO) tools/phone/run.sh tools/phone/setup.sh tools/phone/README.md out/phone/amdroid/
	tar -C out/phone -czf out/amdroid-phone.tar.gz amdroid
	@echo "out/amdroid-phone.tar.gz -> adb push to the phone, then read amdroid/README.md"

# Why the VM is fast or slow on this machine, and where to fix it: `make kvm`
kvm:
	@if [ "$(KVM_OK)" = 1 ]; then \
		echo "KVM: available - run/run-hd/run-disk use -accel kvm -cpu host"; \
	else \
		echo "KVM: not available - run/run-hd/run-disk emulate the CPU (TCG, slow but correct)"; \
		if grep -qw vmx /proc/cpuinfo || grep -qw svm /proc/cpuinfo; then \
			echo "  the CPU offers it: load the module with  sudo modprobe kvm_intel  (kvm_amd on AMD)"; \
		else \
			echo "  the CPU reports no vmx/svm: switch Virtualization Technology (VT-x/AMD-V) on in the BIOS/UEFI, save, reboot"; \
		fi; \
		lsmod 2>/dev/null | grep -qE '^kvm_(intel|amd)' && echo "  the kvm module is loaded but /dev/kvm is missing or not writable - check its permissions"; \
	fi; :

.PHONY: all clean run run-hd run-disk run-vnc usb-display usb-update phone-bundle disk pkgs store-server store-export userprogs kvm mediatest FORCE

# Header dependencies (written by -MMD): a changed header rebuilds the files that use it.
-include $(OBJS:.o=.d) $(HUSSER_OBJS:.o=.d)
