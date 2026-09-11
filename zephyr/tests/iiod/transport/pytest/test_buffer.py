# Copyright (c) 2026 Analog Devices, Inc.
# SPDX-License-Identifier: MIT

import iio
from iiod_fixtures import assert_ramp, channels_mask, read_blocks

_SAMPLES = 8
_BLOCKS = 2

# buffer-block-count in common/emul/stream-emul.overlay
_POOL_BLOCKS = 2


def test_stream_delivers_every_sample(iiod_context: iio.Context):
    dev = iiod_context.find_device('stream-emul-0')
    raw = read_blocks(dev, channels_mask(dev), _SAMPLES, _BLOCKS, _POOL_BLOCKS)
    assert len(assert_ramp(raw)) == _SAMPLES * _BLOCKS
