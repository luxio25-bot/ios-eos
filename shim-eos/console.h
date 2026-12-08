#pragma once
#include <stdint.h>

#define FB_FALLBACK	0x7e605000UL	/* dtbo_0.dts default atag,videolfb-fb_base_l */
#define FB_W		1080
#define FB_H		2400
#define FB_STRIDE_QEMU	(FB_W * 4)			/* 4320 B (unpadded QEMU test FB) */
#define FB_STRIDE_MTK	(((FB_W + 31) & ~31) * 4)	/* 4352 B (MT6768 OVL 32-px aligned pitch) */
#define FB_STRIDE	FB_STRIDE_QEMU

#define NAVY		0xff0a1828U
#define RED		0xff800000U
#define BLUE		0xff0000a0U
#define WHITE		0xffffffffU
#define YELLOW		0xffffff00U
#define GREEN		0xff00ff80U
#define CYAN		0xff00e0ffU
#define GRAY		0xffa0b0c0U

extern volatile uint32_t *con_fb;
extern uint32_t con_stride;

void con_set_fb(uintptr_t phys, uint32_t stride_bytes);
void con_clear(uint32_t bg);
void con_skip(void);
void con_title(const char *s);
void con_str(const char *label, const char *s);
void con_str_color(const char *label, const char *s, uint32_t fg);
void con_hex(const char *label, uint64_t v);
void con_hex2(const char *label, const char *a, uint32_t va, const char *b, uint32_t vb);
void con_range(const char *label, uint64_t base, uint64_t size, uint32_t fg);
