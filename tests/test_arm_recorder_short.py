#!/usr/bin/env python3
"""Execute the stock buffered S1–S4 writer's exact Cortex-M0 Thumb bytes.

Usage: python3 tests/test_arm_recorder_short.py RECORD.bin RECORD-ABI.bin
       (a FAP1 .app with a valid header/CRC may replace RECORD.bin).
Use the original blit_full ABI blob for the withdrawn beta.1 image.
Requires Unicorn. NOR, carrier and ADC are entirely synthetic; this is not
physical slot ownership, hardware qualification or a real-time proof.
"""
import argparse
import hashlib
import struct
import zlib
from collections import Counter, deque
from pathlib import Path

from unicorn import (Uc, UC_ARCH_ARM, UC_MODE_THUMB, UC_MODE_MCLASS,
                     UC_HOOK_BLOCK, UC_HOOK_CODE, UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE,
                     UC_PROT_ALL, UC_PROT_READ, UC_PROT_EXEC, UC_PROT_WRITE)
from unicorn.arm_const import (UC_CPU_ARM_CORTEX_M0, UC_ARM_REG_SP, UC_ARM_REG_LR,
                              UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2,
                              UC_ARM_REG_R3, UC_ARM_REG_R12, UC_ARM_REG_PRIMASK)
from test_arm_t5a import (SRAM, VMA, STACK_BOTTOM, STACK_TOP, MOCK, TABLE, STOP,
    SAVED, NONE, MENU, EXIT, F, MUTE, FM, MIN_STACK, SAMPLES, PERIOD, MASK32,
    GPIO, RCC, DMA, SR, DR, BRR, BSRR, CS, GUARD_REGS, DACEN, PA4_MASK,
    APBENR1, APBENR2, DAC_CR, DAC_DHR, ADC_CR2, TIM6_CR1, BLOCK, ERASED,
    MARK_A, MARK_B, MARK_END, JEDEC, FREQ, canonical_marker, adc_value,
    reference_payload, in_range)

# The archived beta.1 ABI blob has blit_full in the same word where the
# updated blob has blit_page. They are distinct offsets in app_api_t.
BLIT_SERVICES = {32: 'blit_full', 380: 'blit_page'}
LCD_SERVICES = ('display_clear', 'print_bold', 'blit_page')
SERVICES = (*LCD_SERVICES, 'get_key', 'delay_ms', 'sys_stack_free_now',
            'cycles_48mhz', 'rx_freq', 'beam_get', 'bk_read', 'audio_path',
            'set_af', 'af_capture_open', 'af_capture_close')
FATAL_TITLE = 'RESET'
IDENTITY = ('Fusion', 'F4HWN v7.0.0', 'f6f34cbc')
ARGS = (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3)
UP, DOWN = 11, 12
SLOTS = (0x40000, 0x60000, 0x80000, 0xa0000)
SLOT_SIZE, EXTENT = 0x20000, 0x4000
ADC = 0x40012400
ADC_SR, ADC_DR = ADC, ADC + 0x50
ADC_CLEAR = MASK32 ^ (2 | 16 | 32)
ADC_START = (1 << 22) | (1 << 20)
# Nonzero unrelated fields are intentional; the guard masks only its own pins.
BASELINE = GUARD_REGS | {APBENR2: 1 << 9, ADC_CR2: 0x000e0001,
    DMA + 8: 0, DMA + 0x30: 0, TIM6_CR1: 1, DAC_CR: 0, DAC_DHR: 837,
    ADC_SR: 0, ADC + 4: 0, ADC + 0x30: 0, ADC + 0x38: 4, ADC_DR: 0}
CAPTURE_REGS = {RCC + 0x34, RCC + 0x38, APBENR1, APBENR2, GPIO, DAC_CR,
    DAC_DHR, ADC_CR2, DMA + 8, DMA + 0x30, TIM6_CR1, ADC_SR, ADC_DR,
    ADC + 4, ADC + 0x30, ADC + 0x38}
CLIP = reference_payload()


def read_app(path):
    data = Path(path).read_bytes()
    if data.startswith(b'FAP1'):
        magic, hdr, abi, api, size, crc, entry, flags, name, version, vma, caps, assets, acrc = \
            struct.unpack_from('<4sHBBIIHH16s16sIIHH', data)
        assert (magic, hdr, abi, api, entry, vma, assets, acrc) == (b'FAP1', 1, 1, 3, 0, VMA, 0, 0)
        assert flags & 1 and flags & 4 and caps & 0x18 == 0x18
        assert name.rstrip(b'\0') and version.rstrip(b'\0')
        assert len(data) == 64 + size and zlib.crc32(data[64:]) == crc
        data = data[64:]
    assert 0 < len(data) <= 4096
    return data


def seal(head, n):
    return (head + struct.pack('<I', zlib.crc32(head))).ljust(n, b'\xff')


def reservation(base):
    head = struct.pack('<4s9I', b'VRM1', 1, 7, base + 0x1200, 0x200,
                       base + 0x2000, EXTENT, 16000, 8000, 1)
    return [(base + 0x1000, seal(head, 64)), (base + 0x1100, b'\xa5')]


def clip_programs(base, i, freq=FREQ):
    desc, payload = base + 0x1200 + i * 0x200, base + 0x2000 + i * EXTENT
    intent = seal(struct.pack('<4s2I', b'VRI1', 1, i + 1), 16)
    # Short writer deliberately omits measurement of ADC peak-to-peak.
    meta = seal(struct.pack('<4s9I', b'VRC1', 1, i + 1, SAMPLES, 8000,
                            len(CLIP), freq, 0, 0, zlib.crc32(CLIP)), 64)
    return [(desc, intent)] + [(payload + j, CLIP[j:j + BLOCK]) for j in range(0, len(CLIP), BLOCK)] + [
        (desc + BLOCK, meta), (payload + EXTENT - BLOCK, b'\xa5')]


def marker(gen, slot, previous):
    return seal(struct.pack('<4sIIIBBBB', b'FMP3', gen, 0x1d800, 0x12345678,
                            slot, slot ^ 255, previous, previous ^ 255), BLOCK)


def page_map(programs):
    return {addr: data.ljust(BLOCK, b'\xff') for addr, data in programs}


class Nor:
    def __init__(self, base, initial, expected, fault):
        self.base = base
        # Distinguishable data outside the selected slot and marker sectors.
        self.initial = {MARK_A: canonical_marker(), 0: b'\x12' * BLOCK,
                        0x20000: b'\x34' * BLOCK, 0xc0000: b'\x56' * BLOCK,
                        0x102000: b'\x78' * BLOCK}
        self.initial.update({b: bytes([i]) * BLOCK for i, b in enumerate(SLOTS) if b != base})
        self.initial.update(initial)
        self.pages = self.initial.copy()
        self.expected = list(expected)
        self.fault = fault
        self.wel = False
        self.busy = 0
        self.programs, self.reads, self.frames = [], [], []
        self.current, self.verified = None, 0
        self.wren_count = 0

    def page(self, addr):
        return self.pages.get(addr, ERASED)

    def response(self, wire, pos):
        op = wire[0]
        if pos == 0:
            assert op in (2, 3, 5, 6, 0x15, 0x35, 0x9f), f'forbidden opcode {op:#x}'
            assert not self.busy or op == 5, 'command while WIP'
        elif op == 5:
            assert pos == 1
            return (2 if self.wel else 0) | bool(self.busy)
        elif op in (0x35, 0x15):
            assert pos == 1
            return 0
        elif op == 0x9f:
            return JEDEC[pos - 1]
        elif op == 3 and pos >= 4:
            addr = int.from_bytes(wire[1:4], 'big')
            assert addr % BLOCK == 0 and (in_range(addr, BLOCK, self.base, self.base + SLOT_SIZE)
                or in_range(addr, BLOCK, MARK_A, MARK_END)), f'out-of-scope READ {addr:#x}'
            assert pos < 4 + BLOCK and not self.wel
            value = self.page(addr)[pos - 4]
            if self.fault == 'readback' and self.current == addr and pos == 4:
                value ^= 1
            return value
        return 0

    def finish(self, wire, allowance):
        op = wire[0]
        assert len(wire) == {2: len(wire), 3: 260, 5: 2, 6: 1, 0x15: 2, 0x35: 2, 0x9f: 4}[op]
        addr = int.from_bytes(wire[1:4], 'big') if op in (2, 3) else 0
        if op == 3:
            assert wire[4:] == ERASED
            self.reads.append(addr)
            if self.current is not None:
                assert addr == self.current, 'missing immediate PP readback'
                assert self.frames[-7:] == [(2, addr), (5, 0), (5, 0), (5, 0),
                                             (5, 0), (0x35, 0), (0x15, 0)]
                if self.fault != 'readback':
                    self.verified += 1
                self.current = None
        elif op == 6:
            assert not self.wel and not self.busy and self.current is None
            assert len(self.programs) < allowance, 'WREN before confirmation/complete armed capture or retry'
            assert self.wren_count == len(self.programs) == self.verified
            want, _ = self.expected[len(self.programs)]
            assert self.frames[-3:] == [(5, 0), (0x35, 0), (3, want)], 'WREN without idle/blank-page recheck'
            assert self.page(want) == ERASED
            self.wren_count += 1
            self.wel = self.fault != 'wren'
        elif op == 2:
            assert self.wel and not self.busy and self.current is None
            assert len(self.programs) < allowance and self.wren_count == len(self.programs) + 1
            assert self.frames[-2:] == [(6, 0), (5, 0)], 'PP without WEL status check'
            data = wire[4:]
            assert (addr, data) == self.expected[len(self.programs)], f'wrong PP {addr:#x}/{len(data)}'
            assert self.page(addr) == ERASED
            self.pages[addr] = bytes(a & b for a, b in zip(self.page(addr), data)) + ERASED[len(data):]
            self.programs.append((addr, data))
            self.wel = False
            self.busy = 2 if self.fault != 'busy' else 100000
            self.current = addr
        elif op == 5:
            assert wire[1:] == b'\xff'
            if self.busy:
                self.busy -= 1
        else:
            assert wire[1:] == b'\xff' * (len(wire) - 1)
        self.frames.append((op, addr))


# Each key step asserts the completed PP and ADC totals BEFORE returning the
# key, and independently limits writes and captures DURING that iteration.
# The first get_key is the inherited key sample; no BK read then.
# Fields: key, carrier, PP ceiling, capture ceiling, previous PP, previous ADC.
def step(key=NONE, carrier=False, writes=0, captures=0, *, prior=None, samples=None):
    return key, carrier, writes, captures, writes if prior is None else prior, captures * SAMPLES if samples is None else samples


def select(slot):
    # S4 default; exercise both wrap and decline selection.
    keys = {1: [UP], 2: [UP, UP], 3: [DOWN], 4: []}[slot]
    seq = [step(MENU), step(MENU), step()]  # held MENU on entry is inert
    for key in keys:
        seq.extend([step(key), step(key), step()])
    return seq


def confirm(slot, *, writes=2):
    return select(slot) + [step(MENU), step(MENU), step(), step(F), step(),
        step(MENU), step(), step(MENU, True, writes, prior=0), step(NONE, True, writes)]


class ArmShort:
    def __init__(self, code, offsets, *, slot=4, initial=None, expected=(), script=(),
                 fault=None, stack=MIN_STACK, identity=IDENTITY, bad=None, regs=None,
                 overrun_at=None, changed_freq=False, backstep_at=None, rxne_delay=0, cs_delay=0, cs_stuck=None):
        self.code, self.base = code, SLOTS[slot - 1]
        self.blit = BLIT_SERVICES[offsets[3]]
        self.legacy = self.blit == 'blit_full'
        services = (*SERVICES[:2], self.blit, *SERVICES[3:])
        self.uc = uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS)
        uc.ctl_set_cpu_model(UC_CPU_ARM_CORTEX_M0)
        self.stack, self.guard_sp, self.low_sp = stack, None, STACK_TOP
        self.nor = Nor(self.base, initial or {}, expected, fault)
        self.steps = deque(script)
        self.calls = Counter()
        self.regs = BASELINE | (regs or {})
        self.baseline = self.regs.copy()
        self.clock = MASK32 - 10000  # wrap early; additional captures are relative deadlines
        self.backstep_at = backstep_at
        self.last_tick = self.backstep_anchor = self.backstep_key_poll = None
        self.backstep_recovered = False
        self.rxne_delay = rxne_delay
        self.rxne_pending = self.rxne_misses = 0
        self.cs_delay, self.cs_stuck = cs_delay, cs_stuck
        self.cs_pending = self.cs_misses = 0
        self.speaker, self.af = True, FM
        self.audio = []
        self.opened = self.settled = self.pending = False
        self.capture_starts, self.sample_times = [], []
        self.samples = self.capture_samples = self.conversions = 0
        self.overrun_at = overrun_at
        self.changed_freq = changed_freq
        self.wire = self.rx = self.last_sr = None
        self.guard_seen = set()
        self.last_high = None
        self.draw = None
        self.displays = []
        self.fatal_drawn = False
        self.carrier = False
        self.allowance = self.capture_limit = 0
        self.returned = self.blocked = False
        self.last_block = None
        self.repeat = 0

        uc.mem_map(SRAM, 0x4000, UC_PROT_ALL)
        uc.mem_write(SRAM, b'\xa5' * 0x4000)
        uc.mem_write(VMA, code)
        self.nonstack = (bytes(uc.mem_read(SRAM, STACK_BOTTOM - SRAM)),
                         bytes(uc.mem_read(STACK_TOP, SRAM + 0x4000 - STACK_TOP)))
        uc.mem_map(MOCK, 0x1000, UC_PROT_ALL)
        self.stubs = {MOCK + i * 4: name for i, name in enumerate(services)}
        for addr in (*self.stubs, STOP):
            uc.mem_write(addr, b'\x70\x47')
        self.size, *fields, self.ch_size, self.mod_off = offsets
        assert len(fields) == len(services) + 3
        assert (self.size, self.ch_size, self.mod_off) == (408, 44, 12)
        assert len(set(fields)) == len(fields) and all(4 <= f <= self.size - 4 and not f % 4 for f in fields)
        self.api_size = max(fields) + 4
        api = bytearray(self.size)
        struct.pack_into('<BBH', api, 0, 0 if bad == 'abi' else 1, 2 if bad == 'api' else 3,
                         self.api_size - 4 if bad == 'size' else self.api_size)
        for addr, field, name in zip(self.stubs, fields, services):
            if bad != name:
                struct.pack_into('<I', api, field, addr | 1)
        for i, (field, text) in enumerate(zip(fields[-3:], identity)):
            if text is not None:
                addr = MOCK + 0x400 + i * 0x40
                uc.mem_write(addr, text.encode() + b'\0')
                struct.pack_into('<I', api, field, addr)
        self.api = bytes(api)
        uc.mem_write(TABLE, self.api)
        self.mock = bytes(uc.mem_read(MOCK, 0x1000))
        uc.mem_protect(MOCK, 0x1000, UC_PROT_READ | UC_PROT_EXEC)
        for page in {addr & ~0xfff for addr in self.regs}:
            uc.mem_map(page, 0x1000, UC_PROT_READ | UC_PROT_WRITE)
        uc.reg_write(UC_ARM_REG_R0, 0 if bad == 'null' else TABLE)
        uc.reg_write(UC_ARM_REG_SP, STACK_TOP)
        uc.reg_write(UC_ARM_REG_LR, STOP | 1)
        uc.reg_write(UC_ARM_REG_PRIMASK, 0)
        self.saved = {reg: 0x12345670 + i for i, reg in enumerate(SAVED)}
        for reg, value in self.saved.items():
            uc.reg_write(reg, value)
        # Use native address filters: ordinary stack/code reads need no Python
        # callback. Unmapped accesses still trap and all nonstack bytes are
        # checked after execution. Keep a hook on the entire MMIO window.
        uc.hook_add(UC_HOOK_BLOCK, self.block_hook, begin=VMA, end=VMA + len(code) - 1)
        uc.hook_add(UC_HOOK_CODE, self.callback, begin=MOCK, end=STOP)
        uc.hook_add(UC_HOOK_MEM_READ, self.read_hook, begin=0x40000000, end=MASK32)
        uc.hook_add(UC_HOOK_MEM_WRITE, self.write_hook, begin=0x40000000, end=MASK32)
        uc.hook_add(UC_HOOK_MEM_WRITE, self.stack_hook, begin=SRAM, end=SRAM + 0x3fff)
        # Execution outside the supplied image or real API stubs is forbidden.
        for lo, hi in ((SRAM, VMA - 1), (VMA + len(code), SRAM + 0x3fff),
                       (STOP + 2, MOCK + 0xfff)):
            uc.hook_add(UC_HOOK_BLOCK, self.bad_execution, begin=lo, end=hi)
        uc.mem_protect(SRAM, 0x2000, UC_PROT_READ | UC_PROT_EXEC)
        uc.mem_protect(SRAM + 0x2000, 0x2000, UC_PROT_READ | UC_PROT_WRITE)

    def bad_execution(self, uc, addr, n, _):
        raise AssertionError(f'execution outside image/API {addr:#x}/{n}')

    def stack_hook(self, uc, _, addr, n, value, data):
        assert in_range(addr, n, self.floor(), STACK_TOP), f'nonstack write {addr:#x}/{n}'
        self.low_sp = min(self.low_sp, addr)

    def sp(self):
        return self.uc.reg_read(UC_ARM_REG_SP)

    def pm(self):
        return self.uc.reg_read(UC_ARM_REG_PRIMASK)

    def floor(self):
        return STACK_TOP - 512 if self.guard_sp is None else max(STACK_BOTTOM, self.guard_sp - self.stack)

    def block_hook(self, uc, addr, n, _):
        sp = self.sp()
        self.low_sp = min(sp, self.low_sp)
        assert self.floor() <= sp <= STACK_TOP, f'unsafe SP {sp:#x}'
        assert in_range(addr, n, VMA, VMA + len(self.code)) or addr in (*self.stubs, STOP)
        if self.wire is not None:
            assert self.pm() == 1
        # The fail-stop is a deliberate branch to itself, not a timeout or a
        # normal return. Recognize it without needing ELF symbols/PC offsets.
        self.repeat = self.repeat + 1 if addr == self.last_block else 0
        self.last_block = addr
        if self.repeat == 5 and bytes(uc.mem_read(addr, 2)) == b'\xfe\xe7':
            assert self.pm() == 0 and self.wire is None
            self.blocked = True
            uc.emu_stop()

    def read_hook(self, uc, _, addr, n, value, data):
        if (in_range(addr, n, VMA, VMA + len(self.code)) or in_range(addr, n, self.floor(), STACK_TOP)
                or in_range(addr, n, TABLE, TABLE + self.size) or in_range(addr, n, MOCK + 0x400, MOCK + 0x4c0)):
            return
        assert not self.fatal_drawn, 'MMIO read after fatal LCD update'
        assert n == 4, f'bad MMIO read {addr:#x}/{n}'
        if self.pm():
            assert not self.opened and addr in (*GUARD_REGS, DR), f'bad masked read {addr:#x}'
            if self.wire is None:
                self.guard_seen.add(addr)
                value = self.regs[addr]
            elif addr == SR:
                if self.rxne_pending:
                    assert self.rx is not None
                    self.rxne_pending -= 1
                    self.rxne_misses += 1
                    self.clock += 1
                    value = self.last_sr = 2
                else:
                    value = self.last_sr = 2 | int(self.rx is not None)
            elif addr == DR:
                assert self.rx is not None and self.last_sr & 1 and not self.rxne_pending
                value, self.rx = 0xfeed0000 | self.rx, None
                self.last_sr = None
            else:
                assert addr in (GPIO + 0x10, GPIO + 0x14)
                value = self.regs[addr]
        else:
            assert addr in CAPTURE_REGS and self.capture_limit > 0, f'bad unmasked read {addr:#x}'
            if addr in (DAC_CR, DAC_DHR):
                assert self.regs[APBENR1] & DACEN
            if addr == ADC_DR:
                assert self.pending and self.regs[ADC_SR] == 2
                assert self.opened and self.speaker and self.af == FM and self.settled
                value = adc_value(self.capture_samples)
                self.samples += 1
                self.capture_samples += 1
                self.pending = False
                self.regs[ADC_SR] = 0
            else:
                value = self.regs[addr]
        if addr == GPIO + 0x10 and self.cs_pending:
            self.cs_pending -= 1
            self.cs_misses += 1
            value ^= CS
        uc.mem_write(addr, struct.pack('<I', value))

    def write_hook(self, uc, _, addr, n, value, data):
        if in_range(addr, n, self.floor(), STACK_TOP):
            self.low_sp = min(self.low_sp, addr)
            return
        assert not self.fatal_drawn, 'MMIO write after fatal LCD update'
        if self.pm():
            assert not self.opened
            if (addr, n, value) == (BRR, 4, CS):
                assert self.wire is None and self.guard_seen >= set(GUARD_REGS), 'incomplete SPI guard'
                if not self.legacy and self.backstep_anchor is not None:
                    assert self.backstep_recovered, 'selected NOR before a fresh sample confirmed the CS-high gap'
                self.guard_seen.clear()
                if self.last_high is not None:
                    assert self.clock - self.last_high >= 48
                self.selected_at = self.clock
                self.wire = bytearray()
                self.regs[GPIO + 0x10] = self.regs[GPIO + 0x14] = 0
                self.cs_pending = 1000 if self.cs_stuck == "assert" else self.cs_delay
                self.last_sr = None
            elif (addr, n, value) == (BSRR, 4, CS):
                assert self.wire is not None and self.rx is None
                if not self.wire:
                    # Selection was abandoned before sending any byte.
                    assert self.cs_pending > 0
                    self.regs[GPIO + 0x10] = self.regs[GPIO + 0x14] = CS
                    self.cs_pending = 0
                    self.wire = None
                    return
                assert self.last_sr == 2
                assert self.clock - self.selected_at < 48000
                if self.wire[0] in (2, 6):
                    # Reservation is allowed at confirmation, but a clip may
                    # not start burning NOR until its whole buffer is sampled
                    # and the owned ADC/audio session has been cleaned up.
                    assert self.samples == self.capture_limit * SAMPLES
                    assert self.calls['af_capture_close'] == self.capture_limit
                    assert self.regs | {GPIO + 0x10: CS, GPIO + 0x14: CS} == self.baseline
                self.nor.finish(bytes(self.wire), self.allowance)
                self.regs[GPIO + 0x10] = self.regs[GPIO + 0x14] = CS
                self.cs_pending = 1000 if self.cs_stuck == "release" else self.cs_delay
                self.wire = None
                self.last_high = self.clock
                self.guard_seen.clear()
            else:
                assert (addr, n) == (DR, 1) and self.wire is not None and self.rx is None
                assert self.last_sr is not None and self.last_sr & 2
                assert not self.cs_pending, "SPI clocked before chip-select settled"
                pos = len(self.wire)
                self.wire.append(value)
                self.rx = self.nor.response(self.wire, pos)
                if self.wire[0] == 3:
                    self.rxne_pending = self.rxne_delay
                self.last_sr = None
                self.clock += 16
            return
        assert n == 4 and self.capture_limit > 0 and self.wire is None, f'bad unmasked write {addr:#x}/{n}'
        if addr == APBENR1:
            assert value ^ self.regs[addr] == DACEN
        elif addr == ADC_SR:
            assert value == ADC_CLEAR and self.opened
            self.regs[addr] = 0
            return
        elif addr == ADC_CR2:
            assert self.opened
            if value == self.baseline[addr] | ADC_START:
                assert self.speaker and self.af == FM and self.settled and not self.pending
                assert self.regs[ADC_SR] == 0 and self.capture_samples < SAMPLES
                assert self.capture_starts[-1] is not None
                deadline = self.capture_starts[-1] + (self.capture_samples + 1) * PERIOD
                assert 0 <= self.clock - deadline <= 500, (self.clock, deadline)
                self.sample_times.append(self.clock)
                self.conversions += 1
                self.pending = True
                self.regs[ADC_SR] = 32 if self.capture_samples == self.overrun_at else 2
                # SWSTART is self-clearing in the mock; no asynchronous ISR.
                value &= ~(1 << 22)
            else:
                assert value in (self.baseline[addr], self.baseline[addr] & ~((1 << 20) | 1))
                self.pending = False
        elif addr in (DAC_CR, DAC_DHR, GPIO):
            assert not self.opened and not self.speaker and self.af == MUTE
            assert value == self.baseline[addr], f'wrong restore {addr:#x}={value:#x}'
        else:
            raise AssertionError(f'forbidden peripheral write {addr:#x}')
        self.regs[addr] = value

    def c_string(self, addr):
        out = bytearray()
        for p in range(addr, addr + 32):
            assert in_range(p, 1, VMA, VMA + len(self.code)) or in_range(p, 1, self.sp(), STACK_TOP)
            ch = self.uc.mem_read(p, 1)[0]
            if not ch:
                return out.decode('ascii')
            out.append(ch)
        raise AssertionError('unterminated display string')

    def restored(self):
        assert self.regs == self.baseline and not self.opened and not self.pending
        if self.calls['af_capture_open']:
            assert not self.speaker and self.af == MUTE
        else:
            assert self.speaker and self.af == FM

    def callback(self, uc, addr, n, data):
        sp = self.sp()
        if addr == STOP:
            assert not self.fatal_drawn, 'normal return after fatal LCD update'
            assert sp == STACK_TOP and self.pm() == 0 and self.wire is None
            assert all(uc.reg_read(r) == v for r, v in self.saved.items())
            assert not self.nor.wel and not self.nor.busy
            self.returned = True
            uc.emu_stop()
            return
        assert addr in self.stubs and sp % 8 == 0
        name = self.stubs[addr]
        assert not self.fatal_drawn, f'{name} called after fatal LCD update'
        self.calls[name] += 1
        r0, r1, r2, r3 = (uc.reg_read(r) for r in ARGS)
        ret = 0
        if name == 'cycles_48mhz':
            ret = self.clock & MASK32
            if self.calls[name] == self.backstep_at:
                assert not self.opened and self.wire is None and self.last_tick is not None
                self.backstep_anchor = self.last_tick
                self.backstep_key_poll = self.calls['get_key']
                ret = (ret - 480000) & MASK32  # one stale firmware tick
            elif self.backstep_anchor is not None and not self.backstep_recovered:
                self.backstep_recovered = 48 <= ((ret - self.backstep_anchor) & MASK32) < (1 << 31)
            self.last_tick = ret
            if self.opened:
                assert self.pm() == 0 and self.settled and self.speaker and self.af == FM
                if self.capture_starts[-1] is None:
                    self.capture_starts[-1] = self.clock
                self.clock += 500
            else:
                assert self.legacy or self.pm(), 'unmasked SPI clock sample'
                # After a stale poll, a single frame-start sample is not
                # yet 48 cycles past the first sample in the CS-high gap.
                self.clock += 16 if self.backstep_at and not self.legacy else 24
        else:
            assert not self.pm() and self.wire is None, f'unsafe API {name}'
            if self.nor.busy or self.nor.wel:
                assert not self.legacy and name in LCD_SERVICES, f'unsafe API {name} while NOR busy/WEL'
            if name == 'get_key':
                self.restored()
                assert self.steps, 'unexpected extra key poll'
                ret, self.carrier, self.allowance, self.capture_limit, prior, samples = self.steps.popleft()
                assert len(self.nor.programs) == prior, ('PP count', prior, len(self.nor.programs))
                assert self.samples == samples, ('sample count', samples, self.samples)
            elif name == 'bk_read':
                assert r0 == 0x0c
                ret = 2 if self.carrier else 0
            elif name == 'sys_stack_free_now':
                assert self.guard_sp is None
                self.guard_sp = sp
                ret = self.stack
            elif name == 'display_clear':
                self.restored()
                assert self.draw is None
                self.draw = []
            elif name == 'print_bold':
                assert self.draw is not None and r1 == 0 and r2 == 127 and r3 < 7
                if not self.draw:
                    assert r3 == 0
                self.draw.append(self.c_string(r0))
            elif name == self.blit:
                assert self.draw
                if not self.legacy:
                    assert r0 == 8, 'blit_page must update the full LCD frame buffer'
                if not self.legacy and self.draw[0] in (FATAL_TITLE, 'RST!', 'SPI!', 'CS!'):
                    assert len(self.draw) in (1, 2)
                    self.fatal_drawn = True
                else:
                    assert not (self.nor.busy or self.nor.wel), 'nonfatal LCD update while NOR busy/WEL'
                    assert len(self.draw) == 2 and self.draw[1] in ('S1', 'S2', 'S3', 'S4')
                self.displays.append(tuple(self.draw))
                self.draw = None
            elif name == 'beam_get':
                assert in_range(r0, self.ch_size, sp, STACK_TOP) and r0 % 4 == 0
                ch = bytearray(self.ch_size)
                struct.pack_into('<I', ch, 0, FREQ + 1) # channel copy is NOT rx_freq
                ch[self.mod_off] = 0
                uc.mem_write(r0, bytes(ch))
            elif name == 'rx_freq':
                ret = FREQ + int(self.changed_freq and self.calls['af_capture_close'] != 0)
            elif name == 'audio_path':
                assert r0 in (0, 1)
                if r0:
                    assert self.opened and self.settled and self.af == FM and not self.speaker
                self.speaker = bool(r0)
                self.audio.append(('path', r0))
            elif name == 'af_capture_open':
                assert not self.opened and not self.speaker and self.regs[APBENR1] & DACEN
                assert self.regs[DAC_CR] == 0 and self.calls[name] <= self.capture_limit and self.carrier
                self.opened, self.settled = True, False
                self.capture_samples = 0
                self.capture_starts.append(None)
                self.regs[GPIO] |= PA4_MASK
                self.regs[DAC_CR], self.regs[DAC_DHR] = 0x3f, 2048
                self.audio.append(('open',))
            elif name == 'set_af':
                assert self.opened and not self.speaker and r0 in (FM, MUTE)
                self.af = r0
                self.audio.append(('af', r0))
            elif name == 'delay_ms':
                assert r0 == (50 if self.opened else 40)
                if self.opened:
                    assert not self.speaker and self.af == FM
                    self.settled = True
                    self.audio.append(('settle',))
                self.clock += r0 * 48000
            elif name == 'af_capture_close':
                assert self.opened and not self.speaker and self.af == MUTE and not self.pending
                self.opened = False
                self.audio.append(('close',))
            else:
                raise AssertionError(name)
        # Exercise caller-clobbered registers, as real firmware services may.
        uc.reg_write(UC_ARM_REG_R0, ret)
        for reg in (UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_R12):
            uc.reg_write(reg, 0xa5a5a5a5)

    def execute(self, *, blocked=False, programs=None, audio=0, samples=None):
        self.uc.emu_start(VMA | 1, 0, count=100000000)
        assert self.blocked == blocked and self.returned != blocked, 'unexpected return or instruction budget exhausted'
        assert self.fatal_drawn == (blocked and not self.legacy), 'missing or unexpected fatal LCD update'
        assert self.pm() == 0 and self.wire is None and self.draw is None
        if not blocked:
            assert not self.steps
        self.restored()
        assert bytes(self.uc.mem_read(SRAM, STACK_BOTTOM - SRAM)) == self.nonstack[0]
        assert bytes(self.uc.mem_read(STACK_TOP, SRAM + 0x4000 - STACK_TOP)) == self.nonstack[1]
        assert bytes(self.uc.mem_read(MOCK, 0x1000)) == self.mock
        want = self.nor.expected if programs is None else programs
        assert self.nor.programs == want
        assert self.nor.pages == self.nor.initial | page_map(want), 'NOR changed beyond exact expected pages'
        events = [('path', 0), ('open',), ('af', FM), ('settle',), ('path', 1), ('path', 0), ('af', MUTE), ('close',)]
        assert self.audio == events * audio
        assert self.samples == (audio * SAMPLES if samples is None else samples)
        assert self.calls['af_capture_open'] == self.calls['af_capture_close'] == audio
        if self.guard_sp is not None:
            assert self.guard_sp - self.low_sp <= self.stack
        return self


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('image', type=Path)
    parser.add_argument('abi', type=Path)
    parser.add_argument('--case', action='append', default=[], metavar='TEXT',
                        help='run only labels containing any of these strings (repeatable)')
    args = parser.parse_args()
    code = read_app(args.image)
    offsets = struct.unpack('<20H', args.abi.read_bytes())
    blit = BLIT_SERVICES[offsets[3]]
    legacy = blit == 'blit_full'
    settling = b'CS!\0' in code
    fatal = 'RST!' if settling else FATAL_TITLE
    print(f'Thumb writer {len(code)} B, SHA256 {hashlib.sha256(code).hexdigest()} ({blit})', flush=True)
    results = []

    def run(label, *, blocked=False, programs=None, audio=0, samples=None, **kw):
        if args.case and not any(text in label for text in args.case):
            return None
        try:
            m = ArmShort(code, offsets, **kw).execute(blocked=blocked, programs=programs, audio=audio, samples=samples)
        except Exception:
            print(f'FAIL: {label}', flush=True)
            raise
        print(f'PASS: {label} ({len(m.nor.programs)} PPs, {m.samples} ADC samples, '
              f'{STACK_TOP - m.low_sp} B stack depth)', flush=True)
        results.append(m)
        return m

    # One run per relocated slot checks all 512 pages in the blank survey,
    # exact program order/data, erased gaps/tail and neighboring canaries.
    for slot, base in enumerate(SLOTS, 1):
        expected = reservation(base) + clip_programs(base, 0)
        script = confirm(slot) + [step(MENU, True, 2), step(NONE, True, 2),
            step(F, True, len(expected), 1, prior=2, samples=0),
            step(F, True, len(expected), 1), step(NONE, True, len(expected), 1),
            step(EXIT, True, len(expected), 1)]
        m = run(f'S{slot} relocated blank survey and exact recording', slot=slot, expected=expected, script=script, audio=1)
        if m is not None:
            assert list(range(base, base + SLOT_SIZE, BLOCK)) == [a for a in m.nor.reads if base <= a < base + SLOT_SIZE][:512]
            assert m.nor.verified == len(expected) == m.nor.wren_count
            assert m.displays[-1][1] == f'S{slot}'

    base = SLOTS[-1]
    reserved = reservation(base)
    one, two = clip_programs(base, 0), clip_programs(base, 1)
    # Re-arm during unchanged carrier: no duplicate clip. Carrier drops and
    # rises while armed, permitting exactly one next clip with reset codec.
    a, b = len(one), len(one) + len(two)
    script = select(4) + [step(MENU), step(), step(MENU), step(),
        step(F, True, a, 1, prior=0, samples=0), step(F, True, a, 1),
        step(NONE, True, a, 1), step(F, True, a, 1), step(NONE, True, a, 1),
        step(F, True, a, 1), step(NONE, True, a, 1), step(NONE, False, a, 1),
        step(NONE, True, b, 2, prior=a, samples=SAMPLES), step(NONE, True, b, 2),
        step(EXIT, True, b, 2)]
    run('carrier edge latch, pause/re-arm, two independent clips', initial=page_map(reserved),
        expected=one + two, script=script, audio=2)

    # Already committed history is retained, with the final free index at 6.
    prior = reserved + [p for i in range(6) for p in clip_programs(base, i)]
    last = clip_programs(base, 6)
    n = len(last)
    run('append seventh extent, full is inert', initial=page_map(prior), expected=last,
        script=select(4) + [step(MENU), step(), step(MENU), step(),
            step(F, True, n, 1, prior=0, samples=0), step(NONE, False, n, 1),
            step(F, True, n, 1), step(NONE, False, n, 1), step(F, True, n, 1),
            step(EXIT, True, n, 1)], audio=1)

    # No manifest reservation before the second MENU; cancellation and held
    # entry keys are harmless, including with carrier present.
    m = run('cancel before confirmation', script=select(4) + [step(MENU), step(MENU, True),
        step(NONE, True), step(F, True), step(EXIT, True)])
    if m is not None:
        assert not m.nor.frames and not m.nor.wren_count
    # Failure screen must never accept a second attempt, including fresh MENU/F.
    refuse = select(4) + [step(MENU), step(), step(MENU), step(), step(F, True),
        step(NONE), step(MENU, True), step(EXIT)]
    for label, dirty in [('firmware header', base), ('tail reserve', base + SLOT_SIZE - BLOCK)]:
        run(f'refuse dirty blank-slot {label}', initial={dirty: b'\xfe' + ERASED[1:]}, script=refuse)
    run('refuse interrupted intent', initial=page_map(reserved + one[:1]), script=refuse)
    for label, bad_marker in [('selected marker', {MARK_A: marker(8, 4, 0), MARK_B: marker(7, 0, 4)}),
                              ('invalid marker CRC', {MARK_A: canonical_marker()[:20] +
                                  bytes([canonical_marker()[20] ^ 1]) + canonical_marker()[21:]}),
                              ('dirty marker sector', {MARK_B + BLOCK: b'\xfe' + ERASED[1:]}),
                              ('generation mismatch', {MARK_A: marker(4, 0, 1), MARK_B: marker(1, 1, 0)})]:
        run(f'marker veto: {label}', initial=bad_marker, script=refuse)

    # A dirty future extent may be discovered only after an armed capture;
    # no fresh intent may be created beside stale payload.
    existing = page_map(reserved) | {base + 0x2000 + BLOCK: b'\xfe' + ERASED[1:]}
    after_capture = select(4) + [step(MENU), step(), step(MENU), step(),
        step(F, True, 0, 1, samples=0), step(NONE, True, 0, 1), step(F, True, 0, 1),
        step(NONE, False, 0, 1), step(MENU, True, 0, 1), step(EXIT, True, 0, 1)]
    run('dirty candidate extent veto before intent', initial=existing, script=after_capture, audio=1)
    run('frequency changed during capture: no intent', initial=page_map(reserved), script=after_capture,
        changed_freq=True, audio=1)

    over = 9
    fail_adc = select(4) + [step(MENU), step(), step(MENU), step(), step(F, True, 0, 1, samples=0),
        step(NONE, True, 0, 1, samples=over), step(F, True, 0, 1, samples=over),
        step(EXIT, True, 0, 1, samples=over)]
    run('ADC overrun stops owned conversion and restores hardware', initial=page_map(reserved),
        script=fail_adc, overrun_at=over, audio=1, samples=over)

    # Faults at the first clip intent, after a full capture: readback failure
    # returns safely without retry; ambiguous WREN or WIP fail-stops in place.
    attempt = select(4) + [step(MENU), step(), step(MENU), step(),
        step(F, True, len(one), 1, prior=0, samples=0)]
    run('PP readback mismatch: no retry/commit', initial=page_map(reserved), expected=one, programs=one[:1],
        fault='readback', script=attempt + [step(NONE, True, 1, 1), step(F, True, 1, 1), step(EXIT, True, 1, 1)], audio=1)
    for fault, written in [('wren', []), ('busy', one[:1])]:
        outcome = 'fail-stop, no retry' if legacy else f'{fatal} fail-stop, no retry or return'
        m = run(f'ambiguous {fault}: {outcome}', initial=page_map(reserved), expected=one,
            programs=written, fault=fault, script=attempt + [step(EXIT, True, len(written), 1)],
            audio=1, blocked=True)
        if m is not None:
            assert m.nor.wren_count == 1 and m.nor.verified == 0
            assert bool(m.nor.busy) == (fault == 'busy')
            if fault == 'wren':
                assert m.nor.frames[-2:] == [(6, 0), (5, 0)]
            else:
                i = m.nor.frames.index((2, written[0][0]))
                assert m.nor.frames[i + 1:] and all(op == 5 for op, _ in m.nor.frames[i + 1:])
            assert m.calls['get_key'] == len(attempt), 'polled EXIT after losing NOR ownership'
            assert m.displays[-1][0] == ('SAVE' if legacy else fatal)
    dma_outcome = 'fail-stop' if legacy else 'SPI! fail-stop'
    m = run(f'DMA4 active: {dma_outcome} before SPI', regs={DMA + 0x48: 1}, script=refuse, blocked=True)
    if m is not None:
        assert not m.nor.frames and m.calls['get_key'] == len(select(4)) + 3
        assert m.displays[-1][0] == ('SAVE' if legacy else 'SPI!')

    if legacy:
        m = run('reservation clock backstep: SAVE fail-stop before write',
                backstep_at=2, script=refuse, blocked=True)
        if m is not None:
            # Archived SR1 is skipped; idle_status still queries SR2 before
            # evaluating the failed SR1 result.
            assert not m.nor.wren_count and m.displays[-1][0] == 'SAVE'
    else:
        # A committed but empty manifest lets us confirm and complete the
        # survey without creating a reservation or starting capture.
        confirm_key = select(4) + [step(MENU), step(MENU), step(), step(MENU)]
        survey_exit = confirm_key + [step(NONE), step(EXIT)]
        expected_reads = (list(range(MARK_A, MARK_END, BLOCK)) +
                          list(range(base, base + 0x1300, BLOCK)))
        m = run('clock backstep: recover on confirmation and return without write',
                initial=page_map(reserved), backstep_at=2, script=survey_exit)
        if m is not None:
            assert m.backstep_recovered and m.backstep_key_poll == len(confirm_key)
            assert m.nor.reads == expected_reads and m.nor.wren_count == 0
            assert m.displays[-1] == ('IDLE' if settling else 'PAUSE', 'S4')
        delay = 3
        m = run('SPI RXNE latency: full-page reads tolerate three unsuccessful polls per byte',
                initial=page_map(reserved), rxne_delay=delay, script=survey_exit)
        if m is not None:
            assert m.nor.reads == expected_reads and m.nor.wren_count == 0
            assert m.rxne_misses == len(expected_reads) * (4 + BLOCK) * delay
            assert m.displays[-1] == ('IDLE' if settling else 'PAUSE', 'S4')

    if settling:
        m = run('CS settling: delayed input on both edges', initial=page_map(reserved),
                cs_delay=3, script=survey_exit)
        if m is not None:
            assert m.nor.reads == expected_reads and m.nor.wren_count == 0
            assert m.cs_misses == 6 * len(m.nor.frames)
            assert m.displays[-1] == ('IDLE', 'S4')
        for edge, frames in [('assert', []), ('release', [(5, 0)])]:
            m = run(f'CS settling: stuck {edge} stops at 24 polls', cs_stuck=edge,
                    script=refuse, blocked=True)
            if m is not None:
                assert m.nor.frames == frames and not m.nor.wren_count
                assert m.cs_misses == 24 and m.displays[-1][0] == 'CS!'
    elif not legacy:
        m = run('CS settling: archived beta.2 rejects the first delayed edge',
                cs_delay=3, script=refuse, blocked=True)
        if m is not None:
            assert not m.nor.frames and not m.nor.wren_count
            assert m.cs_misses == 1 and m.displays[-1][0] == 'SPI!'

    for bad in ('null', 'abi', 'api', 'size', 'get_key', 'cycles_48mhz', 'af_capture_close', blit):
        m = run(f'ABI gate {bad}', bad=bad)
        if m is not None:
            assert not m.calls and not m.nor.frames
    for i in range(3):
        identity = list(IDENTITY)
        identity[i] = 'unexpected'
        m = run(f'firmware identity gate field {i}', identity=identity)
        if m is not None:
            assert not m.calls and not m.nor.frames
    m = run('low stack gate', stack=MIN_STACK - 1)
    if m is not None:
        assert m.calls == {'sys_stack_free_now': 1} and not m.nor.frames
    assert results, 'no cases selected'
    print(f'{len(results)} exact Thumb cases passed; synthetic NOR/ADC only.')


if __name__ == '__main__':
    main()
