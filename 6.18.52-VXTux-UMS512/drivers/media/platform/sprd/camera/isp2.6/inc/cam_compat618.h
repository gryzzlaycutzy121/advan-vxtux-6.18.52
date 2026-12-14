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
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/seq_file.h>
#include <linux/vmalloc.h>
/* sprd_cam_pw_on/off, sprd_cam_domain_eb/disable (drivers/pmdomain/sprd) */
#include <linux/berry_compat.h>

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

/*
 * Vendor 5.4 syscon_get_args_by_name(). On this SoC the DT carries one
 * property per name, e.g. dcam_all_reset = <&mm_ahb_regs 0x4 0x8000>
 * (verified on the stock DT), so: read the phandle-led u32 array, copy the
 * cells after the phandle, return how many there were. @size is the
 * caller's buffer in BYTES (the driver passes sizeof(args)).
 */
static inline int syscon_get_args_by_name(struct device_node *np,
		const char *name, int size, unsigned int *out_args)
{
	int n = of_property_count_u32_elems(np, name), i;
	u32 v;

	if (n < 2)
		return n < 0 ? n : -EINVAL;
	for (i = 1; i < n && (i - 1) < size / (int)sizeof(*out_args); i++) {
		if (of_property_read_u32_index(np, name, i, &v))
			return -EINVAL;
		out_args[i - 1] = v;
	}
	return n - 1;
}

#endif
