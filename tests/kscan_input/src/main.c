/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <zephyr/device.h>
#include <zephyr/drivers/kscan.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

struct captured_event {
	uint32_t row;
	uint32_t col;
	bool pressed;
};

static const struct device *const kscan_dev = DEVICE_DT_GET(DT_NODELABEL(kscan_input));
static const struct device *const input_dev = DEVICE_DT_GET(DT_NODELABEL(fake_input_device));
static const struct device *const debounced_kscan_dev =
	DEVICE_DT_GET(DT_NODELABEL(kscan_input_debounced));
static const struct device *const debounced_input_dev =
	DEVICE_DT_GET(DT_NODELABEL(fake_debounced_input_device));

static struct captured_event events[16];
static size_t event_count;

static int fake_input_init(const struct device *dev)
{
	ARG_UNUSED(dev);
	return 0;
}

DEVICE_DT_DEFINE(DT_NODELABEL(fake_input_device), fake_input_init, NULL, NULL, NULL, PRE_KERNEL_1,
		 CONFIG_KERNEL_INIT_PRIORITY_DEVICE, NULL);
DEVICE_DT_DEFINE(DT_NODELABEL(fake_debounced_input_device), fake_input_init, NULL, NULL, NULL,
		 PRE_KERNEL_1, CONFIG_KERNEL_INIT_PRIORITY_DEVICE, NULL);

static void capture_callback(const struct device *dev, uint32_t row, uint32_t col, bool pressed)
{
	ARG_UNUSED(dev);

	zassert_true(event_count < ARRAY_SIZE(events));
	events[event_count++] = (struct captured_event){
		.row = row,
		.col = col,
		.pressed = pressed,
	};
}

static void reset_capture(const struct device *dev)
{
	event_count = 0;
	zassert_ok(kscan_disable_callback(dev));
	zassert_ok(kscan_config(dev, capture_callback));
	zassert_ok(kscan_enable_callback(dev));
}

static void assert_event(size_t index, uint32_t row, uint32_t col, bool pressed)
{
	zassert_true(index < event_count, "missing event %u", (unsigned int)index);
	zassert_equal(events[index].row, row);
	zassert_equal(events[index].col, col);
	zassert_equal(events[index].pressed, pressed);
}

ZTEST(kscan_input, test_single_press)
{
	reset_capture(kscan_dev);

	zassert_ok(input_report_key(input_dev, INPUT_KEY_0, 1, true, K_FOREVER));

	zassert_equal(event_count, 1);
	assert_event(0, 0, 0, true);
}

ZTEST(kscan_input, test_single_release)
{
	reset_capture(kscan_dev);

	zassert_ok(input_report_key(input_dev, INPUT_KEY_0, 1, true, K_FOREVER));
	zassert_ok(input_report_key(input_dev, INPUT_KEY_0, 0, true, K_FOREVER));

	zassert_equal(event_count, 2);
	assert_event(0, 0, 0, true);
	assert_event(1, 0, 0, false);
}

ZTEST(kscan_input, test_multiple_simultaneous_keys)
{
	reset_capture(kscan_dev);

	zassert_ok(input_report_key(input_dev, INPUT_KEY_0, 1, true, K_FOREVER));
	zassert_ok(input_report_key(input_dev, INPUT_KEY_3, 1, true, K_FOREVER));
	zassert_ok(input_report_key(input_dev, INPUT_KEY_0, 0, true, K_FOREVER));
	zassert_ok(input_report_key(input_dev, INPUT_KEY_3, 0, true, K_FOREVER));

	zassert_equal(event_count, 4);
	assert_event(0, 0, 0, true);
	assert_event(1, 1, 1, true);
	assert_event(2, 0, 0, false);
	assert_event(3, 1, 1, false);
}

ZTEST(kscan_input, test_duplicate_suppression)
{
	reset_capture(kscan_dev);

	zassert_ok(input_report_key(input_dev, INPUT_KEY_1, 1, true, K_FOREVER));
	zassert_ok(input_report_key(input_dev, INPUT_KEY_1, 1, true, K_FOREVER));
	zassert_ok(input_report_key(input_dev, INPUT_KEY_1, 0, true, K_FOREVER));
	zassert_ok(input_report_key(input_dev, INPUT_KEY_1, 0, true, K_FOREVER));

	zassert_equal(event_count, 2);
	assert_event(0, 0, 1, true);
	assert_event(1, 0, 1, false);
}

ZTEST(kscan_input, test_unknown_code_ignored)
{
	reset_capture(kscan_dev);

	zassert_ok(input_report_key(input_dev, INPUT_KEY_5, 1, true, K_FOREVER));

	zassert_equal(event_count, 0);
}

ZTEST(kscan_input, test_non_key_event_ignored)
{
	reset_capture(kscan_dev);

	zassert_ok(input_report_abs(input_dev, INPUT_ABS_X, 42, true, K_FOREVER));

	zassert_equal(event_count, 0);
}

ZTEST(kscan_input, test_rapid_alternating_presses)
{
	reset_capture(kscan_dev);

	zassert_ok(input_report_key(input_dev, INPUT_KEY_0, 1, true, K_FOREVER));
	zassert_ok(input_report_key(input_dev, INPUT_KEY_1, 1, true, K_FOREVER));
	zassert_ok(input_report_key(input_dev, INPUT_KEY_0, 0, true, K_FOREVER));
	zassert_ok(input_report_key(input_dev, INPUT_KEY_1, 0, true, K_FOREVER));
	zassert_ok(input_report_key(input_dev, INPUT_KEY_2, 1, true, K_FOREVER));
	zassert_ok(input_report_key(input_dev, INPUT_KEY_2, 0, true, K_FOREVER));

	zassert_equal(event_count, 6);
	assert_event(0, 0, 0, true);
	assert_event(1, 0, 1, true);
	assert_event(2, 0, 0, false);
	assert_event(3, 0, 1, false);
	assert_event(4, 1, 0, true);
	assert_event(5, 1, 0, false);
}

ZTEST(kscan_input, test_debounce_requires_stable_state)
{
	reset_capture(debounced_kscan_dev);

	zassert_ok(input_report_key(debounced_input_dev, INPUT_KEY_0, 1, true, K_FOREVER));
	zassert_equal(event_count, 0);
	k_sleep(K_MSEC(40));

	zassert_equal(event_count, 1);
	assert_event(0, 0, 0, true);

	zassert_ok(input_report_key(debounced_input_dev, INPUT_KEY_0, 0, true, K_FOREVER));
	zassert_equal(event_count, 1);
	k_sleep(K_MSEC(40));

	zassert_equal(event_count, 2);
	assert_event(1, 0, 0, false);
}

ZTEST(kscan_input, test_debounce_rejects_transient_different_key)
{
	reset_capture(debounced_kscan_dev);

	zassert_ok(input_report_key(debounced_input_dev, INPUT_KEY_0, 1, true, K_FOREVER));
	k_sleep(K_MSEC(40));
	zassert_equal(event_count, 1);
	assert_event(0, 0, 0, true);

	/* Simulate adc-keys reporting a ladder transition as KEY_1 for a full scan. */
	zassert_ok(input_report_key(debounced_input_dev, INPUT_KEY_0, 0, true, K_FOREVER));
	zassert_ok(input_report_key(debounced_input_dev, INPUT_KEY_1, 1, true, K_FOREVER));
	k_sleep(K_MSEC(40));
	zassert_equal(event_count, 1);
	zassert_ok(input_report_key(debounced_input_dev, INPUT_KEY_1, 0, true, K_FOREVER));

	k_sleep(K_MSEC(40));
	zassert_equal(event_count, 2);
	assert_event(1, 0, 0, false);
}

ZTEST_SUITE(kscan_input, NULL, NULL, NULL, NULL, NULL);
