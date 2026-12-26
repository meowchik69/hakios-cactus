/*
 * FocalTech FT5422U capacitive touchscreen over polled MediaTek MT6765 I2C0
 * for Xiaomi Redmi 6A (cactus, MT6761).
 *
 * Wiring (verified on cactus hardware and live_lk.dts):
 *   I2C0:      0x11007000 (SDA0 = GPIO82 func1, SCL0 = GPIO83 func1)
 *   I2C clk:   infracfg_ao (0x10001000) IFR2_CG_CLR (0x84) bit 11
 *   Slave:     0x38 (IDs on silicon: 0xA3=0x54, 0xA8=0x51)
 *   VLDO28:    MT6357 reg 0x1b32 bit 0 (via pwrap WACS2)
 *   Power gate: GPIO152 (mode 0, output high)
 *   Reset:     GPIO174 (mode 0, active low; pulse 20 ms low -> high + 300 ms)
 *   INT:       GPIO0   (mode 0, input; polled every 12 ms)
 *   Panel:     720x1440
 */
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/hakios_input.h>
#include <sys/systm.h>
#include "hakios_board.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void mtk_pwrap_lock(void);
extern void mtk_pwrap_unlock(void);
extern void hakios_keep(const char *format, ...) __printflike(1, 2);

extern volatile uint32_t hakios_fb_zero_w;
extern volatile uint32_t hakios_fb_zero_h;
extern volatile uint32_t hakios_fb_zero_crop_x;
extern volatile uint32_t hakios_fb_zero_crop_y;

#define I2C0_PA             0x11007000u
#define INFRACFG_PA         0x10001000u
#define GPIO_PA             0x10005000u
#define PWRAP_PA            0x1000d000u
#define MMIO_SIZE           0x1000u

/* infracfg_ao IFR2 clock gate */
#define IFR2_CG_CLR         0x084u
#define CLK_IFR_I2C_AP_BIT  (1u << 11)

/* MT6765 GPIO offsets (verified against pinctrl-mt6765.c) */
#define GPIO_DIR_BASE       0x000u
#define GPIO_DOUT_BASE      0x100u
#define GPIO_MODE_BASE      0x300u

#define PIN_TOUCH_INT       0u
#define PIN_SDA0            82u
#define PIN_SCL0            83u
#define PIN_TOUCH_PWR_GATE  152u
#define PIN_TOUCH_RST       174u

/* MT6357 PMIC wrapper WACS2 */
#define PWRAP_WACS2_CMD     0x0c20u
#define PWRAP_WACS2_RDATA   0x0c24u
#define PWRAP_WACS2_VLDCLR  0x0c28u
#define PWRAP_FSM_IDLE      0u
#define PWRAP_FSM_WFVLDCLR  6u
#define PWRAP_POLL_LIMIT    200000u
#define MT6357_LDO_VLDO28_CON0_0 0x1b32u

/* mt_i2c_regs_mt6765 offsets */
#define I2C_DATA_PORT       0x00u
#define I2C_SLAVE_ADDR      0x04u
#define I2C_INTR_MASK       0x08u
#define I2C_INTR_STAT       0x0cu
#define I2C_CONTROL         0x10u
#define I2C_TRANSFER_LEN    0x14u
#define I2C_TRANSAC_LEN     0x18u
#define I2C_DELAY_LEN       0x1cu
#define I2C_TIMING          0x20u
#define I2C_START           0x24u
#define I2C_EXT_CONF        0x28u
#define I2C_LTIMING         0x2cu
#define I2C_HS              0x30u
#define I2C_IO_CONFIG       0x34u
#define I2C_FIFO_ADDR_CLR   0x38u
#define I2C_TRANSFER_LEN_AUX 0x44u
#define I2C_CLOCK_DIV       0x48u
#define I2C_SOFTRESET       0x50u
#define I2C_FIFO_STAT       0xf4u

/* I2C_CONTROL bits */
#define I2C_CTRL_RS         (1u << 1)
#define I2C_CTRL_CLK_EXT    (1u << 3)
#define I2C_CTRL_DIR_CHANGE (1u << 4)
#define I2C_CTRL_ACKERR_DET (1u << 5)

/* I2C_INTR_STAT bits */
#define I2C_STAT_COMP       (1u << 0)
#define I2C_STAT_ACKERR     (1u << 1)
#define I2C_STAT_HS_NACKERR (1u << 2)
#define I2C_STAT_ARB_LOST   (1u << 3)
#define I2C_STAT_TIMEOUT    (1u << 5)
#define I2C_STAT_BUS_ERR    (1u << 8)
#define I2C_STAT_ERR_MASK   (I2C_STAT_ACKERR | I2C_STAT_HS_NACKERR | I2C_STAT_ARB_LOST | I2C_STAT_TIMEOUT | I2C_STAT_BUS_ERR)

/* FocalTech FT5422U */
#define FT_ADDR             0x38u
#define FT_REG_TDATA        0x00u
#define FT_REG_ID_G_FT5201  0xA3u
#define FT_REG_ID_G_VEN     0xA8u
#define FT_MAX_POINTS       5u
#define FT_FRAME_LEN        (3u + FT_MAX_POINTS * 6u) /* 33 bytes */
#define FT_ABS_X            719u
#define FT_ABS_Y            1439u
#define FT_POLL_MS          12u
#define FT_MAX_ERRORS       20u

static struct {
	vm_offset_t i2c;
	vm_offset_t infra;
	vm_offset_t gpio;
	vm_offset_t pwrap;
	uint32_t active_mask;
	uint32_t last_x[FT_MAX_POINTS];
	uint32_t last_y[FT_MAX_POINTS];
	uint32_t logged_touches;
	bool started;
	bool use_split_xfer;
} g_ft;

static int g_ft_wait_ch;

static inline uint32_t
ft_rd(vm_offset_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

static inline void
ft_wr(vm_offset_t base, uint32_t off, uint32_t val)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	*(volatile uint32_t *)(base + off) = val;
	__asm__ volatile("dsb osh" ::: "memory");
}

static void
ft_wait_ms(unsigned ms)
{
	uint64_t deadline;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(&g_ft_wait_ch, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

static void
ft_gpio_mode(unsigned pin, unsigned mode)
{
	uint32_t off = GPIO_MODE_BASE + (pin / 8u) * 0x10u;
	uint32_t shift = (pin % 8u) * 4u;
	uint32_t v = ft_rd(g_ft.gpio, off);
	v = (v & ~(0xfu << shift)) | ((mode & 0xfu) << shift);
	ft_wr(g_ft.gpio, off, v);
}

static void
ft_gpio_dir(unsigned pin, bool output)
{
	uint32_t off = GPIO_DIR_BASE + (pin / 32u) * 0x10u;
	uint32_t bit = 1u << (pin % 32u);
	uint32_t v = ft_rd(g_ft.gpio, off);
	ft_wr(g_ft.gpio, off, output ? (v | bit) : (v & ~bit));
}

static void
ft_gpio_set(unsigned pin, bool high)
{
	uint32_t off = GPIO_DOUT_BASE + (pin / 32u) * 0x10u;
	uint32_t bit = 1u << (pin % 32u);
	uint32_t v = ft_rd(g_ft.gpio, off);
	ft_wr(g_ft.gpio, off, high ? (v | bit) : (v & ~bit));
}

static bool
ft_pmic_read16(uint32_t address, uint16_t *value)
{
	uint32_t spin;
	for (spin = 0; spin < PWRAP_POLL_LIMIT; spin++) {
		if (((ft_rd(g_ft.pwrap, PWRAP_WACS2_RDATA) >> 16) & 7u) == PWRAP_FSM_IDLE) {
			break;
		}
	}
	if (spin == PWRAP_POLL_LIMIT) return false;
	ft_wr(g_ft.pwrap, PWRAP_WACS2_CMD, (address >> 1) << 16);
	for (spin = 0; spin < PWRAP_POLL_LIMIT; spin++) {
		if (((ft_rd(g_ft.pwrap, PWRAP_WACS2_RDATA) >> 16) & 7u) == PWRAP_FSM_WFVLDCLR) {
			break;
		}
	}
	if (spin == PWRAP_POLL_LIMIT) return false;
	*value = (uint16_t)(ft_rd(g_ft.pwrap, PWRAP_WACS2_RDATA) & 0xffffu);
	ft_wr(g_ft.pwrap, PWRAP_WACS2_VLDCLR, 1u);
	return true;
}

static bool
ft_pmic_write16(uint32_t address, uint16_t value)
{
	uint32_t spin;
	for (spin = 0; spin < PWRAP_POLL_LIMIT; spin++) {
		if (((ft_rd(g_ft.pwrap, PWRAP_WACS2_RDATA) >> 16) & 7u) == PWRAP_FSM_IDLE) {
			break;
		}
	}
	if (spin == PWRAP_POLL_LIMIT) return false;
	ft_wr(g_ft.pwrap, PWRAP_WACS2_CMD, (1u << 31) | ((address >> 1) << 16) | value);
	for (spin = 0; spin < PWRAP_POLL_LIMIT; spin++) {
		if (((ft_rd(g_ft.pwrap, PWRAP_WACS2_RDATA) >> 16) & 7u) == PWRAP_FSM_IDLE) {
			break;
		}
	}
	return spin < PWRAP_POLL_LIMIT;
}

static void
ft_i2c_reset(void)
{
	ft_wr(g_ft.i2c, I2C_SOFTRESET, 1u);
	ft_wr(g_ft.i2c, I2C_INTR_STAT, 0xffffu);
	ft_wr(g_ft.i2c, I2C_INTR_MASK, 0u);
	ft_wr(g_ft.i2c, I2C_FIFO_ADDR_CLR, 1u);
	/* Keep standard/fast open-drain timing safe for 100-400 kHz FT5422U. */
	ft_wr(g_ft.i2c, I2C_IO_CONFIG, 0x0003u);
	/* Preserve LK/default timing if nonzero, else set conservative ~100 kHz. */
	if (ft_rd(g_ft.i2c, I2C_TIMING) == 0) {
		ft_wr(g_ft.i2c, I2C_CLOCK_DIV, 0x0404u);
		ft_wr(g_ft.i2c, I2C_TIMING, 0x1028u);
		ft_wr(g_ft.i2c, I2C_LTIMING, 0x0028u);
	}
}

static int
ft_i2c_wait_done(uint32_t *out_stat)
{
	for (uint32_t i = 0; i < 200000u; i++) {
		uint32_t st = ft_rd(g_ft.i2c, I2C_INTR_STAT);
		if (st & (I2C_STAT_COMP | I2C_STAT_ERR_MASK)) {
			ft_wr(g_ft.i2c, I2C_INTR_STAT, st);
			if (out_stat) *out_stat = st;
			if (st & I2C_STAT_ERR_MASK) return -1;
			return 0;
		}
	}
	if (out_stat) *out_stat = 0xffffffffu;
	return -2;
}

static int
ft_i2c_read_rs(uint8_t reg, uint8_t *buf, uint32_t len, uint32_t *out_stat)
{
	uint32_t i;
	uint32_t rem = len;
	uint32_t pos = 0;

	/* MT6765 FIFO is 8 bytes; read in chunks if needed? Wait: for 33 bytes
	 * we can poll DATA_PORT as it arrives via I2C_FIFO_STAT, or read <=8B chunks.
	 * Reading <=8B chunks at reg+pos avoids any FIFO overflow cleanly. */
	while (rem > 0) {
		uint32_t chunk = (rem > 8u) ? 8u : rem;
		uint8_t cur_reg = (uint8_t)(reg + pos);

		ft_wr(g_ft.i2c, I2C_INTR_STAT, 0xffffu);
		ft_wr(g_ft.i2c, I2C_FIFO_ADDR_CLR, 1u);
		ft_wr(g_ft.i2c, I2C_SLAVE_ADDR, (FT_ADDR << 1));
		ft_wr(g_ft.i2c, I2C_CONTROL, I2C_CTRL_RS | I2C_CTRL_DIR_CHANGE | I2C_CTRL_ACKERR_DET | I2C_CTRL_CLK_EXT);
		ft_wr(g_ft.i2c, I2C_TRANSFER_LEN, 1u);
		ft_wr(g_ft.i2c, I2C_TRANSFER_LEN_AUX, chunk);
		ft_wr(g_ft.i2c, I2C_TRANSAC_LEN, 2u);
		ft_wr(g_ft.i2c, I2C_DELAY_LEN, 0x0au);
		ft_wr(g_ft.i2c, I2C_DATA_PORT, cur_reg);
		ft_wr(g_ft.i2c, I2C_START, 1u);

		if (ft_i2c_wait_done(out_stat) != 0) {
			return -1;
		}
		for (i = 0; i < chunk; i++) {
			buf[pos + i] = (uint8_t)(ft_rd(g_ft.i2c, I2C_DATA_PORT) & 0xffu);
		}
		pos += chunk;
		rem -= chunk;
	}
	return 0;
}

static int
ft_i2c_read_split(uint8_t reg, uint8_t *buf, uint32_t len, uint32_t *out_stat)
{
	uint32_t rem = len;
	uint32_t pos = 0;

	while (rem > 0) {
		uint32_t chunk = (rem > 8u) ? 8u : rem;
		uint8_t cur_reg = (uint8_t)(reg + pos);

		/* Phase 1: write 1-byte register offset */
		ft_wr(g_ft.i2c, I2C_INTR_STAT, 0xffffu);
		ft_wr(g_ft.i2c, I2C_FIFO_ADDR_CLR, 1u);
		ft_wr(g_ft.i2c, I2C_SLAVE_ADDR, (FT_ADDR << 1));
		ft_wr(g_ft.i2c, I2C_CONTROL, I2C_CTRL_ACKERR_DET | I2C_CTRL_CLK_EXT);
		ft_wr(g_ft.i2c, I2C_TRANSFER_LEN, 1u);
		ft_wr(g_ft.i2c, I2C_TRANSFER_LEN_AUX, 1u);
		ft_wr(g_ft.i2c, I2C_TRANSAC_LEN, 1u);
		ft_wr(g_ft.i2c, I2C_DATA_PORT, cur_reg);
		ft_wr(g_ft.i2c, I2C_START, 1u);
		if (ft_i2c_wait_done(out_stat) != 0) {
			return -1;
		}

		/* Phase 2: read chunk bytes */
		ft_wr(g_ft.i2c, I2C_INTR_STAT, 0xffffu);
		ft_wr(g_ft.i2c, I2C_FIFO_ADDR_CLR, 1u);
		ft_wr(g_ft.i2c, I2C_SLAVE_ADDR, (FT_ADDR << 1) | 1u);
		ft_wr(g_ft.i2c, I2C_CONTROL, I2C_CTRL_ACKERR_DET | I2C_CTRL_CLK_EXT);
		ft_wr(g_ft.i2c, I2C_TRANSFER_LEN, chunk);
		ft_wr(g_ft.i2c, I2C_TRANSFER_LEN_AUX, chunk);
		ft_wr(g_ft.i2c, I2C_TRANSAC_LEN, 1u);
		ft_wr(g_ft.i2c, I2C_START, 1u);
		if (ft_i2c_wait_done(out_stat) != 0) {
			return -1;
		}
		for (uint32_t i = 0; i < chunk; i++) {
			buf[pos + i] = (uint8_t)(ft_rd(g_ft.i2c, I2C_DATA_PORT) & 0xffu);
		}
		pos += chunk;
		rem -= chunk;
	}
	return 0;
}

static int
ft_i2c_read(uint8_t reg, uint8_t *buf, uint32_t len, uint32_t *out_stat)
{
	if (!g_ft.use_split_xfer) {
		return ft_i2c_read_rs(reg, buf, len, out_stat);
	}
	return ft_i2c_read_split(reg, buf, len, out_stat);
}

static void
ft_release_all(void)
{
	for (unsigned f = 0; f < FT_MAX_POINTS; f++) {
		if (g_ft.active_mask & (1u << f)) {
			hakios_touch_post(HAKIOS_TOUCH_UP, f, g_ft.last_x[f], g_ft.last_y[f]);
		}
	}
	g_ft.active_mask = 0;
}

static int
ft_power_and_probe(void)
{
	uint16_t ldo = 0;
	uint8_t id_a3 = 0, id_a8 = 0;
	uint32_t st = 0;

	/* Enable VLDO28 if not already on. */
	mtk_pwrap_lock();
	if (ft_pmic_read16(MT6357_LDO_VLDO28_CON0_0, &ldo)) {
		if ((ldo & 1u) == 0) {
			(void)ft_pmic_write16(MT6357_LDO_VLDO28_CON0_0, (uint16_t)(ldo | 1u));
		}
	}
	mtk_pwrap_unlock();

	/* Ungate IFR_I2C_AP clock. */
	ft_wr(g_ft.infra, IFR2_CG_CLR, CLK_IFR_I2C_AP_BIT);

	/* Configure pins: I2C0 (82/83 func1), INT (0 in), gate (152 out high), rst (174 out). */
	ft_gpio_mode(PIN_SDA0, 1u);
	ft_gpio_mode(PIN_SCL0, 1u);
	ft_gpio_mode(PIN_TOUCH_INT, 0u);
	ft_gpio_dir(PIN_TOUCH_INT, false);
	ft_gpio_mode(PIN_TOUCH_PWR_GATE, 0u);
	ft_gpio_dir(PIN_TOUCH_PWR_GATE, true);
	ft_gpio_set(PIN_TOUCH_PWR_GATE, true);
	ft_gpio_mode(PIN_TOUCH_RST, 0u);
	ft_gpio_dir(PIN_TOUCH_RST, true);

	/* Hardware reset pulse (active low). */
	ft_gpio_set(PIN_TOUCH_RST, false);
	ft_wait_ms(20);
	ft_gpio_set(PIN_TOUCH_RST, true);
	ft_wait_ms(300);

	ft_i2c_reset();

	g_ft.use_split_xfer = false;
	if (ft_i2c_read_rs(FT_REG_ID_G_FT5201, &id_a3, 1u, &st) != 0) {
		hakios_keep("FT5422U: RS read failed st=%#x, trying split", st);
		ft_i2c_reset();
		g_ft.use_split_xfer = true;
		if (ft_i2c_read_split(FT_REG_ID_G_FT5201, &id_a3, 1u, &st) != 0) {
			hakios_keep("FT5422U: probe failed st=%#x ldo=%#x", st, ldo);
			return -1;
		}
	}
	(void)ft_i2c_read(FT_REG_ID_G_VEN, &id_a8, 1u, &st);
	hakios_keep("FT5422U: alive on i2c0@0x38 id_a3=%#x id_a8=%#x split=%u ldo=%#x",
	    id_a3, id_a8, g_ft.use_split_xfer ? 1u : 0u, ldo);
	return 0;
}

static int
ft_read_frame(void)
{
	uint8_t buf[FT_FRAME_LEN];
	uint32_t st = 0, seen = 0;
	unsigned count;

	if (ft_i2c_read(FT_REG_TDATA, buf, FT_FRAME_LEN, &st) != 0) {
		return -1;
	}
	count = buf[2] & 0x0fu;
	if (count > FT_MAX_POINTS) {
		count = FT_MAX_POINTS;
	}
	for (unsigned i = 0; i < count; i++) {
		const uint8_t *slot = &buf[3u + i * 6u];
		unsigned ev = (slot[0] >> 6) & 0x3u;
		unsigned x = ((unsigned)(slot[0] & 0x0fu) << 8) | slot[1];
		unsigned id = (slot[2] >> 4) & 0x0fu;
		unsigned y = ((unsigned)(slot[2] & 0x0fu) << 8) | slot[3];
		uint32_t nx, ny;

		if (ev == 1u || ev == 3u) continue; /* lift-up or reserved */
		if (id >= FT_MAX_POINTS) continue;
		if (x > FT_ABS_X) x = FT_ABS_X;
		if (y > FT_ABS_Y) y = FT_ABS_Y;

		if (hakios_fb_zero_w != 0 && hakios_fb_zero_h != 0) {
			nx = ((x + hakios_fb_zero_crop_x) * 65535u) / (hakios_fb_zero_w - 1u);
			ny = ((y + hakios_fb_zero_crop_y) * 65535u) / (hakios_fb_zero_h - 1u);
		} else {
			nx = (x * 65535u) / FT_ABS_X;
			ny = (y * 65535u) / FT_ABS_Y;
		}
		seen |= (1u << id);
		if ((g_ft.active_mask & (1u << id)) == 0) {
			if (g_ft.logged_touches < 8) {
				printf("FT5422U: down f=%u raw=(%u,%u) norm=(%u,%u)\n", id, x, y, nx, ny);
				g_ft.logged_touches++;
			}
			hakios_touch_post(HAKIOS_TOUCH_DOWN, id, nx, ny);
			g_ft.last_x[id] = nx;
			g_ft.last_y[id] = ny;
		} else if (g_ft.last_x[id] != nx || g_ft.last_y[id] != ny) {
			hakios_touch_post(HAKIOS_TOUCH_MOVE, id, nx, ny);
			g_ft.last_x[id] = nx;
			g_ft.last_y[id] = ny;
		}
	}
	for (unsigned f = 0; f < FT_MAX_POINTS; f++) {
		uint32_t bit = 1u << f;
		if ((g_ft.active_mask & bit) != 0 && (seen & bit) == 0) {
			hakios_touch_post(HAKIOS_TOUCH_UP, f, g_ft.last_x[f], g_ft.last_y[f]);
		}
	}
	g_ft.active_mask = seen;
	return 0;
}

static void
ft_thread(void *arg, wait_result_t res)
{
	unsigned errs = 0;
	(void)arg;
	(void)res;

	g_ft.i2c = ml_io_map(I2C0_PA, MMIO_SIZE);
	g_ft.infra = ml_io_map(INFRACFG_PA, MMIO_SIZE);
	g_ft.gpio = ml_io_map(GPIO_PA, MMIO_SIZE);
	g_ft.pwrap = ml_io_map(PWRAP_PA, MMIO_SIZE);
	if (g_ft.i2c == 0 || g_ft.infra == 0 || g_ft.gpio == 0 || g_ft.pwrap == 0) {
		hakios_keep("FT5422U: failed to map MMIO");
		return;
	}

	for (;;) {
		if (ft_power_and_probe() != 0) {
			ft_wait_ms(2000);
			continue;
		}
		errs = 0;
		for (;;) {
			if (ft_read_frame() != 0) {
				errs++;
				if (errs >= FT_MAX_ERRORS) {
					ft_release_all();
					ft_i2c_reset();
					break;
				}
			} else {
				errs = 0;
			}
			ft_wait_ms(FT_POLL_MS);
		}
	}
}

void
mtk_touch_ft5x_init(void)
{
	const struct hakios_board *board = hakios_board();
	uint32_t which = 4;
	thread_t th = THREAD_NULL;

	if (board == NULL || (board->features & HAKIOS_HAS_TOUCH_FT5422U) == 0) {
		return;
	}
	if (PE_parse_boot_argn("touchscreen", &which, sizeof(which)) && which == 0) {
		printf("FT5422U: disabled by touchscreen=0\n");
		return;
	}
	if (g_ft.started) return;
	g_ft.started = true;
	if (kernel_thread_start(ft_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	} else {
		g_ft.started = false;
		printf("FT5422U: kernel_thread_start failed\n");
	}
}
