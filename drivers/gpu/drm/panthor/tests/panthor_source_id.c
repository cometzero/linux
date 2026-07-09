// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2025 Arm ltd. */

#include <kunit/test.h>

#include "panthor_kunit_helpers.h"

static char dev_err_buffer[4096];

static void replacement_panthor_dev_err(const struct device *dev, const char *fmt,
	struct va_format *vaf)
{
	snprintf(dev_err_buffer, sizeof(dev_err_buffer), "%pV", vaf);
}

struct source_id_decoding {
	u32 source_id;
	u32 access_type;
	const char *msg;
};

static void panthor_verify_decodings(struct kunit *test, const struct source_id_decoding *arr,
	size_t num, void (*print)(struct panthor_device *, u32, u32))
{
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);

	kunit_activate_static_stub(test, _panthor_dev_err, replacement_panthor_dev_err);
	for (size_t i = 0; i < num; ++i) {
		print(ptdev, arr[i].source_id, arr[i].access_type << 8);
		KUNIT_EXPECT_STREQ_MSG(test, dev_err_buffer, arr[i].msg,
					"\taccess_type 0x%X", arr[i].access_type);
	}
	kunit_deactivate_static_stub(test, _panthor_dev_err);
}

static void panthor_source_id_10(struct kunit *test)
{
	const struct source_id_decoding dec[] = {
		/* shader read */
		{
			0x0600, 0x2,
			"[drm] *ERROR* Source id 0x0600: core type: shader core, shader core index: 0x3, requester: ic0 (Execution Engine 0 Instruction Cache)"
		},
		{
			0x0630, 0x2,
			"[drm] *ERROR* Source id 0x0630: core type: shader core, shader core index: 0x3, requester: invalid value (invalid value)"
		},
		{
			0x0aa0, 0x2,
			"[drm] *ERROR* Source id 0x0AA0: core type: shader core, shader core index: 0x5, requester: tb (Tile Buffer)"
		},

		/* shader write */
		{
			0x0600, 0x3,
			"[drm] *ERROR* Source id 0x0600: core type: shader core, shader core index: 0x3, requester: pcb (Performance Counter Block)"
		},
		{
			0x0640, 0x3,
			"[drm] *ERROR* Source id 0x0640: core type: shader core, shader core index: 0x3, requester: invalid value (invalid value)"
		},
		{
			0x0ac0, 0x3,
			"[drm] *ERROR* Source id 0x0AC0: core type: shader core, shader core index: 0x5, requester: tb0 (Tile Buffer, entry 0)"
		},

		/* L2 */
		{
			0x4000, 0x2,
			"[drm] *ERROR* Source id 0x4000: core type: invalid"
		},
		{
			0x4200, 0x2,
			"[drm] *ERROR* Source id 0x4200: core type: level 2 cache, slice index: 7"
		},
		{
			0x4600, 0x2,
			"[drm] *ERROR* Source id 0x4600: core type: level 2 cache, slice index: 6"
		},
		{
			0x4000, 0x3,
			"[drm] *ERROR* Source id 0x4000: core type: invalid"
		},
		{
			0x4200, 0x3,
			"[drm] *ERROR* Source id 0x4200: core type: level 2 cache, slice index: 7"
		},
		{
			0x4600, 0x3,
			"[drm] *ERROR* Source id 0x4600: core type: level 2 cache, slice index: 6"
		},

		/* memory */
		{ 0x6000, 0x2, "[drm] *ERROR* Source id 0x6000: core type: memory system" },
		{ 0x6000, 0x3, "[drm] *ERROR* Source id 0x6000: core type: memory system" },

		/* tiler */
		{
			0x6630, 0x2,
			"[drm] *ERROR* Source id 0x6630: core type: tiler, requester: idx (Index array)"
		},
		{
			0x6700, 0x2,
			"[drm] *ERROR* Source id 0x6700: core type: tiler"
		},
		{
			0x6640, 0x2,
			"[drm] *ERROR* Source id 0x6640: core type: tiler, requester: invalid value (invalid value)"
		},
		{
			0x6620, 0x3,
			"[drm] *ERROR* Source id 0x6620: core type: tiler, requester: tcu_pcb (Tiler control unit (descriptors), Performance Counters)"
		},
		{
			0x6700, 0x3,
			"[drm] *ERROR* Source id 0x6700: core type: tiler"
		},
		{
			0x6640, 0x3,
			"[drm] *ERROR* Source id 0x6640: core type: tiler, requester: invalid value (invalid value)"
		},

		/* MMU */
		{ 0x6e00, 0x2, "[drm] *ERROR* Source id 0x6E00: core type: MMU" },
		{ 0x6e00, 0x3, "[drm] *ERROR* Source id 0x6E00: core type: MMU" },

		/* CSF execute */
		{
			0x7c00, 0x1,
			"[drm] *ERROR* Source id 0x7C00: core type: CSF, JASID: 0, requester: invalid value (invalid value)"
		},
		{
			0x7c30, 0x1,
			"[drm] *ERROR* Source id 0x7C30: core type: CSF, JASID: 0, requester: invalid value (invalid value)"
		},
		{
			0x7cc0, 0x1,
			"[drm] *ERROR* Source id 0x7CC0: core type: CSF, JASID: 0, requester: invalid value (invalid value)"
		},
		{
			0x7ce0, 0x1,
			"[drm] *ERROR* Source id 0x7CE0: core type: CSF, JASID: 0, requester: invalid value (invalid value)"
		},

		/* CSF read */
		{
			0x7c00, 0x2,
			"[drm] *ERROR* Source id 0x7C00: core type: CSF, JASID: 0, requester: pref0 (CSHW instruction prefetcher)"
		},
		{
			0x7d00, 0x2,
			"[drm] *ERROR* Source id 0x7D00: core type: CSF, JASID: !0, requester: pref0 (CSHW instruction prefetcher)"
		},
		{
			0x7c30, 0x2,
			"[drm] *ERROR* Source id 0x7C30: core type: CSF, JASID: 0, requester: invalid value (invalid value)"
		},
		{
			0x7cc0, 0x2,
			"[drm] *ERROR* Source id 0x7CC0: core type: CSF, JASID: 0, requester: lsu (CSHW load/store unit)"
		},
		{
			0x7dc0, 0x2,
			"[drm] *ERROR* Source id 0x7DC0: core type: CSF, JASID: !0, requester: lsu (CSHW load/store unit)"
		},
		{
			0x7ce0, 0x2,
			"[drm] *ERROR* Source id 0x7CE0: core type: CSF, JASID: 0, requester: invalid value (invalid value)"
		},

		/* CSF write */
		{
			0x7c00, 0x3,
			"[drm] *ERROR* Source id 0x7C00: core type: CSF, JASID: 0, requester: invalid value (invalid value)"
		},
		{
			0x7c80, 0x3,
			"[drm] *ERROR* Source id 0x7C80: core type: CSF, JASID: 0, requester: pcb0 (Performance Counters)"
		},
		{
			0x7d80, 0x3,
			"[drm] *ERROR* Source id 0x7D80: core type: CSF, JASID: !0, requester: pcb0 (Performance Counters)"
		},
		{
			0x7cd0, 0x3,
			"[drm] *ERROR* Source id 0x7CD0: core type: CSF, JASID: 0, requester: mcu (MCU/FW)"
		},
		{
			0x7dd0, 0x3,
			"[drm] *ERROR* Source id 0x7DD0: core type: CSF, JASID: !0, requester: mcu (MCU/FW)"
		},
		{
			0x7ce0, 0x3,
			"[drm] *ERROR* Source id 0x7CE0: core type: CSF, JASID: 0, requester: invalid value (invalid value)"
		},

		/* invalid subsystem */
		{ 0x7e00, 0x1, "[drm] *ERROR* Source id 0x7E00: core type: invalid" },
	};

	panthor_verify_decodings(test, dec, ARRAY_SIZE(dec), panthor_device_fault_source_show_10);
}

static void panthor_source_id_14(struct kunit *test)
{
	const struct source_id_decoding dec[] = {
		/* shader read */
		{
			0x00c0, 0x2,
			"[drm] *ERROR* Source id 0x00C0: core type: shader core, shader core index: 0x3, requester: ic0 (Execution Engine 0 Instruction Cache)"
		},
		{
			0x00c8, 0x2,
			"[drm] *ERROR* Source id 0x00C8: core type: shader core, shader core index: 0x3, requester: invalid value (invalid value)"
		},
		{
			0x0151, 0x2,
			"[drm] *ERROR* Source id 0x0151: core type: shader core, shader core index: 0x5, requester: invalid value (invalid value)"
		},

		/* shader write */
		{
			0x00c0, 0x3,
			"[drm] *ERROR* Source id 0x00C0: core type: shader core, shader core index: 0x3, requester: pcb (Performance Counter Block)"
		},
		{
			0x0151, 0x3,
			"[drm] *ERROR* Source id 0x0151: core type: shader core, shader core index: 0x5, requester: invalid value (invalid value)"
		},

		/* L2 */
		{
			0x10c0, 0x2,
			"[drm] *ERROR* Source id 0x10C0: core type: level 2 cache, slice index: 0x3"
		},
		{
			0x10c0, 0x3,
			"[drm] *ERROR* Source id 0x10C0: core type: level 2 cache, slice index: 0x3"
		},

		/* tiler */
		{
			0x20c0, 0x2,
			"[drm] *ERROR* Source id 0x20C0: core type: tiler, requester: pf (Primitive fetcher (position data))"
		},
		{
			0x20c4, 0x2,
			"[drm] *ERROR* Source id 0x20C4: core type: tiler, requester: invalid value (invalid value)"
		},
		{
			0x20d0, 0x3,
			"[drm] *ERROR* Source id 0x20D0: core type: tiler, requester: plw (Polygon list writer)"
		},
		{
			0x20d1, 0x3,
			"[drm] *ERROR* Source id 0x20D1: core type: tiler, requester: invalid value (invalid value)"
		},

		/* MMU */
		{ 0x3000, 0x2, "[drm] *ERROR* Source id 0x3000: core type: MMU" },
		{ 0x3000, 0x3, "[drm] *ERROR* Source id 0x3000: core type: MMU" },

		/* CSF execute */
		{
			0x4000, 0x1,
			"[drm] *ERROR* Source id 0x4000: core type: CSF, requester: invalid value (invalid value)"
		},
		{
			0x4001, 0x1,
			"[drm] *ERROR* Source id 0x4001: core type: CSF, requester: invalid value (invalid value)"
		},
		{
			0x401D, 0x1,
			"[drm] *ERROR* Source id 0x401D: core type: CSF, requester: invalid value (invalid value)"
		},
		{
			0x401E, 0x1,
			"[drm] *ERROR* Source id 0x401E: core type: CSF, requester: invalid value (invalid value)"
		},

		/* CSF read */
		{
			0x4000, 0x2,
			"[drm] *ERROR* Source id 0x4000: core type: CSF, requester: pref0_jasid0 (CSHW instruction prefetcher, JASID 0)"
		},
		{
			0x4001, 0x2,
			"[drm] *ERROR* Source id 0x4001: core type: CSF, requester: invalid value (invalid value)"
		},
		{
			0x401D, 0x2,
			"[drm] *ERROR* Source id 0x401D: core type: CSF, requester: mcu_other (MCU (firmware), JASID > 0)"
		},
		{
			0x401E, 0x2,
			"[drm] *ERROR* Source id 0x401E: core type: CSF, requester: invalid value (invalid value)"
		},

		/* CSF write */
		{
			0x4001, 0x3,
			"[drm] *ERROR* Source id 0x4001: core type: CSF, requester: invalid value (invalid value)"
		},
		{
			0x4008, 0x3,
			"[drm] *ERROR* Source id 0x4008: core type: CSF, requester: pcb0_jasid0 (Performance Counters, JASID 0)"
		},
		{
			0x401D, 0x3,
			"[drm] *ERROR* Source id 0x401D: core type: CSF, requester: mcu_other (MCU/FW, JASID > 0)"
		},
		{
			0x401E, 0x3,
			"[drm] *ERROR* Source id 0x401E: core type: CSF, requester: invalid value (invalid value)"
		},

		/* memory */
		{ 0x5000, 0x2, "[drm] *ERROR* Source id 0x5000: core type: memory system" },
		{ 0x5000, 0x3, "[drm] *ERROR* Source id 0x5000: core type: memory system" },

		/* invalid subsystem */
		{ 0x6000, 0x1, "[drm] *ERROR* Source id 0x6000: core type: invalid" },
	};

	panthor_verify_decodings(test, dec, ARRAY_SIZE(dec), panthor_device_fault_source_show_14);
}



static struct kunit_case source_id_tests[] = {
	KUNIT_CASE(panthor_source_id_10),
	KUNIT_CASE(panthor_source_id_14),
	{}
};

static int panthor_source_id_test_init(struct kunit *test)
{
	int ret;

	panthor_kunit_context_init(test);

	ret = panthor_kunit_helper_panthor_device_test_init(test);
	KUNIT_ASSERT_EQ(test, ret, 0);

	return 0;
}

static struct kunit_suite source_id_test_suite = {
	.name = "panthor_source_id_test",
	.test_cases = source_id_tests,
	.init = panthor_source_id_test_init,
};

kunit_test_suite(source_id_test_suite);
