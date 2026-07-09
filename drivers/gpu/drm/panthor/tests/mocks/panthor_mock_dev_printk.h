/* SPDX-License-Identifier: GPL-2.0 or MIT */
/* Copyright 2025 Arm ltd. */

#ifndef PANTHOR_DEV_PRINTK_H
#define PANTHOR_DEV_PRINTK_H

#include <linux/dev_printk.h>

void _panthor_dev_err(const struct device *dev, const char *fmt, struct va_format *vaf);
void panthor_dev_err(const struct device *dev, const char *fmt, ...);

#define _dev_err(dev, fmt, ...) panthor_dev_err(dev, fmt, ##__VA_ARGS__)

#endif
