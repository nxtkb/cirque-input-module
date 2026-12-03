/* SPDX-License-Identifier: MIT */

#include <errno.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/sys/byteorder.h>
#include <zmk/pointing_speed_directory.h>
#include <zmk/studio/core.h>

#define SETTINGS_VERSION 1
#define PROFILE_READ_SIZE 15
#define PROFILE_WRITE_SIZE 11
#define POINTING_UUID(slot) BT_UUID_128_ENCODE(0xba3c4e55, 0x8e0d, 0x4820, 0xb06f, 0xa2396c100070 + (slot))
#define SERVICE_UUID BT_UUID_DECLARE_128(POINTING_UUID(0))
#define PROFILE_UUID BT_UUID_DECLARE_128(POINTING_UUID(1))
#define DIRECTORY_UUID BT_UUID_DECLARE_128(POINTING_UUID(2))
#define DIRECTORY_VERSION 2
#define DIRECTORY_HEADER_SIZE 21
#define DIRECTORY_ENTRY_SIZE 5
#define USB_SUPPORTED IS_ENABLED(CONFIG_ZMK_USB)
#define DIRECTORY_READ_SIZE (DIRECTORY_HEADER_SIZE + \
	DIRECTORY_ENTRY_SIZE * (USB_SUPPORTED + ZMK_POINTING_SPEED_BLE_COUNT) + 4)
#define DIRECTORY_WRITE_SIZE 12

BUILD_ASSERT(DIRECTORY_READ_SIZE <= BT_ATT_MAX_ATTRIBUTE_LEN);

static int authorize_write(uint16_t len, uint16_t offset, uint16_t expected_size)
{
	if (offset != 0) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
	}
	if (len != expected_size) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	}
	if (zmk_studio_core_get_lock_state() != ZMK_STUDIO_CORE_LOCK_STATE_UNLOCKED) {
		return BT_GATT_ERR(BT_ATT_ERR_AUTHORIZATION);
	}
	return 0;
}

static ssize_t write_result(int rc, uint16_t len)
{
	if (rc == -EINVAL || rc == -EAGAIN) {
		return BT_GATT_ERR(BT_ATT_ERR_VALUE_NOT_ALLOWED);
	}
	return rc < 0 ? BT_GATT_ERR(BT_ATT_ERR_UNLIKELY) : len;
}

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
	int rc = authorize_write(len, offset, PROFILE_WRITE_SIZE);
	if (rc < 0) {
		return rc;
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
	return write_result(zmk_pointing_speed_write_profile(&expected, speed), len);
}

static void encode_entry(const struct zmk_pointing_speed_entry *entry, uint8_t *data)
{
	data[0] = entry->overrides;
	sys_put_le16(entry->speed[0], &data[1]);
	sys_put_le16(entry->speed[1], &data[3]);
}

static ssize_t read_directory(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
			      uint16_t len, uint16_t offset)
{
	struct zmk_pointing_speed_directory directory;
	zmk_pointing_speed_read_directory(&directory);
	uint8_t data[DIRECTORY_READ_SIZE] = {
		DIRECTORY_VERSION, USB_SUPPORTED, ZMK_POINTING_SPEED_BLE_COUNT,
		directory.active_transport, directory.active_profile
	};
	sys_put_le32(directory.revision, &data[5]);
	for (int target = 0; target < ZMK_POINTING_SPEED_TARGET_COUNT; target++) {
		sys_put_le16(directory.minimum[target], &data[9 + 4 * target]);
		sys_put_le16(directory.maximum[target], &data[11 + 4 * target]);
		sys_put_le16(directory.defaults.speed[target], &data[17 + 2 * target]);
	}

	uint8_t *entry = &data[DIRECTORY_HEADER_SIZE];
	if (USB_SUPPORTED) {
		encode_entry(&directory.usb, entry);
		entry += DIRECTORY_ENTRY_SIZE;
	}
	for (int i = 0; i < ZMK_POINTING_SPEED_BLE_COUNT; i++, entry += DIRECTORY_ENTRY_SIZE) {
		encode_entry(&directory.bluetooth[i], entry);
	}
	/* A long GATT read can span callbacks. The client compares both revisions. */
	sys_put_le32(directory.revision, entry);
	return bt_gatt_attr_read(conn, attr, buf, len, offset, data, sizeof(data));
}

static ssize_t write_directory(struct bt_conn *conn, const struct bt_gatt_attr *attr, const void *buf,
			       uint16_t len, uint16_t offset, uint8_t flags)
{
	int rc = authorize_write(len, offset, DIRECTORY_WRITE_SIZE);
	if (rc < 0) {
		return rc;
	}
	const uint8_t *data = buf;
	if (data[0] != DIRECTORY_VERSION) {
		return BT_GATT_ERR(BT_ATT_ERR_VALUE_NOT_ALLOWED);
	}
	const uint16_t speed[] = { sys_get_le16(&data[8]), sys_get_le16(&data[10]) };
	rc = zmk_pointing_speed_write_entry(data[1], data[2], sys_get_le32(&data[4]), data[3], speed);
	return write_result(rc, len);
}

BT_GATT_SERVICE_DEFINE(pointing_settings,
	BT_GATT_PRIMARY_SERVICE(SERVICE_UUID),
	BT_GATT_CHARACTERISTIC(PROFILE_UUID, BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE,
		BT_GATT_PERM_READ_ENCRYPT | BT_GATT_PERM_WRITE_ENCRYPT, read_profile, write_profile, NULL),
	BT_GATT_CHARACTERISTIC(DIRECTORY_UUID, BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE,
		BT_GATT_PERM_READ_ENCRYPT | BT_GATT_PERM_WRITE_ENCRYPT, read_directory, write_directory, NULL)
);
