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

struct eos_fdt_info {
	int valid;
	uint32_t total_size;
	uint64_t fb_base;
	uint32_t fb_size;
	uint32_t fb_fps;
	uint32_t fb_inited;
	char lcm_name[48];
	uint64_t initrd_start;
	uint64_t initrd_end;
	uint64_t toprgu_base;
	uint64_t toprgu_size;
	int n_mem;
	struct mem_range mem[MAX_MEM_RANGES];
	int n_rsv;
	struct rsv_range rsv[MAX_RSV_RANGES];
};

void fdt_scan_eos(uintptr_t fdt, struct eos_fdt_info *info);
