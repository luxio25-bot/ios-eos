#pragma once
#include <stdint.h>

#define MAX_MEM_RANGES	8
#define MAX_RSV_RANGES	40

struct mem_range {
	uint64_t base;
	uint64_t size;
};

struct rsv_range {
	char name[24];
	uint64_t base;
	uint64_t size;
	int no_map;
	int reusable;
};

enum eos_fb_source {
	EOS_FB_NONE = 0,
	EOS_FB_ATAG_BLOB = 1,	/* /chosen/atag,videolfb (live LK binary struct) */
	EOS_FB_RSV_MBLOCK = 2,	/* /reserved-memory/mblock-*-framebuffer */
	EOS_FB_ATAG_CELLS = 3,	/* /chosen/atag,videolfb-fb_base_{l,h} (DTBO/QEMU) */
	EOS_FB_OVL_HW = 4,	/* live DISP_OVL0 / DISP_OVL0_2L L*_ADDR hardware scanout */
};

struct eos_fdt_info {
	int valid;
	uint32_t total_size;
	uint64_t fb_base;
	uint32_t fb_size;
	uint32_t fb_fps;
	uint32_t fb_inited;
	int fb_source;
	uint64_t rsv_fb_base;
	uint32_t rsv_fb_size;
	char lcm_name[64];
	uint64_t initrd_start;
	uint64_t initrd_end;
	uint64_t toprgu_base;
	uint64_t toprgu_size;
	uint64_t mmsys_base;
	uint64_t mmsys_size;
	uint64_t ovl0_base;
	uint64_t ovl0_size;
	uint64_t ovl0_2l_base;
	uint64_t ovl0_2l_size;
	uint64_t dsi0_base;
	uint64_t dsi0_size;
	uint64_t kp_base;
	uint64_t kp_size;
	int n_mem;
	struct mem_range mem[MAX_MEM_RANGES];
	int n_rsv;
	struct rsv_range rsv[MAX_RSV_RANGES];
};

void fdt_scan_eos(uintptr_t fdt, struct eos_fdt_info *info);
