# Copyright (c) 2025-2026 Analog Devices, Inc.
# SPDX-License-Identifier: MIT

zephyr_syscall_header(${ZEPHYR_LIBIIO_MODULE_DIR}/zephyr/include/iio_device.h)

zephyr_linker_sources(SECTIONS iio-device-rom.ld)
zephyr_iterable_section(NAME iio_device_info KVMA RAM_REGION GROUP RODATA_REGION)

zephyr_library_sources_ifdef(CONFIG_LIBIIO_IIO_DEVICE_IO_CHANNELS io_channels.c)
zephyr_library_sources_ifdef(CONFIG_LIBIIO_IIO_DEVICE_SENSOR sensor.c)
zephyr_library_sources_ifdef(CONFIG_LIBIIO_IIO_DEVICE_FAKE iio_device_fake.c)
zephyr_library_sources_ifdef(CONFIG_LIBIIO_IIO_DEVICE_ONE_BIT_ADC_DAC one_bit_adc_dac.c)
