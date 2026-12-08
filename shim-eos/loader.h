#pragma once
#include <stdint.h>
#include "fdt.h"

struct loader_conflict {
	char reason[32];
	char rsv_name[24];
	uint64_t xnu_base;
	uint64_t xnu_size;
	uint64_t rsv_base;
	uint64_t rsv_size;
};

/* Returns 1 if an embedded or initrd SWEETXNU payload is present. */
int loader_has_payload(const struct eos_fdt_info *fi);

/*
 * Validate target memory against live FDT /memory + mblock-*, copy segments,
 * dynamically patch /sweet-fbcon in the ADT and boot_args->Video.v_baseAddr,
 * and jump to XNU.
 * Returns NULL only if it did not return (jumped to XNU); on error returns a
 * short static message and fills *conflict if a memory conflict occurred.
 */
const char *loader_boot_eos(uintptr_t dtb_pa, const struct eos_fdt_info *fi,
			    uintptr_t fb_pa, uint32_t fb_sz, uint32_t fb_stride,
			    struct loader_conflict *conflict);
