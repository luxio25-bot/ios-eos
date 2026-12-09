/*
 * Read-only Flattened Device Tree scanner for MediaTek Little Kernel (MT6768).
 * Parses:
 *   - /chosen: bootargs (lcm=...), atag,videolfb (live MT6768 LK little-endian
 *              struct tag_videolfb), atag,videolfb-fb_base_{l,h} (DTBO/QEMU),
 *              linux,initrd-{start,end}
 *   - /memory (or /memory@*): reg = <addr_hi addr_lo size_hi size_lo>...
 *   - /reserved-memory/<child>: reg = <addr_hi addr_lo size_hi size_lo>, no-map, reusable
 * Big-endian FDT tokens + little-endian ATAG blob; strictly 4-byte aligned reads for MMU-off.
 */
#include "fdt.h"

#define FDT_MAGIC	0xd00dfeedU
#define FDT_BEGIN_NODE	1U
#define FDT_END_NODE	2U
#define FDT_PROP	3U
#define FDT_NOP		4U
#define FDT_END		9U

static uint32_t le32(uintptr_t a)
{
	return *(volatile const uint32_t *)a;
}

static uint32_t be32(uintptr_t a)
{
	return __builtin_bswap32(*(volatile const uint32_t *)a);
}

static uint64_t be64(uintptr_t a)
{
	return ((uint64_t)be32(a) << 32) | be32(a + 4);
}

static int streq(const char *a, const char *b)
{
	while (*a && *a == *b)
		a++, b++;
	return *a == *b;
}

static int starts_with(const char *s, const char *prefix)
{
	while (*prefix) {
		if (*s++ != *prefix++)
			return 0;
	}
	return 1;
}

/* Check whether an FDT NUL-separated stringlist [val .. val+len) contains want */
static int strlist_contains(uintptr_t val, uint32_t len, const char *want)
{
	const char *buf = (const char *)val;
	uint32_t i = 0;
	while (i < len) {
		uint32_t j = 0;
		while (i + j < len && buf[i + j] && want[j] && buf[i + j] == want[j])
			j++;
		if (want[j] == 0 && (i + j == len || buf[i + j] == 0))
			return 1;
		while (i < len && buf[i] != 0)
			i++;
		i++;
	}
	return 0;
}

static int contains_str(const char *s, const char *sub)
{
	if (!*sub)
		return 1;
	for (; *s; s++) {
		const char *a = s, *b = sub;
		while (*a && *b && *a == *b)
			a++, b++;
		if (!*b)
			return 1;
	}
	return 0;
}

/* Copy bounded non-necessarily-NUL-terminated byte range [src .. src+len) */
static void copy_bytes_str(char *dst, uintptr_t src, uint32_t len, unsigned max_len)
{
	const volatile char *s = (const volatile char *)src;
	unsigned i = 0;
	for (; i + 1 < max_len && i < len && s[i]; i++)
		dst[i] = s[i];
	dst[i] = 0;
}

static void copy_str(char *dst, const char *src, unsigned max_len)
{
	unsigned i = 0;
	for (; i + 1 < max_len && src[i]; i++)
		dst[i] = src[i];
	dst[i] = 0;
}

static int is_space(char c)
{
	return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

/*
 * Extract `lcm=<value>` (or fallback `androidboot.lcm=<value>`) from /chosen/bootargs
 * on a strict whitespace token boundary so `islcm=...` never false-matches.
 */
static int extract_bootargs_lcm(uintptr_t val, uint32_t len, char *dst, unsigned max_len)
{
	const char *buf = (const char *)val;
	uint32_t i = 0;
	while (i < len && buf[i]) {
		while (i < len && buf[i] && is_space(buf[i]))
			i++;
		uint32_t tok = i;
		while (i < len && buf[i] && !is_space(buf[i]))
			i++;
		uint32_t tlen = i - tok;
		uint32_t voff = 0;
		if (tlen > 4 && starts_with(buf + tok, "lcm=")) {
			voff = 4;
		} else if (tlen > 16 && starts_with(buf + tok, "androidboot.lcm=")) {
			voff = 16;
		}
		if (voff) {
			uint32_t vlen = tlen - voff;
			unsigned n = 0;
			for (; n + 1 < max_len && n < vlen; n++)
				dst[n] = buf[tok + voff + n];
			dst[n] = 0;
			if (voff == 4)
				return 1;
		}
	}
	return dst[0] != 0;
}

/* Shorten "mblock-15-framebuffer" -> "mb15-framebuffer" so 15 chars show the tag */
static void format_rsv_name(char *dst, const char *src, unsigned max_len)
{
	if (starts_with(src, "mblock-")) {
		dst[0] = 'm';
		dst[1] = 'b';
		copy_str(dst + 2, src + 7, max_len - 2);
	} else if (starts_with(src, "reserve-memory-")) {
		copy_str(dst, src + 15, max_len);
	} else {
		copy_str(dst, src, max_len);
	}
}

static uintptr_t align4(uintptr_t a)
{
	return (a + 3UL) & ~3UL;
}

static uintptr_t skip_str(uintptr_t p)
{
	while (*(volatile const char *)p)
		p++;
	return p + 1;
}

static uint64_t read_num(uintptr_t val, uint32_t len)
{
	if (len == 4)
		return be32(val);
	if (len >= 8)
		return be64(val);
	return 0;
}

void fdt_scan_eos(uintptr_t fdt, struct eos_fdt_info *info)
{
	/* zero info without libc memset */
	for (unsigned i = 0; i < sizeof(*info); i++)
		((volatile uint8_t *)info)[i] = 0;

	if (!fdt || (fdt & 3UL) || be32(fdt) != FDT_MAGIC)
		return;

	uint32_t totalsize = be32(fdt + 4);
	uint32_t off_struct = be32(fdt + 8);
	uint32_t off_strings = be32(fdt + 12);
	if (totalsize < 64 || totalsize > (16U << 20) ||
	    off_struct >= totalsize || (off_struct & 3U) || off_strings >= totalsize)
		return;

	info->valid = 1;
	info->total_size = totalsize;

	/* Also record FDT header mem_rsvmap entries if non-zero */
	uint32_t off_rsvmap = be32(fdt + 16);
	if (off_rsvmap + 16 <= totalsize && !(off_rsvmap & 3U)) {
		for (uintptr_t r = fdt + off_rsvmap; r + 16 <= fdt + totalsize; r += 16) {
			uint64_t addr = be64(r), sz = be64(r + 8);
			if (!addr && !sz)
				break;
			if (info->n_rsv < MAX_RSV_RANGES) {
				struct rsv_range *e = &info->rsv[info->n_rsv++];
				copy_str(e->name, "fdt-rsvmap", sizeof(e->name));
				e->base = addr;
				e->size = sz;
				e->no_map = 1;
			}
		}
	}

	uintptr_t p = fdt + off_struct;
	uintptr_t end = fdt + totalsize;
	uintptr_t strings = fdt + off_strings;

	int depth = 0;
	int in_chosen = 0, in_memory = 0, in_rsv_parent = 0, in_rsv_child = 0;
	int d2_mmio_kind = 0, d2_has_reg = 0;
	uint64_t d2_reg_base = 0, d2_reg_size = 0;
	uint32_t root_ac = 2, root_sc = 2;
	uint32_t rsv_ac = 2, rsv_sc = 2;
	uint64_t blob_fb_base = 0, rsv_fb_base = 0;
	uint32_t blob_fb_size = 0, blob_fb_fps = 0, blob_fb_inited = 0;
	uint32_t rsv_fb_size = 0;
	uint32_t cell_fb_lo = 0, cell_fb_hi = 0, cell_fb_size = 0, cell_fb_fps = 0, cell_fb_inited = 0;
	int got_blob_fb = 0, got_rsv_fb = 0, got_cell_fb = 0;
	int got_bootargs_lcm = 0, got_blob_lcm = 0;
	struct rsv_range cur_rsv;
	int cur_rsv_has_reg = 0, cur_rsv_is_fb = 0;

	while (p + 4 <= end) {
		uint32_t tok = be32(p);
		p += 4;
		if (tok == FDT_BEGIN_NODE) {
			const char *name = (const char *)p;
			depth++;
			if (depth == 2) {
				in_chosen = streq(name, "chosen") || starts_with(name, "chosen@");
				in_memory = streq(name, "memory") || starts_with(name, "memory@");
				in_rsv_parent = streq(name, "reserved-memory");
				d2_mmio_kind = 0;
				d2_has_reg = 0;
				d2_reg_base = 0;
				d2_reg_size = 0;
			} else if (depth == 3 && in_rsv_parent) {
				in_rsv_child = 1;
				for (unsigned i = 0; i < sizeof(cur_rsv); i++)
					((uint8_t *)&cur_rsv)[i] = 0;
				format_rsv_name(cur_rsv.name, name, sizeof(cur_rsv.name));
				cur_rsv_has_reg = 0;
				cur_rsv_is_fb = contains_str(name, "framebuffer");
			}
			p = align4(skip_str(p));
		} else if (tok == FDT_END_NODE) {
			if (depth == 3 && in_rsv_child) {
				if (cur_rsv_has_reg && cur_rsv.size > 0) {
					if (cur_rsv_is_fb && cur_rsv.base != 0 && !got_rsv_fb) {
						rsv_fb_base = cur_rsv.base;
						rsv_fb_size = (uint32_t)cur_rsv.size;
						got_rsv_fb = 1;
					}
					if (info->n_rsv < MAX_RSV_RANGES)
						info->rsv[info->n_rsv++] = cur_rsv;
				}
				in_rsv_child = 0;
			} else if (depth == 2) {
				if (d2_mmio_kind && d2_has_reg && d2_reg_base != 0 && d2_reg_size >= 4) {
					if (d2_mmio_kind == 1) {
						info->toprgu_base = d2_reg_base;
						info->toprgu_size = d2_reg_size;
					} else if (d2_mmio_kind == 2) {
						info->mmsys_base = d2_reg_base;
						info->mmsys_size = d2_reg_size;
					} else if (d2_mmio_kind == 3) {
						info->ovl0_base = d2_reg_base;
						info->ovl0_size = d2_reg_size;
					} else if (d2_mmio_kind == 4) {
						info->ovl0_2l_base = d2_reg_base;
						info->ovl0_2l_size = d2_reg_size;
					} else if (d2_mmio_kind == 5) {
						info->dsi0_base = d2_reg_base;
						info->dsi0_size = d2_reg_size;
					} else if (d2_mmio_kind == 6) {
						info->kp_base = d2_reg_base;
						info->kp_size = d2_reg_size;
					}
				}
				in_chosen = 0;
				in_memory = 0;
				in_rsv_parent = 0;
				d2_mmio_kind = 0;
				d2_has_reg = 0;
			}
			depth--;
			if (depth <= 0)
				break;
		} else if (tok == FDT_PROP) {
			if (p + 8 > end)
				break;
			uint32_t len = be32(p), nameoff = be32(p + 4);
			uintptr_t val = p + 8;
			if (val + len > end)
				break;
			const char *pname = (const char *)(strings + nameoff);

			if (depth == 1) {
				if (streq(pname, "#address-cells") && len == 4)
					root_ac = be32(val);
				else if (streq(pname, "#size-cells") && len == 4)
					root_sc = be32(val);
			} else if (depth == 2 && in_chosen) {
				if (streq(pname, "atag,videolfb") && len >= 20) {
					/*
					 * MT6768 lk.img target_atag_videolfb() (0x4c404bcc) writes a
					 * packed little-endian payload directly (no tag_header):
					 *   +0x00: u64 fb_base (fb_addr_pa_k = Buffer #0)
					 *   +0x08: u32 islcmfound (1)
					 *   +0x0c: u32 fps (e.g. 6000)
					 *   +0x10: u32 vram (DISP_GetVRamSize = 3 buffers + DAL)
					 *   +0x14: char lcmname[]
					 * Defensively strip an 8-byte ATAG_VIDEOLFB header (0x54410008)
					 * if a 32-bit ATAG-style blob is ever encountered.
					 */
					uintptr_t bval = val;
					uint32_t blen = len;
					if (blen >= 28 && le32(bval + 4) == 0x54410008U) {
						bval += 8;
						blen -= 8;
					}
					uint64_t b = ((uint64_t)le32(bval + 4) << 32) | le32(bval);
					if (b != 0) {
						blob_fb_base = b;
						blob_fb_inited = le32(bval + 8);
						blob_fb_fps = le32(bval + 12);
						blob_fb_size = le32(bval + 16);
						got_blob_fb = 1;
					}
					if (blen > 20 && !got_bootargs_lcm) {
						copy_bytes_str(info->lcm_name, bval + 20, blen - 20,
							       sizeof(info->lcm_name));
						if (info->lcm_name[0])
							got_blob_lcm = 1;
					}
				} else if (streq(pname, "atag,videolfb-fb_base_l") && len == 4) {
					cell_fb_lo = be32(val);
					got_cell_fb = 1;
				} else if (streq(pname, "atag,videolfb-fb_base_h") && len == 4) {
					cell_fb_hi = be32(val);
				} else if (streq(pname, "atag,videolfb-vramSize") && len == 4) {
					cell_fb_size = be32(val);
				} else if (streq(pname, "atag,videolfb-fps") && len == 4) {
					cell_fb_fps = be32(val);
				} else if (streq(pname, "atag,videolfb-islcm_inited") && len == 4) {
					cell_fb_inited = be32(val);
				} else if (streq(pname, "bootargs") && len > 0) {
					if (extract_bootargs_lcm(val, len, info->lcm_name, sizeof(info->lcm_name)))
						got_bootargs_lcm = 1;
				} else if (streq(pname, "atag,videolfb-lcmname") && len > 0 &&
					   !got_bootargs_lcm && !got_blob_lcm) {
					copy_bytes_str(info->lcm_name, val, len, sizeof(info->lcm_name));
				} else if (streq(pname, "linux,initrd-start")) {
					info->initrd_start = read_num(val, len);
				} else if (streq(pname, "linux,initrd-end")) {
					info->initrd_end = read_num(val, len);
				}
			} else if (depth == 2 && in_memory && streq(pname, "reg")) {
				uint32_t stride = (root_ac + root_sc) * 4;
				for (uint32_t off = 0; stride && off + stride <= len; off += stride) {
					uint64_t b = root_ac == 2 ? be64(val + off) : be32(val + off);
					uint64_t s = root_sc == 2 ? be64(val + off + root_ac * 4)
								  : be32(val + off + root_ac * 4);
					if (s > 0 && info->n_mem < MAX_MEM_RANGES) {
						info->mem[info->n_mem].base = b;
						info->mem[info->n_mem].size = s;
						info->n_mem++;
					}
				}
			} else if (depth == 2 && in_rsv_parent) {
				if (streq(pname, "#address-cells") && len == 4)
					rsv_ac = be32(val);
				else if (streq(pname, "#size-cells") && len == 4)
					rsv_sc = be32(val);
			} else if (depth == 2) {
				if (streq(pname, "compatible")) {
					if (strlist_contains(val, len, "mediatek,toprgu"))
						d2_mmio_kind = 1;
					else if (strlist_contains(val, len, "mediatek,mmsys_config"))
						d2_mmio_kind = 2;
					else if (strlist_contains(val, len, "mediatek,disp_ovl0"))
						d2_mmio_kind = 3;
					else if (strlist_contains(val, len, "mediatek,disp_ovl0_2l"))
						d2_mmio_kind = 4;
					else if (strlist_contains(val, len, "mediatek,dsi0"))
						d2_mmio_kind = 5;
					else if (strlist_contains(val, len, "mediatek,kp"))
						d2_mmio_kind = 6;
				} else if (streq(pname, "reg")) {
					uint32_t stride = (root_ac + root_sc) * 4;
					if (stride && len >= stride) {
						d2_reg_base = root_ac == 2 ? be64(val) : be32(val);
						d2_reg_size = root_sc == 2 ? be64(val + root_ac * 4)
									   : be32(val + root_ac * 4);
						d2_has_reg = 1;
					}
				}
			} else if (depth == 3 && in_rsv_child) {
				if (streq(pname, "reg")) {
					uint32_t stride = (rsv_ac + rsv_sc) * 4;
					if (stride && len >= stride) {
						cur_rsv.base = rsv_ac == 2 ? be64(val) : be32(val);
						cur_rsv.size = rsv_sc == 2 ? be64(val + rsv_ac * 4)
									   : be32(val + rsv_ac * 4);
						cur_rsv_has_reg = 1;
					}
				} else if (streq(pname, "no-map")) {
					cur_rsv.no_map = 1;
				} else if (streq(pname, "reusable")) {
					cur_rsv.reusable = 1;
				}
			}
			p = align4(val + len);
		} else if (tok == FDT_NOP) {
			continue;
		} else {
			break;
		}
	}

	/*
	 * Framebuffer priority:
	 *  1. /chosen/atag,videolfb (live MT6768 LK struct tag_videolfb)
	 *  2. /reserved-memory/mblock-*-framebuffer (live MT6768 LK mblock node)
	 *  3. /chosen/atag,videolfb-fb_base_{l,h} (static DTBO placeholder or QEMU FDT)
	 */
	if (got_rsv_fb && rsv_fb_base != 0) {
		info->rsv_fb_base = rsv_fb_base;
		info->rsv_fb_size = rsv_fb_size;
	}

	if (got_blob_fb && blob_fb_base != 0) {
		info->fb_base = blob_fb_base;
		info->fb_size = blob_fb_size ? blob_fb_size : rsv_fb_size;
		info->fb_fps = blob_fb_fps;
		info->fb_inited = blob_fb_inited;
		info->fb_source = EOS_FB_ATAG_BLOB;
	} else if (got_rsv_fb && rsv_fb_base != 0) {
		info->fb_base = rsv_fb_base;
		info->fb_size = rsv_fb_size;
		info->fb_fps = cell_fb_fps;
		info->fb_inited = cell_fb_inited;
		info->fb_source = EOS_FB_RSV_MBLOCK;
	} else if (got_cell_fb) {
		info->fb_base = ((uint64_t)cell_fb_hi << 32) | cell_fb_lo;
		info->fb_size = cell_fb_size;
		info->fb_fps = cell_fb_fps;
		info->fb_inited = cell_fb_inited;
		if (info->fb_base != 0)
			info->fb_source = EOS_FB_ATAG_CELLS;
	}
}
