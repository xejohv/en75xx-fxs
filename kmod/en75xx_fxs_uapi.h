/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * en75xx_fxs_uapi.h - /dev/en75xx-fxs0 userspace ABI
 *
 * ABI is byte-for-byte identical to the rtl9617c-fxs /dev/fxs0 ABI
 * (FXS_IOC_MAGIC 'F', commands 1..6, 8 kHz S16_LE full-duplex PCM in
 * read()/write()).  Keeping the numbers identical is deliberate: the
 * unmodified fxs-h248d, fxs-bridge and any Asterisk/PJSIP glue that speaks
 * this ABI work without a single source change.
 *
 * Consumer contract (from the stock H3C /etc/config/onu-voice comment):
 *   one FXS port -> /dev/en75xx-fxs0 on PCM channel PCM0,
 *   termination id EN75XX/0.
 */

#ifndef _EN75XX_FXS_UAPI_H_
#define _EN75XX_FXS_UAPI_H_

#ifdef __KERNEL__
#include <linux/ioctl.h>
#include <linux/types.h>
#else
#include <sys/ioctl.h>
#include <stdint.h>
#endif

#define FXS_IOC_MAGIC		'F'

/* int *: 0 = on-hook, 1 = off-hook */
#define FXS_IOC_GET_HOOK	_IOR(FXS_IOC_MAGIC, 1, int)
/* int *: enum fxs_line_state */
#define FXS_IOC_SET_STATE	_IOW(FXS_IOC_MAGIC, 2, int)
/* int *: enum fxs_ring_mode */
#define FXS_IOC_SET_RING	_IOW(FXS_IOC_MAGIC, 3, int)
/* int *: enum fxs_tone_mode */
#define FXS_IOC_SET_TONE	_IOW(FXS_IOC_MAGIC, 4, int)
/* int *: 0 = off, 1 = on (SLIC test loop, bit-exact self test) */
#define FXS_IOC_SET_LOOPBACK	_IOW(FXS_IOC_MAGIC, 5, int)
/* int *: enum fxs_ac_profile */
#define FXS_IOC_SET_AC_PROFILE	_IOW(FXS_IOC_MAGIC, 6, int)

enum fxs_line_state {
	FXS_ST_DISCONNECT = 0,
	FXS_ST_STANDBY    = 1,
	FXS_ST_ACTIVE     = 2,
	FXS_ST_POLREV     = 3,
	FXS_ST_RING       = 4,
};

enum fxs_ac_profile {
	FXS_AC_600R = 0,	/* 600 ohm flat */
	FXS_AC_CN   = 1,	/* China PSTN 200+680||100nF */
	FXS_AC_RAW  = 2,	/* filters bypassed */
};

enum fxs_slic_type {
	FXS_SLIC_AUTO     = 0,
	FXS_SLIC_LE964X   = 1,
	FXS_SLIC_PEF31001 = 2,
};

enum fxs_ring_mode {
	FXS_RING_OFF     = 0,
	FXS_RING_CADENCE = 1,	/* CN PSTN 1s on / 4s off, ring trip */
	FXS_RING_CONT    = 2,
};

enum fxs_tone_mode {
	FXS_TONE_OFF      = 0,
	FXS_TONE_DIAL     = 1,	/* 450 Hz continuous (CN) */
	FXS_TONE_US_DIAL  = 2,	/* 350+440 Hz */
	FXS_TONE_JP_DIAL  = 3,	/* 400 Hz */
	FXS_TONE_BUSY     = 4,	/* 450 Hz 350/350 */
	FXS_TONE_RINGBACK = 5,	/* 450 Hz 1000/4000 */
	FXS_TONE_CED      = 6,	/* 2100 Hz answer tone */
	FXS_TONE_1KHZ     = 7,	/* calibration tone */
};

#endif /* _EN75XX_FXS_UAPI_H_ */
