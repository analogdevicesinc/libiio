# Copyright (c) 2026 Analog Devices, Inc.
# SPDX-License-Identifier: MIT

"""Reopening a buffer over USB must not cost the transport a receive buffer.

A leaked receive buffer only shows up on a different pipe, so the test
reopens one pipe repeatedly and then opens a second one.
"""

import contextlib

import iio
import pytest
from iiod_fixtures import channels_mask, read_blocks

# One watermark of three 32-bit axes per capture.
_SAMPLES = 4
_SAMPLE_BYTES = 12

# More cycles than the RX pool has buffers (num-pipes, 3 by default).
_CYCLES = 8


@pytest.fixture(scope='session')
def stream_devices(iiod_context):
    return [iiod_context.find_device(f'stream-emul-{i}') for i in range(2)]


@contextlib.contextmanager
def _buffer_open(dev):
    """Hold a buffer open on dev: one OPEN_PIPE/CLOSE_PIPE cycle on a data pipe."""
    stream = iio.Stream(dev.buffers[0], channels_mask(dev), _SAMPLES, nb_blocks=1)
    try:
        yield stream
    finally:
        del stream


def _capture(dev):
    return len(read_blocks(dev, channels_mask(dev), _SAMPLES))


def test_reopening_a_buffer_leaves_a_second_pipe_usable(stream_devices):
    first, second = stream_devices

    for cycle in range(_CYCLES):
        assert _capture(first) == _SAMPLES * _SAMPLE_BYTES, f'cycle {cycle} lost its samples'

    # Hold the first pipe so the second buffer gets a different one.
    with _buffer_open(first) as first_stream:
        next(iter(first_stream))
        assert _capture(second) == _SAMPLES * _SAMPLE_BYTES
