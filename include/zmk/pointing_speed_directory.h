/* SPDX-License-Identifier: MIT */

#pragma once

#include <zmk/pointing_speed.h>
#include <zephyr/sys/util.h>

#if IS_ENABLED(CONFIG_ZMK_BLE) && \
	(!IS_ENABLED(CONFIG_ZMK_SPLIT) || IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL))
#include <zmk/ble.h>
#define ZMK_POINTING_SPEED_BLE_COUNT ZMK_BLE_PROFILE_COUNT
#else
#define ZMK_POINTING_SPEED_BLE_COUNT 0
#endif

struct zmk_pointing_speed_entry {
	uint8_t overrides;
	uint16_t speed[ZMK_POINTING_SPEED_TARGET_COUNT];
};

struct zmk_pointing_speed_directory {
	uint32_t revision;
	uint8_t active_transport;
	uint8_t active_profile;
	uint16_t minimum[ZMK_POINTING_SPEED_TARGET_COUNT];
	uint16_t maximum[ZMK_POINTING_SPEED_TARGET_COUNT];
	struct zmk_pointing_speed_entry defaults;
	struct zmk_pointing_speed_entry usb;
	struct zmk_pointing_speed_entry bluetooth[MAX(1, ZMK_POINTING_SPEED_BLE_COUNT)];
};

void zmk_pointing_speed_read_directory(struct zmk_pointing_speed_directory *directory);
int zmk_pointing_speed_write_entry(uint8_t transport, uint8_t profile, uint32_t revision,
				  uint8_t overrides,
				  const uint16_t speed[ZMK_POINTING_SPEED_TARGET_COUNT]);
