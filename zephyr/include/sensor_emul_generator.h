/*
 * Copyright (c) 2026 Analog Devices, Inc.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef SENSOR_EMUL_GENERATOR_H_
#define SENSOR_EMUL_GENERATOR_H_

#include <zephyr/dsp/types.h>
#include <zephyr/sys/util.h>

/*
 * Streamed samples ramp with their index since the stream started, wrapping
 * at SENSOR_EMUL_RAMP_MODULO, so a dropped or repeated frame shows as a gap.
 * Axis a, the channel's index in sensor-channels, of sample n arrives as
 * (a * MODULO + n % MODULO) * STEP milli-units.
 */
#define SENSOR_EMUL_RAMP_MODULO 0x100U
#define SENSOR_EMUL_RAMP_AXES   4
#define SENSOR_EMUL_RAMP_SHIFT  7

/* Multiples of 2^(28 - shift) convert to milli-units exactly */
#define SENSOR_EMUL_RAMP_LSB        BIT(28 - SENSOR_EMUL_RAMP_SHIFT)
#define SENSOR_EMUL_RAMP_MILLI_STEP 125

#define SENSOR_EMUL_RAMP(seq, axis)                                            \
	((q31_t)((((uint32_t)(axis) % SENSOR_EMUL_RAMP_AXES) *                 \
		  SENSOR_EMUL_RAMP_MODULO +                                    \
		  ((uint32_t)(seq) % SENSOR_EMUL_RAMP_MODULO)) *               \
		 SENSOR_EMUL_RAMP_LSB))

#endif /* SENSOR_EMUL_GENERATOR_H_ */
