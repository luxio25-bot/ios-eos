/*
 * ios-eos XNU loader for MediaTek MT6768 (Redmi 10 / 2022, Little Kernel).
 *
 * Differences vs ios-topaz shim/loader.c:
 *  1. Locates SWEETXNU payload appended at 4K boundary after _end (with exact
 *     size computed from adt_off + adt_size), or falls back to FDT initrd.
 *  2. Walks the Apple Device Tree (ADT) with strictly 4-byte aligned accesses
 *     (safe with MMU off / Device-nGnRnE on Cortex-A55) to:
 *       - read /pram [base, size] so the full XNU physical footprint is known
 *       - patch /sweet-fbcon reg = <uint64_t fb_pa, uint64_t fb_sz> in RAM
 *  3. Verifies XNU's target range [xnu_lo .. xnu_hi) lies inside /memory and
 *     does NOT overlap any non-reusable mblock-* / reserved-memory region,
 *     active videolfb, live FDT, or running shim+payload (preventing EMI MPU
 *     faults).
 *  4. Patches boot_args->Video.v_baseAddr with LK's live videolfb address and
 *     jumps to XNU entry_pa(boot_args_pa) with MMU off and I-cache invalidated.
 */
#include <stdint.h>
#include "console.h"
#include "fdt.h"
#include "loader.h"

#define BOOT_LINE_LENGTH	608
#define PAGE_16K		0x4000UL

struct payload_seg {
	uint64_t vmaddr, vmsize, file_off, file_size;
};

struct payload {
	char magic[8];
	uint32_t version, nsegs;
	uint64_t virt_base, entry_va, adt_off, adt_size, kernel_end;
	uint64_t phys_base, mem_size;
	char cmdline[BOOT_LINE_LENGTH];
	struct payload_seg segs[];
};

struct boot_video {
	uint64_t v_baseAddr, v_display, v_rowBytes, v_width, v_height, v_depth;
};

struct boot_args {
	uint16_t Revision, Version;
	uint64_t virtBase, physBase, memSize, topOfKernelData;
	struct boot_video Video;
	uint32_t machineType;
	uint64_t deviceTreeP;
	uint32_t deviceTreeLength;
	char CommandLine[BOOT_LINE_LENGTH];
	uint64_t bootFlags, memSizeActual;
};

_Static_assert(__builtin_offsetof(struct payload, segs) == 0x2a8, "payload header layout");
_Static_assert(__builtin_offsetof(struct boot_args, Video) == 40, "boot_args layout");
_Static_assert(__builtin_offsetof(struct boot_args, CommandLine) == 108, "boot_args layout");
_Static_assert(sizeof(struct boot_args) == 736, "boot_args layout");

extern char _head[], _end[];
extern void drop_el2_to_el1_and_jump(uint64_t entry_pa, uint64_t boot_args_pa);

#define rsr(r) ({ uint64_t _v; __asm__ volatile("mrs %0, " r : "=r"(_v)); _v; })

static void copy64(uintptr_t dst, uintptr_t src, uint64_t n)
{
	if ((dst | src) & 7UL) {
		volatile uint8_t *db = (volatile uint8_t *)dst;
		volatile const uint8_t *sb = (volatile const uint8_t *)src;
		for (uint64_t i = 0; i < n; i++)
			db[i] = sb[i];
		return;
	}
	volatile uint64_t *d = (volatile uint64_t *)dst;
	volatile const uint64_t *s = (volatile const uint64_t *)src;
	uint64_t words = n / 8;
	for (uint64_t i = 0; i < words; i++)
		d[i] = s[i];
	if (n & 7ULL) {
		volatile uint8_t *db = (volatile uint8_t *)(dst + words * 8);
		volatile const uint8_t *sb = (volatile const uint8_t *)(src + words * 8);
		for (uint64_t i = 0; i < (n & 7ULL); i++)
			db[i] = sb[i];
	}
}

static void zero64(uintptr_t dst, uint64_t n)
{
	if (dst & 7UL) {
		volatile uint8_t *db = (volatile uint8_t *)dst;
		for (uint64_t i = 0; i < n; i++)
			db[i] = 0;
		return;
	}
	volatile uint64_t *d = (volatile uint64_t *)dst;
	uint64_t words = n / 8;
	for (uint64_t i = 0; i < words; i++)
		d[i] = 0;
	if (n & 7ULL) {
		volatile uint8_t *db = (volatile uint8_t *)(dst + words * 8);
		for (uint64_t i = 0; i < (n & 7ULL); i++)
			db[i] = 0;
	}
}

static void copy_cstr(char *dst, const char *src, unsigned max_len)
{
	unsigned i = 0;
	for (; i + 1 < max_len && src[i]; i++)
		dst[i] = src[i];
	dst[i] = 0;
}

static int magic_ok(const char *m)
{
	static const char want[] = "SWEETXNU";
	for (int i = 0; i < 8; i++)
		if (m[i] != want[i])
			return 0;
	return 1;
}

/* Compare fixed-width 32-byte NUL-padded ADT property name */
static int adt_prop_eq(uintptr_t p, const char *want)
{
	const volatile char *s = (const volatile char *)p;
	for (unsigned i = 0; i < 32; i++) {
		char w = want[i];
		char c = s[i];
		if (w != c)
			return 0;
		if (w == 0)
			return 1;
	}
	return 1;
}

/* Compare NUL-terminated ADT string value of length plen */
static int adt_val_eq(uintptr_t val, uint32_t plen, const char *want)
{
	const volatile char *s = (const volatile char *)val;
	uint32_t i = 0;
	while (want[i]) {
		if (i >= plen || s[i] != want[i])
			return 0;
		i++;
	}
	return i < plen && s[i] == 0;
}

struct adt_walk_ctx {
	uintptr_t end;
	int do_patch_fb;
	uint64_t fb_pa;
	uint64_t fb_sz;
	uint32_t fb_stride;
	int fb_found;
	int fb_patched;
	uint64_t pram_base;
	uint64_t pram_size;
};

/*
 * Walk little-endian Apple Device Tree (ADT) using strictly 4-byte aligned
 * volatile uint32_t accesses (safe before MMU enable).
 */
static int adt_walk_node(uintptr_t *cur, int depth, struct adt_walk_ctx *ctx)
{
	if (depth > 12 || *cur + 8 > ctx->end || (*cur & 3UL))
		return -1;

	uint32_t nprops = *(volatile const uint32_t *)(*cur);
	uint32_t nchildren = *(volatile const uint32_t *)(*cur + 4);
	uintptr_t off = *cur + 8;

	if (nprops > 256 || nchildren > 256)
		return -1;

	uintptr_t name_val = 0;
	uint32_t name_len = 0;
	uintptr_t reg_val = 0;
	uint32_t reg_len = 0;
	uintptr_t stride_val = 0;
	uint32_t stride_len = 0;

	for (uint32_t i = 0; i < nprops; i++) {
		if (off + 36 > ctx->end)
			return -1;
		uint32_t raw_sz = *(volatile const uint32_t *)(off + 32);
		uint32_t plen = raw_sz & 0x7fffffffU;
		uint32_t pad_len = (plen + 3U) & ~3U;
		uintptr_t pval = off + 36;
		if (plen > (4U << 20) || pval + pad_len > ctx->end)
			return -1;

		if (adt_prop_eq(off, "name")) {
			name_val = pval;
			name_len = plen;
		} else if (adt_prop_eq(off, "reg")) {
			reg_val = pval;
			reg_len = plen;
		} else if (adt_prop_eq(off, "stride")) {
			stride_val = pval;
			stride_len = plen;
		}
		off = pval + pad_len;
	}

	if (name_val && reg_val && reg_len == 16) {
		if (adt_val_eq(name_val, name_len, "sweet-fbcon")) {
			ctx->fb_found++;
			if (ctx->do_patch_fb) {
				volatile uint32_t *r32 = (volatile uint32_t *)reg_val;
				r32[0] = (uint32_t)ctx->fb_pa;
				r32[1] = (uint32_t)(ctx->fb_pa >> 32);
				r32[2] = (uint32_t)ctx->fb_sz;
				r32[3] = (uint32_t)(ctx->fb_sz >> 32);
				if (stride_val && stride_len == 4 && ctx->fb_stride)
					*(volatile uint32_t *)stride_val = ctx->fb_stride;
				ctx->fb_patched++;
			}
		} else if (adt_val_eq(name_val, name_len, "pram")) {
			volatile const uint32_t *r32 = (volatile const uint32_t *)reg_val;
			ctx->pram_base = ((uint64_t)r32[1] << 32) | r32[0];
			ctx->pram_size = ((uint64_t)r32[3] << 32) | r32[2];
		}
	}

	*cur = off;
	for (uint32_t c = 0; c < nchildren; c++) {
		if (adt_walk_node(cur, depth + 1, ctx) < 0)
			return -1;
	}
	return 0;
}

static int ranges_overlap(uint64_t a_base, uint64_t a_size, uint64_t b_base, uint64_t b_size)
{
	if (!a_size || !b_size)
		return 0;
	uint64_t a_end = a_base + a_size;
	uint64_t b_end = b_base + b_size;
	return (a_base < b_end) && (b_base < a_end);
}

static void set_conflict(struct loader_conflict *c, const char *reason, const char *name,
			 uint64_t x_base, uint64_t x_size, uint64_t r_base, uint64_t r_size)
{
	if (!c)
		return;
	copy_cstr(c->reason, reason, sizeof(c->reason));
	copy_cstr(c->rsv_name, name, sizeof(c->rsv_name));
	c->xnu_base = x_base;
	c->xnu_size = x_size;
	c->rsv_base = r_base;
	c->rsv_size = r_size;
}

int loader_has_payload(const struct eos_fdt_info *fi)
{
	uintptr_t emb = ((uintptr_t)_end + 0xfffUL) & ~0xfffUL;
	if (magic_ok((const char *)emb))
		return 1;
	if (fi && fi->initrd_end > fi->initrd_start + 64) {
		for (uintptr_t a = (uintptr_t)fi->initrd_start; a + 8 <= (uintptr_t)fi->initrd_end; a++)
			if (magic_ok((const char *)a))
				return 1;
	}
	return 0;
}

const char *loader_boot_eos(uintptr_t dtb_pa, const struct eos_fdt_info *fi,
			    uintptr_t fb_pa, uint32_t fb_sz, uint32_t fb_stride,
			    struct loader_conflict *conflict)
{
	if (conflict) {
		for (unsigned i = 0; i < sizeof(*conflict); i++)
			((volatile uint8_t *)conflict)[i] = 0;
	}

	uintptr_t emb = ((uintptr_t)_end + 0xfffUL) & ~0xfffUL;
	uintptr_t rd_start = 0, rd_end = 0;
	int is_embedded = 0;

	if (magic_ok((const char *)emb)) {
		const struct payload *ep = (const struct payload *)emb;
		if (ep->version != 1 || ep->nsegs == 0 || ep->nsegs > 64 ||
		    (ep->adt_off & 7) || ep->adt_size < 64 || ep->adt_size > (4ULL << 20))
			return "bad embedded payload header";
		uint64_t psize = (ep->adt_off + ep->adt_size + 0xfULL) & ~0xfULL;
		rd_start = emb;
		rd_end = emb + (uintptr_t)psize;
		is_embedded = 1;
		con_range("PAYLOAD (EMB)", rd_start, psize, GREEN);
	} else if (fi && fi->initrd_end > fi->initrd_start + 64) {
		uintptr_t hit = 0;
		for (uintptr_t a = (uintptr_t)fi->initrd_start; a + 8 <= (uintptr_t)fi->initrd_end; a++) {
			if (magic_ok((const char *)a)) {
				hit = a;
				break;
			}
		}
		if (!hit)
			return "no SWEETXNU payload";
		rd_start = hit;
		rd_end = (uintptr_t)fi->initrd_end;
		if (rd_start & 7UL) {
			uintptr_t dst = ((uintptr_t)fi->initrd_start + 7UL) & ~7UL;
			volatile uint8_t *d = (volatile uint8_t *)dst;
			volatile const uint8_t *s = (volatile const uint8_t *)hit;
			for (uint64_t i = 0; i < rd_end - hit; i++)
				d[i] = s[i];
			rd_end = dst + (rd_end - hit);
			rd_start = dst;
		}
		con_range("PAYLOAD (RD)", rd_start, rd_end - rd_start, GREEN);
	} else {
		return "no SWEETXNU payload";
	}

	const struct payload *p = (const struct payload *)rd_start;
	if (p->version != 1 || (p->adt_off & 7) || (rd_start & 7UL) ||
	    p->nsegs == 0 || p->nsegs > 64)
		return "bad payload header";

	/* Pre-scan ADT in payload to verify structure and include /pram in footprint */
	struct adt_walk_ctx pre = {
		.end = rd_start + (uintptr_t)p->adt_off + (uintptr_t)p->adt_size,
		.do_patch_fb = 0,
	};
	uintptr_t adt_src_cur = rd_start + (uintptr_t)p->adt_off;
	if (adt_walk_node(&adt_src_cur, 0, &pre) < 0)
		return "corrupt ADT in payload";

	uint64_t xnu_base = p->phys_base;
	uint64_t xnu_end = p->phys_base + p->mem_size;
	if (pre.pram_size > 0) {
		if (pre.pram_base < xnu_base)
			xnu_base = pre.pram_base;
		if (pre.pram_base + pre.pram_size > xnu_end)
			xnu_end = pre.pram_base + pre.pram_size;
	}
	uint64_t xnu_size = xnu_end - xnu_base;
	con_range("XNU TARGET", xnu_base, xnu_size, CYAN);

	/* 1. Verify [xnu_base .. xnu_end) fits inside /memory when FDT provides /memory */
	if (fi && fi->n_mem > 0) {
		/* Walk contiguous /memory banks covering [xnu_base .. xnu_end) */
		uint64_t cov = xnu_base;
		for (int pass = 0; pass < fi->n_mem && cov < xnu_end; pass++) {
			for (int m = 0; m < fi->n_mem; m++) {
				uint64_t mb = fi->mem[m].base;
				uint64_t me = mb + fi->mem[m].size;
				if (mb <= cov && me > cov)
					cov = me;
			}
		}
		if (cov < xnu_end) {
			set_conflict(conflict, "OUTSIDE /memory DRAM", "dram-bounds",
				     xnu_base, xnu_size, fi->mem[0].base, fi->mem[0].size);
			return "target outside /memory";
		}
	}

	/* 2. Verify no overlap with running shim + embedded payload */
	uint64_t shim_base = (uintptr_t)_head;
	uint64_t shim_end = is_embedded ? rd_end : (uintptr_t)_end;
	if (ranges_overlap(xnu_base, xnu_size, shim_base, shim_end - shim_base)) {
		set_conflict(conflict, "OVERLAPS RUNNING SHIM", "eos-shim+payload",
			     xnu_base, xnu_size, shim_base, shim_end - shim_base);
		return "target overlaps shim";
	}
	if (!is_embedded && ranges_overlap(xnu_base, xnu_size, rd_start, rd_end - rd_start)) {
		set_conflict(conflict, "OVERLAPS INITRD", "initrd-payload",
			     xnu_base, xnu_size, rd_start, rd_end - rd_start);
		return "target overlaps initrd";
	}

	/* 3. Verify no overlap with live FDT */
	if (dtb_pa && fi && fi->valid) {
		uint64_t fdt_lo = dtb_pa & ~0xfffULL;
		uint64_t fdt_hi = (dtb_pa + fi->total_size + 0xfffULL) & ~0xfffULL;
		if (ranges_overlap(xnu_base, xnu_size, fdt_lo, fdt_hi - fdt_lo)) {
			set_conflict(conflict, "OVERLAPS LIVE FDT", "live-fdt",
				     xnu_base, xnu_size, fdt_lo, fdt_hi - fdt_lo);
			return "target overlaps live FDT";
		}
	}

	/* 4. Verify no overlap with active LK splash framebuffer */
	uint32_t row_bytes = (fb_stride >= (uint32_t)(FB_W * 4)) ? fb_stride : (uint32_t)(FB_W * 4);
	uint64_t real_fb_sz = fb_sz ? fb_sz : ((uint64_t)row_bytes * FB_H);
	real_fb_sz = (real_fb_sz + 0xfffULL) & ~0xfffULL;
	if (fb_pa && ranges_overlap(xnu_base, xnu_size, fb_pa, real_fb_sz)) {
		set_conflict(conflict, "OVERLAPS FRAMEBUFFER", "videolfb",
			     xnu_base, xnu_size, fb_pa, real_fb_sz);
		return "target overlaps framebuffer";
	}

	/* 5. Verify no overlap with any non-reusable mblock-* / reserved-memory region */
	if (fi) {
		for (int i = 0; i < fi->n_rsv; i++) {
			const struct rsv_range *r = &fi->rsv[i];
			if (r->reusable || r->size == 0)
				continue;
			if (ranges_overlap(xnu_base, xnu_size, r->base, r->size)) {
				set_conflict(conflict, "OVERLAPS RESERVED MBLOCK", r->name,
					     xnu_base, xnu_size, r->base, r->size);
				return "target overlaps reserved mblock";
			}
		}
	}

	/* Memory window is verified clean! Copy Mach-O + RAMDisk segments. */
	uint64_t pa_of_va_base = p->phys_base - p->virt_base;
	for (uint32_t i = 0; i < p->nsegs; i++) {
		const struct payload_seg *s = &p->segs[i];
		uintptr_t dst = (uintptr_t)(s->vmaddr + pa_of_va_base);
		copy64(dst, rd_start + (uintptr_t)s->file_off, s->file_size);
		uint64_t aligned_fsize = (s->file_size + 7ULL) & ~7ULL;
		if (s->vmsize > aligned_fsize)
			zero64(dst + (uintptr_t)aligned_fsize, s->vmsize - aligned_fsize);
	}

	/* Copy ADT right behind kernel/RAMDisk and dynamically patch /sweet-fbcon reg */
	uintptr_t adt_pa = (uintptr_t)(p->kernel_end + pa_of_va_base);
	copy64(adt_pa, rd_start + (uintptr_t)p->adt_off, p->adt_size);

	struct adt_walk_ctx patch_ctx = {
		.end = adt_pa + (uintptr_t)p->adt_size,
		.do_patch_fb = 1,
		.fb_pa = fb_pa,
		.fb_sz = real_fb_sz,
		.fb_stride = row_bytes,
	};
	uintptr_t adt_cur = adt_pa;
	if (adt_walk_node(&adt_cur, 0, &patch_ctx) < 0 || patch_ctx.fb_patched == 0)
		return "failed to patch /sweet-fbcon in ADT";

	con_range("ADT /sweet-fbcon", fb_pa, real_fb_sz, GREEN);

	/* Populate XNU boot_args with live Video.v_baseAddr */
	uintptr_t ba_pa = (adt_pa + (uintptr_t)p->adt_size + PAGE_16K - 1) & ~(PAGE_16K - 1);
	uintptr_t top = ba_pa + PAGE_16K;
	if (top > p->phys_base + p->mem_size)
		return "kernel+ramdisk exceeds mem_size";

	zero64(ba_pa, PAGE_16K);
	volatile struct boot_args *ba = (volatile struct boot_args *)ba_pa;
	ba->Revision = 2;
	ba->Version = 2;
	ba->virtBase = p->virt_base;
	ba->physBase = p->phys_base;
	ba->memSize = p->mem_size;
	ba->topOfKernelData = top;
	ba->Video.v_baseAddr = fb_pa;
	ba->Video.v_display = 1;
	ba->Video.v_rowBytes = row_bytes;
	ba->Video.v_width = FB_W;
	ba->Video.v_height = FB_H;
	ba->Video.v_depth = 32;
	ba->deviceTreeP = adt_pa - pa_of_va_base;	/* kernel VA */
	ba->deviceTreeLength = (uint32_t)p->adt_size;
	for (int i = 0; i < BOOT_LINE_LENGTH; i++)
		ba->CommandLine[i] = p->cmdline[i];
	ba->memSizeActual = p->mem_size;

	uintptr_t entry_pa = (uintptr_t)(p->entry_va + pa_of_va_base);
	uint64_t cur_el = (rsr("CurrentEL") >> 2) & 3;
	con_hex2("BOOT_ARGS", "pa=", (uint32_t)ba_pa, "top=", (uint32_t)top);
	con_hex("XNU ENTRY PA", entry_pa);
	con_str_color("STATUS",
		      (cur_el == 2) ? "EL2->EL1 ERET TO XNU EOS-4K..." :
				      "EL1 JUMPING TO XNU EOS-4K...",
		      GREEN);

	drop_el2_to_el1_and_jump(entry_pa, ba_pa);
	return "xnu returned";
}
