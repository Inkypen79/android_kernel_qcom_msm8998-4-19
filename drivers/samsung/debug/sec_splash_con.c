// SPDX-License-Identifier: GPL-2.0
/*
 * drivers/samsung/debug/sec_splash_con.c
 *
 * Bring-up early console that draws the kernel log onto the bootloader's
 * splash framebuffer.
 *
 * The bootloader leaves the display running ("continuous splash"),
 * scanning out the buffer at the splash address until a display driver
 * reprograms it, so anything written there shows on the panel at once.
 * This needs no RAM to survive a reset and no help from the bootloader,
 * and it shows whether the kernel starts at all: a black band appears at
 * the top of the splash as soon as the console is set up.
 *
 *   earlycon=splashfb,0x9d600000 keep_bootcon ignore_loglevel
 *
 * Options after the address (any order, no separator needed):
 *   24   framebuffer is 24 bpp (default 32 bpp)
 *   x2   double-size text
 * e.g. earlycon=splashfb,0x9d600000,24x2
 *
 * The panel is 2560 pixels wide; the band covers the first 1.5 MiB of the
 * buffer (six early_ioremap() slots of 256 KiB). Lines are written top to
 * bottom and wrap around; '>' marks the line being written.
 *
 * keep_bootcon keeps it running after the first real console registers.
 * It stops at late_initcall_sync, before the splash memory can be handed
 * back to the page allocator.
 */
#define pr_fmt(fmt) "splashfb: " fmt

#include <linux/console.h>
#include <linux/font.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/serial_core.h>
#include <linux/sizes.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <asm/early_ioremap.h>

#define FB_WIDTH	2560
#define SLOT_SIZE	SZ_256K
#define NR_SLOTS	6
#define BAND_BYTES	(NR_SLOTS * SLOT_SIZE)

#define FG32		0xffffffff	/* white */
#define BG32		0xff000000	/* black, opaque */

static void __iomem *slot[NR_SLOTS];
static phys_addr_t fb_base;
static unsigned int bpp_bytes = 4, stride, scale = 1;
static unsigned int rows, cols, cur_row, cur_col;
static const struct font_desc *font;
static bool stopped;
static DEFINE_RAW_SPINLOCK(splash_lock);

/* the band is mapped as separate 256 KiB slots; translate a byte offset */
static inline void __iomem *fb_addr(unsigned int off)
{
	return slot[off / SLOT_SIZE] + (off % SLOT_SIZE);
}

static void put_pixel(unsigned int x, unsigned int y, bool on)
{
	unsigned int off = y * stride + x * bpp_bytes;

	if (bpp_bytes == 4) {
		writel_relaxed(on ? FG32 : BG32, fb_addr(off));
	} else {
		u8 v = on ? 0xff : 0x00;

		writeb_relaxed(v, fb_addr(off));
		writeb_relaxed(v, fb_addr(off + 1));
		writeb_relaxed(v, fb_addr(off + 2));
	}
}

static void draw_char(unsigned int col, unsigned int row, unsigned char c)
{
	const u8 *glyph = (const u8 *)font->data + c * font->height;
	unsigned int gx, gy, sx, sy;
	unsigned int x0 = col * font->width * scale;
	unsigned int y0 = row * font->height * scale;

	for (gy = 0; gy < font->height; gy++) {
		u8 bits = glyph[gy];

		for (gx = 0; gx < font->width; gx++) {
			bool on = bits & (0x80 >> gx);

			for (sy = 0; sy < scale; sy++)
				for (sx = 0; sx < scale; sx++)
					put_pixel(x0 + gx * scale + sx,
						  y0 + gy * scale + sy, on);
		}
	}
}

static void clear_row(unsigned int row)
{
	unsigned int y0 = row * font->height * scale;
	unsigned int h = font->height * scale;
	unsigned int y, off, end;

	for (y = y0; y < y0 + h; y++) {
		off = y * stride;
		end = off + FB_WIDTH * bpp_bytes;
		if (bpp_bytes == 4) {
			for (; off < end; off += 4)
				writel_relaxed(BG32, fb_addr(off));
		} else {
			for (; off < end; off++)
				writeb_relaxed(0, fb_addr(off));
		}
	}
}

static void new_line(void)
{
	draw_char(0, cur_row, ' ');		/* old marker */
	cur_row = (cur_row + 1) % rows;
	cur_col = 1;
	clear_row(cur_row);
	draw_char(0, cur_row, '>');		/* current line */
}

static void splash_write(struct console *con, const char *s,
			 unsigned int count)
{
	unsigned long flags;
	unsigned int i;

	raw_spin_lock_irqsave(&splash_lock, flags);
	if (stopped)
		goto out;
	for (i = 0; i < count; i++) {
		unsigned char c = s[i];

		if (c == '\n') {
			new_line();
			continue;
		}
		if (c == '\r')
			continue;
		if (cur_col < cols)
			draw_char(cur_col++, cur_row, c < 0x20 ? '?' : c);
	}
out:
	raw_spin_unlock_irqrestore(&splash_lock, flags);
}

static int __init splash_setup(struct earlycon_device *dev, const char *opt)
{
	unsigned int i;

	fb_base = dev->port.mapbase;
	if (!fb_base || offset_in_page(fb_base))
		return -EINVAL;

	if (strstr(dev->options, "24"))
		bpp_bytes = 3;
	if (strstr(dev->options, "x2"))
		scale = 2;
	stride = FB_WIDTH * bpp_bytes;

	font = &font_vga_8x16;
	cols = FB_WIDTH / (font->width * scale);
	rows = BAND_BYTES / stride / (font->height * scale);

	for (i = 0; i < NR_SLOTS; i++) {
		slot[i] = early_ioremap(fb_base + i * SLOT_SIZE, SLOT_SIZE);
		if (!slot[i]) {
			while (i--)
				early_iounmap(slot[i], SLOT_SIZE);
			return -ENOMEM;
		}
	}

	/* blank the band: visible proof that the kernel got this far */
	for (i = 0; i < rows; i++)
		clear_row(i);
	cur_row = 0;
	cur_col = 1;
	draw_char(0, 0, '>');

	dev->con->write = splash_write;
	return 0;
}
EARLYCON_DECLARE(splashfb, splash_setup);

static int __init splash_stop(void)
{
	unsigned long flags;
	unsigned int i;

	if (!slot[0])
		return 0;

	raw_spin_lock_irqsave(&splash_lock, flags);
	stopped = true;
	raw_spin_unlock_irqrestore(&splash_lock, flags);

	for (i = 0; i < NR_SLOTS; i++)
		early_iounmap(slot[i], SLOT_SIZE);
	slot[0] = NULL;
	return 0;
}
late_initcall_sync(splash_stop);
