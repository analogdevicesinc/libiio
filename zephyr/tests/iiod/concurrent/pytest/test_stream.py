# Copyright (c) 2026 Analog Devices, Inc.
# SPDX-License-Identifier: MIT

"""Two clients streaming from two devices at once.

stream.conf pins the thread pool to `connections + 3 * buffers` with no
headroom, so the second stream fails to start if a buffer costs more.
"""

import signal
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor

import iio
import pytest
from iiod_fixtures import assert_ramp, channels_mask, read_blocks

# Must match buffer-block-count in stream-emul.overlay.
NB_BLOCKS = 2

# Distinct lengths, so a block delivered to the wrong stream is caught.
PLAN = (('stream-emul-0', 32), ('stream-emul-1', 64))
assert len({n for _, n in PLAN}) == len(PLAN), 'PLAN lengths must differ'


def _capture(uri: str, device_name: str, samples: int) -> bytes:
    """Stream `samples` from `device_name` in a context of its own."""
    ctx = iio.Context(uri)
    try:
        dev = next(d for d in ctx.devices if d.name == device_name)
        return read_blocks(dev, channels_mask(dev, ['accel_x']), samples, nb_blocks=NB_BLOCKS)
    finally:
        del ctx


@pytest.fixture(scope='module')
def sample_size(iiod_ready, iiod_uri) -> int:
    """Bytes per sample, read once to avoid spending extra client slots."""
    ctx = iio.Context(iiod_uri)
    try:
        dev = next(d for d in ctx.devices if d.name == PLAN[0][0])
        return (dev.find_channel('accel_x').data_format.length + 7) // 8
    finally:
        del ctx


@pytest.fixture(autouse=True)
def settle():
    """Let the DUT reap client slots between tests."""
    yield
    time.sleep(0.5)


def test_two_clients_stream_concurrently(iiod_uri, sample_size):
    """Both streams run at once, twice, each getting exactly its own samples."""
    expected = {name: n * sample_size for name, n in PLAN}

    for _ in range(2):
        with ThreadPoolExecutor(max_workers=len(PLAN)) as pool:
            futures = {name: pool.submit(_capture, iiod_uri, name, n) for name, n in PLAN}
            got = {name: f.result() for name, f in futures.items()}

        for name, _ in PLAN:
            assert len(got[name]) == expected[name], (
                f'{name}: expected {expected[name]} bytes, got {len(got[name])}'
            )
            assert_ramp(got[name], axes=(0,))

        time.sleep(0.5)


# Streams until killed; prints once the first block has arrived.
_STREAM_FOREVER = f"""
import sys
import iio
ctx = iio.Context(sys.argv[1])
dev = next(d for d in ctx.devices if d.name == '{PLAN[0][0]}')
mask = iio.ChannelsMask(dev)
mask.channels = [dev.find_channel('accel_x')]
for i, block in enumerate(iio.Stream(dev.buffers[0], mask, {PLAN[0][1]}, {NB_BLOCKS})):
    if i == 0:
        print('streaming', flush=True)
"""


def test_a_killed_client_frees_its_buffer(iiod_uri, sample_size):
    """A client killed mid-stream does not keep the device's buffer."""
    name, n = PLAN[0]
    client = subprocess.Popen([sys.executable, '-c', _STREAM_FOREVER, iiod_uri],
                              stdout=subprocess.PIPE, text=True)
    try:
        assert client.stdout.readline().strip() == 'streaming', 'the client never streamed'
    finally:
        client.send_signal(signal.SIGKILL)
        client.wait(timeout=5)

    deadline = time.monotonic() + 10.0
    while True:
        try:
            got = _capture(iiod_uri, name, n)
            break
        except OSError as err:
            if time.monotonic() > deadline:
                raise AssertionError(f'{name} still unusable 10 s after the kill: {err}')
            time.sleep(0.2)

    assert len(got) == n * sample_size
    assert_ramp(got, axes=(0,))
