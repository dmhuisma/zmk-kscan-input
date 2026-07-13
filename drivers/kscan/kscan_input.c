/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT zmk_kscan_input

#include <errno.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/drivers/kscan.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(zmk_kscan_input, CONFIG_ZMK_KSCAN_INPUT_LOG_LEVEL);

struct kscan_input_lookup_entry {
	uint16_t code;
	uint16_t mapping_index;
	bool occupied;
};

struct kscan_input_config {
	const struct device *input_dev;
	const uint32_t *mapping_cells;
	size_t mapping_count;
	size_t lookup_size;
	uint32_t debounce_period_ms;
	bool require_idle_before_press;
};

struct kscan_input_data {
	struct k_spinlock lock;
	const struct device *self;
	kscan_callback_t callback;
	bool enabled;
	bool *pressed;
	bool *pending;
	struct kscan_input_lookup_entry *lookup;
	uint32_t last_state_change_ms;
	struct k_work_delayable debounce_work;
};

static size_t kscan_input_hash(uint16_t code, size_t lookup_size)
{
	return ((uint32_t)code * 2654435761u) % lookup_size;
}

static int kscan_input_lookup_find(const struct kscan_input_config *cfg,
				   struct kscan_input_data *data, uint16_t code)
{
	size_t idx = kscan_input_hash(code, cfg->lookup_size);

	for (size_t checked = 0; checked < cfg->lookup_size; checked++) {
		const struct kscan_input_lookup_entry *entry = &data->lookup[idx];

		if (!entry->occupied) {
			return -ENOENT;
		}

		if (entry->code == code) {
			return entry->mapping_index;
		}

		idx = (idx + 1) % cfg->lookup_size;
	}

	return -ENOENT;
}

static int kscan_input_lookup_insert(const struct kscan_input_config *cfg,
				     struct kscan_input_data *data, uint16_t code,
				     uint16_t mapping_index)
{
	size_t idx = kscan_input_hash(code, cfg->lookup_size);

	for (size_t checked = 0; checked < cfg->lookup_size; checked++) {
		struct kscan_input_lookup_entry *entry = &data->lookup[idx];

		if (!entry->occupied) {
			entry->code = code;
			entry->mapping_index = mapping_index;
			entry->occupied = true;
			return 0;
		}

		if (entry->code == code) {
			return -EEXIST;
		}

		idx = (idx + 1) % cfg->lookup_size;
	}

	return -ENOMEM;
}

static uint32_t kscan_input_mapping_code(const struct kscan_input_config *cfg, size_t mapping_index)
{
	return cfg->mapping_cells[mapping_index * 3];
}

static uint32_t kscan_input_mapping_row(const struct kscan_input_config *cfg, size_t mapping_index)
{
	return cfg->mapping_cells[(mapping_index * 3) + 1];
}

static uint32_t kscan_input_mapping_col(const struct kscan_input_config *cfg, size_t mapping_index)
{
	return cfg->mapping_cells[(mapping_index * 3) + 2];
}

static bool kscan_input_has_duplicate_position(const struct kscan_input_config *cfg,
					       size_t mapping_index)
{
	uint32_t row = kscan_input_mapping_row(cfg, mapping_index);
	uint32_t col = kscan_input_mapping_col(cfg, mapping_index);

	for (size_t i = 0; i < mapping_index; i++) {
		if (kscan_input_mapping_row(cfg, i) == row &&
		    kscan_input_mapping_col(cfg, i) == col) {
			return true;
		}
	}

	return false;
}

static bool kscan_input_state_has_pressed(const bool *state, size_t count)
{
	for (size_t i = 0; i < count; i++) {
		if (state[i]) {
			return true;
		}
	}

	return false;
}

static bool kscan_input_states_differ(const bool *lhs, const bool *rhs, size_t count)
{
	for (size_t i = 0; i < count; i++) {
		if (lhs[i] != rhs[i]) {
			return true;
		}
	}

	return false;
}

static void kscan_input_emit_pending_changes(const struct device *dev)
{
	const struct kscan_input_config *cfg = dev->config;
	struct kscan_input_data *data = dev->data;
	k_spinlock_key_t key;

	key = k_spin_lock(&data->lock);
	if (cfg->require_idle_before_press &&
	    kscan_input_states_differ(data->pressed, data->pending, cfg->mapping_count) &&
	    kscan_input_state_has_pressed(data->pressed, cfg->mapping_count) &&
	    kscan_input_state_has_pressed(data->pending, cfg->mapping_count)) {
		k_spin_unlock(&data->lock, key);
		LOG_DBG("Waiting for stable idle state before accepting a different key");
		return;
	}
	k_spin_unlock(&data->lock, key);

	for (size_t mapping_index = 0; mapping_index < cfg->mapping_count; mapping_index++) {
		kscan_callback_t callback;
		bool pressed;
		bool emit = false;
		k_spinlock_key_t key = k_spin_lock(&data->lock);

		if (data->enabled && data->callback != NULL &&
		    data->pressed[mapping_index] != data->pending[mapping_index]) {
			pressed = data->pending[mapping_index];
			data->pressed[mapping_index] = pressed;
			callback = data->callback;
			emit = true;
		}

		k_spin_unlock(&data->lock, key);

		if (emit) {
			callback(dev, kscan_input_mapping_row(cfg, mapping_index),
				 kscan_input_mapping_col(cfg, mapping_index), pressed);
		}
	}
}

static void kscan_input_debounce_work_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct kscan_input_data *data = CONTAINER_OF(dwork, struct kscan_input_data, debounce_work);
	const struct device *dev = data->self;
	const struct kscan_input_config *cfg = dev->config;
	uint32_t remaining_ms = 0;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	if (data->enabled && data->callback != NULL && cfg->debounce_period_ms > 0U) {
		uint32_t elapsed_ms = k_uptime_get_32() - data->last_state_change_ms;

		if (elapsed_ms < cfg->debounce_period_ms) {
			remaining_ms = cfg->debounce_period_ms - elapsed_ms;
		}
	}

	k_spin_unlock(&data->lock, key);

	if (remaining_ms > 0U) {
		k_work_reschedule(&data->debounce_work, K_MSEC(remaining_ms));
		return;
	}

	kscan_input_emit_pending_changes(dev);
}

static void kscan_input_cb(struct input_event *evt, void *user_data)
{
	const struct device *dev = user_data;
	const struct kscan_input_config *cfg = dev->config;
	struct kscan_input_data *data = dev->data;
	kscan_callback_t callback;
	bool pressed;
	int mapping_index;
	k_spinlock_key_t key;

	if (evt->type != INPUT_EV_KEY) {
		LOG_DBG("Ignoring non-key input event type %u code %u", evt->type, evt->code);
		return;
	}

	mapping_index = kscan_input_lookup_find(cfg, data, evt->code);
	if (mapping_index < 0) {
		LOG_DBG("Ignoring unmapped input code %u", evt->code);
		return;
	}

	pressed = evt->value != 0;

	key = k_spin_lock(&data->lock);

	if (!data->enabled || data->callback == NULL) {
		k_spin_unlock(&data->lock, key);
		LOG_DBG("Ignoring input code %u while callback disabled", evt->code);
		return;
	}

	if (data->pending[mapping_index] == pressed) {
		k_spin_unlock(&data->lock, key);
		LOG_DBG("Suppressing duplicate state for input code %u", evt->code);
		return;
	}

	data->pending[mapping_index] = pressed;
	callback = data->callback;

	if (cfg->debounce_period_ms > 0U) {
		data->last_state_change_ms = k_uptime_get_32();
		k_spin_unlock(&data->lock, key);

		LOG_DBG("Deferring input code %u state change for %u ms", evt->code,
			cfg->debounce_period_ms);
		k_work_reschedule(&data->debounce_work, K_MSEC(cfg->debounce_period_ms));
		return;
	}

	data->pressed[mapping_index] = pressed;
	k_spin_unlock(&data->lock, key);

	LOG_DBG("Mapped input code %u to row %u column %u pressed %d", evt->code,
		kscan_input_mapping_row(cfg, mapping_index), kscan_input_mapping_col(cfg, mapping_index),
		pressed);
	callback(dev, kscan_input_mapping_row(cfg, mapping_index),
		 kscan_input_mapping_col(cfg, mapping_index), pressed);
}

static int kscan_input_configure(const struct device *dev, kscan_callback_t callback)
{
	const struct kscan_input_config *cfg = dev->config;
	struct kscan_input_data *data = dev->data;
	k_spinlock_key_t key;

	if (callback == NULL) {
		LOG_ERR("Invalid callback (NULL)");
		return -EINVAL;
	}

	k_work_cancel_delayable(&data->debounce_work);

	key = k_spin_lock(&data->lock);
	data->callback = callback;
	for (size_t i = 0; i < cfg->mapping_count; i++) {
		data->pressed[i] = false;
		data->pending[i] = false;
	}
	data->last_state_change_ms = k_uptime_get_32();
	k_spin_unlock(&data->lock, key);

	return 0;
}

static int kscan_input_enable_callback(const struct device *dev)
{
	struct kscan_input_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	data->enabled = true;

	k_spin_unlock(&data->lock, key);
	return 0;
}

static int kscan_input_disable_callback(const struct device *dev)
{
	struct kscan_input_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	data->enabled = false;

	k_spin_unlock(&data->lock, key);
	return 0;
}

static int kscan_input_init(const struct device *dev)
{
	const struct kscan_input_config *cfg = dev->config;
	struct kscan_input_data *data = dev->data;
	int ret;

	if (cfg->input_dev == NULL) {
		LOG_ERR("Missing input device");
		return -ENODEV;
	}

	if (!device_is_ready(cfg->input_dev)) {
		LOG_ERR("Input device %s is not ready", cfg->input_dev->name);
		return -ENODEV;
	}

	for (size_t i = 0; i < cfg->mapping_count; i++) {
		uint32_t code = kscan_input_mapping_code(cfg, i);

		if (code > UINT16_MAX) {
			LOG_ERR("Unsupported input code %u at mapping index %u", code,
				(unsigned int)i);
			return -EINVAL;
		}

		if (kscan_input_has_duplicate_position(cfg, i)) {
			LOG_ERR("Duplicate row/column mapping at index %u", (unsigned int)i);
			return -EINVAL;
		}

		ret = kscan_input_lookup_insert(cfg, data, (uint16_t)code, (uint16_t)i);
		if (ret == -EEXIST) {
			LOG_ERR("Duplicate input code %u at mapping index %u", code,
				(unsigned int)i);
			return -EINVAL;
		}
		if (ret < 0) {
			LOG_ERR("Failed to insert input code %u into lookup table: %d", code, ret);
			return ret;
		}
	}

	LOG_DBG("Registered %u mappings for input device %s", (unsigned int)cfg->mapping_count,
		cfg->input_dev->name);
	k_work_init_delayable(&data->debounce_work, kscan_input_debounce_work_handler);
	data->self = dev;
	return 0;
}

static const struct kscan_driver_api kscan_input_driver_api = {
	.config = kscan_input_configure,
	.enable_callback = kscan_input_enable_callback,
	.disable_callback = kscan_input_disable_callback,
};

#define KSCAN_INPUT_MAPPING_COUNT(inst) (DT_INST_PROP_LEN(inst, mappings) / 3)
#define KSCAN_INPUT_LOOKUP_SIZE(inst)   ((KSCAN_INPUT_MAPPING_COUNT(inst) * 2U) + 1U)

#define KSCAN_INPUT_INIT(inst)                                                                     \
	BUILD_ASSERT(DT_INST_PROP_LEN(inst, mappings) % 3 == 0,                                    \
		     "zmk,kscan-input mappings must use <input-code row column> tuples");          \
	BUILD_ASSERT(KSCAN_INPUT_MAPPING_COUNT(inst) > 0,                                          \
		     "zmk,kscan-input requires at least one mapping tuple");                       \
	BUILD_ASSERT(KSCAN_INPUT_MAPPING_COUNT(inst) <= UINT16_MAX,                                \
		     "zmk,kscan-input supports up to UINT16_MAX mappings per instance");           \
	static const uint32_t kscan_input_mapping_cells_##inst[] = DT_INST_PROP(inst, mappings);   \
	static bool kscan_input_pressed_##inst[KSCAN_INPUT_MAPPING_COUNT(inst)];                   \
	static bool kscan_input_pending_##inst[KSCAN_INPUT_MAPPING_COUNT(inst)];                   \
	static struct kscan_input_lookup_entry                                                     \
		kscan_input_lookup_##inst[KSCAN_INPUT_LOOKUP_SIZE(inst)];                          \
	static const struct kscan_input_config kscan_input_config_##inst = {                       \
		.input_dev = DEVICE_DT_GET(DT_INST_PHANDLE(inst, input_device)),                   \
		.mapping_cells = kscan_input_mapping_cells_##inst,                                 \
		.mapping_count = KSCAN_INPUT_MAPPING_COUNT(inst),                                  \
		.lookup_size = KSCAN_INPUT_LOOKUP_SIZE(inst),                                      \
		.debounce_period_ms = DT_INST_PROP(inst, debounce_period_ms),                      \
		.require_idle_before_press = DT_INST_PROP_OR(inst, require_idle_before_press, 0),  \
	};                                                                                         \
	static struct kscan_input_data kscan_input_data_##inst = {                                 \
		.pressed = kscan_input_pressed_##inst,                                             \
		.pending = kscan_input_pending_##inst,                                             \
		.lookup = kscan_input_lookup_##inst,                                               \
	};                                                                                         \
	INPUT_CALLBACK_DEFINE_NAMED(DEVICE_DT_GET(DT_INST_PHANDLE(inst, input_device)),            \
				    kscan_input_cb, (void *)DEVICE_DT_INST_GET(inst),              \
				    kscan_input_cb_##inst);                                        \
	DEVICE_DT_INST_DEFINE(inst, kscan_input_init, NULL, &kscan_input_data_##inst,              \
			      &kscan_input_config_##inst, POST_KERNEL, CONFIG_KSCAN_INIT_PRIORITY, \
			      &kscan_input_driver_api);

DT_INST_FOREACH_STATUS_OKAY(KSCAN_INPUT_INIT)
