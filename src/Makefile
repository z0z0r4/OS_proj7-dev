K=kernel
U=user
ARCH ?= riscv
BUILD ?= ../build/$(ARCH)
HOST_BUILD ?= ../build/host

COMMON_OBJS = \
  $K/mm/uvm.o \
  $K/dev/early_uart.o \
  $K/core/printf.o \
  $K/mm/kalloc.o \
  $K/core/spinlock.o \
  $K/core/string.o \
  $K/core/main.o \
  $K/core/proc.o \
  $K/core/syscall.o \
  $K/core/sysproc.o \
  $K/ipc/ipc.o \
  $K/dev/irq.o \
  $K/dev/devmap.o \
  $K/mm/pmem.o \
  $K/init_elf_data.o

ifeq ($(ARCH),riscv)
ARCH_OBJS = \
  $K/arch/riscv/entry.o \
  $K/arch/riscv/start.o \
  $K/arch/riscv/vm.o \
  $K/arch/riscv/swtch.o \
  $K/arch/riscv/trampoline.o \
  $K/arch/riscv/trap.o \
  $K/arch/riscv/kernelvec.o \
  $K/arch/riscv/hal.o \
  $K/arch/riscv/plic.o
ARCH_CFLAGS = -DARCH_RISCV -I$K/include -I$K/arch/riscv -mcmodel=medany
ARCH_ASFLAGS = -DARCH_RISCV -I$K/include -I$K/arch/riscv
QEMU = qemu-system-riscv64
else ifeq ($(ARCH),loongarch)
ARCH_OBJS = \
  $K/arch/loongarch/entry.o \
  $K/arch/loongarch/start.o \
  $K/arch/loongarch/vm.o \
  $K/arch/loongarch/swtch.o \
  $K/arch/loongarch/uservec.o \
  $K/arch/loongarch/kernelvec.o \
  $K/arch/loongarch/tlbrefill.o \
  $K/arch/loongarch/merror.o \
  $K/arch/loongarch/trap.o \
  $K/arch/loongarch/hal.o \
  $K/arch/loongarch/apic.o \
  $K/arch/loongarch/extioi.o
ARCH_CFLAGS = -DARCH_LOONGARCH -I$K/include -I$K/arch/loongarch -march=loongarch64 -mabi=lp64s
ARCH_ASFLAGS = -DARCH_LOONGARCH -I$K/include -I$K/arch/loongarch -march=loongarch64 -mabi=lp64s
QEMU = qemu-system-loongarch64
else
$(error unsupported ARCH=$(ARCH))
endif

KERNEL_LD = $K/arch/$(ARCH)/kernel.ld
USER_LD = $U/lib/user_$(ARCH).ld

OBJS = $(addprefix $(BUILD)/, $(ARCH_OBJS) $(COMMON_OBJS))
KERNEL_OUT = $(BUILD)/$K/kernel
FSIMG ?= $(BUILD)/fs.img
EXT2IMG = $(BUILD)/ext2.img
FAT32IMG = $(BUILD)/fat32.img
MKFS = $(HOST_BUILD)/mkfs
MKFAT32 = $(HOST_BUILD)/mkfat32

# riscv64-unknown-elf- or riscv64-linux-gnu-
# perhaps in /opt/riscv/bin
#TOOLPREFIX = 

# Try to infer the correct TOOLPREFIX if not set
ifndef TOOLPREFIX
ifeq ($(ARCH),riscv)
TOOLPREFIX := $(shell if riscv64-unknown-elf-objdump -i 2>&1 | grep 'elf64-big' >/dev/null 2>&1; \
	then echo 'riscv64-unknown-elf-'; \
	elif riscv64-elf-objdump -i 2>&1 | grep 'elf64-big' >/dev/null 2>&1; \
	then echo 'riscv64-elf-'; \
	elif riscv64-none-elf-objdump -i 2>&1 | grep 'elf64-big' >/dev/null 2>&1; \
	then echo 'riscv64-none-elf-'; \
	elif riscv64-linux-gnu-objdump -i 2>&1 | grep 'elf64-big' >/dev/null 2>&1; \
	then echo 'riscv64-linux-gnu-'; \
	elif riscv64-unknown-linux-gnu-objdump -i 2>&1 | grep 'elf64-big' >/dev/null 2>&1; \
	then echo 'riscv64-unknown-linux-gnu-'; \
	else echo "***" 1>&2; \
	echo "*** Error: Couldn't find a riscv64 version of GCC/binutils." 1>&2; \
	echo "*** To turn off this error, run 'gmake TOOLPREFIX= ...'." 1>&2; \
	echo "***" 1>&2; exit 1; fi)
else ifeq ($(ARCH),loongarch)
TOOLPREFIX := $(shell if loongarch64-linux-gnu-objdump -i >/dev/null 2>&1; \
	then echo 'loongarch64-linux-gnu-'; \
	elif loongarch64-unknown-linux-gnu-objdump -i >/dev/null 2>&1; \
	then echo 'loongarch64-unknown-linux-gnu-'; \
	else echo ''; fi)
endif
endif

ifeq ($(ARCH),loongarch)
ifeq ($(TOOLPREFIX),)
$(error Couldn't find a loongarch64 GCC/binutils; set TOOLPREFIX=... ARCH=loongarch)
endif
endif

MIN_QEMU_VERSION = 7.2

ifeq ($(ARCH),loongarch)
CC := $(shell if command -v $(TOOLPREFIX)gcc >/dev/null 2>&1; \
	then echo $(TOOLPREFIX)gcc; \
	elif command -v $(TOOLPREFIX)gcc-14 >/dev/null 2>&1; \
	then echo $(TOOLPREFIX)gcc-14; \
	else echo $(TOOLPREFIX)gcc; fi)
else
CC = $(TOOLPREFIX)gcc
endif
AS = $(TOOLPREFIX)gas
LD = $(TOOLPREFIX)ld
OBJCOPY = $(TOOLPREFIX)objcopy
OBJDUMP = $(TOOLPREFIX)objdump

DETFLAGS = -ffile-prefix-map=$(CURDIR)=.

CFLAGS = -Wall -Werror -O -fno-omit-frame-pointer -ggdb -gdwarf-2
CFLAGS += $(DETFLAGS)
CFLAGS += -MD -MP
CFLAGS += $(ARCH_CFLAGS)
CFLAGS += -ffreestanding
CFLAGS += -fno-common -nostdlib
CFLAGS += -fno-delete-null-pointer-checks
CFLAGS += -fno-builtin-strncpy -fno-builtin-strncmp -fno-builtin-strlen -fno-builtin-memset
CFLAGS += -fno-builtin-memmove -fno-builtin-memcmp -fno-builtin-log -fno-builtin-bzero
CFLAGS += -fno-builtin-strchr -fno-builtin-exit -fno-builtin-malloc -fno-builtin-putc
CFLAGS += -fno-builtin-free
CFLAGS += -fno-builtin-memcpy -Wno-main
CFLAGS += -fno-builtin-printf -fno-builtin-fprintf -fno-builtin-vprintf
CFLAGS += -I.
CFLAGS += $(shell $(CC) -fno-stack-protector -E -x c /dev/null >/dev/null 2>&1 && echo -fno-stack-protector)

# Disable PIE when possible (for Ubuntu 16.10 toolchain)
ifneq ($(shell $(CC) -dumpspecs 2>/dev/null | grep -e '[^f]no-pie'),)
CFLAGS += -fno-pie -no-pie
endif
ifneq ($(shell $(CC) -dumpspecs 2>/dev/null | grep -e '[^f]nopie'),)
CFLAGS += -fno-pie -nopie
endif

LDFLAGS = -z max-page-size=4096

.PHONY: kernel/kernel fs.img services.cpio qemu qemu-prebuilt qemu-gdb clean clean-all print-gdbport check-qemu-version

kernel/kernel: $(KERNEL_OUT)

fs.img: $(FSIMG)

$(KERNEL_OUT): $(OBJS) $(KERNEL_LD)
	@mkdir -p $(dir $@)
	$(LD) $(LDFLAGS) -T $(KERNEL_LD) -o $@ $(OBJS)
	$(OBJDUMP) -S $@ > $(BUILD)/$K/kernel.asm
	$(OBJDUMP) -t $@ | sed '1,/SYMBOL TABLE/d; s/ .* / /; /^$$/d' > $(BUILD)/$K/kernel.sym

$(BUILD)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c -o $@ $<

$(BUILD)/$K/%.o: $K/%.S
	@mkdir -p $(dir $@)
	$(CC) $(ARCH_ASFLAGS) $(DETFLAGS) -g -c -o $@ $<

tags: $(OBJS)
	etags kernel/*/*.S kernel/*/*.c kernel/arch/*/*.S kernel/arch/*/*.c

ULIB = $(BUILD)/$U/lib/ulib.o $(BUILD)/$U/lib/usys.o $(BUILD)/$U/lib/printf.o $(BUILD)/$U/lib/umalloc.o $(BUILD)/$U/lib/env.o
BCACHE_LIB = $(BUILD)/$U/lib/bcache.o
INIT_OBJS = $(BUILD)/$U/srv/init.o $(BUILD)/$U/srv/init_loader.o $(BUILD)/$U/srv/svc_cpio_data.o
VFSD_OBJS = $(BUILD)/$U/srv/vfsd.o $(BUILD)/$U/srv/vfs_dcache.o $(BUILD)/$U/srv/vfs_fs.o $(BUILD)/$U/srv/vfs_mount.o $(BUILD)/$U/srv/vfs_fd.o $(BUILD)/$U/srv/vfs_async.o
FS_SERVER_LIB = $(BUILD)/$U/srv/fs_server.o

$(BUILD)/$U/_%: $(BUILD)/$U/bin/%.o $(ULIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(LD) $(LDFLAGS) -T $(USER_LD) -o $@ $< $(ULIB)
	$(OBJDUMP) -S $@ > $(BUILD)/$U/$*.asm
	$(OBJDUMP) -t $@ | sed '1,/SYMBOL TABLE/d; s/ .* / /; /^$$/d' > $(BUILD)/$U/$*.sym

$(BUILD)/$U/_%: $(BUILD)/$U/srv/%.o $(ULIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(LD) $(LDFLAGS) -T $(USER_LD) -o $@ $< $(ULIB)
	$(OBJDUMP) -S $@ > $(BUILD)/$U/$*.asm
	$(OBJDUMP) -t $@ | sed '1,/SYMBOL TABLE/d; s/ .* / /; /^$$/d' > $(BUILD)/$U/$*.sym

$(BUILD)/$U/_%: $(BUILD)/$U/tests/%.o $(ULIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(LD) $(LDFLAGS) -T $(USER_LD) -o $@ $< $(ULIB)
	$(OBJDUMP) -S $@ > $(BUILD)/$U/$*.asm
	$(OBJDUMP) -t $@ | sed '1,/SYMBOL TABLE/d; s/ .* / /; /^$$/d' > $(BUILD)/$U/$*.sym

$(BUILD)/$U/lib/usys.S: $U/lib/usys.pl
	@mkdir -p $(dir $@)
	perl $U/lib/usys.pl > $@

$(BUILD)/$U/lib/usys.o: $(BUILD)/$U/lib/usys.S
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c -o $@ $<

SVC_CPIO = $(BUILD)/services.cpio
SVC_STAGE = $(BUILD)/svc_stage
SVC_BINS = procd uartd consoled vfsd virtio_diskd xv6fsd ext2d fat32d
SVC_STAGED = $(addprefix $(SVC_STAGE)/, $(SVC_BINS))
INIT_ELF_STAGE = $(BUILD)/init_stage/init

services.cpio: $(SVC_CPIO)

$(SVC_STAGE)/%: $(BUILD)/$U/_%
	@mkdir -p $(dir $@)
	$(OBJCOPY) --strip-all $< $@

$(SVC_CPIO): $(SVC_STAGED)
	@mkdir -p $(dir $@)
	cd $(SVC_STAGE) && printf '%s\n' $(SVC_BINS) | cpio -o -H newc -R 0:0 --reproducible --quiet > $(abspath $@)
# Fallback Python packer (mkfs/mkcpio.py):
#	python3 mkfs/mkcpio.py $@ \
#		$(foreach b,$(SVC_BINS),$(b)=$(SVC_STAGE)/$(b))

$(BUILD)/$U/srv/svc_cpio_data.S: $(SVC_CPIO)
	@mkdir -p $(dir $@)
	printf '.section .rodata\n.balign 16\n.global _svc_cpio_start\n_svc_cpio_start:\n.incbin "%s"\n.global _svc_cpio_end\n_svc_cpio_end:\n' "$(SVC_CPIO)" > $@

$(BUILD)/$U/srv/svc_cpio_data.o: $(BUILD)/$U/srv/svc_cpio_data.S $(SVC_CPIO)
	@mkdir -p $(dir $@)
	$(CC) $(ARCH_ASFLAGS) -c -o $@ $<

$(BUILD)/$U/_init: $(INIT_OBJS) $(ULIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(LD) $(LDFLAGS) -T $(USER_LD) -o $@ $(INIT_OBJS) $(ULIB)
	$(OBJDUMP) -S $@ > $(BUILD)/$U/init.asm
	$(OBJDUMP) -t $@ | sed '1,/SYMBOL TABLE/d; s/ .* / /; /^$$/d' > $(BUILD)/$U/init.sym

$(INIT_ELF_STAGE): $(BUILD)/$U/_init
	@mkdir -p $(dir $@)
	$(OBJCOPY) --strip-all $< $@

$(BUILD)/$K/init_elf_data.S: $(INIT_ELF_STAGE)
	@mkdir -p $(dir $@)
	printf '.section .rodata\n.balign 16\n.global _init_elf_start\n_init_elf_start:\n.incbin "%s"\n.global _init_elf_end\n_init_elf_end:\n' "$(INIT_ELF_STAGE)" > $@

$(BUILD)/$K/init_elf_data.o: $(BUILD)/$K/init_elf_data.S $(INIT_ELF_STAGE)
	@mkdir -p $(dir $@)
	$(CC) $(ARCH_ASFLAGS) -c -o $@ $<

$(BUILD)/$U/_forktest: $(BUILD)/$U/tests/forktest.o $(ULIB)
	# forktest has less library code linked in - needs to be small
	# in order to be able to max out the proc table.
	@mkdir -p $(dir $@)
	$(LD) $(LDFLAGS) -N -e main -Ttext 0 -o $@ $(BUILD)/$U/tests/forktest.o $(BUILD)/$U/lib/ulib.o $(BUILD)/$U/lib/usys.o
	$(OBJDUMP) -S $@ > $(BUILD)/$U/forktest.asm

$(BUILD)/$U/_bcachetest: $(BUILD)/$U/tests/bcachetest.o $(BCACHE_LIB) $(ULIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(LD) $(LDFLAGS) -T $(USER_LD) -o $@ $(BUILD)/$U/tests/bcachetest.o $(BCACHE_LIB) $(ULIB)
	$(OBJDUMP) -S $@ > $(BUILD)/$U/bcachetest.asm
	$(OBJDUMP) -t $@ | sed '1,/SYMBOL TABLE/d; s/ .* / /; /^$$/d' > $(BUILD)/$U/bcachetest.sym

$(BUILD)/$U/_vfsd: $(VFSD_OBJS) $(ULIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(LD) $(LDFLAGS) -T $(USER_LD) -o $@ $(VFSD_OBJS) $(ULIB)
	$(OBJDUMP) -S $@ > $(BUILD)/$U/vfsd.asm
	$(OBJDUMP) -t $@ | sed '1,/SYMBOL TABLE/d; s/ .* / /; /^$$/d' > $(BUILD)/$U/vfsd.sym

$(BUILD)/$U/_xv6fsd: $(BUILD)/$U/srv/xv6fsd.o $(BUILD)/$U/srv/xv6fs_log.o $(FS_SERVER_LIB) $(BCACHE_LIB) $(ULIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(LD) $(LDFLAGS) -T $(USER_LD) -o $@ $(BUILD)/$U/srv/xv6fsd.o $(BUILD)/$U/srv/xv6fs_log.o $(FS_SERVER_LIB) $(BCACHE_LIB) $(ULIB)
	$(OBJDUMP) -S $@ > $(BUILD)/$U/xv6fsd.asm
	$(OBJDUMP) -t $@ | sed '1,/SYMBOL TABLE/d; s/ .* / /; /^$$/d' > $(BUILD)/$U/xv6fsd.sym

$(BUILD)/$U/_ext2d: $(BUILD)/$U/srv/ext2d.o $(FS_SERVER_LIB) $(BCACHE_LIB) $(ULIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(LD) $(LDFLAGS) -T $(USER_LD) -o $@ $(BUILD)/$U/srv/ext2d.o $(FS_SERVER_LIB) $(BCACHE_LIB) $(ULIB)
	$(OBJDUMP) -S $@ > $(BUILD)/$U/ext2d.asm
	$(OBJDUMP) -t $@ | sed '1,/SYMBOL TABLE/d; s/ .* / /; /^$$/d' > $(BUILD)/$U/ext2d.sym

$(BUILD)/$U/_fat32d: $(BUILD)/$U/srv/fat32d.o $(FS_SERVER_LIB) $(BCACHE_LIB) $(ULIB) $(USER_LD)
	@mkdir -p $(dir $@)
	$(LD) $(LDFLAGS) -T $(USER_LD) -o $@ $(BUILD)/$U/srv/fat32d.o $(FS_SERVER_LIB) $(BCACHE_LIB) $(ULIB)
	$(OBJDUMP) -S $@ > $(BUILD)/$U/fat32d.asm
	$(OBJDUMP) -t $@ | sed '1,/SYMBOL TABLE/d; s/ .* / /; /^$$/d' > $(BUILD)/$U/fat32d.sym

$(MKFS): mkfs/mkfs.c include/fs.h include/fs_param.h $K/include/param.h
	@mkdir -p $(dir $@)
	gcc -I. -o $@ mkfs/mkfs.c

$(MKFAT32): mkfs/mkfat32.c
	@mkdir -p $(dir $@)
	gcc -Wall -Werror -O -o $@ mkfs/mkfat32.c

# Prevent deletion of intermediate files, e.g. cat.o, after first build, so
# that disk image changes after first build are persistent until clean.  More
# details:
# http://www.gnu.org/software/make/manual/html_node/Chained-Rules.html
.PRECIOUS: $(BUILD)/%.o $(BUILD)/$U/_% $(SVC_STAGE)/% $(INIT_ELF_STAGE) $(FS_STAGE)/$U/%

UPROGS=\
	$(BUILD)/$U/_cat\
	$(BUILD)/$U/_echo\
	$(BUILD)/$U/_forktest\
	$(BUILD)/$U/_grep\
	$(BUILD)/$U/_kill\
	$(BUILD)/$U/_ln\
	$(BUILD)/$U/_ls\
	$(BUILD)/$U/_mkdir\
	$(BUILD)/$U/_mount\
	$(BUILD)/$U/_umount\
	$(BUILD)/$U/_fsck\
	$(BUILD)/$U/_ps\
	$(BUILD)/$U/_umountstress\
	$(BUILD)/$U/_rm\
	$(BUILD)/$U/_sh\
	$(BUILD)/$U/_stressfs\
	$(BUILD)/$U/_hello\
	$(BUILD)/$U/_test1\
	$(BUILD)/$U/_test2\
	$(BUILD)/$U/_unlinkopen\
	$(BUILD)/$U/_bigfile\
	$(BUILD)/$U/_vfsbench\
	$(BUILD)/$U/_usertests\
	$(BUILD)/$U/_grind\
	$(BUILD)/$U/_wc\
	$(BUILD)/$U/_zombie\
	$(BUILD)/$U/_logstress\
	$(BUILD)/$U/_forphan\
	$(BUILD)/$U/_dorphan\
	$(BUILD)/$U/_ipctest\
	$(BUILD)/$U/_cowtest\
	$(BUILD)/$U/_dvmmaptest\
	$(BUILD)/$U/_pmemtest\
	$(BUILD)/$U/_constest\
	$(BUILD)/$U/_fdtest\
	$(BUILD)/$U/_bcachetest\
	$(BUILD)/$U/_envtest\
	$(BUILD)/$U/_svcrecovertest\
	$(BUILD)/$U/_vfsrecovertest\
	$(BUILD)/$U/_vfsinflighttest\
	$(BUILD)/$U/_vfsfullwritetest\
	$(BUILD)/$U/_fsioerrtest\
	$(BUILD)/$U/_fscktest

EXT2_BLOCKS := $(shell awk '/^#define[[:space:]]+EXT2SIZE/{print $$3}' include/fs_param.h)

$(EXT2IMG): hello.c include/fs_param.h
	@command -v mkfs.ext2 >/dev/null || { echo "missing mkfs.ext2 (install e2fsprogs)"; exit 1; }
	@command -v debugfs >/dev/null || { echo "missing debugfs (install e2fsprogs)"; exit 1; }
	@mkdir -p $(dir $@)
	rm -f $(EXT2IMG)
	dd if=/dev/zero of=$(EXT2IMG) bs=1024 count=$(EXT2_BLOCKS)
	mkfs.ext2 -F -q -b 1024 -I 128 -m 0 $(EXT2IMG)
	debugfs -w -R "write hello.c hello.c" $(EXT2IMG)
	debugfs -w -R "write hello.c verylongfilename.txt" $(EXT2IMG)
	dd if=/dev/zero bs=1024 count=1024 of=$(BUILD)/hostbig.bin 2>/dev/null
	debugfs -w -R "write $(BUILD)/hostbig.bin hostbig.bin" $(EXT2IMG)
	rm -f $(BUILD)/hostbig.bin

$(FAT32IMG): $(MKFAT32) include/fs_param.h
	@mkdir -p $(dir $@)
	rm -f $(FAT32IMG)
	$(MKFAT32) $(FAT32IMG)

FS_STAGE = $(BUILD)/fs_stage
# xv6fs DIRSIZ is 14; stage the new tests under 14-byte names while
# keeping the source/binary names in the build tree.
FS_UPROGS = $(patsubst $(BUILD)/$U/%,$(FS_STAGE)/$U/%,$(filter-out $(BUILD)/$U/_vfsinflighttest $(BUILD)/$U/_vfsfullwritetest,$(UPROGS))) \
	$(FS_STAGE)/$U/_vfsinflight \
	$(FS_STAGE)/$U/_vfsfullwrite

$(FS_STAGE)/$U/_%: $(BUILD)/$U/_%
	@mkdir -p $(dir $@)
	$(OBJCOPY) --strip-all $< $@

$(FS_STAGE)/$U/_vfsinflight: $(BUILD)/$U/_vfsinflighttest
	@mkdir -p $(dir $@)
	$(OBJCOPY) --strip-all $< $@

$(FS_STAGE)/$U/_vfsfullwrite: $(BUILD)/$U/_vfsfullwritetest
	@mkdir -p $(dir $@)
	$(OBJCOPY) --strip-all $< $@

$(BUILD)/tests/test1: $(FS_STAGE)/$U/_test1
	@mkdir -p $(dir $@)
	ln -sf ../fs_stage/user/_test1 $@

$(BUILD)/tests/test2: $(FS_STAGE)/$U/_test2
	@mkdir -p $(dir $@)
	ln -sf ../fs_stage/user/_test2 $@

$(BUILD)/tests/hello: $(FS_STAGE)/$U/_hello
	@mkdir -p $(dir $@)
	ln -sf ../fs_stage/user/_hello $@

$(FSIMG): $(MKFS) README hello.c tests/cmds.sh tests/hello.c $(BUILD)/tests/test1 $(BUILD)/tests/test2 $(BUILD)/tests/hello $(FS_UPROGS) $(EXT2IMG) $(FAT32IMG)
	@mkdir -p $(dir $@)
	$(MKFS) $@ README hello.c tests/cmds.sh tests/hello.c $(BUILD)/tests/test1 $(BUILD)/tests/test2 $(BUILD)/tests/hello $(FS_UPROGS)
	cat $(EXT2IMG) >> $@
	cat $(FAT32IMG) >> $@

-include $(BUILD)/kernel/*/*.d $(BUILD)/kernel/arch/*/*.d $(BUILD)/user/*/*.d $(BUILD)/kernel/*.d

clean:
	rm -rf $(BUILD)
	rm -f *.tex *.dvi *.idx *.aux *.log *.ind *.ilg \
	*/*.o */*/*.o */*/*/*.o */*.d */*/*.d */*/*/*.d \
	*/*.asm */*/*.asm */*/*/*.asm */*.sym */*/*.sym */*/*/*.sym \
	$K/kernel fs.img ext2.img fat32.img .arch-* .gdbinit \
	mkfs/mkfs mkfs/mkfat32 \
	tests/test1 tests/test2 tests/hello \
	$U/lib/usys.S $U/usys.S $U/_*

clean-all: clean
	rm -rf ../build

# try to generate a unique GDB port
GDBPORT = $(shell expr `id -u` % 5000 + 25000)
# QEMU's gdb stub command line changed in 0.11
QEMUGDB = $(shell if $(QEMU) -help | grep -q '^-gdb'; \
	then echo "-gdb tcp::$(GDBPORT)"; \
	else echo "-s -p $(GDBPORT)"; fi)
ifndef CPUS
CPUS := 3
endif

ifeq ($(ARCH),loongarch)
QEMUOPTS = -machine virt -kernel $(KERNEL_OUT) -m 1G -smp $(CPUS) -nographic -no-reboot -net none
QEMUOPTS += -drive file=$(FSIMG),if=none,format=raw,id=x0
QEMUOPTS += -device virtio-blk-pci,drive=x0,disable-legacy=on,vectors=0
else
QEMUOPTS = -machine virt -bios none -kernel $(KERNEL_OUT) -m 128M -smp $(CPUS) -nographic
QEMUOPTS += -global virtio-mmio.force-legacy=false
QEMUOPTS += -drive file=$(FSIMG),if=none,format=raw,id=x0
QEMUOPTS += -device virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0
endif

qemu: check-qemu-version $(KERNEL_OUT) $(FSIMG)
	$(QEMU) $(QEMUOPTS)

qemu-prebuilt:
	@test -f "$(KERNEL_OUT)" || { echo "ERROR: missing prebuilt kernel $(KERNEL_OUT)" >&2; exit 1; }
	@test -f "$(FSIMG)" || { echo "ERROR: missing disk image $(FSIMG)" >&2; exit 1; }
	$(QEMU) $(QEMUOPTS)

.gdbinit: .gdbinit.tmpl-riscv
	sed "s/:1234/:$(GDBPORT)/" < $^ > $@

qemu-gdb: $(KERNEL_OUT) .gdbinit $(FSIMG)
	@echo "*** Now run 'gdb' in another window." 1>&2
	$(QEMU) $(QEMUOPTS) -S $(QEMUGDB)

print-gdbport:
	@echo $(GDBPORT)

QEMU_VERSION := $(shell $(QEMU) --version | head -n 1 | sed -E 's/^QEMU emulator version ([0-9]+\.[0-9]+).*/\1/')
check-qemu-version:
	@python3 -c 'import sys; cur=tuple(int(x) for x in sys.argv[1].split(".")); req=tuple(int(x) for x in sys.argv[2].split(".")); sys.exit(0 if cur >= req else 1)' "$(QEMU_VERSION)" "$(MIN_QEMU_VERSION)" || { \
		echo "ERROR: Need qemu version >= $(MIN_QEMU_VERSION) (got $(QEMU_VERSION))"; \
		exit 1; \
	}
