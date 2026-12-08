# Copyright (c) 2025 Analog Devices, Inc.
# SPDX-License-Identifier: MIT

add_subdirectory_ifdef(CONFIG_ADC adc)
add_subdirectory_ifdef(CONFIG_GPIO gpio)
add_subdirectory(iio_device)
add_subdirectory_ifdef(CONFIG_SENSOR sensor)
