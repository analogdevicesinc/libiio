/*
 * Copyright (c) 2026 Analog Devices, Inc.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef XYZ_ONLY_STREAM_H_
#define XYZ_ONLY_STREAM_H_

#include <zephyr/kernel.h>

/**
 * @brief Park the next decode, of any instance, until @p release is given.
 *
 * @p reached is given once the decode is parked. One-shot; NULL disarms.
 */
void xyz_only_stream_set_decode_gate(struct k_sem *reached, struct k_sem *release);

#endif /* XYZ_ONLY_STREAM_H_ */
