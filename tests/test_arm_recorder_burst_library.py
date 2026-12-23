#!/usr/bin/env python3
"""Run the exact VRM3 Library Thumb image against the existing NOR/DAC mocks."""
import struct
import sys
import zlib
from pathlib import Path

from test_arm_library_fixed import ArmFixed, SLOTS
from test_arm_t5b import DAC_DHR, EXIT, F, MEDIUM, MENU, Flash, STACK_TOP, reference_pcm

PERIOD = 12000
PAGE = 256
DATA_OFFSET = 0x2000
STRIDE = 0xA00
META_OFFSET = 0x800
COMMIT_OFFSET = 0x900
CLIPS = 48
SAMPLES = 4096
RATE = 4000
ERASED = b'\xff' * PAGE


def sealed(head):
    return (head + struct.pack('<I', zlib.crc32(head))).ljust(PAGE, b'\xff')


class BurstFlash(Flash):
    def __init__(self):
        super().__init__(None)

    def add_slot(self, slot, clips, *, damaged=None, dirty_manifest=False):
        head = struct.pack('<8I', 0x334D5256, 3, slot, slot + DATA_OFFSET,
                           STRIDE, CLIPS, RATE, 1)
        self.blocks[slot + 0x1000] = sealed(head)
        self.blocks[slot + 0x1100] = b'\xa5' + ERASED[1:]
        if dirty_manifest:
            self.patch(slot + 0x1000 + 80, b'\x00')
        for index, payload in clips.items():
            assert len(payload) == 2048
            extent = slot + DATA_OFFSET + index * STRIDE
            stored = payload
            if damaged == index:
                stored = bytes((payload[0] ^ 1,)) + payload[1:]
            for off in range(0, len(stored), PAGE):
                self.blocks[extent + off] = stored[off:off + PAGE]
            meta = struct.pack('<8I', 0x33435256, 3, index + 1, SAMPLES,
                               RATE, len(payload), 14500000 + index,
                               zlib.crc32(payload))
            self.blocks[extent + META_OFFSET] = sealed(meta)
            self.blocks[extent + COMMIT_OFFSET] = b'\xa5' + ERASED[1:]
        return self



class BurstArm(ArmFixed):
    def __init__(self, *args, hold_menu=False, boundary_keys=(), **kwargs):
        self.hold_menu = hold_menu
        self.boundary_keys = list(boundary_keys)
        self.boundary_audio_count = 0
        super().__init__(*args, **kwargs)

    def choose_key(self):
        audio_count = self.calls['audio_path']
        if (self.pending_play and self.menu_blits == len(self.frames) and
                audio_count >= 3 and audio_count % 3 == 0 and
                audio_count != self.boundary_audio_count):
            self.boundary_audio_count = audio_count
            if self.hold_menu:
                self.hold_menu = False
                return MENU
            if self.boundary_keys:
                return self.boundary_keys.pop(0)
        return super().choose_key()


def run_case(code, offsets, flash, script, **kwargs):
    return BurstArm(code, offsets[:-3], firmware_offsets=offsets[-3:-1],
                    blit_offset=offsets[-1], flash=flash, script=script,
                    **kwargs).execute()


def audio_segments(mock, payloads, gain):
    events = sorted((event for group in mock.events.values() for event in group),
                    key=lambda event: event[2])
    expected = [reference_pcm(payload, gain)[0] for payload in payloads]
    active = False
    anchor = None
    pcm = []
    segment = 0
    ends = []
    for kind, args, at in events:
        if kind == 'path':
            if args[0]:
                assert not active and segment < len(expected)
                active, anchor, pcm = True, None, []
            elif active:
                assert anchor is not None
                assert pcm == expected[segment]
                assert at == anchor + (SAMPLES + 1) * PERIOD
                ends.append(at)
                segment += 1
                active = False
        elif kind == 'anchor' and active:
            anchor = at
        elif kind == 'write' and args[0] == DAC_DHR and active:
            assert anchor is not None
            assert at == anchor + (len(pcm) + 1) * PERIOD
            pcm.append(args[1])
    assert not active and segment == len(expected)
    return ends


def main():
    binary, abi = map(Path, sys.argv[1:])
    code = binary.read_bytes()
    assert 0 < len(code) <= 4096
    offsets = struct.unpack('<21H', abi.read_bytes())

    # A two-chunk slot plays from its first chunk through its final commit.
    payloads = [MEDIUM, bytes((value ^ 0x5A) for value in MEDIUM)]
    flash = BurstFlash().add_slot(SLOTS[3], {0: payloads[0], 1: payloads[1]})
    loud_keys = (F, 0, F, 0, F, 0, MENU, EXIT)
    played = run_case(code, offsets, flash, loud_keys, hold_menu=True)
    audio_segments(played, payloads, 8)
    played.state('PLAY OK', gain=8)
    assert played.read_counts[SLOTS[3] + DATA_OFFSET] == 3
    assert played.read_counts[SLOTS[3] + DATA_OFFSET + STRIDE] == 3

    # Exercise the final extent and exact 48-chunk playback boundary.
    full_payloads = [MEDIUM] * CLIPS
    full_flash = BurstFlash().add_slot(SLOTS[3], {i: MEDIUM for i in range(CLIPS)})
    full = run_case(code, offsets, full_flash, (MENU, EXIT), step=PERIOD)
    audio_segments(full, full_payloads, 1)
    full.state('PLAY OK')
    assert full.read_counts[SLOTS[3] + DATA_OFFSET + (CLIPS - 1) * STRIDE] == 3

    # A corrupt second payload is an interrupted terminal extent. Chunk zero
    # remains playable and the damaged payload never reaches the DAC.
    partial = BurstFlash().add_slot(SLOTS[3], {0: payloads[0], 1: payloads[1]}, damaged=1)
    retained = run_case(code, offsets, partial, (MENU, EXIT))
    audio_segments(retained, payloads[:1], 1)
    retained.state('PLAY OK')

    # A MENU edge after two chunks stops before the third chunk.
    payloads3 = payloads + [bytes((value ^ 0xA5) for value in MEDIUM)]
    stoppable = BurstFlash().add_slot(SLOTS[3],
        {i: payload for i, payload in enumerate(payloads3)})
    stopped = run_case(code, offsets, stoppable, (MENU, EXIT),
                       boundary_keys=(0, MENU))
    audio_segments(stopped, payloads3[:2], 1)
    stopped.state('READY')

    # A committed extent after a gap makes the slot sparse and unplayable.
    sparse = BurstFlash().add_slot(SLOTS[3], {0: payloads[0], 2: payloads[1]})
    rejected = run_case(code, offsets, sparse, (MENU, EXIT))
    assert not rejected.events
    assert any('S4' in frame and 'READY' in frame for _, frame in rejected.frames)

    # A reserved manifest byte invalidates even an otherwise valid slot.
    dirty = BurstFlash().add_slot(SLOTS[3], {0: payloads[0]}, dirty_manifest=True)
    rejected = run_case(code, offsets, dirty, (MENU, EXIT))
    assert not rejected.events

    print(f'test_arm_recorder_burst_library: 6 cases, {len(code)} B raw, '
          f'{max(STACK_TOP - mock.low_sp for mock in (played, full, retained, stopped, rejected))} B observed app stack')


if __name__ == '__main__':
    main()
