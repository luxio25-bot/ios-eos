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

void secondary_main(uint64_t idx)
{
	(void)idx;
	for (;;)
		__asm__ volatile("wfi");
}

void exc_handler(uint64_t slot, uint64_t *regs)
{
	con_clear(RED);
	switch (slot & 3) {
	case 0: con_str("PANIC", "SYNC EXCEPTION"); break;
	case 1: con_str("PANIC", "IRQ EXCEPTION"); break;
	case 2: con_str("PANIC", "FIQ EXCEPTION"); break;
	default: con_str("PANIC", "SERROR EXCEPTION"); break;
	}
	con_hex2("SLOT/CPU", "slot=", (uint32_t)slot, "mpidr=", (uint32_t)rsr("mpidr_el1"));
	con_str("STAGE", stage ? stage : "early");
	con_hex("ESR_EL1", rsr("esr_el1"));
	con_hex("ELR_EL1", rsr("elr_el1"));
	con_hex("FAR_EL1", rsr("far_el1"));
	con_hex("SPSR_EL1", rsr("spsr_el1"));
	con_hex("X0", regs[0]);
	con_hex("X1", regs[1]);
	con_hex("X30 (LR)", regs[29]);
	con_skip();
	con_str("HALT", "Hold Power ~10s to reboot");
	for (;;)
		__asm__ volatile("wfi");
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
		uint64_t sz = fb_sz ? fb_sz : (FB_STRIDE * FB_H);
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

static struct eos_fdt_info fdt_info;
static struct loader_conflict loader_err;

#define MTK_WDT_MODE_ENABLE	0x00000001U
#define MTK_WDT_MODE_KEY	0x22000000U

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

void shim_main(uint64_t dtb)
{
	struct wdt_state wdt;

	stage = "fdt_scan";
	fdt_scan_eos((uintptr_t)dtb, &fdt_info);

	stage = "wdt_disable";
	mtk_wdt_disable(&fdt_info, &wdt);

	uintptr_t fb_pa = fdt_info.fb_base ? (uintptr_t)fdt_info.fb_base : FB_FALLBACK;
	uint32_t fb_sz = fdt_info.fb_size ? fdt_info.fb_size : (FB_STRIDE * FB_H);

	stage = "console_init";
	con_set_fb(fb_pa);
	con_clear(NAVY);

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
	con_range("FRAMEBUFFER", fb_pa, fb_sz, fdt_info.fb_base ? GREEN : YELLOW);
	if (fdt_info.lcm_name[0])
		con_str("PANEL LCM", fdt_info.lcm_name);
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
		const char *err = loader_boot_eos((uintptr_t)dtb, &fdt_info, fb_pa, fb_sz, &loader_err);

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
		con_str_color("STATUS", "PARKED IN WFI (Hold Power ~10s to reboot)", YELLOW);
	} else {
		con_str("MODE", "DIAGNOSTIC ONLY (no SWEETXNU payload)");
		con_str_color("STATUS", "PARKED IN WFI (Hold Power ~10s to reboot)", YELLOW);
	}

	stage = "parked";
	for (;;)
		__asm__ volatile("wfi");
}
