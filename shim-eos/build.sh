#!/bin/bash
# Build the bare-metal shim + XNU 4K loader for Redmi 10 / 2022 (eos, MT6768).
#
# Usage:
#   ./build.sh                                -> builds diagnostic-only eos-diag-boot.img
#   ./build.sh PAYLOAD.bin [OUT.img]          -> embeds PAYLOAD.bin after _end and builds
#                                                eos-xnu-boot.img (default OUT.img)
#   ./build.sh --emmc [KERNEL [ADT [OUTDIR]]] -> builds both eMMC iOS 16 boot images
#                                                (no md0 RAMDisk):
#                                                  - eos-xnu-emmc-ro-boot.img (strict read-only)
#                                                  - eos-xnu-emmc-rw-boot.img (read-write SpringBoard)
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
cd "$SCRIPT_DIR"

# Repo tools directory (supports running from either repo/shim-eos or work/eos-shim)
if [ -f "$SCRIPT_DIR/../tools/mkpayload.py" ]; then
	TOOLS_DIR="$(cd "$SCRIPT_DIR/../tools" && pwd)"
else
	TOOLS_DIR="$HOME/ios-eos/repo/tools"
fi

CC=aarch64-linux-gnu-gcc
OBJCOPY=aarch64-linux-gnu-objcopy
READELF=aarch64-linux-gnu-readelf
NM=aarch64-linux-gnu-nm
CFLAGS="-O2 -ffreestanding -nostdlib -fno-pic -mgeneral-regs-only -mstrict-align -fno-stack-protector -Wall -Wextra"
DTB="${DTB:-$HOME/ios-eos/dtb/unpacked/dtb}"

compile_shim() {
	mkdir -p out
	for f in start.S shim.c console.c fdt.c loader.c; do
		$CC $CFLAGS -c "$f" -o "out/${f%.*}.o"
	done

	# Position-independent bare-metal check: zero ABS64 relocations in all C objects
	local abs
	abs=$($READELF -r out/shim.o out/console.o out/fdt.o out/loader.o | grep -c ABS64 || true)
	if [ "$abs" != "0" ]; then
		echo "error: $abs absolute relocations found in C objects" >&2
		exit 1
	fi

	$CC $CFLAGS -static -T shim.ld -Wl,--build-id=none -Wl,--no-warn-rwx-segments -Wl,-N \
		out/start.o out/shim.o out/console.o out/fdt.o out/loader.o -o out/shim.elf

	echo "=== ELF Relocations Check (shim.o, console.o, fdt.o, loader.o, shim.elf) ==="
	$READELF -r out/shim.o out/console.o out/fdt.o out/loader.o out/shim.elf | \
		grep -E "Relocation section|ABS64|There are no relocations" || true

	# Minimal non-empty gzipped cpio ramdisk (some LK builds reject 0-byte ramdisk)
	(cd out && rm -rf rd && mkdir rd && cd rd && find . | cpio -o -H newc --quiet | gzip -9 > ../ramdisk.bin)
}

pack_boot_img() {
	local payload="$1"
	local out_img="$2"
	local size aligned_end

	$OBJCOPY -O binary out/shim.elf out/Image
	size=$((16#$($NM out/shim.elf | awk '$3=="_end"{print $1}')))
	truncate -s "$size" out/Image

	if [ -n "$payload" ]; then
		# Append SWEETXNU payload at the first 4096-byte boundary after _end and
		# update the ARM64 Linux Image header's image_size field (offset 16, u64 LE).
		aligned_end=$(( (size + 0xfff) & ~0xfff ))
		truncate -s "$aligned_end" out/Image
		cat "$payload" >> out/Image
		python3 -c 'import os,struct,sys; f=open(sys.argv[1],"r+b"); f.seek(16); f.write(struct.pack("<Q", os.path.getsize(sys.argv[1])))' out/Image
	fi

	# MediaTek MT6768 lk.img (boot_linux_fdt @ 0x4c42374c) unconditionally runs
	# decompress_kernel() (gzip magic 1f 8b 08) for 64-bit kernels (bootopt=64S3,...)
	# and panics ("decompress kernel image fail!!!") on uncompressed ARM64 Image.
	# Keep raw out/Image for QEMU -device loader tests and pass Image.gz to mkbootimg.
	gzip -n -9 -c out/Image > out/Image.gz

	# Official V14.0.8.0.TKUEUXM boot.img v2 layout
	mkbootimg \
		--header_version 2 \
		--os_version 12.0.0 \
		--os_patch_level 2023-12 \
		--kernel out/Image.gz \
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
		-o "$out_img"

	# Append 64 MiB sparse AVB0 (SHA256_RSA2048) + AVBf hash footer so unlocked
	# A/B slot boot (boot_a / boot_b) passes libavb metadata validation without
	# requiring vbmeta modification.
	python3 "$TOOLS_DIR/avb_sign_boot.py" "$out_img"

	ls -lh out/shim.elf out/Image out/Image.gz "$out_img"
}

if [ "${1:-}" = "--emmc" ]; then
	KERNEL="${2:-$HOME/ios-eos/work/eos-kernel/kernel.development.sweet}"
	ADT="${3:-$HOME/ios-eos/work/eos-shim/eos.adt}"
	OUTDIR="${4:-$HOME/ios-eos/work/eos-shim}"

	[ -f "$KERNEL" ] || { echo "error: kernel not found: $KERNEL" >&2; exit 1; }
	mkdir -p "$OUTDIR"

	if [ ! -f "$ADT" ]; then
		python3 "$TOOLS_DIR/mkadt.py" "$ADT" --target eos
	fi

	# Verify /product (d22ap.adt) is present in ADT so MobileGestalt identifies iPhone X
	if ! python3 "$TOOLS_DIR/adt.py" dump "$ADT" | grep -q "product-name = 'iPhone X'"; then
		echo "error: $ADT is missing /product ('iPhone X'); unwrap d22ap.adt and regenerate eos.adt first" >&2
		exit 1
	fi

	compile_shim

	CMDLINE_COMMON="debug=0xc serial=3 cpus=1 keepsyms=1 -noprogress rd=emmcroot0 sweetlog=0 unentitled_ios_sim_launch=1 ignition_level=1 wdt_test=no_user_checkin launchd_unsecure_cache=1 wdt=-1"
	CMDLINE_RO="$CMDLINE_COMMON -enable_kprintf_spam"
	CMDLINE_RW="$CMDLINE_COMMON emmcrw=1 rootrw=1 sweetfb_noconsole=1 sweetfb_hz=30"

	echo "=== Packing payload-eos-emmc-ro.bin (strict read-only eMMC rootfs) ==="
	python3 "$TOOLS_DIR/mkpayload.py" "$KERNEL" "$ADT" "$OUTDIR/payload-eos-emmc-ro.bin" \
		--cmdline "$CMDLINE_RO"
	pack_boot_img "$OUTDIR/payload-eos-emmc-ro.bin" "$OUTDIR/eos-xnu-emmc-ro-boot.img"

	echo "=== Packing payload-eos-emmc-rw.bin (read-write eMMC rootfs for SpringBoard) ==="
	python3 "$TOOLS_DIR/mkpayload.py" "$KERNEL" "$ADT" "$OUTDIR/payload-eos-emmc-rw.bin" \
		--cmdline "$CMDLINE_RW"
	pack_boot_img "$OUTDIR/payload-eos-emmc-rw.bin" "$OUTDIR/eos-xnu-emmc-rw-boot.img"
	exit 0
fi

PAYLOAD="${1:-}"
if [ -n "$PAYLOAD" ]; then
	OUT_IMG="${2:-eos-xnu-boot.img}"
else
	OUT_IMG="${2:-eos-diag-boot.img}"
fi

compile_shim
pack_boot_img "$PAYLOAD" "$OUT_IMG"
