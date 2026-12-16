// SPDX-License-Identifier: GPL-2.0-only
/*
 * en75xx-fxs.c - FXS/POTS glue driver for Airoha AN7581 (H3C HM2004-DU)
 *
 * Scope: exactly the layer the stock firmware leaves missing:
 *   DTS node + FXS controller driver + /dev/en75xx-fxs0 + PCM slot hookup,
 * with the userspace contract the vendor already fixed in /etc/config/onu-voice:
 *   /dev/en75xx-fxs0, PCM channel PCM0, termination EN75XX/0.
 *
 * The PEF31001 (DuSLIC-XS) silicon bring-up is reused from the rtl9617c-fxs
 * project (dxs-pef31001.h, GPL-2.0) - same SLIC, so the SPI framing, mailbox,
 * firmware/BBD download, calibration and PCM interface config are identical.
 * What is new here is the AN7581 side: AFE slot programming and the char device.
 *
 * SAFETY MODEL (read before touching anything):
 *   afe_enable=0 (default) -> the AFE window (0x1fbd0000) is never mapped and
 *                             never read.  The driver still creates the device
 *                             node so userspace can be tested, but reports
 *                             "pcm: not started" and no SLIC probe is attempted
 *                             (the DuSLIC has no crystal, it needs PCLK first).
 *   scu_unlock=0 (default)  -> chip_scu 0x214/0x1d0/0x1c4 are never written.
 *                             On this board a single read of 0x1fa201c4 hangs
 *                             the SoC; enabling this without a verified clock
 *                             path is a guaranteed power-cycle.
 * Order of work: solve chip_scu (clk framework) -> afe_enable=1 -> SLIC probe.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/io.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/wait.h>
#include <linux/slab.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/uaccess.h>
#include <linux/gpio/consumer.h>
#include <linux/spi/spi.h>
#include <linux/regmap.h>
#include <linux/mfd/syscon.h>
#include <linux/hrtimer.h>
#include <linux/workqueue.h>
#include <linux/poll.h>
#include <linux/ktime.h>

#include "en75xx_fxs_uapi.h"

#define FXS_DEV_NAME		"en75xx-fxs0"
#define FXS_BLOCK_MS		20
#define FXS_FRAMES_PER_BLOCK	(8 * FXS_BLOCK_MS)	/* 160 frames */
#define FXS_BYTES_PER_BLOCK	(FXS_FRAMES_PER_BLOCK * 2)
#define FXS_FIFO_SAMPLES	2048

struct fxs_fifo {
	s16 *buf;
	u32 size;
	u32 head;
	u32 tail;
};

struct en75xx_fxs {
	struct device *dev;

	/* AN7581 side */
	struct clk *clk_slic;
	struct clk *clk_spi;
	void __iomem *afe;
	struct regmap *scu;
	struct spi_device *slic_spi;
	struct gpio_desc *reset_gpio;
	bool pcm_ready;

	s16 *dl_buf;
	s16 *ul_buf;
	dma_addr_t dl_dma;
	dma_addr_t ul_dma;
	bool afe_running;

	/* PEF31001 context (fields consumed by dxs-pef31001.h) */
	u8 rcn;
	u8 pcn;
	u8 num_ch;
	const char *chip_name;
	u8 dxs_fw_maj;
	u8 dxs_fw_min;
	u8 dxs_fw_step;
	bool dxs_opmode_changed;
	int dxs_hook_evt;
	u32 dxs_fault_evt;
	u16 dxs_last_mbox_stat;
	u8 last_hw_state;
	u8 last_sig[4];

	/* control state */
	struct mutex spi_lock;		/* serialises every SPI/SLIC access */
	struct mutex state_lock;
	bool slic_ready;
	bool hook_off;
	enum fxs_line_state line_state;
	enum fxs_ac_profile ac_profile;
	enum fxs_ring_mode ring_mode;
	enum fxs_tone_mode tone_mode;
	bool loopback;
	bool ring_phase_on;
	unsigned long ring_phase_jiffies;

	/* audio */
	spinlock_t pcm_lock;
	struct fxs_fifo tx_fifo;
	struct fxs_fifo rx_fifo;
	wait_queue_head_t rx_wq;
	wait_queue_head_t tx_wq;
	u32 tone_phase;
	u32 tone_phase2;

	/* char device */
	dev_t devt;
	struct cdev cdev;
	struct device *chrdev;
	atomic_t open_count;

	/* housekeeping */
	struct hrtimer pcm_timer;
	struct delayed_work init_work;
	struct delayed_work poll_work;
	u8 init_retries;

	/* stats */
	u64 rx_frames;
	u64 tx_frames;
	u32 hook_events;
	u32 faults;
};

static bool afe_enable;
module_param(afe_enable, bool, 0644);
MODULE_PARM_DESC(afe_enable, "Program the AN7581 AFE/PCM path (default 0 = never touch 0x1fbd0000)");

static bool scu_unlock;
module_param(scu_unlock, bool, 0644);
MODULE_PARM_DESC(scu_unlock, "Write chip_scu 0x214/0x1d0/0x1c4 (DANGEROUS: read of 0x1c4 currently hangs this board)");

static unsigned int pcm_channel = 0;
module_param(pcm_channel, uint, 0444);
MODULE_PARM_DESC(pcm_channel, "PCM channel index this port is bound to (PCM0 on this board)");

static char *slic_type_param = "";
module_param(slic_type_param, charp, 0444);
MODULE_PARM_DESC(slic_type_param, "Override SLIC type: auto | pef31001");

static char *dxs_fw_name = "";
module_param(dxs_fw_name, charp, 0644);
MODULE_PARM_DESC(dxs_fw_name, "Optional DuSLIC-XS firmware blob name");

static char *dxs_bbd_name = "";
module_param(dxs_bbd_name, charp, 0644);
MODULE_PARM_DESC(dxs_bbd_name, "Optional DuSLIC-XS BBD overlay name");

static struct class *fxs_class;
static struct en75xx_fxs *fxs_active;

#include "afe-an7581.h"

/*
 * Single-byte SPI transfer with inter-byte delay, matching the vendor PER_SPI
 * usage (2.5 MHz, mode 3, 15 us between bytes).  Declared by dxs-pef31001.h.
 */
static int per_spi_byte_delay(struct en75xx_fxs *fxs, u8 tx, bool is_write,
			      u8 *rx, unsigned int delay_us)
{
	struct spi_transfer xfer = { 0 };
	struct spi_message msg;
	u8 txb = tx, rxb = 0;
	int ret;

	if (!fxs->slic_spi)
		return -ENODEV;

	xfer.tx_buf = &txb;
	if (!is_write)
		xfer.rx_buf = &rxb;
	xfer.len = 1;
	xfer.delay.value = delay_us * 1000;
	xfer.delay.unit = SPI_DELAY_UNIT_NSECS;
	xfer.cs_change = 0;

	spi_message_init(&msg);
	spi_message_add_tail(&xfer, &msg);
	ret = spi_sync(fxs->slic_spi, &msg);
	if (ret)
		return ret;
	if (!is_write && rx)
		*rx = rxb;
	return 0;
}

#include "dxs-pef31001.h"

/* ------------------------------ chip_scu ---------------------------------- */

/*
 * Clock side of the bring-up.  This is the ONLY sanctioned way to make the AFE
 * window usable: let the clock framework ungate "slic"/"spi"/"afe" instead of
 * poking chip_scu by hand.  If clk_en7523 has no such gate for this revision,
 * this returns -EPROBE_DEFER forever and the driver stays in "no PCM" mode -
 * which is the correct failure mode, not a hang.
 */
static int en75xx_clocks_get(struct en75xx_fxs *fxs)
{
	int ret;

	fxs->clk_slic = devm_clk_get_optional(fxs->dev, "slic");
	if (IS_ERR(fxs->clk_slic))
		return dev_err_probe(fxs->dev, PTR_ERR(fxs->clk_slic),
				     "clk 'slic' lookup failed\n");

	fxs->clk_spi = devm_clk_get_optional(fxs->dev, "spi");
	if (IS_ERR(fxs->clk_spi))
		return dev_err_probe(fxs->dev, PTR_ERR(fxs->clk_spi),
				     "clk 'spi' lookup failed\n");

	if (fxs->clk_slic) {
		ret = clk_prepare_enable(fxs->clk_slic);
		if (ret) {
			dev_err(fxs->dev, "cannot enable slic clock: %d\n", ret);
			return ret;
		}
	} else {
		dev_warn(fxs->dev,
			 "no 'slic' clock in DT: SLIC/SPI access will abort (this is the chip_scu blocker)\n");
	}

	if (fxs->clk_spi) {
		ret = clk_prepare_enable(fxs->clk_spi);
		if (ret) {
			dev_err(fxs->dev, "cannot enable spi clock: %d\n", ret);
			return ret;
		}
	}
	return 0;
}

/*
 * Optional raw chip_scu pokes, mirroring steps 2-4 of the vendor an7581-pcm.ko.
 * Off by default; the whole point of the port is to replace this with real
 * clock gates.  Kept so the sequence stays documented in code.
 */
static int en75xx_scu_unlock(struct en75xx_fxs *fxs)
{
	struct regmap *scu;
	u32 mode = 0x0a;
	int ret;

	if (!scu_unlock)
		return 0;

	scu = syscon_regmap_lookup_by_compatible("airoha,en7581-chip-scu");
	if (IS_ERR(scu))
		return dev_err_probe(fxs->dev, PTR_ERR(scu), "no chip_scu syscon\n");

	/* Vendor reads the interface revision here; unknown register, DT-provided */
	device_property_read_u32(fxs->dev, "airoha,hir-mode", &mode);

	if (mode == 0x0a || mode == 0x0c) {
		ret = regmap_update_bits(scu, 0x214, 0x3f3300, 0x3f1200);
	} else if (mode >= 0x0e && mode <= 0x10) {
		ret = regmap_update_bits(scu, 0x218, 0x3f3300, 0x3f1200);
	} else {
		return -EINVAL;
	}
	if (ret)
		return ret;

	ret = regmap_update_bits(scu, 0x1d0, 0x000c0000, 0x000c0000);
	if (ret)
		return ret;

	fxs->scu = scu;
	dev_warn(fxs->dev, "chip_scu poked (scu_unlock=1) - if this returns, the clk path was already fine\n");
	return 0;
}

/* ------------------------------ PCM / AFE --------------------------------- */

static int en75xx_pcm_start(struct en75xx_fxs *fxs)
{
	int ret;

	if (!afe_enable)
		return -EOPNOTSUPP;

	ret = en75xx_scu_unlock(fxs);
	if (ret)
		return ret;

	fxs->dl_buf = dmam_alloc_coherent(fxs->dev, FXS_BYTES_PER_BLOCK,
					  &fxs->dl_dma, GFP_KERNEL);
	fxs->ul_buf = dmam_alloc_coherent(fxs->dev, FXS_BYTES_PER_BLOCK,
					  &fxs->ul_dma, GFP_KERNEL);
	if (!fxs->dl_buf || !fxs->ul_buf)
		return -ENOMEM;

	afe_configure(fxs->afe, fxs->dl_dma, fxs->ul_dma, FXS_BYTES_PER_BLOCK);
	afe_start(fxs->afe);
	fxs->pcm_ready = true;
	dev_info(fxs->dev, "AFE PCM0 up: 8 kHz S16_LE, %u frames/block\n",
		 FXS_FRAMES_PER_BLOCK);
	return 0;
}

static void en75xx_pcm_stop(struct en75xx_fxs *fxs)
{
	if (!fxs->pcm_ready)
		return;
	afe_stop(fxs->afe);
	fxs->pcm_ready = false;
}

/* ------------------------------- FIFO ------------------------------------- */

static void fxs_fifo_init(struct fxs_fifo *f, s16 *buf, u32 size)
{
	f->buf = buf;
	f->size = size;
	f->head = 0;
	f->tail = 0;
}

static u32 fxs_fifo_used(const struct fxs_fifo *f)
{
	return (f->head - f->tail) & (f->size - 1);
}

static u32 fxs_fifo_space(const struct fxs_fifo *f)
{
	return f->size - 1 - fxs_fifo_used(f);
}

/* ------------------------------ tone gen ---------------------------------- */

/*
 * 8 kHz tone synthesis: one or two phase accumulators, 16-bit signed.
 * Same tone table semantics as the rtl9617c driver so userspace behaves the same.
 */
static s16 fxs_tone_sample(struct en75xx_fxs *fxs)
{
	static const s16 sine[64] = {
		0, 3212, 6393, 9512, 12539, 15446, 18204, 20787,
		23170, 25329, 27245, 28898, 30273, 31356, 32137, 32587,
		32767, 32587, 32137, 31356, 30273, 28898, 27245, 25329,
		23170, 20787, 18204, 15446, 12539, 9512, 6393, 3212,
		0, -3212, -6393, -9512, -12539, -15446, -18204, -20787,
		-23170, -25329, -27245, -28898, -30273, -31356, -32137, -32587,
		-32767, -32587, -32137, -31356, -30273, -28898, -27245, -25329,
		-23170, -20787, -18204, -15446, -12539, -9512, -6393, -3212,
	};
	u32 inc1 = 0, inc2 = 0;
	s32 v = 0;

	switch (fxs->tone_mode) {
	case FXS_TONE_DIAL:	/* 450 Hz */
		inc1 = (u32)((450ULL << 32) / 8000);
		break;
	case FXS_TONE_US_DIAL:	/* 350 + 440 Hz */
		inc1 = (u32)((350ULL << 32) / 8000);
		inc2 = (u32)((440ULL << 32) / 8000);
		break;
	case FXS_TONE_JP_DIAL:	/* 400 Hz */
		inc1 = (u32)((400ULL << 32) / 8000);
		break;
	case FXS_TONE_BUSY:	/* 450 Hz, 350/350 gated */
		inc1 = (u32)((450ULL << 32) / 8000);
		if ((jiffies / msecs_to_jiffies(350)) & 1)
			return 0;
		break;
	case FXS_TONE_RINGBACK:	/* 450 Hz, 1000/4000 gated */
		inc1 = (u32)((450ULL << 32) / 8000);
		if ((jiffies / msecs_to_jiffies(1000)) & 1)
			return 0;
		break;
	case FXS_TONE_CED:	/* 2100 Hz */
		inc1 = (u32)((2100ULL << 32) / 8000);
		break;
	case FXS_TONE_1KHZ:
		inc1 = (u32)((1000ULL << 32) / 8000);
		break;
	case FXS_TONE_OFF:
	default:
		return 0;
	}

	fxs->tone_phase += inc1;
	v = sine[(fxs->tone_phase >> 26) & 0x3f];
	if (inc2) {
		fxs->tone_phase2 += inc2;
		v = (v + sine[(fxs->tone_phase2 >> 26) & 0x3f]) / 2;
	}
	return (s16)v;
}

/* ---------------------------- PCM block pump ------------------------------ */

static enum hrtimer_restart en75xx_pcm_tick(struct hrtimer *t)
{
	struct en75xx_fxs *fxs = container_of(t, struct en75xx_fxs, pcm_timer);
	unsigned long flags;
	u32 i;

	if (!READ_ONCE(fxs->pcm_ready))
		return HRTIMER_NORESTART;

	spin_lock_irqsave(&fxs->pcm_lock, flags);
	for (i = 0; i < FXS_FRAMES_PER_BLOCK; i++) {
		s16 sample;

		if (fxs_fifo_used(&fxs->tx_fifo)) {
			sample = fxs->tx_fifo.buf[fxs->tx_fifo.tail];
			fxs->tx_fifo.tail = (fxs->tx_fifo.tail + 1) & (fxs->tx_fifo.size - 1);
		} else {
			sample = fxs_tone_sample(fxs);
		}
		fxs->dl_buf[i] = sample;

		if (fxs_fifo_space(&fxs->rx_fifo)) {
			fxs->rx_fifo.buf[fxs->rx_fifo.head] =
				fxs->ul_buf[i] ? fxs->ul_buf[i] : 0;
			fxs->rx_fifo.head = (fxs->rx_fifo.head + 1) & (fxs->rx_fifo.size - 1);
		}
	}
	/* Publish to the AFE (it reads the block continuously from DRAM) */
	wmb();
	fxs->tx_frames += FXS_FRAMES_PER_BLOCK;
	fxs->rx_frames += FXS_FRAMES_PER_BLOCK;
	spin_unlock_irqrestore(&fxs->pcm_lock, flags);

	wake_up_interruptible(&fxs->rx_wq);
	wake_up_interruptible(&fxs->tx_wq);

	hrtimer_forward_now(t, ms_to_ktime(FXS_BLOCK_MS));
	return HRTIMER_RESTART;
}

/* ------------------------------ SLIC control ------------------------------ */

static void en75xx_apply_state(struct en75xx_fxs *fxs, enum fxs_line_state st)
{
	u8 op;

	if (!fxs->slic_ready)
		return;

	switch (st) {
	case FXS_ST_DISCONNECT:
		op = DXS_OPMODE_DISCONNECT;
		break;
	case FXS_ST_STANDBY:
		op = DXS_OPMODE_STANDBY;
		break;
	case FXS_ST_ACTIVE:
		op = DXS_OPMODE_ACTIVE;
		break;
	case FXS_ST_POLREV:
		op = DXS_OPMODE_POLREV;
		break;
	case FXS_ST_RING:
		op = DXS_OPMODE_RING;
		break;
	default:
		op = DXS_OPMODE_STANDBY;
		st = FXS_ST_STANDBY;
	}

	mutex_lock(&fxs->spi_lock);
	dxs_set_opmode_locked(fxs, 0, op, 0);
	mutex_unlock(&fxs->spi_lock);

	fxs->line_state = st;
}

static int en75xx_slic_init(struct en75xx_fxs *fxs)
{
	u8 raw_rx[10] = { 0 };
	u16 rb = 0;
	int ret;

	if (!fxs->pcm_ready) {
		dev_warn(fxs->dev,
			 "PCM0 not running: DuSLIC has no crystal, PCLK/frame sync comes from the AFE first\n");
		return -EAGAIN;
	}

	fxs->chip_name = "PEF31001";
	fxs->num_ch = 1;
	fxs->dxs_hook_evt = -1;

	dxs_hw_reset(fxs);
	msleep(50);

	ret = dxs_probe_slic_locked(fxs, 40, &rb, raw_rx);
	if (ret) {
		dxs_hw_reset(fxs);
		ret = dxs_probe_slic_locked(fxs, 40, &rb, raw_rx);
	}
	if (ret) {
		dev_info(fxs->dev, "no PEF31001 on SPI (reg0x06=0x%04x rx=%*ph)\n",
			 rb, (int)sizeof(raw_rx), raw_rx);
		return ret;
	}

	ret = dxs_load_firmware_locked(fxs, dxs_fw_name);
	if (ret)
		return ret;

	ret = dxs_fw_init_locked(fxs);
	if (ret)
		return ret;

	ret = dxs_load_bbd_locked(fxs, dxs_bbd_name, 0);
	if (ret)
		return ret;

	ret = dxs_calibrate_locked(fxs, 0);
	if (ret)
		return ret;

	ret = dxs_pcm_if_cfg_locked(fxs);
	if (ret)
		return ret;

	/* CH0: tx timeslot 2, rx timeslot 1 — matches AFE slot pair 0 */
	ret = dxs_pcm_ch_enable_locked(fxs, 0, true, 2, 1);
	if (ret)
		return ret;

	mutex_lock(&fxs->spi_lock);
	dxs_set_opmode_locked(fxs, 0, DXS_OPMODE_STANDBY, 200);
	dxs_drain_outbox_locked(fxs, NULL, 0, NULL);
	mutex_unlock(&fxs->spi_lock);

	if (fxs->dxs_hook_evt >= 0)
		fxs->hook_off = (fxs->dxs_hook_evt != 0);

	fxs->slic_ready = true;
	dev_info(fxs->dev, "PEF31001 ready (RCN 0x%02x PCN 0x%02x, FW %u.%u.%u)\n",
		 fxs->rcn, fxs->pcn, fxs->dxs_fw_maj, fxs->dxs_fw_min, fxs->dxs_fw_step);
	return 0;
}

static void en75xx_init_work(struct work_struct *work)
{
	struct en75xx_fxs *fxs = container_of(to_delayed_work(work),
					      struct en75xx_fxs, init_work);
	int ret;

	ret = en75xx_slic_init(fxs);
	if (ret == -EAGAIN || ret == -ETIMEDOUT || ret == -EPROBE_DEFER) {
		if (fxs->init_retries++ < 120)
			schedule_delayed_work(&fxs->init_work, msecs_to_jiffies(5000));
	} else if (ret) {
		if (fxs->init_retries++ < 12)
			schedule_delayed_work(&fxs->init_work, msecs_to_jiffies(10000));
	}
}

static void en75xx_poll_work(struct work_struct *work)
{
	struct en75xx_fxs *fxs = container_of(to_delayed_work(work),
					      struct en75xx_fxs, poll_work);
	bool prev_hook = fxs->hook_off;

	if (fxs->slic_ready) {
		mutex_lock(&fxs->spi_lock);
		dxs_drain_outbox_locked(fxs, NULL, 0, NULL);
		mutex_unlock(&fxs->spi_lock);

		if (fxs->dxs_hook_evt >= 0) {
			fxs->hook_off = (fxs->dxs_hook_evt != 0);
			fxs->dxs_hook_evt = -1;
		}
	}

	if (prev_hook != fxs->hook_off) {
		fxs->hook_events++;
		wake_up_interruptible(&fxs->rx_wq);
		/* off-hook must leave STANDBY for ACTIVE so the codec path opens */
		if (!fxs->hook_off && fxs->line_state == FXS_ST_STANDBY)
			en75xx_apply_state(fxs, FXS_ST_ACTIVE);
		else if (fxs->hook_off && fxs->line_state == FXS_ST_ACTIVE &&
				fxs->ring_mode == FXS_RING_OFF)
			en75xx_apply_state(fxs, FXS_ST_STANDBY);
	}

	schedule_delayed_work(&fxs->poll_work, msecs_to_jiffies(20));
}

/* ----------------------------- char device -------------------------------- */

static int fxs_open(struct inode *inode, struct file *filp)
{
	struct en75xx_fxs *fxs = container_of(inode->i_cdev, struct en75xx_fxs, cdev);

	if (atomic_cmpxchg(&fxs->open_count, 0, 1))
		return -EBUSY;
	filp->private_data = fxs;
	return 0;
}

static int fxs_release(struct inode *inode, struct file *filp)
{
	struct en75xx_fxs *fxs = filp->private_data;

	en75xx_apply_state(fxs, FXS_ST_STANDBY);
	fxs->tone_mode = FXS_TONE_OFF;
	atomic_set(&fxs->open_count, 0);
	return 0;
}

static ssize_t fxs_read(struct file *filp, char __user *ubuf, size_t count,
			loff_t *ppos)
{
	struct en75xx_fxs *fxs = filp->private_data;
	unsigned long flags;
	size_t done = 0;

	if (!fxs->pcm_ready)
		return -ENODEV;

	while (done + 2 <= count) {
		s16 sample;
		bool have;

		spin_lock_irqsave(&fxs->pcm_lock, flags);
		have = fxs_fifo_used(&fxs->rx_fifo) > 0;
		if (have) {
			sample = fxs->rx_fifo.buf[fxs->rx_fifo.tail];
			fxs->rx_fifo.tail = (fxs->rx_fifo.tail + 1) & (fxs->rx_fifo.size - 1);
		}
		spin_unlock_irqrestore(&fxs->pcm_lock, flags);

		if (!have) {
			if (done)
				break;
			if (filp->f_flags & O_NONBLOCK)
				return -EAGAIN;
			if (wait_event_interruptible(fxs->rx_wq,
					fxs_fifo_used(&fxs->rx_fifo) > 0))
				return -ERESTARTSYS;
			continue;
		}
		if (put_user(sample, (s16 __user *)ubuf + done / 2))
			return done ? done : -EFAULT;
		done += 2;
	}
	return done;
}

static ssize_t fxs_write(struct file *filp, const char __user *ubuf,
			 size_t count, loff_t *ppos)
{
	struct en75xx_fxs *fxs = filp->private_data;
	unsigned long flags;
	size_t done = 0;

	if (!fxs->pcm_ready)
		return -ENODEV;

	while (done + 2 <= count) {
		s16 sample;

		if (get_user(sample, (const s16 __user *)ubuf + done / 2))
			return done ? done : -EFAULT;

		spin_lock_irqsave(&fxs->pcm_lock, flags);
		if (fxs_fifo_space(&fxs->tx_fifo)) {
			fxs->tx_fifo.buf[fxs->tx_fifo.head] = sample;
			fxs->tx_fifo.head = (fxs->tx_fifo.head + 1) & (fxs->tx_fifo.size - 1);
			spin_unlock_irqrestore(&fxs->pcm_lock, flags);
		} else {
			fxs->tx_fifo.tail = (fxs->tx_fifo.tail + 2) & (fxs->tx_fifo.size - 1);
			spin_unlock_irqrestore(&fxs->pcm_lock, flags);
			done += 2;
			continue;
		}
		done += 2;
	}
	return done;
}

static long fxs_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct en75xx_fxs *fxs = filp->private_data;
	int val;

	if (cmd == FXS_IOC_GET_HOOK) {
		val = fxs->hook_off ? 0 : 1;
		return put_user(val, (int __user *)arg);
	}

	if (get_user(val, (int __user *)arg))
		return -EFAULT;

	switch (cmd) {
	case FXS_IOC_SET_STATE:
		if (val < FXS_ST_DISCONNECT || val > FXS_ST_RING)
			return -EINVAL;
		en75xx_apply_state(fxs, val);
		return 0;

	case FXS_IOC_SET_RING:
		if (val < FXS_RING_OFF || val > FXS_RING_CONT)
			return -EINVAL;
		fxs->ring_mode = val;
		if (val != FXS_RING_OFF)
			en75xx_apply_state(fxs, FXS_ST_RING);
		else if (fxs->line_state == FXS_ST_RING)
			en75xx_apply_state(fxs, FXS_ST_STANDBY);
		return 0;

	case FXS_IOC_SET_TONE:
		if (val < FXS_TONE_OFF || val > FXS_TONE_1KHZ)
			return -EINVAL;
		fxs->tone_mode = val;
		return 0;

	case FXS_IOC_SET_LOOPBACK:
		if (!fxs->slic_ready)
			return -ENODEV;
		fxs->loopback = !!val;
		mutex_lock(&fxs->spi_lock);
		dxs_set_test_loop_locked(fxs, 0, fxs->loopback);
		mutex_unlock(&fxs->spi_lock);
		return 0;

	case FXS_IOC_SET_AC_PROFILE:
		if (val < FXS_AC_600R || val > FXS_AC_RAW)
			return -EINVAL;
		fxs->ac_profile = val;
		/* AC profile lives in the BBD tables; reload with the new index */
		if (fxs->slic_ready) {
			mutex_lock(&fxs->spi_lock);
			dxs_load_bbd_locked(fxs, dxs_bbd_name, 0);
			mutex_unlock(&fxs->spi_lock);
		}
		return 0;

	default:
		return -ENOTTY;
	}
}

static __poll_t fxs_poll(struct file *filp, poll_table *wait)
{
	struct en75xx_fxs *fxs = filp->private_data;
	__poll_t mask = 0;

	poll_wait(filp, &fxs->rx_wq, wait);
	if (fxs_fifo_used(&fxs->rx_fifo))
		mask |= EPOLLIN | EPOLLRDNORM;
	mask |= EPOLLOUT | EPOLLWRNORM;
	return mask;
}

static const struct file_operations fxs_fops = {
	.owner		= THIS_MODULE,
	.open		= fxs_open,
	.release	= fxs_release,
	.read		= fxs_read,
	.write		= fxs_write,
	.unlocked_ioctl	= fxs_ioctl,
	.poll		= fxs_poll,
	.llseek		= no_llseek,
};

/* -------------------------------- sysfs ----------------------------------- */

static ssize_t chip_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct en75xx_fxs *fxs = dev_get_drvdata(dev);

	if (!fxs->slic_ready)
		return sysfs_emit(buf, "none\n");
	return sysfs_emit(buf, "%s\n", fxs->chip_name);
}
static DEVICE_ATTR_RO(chip);

static ssize_t hook_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct en75xx_fxs *fxs = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", fxs->hook_off ? 0 : 1);
}
static DEVICE_ATTR_RO(hook);

static ssize_t stats_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct en75xx_fxs *fxs = dev_get_drvdata(dev);

	return sysfs_emit(buf,
			  "pcm_ready=%u slic_ready=%u rx_frames=%llu tx_frames=%llu hook_events=%u faults=%u\n",
			  fxs->pcm_ready, fxs->slic_ready,
			  fxs->rx_frames, fxs->tx_frames,
			  fxs->hook_events, fxs->faults);
}
static DEVICE_ATTR_RO(stats);

static struct attribute *fxs_attrs[] = {
	&dev_attr_chip.attr,
	&dev_attr_hook.attr,
	&dev_attr_stats.attr,
	NULL,
};
ATTRIBUTE_GROUPS(fxs);

/* -------------------------------- probe ----------------------------------- */

static int en75xx_fxs_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct en75xx_fxs *fxs;
	struct device_node *spi_np;
	struct platform_device *spi_pdev;
	int ret;

	fxs = devm_kzalloc(dev, sizeof(*fxs), GFP_KERNEL);
	if (!fxs)
		return -ENOMEM;
	fxs->dev = dev;
	fxs->num_ch = 1;
	fxs->ac_profile = FXS_AC_CN;
	fxs->line_state = FXS_ST_STANDBY;
	mutex_init(&fxs->spi_lock);
	mutex_init(&fxs->state_lock);
	spin_lock_init(&fxs->pcm_lock);
	init_waitqueue_head(&fxs->rx_wq);
	init_waitqueue_head(&fxs->tx_wq);
	atomic_set(&fxs->open_count, 0);

	fxs->tx_fifo.buf = devm_kcalloc(dev, FXS_FIFO_SAMPLES, sizeof(s16), GFP_KERNEL);
	fxs->rx_fifo.buf = devm_kcalloc(dev, FXS_FIFO_SAMPLES, sizeof(s16), GFP_KERNEL);
	if (!fxs->tx_fifo.buf || !fxs->rx_fifo.buf)
		return -ENOMEM;
	fxs_fifo_init(&fxs->tx_fifo, fxs->tx_fifo.buf, FXS_FIFO_SAMPLES);
	fxs_fifo_init(&fxs->rx_fifo, fxs->rx_fifo.buf, FXS_FIFO_SAMPLES);

	ret = en75xx_clocks_get(fxs);
	if (ret)
		return ret;

	fxs->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(fxs->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(fxs->reset_gpio), "reset gpio\n");

	/* SLIC control bus: DT phandle to the SPI device node (spi-max-frequency 2.5MHz, mode 3) */
	spi_np = of_parse_phandle(dev->of_node, "slic-spi", 0);
	if (spi_np) {
		spi_pdev = of_find_device_by_node(spi_np);
		of_node_put(spi_np);
		if (spi_pdev)
			fxs->slic_spi = to_spi_device(&spi_pdev->dev);
	}
	if (!fxs->slic_spi)
		dev_warn(dev, "no 'slic-spi' phandle: SLIC control bus unavailable\n");

	/* AFE window: mapped only when explicitly enabled (0x1fbd0000 is a fatal address today) */
	if (afe_enable) {
		void __iomem *afe = devm_platform_ioremap_resource_byname(pdev, "afe");
		if (IS_ERR(afe))
			return dev_err_probe(dev, PTR_ERR(afe), "afe ioremap\n");
		fxs->afe = afe;
		dev_warn(dev, "AFE mapped by request (afe_enable=1)\n");
	}

	fxs->devt = 0;
	ret = alloc_chrdev_region(&fxs->devt, 0, 1, FXS_DEV_NAME);
	if (ret)
		return ret;

	cdev_init(&fxs->cdev, &fxs_fops);
	fxs->cdev.owner = THIS_MODULE;
	ret = cdev_add(&fxs->cdev, fxs->devt, 1);
	if (ret)
		goto err_region;

	if (!fxs_class) {
		fxs_class = class_create(FXS_DEV_NAME);
		if (IS_ERR(fxs_class)) {
			ret = PTR_ERR(fxs_class);
			fxs_class = NULL;
			goto err_cdev;
		}
	}

	fxs->chrdev = device_create_with_groups(fxs_class, dev, fxs->devt, fxs,
						fxs_groups, FXS_DEV_NAME);
	if (IS_ERR(fxs->chrdev)) {
		ret = PTR_ERR(fxs->chrdev);
		goto err_class;
	}

	platform_set_drvdata(pdev, fxs);
	fxs_active = fxs;

	ret = en75xx_pcm_start(fxs);
	if (ret == -EOPNOTSUPP)
		dev_info(dev,
			 "AFE disabled (afe_enable=0): device node is up, PCM/SLIC stay off. This is M0 of the bring-up.\n");
	else if (ret)
		dev_warn(dev, "PCM start failed: %d (node still usable for diagnostics)\n", ret);

	hrtimer_init(&fxs->pcm_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	fxs->pcm_timer.function = en75xx_pcm_tick;
	if (fxs->pcm_ready)
		hrtimer_start(&fxs->pcm_timer, ms_to_ktime(FXS_BLOCK_MS),
			      HRTIMER_MODE_REL);

	INIT_DELAYED_WORK(&fxs->init_work, en75xx_init_work);
	INIT_DELAYED_WORK(&fxs->poll_work, en75xx_poll_work);
	schedule_delayed_work(&fxs->init_work, msecs_to_jiffies(500));
	schedule_delayed_work(&fxs->poll_work, msecs_to_jiffies(1000));

	dev_info(dev, "/dev/%s registered (PCM%u, termination EN75XX/0)\n",
		 FXS_DEV_NAME, pcm_channel);
	return 0;

err_class:
	class_destroy(fxs_class);
	fxs_class = NULL;
err_cdev:
	cdev_del(&fxs->cdev);
err_region:
	unregister_chrdev_region(fxs->devt, 1);
	return ret;
}

static void en75xx_fxs_remove(struct platform_device *pdev)
{
	struct en75xx_fxs *fxs = platform_get_drvdata(pdev);

	fxs_active = NULL;
	cancel_delayed_work_sync(&fxs->init_work);
	cancel_delayed_work_sync(&fxs->poll_work);
	hrtimer_cancel(&fxs->pcm_timer);

	if (fxs->slic_ready) {
		mutex_lock(&fxs->spi_lock);
		dxs_set_opmode_locked(fxs, 0, DXS_OPMODE_DISCONNECT, 0);
		mutex_unlock(&fxs->spi_lock);
	}
	en75xx_pcm_stop(fxs);

	if (fxs->clk_slic)
		clk_disable_unprepare(fxs->clk_slic);
	if (fxs->clk_spi)
		clk_disable_unprepare(fxs->clk_spi);

	device_destroy(fxs_class, fxs->devt);
	cdev_del(&fxs->cdev);
	unregister_chrdev_region(fxs->devt, 1);
}

static const struct of_device_id en75xx_fxs_of_match[] = {
	{ .compatible = "airoha,en7581-fxs" },
	{ }
};
MODULE_DEVICE_TABLE(of, en75xx_fxs_of_match);

static struct platform_driver en75xx_fxs_driver = {
	.probe	= en75xx_fxs_probe,
	.remove	= en75xx_fxs_remove,
	.driver	= {
		.name		= "en75xx-fxs",
		.of_match_table	= en75xx_fxs_of_match,
	},
};
module_platform_driver(en75xx_fxs_driver);

MODULE_DESCRIPTION("FXS/POTS glue for Airoha AN7581 (PEF31001 over SPI + AFE PCM)");
MODULE_AUTHOR("port of rtl9617c-fxs to AN7581 / HM2004-DU");
MODULE_LICENSE("GPL");
