#!/usr/bin/env python3
"""Execute the packaged S3-only LOUD player against the T5B CPU/bus mock."""
import struct
import sys
from pathlib import Path

from check_diagnostic import read_app
from test_arm_t5b import (ArmT5B, EXIT, F, Flash, LOUD, MEDIUM, MENU,
                         MIN_STACK, NONE, PAYLOAD, PERIOD, QUIET, SILENCE,
                         STACK_TOP, complete_reads, reference_pcm)


class ArmLoud(ArmT5B):
    status_text = 'S3 LOUD  READ ONLY'

    def read_hook(self, uc, access, addr, size, value, data):
        # Read-only firmware strings live outside the API table.
        if 0x08000700 <= addr and addr + size <= 0x08000740:
            return
        super().read_hook(uc, access, addr, size, value, data)

    def state(self, text, *, key=None, gain=None):
        if gain != 8:
            return super().state(text, key=key, gain=gain)
        assert any(text in frame and 'LOUD (8X)' in frame and
                   (key is None or i == key) for i, frame in self.frames)


def main():
    app, abi = sys.argv[1:]
    code = read_app(app, 'loud')
    offsets = struct.unpack('<20H', Path(abi).read_bytes())
    results = []

    def run(**kwargs):
        result = ArmLoud(code, offsets[:-2], firmware_offsets=offsets[-2:], **kwargs).execute()
        results.append(result)
        return result

    for bad in ('null', 'abi', 'api', 'size', 'tiny-size', 'sys_storage_read'):
        # Tiny/short API cases are rejected before accessing the pointers.
        run(bad=bad).no_audio()
    run(bad='firmware', firmware_version=b'F4HWN v6.0.0').no_audio()
    low = run(stack=MIN_STACK - 1)
    low.state('LOW STACK')
    assert not low.reads and not low.key_reads
    low.no_audio()
    run(keys=(EXIT,)).no_audio()
    for flash in (Flash(None), Flash().patch(PAYLOAD, b'\0')):
        rejected = run(keys=(NONE, MENU, F, EXIT), flash=flash)
        rejected.state('NO VALID CLIP')
        rejected.no_audio()

    for presses, gain in enumerate((1, 2, 4, 8, 1)):
        # The final pass cycles all the way back to the launch default.
        keys = (MENU, MENU, NONE) + (F, F, NONE) * presses
        action = len(keys)
        m = run(keys=keys + (MENU, MENU, NONE, EXIT), actions=(action,), flash=Flash(MEDIUM))
        m.expect_play(action, gain)
        assert not m.events and m.reads == complete_reads()

    for data in (QUIET, LOUD, SILENCE):
        script = (NONE, F, NONE, F, NONE, F, NONE, MENU, EXIT)
        m = run(keys=script, actions=(7,), flash=Flash(data), start_cycle=0xfffff000)
        m.expect_play(7, 8)
        assert not m.events and not m.calls['uidivmod']
        pcm, _, _ = reference_pcm(data, 8)
        assert all(40 <= v <= 4056 for v in pcm)

    m = run(keys=script, actions=(7,), fault=(7, 11 * PERIOD + 1000, 0))
    m.expect_play(7, 8, count=11, end_at=11 * PERIOD + 1000)
    assert not m.events and m.frozen_reads == 20000
    print(f'test_arm_loud: {len(results)} cases, exact paced PCM and cleanup, '
          f'max app stack {max(STACK_TOP - m.low_sp for m in results)} B')


if __name__ == '__main__':
    main()
