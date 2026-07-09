// SPDX-License-Identifier: GPL-2.0 or MIT
/* Copyright 2026 Arm ltd. */

#include <kunit/test.h>

#include <linux/of.h>
#include <linux/platform_device.h>

#include "tests/panthor_kunit_helpers.h"

#define POLICY_GROUP_DEFAULT_BITS 0ULL

struct mem_group_test_ctx {
	struct of_changeset cset;
	bool skip_changeset_revert;
};

static u64 policy_group_valid_bits = cpu_to_be64(0x7800000000000000);
static u8 policy_group_ids[] = {0x1, 0x2, 0x3};
static u64 policy_group_bits[] = {
	cpu_to_be64(0x0800000000000000),
	cpu_to_be64(0x1000000000000000),
	cpu_to_be64(0x2000000000000000),
};

static struct property policy_group_valid_bits_prop = {
	.name = "policy-group-valid-bits",
	.length = sizeof(u64),
	.value = &policy_group_valid_bits,
};

static struct property policy_group_ids_prop = {
	.name = "policy-group-ids",
	.length = sizeof(policy_group_ids),
	.value = policy_group_ids,
};

static struct property policy_group_bits_prop = {
	.name = "policy-group-bits",
	.length = sizeof(policy_group_bits),
	.value = policy_group_bits,
};

static int panthor_mem_of_property_add(struct of_changeset *cset,
				       struct device_node *np,
				       const struct property *pp)
{
	struct property *new_pp;

	new_pp = kzalloc(sizeof(*new_pp), GFP_KERNEL);
	if (!new_pp)
		return -ENOMEM;

	new_pp->name = kstrdup(pp->name, GFP_KERNEL);
	new_pp->value = kmemdup(pp->value, pp->length, GFP_KERNEL);
	new_pp->length = pp->length;
	if (!new_pp->name || !new_pp->value)
		goto err_free;

	/* mark the property as dynamic */
	of_property_set_flag(new_pp, OF_DYNAMIC);

	of_changeset_add_property(cset, np, new_pp);

	return 0;

 err_free:
	kfree(new_pp->name);
	kfree(new_pp->value);
	kfree(new_pp);

	return -ENOMEM;
}

static void mem_group_changeset_init_and_apply(struct kunit *test,
					       const char *node_name)
{
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct mem_group_test_ctx *test_ctx = (typeof(test_ctx))ctx->priv;
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	struct device_node *mock_of_node;

	/* Initilise of_changeset for use in tests */
	of_changeset_init(&test_ctx->cset);

	/* Create and link a mock of node to the changeset */
	mock_of_node = of_changeset_create_node(&test_ctx->cset, of_root, node_name);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, mock_of_node);
	ptdev->base.dev->of_node = mock_of_node;
	of_node_put(mock_of_node);

	/* Add memory group properties to the mock node */
	panthor_mem_of_property_add(&test_ctx->cset, mock_of_node,
				    &policy_group_valid_bits_prop);
	panthor_mem_of_property_add(&test_ctx->cset, mock_of_node,
				    &policy_group_ids_prop);
	panthor_mem_of_property_add(&test_ctx->cset, mock_of_node,
				    &policy_group_bits_prop);
	/* Apply the changeset to make the new node and properties visible to the driver */
	of_changeset_apply(&test_ctx->cset);
}

static void mem_group_changeset_remove(struct kunit *test)
{
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct mem_group_test_ctx *test_ctx = (typeof(test_ctx))ctx->priv;
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);

	ptdev->base.dev->of_node = NULL;
	if (!test_ctx->skip_changeset_revert)
		of_changeset_revert(&test_ctx->cset);
	of_changeset_destroy(&test_ctx->cset);
}

static int mem_group_test_init(struct kunit *test)
{
	int ret = 0;
	struct panthor_kunit_context *ctx;
	struct mem_group_test_ctx *test_ctx = kunit_kzalloc(test, sizeof(*test_ctx), GFP_KERNEL);

	panthor_kunit_context_init(test);
	ret = panthor_kunit_helper_panthor_device_test_init(test);
	KUNIT_ASSERT_EQ(test, ret, 0);
	ctx = (typeof(ctx))test->priv;
	ctx->priv = test_ctx;
	mem_group_changeset_init_and_apply(test, "mock_node0");
	test_ctx->skip_changeset_revert = false;

	return ret;
}

static void mem_group_test_exit(struct kunit *test)
{
	mem_group_changeset_remove(test);
}

static void test_mem_group_props_parsing(struct kunit *test)
{
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct mem_group_test_ctx *test_ctx = (typeof(test_ctx))ctx->priv;
	int ret;

	ret = panthor_device_parse_mem_policy_groups(ptdev);
	KUNIT_ASSERT_EQ(test, ret, 0);
}


static void test_valid_mem_group_ids(struct kunit *test)
{
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct mem_group_test_ctx *test_ctx = (typeof(test_ctx))ctx->priv;
	u8 valid_group_ids[] = {0x1, 0x2, 0x3};
	int ret;

	ret = panthor_device_parse_mem_policy_groups(ptdev);
	KUNIT_ASSERT_EQ(test, ret, 0);

	for (int i = 0; i < ARRAY_SIZE(valid_group_ids); i++) {
		u8 group_id = valid_group_ids[i];
		u64 group_bits;
		bool is_valid = panthor_device_mem_policy_groups_lookup(ptdev, group_id,
							     &group_bits);
		KUNIT_ASSERT_TRUE(test, is_valid);
		KUNIT_ASSERT_EQ(test, group_bits, be64_to_cpu(policy_group_bits[i]));
	}
}

static void test_invalid_mem_group_ids(struct kunit *test)
{
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct mem_group_test_ctx *test_ctx = (typeof(test_ctx))ctx->priv;
	int ret;
	u8 invalid_group_ids[] = {0x4, 0xFF};

	ret = panthor_device_parse_mem_policy_groups(ptdev);
	KUNIT_ASSERT_EQ(test, ret, 0);

	for (int i = 0; i < ARRAY_SIZE(invalid_group_ids); i++) {
		u8 group_id = invalid_group_ids[i];
		u64 group_bits;
		bool is_valid = panthor_device_mem_policy_groups_lookup(ptdev, group_id,
							     &group_bits);
		KUNIT_ASSERT_FALSE(test, is_valid);
	}
}

static void test_mem_group_ids_with_no_mem_group_props(struct kunit *test)
{
	struct panthor_device *ptdev = panthor_kunit_helper_get_ptdev(test);
	struct panthor_kunit_context *ctx = (typeof(ctx))test->priv;
	struct mem_group_test_ctx *test_ctx = (typeof(test_ctx))ctx->priv;
	int ret;
	u8 group_ids[] = {0x1, 0x2, 0x3};

	/* Remove memory group properties from DT */
	ret = of_changeset_revert(&test_ctx->cset);
	KUNIT_ASSERT_EQ(test, ret, 0);
	test_ctx->skip_changeset_revert = true;

	ret = panthor_device_parse_mem_policy_groups(ptdev);
	KUNIT_ASSERT_EQ(test, ret, 0);

	/**
	 * In absence of memory group properties, all group IDs should be considered valid and
	 * return default policy group bits.
	 */
	for (int i = 0; i < ARRAY_SIZE(group_ids); i++) {
		u8 group_id = group_ids[i];
		u64 group_bits;
		bool is_valid = panthor_device_mem_policy_groups_lookup(ptdev, group_id,
							     &group_bits);
		KUNIT_ASSERT_TRUE(test, is_valid);
		KUNIT_ASSERT_EQ(test, group_bits, POLICY_GROUP_DEFAULT_BITS);
	}
}

static struct kunit_case panthor_mem_group_tests[] = {
	KUNIT_CASE(test_mem_group_props_parsing),
	KUNIT_CASE(test_valid_mem_group_ids),
	KUNIT_CASE(test_invalid_mem_group_ids),
	KUNIT_CASE(test_mem_group_ids_with_no_mem_group_props),
	{ /* SENTINEL */ },
};

static struct kunit_suite mem_group_test_suite = {
	.name = "panthor_mem_group_test",
	.test_cases = panthor_mem_group_tests,
	.init = mem_group_test_init,
	.exit = mem_group_test_exit,
};

kunit_test_suite(mem_group_test_suite);
