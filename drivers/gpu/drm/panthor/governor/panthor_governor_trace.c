// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2025 ARM Limited. All rights reserved. */

#define CREATE_TRACE_POINTS
#include "panthor_governor_trace.h"

#define BUF_SIZE 256
#define DEVICE_NAME_SIZE 128
void panthor_governor_trace_generic(struct device *dev, const char *fmt, ...)
{
	va_list args;
	int i;
	char buf[BUF_SIZE], dname[DEVICE_NAME_SIZE];

	va_start(args, fmt);
	i = vscnprintf(buf, BUF_SIZE, fmt, args);
	va_end(args);

	WARN(i == BUF_SIZE - 1, "formatting governor generic trace doesn't fit into temporary buffer, truncating");

	if (dev)
		snprintf(dname, DEVICE_NAME_SIZE, "%s", dev_name(dev));
	else
		snprintf(dname, DEVICE_NAME_SIZE, "%s", "Unknown");

	trace_panthor_governor_generic(dname, buf);
}
