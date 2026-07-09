// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2025 Arm ltd. */

#include <linux/compiler_attributes.h>
#include <kunit/static_stub.h>
#include "panthor_mock_dev_printk.h"
#undef _dev_err

void _panthor_dev_err(const struct device *dev, const char *fmt,
	struct va_format *vaf)
{
	KUNIT_STATIC_STUB_REDIRECT(_panthor_dev_err, dev, fmt, vaf);
	_dev_err(dev, "%pV", vaf);
}

__printf(2, 3)
void panthor_dev_err(const struct device *dev, const char *fmt, ...)
{
	struct va_format vaf;
	va_list args;

	va_start(args, fmt);
	vaf.fmt = fmt;
	vaf.va = &args;
	_panthor_dev_err(dev, "%pV", &vaf);
	va_end(args);
}
