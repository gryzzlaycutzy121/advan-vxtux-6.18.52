/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * VXTux 6.18 port shims for the 5.4 isp2.6 camera driver, force-included by
 * the Makefile. Only things 6.18 removed outright live here; call sites that
 * had a direct modern spelling were converted in place (timespec64,
 * ktime_get_ts64, timer_setup, void .remove).
 */
#ifndef _CAM_COMPAT618_H_
#define _CAM_COMPAT618_H_

#include <linux/time64.h>
#include <linux/ktime.h>

/*
 * struct timeval is userspace-only in 6.18 (uapi/linux/time.h hides it under
 * __KERNEL__). The driver keeps frame timestamps in it and copies tv_sec/
 * tv_usec into its own uapi structs (sprd_img.h uses u32 fields), so a
 * kernel-private struct with the old layout is enough.
 */
struct timeval {
	__kernel_old_time_t	tv_sec;
	__kernel_suseconds_t	tv_usec;
};

static inline struct timeval ktime_to_timeval(ktime_t kt)
{
	struct timespec64 ts = ktime_to_timespec64(kt);
	struct timeval tv = { .tv_sec = ts.tv_sec, .tv_usec = ts.tv_nsec / NSEC_PER_USEC };

	return tv;
}

#endif
