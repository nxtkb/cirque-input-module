/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT zmk_behavior_pointing_speed

#include <errno.h>
#include <stdbool.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>
#if IS_ENABLED(CONFIG_SETTINGS)
#include <zephyr/settings/settings.h>
#endif

#include <drivers/behavior.h>
#include <zmk/behavior.h>
#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL) || !IS_ENABLED(CONFIG_ZMK_SPLIT)
#include <zmk/endpoints.h>
#include <zmk/events/endpoint_changed.h>
#define POINTING_SPEED_HAS_ENDPOINTS 1
#else
#define POINTING_SPEED_HAS_ENDPOINTS 0
#endif
#include <zephyr/sys/byteorder.h>
#include <zmk/events/trackpad_status_changed.h>
#include <zmk/pointing_speed_directory.h>
#include <zmk/pointing_speed_math.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define DEFAULT_SLOT 0
#define USB_SLOT 1
#define BLE_SLOT(profile) (2 + (profile))
#define SLOT_COUNT BLE_SLOT(ZMK_POINTING_SPEED_BLE_COUNT)
#define ALL_TARGETS BIT_MASK(ZMK_POINTING_SPEED_TARGET_COUNT)

#define EXACT BIT(0)
#define CUSTOM BIT(1)

struct speed_value {
	uint32_t multiplier_q16;
	uint8_t position;
	uint8_t flags;
};

struct speed_slot {
	struct speed_value value[ZMK_POINTING_SPEED_TARGET_COUNT];
};

static struct speed_slot slots[SLOT_COUNT] = {
	[DEFAULT_SLOT].value = {
		{ .position = ZMK_POINTING_SPEED_DEFAULT_POSITION },
		{ .position = ZMK_POINTING_SPEED_DEFAULT_POSITION },
	},
};

static struct {
	uint16_t min;
	uint16_t max;
} limits[] = {
	[ZMK_POINTING_SPEED_TARGET_POINTER] = { 10, 400 },
	[ZMK_POINTING_SPEED_TARGET_SCROLL] = { 10, 1000 },
};

#define POINTING_SPEED_FINE_REPEAT_DELAY_MS 200
#define POINTING_SPEED_FINE_REPEAT_PERIOD_MS 30

struct pointing_speed_repeat_state {
	enum zmk_pointing_speed_target target;
	enum zmk_pointing_speed_action action;
	uint32_t position;
	bool active;
};

static struct pointing_speed_repeat_state repeat_state;
K_MUTEX_DEFINE(pointing_speed_lock);
static uint32_t revision;

/* Input listeners do not acquire the settings mutex. */
static atomic_t active_gains[ZMK_POINTING_SPEED_TARGET_COUNT][SLOT_COUNT] = {
	[0 ... ZMK_POINTING_SPEED_TARGET_COUNT - 1] = {
		[0 ... SLOT_COUNT - 1] = ATOMIC_INIT(ZMK_POINTING_SPEED_Q16_SCALE),
	},
};

static int slot_index(uint8_t transport, int profile)
{
	switch (transport) {
	case 0:
		return profile == 0 ? DEFAULT_SLOT : -EINVAL;
	case 1:
		return IS_ENABLED(CONFIG_ZMK_USB) && profile == 0 ? USB_SLOT : -EINVAL;
	case 2:
		return profile >= 0 && profile < ZMK_POINTING_SPEED_BLE_COUNT ?
			BLE_SLOT(profile) : -EINVAL;
	default:
		return -EINVAL;
	}
}

static int current_slot(void)
{
#if POINTING_SPEED_HAS_ENDPOINTS
	struct zmk_endpoint_instance output = zmk_endpoint_get_selected();
	int slot = slot_index(output.transport,
			     output.transport == ZMK_TRANSPORT_BLE ? output.ble.profile_index : 0);
	return slot >= 0 ? slot : DEFAULT_SLOT;
#else
	return DEFAULT_SLOT;
#endif
}

static enum zmk_pointing_speed_target valid_target(enum zmk_pointing_speed_target target)
{
	return target == ZMK_POINTING_SPEED_TARGET_SCROLL ? target : ZMK_POINTING_SPEED_TARGET_POINTER;
}

static struct speed_value effective_value(int slot, enum zmk_pointing_speed_target target)
{
	struct speed_value value = slots[slot].value[target];
	return (value.flags & CUSTOM) ? value : slots[DEFAULT_SLOT].value[target];
}

static uint32_t position_multiplier(enum zmk_pointing_speed_target target, uint8_t position)
{
	return zmk_pointing_speed_multiplier_q16(position, limits[target].min, limits[target].max);
}

static uint32_t multiplier(enum zmk_pointing_speed_target target, struct speed_value value)
{
	return (value.flags & EXACT) ? value.multiplier_q16 :
		position_multiplier(target, value.position);
}

static void publish_slot(int slot)
{
	for (int target = 0; target < ZMK_POINTING_SPEED_TARGET_COUNT; target++) {
		atomic_set(&active_gains[target][slot], multiplier(target, effective_value(slot, target)));
	}
}

static void publish_update(int slot)
{
	if (slot != DEFAULT_SLOT) {
		publish_slot(slot);
		return;
	}
	for (int i = 0; i < SLOT_COUNT; i++) {
		publish_slot(i);
	}
}

uint8_t zmk_pointing_speed_get_position(enum zmk_pointing_speed_target target)
{
	k_mutex_lock(&pointing_speed_lock, K_FOREVER);
	uint8_t position = effective_value(current_slot(), valid_target(target)).position;
	k_mutex_unlock(&pointing_speed_lock);
	return position;
}

uint32_t zmk_pointing_speed_get_multiplier_q16(enum zmk_pointing_speed_target target)
{
	return zmk_pointing_speed_get_gain(target).multiplier;
}

struct zmk_pointing_gain zmk_pointing_speed_get_gain(enum zmk_pointing_speed_target target)
{
	int slot = current_slot();
	return (struct zmk_pointing_gain){
		.multiplier = atomic_get(&active_gains[valid_target(target)][slot]),
		.endpoint = slot,
	};
}

#if IS_ENABLED(CONFIG_SETTINGS)
#define SPEED_RECORD_ENTRY_SIZE 12
#define SPEED_STATE_PATH "pointing_speed_v4/state"

static int save_settings(void)
{
	uint8_t record[SLOT_COUNT * SPEED_RECORD_ENTRY_SIZE] = { 0 };

	for (int i = 0; i < SLOT_COUNT; i++) {
		uint8_t *entry = &record[i * SPEED_RECORD_ENTRY_SIZE];
		for (int target = 0; target < ZMK_POINTING_SPEED_TARGET_COUNT; target++) {
			const struct speed_value *value = &slots[i].value[target];
			entry[target] = value->position;
			entry[2 + target] = value->flags;
			sys_put_le32(value->multiplier_q16, &entry[4 + 4 * target]);
		}
	}

	int rc = settings_save_one(SPEED_STATE_PATH, record, sizeof(record));
	if (rc < 0) {
		LOG_ERR("Failed to save pointing speed settings: %d", rc);
	}
	return rc;
}

static void save_work_cb(struct k_work *work)
{
	ARG_UNUSED(work);
	k_mutex_lock(&pointing_speed_lock, K_FOREVER);
	save_settings();
	k_mutex_unlock(&pointing_speed_lock);
}

K_WORK_DELAYABLE_DEFINE(pointing_speed_save_work, save_work_cb);

static void schedule_save(void)
{
	k_work_reschedule(&pointing_speed_save_work, K_MSEC(500));
}

static bool loaded_v4;

static void decode_slot(int slot, const uint8_t *entry, bool legacy)
{
	for (int target = 0; target < ZMK_POINTING_SPEED_TARGET_COUNT; target++) {
		uint8_t position = MIN(entry[target], ZMK_POINTING_SPEED_MAX_POSITION);
		uint8_t flags = entry[2 + target] & (EXACT | CUSTOM);
		/* v3 used only the exact-value flag, and stored every slot on each save. */
		if (legacy && (flags || position != slots[DEFAULT_SLOT].value[target].position)) {
			flags |= CUSTOM;
		}
		if (!(flags & CUSTOM)) {
			continue;
		}
		slots[slot].value[target] = (struct speed_value){
			.multiplier_q16 = zmk_pointing_speed_adjust_multiplier_q16(
				sys_get_le32(&entry[4 + 4 * target]), 0,
				limits[target].min, limits[target].max),
			.position = position,
			.flags = flags,
		};
	}
}

static int load_settings(const char *name, size_t len, settings_read_cb read_cb,
			 void *cb_arg, bool legacy)
{
	const char *next;
	if (!settings_name_steq(name, "state", &next) || next) {
		return -ENOENT;
	}
	if ((legacy && loaded_v4) || len == 0 || len % SPEED_RECORD_ENTRY_SIZE != 0) {
		return 0;
	}

	/* v4 reserves USB even on boards without it. v3 followed ZMK's runtime indices. */
	enum { LEGACY_USB = IS_ENABLED(CONFIG_ZMK_USB) && POINTING_SPEED_HAS_ENDPOINTS };
	size_t max_read = (SLOT_COUNT - (legacy && !LEGACY_USB)) * SPEED_RECORD_ENTRY_SIZE;
	uint8_t record[SLOT_COUNT * SPEED_RECORD_ENTRY_SIZE];
	size_t size = MIN(len, max_read);
	int rc = read_cb(cb_arg, record, size);
	if (rc < 0 || (size_t)rc != size) {
		return rc < 0 ? rc : -EINVAL;
	}

	k_mutex_lock(&pointing_speed_lock, K_FOREVER);
	if (!legacy) {
		memset(&slots[USB_SLOT], 0, sizeof(slots) - sizeof(slots[DEFAULT_SLOT]));
		loaded_v4 = true;
	}
	for (int i = legacy; i < size / SPEED_RECORD_ENTRY_SIZE; i++) {
		decode_slot(i + (legacy && !LEGACY_USB), &record[i * SPEED_RECORD_ENTRY_SIZE], legacy);
	}
	publish_update(DEFAULT_SLOT);
	k_mutex_unlock(&pointing_speed_lock);
	return 0;
}

static int load_v3(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg)
{
	return load_settings(name, len, read_cb, cb_arg, true);
}

static int load_v4(const char *name, size_t len, settings_read_cb read_cb, void *cb_arg)
{
	return load_settings(name, len, read_cb, cb_arg, false);
}

SETTINGS_STATIC_HANDLER_DEFINE(pointing_speed_v3, "pointing_speed_v3", NULL, load_v3, NULL, NULL);
SETTINGS_STATIC_HANDLER_DEFINE(pointing_speed_v4, "pointing_speed_v4", NULL, load_v4, NULL, NULL);
#else
static void schedule_save(void) {}
#endif

void zmk_pointing_speed_set_initial_position(enum zmk_pointing_speed_target target, uint8_t position)
{
	target = valid_target(target);
	k_mutex_lock(&pointing_speed_lock, K_FOREVER);
	struct speed_value *value = &slots[DEFAULT_SLOT].value[target];
	if (!(value->flags & CUSTOM)) {
		value->position = MIN(position, ZMK_POINTING_SPEED_MAX_POSITION);
		publish_update(DEFAULT_SLOT);
	}
	k_mutex_unlock(&pointing_speed_lock);
}

void zmk_pointing_speed_set_range(enum zmk_pointing_speed_target target, uint16_t min_percent,
				  uint16_t max_percent)
{
	target = valid_target(target);
	k_mutex_lock(&pointing_speed_lock, K_FOREVER);
	limits[target].min = MIN(min_percent, 100U);
	limits[target].max = MAX(max_percent, 100U);
	for (int i = 0; i < SLOT_COUNT; i++) {
		struct speed_value *value = &slots[i].value[target];
		if (value->flags & EXACT) {
			value->multiplier_q16 = zmk_pointing_speed_adjust_multiplier_q16(
				value->multiplier_q16, 0, limits[target].min, limits[target].max);
		}
	}
	publish_update(DEFAULT_SLOT);
	k_mutex_unlock(&pointing_speed_lock);
}

void zmk_pointing_speed_adjust(enum zmk_pointing_speed_target target,
			       enum zmk_pointing_speed_action action)
{
	target = valid_target(target);
	k_mutex_lock(&pointing_speed_lock, K_FOREVER);
	int slot = current_slot();
	if (slot == DEFAULT_SLOT) {
		k_mutex_unlock(&pointing_speed_lock);
		return;
	}
	struct speed_value value = effective_value(slot, target);

	switch (action) {
	case ZMK_POINTING_SPEED_ACTION_RESET:
		value.flags = 0;
		break;
	case ZMK_POINTING_SPEED_ACTION_PREV:
		value.position = MAX((int)value.position - 1, (int)ZMK_POINTING_SPEED_MIN_POSITION);
		value.flags = CUSTOM;
		break;
	case ZMK_POINTING_SPEED_ACTION_NEXT:
		value.position = MIN(value.position + 1, ZMK_POINTING_SPEED_MAX_POSITION);
		value.flags = CUSTOM;
		break;
	case ZMK_POINTING_SPEED_ACTION_FINE_PREV:
	case ZMK_POINTING_SPEED_ACTION_FINE_NEXT:
		value.multiplier_q16 = zmk_pointing_speed_adjust_multiplier_q16(
			multiplier(target, value), action == ZMK_POINTING_SPEED_ACTION_FINE_NEXT ? 1 : -1,
			limits[target].min, limits[target].max);
		value.flags = EXACT | CUSTOM;
		break;
	}

	slots[slot].value[target] = value;
	revision++;
	publish_slot(slot);
	k_mutex_unlock(&pointing_speed_lock);

	schedule_save();
	raise_trackpad_status_changed();
}

#if IS_ENABLED(CONFIG_NXTKB_POINTING_SETTINGS)
static struct zmk_pointing_speed_entry read_slot(int slot)
{
	struct zmk_pointing_speed_entry entry = { 0 };
	for (int target = 0; target < ZMK_POINTING_SPEED_TARGET_COUNT; target++) {
		uint32_t q16 = multiplier(target, effective_value(slot, target));
		entry.speed[target] = ((uint64_t)q16 * 100 + ZMK_POINTING_SPEED_Q16_SCALE / 2) /
			ZMK_POINTING_SPEED_Q16_SCALE;
		if (slots[slot].value[target].flags & CUSTOM) {
			entry.overrides |= BIT(target);
		}
	}
	return entry;
}

static void read_output(uint8_t *transport, uint8_t *profile)
{
	struct zmk_endpoint_instance output = zmk_endpoint_get_selected();
	*transport = output.transport;
	*profile = output.transport == ZMK_TRANSPORT_BLE ? output.ble.profile_index : 0;
}

void zmk_pointing_speed_read_directory(struct zmk_pointing_speed_directory *directory)
{
	k_mutex_lock(&pointing_speed_lock, K_FOREVER);
	read_output(&directory->active_transport, &directory->active_profile);
	directory->revision = revision;
	for (int target = 0; target < ZMK_POINTING_SPEED_TARGET_COUNT; target++) {
		directory->minimum[target] = limits[target].min;
		directory->maximum[target] = limits[target].max;
	}
	directory->defaults = read_slot(DEFAULT_SLOT);
	directory->usb = read_slot(USB_SLOT);
	for (int profile = 0; profile < ZMK_POINTING_SPEED_BLE_COUNT; profile++) {
		directory->bluetooth[profile] = read_slot(BLE_SLOT(profile));
	}
	k_mutex_unlock(&pointing_speed_lock);
}

void zmk_pointing_speed_read_profile(struct zmk_pointing_speed_profile *profile)
{
	k_mutex_lock(&pointing_speed_lock, K_FOREVER);
	read_output(&profile->transport, &profile->profile);
	int slot = slot_index(profile->transport, profile->profile);
	struct zmk_pointing_speed_entry entry = read_slot(MAX(slot, DEFAULT_SLOT));
	for (int target = 0; target < ZMK_POINTING_SPEED_TARGET_COUNT; target++) {
		profile->speed[target] = entry.speed[target];
		profile->minimum[target] = limits[target].min;
		profile->maximum[target] = limits[target].max;
	}
	k_mutex_unlock(&pointing_speed_lock);
}

static struct speed_value exact_speed(enum zmk_pointing_speed_target target, uint16_t percent)
{
	uint32_t q16 = (uint32_t)percent * ZMK_POINTING_SPEED_Q16_SCALE / 100;
	uint8_t low = ZMK_POINTING_SPEED_MIN_POSITION;
	uint8_t high = ZMK_POINTING_SPEED_MAX_POSITION;
	while (low < high) {
		uint8_t mid = (low + high) / 2;
		if (position_multiplier(target, mid) < q16) {
			low = mid + 1;
		} else {
			high = mid;
		}
	}
	return (struct speed_value){ .position = low, .multiplier_q16 = q16, .flags = EXACT | CUSTOM };
}

static int write_slot(int slot, uint8_t overrides, const uint16_t speed[ZMK_POINTING_SPEED_TARGET_COUNT])
{
	if (overrides & ~ALL_TARGETS || (slot == DEFAULT_SLOT && overrides != ALL_TARGETS)) {
		return -EINVAL;
	}
	struct speed_slot next = { 0 };
	struct zmk_pointing_speed_entry current = read_slot(slot);
	for (int target = 0; target < ZMK_POINTING_SPEED_TARGET_COUNT; target++) {
		if (!(overrides & BIT(target))) {
			continue;
		}
		if (speed[target] < limits[target].min || speed[target] > limits[target].max) {
			return -EINVAL;
		}
		next.value[target] = (current.overrides & BIT(target)) && current.speed[target] == speed[target] ?
			slots[slot].value[target] : exact_speed(target, speed[target]);
	}

	struct speed_slot previous = slots[slot];
	slots[slot] = next;
	int rc = save_settings();
	if (rc < 0) {
		slots[slot] = previous;
		return rc;
	}

	revision++;
	publish_update(slot);
	return 0;
}

int zmk_pointing_speed_write_entry(uint8_t transport, uint8_t profile, uint32_t expected_revision,
				   uint8_t overrides,
				   const uint16_t speed[ZMK_POINTING_SPEED_TARGET_COUNT])
{
	int slot = slot_index(transport, profile);
	if (slot < 0) {
		return slot;
	}
	k_mutex_lock(&pointing_speed_lock, K_FOREVER);
	int rc = revision == expected_revision ? write_slot(slot, overrides, speed) : -EAGAIN;
	k_mutex_unlock(&pointing_speed_lock);
	if (rc == 0) {
		raise_trackpad_status_changed();
	}
	return rc;
}

int zmk_pointing_speed_write_profile(const struct zmk_pointing_speed_profile *expected,
				    const uint16_t speed[ZMK_POINTING_SPEED_TARGET_COUNT])
{
	k_mutex_lock(&pointing_speed_lock, K_FOREVER);
	uint8_t transport, profile;
	read_output(&transport, &profile);
	int slot = slot_index(transport, profile);
	int rc = -EAGAIN;
	if (slot > DEFAULT_SLOT && transport == expected->transport && profile == expected->profile) {
		struct zmk_pointing_speed_entry entry = read_slot(slot);
		if (entry.speed[0] == expected->speed[0] && entry.speed[1] == expected->speed[1]) {
			uint8_t changes = 0;
			for (int target = 0; target < ZMK_POINTING_SPEED_TARGET_COUNT; target++) {
				if (entry.speed[target] != speed[target]) {
					changes |= BIT(target);
				}
			}
			rc = changes ? write_slot(slot, entry.overrides | changes, speed) : 0;
		}
	}
	k_mutex_unlock(&pointing_speed_lock);
	if (rc == 0) {
		raise_trackpad_status_changed();
	}
	return rc;
}
#endif

static bool is_fine_action(enum zmk_pointing_speed_action action)
{
	return action == ZMK_POINTING_SPEED_ACTION_FINE_PREV ||
	       action == ZMK_POINTING_SPEED_ACTION_FINE_NEXT;
}

static void pointing_speed_repeat_work_cb(struct k_work *work);
K_WORK_DELAYABLE_DEFINE(pointing_speed_repeat_work, pointing_speed_repeat_work_cb);

static void pointing_speed_repeat_work_cb(struct k_work *work)
{
	ARG_UNUSED(work);

	if (!repeat_state.active) {
		return;
	}

	zmk_pointing_speed_adjust(repeat_state.target, repeat_state.action);

	if (repeat_state.active) {
		k_work_reschedule(&pointing_speed_repeat_work,
				  K_MSEC(POINTING_SPEED_FINE_REPEAT_PERIOD_MS));
	}
}

static int on_pointing_speed_binding_pressed(struct zmk_behavior_binding *binding,
					     struct zmk_behavior_binding_event event)
{
	zmk_pointing_speed_adjust(binding->param1, binding->param2);

	if (is_fine_action(binding->param2)) {
		repeat_state.target = binding->param1;
		repeat_state.action = binding->param2;
		repeat_state.position = event.position;
		repeat_state.active = true;
		k_work_reschedule(&pointing_speed_repeat_work,
				  K_MSEC(POINTING_SPEED_FINE_REPEAT_DELAY_MS));
	}

	return ZMK_BEHAVIOR_OPAQUE;
}

static int on_pointing_speed_binding_released(struct zmk_behavior_binding *binding,
					      struct zmk_behavior_binding_event event)
{
	if (repeat_state.active && repeat_state.position == event.position) {
		repeat_state.active = false;
		k_work_cancel_delayable(&pointing_speed_repeat_work);
	}

	return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api behavior_pointing_speed_driver_api = {
	.binding_pressed = on_pointing_speed_binding_pressed,
	.binding_released = on_pointing_speed_binding_released,
	.locality = BEHAVIOR_LOCALITY_CENTRAL,
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
	.get_parameter_metadata = zmk_behavior_get_empty_param_metadata,
#endif
};

static int behavior_pointing_speed_init(const struct device *dev) { return 0; }

#if POINTING_SPEED_HAS_ENDPOINTS
static int pointing_speed_endpoint_changed_listener(const zmk_event_t *eh)
{
	ARG_UNUSED(eh);

	raise_trackpad_status_changed();
	return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(pointing_speed_endpoint_listener, pointing_speed_endpoint_changed_listener);
ZMK_SUBSCRIPTION(pointing_speed_endpoint_listener, zmk_endpoint_changed);
#endif

#define POINTING_SPEED_INST(n)                                                                      \
	BEHAVIOR_DT_INST_DEFINE(n, behavior_pointing_speed_init, NULL, NULL, NULL, POST_KERNEL,     \
				CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,                                    \
				&behavior_pointing_speed_driver_api);

DT_INST_FOREACH_STATUS_OKAY(POINTING_SPEED_INST)
