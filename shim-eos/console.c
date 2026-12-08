/*
 * Compact 2x text console on the MediaTek LK videolfb splash framebuffer.
 * With SCALE=2 on 1080x2400: 16x32 px glyphs -> 65 cols x 73 rows.
 * MMU is off (Device-nGnRnE), so keep 32-bit pixel writes strictly aligned.
 */
#include "console.h"
#include "font.h"

#define SCALE		2
#define CH_W		(8 * SCALE)
#define CH_H		(16 * SCALE)
#define MARGIN_X	20
#define MARGIN_Y	24
#define LABEL_COLS	16

volatile uint32_t *con_fb;
uint32_t con_stride = FB_STRIDE_MTK;
static uint32_t con_bg;
static int row;

void con_set_fb(uintptr_t phys, uint32_t stride_bytes)
{
	if (phys && !(phys & 3UL))
		con_fb = (volatile uint32_t *)phys;
	if (stride_bytes >= (uint32_t)(FB_W * 4) && stride_bytes <= 16384U && !(stride_bytes & 3U))
		con_stride = stride_bytes;
}

void con_clear(uint32_t bg)
{
	if (!con_fb)
		return;
	uint32_t row_words = con_stride / 4;
	for (int y = 0; y < FB_H; y++) {
		volatile uint32_t *line = con_fb + (uintptr_t)y * row_words;
		for (int x = 0; x < FB_W; x++)
			line[x] = bg;
	}
	con_bg = bg;
	row = 0;
}

static void put_char(int col, char ch, uint32_t fg)
{
	if (!con_fb)
		return;
	if (ch < 0x20 || ch > 0x7e)
		ch = '?';
	const unsigned char *g = font8x16[ch - 0x20];
	int x0 = MARGIN_X + col * CH_W, y0 = MARGIN_Y + row * CH_H;
	if (x0 + CH_W > FB_W || y0 + CH_H > FB_H)
		return;
	uint32_t row_words = con_stride / 4;
	for (int gy = 0; gy < 16; gy++)
		for (int gx = 0; gx < 8; gx++) {
			uint32_t c = (g[gy] & (0x80 >> gx)) ? fg : con_bg;
			for (int sy = 0; sy < SCALE; sy++) {
				volatile uint32_t *p = con_fb +
						       (uintptr_t)(y0 + gy * SCALE + sy) * row_words +
						       x0 + gx * SCALE;
				for (int sx = 0; sx < SCALE; sx++)
					p[sx] = c;
			}
		}
}

static int put_str(int col, const char *s, uint32_t fg)
{
	while (*s)
		put_char(col++, *s++, fg);
	return col;
}

static int put_str_max(int col, const char *s, int max_len, uint32_t fg)
{
	int n = 0;
	while (*s && n < max_len) {
		put_char(col++, *s++, fg);
		n++;
	}
	return col;
}

static void fmt_hex(char *buf, uint64_t v, int digits)
{
	static const char hex[] = "0123456789ABCDEF";
	for (int i = 0; i < digits; i++)
		buf[i] = hex[(v >> (4 * (digits - 1 - i))) & 0xf];
	buf[digits] = 0;
}

static int fmt_dec(char *buf, uint64_t v)
{
	char tmp[21];
	int n = 0, i = 0;
	if (v == 0) {
		buf[0] = '0';
		buf[1] = 0;
		return 1;
	}
	while (v > 0) {
		tmp[n++] = '0' + (char)(v % 10);
		v /= 10;
	}
	while (n > 0)
		buf[i++] = tmp[--n];
	buf[i] = 0;
	return i;
}

void con_skip(void)
{
	row++;
}

void con_title(const char *s)
{
	put_str(0, s, CYAN);
	row++;
}

void con_str_color(const char *label, const char *s, uint32_t fg)
{
	put_str_max(0, label, LABEL_COLS - 1, YELLOW);
	put_str(LABEL_COLS, s, fg);
	row++;
}

void con_str(const char *label, const char *s)
{
	con_str_color(label, s, WHITE);
}

void con_hex(const char *label, uint64_t v)
{
	char buf[19];
	buf[0] = '0';
	buf[1] = 'x';
	fmt_hex(buf + 2, v, 16);
	con_str(label, buf);
}

void con_hex2(const char *label, const char *a, uint32_t va, const char *b, uint32_t vb)
{
	char buf[9];
	int col = put_str_max(0, label, LABEL_COLS - 1, YELLOW);
	col = col < LABEL_COLS ? LABEL_COLS : col + 1;
	col = put_str(col, a, GRAY);
	fmt_hex(buf, va, 8);
	col = put_str(col, buf, WHITE);
	if (b) {
		col = put_str(col + 1, b, GRAY);
		fmt_hex(buf, vb, 8);
		put_str(col, buf, WHITE);
	}
	row++;
}

void con_range(const char *label, uint64_t base, uint64_t size, uint32_t fg)
{
	char h1[12], h2[12], dec[22];
	uint64_t end = size ? (base + size - 1) : base;
	int digits = (base >> 36) || (end >> 36) ? 10 : 9;

	put_str_max(0, label, LABEL_COLS - 1, YELLOW);
	int col = LABEL_COLS;
	fmt_hex(h1, base, digits);
	fmt_hex(h2, end, digits);
	col = put_str(col, h1, fg);
	col = put_str(col, "..", GRAY);
	col = put_str(col, h2, fg);
	col = put_str(col, " (", GRAY);
	if (size >= (1024ULL * 1024ULL) && ((size >> 20) > 0)) {
		fmt_dec(dec, size >> 20);
		col = put_str(col, dec, WHITE);
		col = put_str(col, "M)", GRAY);
	} else {
		fmt_dec(dec, size >> 10);
		col = put_str(col, dec, WHITE);
		col = put_str(col, "K)", GRAY);
	}
	row++;
}
