/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * afe-an7581.h - Airoha AN7581 AFE (audio front end) register map
 *
 * Register names/offsets come from the public AN7581 ASoC AFE RFC
 * (sound/soc/airoha/an7581/an7581-afe-pcm.c, 2025-08-01) which matches the
 * vendor an7581-pcm.ko write sequence 1:1, and from the reverse-engineered
 * vendor init captured in pots/docs/02-afe-and-vendor-init.md.
 *
 * WARNING: the AFE window at 0x1fbd0000 hangs the SoC on this board until the
 * chip_scu clock/reset prerequisites are satisfied (see the fatal access map in
 * pots/docs/03).  Nothing in this file may be called unless
 * en75xx_fxs.afe_enable == 1, and nothing here touches chip_scu itself.
 */

#ifndef _EN75XX_AFE_AN7581_H_
#define _EN75XX_AFE_AN7581_H_

#define AFE_DAC_CON0		0x000
#define AFE_DL1_BASE		0x0a8
#define AFE_DL1_END		0x0ac
#define AFE_DL1_CUR		0x0b0
#define AFE_UL1_BASE		0x0c4
#define AFE_UL1_END		0x0c8
#define AFE_UL1_CUR		0x0cc
#define AFE_IRQ0_CON0		0x0e4
#define AFE_IRQ_STS		0x0f8
#define AFE_IRQ1_CON0		0x100

/* DAC_CON0 magic words used by an7581-pcm.ko (step 8/9 of the vendor init) */
#define AFE_DAC_CON0_PRE	0xf1051306u
#define AFE_DAC_CON0_RUN	0xf5071306u

/* Per-slot register pair + value, verbatim from an7581-pcm.ko .rodata */
struct afe_slot {
	u16 off1;
	u16 off2;
	u32 val;
};

static const struct afe_slot afe_slots[16] = {
	{ 0x004, 0x014, 0x10101000 }, { 0x008, 0x018, 0x10301020 },
	{ 0x00c, 0x01c, 0x10501040 }, { 0x010, 0x020, 0x10701060 },
	{ 0x048, 0x078, 0x10901080 }, { 0x04c, 0x07c, 0x10b010a0 },
	{ 0x050, 0x080, 0x10d010c0 }, { 0x054, 0x084, 0x10f010e0 },
	{ 0x058, 0x088, 0x11101100 }, { 0x05c, 0x08c, 0x11301120 },
	{ 0x060, 0x090, 0x11501140 }, { 0x064, 0x094, 0x11701160 },
	{ 0x068, 0x098, 0x11901180 }, { 0x06c, 0x09c, 0x11b011a0 },
	{ 0x070, 0x0a0, 0x11d011c0 }, { 0x074, 0x0a4, 0x11f011e0 },
};

/* DL1/UL1 base value shared by both registers in the vendor sequence */
#define AFE_DL1_FRAME_VAL	0x10301020u

static inline void afe_wr(void __iomem *afe, u32 off, u32 val)
{
	iowrite32(val, afe + off);
}

static inline u32 afe_rd(void __iomem *afe, u32 off)
{
	return ioread32(afe + off);
}

/*
 * Program the slot table + channel 1 buffer window.  Equivalent to steps 5-7 of
 * the vendor init, minus the chip_scu pokes (steps 2-4) which must be done by
 * the clock framework / ATF shim first.
 */
static inline void afe_configure(void __iomem *afe, phys_addr_t dl_phys,
				 phys_addr_t ul_phys, u32 bytes)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(afe_slots); i++) {
		afe_wr(afe, afe_slots[i].off1, afe_slots[i].val);
		afe_wr(afe, afe_slots[i].off2, afe_slots[i].val);
	}

	afe_wr(afe, 0x04, AFE_DL1_FRAME_VAL);
	afe_wr(afe, 0x14, AFE_DL1_FRAME_VAL);

	afe_wr(afe, AFE_DL1_BASE, (u32)dl_phys);
	afe_wr(afe, AFE_DL1_END, (u32)(dl_phys + bytes));
	afe_wr(afe, AFE_UL1_BASE, (u32)ul_phys);
	afe_wr(afe, AFE_UL1_END, (u32)(ul_phys + bytes));
}

static inline void afe_start(void __iomem *afe)
{
	/* vendor step 7: DL1_END := 1 (start trigger, not an address) */
	afe_wr(afe, AFE_DL1_END, 1);
	afe_wr(afe, AFE_DAC_CON0, AFE_DAC_CON0_PRE);
	udelay(1500);
	afe_wr(afe, AFE_DAC_CON0, AFE_DAC_CON0_RUN);
	udelay(1500);
}

static inline void afe_stop(void __iomem *afe)
{
	afe_wr(afe, AFE_DAC_CON0, 0);
	afe_wr(afe, AFE_IRQ0_CON0, 0);
	afe_wr(afe, AFE_IRQ1_CON0, 0);
}

#endif /* _EN75XX_AFE_AN7581_H_ */
