/*
 * ios-eos Bare-metal Diagnostic Shim & XNU 4K Loader for Redmi 10 / 2022 (eos, MT6768).
 *
 * Booted via `fastboot boot eos-xnu-boot.img` (or `eos-diag-boot.img`), zero flash:
 *  1. Scans the live FDT passed in x0 by MediaTek Little Kernel (lk.img)
 *  2. Dynamically locates the active splash framebuffer (/chosen/atag,videolfb-fb_base_{l,h},
 *     fallback 0x7e605000)
 *  3. Displays CPU/EL/Timer/Granule diagnostics, /memory, /reserved-memory (mblock-*),
 *     and the largest contiguous 2M-aligned free RAM window
 *  4. If a SWEETXNU payload is present (appended after _end or in initrd), verifies
 *     zero overlap with mblock-* / ATF / TEE / Modem / FB / FDT, patches /sweet-fbcon
 *     in the ADT + boot_args->Video.v_baseAddr, and jumps to XNU (or displays a RED
 *     alert and parks cleanly in WFI on any memory conflict).
 */
#include <stdint.h>
#include "console.h"
#include "fdt.h"
#include "loader.h"

#define rsr(r) ({ uint64_t _v; __asm__ volatile("mrs %0, " r : "=r"(_v)); _v; })

extern char _head[], _end[];

static const char *stage;

struct mtk_disp_state;
static struct eos_fdt_info fdt_info;
static struct loader_conflict loader_err;
static void mirror_pingpong_fb(const struct eos_fdt_info *fi, uintptr_t active_pa, uint32_t stride);
static void mtk_disp_flush(const struct mtk_disp_state *ds);
static const struct mtk_disp_state *exc_disp_ptr(void);
static int mtk_voldown_reset_capable(const struct eos_fdt_info *fi);
static void park_or_poll_voldown_reset(const struct eos_fdt_info *fi);

void secondary_main(uint64_t idx)
{
	(void)idx;
	for (;;)
		__asm__ volatile("wfi");
}

void exc_handler(uint64_t slot, uint64_t *regs)
{
	if (!con_fb)
		con_set_fb(FB_FALLBACK, FB_STRIDE_MTK);
	con_clear(RED);
	uint64_t kind = slot & 3;
	if (kind == 0)
		con_str("PANIC", "SYNC EXCEPTION");
	else if (kind == 1)
		con_str("PANIC", "IRQ EXCEPTION");
	else if (kind == 2)
		con_str("PANIC", "FIQ EXCEPTION");
	else
		con_str("PANIC", "SERROR EXCEPTION");
	uint64_t el = (rsr("CurrentEL") >> 2) & 3;
	con_hex2("SLOT/CPU", "slot=", (uint32_t)slot, "mpidr=", (uint32_t)rsr("mpidr_el1"));
	con_str("STAGE", stage ? stage : "early");
	if (el == 2) {
		con_hex("ESR_EL2", rsr("esr_el2"));
		con_hex("ELR_EL2", rsr("elr_el2"));
		con_hex("FAR_EL2", rsr("far_el2"));
		con_hex("SPSR_EL2", rsr("spsr_el2"));
	} else {
		con_hex("ESR_EL1", rsr("esr_el1"));
		con_hex("ELR_EL1", rsr("elr_el1"));
		con_hex("FAR_EL1", rsr("far_el1"));
		con_hex("SPSR_EL1", rsr("spsr_el1"));
	}
	con_hex("X0", regs[0]);
	con_hex("X1", regs[1]);
	con_hex("X30 (LR)", regs[29]);
	con_skip();
	con_str("HALT", mtk_voldown_reset_capable(&fdt_info) ?
			"Press Vol- to reboot (or hold Power ~10s)" :
			"Hold Power ~10s to reboot");
	mirror_pingpong_fb(&fdt_info, (uintptr_t)con_fb, con_stride);
	mtk_disp_flush(exc_disp_ptr());
	park_or_poll_voldown_reset(&fdt_info);
}

static const char *decode_tgran16(uint32_t tg16)
{
	if (tg16 == 1)
		return "1 (SUPPORTED: 16K pages OK)";
	if (tg16 == 2)
		return "2 (SUPPORTED: 16K + 52-bit)";
	if (tg16 == 0)
		return "0 (NOT SUPPORTED -> need 4K XNU)";
	return "unknown";
}

static const char *decode_tgran4(uint32_t tg4)
{
	if (tg4 == 0)
		return "0 (SUPPORTED: 4K pages OK)";
	if (tg4 == 1)
		return "1 (SUPPORTED: 4K + 52-bit)";
	if (tg4 == 0xf)
		return "0xF (NOT SUPPORTED)";
	return "unknown";
}

static void sort_rsv(struct rsv_range *r, int n)
{
	for (int i = 1; i < n; i++) {
		struct rsv_range key = r[i];
		int j = i - 1;
		while (j >= 0 && r[j].base > key.base) {
			r[j + 1] = r[j];
			j--;
		}
		r[j + 1] = key;
	}
}

struct interval {
	uint64_t start;
	uint64_t end;
};

/*
 * Subtract all non-reusable reserved blocks (plus live FDT, active framebuffer,
 * and running shim image) from /memory banks to report the largest safe window.
 */
static void compute_best_free(const struct eos_fdt_info *fi, uintptr_t dtb_pa,
			      uintptr_t fb_pa, uint32_t fb_sz,
			      uint64_t *best_base, uint64_t *best_size)
{
	struct interval excl[MAX_RSV_RANGES + 6];
	int ne = 0;

	for (int i = 0; i < fi->n_rsv && ne < MAX_RSV_RANGES; i++) {
		if (fi->rsv[i].size == 0 || fi->rsv[i].reusable)
			continue;
		excl[ne].start = fi->rsv[i].base;
		excl[ne].end = fi->rsv[i].base + fi->rsv[i].size;
		ne++;
	}
	if (fb_pa) {
		uint64_t sz = fb_sz ? fb_sz : ((uint64_t)con_stride * FB_H);
		excl[ne].start = fb_pa;
		excl[ne].end = fb_pa + sz;
		ne++;
	}
	if (dtb_pa && fi->valid) {
		excl[ne].start = dtb_pa & ~0xfffULL;
		excl[ne].end = (dtb_pa + fi->total_size + 0xfffULL) & ~0xfffULL;
		ne++;
	}
	/* Also exclude running shim + embedded image_size from ARM64 header */
	uint64_t img_sz = *(volatile const uint64_t *)((uintptr_t)_head + 16);
	if (img_sz == 0 || img_sz > (256ULL << 20))
		img_sz = (uintptr_t)_end - (uintptr_t)_head;
	excl[ne].start = (uintptr_t)_head;
	excl[ne].end = (uintptr_t)_head + img_sz;
	ne++;

	for (int i = 1; i < ne; i++) {
		struct interval k = excl[i];
		int j = i - 1;
		while (j >= 0 && excl[j].start > k.start) {
			excl[j + 1] = excl[j];
			j--;
		}
		excl[j + 1] = k;
	}

	*best_base = 0;
	*best_size = 0;

	for (int m = 0; m < fi->n_mem; m++) {
		uint64_t cur = fi->mem[m].base;
		uint64_t mend = cur + fi->mem[m].size;

		for (int i = 0; i < ne; i++) {
			if (excl[i].end <= cur)
				continue;
			if (excl[i].start >= mend)
				break;
			if (excl[i].start > cur) {
				uint64_t gap = excl[i].start - cur;
				if (gap > *best_size) {
					*best_base = cur;
					*best_size = gap;
				}
			}
			if (excl[i].end > cur)
				cur = excl[i].end;
			if (cur >= mend)
				break;
		}
		if (cur < mend) {
			uint64_t gap = mend - cur;
			if (gap > *best_size) {
				*best_base = cur;
				*best_size = gap;
			}
		}
	}
}

static struct mtk_disp_state disp_state;

static const struct mtk_disp_state *exc_disp_ptr(void)
{
	return &disp_state;
}

#define MTK_WDT_MODE_ENABLE	0x00000001U
#define MTK_WDT_MODE_EXTEN	0x00000004U
#define MTK_WDT_MODE_IRQ	0x00000008U
#define MTK_WDT_MODE_AUTO_RST	0x00000010U
#define MTK_WDT_MODE_DUAL_MODE	0x00000040U
#define MTK_WDT_MODE_KEY	0x22000000U
#define MTK_WDT_RESTART_OFF	0x08U
#define MTK_WDT_RESTART_KEY	0x1971U
#define MTK_WDT_STA_OFF		0x0cU
#define MTK_WDT_SWRST_OFF	0x14U
#define MTK_WDT_SWRST_KEY	0x1209U
#define MTK_WDT_NONRST2_OFF	0x24U
#define MTK_WDT_LATCH_CTL2_OFF	0x48U
#define MTK_WDT_LATCH_CTL2_DFD	0x00020000U
#define MTK_WDT_LATCH_CTL2_KEY	0x95000000U

#define MTK_KP_MEM1_OFF		0x04U
#define MTK_KP_VOLDOWN_BIT	0x0001U	/* active-low: 0 = Vol- pressed */

struct wdt_state {
	int present;
	uint64_t base;
	uint32_t before;
	uint32_t after;
};

static void mtk_wdt_disable(const struct eos_fdt_info *fi, struct wdt_state *ws)
{
	ws->present = 0;
	ws->base = 0;
	ws->before = 0;
	ws->after = 0;

	/* Strict guard: never touch MMIO if mediatek,toprgu is absent from live FDT (e.g. QEMU). */
	if (!fi || !fi->valid || fi->toprgu_base == 0 || fi->toprgu_size < 4 ||
	    (fi->toprgu_base & 3ULL))
		return;

	volatile uint32_t *wdt_mode = (volatile uint32_t *)(uintptr_t)fi->toprgu_base;
	uint32_t before = *wdt_mode;
	__asm__ volatile("dsb sy" ::: "memory");
	*wdt_mode = (before & ~MTK_WDT_MODE_ENABLE) | MTK_WDT_MODE_KEY;
	__asm__ volatile("dsb sy; isb" ::: "memory");
	uint32_t after = *wdt_mode;
	__asm__ volatile("dsb sy" ::: "memory");

	ws->present = 1;
	ws->base = fi->toprgu_base;
	ws->before = before;
	ws->after = after;
}

static void put_hex32(char *dst, uint32_t v)
{
	static const char hx[] = "0123456789ABCDEF";
	dst[0] = '0';
	dst[1] = 'x';
	for (int i = 0; i < 8; i++)
		dst[2 + i] = hx[(v >> (28 - 4 * i)) & 0xf];
}

static void print_wdt_status(const struct wdt_state *ws)
{
	if (!ws->present) {
		con_str_color("WDT", "skipped (no toprgu)", YELLOW);
		return;
	}
	/* Format: "0xXXXXXXXX -> 0xXXXXXXXX (DISABLED)" */
	char msg[44];
	const char *suffix = (ws->after & MTK_WDT_MODE_ENABLE) ? " (STILL ON!)" : " (DISABLED)";
	put_hex32(msg, ws->before);
	msg[10] = ' ';
	msg[11] = '-';
	msg[12] = '>';
	msg[13] = ' ';
	put_hex32(msg + 14, ws->after);
	int p = 24;
	for (int i = 0; suffix[i]; i++)
		msg[p++] = suffix[i];
	msg[p] = 0;
	con_str_color("WDT", msg, (ws->after & MTK_WDT_MODE_ENABLE) ? RED : GREEN);
}

/*
 * MediaTek MT6768 display hardware probe (DISP_OVL0 @ 0x1400b000, DISP_OVL0_2L @
 * 0x1400c000, MMSYS_CONFIG @ 0x14000000, DSI0 @ 0x14014000).
 *
 * Root cause of frozen MI logo on unlocked Redmi 10 (verified in lk.img):
 *  - mt_disp_init() (0x4c400910) allocates 3 buffers (pitch = 1088 * 4 = 4352 B,
 *    single frame = 0x9f6000 B) + DAL, writes Buffer #0 into /chosen/atag,videolfb,
 *    and ping-pongs OVL0 Layer 0 between Buffer #2 (fb_base + 0x13ec000) and Buffer #0.
 *  - After the 2nd flip (unlocked padlock / "Powered by android"), OVL0_L0_ADDR
 *    (0x1400bf40) points at Buffer #2 (fb_offset_logo == 2).
 *  - mt_free_logo_from_mblock() (0x4c400dd0 -> 0x4c400e60) copies Buffer #2 to
 *    Buffer #0 and calls mt_disp_update() WITHOUT setting fb_is_dirty = 1, so
 *    mt_disp_update() skips _mtkfb_internal_pan_display() (0x4c400d2a) and leaves
 *    DISP_OVL0 scanning out Buffer #2 while /chosen/atag,videolfb points at Buffer #0!
 *
 * Reading OVL_L<n>_ADDR (+0xf40 + n*0x20) and OVL_L<n>_PITCH (+0x044 + n*0x20)
 * directly from the ungated OVL block yields the exact live DRAM address and row
 * stride actively scanned out by the panel.
 */
#define MMSYS_CG_CON0_OFF	0x100U
#define MMSYS_CG0_DISP_OVL0	(1U << 7)
#define MMSYS_CG0_DISP_OVL0_2L	(1U << 8)
#define MMSYS_CG0_DSI0_MASK	(3U << 16)

#define OVL_STA_OFF		0x000U
#define OVL_EN_OFF		0x00cU
#define OVL_SRC_CON_OFF		0x02cU
#define OVL_L0_CON_OFF		0x030U
#define OVL_L0_SRC_SIZE_OFF	0x038U
#define OVL_L0_PITCH_OFF	0x044U
#define OVL_L0_ADDR_OFF		0xf40U

#define DSI_START_OFF		0x000U
#define DSI_MODE_CON_OFF	0x014U

struct mtk_disp_state {
	int present;
	int which_ovl;		/* 0 = OVL0, 1 = OVL0_2L */
	int active_layer;
	uint32_t cg0;
	uint32_t ovl_en;
	uint32_t src_con;
	uintptr_t fb_pa;
	uint32_t pitch;
	uint32_t lcon;
	uint32_t lsize;
	int dsi_valid;
	uint64_t dsi_base;
	uint32_t dsi_mode;
};

static uint32_t mmio_r32(uintptr_t addr)
{
	return *(volatile const uint32_t *)addr;
}

static void probe_one_ovl(uintptr_t base, int which, int max_layers,
			  const struct eos_fdt_info *fi, struct mtk_disp_state *ds)
{
	uint32_t en = mmio_r32(base + OVL_EN_OFF);
	uint32_t src = mmio_r32(base + OVL_SRC_CON_OFF);

	if (!ds->present) {
		ds->present = 1;
		ds->which_ovl = which;
		ds->ovl_en = en;
		ds->src_con = src;
	}
	if (!(en & 1U))
		return;

	uint32_t mask = src & ((1U << max_layers) - 1U);
	if (!mask)
		return;

	/*
	 * Pick the enabled 32-bpp primary scanout layer (pitch >= FB_W * 4 = 4320 B).
	 * Note: LK's DAL assert overlay on Layer 3 is 16-bpp RGB565 (pitch = 2160 B)
	 * with 0x0000 color-key transparency; if enabled on top of Layer 0, clear it
	 * in RAM (inside the reserved framebuffer mblock) so it is 100% transparent
	 * without touching OVL/MUTEX shadow registers.
	 */
	for (int l = 0; l < max_layers; l++) {
		if (!(mask & (1U << l)))
			continue;
		uint32_t addr = mmio_r32(base + OVL_L0_ADDR_OFF + (uint32_t)l * 0x20U);
		uint32_t pitch = mmio_r32(base + OVL_L0_PITCH_OFF + (uint32_t)l * 0x20U) & 0xffffU;
		uint32_t lcon = mmio_r32(base + OVL_L0_CON_OFF + (uint32_t)l * 0x20U);
		uint32_t lsize = mmio_r32(base + OVL_L0_SRC_SIZE_OFF + (uint32_t)l * 0x20U);

		if (addr >= 0x40000000U && !(addr & 3U) &&
		    pitch >= (uint32_t)(FB_W * 4) && pitch <= 16384U && !(pitch & 3U)) {
			if (ds->fb_pa == 0) {
				ds->which_ovl = which;
				ds->ovl_en = en;
				ds->src_con = src;
				ds->active_layer = l;
				ds->fb_pa = (uintptr_t)addr;
				ds->pitch = pitch;
				ds->lcon = lcon;
				ds->lsize = lsize;
			}
		} else if (l > 0 && pitch == (uint32_t)(FB_W * 2) &&
			   addr >= 0x40000000U && !(addr & 3U) &&
			   fi->rsv_fb_base && fi->rsv_fb_size &&
			   (uint64_t)addr >= fi->rsv_fb_base &&
			   (uint64_t)addr + (uint64_t)(FB_W * FB_H * 2) <=
			   fi->rsv_fb_base + fi->rsv_fb_size) {
			/* Clear 16-bpp RGB565 DAL layer to 0x0000 (transparent color key) */
			volatile uint32_t *dal = (volatile uint32_t *)(uintptr_t)addr;
			uint32_t words = (FB_W * FB_H * 2) / 4;
			for (uint32_t i = 0; i < words; i++)
				dal[i] = 0;
		}
	}
}

static void mtk_disp_probe(const struct eos_fdt_info *fi, struct mtk_disp_state *ds)
{
	for (unsigned i = 0; i < sizeof(*ds); i++)
		((volatile uint8_t *)ds)[i] = 0;

	/* Strict QEMU safety guard: never touch display MMIO without mediatek,disp_ovl0* in FDT */
	if (!fi || !fi->valid || (fi->ovl0_base == 0 && fi->ovl0_2l_base == 0))
		return;

	int ovl0_clk_on = (fi->ovl0_base != 0);
	int ovl0_2l_clk_on = 0;
	int dsi0_clk_on = 0;

	if (fi->mmsys_base != 0 && fi->mmsys_size >= 0x110 && !(fi->mmsys_base & 3ULL)) {
		uint32_t cg0 = mmio_r32((uintptr_t)fi->mmsys_base + MMSYS_CG_CON0_OFF);
		ds->cg0 = cg0;
		/* In MT6768 MMSYS_CG_CON0, bit == 0 means clock enabled, bit == 1 means gated */
		ovl0_clk_on = ((cg0 & MMSYS_CG0_DISP_OVL0) == 0);
		ovl0_2l_clk_on = ((cg0 & MMSYS_CG0_DISP_OVL0_2L) == 0);
		dsi0_clk_on = ((cg0 & MMSYS_CG0_DSI0_MASK) == 0);
	}

	if (ovl0_clk_on && fi->ovl0_base != 0 && fi->ovl0_size >= 0x1000 && !(fi->ovl0_base & 3ULL))
		probe_one_ovl((uintptr_t)fi->ovl0_base, 0, 4, fi, ds);

	if (ds->fb_pa == 0 && ovl0_2l_clk_on && fi->ovl0_2l_base != 0 &&
	    fi->ovl0_2l_size >= 0x1000 && !(fi->ovl0_2l_base & 3ULL))
		probe_one_ovl((uintptr_t)fi->ovl0_2l_base, 1, 2, fi, ds);

	if (dsi0_clk_on && fi->dsi0_base != 0 && fi->dsi0_size >= 0x100 && !(fi->dsi0_base & 3ULL)) {
		ds->dsi_valid = 1;
		ds->dsi_base = fi->dsi0_base;
		ds->dsi_mode = mmio_r32((uintptr_t)fi->dsi0_base + DSI_MODE_CON_OFF);
	}
}

/*
 * If LK's reserved framebuffer mblock holds both ping-pong buffers (Buffer #0 at
 * rsv_fb_base and Buffer #2 at rsv_fb_base + 2 * frame_sz), mirror the rendered
 * diagnostic frame to the alternate ping-pong buffer so even an unlatched OVL
 * shadow register cannot hide the diagnostic screen. Strictly bounded inside
 * [rsv_fb_base .. rsv_fb_base + rsv_fb_size); never runs on QEMU (no rsv_fb_base).
 */
static void mirror_pingpong_fb(const struct eos_fdt_info *fi, uintptr_t active_pa, uint32_t stride)
{
	if (!fi || !fi->rsv_fb_base || !fi->rsv_fb_size || !active_pa || (active_pa & 7UL))
		return;
	uint64_t frame_sz = (uint64_t)stride * FB_H;
	uint64_t rsv_lo = fi->rsv_fb_base;
	uint64_t rsv_hi = rsv_lo + fi->rsv_fb_size;
	if ((uint64_t)active_pa < rsv_lo || (uint64_t)active_pa + frame_sz > rsv_hi)
		return;

	uint64_t alt_pa = ((uint64_t)active_pa == rsv_lo) ? (rsv_lo + 2ULL * frame_sz) : rsv_lo;
	if (alt_pa == (uint64_t)active_pa || (alt_pa & 7ULL) ||
	    alt_pa < rsv_lo || alt_pa + frame_sz > rsv_hi)
		return;

	volatile uint64_t *dst = (volatile uint64_t *)(uintptr_t)alt_pa;
	volatile const uint64_t *src = (volatile const uint64_t *)active_pa;
	uint64_t words = frame_sz / 8;
	for (uint64_t i = 0; i < words; i++)
		dst[i] = src[i];
}

static int mtk_voldown_reset_capable(const struct eos_fdt_info *fi)
{
	return fi && fi->valid &&
	       fi->kp_base != 0 && fi->kp_size >= 8 && !(fi->kp_base & 3ULL) &&
	       fi->toprgu_base != 0 && fi->toprgu_size >= 0x18 && !(fi->toprgu_base & 3ULL);
}

/*
 * Clean software warm reset via MediaTek TopRGU (sequence verified from lk.img
 * mtk_wdt_sw_reset @ 0x4c459f90..0x4c45a050): clear IRQ | AUTO_RESTART | DUAL_MODE
 * in WDT_MODE before writing WDT_SWRST = 0x1209 so TopRGU asserts hardware reset
 * immediately instead of raising a pre-reset mrdump IRQ.
 */
static void mtk_wdt_sw_reset(const struct eos_fdt_info *fi)
{
	if (!mtk_voldown_reset_capable(fi))
		return;

	uintptr_t b = (uintptr_t)fi->toprgu_base;
	*(volatile uint32_t *)(b + MTK_WDT_RESTART_OFF) = MTK_WDT_RESTART_KEY;
	__asm__ volatile("dsb sy" ::: "memory");

	uint32_t mode = *(volatile const uint32_t *)b;
	mode &= ~(MTK_WDT_MODE_ENABLE | MTK_WDT_MODE_IRQ |
		  MTK_WDT_MODE_AUTO_RST | MTK_WDT_MODE_DUAL_MODE);
	mode |= MTK_WDT_MODE_EXTEN | MTK_WDT_MODE_KEY;
	*(volatile uint32_t *)b = mode;

	if (fi->toprgu_size >= 0x4c) {
		uint32_t nr2 = *(volatile const uint32_t *)(b + MTK_WDT_NONRST2_OFF);
		*(volatile uint32_t *)(b + MTK_WDT_NONRST2_OFF) = nr2 & ~0x2000U;
		if (*(volatile const uint32_t *)(b + MTK_WDT_STA_OFF) == 0) {
			uint32_t lc2 = *(volatile const uint32_t *)(b + MTK_WDT_LATCH_CTL2_OFF);
			*(volatile uint32_t *)(b + MTK_WDT_LATCH_CTL2_OFF) =
				(lc2 & ~MTK_WDT_LATCH_CTL2_DFD) | MTK_WDT_LATCH_CTL2_KEY;
		}
	}

	__asm__ volatile("dsb sy; isb" ::: "memory");
	*(volatile uint32_t *)(b + MTK_WDT_SWRST_OFF) = MTK_WDT_SWRST_KEY;
	__asm__ volatile("dsb sy; isb" ::: "memory");

	for (;;)
		__asm__ volatile("wfi");
}

/*
 * On real MediaTek hardware (both mediatek,kp and mediatek,toprgu in FDT), wait
 * for Volume Down to be released (>= 20 ms) and then poll for a debounced press
 * (>= 30 ms) to trigger an immediate warm reboot via TopRGU WDT_SWRST.
 * On QEMU (neither node present), parks purely in WFI with zero MMIO accesses.
 */
static void park_or_poll_voldown_reset(const struct eos_fdt_info *fi)
{
	if (!mtk_voldown_reset_capable(fi)) {
		for (;;)
			__asm__ volatile("wfi");
	}

	uint64_t hz = rsr("cntfrq_el0");
	if (hz < 1000000ULL || hz > 1000000000ULL)
		hz = 13000000ULL;
	uint64_t release_ticks = (hz * 20ULL) / 1000ULL;	/* 20 ms release guard */
	uint64_t press_ticks = (hz * 30ULL) / 1000ULL;		/* 30 ms press debounce */
	volatile const uint16_t *kp_mem1 =
		(volatile const uint16_t *)((uintptr_t)fi->kp_base + MTK_KP_MEM1_OFF);

	/* 1. Require Vol- to be observed released first so held boot keys don't auto-reboot */
	uint64_t t0 = rsr("cntpct_el0");
	for (;;) {
		uint16_t v = *kp_mem1;
		uint64_t now = rsr("cntpct_el0");
		if (!(v & MTK_KP_VOLDOWN_BIT))
			t0 = now;
		else if (now - t0 >= release_ticks)
			break;
	}

	/* 2. Wait for a fresh 30 ms debounced Vol- press (bit 0 == 0, active-low) */
	t0 = rsr("cntpct_el0");
	for (;;) {
		uint16_t v = *kp_mem1;
		uint64_t now = rsr("cntpct_el0");
		if (v & MTK_KP_VOLDOWN_BIT) {
			t0 = now;
		} else if (now - t0 >= press_ticks) {
			con_str_color("REBOOT", "Vol- pressed -> TopRGU WDT_SWRST (0x1209)...", GREEN);
			mirror_pingpong_fb(fi, (uintptr_t)con_fb, con_stride);
			mtk_disp_flush(&disp_state);
			mtk_wdt_sw_reset(fi);
		}
	}
}

static void mtk_disp_flush(const struct mtk_disp_state *ds)
{
	__asm__ volatile("dsb sy" ::: "memory");
	/*
	 * All eos panels (nt36672c / ft8722) run in continuous 60 Hz DSI Video Mode
	 * ((DSI_MODE_CON & 3) == 1 = SYNC_PULSE_VDO_MODE), where DISP_OVL0 + RDMA0
	 * scan out DRAM automatically on every VSYNC and DSI_START must NOT be toggled.
	 * Only pulse DSI_START if a panel is ever found in Command Mode ((mode & 3) == 0).
	 */
	if (ds && ds->present && ds->fb_pa && ds->dsi_valid && ((ds->dsi_mode & 3U) == 0)) {
		volatile uint32_t *dsi_start = (volatile uint32_t *)(uintptr_t)(ds->dsi_base + DSI_START_OFF);
		*dsi_start = 0;
		__asm__ volatile("dsb sy" ::: "memory");
		*dsi_start = 1;
		__asm__ volatile("dsb sy" ::: "memory");
	}
}

static const char *fb_source_label(int src)
{
	if (src == EOS_FB_OVL_HW)
		return "FB (ovl-hw)";
	if (src == EOS_FB_ATAG_BLOB)
		return "FB (videolfb)";
	if (src == EOS_FB_RSV_MBLOCK)
		return "FB (mblock)";
	if (src == EOS_FB_ATAG_CELLS)
		return "FB (fdt-cells)";
	return "FB (fallback)";
}

void shim_main(uint64_t dtb)
{
	struct wdt_state wdt;

	/* Guard against 32-bit sign-extension from AArch32 bootloader handoff */
	if ((dtb >> 32) == 0xffffffffULL)
		dtb &= 0xffffffffULL;

	stage = "fdt_scan";
	fdt_scan_eos((uintptr_t)dtb, &fdt_info);

	/* Pre-seed fallback console pointer before any MMIO access so exc_handler works */
	con_set_fb(fdt_info.fb_base ? (uintptr_t)fdt_info.fb_base : FB_FALLBACK,
		   (fdt_info.toprgu_base || fdt_info.ovl0_base) ? FB_STRIDE_MTK : FB_STRIDE_QEMU);

	/*
	 * Disable TopRGU 30s hardware watchdog immediately after FDT scan (strictly
	 * skipped on QEMU where mediatek,toprgu is absent).
	 */
	stage = "wdt_disable";
	mtk_wdt_disable(&fdt_info, &wdt);

	/*
	 * Probe live DISP_OVL0 / DISP_OVL0_2L hardware scanout address & pitch when
	 * present in FDT (strictly skipped on QEMU). Overrides stale Buffer #0 reported
	 * by /chosen/atag,videolfb when LK's mt_free_logo_from_mblock() leaves OVL0 on
	 * Buffer #2 (fb_base + 2 * 0x9f6000) with hardware pitch 4352 (1088 * 4).
	 */
	stage = "disp_probe";
	mtk_disp_probe(&fdt_info, &disp_state);

	uintptr_t fb_pa = fdt_info.fb_base ? (uintptr_t)fdt_info.fb_base : FB_FALLBACK;
	uint32_t fb_stride = (fdt_info.toprgu_base || fdt_info.ovl0_base) ?
			     FB_STRIDE_MTK : FB_STRIDE_QEMU;
	uint32_t fb_sz = fdt_info.fb_size ? fdt_info.fb_size : (fb_stride * FB_H);
	int fb_src = fdt_info.fb_source;

	if (disp_state.fb_pa != 0) {
		fb_pa = disp_state.fb_pa;
		fb_stride = disp_state.pitch ? disp_state.pitch : FB_STRIDE_MTK;
		fb_sz = fb_stride * FB_H;
		fb_src = EOS_FB_OVL_HW;
	}

	stage = "console_init";
	con_set_fb(fb_pa, fb_stride);
	con_clear(NAVY);
	mtk_disp_flush(&disp_state);

	con_title("=== IOS-EOS BARE-METAL SHIM & XNU LOADER (MT6768) ===");

	uint64_t el = (rsr("CurrentEL") >> 2) & 3;
	uint64_t midr = rsr("midr_el1");
	uint64_t mpidr = rsr("mpidr_el1");
	uint64_t cntfrq = rsr("cntfrq_el0");
	uint64_t mmfr0 = rsr("id_aa64mmfr0_el1");
	uint64_t sctlr = rsr("sctlr_el1");
	uint32_t tg16 = (uint32_t)((mmfr0 >> 20) & 0xf);
	uint32_t tg4 = (uint32_t)((mmfr0 >> 28) & 0xf);

	con_hex2("EL / SCTLR", "EL=", (uint32_t)el, "sctlr=", (uint32_t)sctlr);
	con_hex2("MIDR / MPIDR", "midr=", (uint32_t)midr, "mpidr=", (uint32_t)mpidr);
	con_hex2("TIMER / SHIM", "hz=", (uint32_t)cntfrq, "pc=", (uint32_t)(uintptr_t)_head);
	con_hex("ID_AA64MMFR0", mmfr0);
	con_str_color("  TGran16", decode_tgran16(tg16), tg16 ? GREEN : RED);
	con_str_color("  TGran4", decode_tgran4(tg4), tg4 != 0xf ? GREEN : RED);

	con_hex2("LIVE FDT (x0)", "pa=", (uint32_t)dtb, "sz=", fdt_info.total_size);
	print_wdt_status(&wdt);
	if (disp_state.present) {
		con_hex2(disp_state.which_ovl ? "OVL0_2L HW" : "OVL0 HW",
			 "en=", disp_state.ovl_en, "src=", disp_state.src_con);
		con_hex2("OVL L/STRIDE", "pa=", (uint32_t)disp_state.fb_pa, "str=", fb_stride);
		if (disp_state.dsi_valid) {
			con_str_color("DSI0 MODE",
				      (disp_state.dsi_mode & 3U) ? "VIDEO MODE (60Hz auto-DMA)" :
								   "CMD MODE (DSI_START pulse)",
				      CYAN);
		}
	}
	con_range(fb_source_label(fb_src), fb_pa, fb_sz,
		  (fb_src == EOS_FB_OVL_HW || fdt_info.fb_base) ? GREEN : YELLOW);
	if (fdt_info.fb_base && fdt_info.fb_base != fb_pa)
		con_range("FDT VIDEOLFB", fdt_info.fb_base, fdt_info.fb_size, YELLOW);
	if (fdt_info.lcm_name[0])
		con_str("LCM", fdt_info.lcm_name);
	if (fdt_info.initrd_end > fdt_info.initrd_start)
		con_range("INITRD", fdt_info.initrd_start, fdt_info.initrd_end - fdt_info.initrd_start, WHITE);

	con_title("--- /memory BANKS ---");
	if (fdt_info.n_mem == 0) {
		con_str("MEMORY", "none found in FDT");
	} else {
		for (int i = 0; i < fdt_info.n_mem; i++) {
			char lbl[12] = "dram0";
			lbl[4] = '0' + (char)i;
			con_range(lbl, fdt_info.mem[i].base, fdt_info.mem[i].size, GREEN);
		}
	}

	sort_rsv(fdt_info.rsv, fdt_info.n_rsv);
	con_title("--- /reserved-memory (LK mblock + static) ---");
	if (fdt_info.n_rsv == 0) {
		con_str("RESERVED", "no static reg nodes in FDT");
	} else {
		for (int i = 0; i < fdt_info.n_rsv; i++) {
			const struct rsv_range *r = &fdt_info.rsv[i];
			con_range(r->name, r->base, r->size, r->reusable ? CYAN : WHITE);
		}
	}

	uint64_t best_base = 0, best_size = 0;
	compute_best_free(&fdt_info, (uintptr_t)dtb, fb_pa, fb_sz, &best_base, &best_size);
	con_title("--- BEST CONTIGUOUS FREE RAM FOR XNU ---");
	uint64_t aligned_base = (best_base + 0x1fffffULL) & ~0x1fffffULL;
	uint64_t aligned_end = (best_base + best_size) & ~0x1fffffULL;
	uint64_t aligned_size = aligned_end > aligned_base ? (aligned_end - aligned_base) : 0;
	con_range("RAW FREE", best_base, best_size, GREEN);
	con_range("2M ALIGNED", aligned_base, aligned_size, CYAN);

	if (loader_has_payload(&fdt_info)) {
		stage = "loader_boot";
		con_title("--- XNU EOS-4K LOADER ---");
		mtk_disp_flush(&disp_state);
		const char *err = loader_boot_eos((uintptr_t)dtb, &fdt_info,
						  fb_pa, fb_sz, fb_stride, &loader_err);

		/* Reachable only if loader aborted (overlap or corrupt header): show RED alert */
		con_clear(RED);
		con_title("!!! XNU LOAD ABORTED - MEMORY / EMI MPU GUARD !!!");
		con_skip();
		con_str_color("ABORT ERROR", err ? err : "unknown loader failure", YELLOW);
		if (loader_err.reason[0]) {
			con_str_color("CONFLICT TYPE", loader_err.reason, WHITE);
			con_range("XNU TARGET", loader_err.xnu_base, loader_err.xnu_size, YELLOW);
			con_range(loader_err.rsv_name, loader_err.rsv_base, loader_err.rsv_size, WHITE);
		}
		con_skip();
		con_title("--- SAFE WINDOW REPORTED BY LIVE LK FDT ---");
		con_range("SAFE 2M FREE", aligned_base, aligned_size, GREEN);
		con_range("FRAMEBUFFER", fb_pa, fb_sz, CYAN);
		con_skip();
		con_str_color("SAFETY", "0 BYTES WRITTEN TO TARGET RAM (EMI MPU SAFE)", GREEN);
		con_str_color("STATUS",
			      mtk_voldown_reset_capable(&fdt_info) ?
			      "Press Vol- to reboot (or hold Power ~10s)" :
			      "PARKED IN WFI (Hold Power ~10s to reboot)",
			      YELLOW);
		mirror_pingpong_fb(&fdt_info, fb_pa, fb_stride);
		mtk_disp_flush(&disp_state);
	} else {
		con_str("MODE", "DIAGNOSTIC ONLY (no SWEETXNU payload)");
		con_str_color("STATUS",
			      mtk_voldown_reset_capable(&fdt_info) ?
			      "Press Vol- to reboot (or hold Power ~10s)" :
			      "PARKED IN WFI (Hold Power ~10s to reboot)",
			      YELLOW);
		mirror_pingpong_fb(&fdt_info, fb_pa, fb_stride);
		mtk_disp_flush(&disp_state);
	}

	stage = "parked";
	park_or_poll_voldown_reset(&fdt_info);
}
