add_subdirectory(drivers)

zephyr_include_directories(include)

target_sources(app PRIVATE
  src/pointing_speed_math.c
  src/events/trackpad_status_changed.c
  src/behaviors/behavior_cirque_mode.c
  src/behaviors/behavior_drag_scroll.c
  src/behaviors/behavior_pointing_speed.c
  src/input_processor_drag_scroll.c
  src/input_processor_pointer_speed.c
  src/input_processor_pointing_gain.c
)

target_sources_ifdef(CONFIG_NXTKB_POINTING_SETTINGS app PRIVATE src/pointing_settings_gatt.c)
