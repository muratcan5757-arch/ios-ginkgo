#!/bin/bash
# Build the ginkgo shim and wrap it in a boot.img v0 that mirrors the stock header.
set -euo pipefail
cd "$(dirname "$0")"
CC=aarch64-linux-gnu-gcc
OBJCOPY=aarch64-linux-gnu-objcopy
CFLAGS="-O2 -ffreestanding -nostdlib -fno-pic -mgeneral-regs-only -mstrict-align -fno-stack-protector -Wall -Wextra ${SHIM_CFLAGS:-}"
mkdir -p out
# GPU firmware (Qualcomm, from the stock vendor image; never committed) as C arrays.
FW=${GPU_FW_DIR:-$HOME/ginkgo-ios/gpu-fw}
GPUCP_SRC=
if [ -f "$FW/a630_sqe.fw" ] && [ -f "$FW/a610_zap.elf" ] && [ -f "$FW/a610_zap.mdt" ]; then
	(cd "$FW" && xxd -i a630_sqe.fw && xxd -i a610_zap.elf && xxd -i a610_zap.mdt) |
		sed 's/^unsigned char/static const unsigned char/; s/^unsigned int/static const unsigned int/' > out/gpufw.h
	GPUCP_SRC=gpucp.c
fi
for f in start.S shim.c console.c mmu.c fdt.c loader.c spitest.c mdptest.c gputest.c rpmtest.c $GPUCP_SRC; do
	$CC $CFLAGS -c $f -o out/${f%.*}.o
done
# The image runs wherever ABL puts it with no relocation pass: only the
# header's image_size (start.o, linked at 0) may be an absolute address.
abs=$(aarch64-linux-gnu-readelf -r out/shim.o out/console.o out/mmu.o out/fdt.o out/loader.o out/spitest.o out/mdptest.o out/gputest.o out/rpmtest.o ${GPUCP_SRC:+out/gpucp.o} | grep -c ABS64 || true)
[ "$abs" = 0 ] || { echo "error: $abs absolute relocations in C objects" >&2; exit 1; }
$CC $CFLAGS -static -T shim.ld -Wl,--build-id=none -Wl,--no-warn-rwx-segments -Wl,-N \
	out/start.o out/shim.o out/console.o out/mmu.o out/fdt.o out/loader.o out/spitest.o out/mdptest.o out/gputest.o out/rpmtest.o ${GPUCP_SRC:+out/gpucp.o} -o out/shim.elf
$OBJCOPY -O binary out/shim.elf out/Image
# ABL copies the file; pad to image_size so .bss/stacks exist as zeroed bytes.
size=$(aarch64-linux-gnu-nm out/shim.elf | awk '$3=="_end"{print strtonum("0x"$1)}')
truncate -s "$size" out/Image
# Ramdisk: an xnu payload (tools/mkpayload.py) if given as $1, else an empty
# newc cpio (ABL dislikes a zero-size ramdisk on some builds) -> diagnostics.
if [ -n "${1:-}" ]; then
	cp "$1" out/ramdisk.bin
else
	(cd out && rm -rf rd && mkdir rd && cd rd && find . | cpio -o -H newc --quiet | gzip -9 > ../ramdisk.bin)
fi
# ginkgo ABL: boot header v0, DTB appended to a gzip kernel (like stock).
STOCK_DTB=../boot_unpacked/stock.dtb
gzip -9 -n -c out/Image > out/Image.gz
cat out/Image.gz "$STOCK_DTB" > out/Image.gz-dtb
mkbootimg --header_version 0 --kernel out/Image.gz-dtb --ramdisk out/ramdisk.bin \
	--base 0 --kernel_offset 0x8000 --ramdisk_offset 0x1000000 --tags_offset 0x100 \
	--pagesize 4096 --os_version 16.0.0 --os_patch_level 2025-06 \
	--cmdline "console=null" -o out/shim-boot.img
# Host render of the console layout.
gcc -O1 -Wall -o out/host_test console.c host_test.c && ./out/host_test
ls -l out/Image out/shim-boot.img
