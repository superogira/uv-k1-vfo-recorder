#!/usr/bin/env python3
"""Exact unpackaged fixed Library on Cortex-M0; mock NOR, not real timing."""
import struct
import sys
import zlib
from collections import deque
from pathlib import Path

from unicorn import UC_HOOK_CODE
from unicorn.arm_const import UC_ARM_REG_PRIMASK, UC_ARM_REG_R0, UC_ARM_REG_R1

from test_arm_library_draft import DATA, DESC, END, MANIFEST, S4, LibraryFlash
from test_arm_loud import ArmLoud
from test_arm_t5a import BRR, BSRR, CS, DR, GPIO, GUARD_REGS, SR
from test_arm_t5b import (
    ARGS, BLOCK, DAC_CR, DAC_DHR, EXIT, F, FREQ, MASK32, MENU, MIN_STACK,
    NONE, PERIOD, SERVICES, SRAM, STACK_BOTTOM, STACK_TOP, TABLE, VMA, Flash, MEDIUM,
    in_range, reference_pcm,
)

UP, DOWN = 11, 12
SLOTS = (0x40000, 0x60000, 0x80000, S4)
SPI_REGS = {**GUARD_REGS, DR: 0}
READ_OPS = {3, 5, 0x35, 0x9f}
IDR, ODR = GPIO + 0x10, GPIO + 0x14


class ArmFixed(ArmLoud):
    def __init__(self, code, offsets, *, blit_offset, script=(), cancel_after=None,
                 busy=0, sus=0, unknown=False, fail_at=None, unresolved=False, change=None,
                 rxne_delay=0, backstep=0, frozen_gap=False, deadline=None,
                 cs_delays=None, **kwargs):
        self.wire = None
        self.wires = []
        self.rx = None
        self.cut = self.stuck = False
        self.blocked = False
        self.cancel_after = cancel_after
        self.script = deque(script)
        self.pending_play = False
        self.menu_blits = 0
        self.busy, self.sus, self.unknown = busy, sus, unknown
        self.fail_at, self.unresolved, self.change = fail_at, unresolved, change
        self.injected = False
        self.frequencies = []
        self.wip_checked = False
        self.rxne_delay, self.rxne_pending, self.rxne_misses = rxne_delay, 0, 0
        self.cut_polls = 0
        self.backstep, self.frozen_gap = backstep, frozen_gap
        self.gap_samples, self.gap_counts = [], []
        self.frame_start, self.released = None, False
        # Per edge and register, model stale readback for N reads (None sticks).
        self.cs_delays = cs_delays or {}
        self.cs_edge = None
        self.cs_reads = {}
        self.deadline, self.deadline_hit = deadline, False
        self.fatal_drawn = False
        regs = SPI_REGS | {0x40020008: 0, 0x40020030: 0} | kwargs.pop('regs', {})
        # The parent HUD fixture never exposes its blocking viewer callback to
        # this app: assign that mock stub to the LCD-only ABI slot instead.
        offsets = list(offsets)
        blit = SERVICES.index('blit_full')
        assert 0 < offsets[blit + 1] < blit_offset
        offsets[blit + 1] = blit_offset
        bad_blit = kwargs.get('bad') == 'blit_page'
        if bad_blit:
            kwargs['bad'] = 'blit_full'  # Parent omits this callback pointer.
        super().__init__(code, offsets, regs=regs, **kwargs)
        addr, = (addr for addr, service in self.stubs.items() if service == 'blit_full')
        self.stubs[addr] = 'blit_page'
        self.immutable_flash = self.flash.blocks.copy()
        if (busy or sus or unknown or unresolved or frozen_gap or self.bad == 'guard' or
                None in self.cs_delays.values()):
            self.uc.hook_add(UC_HOOK_CODE, self.fail_stop, begin=VMA, end=VMA + len(self.code) - 1)

    def cs_settled(self, edge):
        assert self.cs_edge == edge
        delays = [self.cs_delays.get((edge, reg), 0) for reg in (IDR, ODR)]
        settled = None not in delays
        expected = max(delays) + 1 if settled else 24
        assert self.cs_reads == {IDR: expected, ODR: expected}
        return settled

    def fail_stop(self, uc, address, n, _):
        if bytes(uc.mem_read(address, n)) == b'\x30\xbf':
            assert uc.reg_read(UC_ARM_REG_PRIMASK) == 1
            assert self.regs[ODR] & CS and self.wire is None
            if self.released:
                self.cs_settled(BSRR)
            assert self.fatal_drawn
            self.blocked = True
            uc.emu_stop()

    def block_hook(self, uc, addr, n, _):
        sp = self.sp()
        self.low_sp = min(sp, self.low_sp)
        assert self.stack_floor() <= sp <= STACK_TOP
        assert in_range(addr, n, VMA, VMA + len(self.code)) or addr in (*self.stubs, 0x08000100)

    def choose_key(self):
        assert not self.wire and not self.stuck
        assert not self.uc.reg_read(UC_ARM_REG_PRIMASK)
        if self.cancel_after is not None and len(self.reads) >= self.cancel_after:
            return EXIT
        if not self.frames or any(label in self.frames[-1][1] for label in ('SCAN', 'Rec. Library', 'Rec. Clear')):
            return NONE
        if self.pending_play:
            if self.menu_blits == len(self.frames):
                return NONE
            self.pending_play = False
        key = self.script.popleft() if self.script else EXIT
        if key == MENU and 'NO CLIP' not in self.frames[-1][1]:
            self.pending_play, self.menu_blits = True, len(self.frames)
        return key

    def spi_clock(self):
        if self.wire is not None:
            if (self.deadline == 'periodic' and not self.deadline_hit and
                    self.wire[0] == 3 and len(self.wire) >= 18):
                self.clock = self.frame_start + 48000
                self.deadline_hit = True
        elif self.released:
            assert self.cs_settled(BSRR)
            self.cs_edge = None
            if self.deadline == 'final' and not self.deadline_hit and self.wires[-1][0] == 3:
                self.clock = self.frame_start + 48000
                self.deadline_hit = True
            self.released = False
        else:
            value = self.clock
            if len(self.gap_samples) == 1:
                value -= self.backstep
            self.gap_samples.append(value)
            if not self.frozen_gap:
                self.clock += 64
            return value
        value = self.clock
        self.clock += 64
        return value

    def callback(self, uc, addr, n, data):
        name = self.stubs.get(addr)
        masked = uc.reg_read(UC_ARM_REG_PRIMASK)
        assert not self.fatal_drawn, 'callback or loader return after fatal LCD update'
        assert name == 'cycles_48mhz' or not masked
        assert name != 'sys_storage_read', 'used unbounded resident flash read'
        assert self.wire is None or name == 'cycles_48mhz', f'{name} inside SPI frame'
        if self.stuck:
            assert name in ('display_clear', 'print_bold', 'blit_page')
        if name == 'cycles_48mhz' and self.regs[DAC_CR] != 1:
            assert masked == 1 and self.sp() % 8 == 0
            uc.reg_write(UC_ARM_REG_R0, self.spi_clock() & MASK32)
            uc.reg_write(UC_ARM_REG_R1, 0xa5a5a5a5)
            return
        if name == 'blit_page':
            assert self.sp() % 8 == 0 and self.frame is not None
            assert uc.reg_read(UC_ARM_REG_R0) == 8
            self.calls[name] += 1
            if any(text in ('CS!', 'SPI!', 'RESET') for text in self.frame):
                assert len(self.frame) == 1
                self.fatal_drawn = True
            self.frames.append((self.key_index, tuple(self.frame)))
            self.frame = None
            return
        if name == 'sys_stack_free_now':
            self.calls['blit_status'] = 1
            super().callback(uc, addr, n, data)
            del self.calls['blit_status']
            return
        if name == 'draw_frequency':
            assert self.frame is not None
            freq, x, y, _ = (uc.reg_read(reg) for reg in ARGS)
            assert 0 < freq < 130000000 and x < 128 and y < 7
            self.frequencies.append(freq)
            self.calls[name] += 1
            return
        if name == 'get_key':
            self.keys = [NONE] * self.key_reads + [self.choose_key()]
        super().callback(uc, addr, n, data)

    def reply(self, pos):
        opcode = self.wire[0]
        if opcode == 5 and pos == 1:
            return self.busy
        if opcode == 0x35 and pos == 1:
            self.wip_checked = not (self.busy or self.sus or self.unknown)
            return self.sus
        if opcode == 0x9f and 1 <= pos <= 3:
            return (b'\x00\x20\x15' if self.unknown else b'\x85\x20\x15')[pos - 1]
        if opcode == 3 and pos >= 4:
            addr = int.from_bytes(self.wire[1:4], 'big')
            assert addr % BLOCK == 0 and in_range(addr, BLOCK, SLOTS[0], END)
            if pos == 4:
                self.reads.append(addr)
                self.read_counts[addr] += 1
                if addr == self.fail_at and not self.injected:
                    self.injected = self.cut = True
                    self.stuck = self.unresolved
            value = self.flash.page(addr)[pos - 4]
            if self.change == addr and self.read_counts[addr] >= 2 and pos == 4:
                value ^= 1
            return value
        return 0

    def read_hook(self, uc, access, addr, n, value, data):
        masked = uc.reg_read(UC_ARM_REG_PRIMASK)
        if masked and addr in SPI_REGS:
            assert n == 4 and self.regs[DAC_CR] != 1
            if addr == SR:
                if self.cut:
                    self.cut_polls += 1
                if self.rxne_pending:
                    assert self.rx is not None and not self.cut
                    self.rxne_pending -= 1
                    self.rxne_misses += 1
                    self.clock += 1
                    value = 2
                else:
                    value = (0x80 if self.stuck else 2) | int(self.rx is not None)
            elif addr == DR:
                assert self.wire is not None and self.rx is not None and not self.rxne_pending and not self.cut
                value, self.rx = self.rx, None
            else:
                value = self.regs[addr]
                if addr in (IDR, ODR) and self.cs_edge is not None:
                    delay = self.cs_delays.get((self.cs_edge, addr), 0)
                    self.cs_reads[addr] += 1
                    assert self.cs_reads[addr] <= 24, 'CS confirmation exceeded its bound'
                    if delay is None or self.cs_reads[addr] <= delay:
                        value ^= CS
            uc.mem_write(addr, struct.pack('<I', value))
            return
        key = self.key
        if self.pending_play:
            self.key = MENU
            self.actions.add(self.key_index)
        try:
            super().read_hook(uc, access, addr, n, value, data)
        finally:
            self.key = key

    def write_hook(self, uc, access, addr, n, value, data):
        if addr in (BRR, BSRR, DR):
            assert uc.reg_read(UC_ARM_REG_PRIMASK) == 1 and self.regs[DAC_CR] != 1
            if addr == BRR:
                assert n == 4 and value == CS and self.wire is None
                first, *checks, self.frame_start = self.gap_samples
                assert checks and all(t - first < 48 for t in checks[:-1])
                assert checks[-1] - first >= 48, 'CS asserted without a valid masked gap'
                self.gap_counts.append(len(self.gap_samples))
                self.gap_samples.clear()
                self.wire = bytearray()
                self.regs[IDR] = self.regs[ODR] = 0
                self.cs_edge, self.cs_reads = BRR, {IDR: 0, ODR: 0}
            elif addr == BSRR:
                assert n == 4 and value == CS and self.wire is not None
                if not self.wire:
                    assert not self.cs_settled(BRR), 'released without sending anything after verified CS'
                elif self.cut:
                    assert self.cut_polls == (48 if self.unresolved else 25)
                elif self.deadline == 'periodic' and self.deadline_hit and self.wire[0] == 3:
                    assert len(self.wire) == 25, 'did not stop at the timed checkpoint'
                else:
                    assert len(self.wire) == {3: 260, 5: 2, 0x35: 2, 0x9f: 4}[self.wire[0]]
                self.wires.append(bytes(self.wire))
                self.regs[IDR] = self.regs[ODR] = CS
                self.cs_edge, self.cs_reads = BSRR, {IDR: 0, ODR: 0}
                self.wire = self.rx = None
                self.cut = False
                self.released = True
            else:
                assert n == 1 and self.wire is not None and self.rx is None
                pos = len(self.wire)
                if not pos:
                    assert self.cs_settled(BRR), 'SPI byte before CS confirmation'
                    assert value in READ_OPS, f'forbidden opcode {value:#x}'
                    if value == 3:
                        assert self.wip_checked, 'READ before trustworthy NOR ready'
                elif self.wire[0] != 3 or pos > 3:
                    assert value == 255
                self.wire.append(value)
                self.rx = self.reply(pos)
                if self.cut:
                    self.rx = None
                else:
                    self.rxne_pending = self.rxne_delay
            return
        key = self.key
        if self.pending_play:
            self.key = MENU
            self.actions.add(self.key_index)
        try:
            super().write_hook(uc, access, addr, n, value, data)
        finally:
            self.key = key

    def execute(self, *, blocked=False):
        self.uc.emu_start(VMA | 1, 0, count=85000000)
        assert self.blocked == blocked and self.returned != blocked
        assert self.fatal_drawn == blocked
        assert bool(self.uc.reg_read(UC_ARM_REG_PRIMASK)) == blocked
        assert bytes(self.uc.mem_read(SRAM, STACK_BOTTOM - SRAM)) == self.nonstack[0]
        assert bytes(self.uc.mem_read(STACK_TOP, SRAM + 0x4000 - STACK_TOP)) == self.nonstack[1]
        assert bytes(self.uc.mem_read(TABLE, self.size)) == self.api
        assert self.flash.blocks == self.immutable_flash and self.wire is None and self.frame is None
        self.restored()
        if not blocked and self.wires:
            assert [w[0] for w in self.wires[-3:]] == [5, 0x9f, 0x35]
        return self

    def expect_audio(self, payload, gain):
        assert len(self.events) == 1
        (_, events), = self.events.items()
        anchor, = (t for kind, _, t in events if kind == 'anchor')
        active, pcm, end = False, [], None
        for kind, args, t in events:
            if kind == 'path':
                if active and not args[0]:
                    end = t
                active = bool(args[0])
            elif kind == 'write' and args[0] == DAC_DHR and active:
                assert t == anchor + (len(pcm) + 1) * PERIOD
                pcm.append(args[1])
        assert pcm == reference_pcm(payload, gain)[0] and end == anchor + 4097 * PERIOD
        self.state('PLAY OK')


class FixedFlash(Flash):
    def clip(self, slot, index, *, samples=4096, freq=FREQ, payload=None):
        # Derive fixture addresses from the independent draft wire fixture, then
        # patch the two absolute manifest fields and reseal for relocation.
        draft = LibraryFlash()
        data = draft.clip(index, samples)
        delta = slot - S4
        self.blocks.update((addr + delta, page) for addr, page in draft.blocks.items()
                           if S4 <= addr < END)
        self.patch(slot + 0x1000 + 12, struct.pack('<I', slot + 0x1200))
        self.patch(slot + 0x1000 + 20, struct.pack('<I', slot + 0x2000))
        self.seal(slot + 0x1000, 40)
        meta = slot + 0x1300 + index * 0x200
        self.patch(meta + 24, struct.pack('<I', freq))
        if payload is not None:
            assert len(payload) == len(data)
            data = payload
            base = slot + 0x2000 + index * 0x4000
            for off in range(0, len(data), BLOCK):
                self.patch(base + off, data[off:off + BLOCK])
            self.patch(meta + 36, struct.pack('<I', zlib.crc32(data)))
        self.seal(meta, 40)
        return data

    def seal(self, addr, length):
        self.patch(addr + length, struct.pack('<I', zlib.crc32(self.page(addr)[:length])))


def s4fixt(*, long=False):
    flash = FixedFlash()
    p = flash.clip(S4, 6, samples=8192 if long else 4096)
    return flash, p


def main():
    binary, abi = map(Path, sys.argv[1:])
    code = binary.read_bytes()
    assert 0 < len(code) <= 4096
    offsets = struct.unpack('<21H', abi.read_bytes())
    results = []

    def run(label, *, fatal=None, **kwargs):
        try:
            m = ArmFixed(code, offsets[:-3], firmware_offsets=offsets[-3:-1],
                         blit_offset=offsets[-1], **kwargs).execute(blocked=fatal is not None)
            if fatal is not None:
                assert m.frames[-1][1] == (fatal,)
        except Exception:
            print(f'fixed Library case failed: {label}', file=sys.stderr)
            raise
        results.append(m)
        return m

    for bad in ('null', 'api', 'abi', 'tiny-size', 'size', 'get_key', 'cycles_48mhz', 'blit_page'):
        m = run(bad, bad=bad)
        assert not m.calls and not m.wires
    m = run('short stack', stack=MIN_STACK - 1)
    m.state('LOW RAM')
    assert not m.wires
    for label, fatal, kw in [('WIP', 'RESET', dict(busy=1)),
                             ('WEL', 'RESET', dict(busy=2)),
                             ('SUS', 'RESET', dict(sus=128)),
                             ('unexpected JEDEC', 'RESET', dict(unknown=True)),
                             ('CS low before assertion', 'SPI!', dict(bad='guard', regs={IDR: 0})),
                             ('active DMA4', 'SPI!', dict(bad='guard', regs={0x40020048: 2}))]:
        m = run(label, fatal=fatal, **kw)
        assert not m.reads and not m.key_reads and not m.events

    m = run('frozen masked gap never selects NOR', frozen_gap=True, fatal='RESET')
    assert len(m.gap_samples) == 65 and not m.wires and not m.key_reads
    m = run('negative masked gap is retried across wrap', backstep=128, start_cycle=MASK32 - 63)
    assert m.wires and m.gap_counts == [4] * len(m.wires)
    f, p = s4fixt()
    m = run('IDR settles on the 24th read at both CS edges', flash=f, script=(MENU, EXIT),
            cs_delays={(BRR, IDR): 23, (BSRR, IDR): 23})
    m.expect_audio(p, 1)
    for reg, name in ((IDR, 'IDR'), (ODR, 'ODR')):
        for edge, label, wire in ((BRR, 'assertion', b''), (BSRR, 'release', b'\x05\xff')):
            m = run(f'persistent {name} mismatch on CS {label}', fatal='CS!',
                    cs_delays={(edge, reg): None})
            assert m.wires == [wire] and not m.reads and not m.key_reads and not m.events
    m = run('valid page exceeds 512 aggregate misses', rxne_delay=3)
    assert m.reads == [slot + 0x1000 for slot in reversed(SLOTS)]
    assert all(len(w) == 260 for w in m.wires if w[0] == 3)
    assert m.rxne_misses == 3 * sum(map(len, m.wires))
    for deadline in ('periodic', 'final'):
        m = run(f'whole frame deadline ({deadline}) with verified recovery',
                flash=s4fixt()[0], deadline=deadline)
        m.state('NO CLIP')
        assert m.deadline_hit and len(m.reads) == 1 and not m.events

    m = run('legacy S3 is not a new clip', flash=Flash(MEDIUM), script=(MENU, EXIT))
    m.state('NO CLIP')
    assert not m.events and m.reads == [slot + 0x1000 for slot in reversed(SLOTS)]

    f, p = s4fixt()
    f.clip(S4, 2, freq=FREQ + 1)
    for i, slot in enumerate(SLOTS[:-1]):
        f.clip(slot, 0, freq=FREQ + 4 - i)
    m = run('browse every slot, newest within each; LOUD', flash=f,
            script=(DOWN, NONE) * 4 + (UP, NONE) * 4 + (F, NONE) * 3 + (MENU, EXIT))
    assert m.frequencies[:9] == [FREQ + i for i in (0, 1, 2, 3, 4, 3, 2, 1, 0)]
    assert [frame[0] for _, frame in m.frames if 'READY' in frame][:9] == [
        'S4 7', 'S4 3', 'S3 1', 'S2 1', 'S1 1', 'S2 1', 'S3 1', 'S4 3', 'S4 7']
    m.expect_audio(p, 8)
    m.state('PLAY OK', gain=8)

    for i, slot in enumerate(SLOTS[:-1], 1):
        f = FixedFlash()
        f.clip(slot, 0, payload=MEDIUM)
        m = run(f'play relocated S{i} without resident read', bad='sys_storage_read', flash=f,
                script=(F, NONE, F, NONE, MENU, EXIT), start_cycle=MASK32 - 1000)
        m.expect_audio(MEDIUM, 4)
        assert m.calls['uidivmod'] == 1
        assert all(slot <= a < slot + 0x20000 or (a - 0x1000) in SLOTS for a in m.reads)
        assert m.read_counts[slot + 0x2000] == 2

    for field, value in ((12, DESC), (20, DATA)):
        s1 = SLOTS[0]
        f = FixedFlash()
        f.clip(s1, 0)
        f.patch(s1 + 0x1000 + field, struct.pack('<I', value)).seal(s1 + 0x1000, 40)
        m = run(f'reject CRC-valid manifest with cross-slot field {field}', flash=f)
        m.state('NO CLIP')
        assert not m.events and m.reads == [slot + 0x1000 for slot in reversed(SLOTS)]

    s4_commit = DATA + 6 * 0x4000 + 0x3f00
    for label, f in (
            ('reject long draft', s4fixt(long=True)[0]),
            ('dirty S4 anchor', s4fixt()[0].patch(MANIFEST + 255, b'\xfe')),
            ('dirty S4 reserve', s4fixt()[0].patch(s4_commit - 1, b'\xfe')),
            ('torn S4 commit', s4fixt()[0].patch(s4_commit, b'\xe5')),
            ('bad S4 CRC', s4fixt()[0].patch(DATA + 6 * 0x4000, b'\xff'))):
        m = run(label, flash=f, script=(MENU, EXIT))
        assert not m.events
        m.state('NO CLIP')

    m = run('changed S4 payload rejected before DAC claim', flash=s4fixt()[0],
            change=DATA + 6 * 0x4000, script=(MENU, EXIT))
    m.state('FAILED')
    assert not m.events
    m = run('cancel initial scan at verified idle', flash=s4fixt()[0], cancel_after=8)
    assert len(m.reads) == 8 and not m.events
    m = run('bounded SPI failure with verified recovery', flash=s4fixt()[0], fail_at=MANIFEST)
    m.state('NO CLIP')
    assert m.injected and not m.events
    m = run('unresolved SPI fail-stop', flash=s4fixt()[0], fail_at=MANIFEST,
            unresolved=True, fatal='SPI!')
    assert m.injected and not m.events
    m = run('ADC guard rejects active DMA', flash=s4fixt()[0], script=(MENU, EXIT),
            regs={0x40012408: 0x000e0101})
    m.state('FAILED')
    assert not m.events

    print(f'test_arm_library_fixed: {len(results)} cases, {len(code)} B raw, '
          f'{max(STACK_TOP - m.low_sp for m in results)} B max app stack')


if __name__ == '__main__':
    main()
