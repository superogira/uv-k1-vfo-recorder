#!/usr/bin/env python3
"""Run the raw, unpackaged Library overlay in the existing Thumb bus mock."""
import struct
import sys
import zlib
from pathlib import Path

from test_arm_loud import ArmLoud
import test_arm_t5b as t5b
from test_arm_t5b import (
    ARGS, BLOCK, DAC_DHR, EXIT, F, FREQ, MASK32, MENU, NONE,
    PERIOD, RANGES, SRAM, STACK_BOTTOM, STACK_TOP, TABLE, VMA, ZERO, Flash,
    in_range, reference_pcm,
)

S4, MANIFEST, DESC, DATA, END = 0xa0000, 0xa1000, 0xa1200, 0xa2000, 0xc0000
CHUNK_SAMPLES, MIN_STACK = 4096, 3904


def reference_s4(payload, n, gain):
    """Independent full-clip oracle, including an odd last nibble."""
    steps = (7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,50,55,60,66,
             73,80,88,97,107,118,130,143,157,173,190,209,230,253,279,307,337,371,408,
             449,494,544,598,658,724,796,876,963,1060,1166,1282,1411,1552,1707,1878,
             2066,2272,2499,2749,3024,3327,3660,4026,4428,4871,5358,5894,6484,7132,
             7845,8630,9493,10442,11487,12635,13899,15289,16818,18500,20350,22385,
             24623,27086,29794,32767)
    pred = idx = 0
    samples = []
    for i in range(n):
        code = (payload[i // 2] >> (4 * (i % 2))) & 15
        step = steps[idx]
        diff = step // 8 + sum(v for b, v in ((1, step // 4), (2, step // 2), (4, step)) if code & b)
        pred = min(32767, max(-32768, pred + (-diff if code & 8 else diff)))
        idx = min(88, max(0, idx + (-1, -1, -1, -1, 2, 4, 6, 8)[code & 7]))
        samples.append(min(2047, (pred + 8) // 16))
    peak = max(map(abs, samples))
    q8 = max(256, min(gain * 256, 2047 * 256 // max(1, peak)))
    if gain == 8:
        def shape(v):
            m = abs(v)
            y = 8 * m if m <= 192 else 1536 + 2 * (m - 192) if m <= 320 else 1792 + (m - 320) // 8
            return 2048 + (-y if v < 0 else y)
        return list(map(shape, samples))
    return [2048 + v * q8 // 256 for v in samples]


class LibraryFlash(Flash):
    def clip(self, index, pcm_n):
        # Independent wire literals; all fixture writes are in the mock.
        def sealed(data):
            return data + struct.pack('<I', zlib.crc32(data))

        def page(addr, data):
            self.blocks[addr] = data.ljust(BLOCK, b'\xff')

        page(MANIFEST, sealed(struct.pack('<4s9I', b'VRM1', 1, 7, DESC,
              0x200, DATA, 0x4000, 16000, 8000, 1)))
        page(MANIFEST + BLOCK, b'\xa5')
        desc, base = DESC + index * 0x200, DATA + index * 0x4000
        payload = bytearray((i * 17 + i // 256) & 255 for i in range((pcm_n + 1) // 2))
        if pcm_n & 1:
            payload[-1] &= 15
        page(desc, sealed(struct.pack('<4s2I', b'VRI1', 1, index + 1)))
        page(desc + BLOCK, sealed(struct.pack('<4s9I', b'VRC1', 1, index + 1,
             pcm_n, 8000, len(payload), FREQ, 4095, 0, zlib.crc32(payload))))
        for off in range(0, len(payload), BLOCK):
            page(base + off, bytes(payload[off:off + BLOCK]))
        page(base + 0x3f00, b'\xa5')
        return payload


class ArmLibrary(ArmLoud):
    def __init__(self, *args, changing_page=None, **kwargs):
        self.changing_page = changing_page
        self.frequencies = []
        self.scans = self.short_copies = 0
        super().__init__(*args, **kwargs)

    def stack_floor(self):
        if self.guard_sp is None or self.stack < MIN_STACK:
            return STACK_TOP - 512
        return max(STACK_BOTTOM, self.guard_sp - self.stack)

    def callback(self, uc, addr, n, data):
        name = self.stubs.get(addr)
        if name == 'sys_stack_free_now':
            assert not self.calls['blit_status'] and not self.calls[name]
            self.calls['blit_status'] = 1  # T5B callback expects its status banner.
            super().callback(uc, addr, n, data)
            del self.calls['blit_status']
            return
        if name == 'draw_frequency':
            self.frequencies.append(uc.reg_read(ARGS[0]))
        if name == 'get_key':
            self.scans += 1
            self.clock += 9000  # Deliberately more than one DAC period; not a measurement.
        super().callback(uc, addr, n, data)

    # The shared MMIO hooks permit it only on an explicitly authorized
    # action with MENU; unlike T5B, a Library segment runs after the redraw
    # and possibly on a NONE poll. Keep the strict action allowlist.
    def read_hook(self, *args):
        key = self.key
        if self.key_index in self.actions:
            self.key = MENU
        try:
            super().read_hook(*args)
        finally:
            self.key = key

    def write_hook(self, *args):
        key = self.key
        if self.key_index in self.actions:
            self.key = MENU
        try:
            super().write_hook(*args)
        finally:
            self.key = key

    def storage_read(self, addr, dest, n):
        self.restored()
        assert n == BLOCK and addr % BLOCK == 0
        assert any(in_range(addr, n, lo, hi) for lo, hi in RANGES + ((S4, END),))
        assert dest % 4 == 0 and in_range(dest, n, self.sp(), STACK_TOP)
        if self.scratch is None:
            self.scratch = dest
        assert dest == self.scratch
        self.reads.append(addr)
        self.read_counts[addr] += 1
        prefill = bytes(self.uc.mem_read(dest, n))
        if prefill != ZERO:
            assert self.previous_storage is not None
            last_addr, last = self.previous_storage
            assert last_addr == addr
            prefix = {0x100000: 24, 0x101000: 24, 0x081000: 64}.get(addr, BLOCK)
            assert prefill == bytes(x ^ 255 for x in last[:prefix]) + ZERO[prefix:]
        raw = self.flash.page(addr)
        if self.changing_page and addr == self.changing_page[0]:
            visits = self.read_counts[addr]
            if self.changing_page[1] <= visits < self.changing_page[1] + 2:
                raw = bytes((raw[0] ^ 1,)) + raw[1:]
                self.short_copies += 1
        self.clock += 7000  # No overlap with paced DAC writes in this design.
        self.uc.mem_write(dest, raw)
        self.previous_storage = addr, raw

    def execute(self):
        self.uc.emu_start(VMA | 1, 0, count=30000000)
        assert self.returned and self.frame is None
        assert bytes(self.uc.mem_read(SRAM, STACK_BOTTOM - SRAM)) == self.nonstack[0]
        assert bytes(self.uc.mem_read(STACK_TOP, SRAM + 0x4000 - STACK_TOP)) == self.nonstack[1]
        assert bytes(self.uc.mem_read(TABLE, self.size)) == self.api
        self.restored()
        if self.bad:
            assert not self.calls and not self.reads and not self.events and not self.mmio_reads
        else:
            assert self.calls['sys_stack_free_now'] == 1 and not self.calls['blit_status']
            if self.stack >= MIN_STACK:
                assert self.key_reads == len(self.keys)
        return self

    def samples(self, actions, lengths):
        out, previous = [], None
        for action, n in zip(actions, lengths):
            events = self.events[action]
            anchor = next(t for kind, _, t in events if kind == 'anchor')
            assert previous is None or anchor - previous >= 10 * 48000
            times = []
            active = False
            for kind, args, t in events:
                if kind == 'path':
                    active = bool(args[0])
                    if not active and times:
                        assert t >= times[-1]
                elif kind == 'write' and args[0] == DAC_DHR and active:
                    times.append(t)
                    out.append(args[1])
            assert len(times) == n
            assert times == [anchor + i * PERIOD for i in range(1, n + 1)]
            previous = times[-1]
        return out


def main():
    binary, abi = map(Path, sys.argv[1:])
    code = binary.read_bytes()
    assert 0 < len(code) <= 4096
    offsets = struct.unpack('<20H', abi.read_bytes())
    results = []

    def run(**kwargs):
        m = ArmLibrary(code, offsets[:-2], firmware_offsets=offsets[-2:],
                       **({'stack': MIN_STACK} | kwargs)).execute()
        results.append(m)
        return m

    t5b.MIN_STACK = MIN_STACK  # The shared callback enforces the launch threshold.
    for bad in ('null', 'abi', 'api', 'size', 'tiny-size', 'sys_storage_read'):
        run(bad=bad).no_audio()
    run(bad='firmware', firmware_version=b'F4HWN v6.0.0').no_audio()
    run(stack=MIN_STACK - 1).state('LOW STACK')
    run(keys=(EXIT,)).no_audio()

    # S3 is one paced segment in every gain mode.
    for presses, gain in enumerate((1, 2, 4, 8)):
        keys = (NONE,) + (F, NONE) * presses
        action = len(keys) + 1
        m = run(keys=keys + (MENU, NONE, EXIT), actions=(action,), start_cycle=MASK32 - 8000000)
        assert m.samples((action,), (4096,)) == reference_pcm(m.flash.payload, gain)[0]

    f = LibraryFlash(None)
    n = 8197
    p = f.clip(6, n)
    script = (NONE, MENU, NONE, MENU, NONE, MENU, NONE, NONE, EXIT)
    actions = (2, 6, 7)
    m = run(flash=f, keys=script, actions=actions)
    m.state('PAUSED')
    audio = m.samples(actions, (4096, 4096, 5))
    assert audio == reference_s4(p, n, 1)

    # Full 4 s record crosses the 32-bit cycle wrap. The final segment has
    # 3328 samples, and gain must reflect the whole clip, not each segment.
    fmax = LibraryFlash(None)
    pmax = fmax.clip(6, 32000)
    keys = (NONE, F, NONE, F, NONE, F, NONE, MENU) + (NONE,) * 8 + (EXIT,)
    actions = tuple(range(8, 16))
    m = run(flash=fmax, keys=keys, actions=actions, start_cycle=MASK32 - 12000000)
    assert m.samples(actions, (4096,) * 7 + (3328,)) == reference_s4(pmax, 32000, 8)
    assert m.clock > MASK32

    # Wrong agreeing data that appears after the validation/catalogue passes.
    bad_page = DATA + 6 * 0x4000 + 2048
    m = run(flash=f, keys=(NONE, MENU, NONE, NONE, EXIT), actions=(2, 3),
            changing_page=(bad_page, 7))
    assert m.short_copies == 2
    m.state('FAILED')
    assert m.samples((2,), (4096,)) == reference_s4(p, n, 1)[:4096] and not m.events[3]

    print(f'test_arm_library_draft: {len(results)} cases, raw {len(code)} B, '
          f'max app stack {max(STACK_TOP - m.low_sp for m in results)} B')


if __name__ == '__main__':
    main()
