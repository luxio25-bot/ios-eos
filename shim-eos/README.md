# `shim-eos` — Bare-Metal Diagnostic Shim & XNU 4K Loader (Redmi 10 / 2022, MT6768)

Position-independent ARM64 bare-metal bootloader (`MMU off`, `EL1`, zero `ABS64` C relocations) designed for MediaTek Little Kernel (`lk.img`) on Xiaomi Redmi 10 / Redmi 10 2022 (`eos` / `selene`, MediaTek Helio G88 `MT6768` / `MT6769H`), booted strictly in RAM via `fastboot boot` (zero flash to `boot_a`/`boot_b`).

## Targets

`build.sh` wraps `out/Image` into an Android `boot.img` header v2 matching official Xiaomi firmware `V14.0.8.0.TKUEUXM` (`pagesize=2048`, `kernel_offset=0x40080000`, `ramdisk_offset=0x47c80000`, `dtb_offset=0x4bc80000`, `os_version=12.0.0`, `os_patch_level=2023-12`):

1. **`eos-diag-boot.img` (Read-only hardware & memory map diagnostic)**
   ```bash
   ./build.sh
   ```
   - Scans the live FDT passed in `x0` by MediaTek Little Kernel.
   - Disables the MediaTek hardware watchdog (`mtk_wdt_disable()`, `WDT_MODE` key `0x22000000`) strictly when `compatible = "mediatek,toprgu"` is present in the live FDT (safely skipped on QEMU `virt`).
   - Locates the active splash framebuffer dynamically from `/chosen/atag,videolfb-fb_base_{l,h}` and `atag,videolfb-vramSize` (fallback `0x7e605000`).
   - Displays `CurrentEL`, `MIDR_EL1`, `MPIDR_EL1`, `CNTFRQ_EL0`, `ID_AA64MMFR0_EL1` (`TGran16` / `TGran4`), `/memory` banks, all `/reserved-memory` (`mblock-*`) regions, and the largest 2 MiB-aligned contiguous free RAM window.
   - Parks cleanly in `wfi` without modifying system state.

2. **`eos-xnu-boot.img` (RAMDisk `md0` + read-only eMMC GPT probe)**
   ```bash
   python3 ../tools/mkadt.py eos.adt --target eos
   python3 ../tools/mkpayload.py /path/to/kernel.development.sweet eos.adt payload-eos.bin \
     --ramdisk /path/to/sweet-init.macho \
     --cmdline "debug=0xc serial=3 cpus=1 keepsyms=1 -enable_kprintf_spam -noprogress rd=md0 emmcprobe=1"
   ./build.sh payload-eos.bin eos-xnu-boot.img
   ```
   - Boots the embedded Mach-O `md0` RAMDisk while probing `msdc0` (`0x11230000`) MBR/GPT in strict read-only PIO mode (`emmcprobe=1`).

3. **`eos-xnu-emmc-ro-boot.img` & `eos-xnu-emmc-rw-boot.img` (Full iOS 16.7.16 eMMC `userdata` rootfs)**
   ```bash
   ./build.sh --emmc
   ```
   Requires `eos.adt` built with `research/ipsw-x/d22ap.adt` (`/product` = `'iPhone X'`) and packs two images without any `md0` RAMDisk:
   - **`eos-xnu-emmc-ro-boot.img`** (`rd=emmcroot0 sweetlog=0`, no `emmcrw=1`, no `rootrw=1`): strict read-only first-boot validator for HFS+ root mount, `launchd`, and `dyld_shared_cache` mapping from eMMC `userdata`.
   - **`eos-xnu-emmc-rw-boot.img`** (`rd=emmcroot0 emmcrw=1 rootrw=1 sweetlog=0 sweetfb_noconsole=1 sweetfb_hz=30`): read-write iOS 16 SpringBoard boot once `emmc-ro` is verified (guarded in `eos_msdc.c` by LBA partition bounds + primary/backup GPT write protection).

## Safety & Loader Guarantees

- **Payload concatenation**: appends `SWEETXNU` at the first 4 KiB boundary after `_end` inside `out/Image` and updates the ARM64 `Image` header `image_size` field (with fallback to `/chosen/linux,initrd-*`).
- **EMI MPU / `mblock-*` memory guard**: verifies before copying a single byte that XNU's physical footprint (`[phys_base .. phys_base + mem_size)` + `/pram`) fits inside `/memory` and does not overlap the running shim+payload, live FDT, active `videolfb`, or any non-reusable `/reserved-memory` (`mblock-*`) region. On any conflict, turns the screen **RED** naming the conflicting `mblock-*` and safe 2 MiB free window, then parks in `wfi`.
- **Dynamic framebuffer patching**: updates both `boot_args->Video.v_baseAddr` and `/sweet-fbcon`'s `reg` property (`<u64 fb_pa, u64 fb_sz>`) inside the copied Apple Device Tree using strictly 4-byte-aligned accesses before jumping to XNU (`entry_pa(boot_args_pa)`).

## Prerequisites

- `aarch64-linux-gnu-gcc`, `aarch64-linux-gnu-objcopy`, `aarch64-linux-gnu-readelf`, `aarch64-linux-gnu-nm`
- `mkbootimg`, `unpack_bootimg`, `cpio`, `gzip`, `python3`
- Extracted stock DTB at `~/ios-eos/dtb/unpacked/dtb` (override via `DTB=/path/to/dtb ./build.sh` if needed)
