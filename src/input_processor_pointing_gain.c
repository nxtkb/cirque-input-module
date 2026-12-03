/* SPDX-License-Identifier: MIT */

#define DT_DRV_COMPAT nxtkb_input_processor_pointing_gain

#include <zephyr/device.h>
#include <zephyr/dt-bindings/input/input-event-codes.h>
#include <zephyr/input/input.h>
#include <drivers/input_processor.h>
#include <zmk/pointing_speed.h>
#include <zmk/pointing_speed_math.h>

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

struct pointing_gain_data {
	struct zmk_pointing_accumulator accumulator[4];
};

static int pointing_gain_handle_event(const struct device *dev, struct input_event *event,
				       uint32_t param1, uint32_t param2,
				       struct zmk_input_processor_state *state)
{
	ARG_UNUSED(param1);
	ARG_UNUSED(param2);
	ARG_UNUSED(state);

	if (event->type != INPUT_EV_REL) {
		return ZMK_INPUT_PROC_CONTINUE;
	}

	int axis;
	switch (event->code) {
	case INPUT_REL_X:
		axis = 0;
		break;
	case INPUT_REL_Y:
		axis = 1;
		break;
	case INPUT_REL_HWHEEL:
		axis = 2;
		break;
	case INPUT_REL_WHEEL:
		axis = 3;
		break;
	default:
		return ZMK_INPUT_PROC_CONTINUE;
	}

	struct pointing_gain_data *data = dev->data;
	enum zmk_pointing_speed_target target =
		axis < 2 ? ZMK_POINTING_SPEED_TARGET_POINTER : ZMK_POINTING_SPEED_TARGET_SCROLL;
	event->value = zmk_pointing_scale_q16(event->value, 1, 1,
		zmk_pointing_speed_get_gain(target), &data->accumulator[axis]);
	return ZMK_INPUT_PROC_CONTINUE;
}

static const struct zmk_input_processor_driver_api pointing_gain_api = {
	.handle_event = pointing_gain_handle_event,
};

#define POINTING_GAIN_INST(n)                                                                      \
	static struct pointing_gain_data pointing_gain_data_##n;                                  \
	DEVICE_DT_INST_DEFINE(n, NULL, NULL, &pointing_gain_data_##n, NULL, POST_KERNEL,            \
			      CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &pointing_gain_api);

DT_INST_FOREACH_STATUS_OKAY(POINTING_GAIN_INST)
#endif
