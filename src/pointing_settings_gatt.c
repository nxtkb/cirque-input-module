/* SPDX-License-Identifier: MIT */

#include <errno.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/sys/byteorder.h>
#include <zmk/pointing_speed.h>
#include <zmk/studio/core.h>

#define SETTINGS_VERSION 1
#define PROFILE_READ_SIZE 15
#define PROFILE_WRITE_SIZE 11
#define POINTING_UUID(slot) BT_UUID_128_ENCODE(0xba3c4e55, 0x8e0d, 0x4820, 0xb06f, 0xa2396c100070 + (slot))
#define SERVICE_UUID BT_UUID_DECLARE_128(POINTING_UUID(0))
#define PROFILE_UUID BT_UUID_DECLARE_128(POINTING_UUID(1))

static ssize_t read_profile(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
			    uint16_t len, uint16_t offset)
{
	struct zmk_pointing_speed_profile profile;
	zmk_pointing_speed_read_profile(&profile);
	uint8_t data[PROFILE_READ_SIZE] = { SETTINGS_VERSION, profile.transport, profile.profile };
	for (int target = 0; target < ZMK_POINTING_SPEED_TARGET_COUNT; target++) {
		sys_put_le16(profile.speed[target], &data[3 + target * 6]);
		sys_put_le16(profile.minimum[target], &data[5 + target * 6]);
		sys_put_le16(profile.maximum[target], &data[7 + target * 6]);
	}
	return bt_gatt_attr_read(conn, attr, buf, len, offset, data, sizeof(data));
}

static ssize_t write_profile(struct bt_conn *conn, const struct bt_gatt_attr *attr, const void *buf,
			     uint16_t len, uint16_t offset, uint8_t flags)
{
	if (offset != 0) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
	}
	if (len != PROFILE_WRITE_SIZE) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	}
	if (zmk_studio_core_get_lock_state() != ZMK_STUDIO_CORE_LOCK_STATE_UNLOCKED) {
		return BT_GATT_ERR(BT_ATT_ERR_AUTHORIZATION);
	}
	const uint8_t *data = buf;
	if (data[0] != SETTINGS_VERSION) {
		return BT_GATT_ERR(BT_ATT_ERR_VALUE_NOT_ALLOWED);
	}
	const struct zmk_pointing_speed_profile expected = {
		.transport = data[1], .profile = data[2],
		.speed = { sys_get_le16(&data[3]), sys_get_le16(&data[5]) },
	};
	const uint16_t speed[] = { sys_get_le16(&data[7]), sys_get_le16(&data[9]) };
	int rc = zmk_pointing_speed_write_profile(&expected, speed);
	if (rc == -EINVAL || rc == -EAGAIN) {
		return BT_GATT_ERR(BT_ATT_ERR_VALUE_NOT_ALLOWED);
	}
	return rc < 0 ? BT_GATT_ERR(BT_ATT_ERR_UNLIKELY) : len;
}

BT_GATT_SERVICE_DEFINE(pointing_settings,
	BT_GATT_PRIMARY_SERVICE(SERVICE_UUID),
	BT_GATT_CHARACTERISTIC(PROFILE_UUID, BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE,
		BT_GATT_PERM_READ_ENCRYPT | BT_GATT_PERM_WRITE_ENCRYPT, read_profile, write_profile, NULL)
);
