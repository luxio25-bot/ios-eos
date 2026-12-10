#!/usr/bin/env python3
"""Build the minimal Apple Device Tree that the TOPAZ / EOS xnu needs to boot.

Supports:
  --target eos       MediaTek MT6768 / Helio G88 (Redmi 10 / 2022, 'eos')
  --target qemu-eos  QEMU virt (-M virt,gic-version=3) paired with EOS 4K kernel
  --target topaz     Qualcomm SM6225 (default legacy behavior; --qemu for QEMU)

Usage:
  mkadt.py OUT.adt [--target {eos,qemu-eos,topaz}] [--dump] [--qemu] [--highmem] [--native] [--midmem]
                   [--phys-base HEX] [--mem-size HEX] [--fb-base HEX]
"""
import argparse, hashlib, os, struct, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import adt  # noqa: E402

# Kernel-managed RAM defaults
PHYS_BASE = 0xb0000000
MEM_SIZE = 0x4d000000
PANIC_LOG_SIZE = 0x100000

# topaz --highmem / --midmem
HIGH_PHYS_BASE = 0x140000000
HIGH_MEM_SIZE = 0x100000000
MID_PHYS_BASE = int(os.environ.get("MIDBASE", "0x80000000"), 16)
MID_MEM_SIZE = int(os.environ.get("MIDSIZE", "0x1c0000000"), 16)

# eos (MediaTek MT6768, 4 GB DRAM 0x40000000..0x13fffffff):
# Safe default bring-up window [0xc0000000 .. 0xfc000000) (960 MiB):
# - Strictly above all low static alloc-ranges in base_0.dts/dtbo_0.dts
#   (soter/scp <= 0x90000000, sspm <= 0xa0000000, consys/wifi <= 0xc0000000),
#   LK kernel/shim (0x40080000), DTB (0x4bc80000), and fallback videolfb (0x7e605000).
# - Leaves 64 MiB below 0x100000000 and the entire 0x100000000..0x140000000 upper GiB
#   untouched for LK top-down mblock allocations (e.g. mblock-15-framebuffer).
EOS_PHYS_BASE = 0xc0000000
EOS_MEM_SIZE = 0x70000000  # 960 MiB (959 MiB dram-size + 1 MiB /pram)
EOS_GICD, EOS_GICD_SIZE = 0x0c000000, 0x40000
EOS_GICR, EOS_GICR_SIZE = 0x0c040000, 0x200000
EOS_FB, EOS_FB_SIZE = 0x7e605000, 0x017e8000
EOS_MSDC, EOS_MSDC_SIZE = 0x11230000, 0x10000
EOS_KP, EOS_KP_SIZE = 0x10010000, 0x1000
EOS_PWRAP, EOS_PWRAP_SIZE = 0x1000d000, 0x1000
EOS_TIMEBASE = 13000000
EOS_VTIMER_INTID = 27
EOS_ECID = 0x454f534d544b0001  # 'EOSMTK' + 1, synthetic

# /arm-io children are relative to this; it must not be 0 (serial_init bails)
SOC_BASE = 0x01000000

# topaz (SM6225) defaults
GICD, GICD_SIZE = 0x0f200000, 0x10000
GICR, GICR_SIZE = 0x0f300000, 0x100000
FB, FB_SIZE = 0x5c000000, 0xf00000
SWEET_ECID = 0x544f50415a000001  # 'TOPAZ' + 1, synthetic
FB_W, FB_H, FB_STRIDE = 1080, 2400, 1080 * 4
UFS, UFS_SIZE = 0x04804000, 0x3000
TIMEBASE = 19200000
VTIMER_INTID = 19

# QEMU virt (-M virt,gic-version=3): GICD/GICR, generic timer CNTFRQ, framebuffer
QEMU_GICD, QEMU_GICD_SIZE = 0x08000000, 0x10000
QEMU_GICR, QEMU_GICR_SIZE = 0x080a0000, 0x100000
QEMU_TIMEBASE = 62500000
QEMU_VTIMER_INTID = 27
QEMU_FB, QEMU_FB_SIZE = 0x9c000000, 0x1700000

BOOT_MANIFEST_HASH = hashlib.sha384(b'topaz boot manifest').digest()

D22AP_ADT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '../research/ipsw-x/d22ap.adt')


def d22ap_product(path=D22AP_ADT):
    """/product properties of the real D22AP tree, without the syscfg
    placeholders iBoot would fill in (flag bit set) and the node bookkeeping."""
    if not os.path.exists(path):
        print(f'warning: {path} missing, no /product node', file=sys.stderr)
        return None
    root, _ = adt.parse(open(path, 'rb').read())
    for c in root.children:
        if dict((k, v) for k, f, v in c.props).get('name') == b'product\0':
            return [(k, v) for k, f, v in c.props if not f and k not in ('name', 'AAPL,phandle')]
    raise SystemExit(f'{path}: no /product node')


u32 = lambda *v: struct.pack('<%dI' % len(v), *v)
u64 = lambda *v: struct.pack('<%dQ' % len(v), *v)
cstr = lambda s: s.encode() + b'\0'


def node(name, props=(), children=()):
    n = adt.Node()
    n.props = [('name', 0, cstr(name))] + [(k, 0, v) for k, v in props]
    n.children = list(children)
    return n


def build(seed=None, target='topaz', qemu=False, highmem=False, native=False,
          midmem=False, phys_base_override=None, mem_size_override=None, fb_base_override=None):
    is_eos = target in ('eos', 'qemu-eos')
    is_qemu = qemu or target == 'qemu-eos'

    if is_eos:
        phys_base, mem_size = (PHYS_BASE, MEM_SIZE) if is_qemu else (EOS_PHYS_BASE, EOS_MEM_SIZE)
        if is_qemu:
            gicd, gicd_size = QEMU_GICD, QEMU_GICD_SIZE
            gicr, gicr_size = QEMU_GICR, QEMU_GICR_SIZE
            timebase, vtimer = QEMU_TIMEBASE, QEMU_VTIMER_INTID
            fb_base, fb_size = QEMU_FB, QEMU_FB_SIZE
        else:
            gicd, gicd_size = EOS_GICD, EOS_GICD_SIZE
            gicr, gicr_size = EOS_GICR, EOS_GICR_SIZE
            timebase, vtimer = EOS_TIMEBASE, EOS_VTIMER_INTID
            fb_base, fb_size = EOS_FB, EOS_FB_SIZE
        ecid = EOS_ECID
        fw_ver = 'eos-shim'
    else:
        phys_base, mem_size = ((MID_PHYS_BASE, MID_MEM_SIZE) if midmem else
                               (HIGH_PHYS_BASE, HIGH_MEM_SIZE) if highmem else (PHYS_BASE, MEM_SIZE))
        gicd, gicd_size = (QEMU_GICD, QEMU_GICD_SIZE) if is_qemu else (GICD, GICD_SIZE)
        gicr, gicr_size = (QEMU_GICR, QEMU_GICR_SIZE) if is_qemu else (GICR, GICR_SIZE)
        timebase = QEMU_TIMEBASE if is_qemu else TIMEBASE
        vtimer = QEMU_VTIMER_INTID if is_qemu else VTIMER_INTID
        fb_base, fb_size = FB, FB_SIZE
        ecid = SWEET_ECID
        fw_ver = 'topaz-shim'

    if phys_base_override is not None:
        phys_base = phys_base_override
    if mem_size_override is not None:
        mem_size = mem_size_override
    if fb_base_override is not None:
        fb_base = fb_base_override

    # Carve 1 MiB /pram panic buffer at top of DRAM for EOS / QEMU so debug_log_init succeeds
    extra_nodes = []
    seed = seed if seed is not None else os.urandom(64)
    phandle = iter(range(1, 1000))
    ph = lambda: ('AAPL,phandle', u32(next(phandle)))

    chosen_props = [
        ph(),
        ('dram-base', u64(phys_base)),
        ('dram-size', u64(mem_size - PANIC_LOG_SIZE if is_eos else mem_size)),
        ('random-seed', seed),
        ('debug-enabled', u32(1)),
        ('firmware-version', cstr(fw_ver)),
        ('system-firmware-version', cstr(fw_ver)),
        ('boot-manifest-hash', BOOT_MANIFEST_HASH),
        ('crypto-hash-method', cstr('sha2-384')),
        ('display-scale', u32(3)),
        ('mac-address-wifi0', bytes([0x02, 0x00, 0x5e, 0x77, 0xee, 0x02])),
        ('unique-chip-id', struct.pack('<Q', ecid)),
        ('chip-id', u32(0x8015)),
        ('certificate-production-status', u32(0)),
        ('effective-production-status-ap', u32(0)),
        ('certificate-security-mode', u32(1)),
        ('effective-security-mode-sep', u32(1)),
    ]
    if is_eos:
        chosen_props.append(('embedded-panic-log-size', u32(PANIC_LOG_SIZE)))
        extra_nodes.append(node('pram', [ph(), ('reg', u64(phys_base + mem_size - PANIC_LOG_SIZE, PANIC_LOG_SIZE))]))

    chosen = node('chosen', chosen_props, [
        node('memory-map', [ph()]),
        node('asmb', [ph(), ('lp-sip0', u64(0x6f)), ('lp-sip1', u32(1))])
    ])

    cpu_nodes = []
    if is_eos:
        # MediaTek MT6768 (eos): 6x Cortex-A55 (0x000..0x500) + 2x Cortex-A75 (0x600..0x700).
        # Start with homogeneous SMP cluster_type=0 (cpus=N selects 1..8 cores cleanly);
        # QEMU virt uses single-CPU MPIDR 0x0.
        ncpus = 1 if is_qemu else 8
        for core in range(ncpus):
            is_big = core >= 6
            mpidr = 0 if is_qemu else (core << 8)
            cpu_nodes.append(node(f'cpu{core}', [
                ph(),
                ('device_type', cstr('cpu')),
                # Keep 'qcom,kryo470' in compatible so SweetCPU's IONameMatch attaches cleanly
                ('compatible', cstr('arm,cortex-a75' if is_big else 'arm,cortex-a55') + cstr('qcom,kryo470') + cstr('ARM,v8')),
                ('reg', u32(mpidr)),
                ('cpu-id', u32(core)),
                ('cluster-id', u32(0)),
                ('cluster-type', u32(ord('E'))),
                ('die-cluster-id', u32(0)),
                ('cluster-core-id', u32(core)),
                ('l2-cache-id', u32(core)),
                ('l3-cache-id', u32(0)),
                ('state', cstr('running' if core == 0 else 'stopped')),
                ('timebase-frequency', u32(timebase)),
                ('clock-frequency', u32(2000000000 if is_big else 1800000000)),
                ('bus-frequency', u32(100000000)),
                ('memory-frequency', u32(1800000000)),
                ('peripheral-frequency', u32(timebase)),
                ('fixed-frequency', u32(timebase)),
            ]))
    else:
        for core in range(1 if is_qemu else 4):
            cpu_nodes.append(node(f'cpu{core}', [
                ph(),
                ('device_type', cstr('cpu')),
                ('compatible', cstr('qcom,kryo260') + cstr('qcom,kryo470') + cstr('ARM,v8')),
                ('reg', u32(core if is_qemu else 0x100 | core)),
                ('cpu-id', u32(core)),
                ('cluster-id', u32(0)),
                ('cluster-type', u32(0)),
                ('die-cluster-id', u32(0)),
                ('cluster-core-id', u32(core)),
                ('l2-cache-id', u32(0)),
                ('l3-cache-id', u32(0)),
                ('state', cstr('running' if core == 0 else 'stopped')),
                ('timebase-frequency', u32(timebase)),
                ('clock-frequency', u32(2803200000)),
                ('bus-frequency', u32(100000000)),
                ('memory-frequency', u32(1866000000)),
                ('peripheral-frequency', u32(timebase)),
                ('fixed-frequency', u32(timebase)),
            ]))
    cpus = node('cpus', [ph(), ('#address-cells', u32(1)),
                         ('#size-cells', u32(0))], cpu_nodes)

    gic = node('gic', [
        ph(),
        ('compatible', cstr('arm,gic-v3')),
        ('interrupt-controller', b''),
        ('virtual-timer-intid', u32(vtimer)),
        ('reg', u64(gicd - SOC_BASE, gicd_size, gicr - SOC_BASE, gicr_size)),
    ])
    arm_io_children = [
        gic,
        node('wdt', [ph(), ('no-pmu', u32(1))]),
        node('disp0', [
            ph(),
            ('device_type', cstr('display-subsystem')),
            ('compatible', cstr('sweet,display')),
            ('canvas-width', u32(1080 if native else 1125)),
            ('canvas-height', u32(2400 if native else 2436)),
        ]),
    ]
    if not is_eos:
        arm_io_children.insert(2, node('wlan', [
            ph(),
            ('device_type', cstr('wlan')),
            ('compatible', cstr('topaz,wcn3988')),
        ]))

    arm_io = node('arm-io', [
        ph(),
        ('device_type', cstr('sweet-io')),
        ('compatible', cstr('sweet-io') + cstr('arm-io')),
        ('#address-cells', u32(2)),
        ('#size-cells', u32(2)),
        ('ranges', u64(0, SOC_BASE, 0x100000000 - SOC_BASE)),
    ], arm_io_children)

    fbcon = node('sweet-fbcon', [
        ph(),
        ('reg', u64(fb_base, fb_size)),
        ('width', u32(FB_W)),
        ('height', u32(FB_H)),
        ('stride', u32(FB_STRIDE)),
    ])

    ufs = node('sweet-ufs', [
        ph(),
        ('compatible', cstr('qcom,ufshc')),
        ('reg', u64(UFS, UFS_SIZE)),
    ])

    defaults = node('defaults', [ph(), ('no-effaceable-storage', u32(1))])

    buttons = node('buttons', [
        ph(),
        ('button-names', cstr('volup') + cstr('voldown') + cstr('hold')),
        ('home-button-type', u32(2)),
        ('opposed-power-vol-buttons', u32(1)),
    ])

    product_props = d22ap_product()
    if product_props:
        product_props = [(k, cstr('sRGB') if k == 'artwork-display-gamut' else v) for k, v in product_props]
    product = [node('product', [ph()] + product_props)] if product_props else []

    compat = (cstr('D22AP') + cstr('iPhone10,3') +
              (cstr('xiaomi,eos') + cstr('xiaomi,sweet') + cstr('mediatek,mt6768') if is_eos
               else cstr('xiaomi,topaz') + cstr('xiaomi,sweet') + cstr('qcom,khaje')) +
              cstr('AppleARM'))

    storage_nodes = []
    if is_eos and not is_qemu:
        storage_nodes.append(node('eos-msdc', [
            ph(),
            ('compatible', cstr('mediatek,mt6768-msdc') + cstr('mediatek,msdc')),
            ('reg', u64(EOS_MSDC, EOS_MSDC_SIZE)),
            ('bus-width', u32(8)),
            ('rca', u32(1)),
        ]))
        storage_nodes.append(node('eos-keys', [
            ph(),
            ('compatible', cstr('mediatek,mt6768-keys')),
            ('reg', u64(EOS_KP, EOS_KP_SIZE, EOS_PWRAP, EOS_PWRAP_SIZE)),
        ]))
        fw_path = os.environ.get('EOS_TOUCH_FW') or os.path.expanduser('~/ios-eos/work/touch-fw/nt36672c_tm_01_ts_fw.bin')
        if os.path.isfile(fw_path):
            storage_nodes.append(node('eos-touch', [
                ph(),
                ('compatible', cstr('novatek,nt36672c')),
                ('firmware', open(fw_path, 'rb').read()),
            ]))
    elif not is_eos and not is_qemu:
        storage_nodes.append(ufs)

    tail_nodes = extra_nodes + product + storage_nodes

    return node('device-tree', [
        ph(),
        ('compatible', compat),
        ('model', cstr('iPhone10,3')),
        ('target-type', cstr('D22')),
        ('target-sub-type', cstr('D22AP')),
        ('manufacturer', cstr('Apple Inc.')),
        ('#address-cells', u32(2)),
        ('#size-cells', u32(2)),
    ], [chosen, defaults, cpus, arm_io, fbcon, buttons] + tail_nodes)


if __name__ == '__main__':
    ap = argparse.ArgumentParser(description='Build Apple Device Tree (.adt) for SWEET / TOPAZ / EOS.')
    ap.add_argument('out', help='Output .adt file path')
    ap.add_argument('--target', choices=['topaz', 'eos', 'qemu-eos'], default='topaz',
                    help='Hardware target profile (default: topaz)')
    ap.add_argument('--qemu', action='store_true', help='Use QEMU virt GIC and timer')
    ap.add_argument('--highmem', action='store_true', help='Use upper DDR bank (topaz)')
    ap.add_argument('--midmem', action='store_true', help='Use middle+upper DDR bank (topaz)')
    ap.add_argument('--native', action='store_true', help='Present native 1080x2400 canvas')
    ap.add_argument('--dump', action='store_true', help='Dump generated ADT to stdout')
    ap.add_argument('--phys-base', type=lambda x: int(x, 0), help='Override DRAM physical base')
    ap.add_argument('--mem-size', type=lambda x: int(x, 0), help='Override DRAM size')
    ap.add_argument('--fb-base', type=lambda x: int(x, 0), help='Override splash framebuffer physical base')
    args = ap.parse_args()

    root = build(target=args.target, qemu=args.qemu, highmem=args.highmem,
                 native=args.native, midmem=args.midmem,
                 phys_base_override=args.phys_base, mem_size_override=args.mem_size,
                 fb_base_override=args.fb_base)
    blob = adt.serialize(root)
    open(args.out, 'wb').write(blob)
    if args.dump:
        adt.dump(adt.parse(blob)[0])
    print(f'{args.out}: {len(blob)} bytes (target={args.target})', file=sys.stderr)
