#!/bin/bash
# Build the EOS iOS 16.7.16 (20H392, iPhone X D22AP) root filesystem image:
# a single case-sensitive, journaled 4 KiB-block HFS+ volume holding the OS
# root plus SystemOS & AppOS cryptexes, ready for Redmi 10 / 2022 (eos, MT6768)
# 64 GB eMMC userdata partition (rd=emmcroot0).
#
# Usage:
#   sudo bash tools/mkiosroot-eos.sh [--force] OS.dmg SYSTEMOS.dmg APPOS.dmg OUT.img [SIZE]
#
# Options:
#   -f, --force   Clean up any stale mounts under ~/ios-eos/work/rootfs/mnt/run.*
#                 and overwrite existing OUT.img / OUT.simg / OUT.simg.sha256.
#
# Defaults:
#   SIZE = 16G
#   Produces OUT.img, OUT.simg (Android sparse image), and OUT.simg.sha256.
#   All temporary mountpoints and scratch state stay on NVMe under
#   ~/ios-eos/work/rootfs/mnt (never /tmp tmpfs).

set -euo pipefail

export PATH="/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin:$PATH"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

force=0
if [[ "${1:-}" == "--force" || "${1:-}" == "-f" ]]; then
	force=1
	shift
fi

if [[ $# -lt 4 || $# -gt 5 ]]; then
	sed -n '2,18p' "$0" >&2
	exit 2
fi

if [[ $EUID -ne 0 ]]; then
	echo "error: must run as root (e.g. sudo bash $0 $*)" >&2
	exit 1
fi

for cmd in apfs-fuse mkfs.hfsplus fsck.hfsplus img2simg cp losetup python3 sha256sum mountpoint df getent; do
	command -v "$cmd" >/dev/null 2>&1 || {
		echo "error: missing required tool '$cmd' in PATH" >&2
		exit 1
	}
done

os="$(realpath "$1")"
sysos="$(realpath "$2")"
appos="$(realpath "$3")"
out="$(realpath -m "$4")"
size="${5:-16G}"

if [[ "$out" == *.img ]]; then
	simg="${out%.img}.simg"
else
	simg="${out}.simg"
fi
sha_file="${simg}.sha256"

for dmg in "$os" "$sysos" "$appos"; do
	[[ -f "$dmg" ]] || { echo "error: input DMG not found: $dmg" >&2; exit 1; }
done

# Resolve invoking non-root user's home so work/mount dirs live on NVMe, never /tmp or /root.
INVOKING_USER="${SUDO_USER:-$(id -un)}"
INVOKING_HOME="$(getent passwd "$INVOKING_USER" | cut -d: -f6)"
if [[ -z "$INVOKING_HOME" || ! -d "$INVOKING_HOME" ]]; then
	echo "error: could not resolve home directory for user '$INVOKING_USER'" >&2
	exit 1
fi

MNT_BASE="${EOS_MNT_BASE:-$INVOKING_HOME/ios-eos/work/rootfs/mnt}"
OUT_DIR="$(dirname "$out")"
mkdir -p "$MNT_BASE" "$OUT_DIR"

unmount_retry() {
	local m="$1"
	if ! mountpoint -q "$m"; then
		return 0
	fi
	for _ in 1 2 3 4 5; do
		umount "$m" 2>/dev/null && return 0
		sleep 1
	done
	return 1
}

if [[ $force -eq 1 ]]; then
	sync
	shopt -s nullglob
	for stale in "$MNT_BASE"/run.*; do
		[[ -d "$stale" ]] || continue
		echo "[--force] Cleaning stale mount directory $stale..."
		stale_busy=0
		for sub in root appos sysos os; do
			if ! unmount_retry "$stale/$sub"; then
				echo "error: could not unmount busy $stale/$sub; aborting" >&2
				stale_busy=1
			fi
		done
		[[ $stale_busy -eq 0 ]] || exit 1
		rm -f "$stale"/*.dmg
		rmdir "$stale"/* "$stale" 2>/dev/null || true
	done
	shopt -u nullglob

	if [[ -f "$out" ]]; then
		while IFS=: read -r loopdev _; do
			[[ -n "$loopdev" ]] || continue
			umount "$loopdev" 2>/dev/null || true
			losetup -d "$loopdev" 2>/dev/null || true
		done < <(losetup -j "$out" || true)
	fi

	rm -f "$out" "$simg" "$sha_file"
fi

for target in "$out" "$simg"; do
	[[ ! -e "$target" ]] || {
		echo "error: refusing to overwrite existing $target (pass --force to replace)" >&2
		exit 1
	}
done

# Strictly forbid tmpfs (/tmp) for both mount scratch and output images.
for check_dir in "$MNT_BASE" "$OUT_DIR"; do
	fstype="$(df -PT "$check_dir" | awk 'NR==2 {print $2}')"
	if [[ "$fstype" == "tmpfs" ]]; then
		echo "error: $check_dir is on tmpfs ($fstype); refusing to use RAM-backed /tmp" >&2
		exit 1
	fi
done

avail_kib="$(df -Pk "$OUT_DIR" | awk 'NR==2 {print $4}')"
if (( avail_kib < 30 * 1024 * 1024 )); then
	echo "error: less than 30 GiB free in $OUT_DIR ($((avail_kib / 1024 / 1024)) GiB available)" >&2
	exit 1
fi

export TMPDIR="$MNT_BASE"
work="$MNT_BASE/run.$$"
mkdir -p "$work"

if [[ -n "${SUDO_UID:-}" && -n "${SUDO_GID:-}" ]]; then
	chown "${SUDO_UID}:${SUDO_GID}" "$MNT_BASE" "$OUT_DIR" || true
fi

mounts=()
cleanup() {
	set +e
	# Ignore SIGPIPE so cleanup finishes unmounting even if a downstream `| tee` exited on Ctrl+C.
	trap '' INT TERM PIPE
	sync
	local busy=0
	for m in "${mounts[@]}"; do
		if ! unmount_retry "$m"; then
			echo "warning: still mounted: $m (left in place)" >&2
			busy=1
		fi
	done
	# Never recurse into a directory that is still mounted.
	if [[ $busy -eq 0 && -d "$work" ]]; then
		rm -f "$work"/*.dmg
		rmdir "$work"/* "$work" 2>/dev/null || true
	fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

# apfs-fuse splits -o options on ',' (e.g. iPhone10,3 filenames) and only parses
# UDIF headers (used by OS.dmg) when the filename ends in .dmg: create clean symlinks.
apfs_mount() {
	local src="$1" tag="$2"
	ln -s "$src" "$work/$tag.dmg"
	mkdir -p "$work/$tag"
	apfs-fuse "$work/$tag.dmg" "$work/$tag"
	mounts=("$work/$tag" "${mounts[@]}")
}

echo "[1/7] Mounting iOS 16.7.16 APFS images via apfs-fuse (work=$work)..."
apfs_mount "$os" os
apfs_mount "$sysos" sysos
apfs_mount "$appos" appos

[[ -x "$work/os/root/sbin/launchd" ]] || {
	echo "error: $os does not contain /root/sbin/launchd (wrong DMG order?)" >&2
	exit 1
}
[[ -d "$work/sysos/root/System/Library/Caches/com.apple.dyld" ]] || {
	echo "error: $sysos does not contain dyld shared cache (wrong SystemOS DMG?)" >&2
	exit 1
}

echo "[2/7] Creating $size HFS+ image ($out, case-sensitive, journaled, 4 KiB blocks)..."
truncate -s "$size" "$out"
mkfs.hfsplus -s -J -b 4096 -v iOSRoot "$out"
mkdir -p "$work/root"
mount -t hfsplus -o loop,force "$out" "$work/root"
# Prepend HFS+ root so cleanup() always unmounts it before the FUSE sources.
mounts=("$work/root" "${mounts[@]}")

# Use GNU `cp -dR --preserve=mode,ownership,timestamps,links` instead of `rsync -aH`:
# - On modern Debian (rsync 3.5+ / glibc fchmodat2), `rsync -a` calls lchmod() on
#   APFS symlinks (mode 0755 != 0777), failing with EOPNOTSUPP (95) and exit code 23.
# - Unlike `cp -a` (--preserve=all), omitting `xattr` avoids copying apfs-fuse's raw
#   `com.apple.decmpfs` / `com.apple.ResourceFork` xattrs onto already-decompressed files.
# - Any real I/O, FUSE, or ENOSPC error immediately exits non-zero under `set -e`.
copy_tree() {
	local src="$1" dst="$2"
	echo "  cp -dR ${src#"$work/"} -> ${dst#"$work/root"}/"
	mkdir -p "$dst"
	cp -dR --preserve=mode,ownership,timestamps,links "$src/." "$dst/"
}

echo "[3/7] Populating OS root and SystemOS / AppOS cryptexes..."
copy_tree "$work/os/root" "$work/root"
copy_tree "$work/sysos/root" "$work/root/private/preboot/Cryptexes/OS"
copy_tree "$work/appos/root" "$work/root/private/preboot/Cryptexes/App"

# Post-copy integrity verification (ensures files, symlinks, and dyld cache landed intact).
[[ -x "$work/root/sbin/launchd" && -L "$work/root/etc" && -L "$work/root/var" ]] || {
	echo "error: OS root copy incomplete (/sbin/launchd or top-level symlinks missing)" >&2
	exit 1
}
[[ -f "$work/root/private/preboot/Cryptexes/OS/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64" ]] || {
	echo "error: SystemOS dyld_shared_cache_arm64 missing after copy" >&2
	exit 1
}

echo "[4/7] Hard-linking dyld_shared_cache and cryptex runtime files for ignition_level=1..."
dsc="private/preboot/Cryptexes/OS/System/Library/Caches/com.apple.dyld"
mkdir -p "$work/root/System/Library/Caches/com.apple.dyld"
for f in "$work/root/$dsc"/*; do
	ln "$f" "$work/root/System/Library/Caches/com.apple.dyld/${f##*/}"
done

for c in OS App; do
	(cd "$work/root/private/preboot/Cryptexes/$c" && \
		find . ! -type d ! -path './System/Library/Caches/com.apple.dyld/*') |
	while IFS= read -r f; do
		f="${f#./}"
		if [[ ! -e "$work/root/$f" && ! -L "$work/root/$f" ]]; then
			mkdir -p "$work/root/$(dirname "$f")"
			src="$work/root/private/preboot/Cryptexes/$c/$f"
			# Linux hfsplus cannot hard-link symlinks: copy symlinks verbatim.
			if [[ -L "$src" ]]; then
				cp -P "$src" "$work/root/$f"
			else
				ln "$src" "$work/root/$f"
			fi
			echo "  linked $c:/$f"
		fi
	done
done

# Seed _logd (uid/gid 272) directories + .migrated markers and synthetic system keybag.
db="$work/root/private/var/db"
install -d -o 272 -g 272 -m 0751 "$db/diagnostics"
install -d -o 272 -g 272 -m 0755 "$db/uuidtext" "$db/diagnostics/timesync"
for d in diagnostics uuidtext diagnostics/timesync; do
	install -o 272 -g 272 -m 0644 /dev/null "$db/$d/.migrated"
done

install -d -m 0700 -o 0 -g 0 "$work/root/private/var/keybags"
printf '%s\n' \
	'<?xml version="1.0" encoding="UTF-8"?>' \
	'<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">' \
	'<plist version="1.0"><dict><key>KeyBagKeys</key><data>U1dFRVQ=</data></dict></plist>' |
	install -m 0600 -o 0 -g 0 /dev/stdin "$work/root/private/var/keybags/systembag.kb"

echo "[5/7] Applying userland tweaks (tools/sweet-root-tweaks.py)..."
python3 "$SCRIPT_DIR/sweet-root-tweaks.py" "$work/root"

df -h "$work/root"
sync
umount "$work/root"

echo "[6/7] Normalizing and verifying HFS+ catalog (fsck.hfsplus)..."
fsck.hfsplus -f -y "$out" | grep -v 'Illegal name' || true
fsck.hfsplus -f -n "$out"

echo "[7/7] Converting to Android sparse image ($simg) and computing SHA-256..."
img2simg "$out" "$simg"
(
	cd "$OUT_DIR"
	sha256sum "$(basename "$out")" "$(basename "$simg")" > "$sha_file"
)

if [[ -n "${SUDO_UID:-}" && -n "${SUDO_GID:-}" ]]; then
	chown "${SUDO_UID}:${SUDO_GID}" "$out" "$simg" "$sha_file"
fi

echo "=== EOS iOS 16.7.16 Rootfs Build Complete ==="
ls -lh "$out" "$simg" "$sha_file"
cat "$sha_file"
