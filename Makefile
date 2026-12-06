# WarehouseOS - Makefile
# Memakai cross-compiler i686-elf-gcc bila tersedia; jika tidak, gcc host dengan -m32.

PREFIX := $(shell command -v i686-elf-gcc >/dev/null 2>&1 && echo i686-elf-)
CC := $(PREFIX)gcc
LD := $(PREFIX)ld
ifeq ($(PREFIX),)
  ARCH   := -m32
  LDARCH := -m elf_i386
endif

CFLAGS  := $(ARCH) -std=gnu11 -march=i686 -mno-sse -mno-mmx -ffreestanding -O2 -Wall -Wextra \
           -fno-pic -fno-pie -fno-stack-protector -fno-tree-loop-distribute-patterns \
           -fno-asynchronous-unwind-tables -Ikernel
ASFLAGS := $(ARCH) -ffreestanding
LDFLAGS := $(LDARCH) -T linker.ld -nostdlib -z noexecstack

SRCS_C := $(wildcard kernel/*.c)
OBJS   := build/boot.o build/isr.o $(patsubst kernel/%.c,build/%.o,$(SRCS_C))

QEMU      ?= qemu-system-i386
QEMU_DISK := -drive file=disk.img,format=raw,if=ide,index=0
QEMU_BASE := -m 64M $(QEMU_DISK) -serial stdio

.PHONY: all iso disk run run-kernel run-nographic clean

all: build/kernel.elf

build:
	mkdir -p build

build/boot.o: boot/boot.S | build
	$(CC) $(ASFLAGS) -c $< -o $@
build/isr.o: boot/isr.S | build
	$(CC) $(ASFLAGS) -c $< -o $@
build/%.o: kernel/%.c kernel/kernel.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/kernel.elf: $(OBJS) linker.ld
	$(LD) $(LDFLAGS) -o $@ $(OBJS)
	@grub-file --is-x86-multiboot $@ 2>/dev/null && echo "Multiboot OK" || true

disk:
	@test -f disk.img || dd if=/dev/zero of=disk.img bs=1M count=4 status=none
	@echo "disk.img siap (4 MiB)"

iso: build/kernel.elf
	mkdir -p iso/boot/grub
	cp build/kernel.elf iso/boot/kernel.elf
	grub-mkrescue -o warehouseos.iso iso 2>/dev/null
	@echo "warehouseos.iso dibuat"

# boot lewat GRUB (ISO)
run: iso disk
	$(QEMU) -cdrom warehouseos.iso -boot d $(QEMU_BASE)

# boot cepat tanpa ISO (loader Multiboot milik QEMU)
run-kernel: build/kernel.elf disk
	$(QEMU) -kernel build/kernel.elf $(QEMU_BASE)

# tanpa jendela grafis: seluruh I/O lewat terminal (keluar: Ctrl-A lalu X)
run-nographic: build/kernel.elf disk
	$(QEMU) -kernel build/kernel.elf -m 64M $(QEMU_DISK) -nographic

clean:
	rm -rf build warehouseos.iso iso/boot/kernel.elf
