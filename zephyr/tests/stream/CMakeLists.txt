# Copyright (c) 2026 Analog Devices, Inc.
# SPDX-License-Identifier: MIT

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(libiio_stream)

target_sources(app PRIVATE src/main.c src/xyz_only_accel.c src/xyz_only_stream.c)
