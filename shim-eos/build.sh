#!/bin/bash
# Build the bare-metal shim + XNU 4K loader for Redmi 10 / 2022 (eos, MT6768).
#
# Usage:
#   ./build.sh                         -> builds diagnostic-only eos-diag-boot.img
#   ./build.sh PAYLOAD.bin [OUT.img]   -> embeds PAYLOAD.bin after _end and builds
#                                         eos-xnu-boot.img (default OUT.img)
set -euo pipefail
cd "$(dirname "$0")"

PAYLOAD="${1:-}"
if [ -n "$PAYLOAD" ]; then
	OUT_IMG="${2:-eos-xnu-boot.img}"
else
	OUT_IMG="${2:-eos-diag-boot.img}"
fi

CC=aarch64-linux-gnu-gcc
OBJCOPY=aarch64-linux-gnu-objcopy
READELF=aarch64-linux-gnu-readelf
NM=aarch64-linux-gnu-nm
CFLAGS="-O2 -ffreestanding -nostdlib -fno-pic -mgeneral-regs-only -mstrict-align -fno-stack-protector -Wall -Wextra"

mkdir -p out
for f in start.S shim.c console.c fdt.c loader.c; do
	$CC $CFLAGS -c "$f" -o "out/${f%.*}.o"
done

# Position-independent bare-metal check: zero ABS64 relocations in all C objects
abs=$($READELF -r out/shim.o out/console.o out/fdt.o out/loader.o | grep -c ABS64 || true)
if [ "$abs" != "0" ]; then
	echo "error: $abs absolute relocations found in C objects" >&2
	exit 1
fi

$CC $CFLAGS -static -T shim.ld -Wl,--build-id=none -Wl,--no-warn-rwx-segments -Wl,-N \
	out/start.o out/shim.o out/console.o out/fdt.o out/loader.o -o out/shim.elf

echo "=== ELF Relocations Check (shim.o, console.o, fdt.o, loader.o, shim.elf) ==="
$READELF -r out/shim.o out/console.o out/fdt.o out/loader.o out/shim.elf | grep -E "Relocation section|ABS64|There are no relocations" || true

$OBJCOPY -O binary out/shim.elf out/Image
size=$((16#$($NM out/shim.elf | awk '$3=="_end"{print $1}')))
truncate -s "$size" out/Image

if [ -n "$PAYLOAD" ]; then
	# Append SWEETXNU payload at the first 4096-byte boundary after _end and
	# update the ARM64 Linux Image header's image_size field (offset 16, u64 LE).
	aligned_end=$(( (size + 0xfff) & ~0xfff ))
	truncate -s "$aligned_end" out/Image
	cat "$PAYLOAD" >> out/Image
	python3 -c 'import os,struct,sys; f=open(sys.argv[1],"r+b"); f.seek(16); f.write(struct.pack("<Q", os.path.getsize(sys.argv[1])))' out/Image
fi

# Minimal non-empty gzipped cpio ramdisk (some LK builds reject 0-byte ramdisk)
(cd out && rm -rf rd && mkdir rd && cd rd && find . | cpio -o -H newc --quiet | gzip -9 > ../ramdisk.bin)

# Official V14.0.8.0.TKUEUXM boot.img v2 layout
DTB="${DTB:-$HOME/ios-eos/dtb/unpacked/dtb}"
mkbootimg \
	--header_version 2 \
	--os_version 12.0.0 \
	--os_patch_level 2023-12 \
	--kernel out/Image \
	--ramdisk out/ramdisk.bin \
	--dtb "$DTB" \
	--pagesize 2048 \
	--base 0x00000000 \
	--kernel_offset 0x40080000 \
	--ramdisk_offset 0x47c80000 \
	--second_offset 0x00000000 \
	--tags_offset 0x4bc80000 \
	--dtb_offset 0x4bc80000 \
	--cmdline "bootopt=64S3,32N2,64N2 buildvariant=user" \
	-o "$OUT_IMG"

ls -lh out/shim.elf out/Image "$OUT_IMG"
