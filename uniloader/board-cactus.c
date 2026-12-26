// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2026 Ryo "evilMyQueen" Yamada <evilMyQueen@mainlining.org>
 *
 * Xiaomi Redmi 6A (cactus, MT6761). Same LK logo/simplefb stack as the
 * blossom (MT6765) family, but the panel is 720x1440 and LK hands us a
 * framebuffer at 0x7f0d0000 (0xe20000 bytes), not blossom's 736x1600
 * @ 0x7ec50000. Values decoded from chosen/atag,videolfb in the live
 * LK FDT (dumps/live_lk.dts:24), see DEVICE-FACTS.md.
 */

#include <board.h>
#include <util.h>
#include <string.h>
#include <drivers/framework.h>
#include <lib/simplefb.h>
#include <lib/debug.h>

#define UART_BASE 0x11002000
#define UART_LSR_BASE	0x14
#define UART_LSR_DR 	0x01 	/* Data ready */
#define UART_LSR_THRE 	0x20 	/* TX holding register empty */

#ifdef CONFIG_EARLYCON
void uart_putc(char ch)
{
	while (!(readl((void *)(UART_BASE + UART_LSR_BASE)) & UART_LSR_THRE))
		;

	writel(ch, (void *)UART_BASE);
}

void uart_puts(const char *s)
{
	while (*s != '\0') {
		uart_putc(*s);
		s++;
	}
}
#endif

/*
 * simplefb draws with pitch = width * stride, where stride is bytes per
 * pixel. The ILI9881C glass shows 720 px, but LK's framebuffer rows are
 * 736 px apart: /sys/class/graphics/fb0 reports virtual_size=736,2880,
 * stride=2944, bpp=32. So width MUST be the 736-px line pitch (2944 B),
 * otherwise every row shifts by 64 B and the banner is striped.
 */
static struct video_info cactus_fb = {
	.format = FB_FORMAT_ARGB8888,
	.width = 736,
	.height = 1440,
	.stride = 4,
	.address = (void *)0x7f0d0000
};

static const struct device cactus_devices[] = {
	{ "simplefb", &cactus_fb, "fb" },
};

struct board_data board_ops = {
	.name = "xiaomi-cactus",
	.devices = cactus_devices,
	.num_devices = ARRAY_SIZE(cactus_devices),
	.quirks = 0
};