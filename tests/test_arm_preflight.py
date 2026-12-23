#!/usr/bin/env python3
"""Execute the exact packaged T5 Thumb image against a read-only SPI2 model.

This is a fail-closed CPU/bus contract test, not an emulator of the resident
firmware or of NOR timings. The two read paths have independent fault inputs.
"""
import struct
import sys
import zlib
from collections import deque
from dataclasses import dataclass, field
from pathlib import Path

from unicorn import (Uc, UC_ARCH_ARM, UC_MODE_THUMB, UC_MODE_MCLASS,
                     UC_HOOK_BLOCK, UC_HOOK_CODE, UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE,
                     UC_PROT_ALL, UC_PROT_READ, UC_PROT_EXEC, UC_PROT_WRITE)
from unicorn.arm_const import (UC_CPU_ARM_CORTEX_M0, UC_ARM_REG_PC,
    UC_ARM_REG_LR, UC_ARM_REG_SP, UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2,
    UC_ARM_REG_R3, UC_ARM_REG_R4, UC_ARM_REG_R5, UC_ARM_REG_R6, UC_ARM_REG_R7,
    UC_ARM_REG_R8, UC_ARM_REG_R9, UC_ARM_REG_R10, UC_ARM_REG_R11, UC_ARM_REG_R12,
    UC_ARM_REG_PRIMASK)

SRAM, VMA = 0x20000000, 0x20000280
STACK_BOTTOM, STACK_TOP = 0x20002CEC, 0x20003D68  # Fusion v7.0.0 cold-resume entry
MOCK, TABLE, STOP = 0x08000000, 0x08000800, 0x08000100
SERVICES = ('display_clear', 'status_clear', 'print_bold', 'print_tiny',
            'blit_full', 'blit_status', 'get_key', 'delay_ms', 'ticks_ms',
            'backlight_on', 'sys_storage_read', 'cycles_48mhz')
ARGS = (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3)
SAVED = (UC_ARM_REG_R4, UC_ARM_REG_R5, UC_ARM_REG_R6, UC_ARM_REG_R7,
         UC_ARM_REG_R8, UC_ARM_REG_R9, UC_ARM_REG_R10, UC_ARM_REG_R11)
NONE, EXIT, MENU, PTT = 19, 13, 10, 16
MASK32 = 0xffffffff
SPI, GPIO, RCC, DMA = 0x40003800, 0x50000000, 0x40021000, 0x40020000
SR, DR = SPI + 8, SPI + 12
BRR, BSRR, CS = GPIO + 0x28, GPIO + 0x18, 8
ISPR = 0xe000e200
# Pinned inherited register state. DMA channels are enabled but finished.
GUARD_REGS = {RCC + 0x34: 1, RCC + 0x38: 1, RCC + 0x3c: 1 << 14,
              GPIO: 0x6a, GPIO + 4: 0, GPIO + 0x20: 0x998,
              GPIO + 0x10: CS, GPIO + 0x14: CS,
              SPI: 0x347, SPI + 4: 0, SPI + 0x1c: 0, SR: 2,
              DMA + 0x44: 1, DMA + 0x58: 1, DMA + 0x48: 0, DMA + 0x5c: 0,
              DMA: 0, ISPR: 0}
BLOCK, FRAME, SECTOR = 256, 32, 4096
SLOT, SLOT_END = 0x080000, 0x0a0000
MARK_A, MARK_B, MARK_END = 0x100000, 0x101000, 0x102000
RANGES = ((MARK_A, MARK_END), (SLOT, SLOT_END))
ERASED, ZERO = b'\xff' * BLOCK, bytes(BLOCK)
KNOWN20, KNOWN65 = b'\x85\x20\x15', b'\x85\x65\x15'


def in_range(addr, n, lo, hi):
    return lo <= addr and addr + n <= hi


def read_app(path):
    # Verify the package independently; run its payload, never an ELF rebuild.
    data = Path(path).read_bytes()
    magic, hdr, abi, api, size, crc, entry, flags, name, version, vma, caps, assets, acrc = \
        struct.unpack_from('<4sHBBIIHH16s16sIIHH', data)
    assert (magic, hdr, abi, api) == (b'FAP1', 1, 1, 3)
    assert name.rstrip(b'\0') == b'VFO Rec T5' and version.rstrip(b'\0') == b'0.1.1-test.5'
    assert (entry, flags, vma, caps, assets, acrc) == (0, 5, VMA, 8, 0, 0)
    assert 0 < size <= 4096 and len(data) == 64 + size
    assert zlib.crc32(data[64:]) == crc
    return data[64:]


def marker(gen, slot, bank):
    head = struct.pack('<4sIIIBBBB', b'FMP3', gen, 0x1d800, 0x89abcdef,
                       slot, slot ^ 255, bank, bank ^ 255)
    return (head + struct.pack('<I', zlib.crc32(head))).ljust(BLOCK, b'\xff')


@dataclass(frozen=True)
class Frame:
    opcode: int
    rx: bytes
    addr: int = 0
    fault: str = ''
    fatal: bool = False

    @property
    def tx(self):
        addr = self.addr.to_bytes(3, 'big') if self.opcode == 3 else b''
        return bytes([self.opcode]) + addr + b'\xff' * len(self.rx)

    @property
    def response(self):
        return bytes(len(self.tx) - len(self.rx)) + self.rx


@dataclass
class Flash:
    blocks: dict = field(default_factory=dict)
    # Overrides on the compare pass only, independent of raw SPI contents.
    compare_copies: dict = field(default_factory=dict)

    def block(self, addr):
        assert len(self.blocks.get(addr, ERASED)) == BLOCK
        return self.blocks.get(addr, ERASED)

    def storage(self, addr, *, verify=False, compare=False):
        raw = self.block(addr)
        prefill = bytes(x ^ 255 for x in raw[:24]) + bytes(BLOCK - 24) if verify else ZERO
        payload = self.compare_copies.get(addr, raw) if compare else raw
        return ('sys_storage_read', addr, prefill, payload)

    def marker_reads(self, addr, kind):
        # The caller fixes each expected marker classification and exact read
        # count; this helper does not parse or validate the actual marker bytes.
        yield self.storage(addr)
        if kind == 'valid':
            yield self.storage(addr, verify=True)
        if kind in ('valid', 'erased'):
            for p in range(addr + BLOCK, addr + SECTOR, BLOCK):
                yield self.storage(p)
        else:
            assert kind == 'bad'

    def blank_reads(self, last=SLOT_END - BLOCK):
        for p in range(SLOT, last + BLOCK, BLOCK):
            yield self.storage(p)

    def compare_reads(self, *, last=SLOT_END - FRAME, fault=None):
        for lo, hi in RANGES:
            for p in range(lo, hi, BLOCK):
                yield self.storage(p, compare=True)
                raw = self.block(p)
                for off in range(0, BLOCK, FRAME):
                    addr = p + off
                    if addr == last and fault:
                        yield Frame(3, raw[off:off + FRAME], addr, *fault)
                    else:
                        yield Frame(3, raw[off:off + FRAME], addr)
                    if addr == last:
                        return
        raise AssertionError('invalid compare endpoint')


def bold(text, row, end=127):
    return ('print_bold', text, 0, end, row)


def tiny(text, row, status=0):
    return ('print_tiny', text, 2, row, status, 1)


def start(key=NONE):
    yield ('backlight_on',)
    yield ('status_clear',)
    yield tiny('VFO T5 PRE   NO WRITE', 0, 1)
    yield ('blit_status',)
    yield ('get_key', key)
    if key != EXIT:
        yield ('display_clear',)
        yield bold('SPI READ TEST', 0)
        yield bold('NO WRITES', 1)
        yield tiny('If stuck >10s: power off', 28)
        yield tiny('Hold EXIT on power-on', 40)
        yield ('blit_full',)


def info_frames(id=KNOWN20, status=b'\0\0\0'):
    yield Frame(5, status[:1], fatal=bool(status[0] & 3))
    if status[0] & 3:
        return
    yield Frame(0x9f, id)
    if id in (KNOWN20, KNOWN65):
        yield Frame(0x35, status[1:2])
        yield Frame(0x15, status[2:])


def result(id, sr, *rows, guard=None, protection=None):
    yield ('display_clear',)
    yield bold('ID: ' + id.hex(' ').upper(), 0, 0)
    yield bold('SR: ' + sr.hex(' ').upper(), 1, 0)
    if guard is not None:
        yield bold('SPI GUARD', 2)
        yield bold(f'GUARD: {guard:02X}', 3, 0)
        yield bold('NOT CHECKED', 4)
    elif not rows:
        yield bold('UNKNOWN FLASH', 2)
        yield bold('NOT CHECKED', 4)
    else:
        assert len(rows) == 3 and protection is not None
        for i, text in enumerate(rows, 2):
            yield bold(text, i)
        yield tiny('PROTECTION: ' + protection, 41)
    yield tiny('EXIT:Main   NO WRITE', 49)
    yield ('blit_full',)


def finish(keys=(EXIT,), *, timeout=False):
    yield ('ticks_ms',)
    for key in keys:
        yield ('ticks_ms',)
        yield ('get_key', key)
        if key != EXIT:
            yield ('delay_ms', 40)
    if timeout:
        yield ('ticks_ms',)


class ArmPreflight:
    def __init__(self, code, offsets, events=(), *, bad=None, api_level=3, full_size=False,
                 guard=None, masked_guard=None, initial_pm=0, frozen_gap=False,
                 start_cycles=0xfffffff0, start_ms=0xffffff9b, frozen_ms=False,
                 delay_jump=0, blocked=False):
        self.uc = uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS)
        uc.ctl_set_cpu_model(UC_CPU_ARM_CORTEX_M0)
        uc.mem_map(SRAM, 0x4000, UC_PROT_ALL)
        uc.mem_write(VMA, code)
        uc.mem_write(STACK_BOTTOM, b'\xa5' * (STACK_TOP - STACK_BOTTOM))
        uc.mem_map(MOCK, 0x1000, UC_PROT_ALL)
        # Map only the needed peripheral pages, not arbitrary hardware.
        for page in {SPI & ~0xfff, GPIO, RCC & ~0xfff, DMA, ISPR & ~0xfff}:
            uc.mem_map(page, 0x1000, UC_PROT_READ | UC_PROT_WRITE)
        self.code, self.events = code, deque(events)
        self.guard = GUARD_REGS | (guard or {})
        self.masked_guard = masked_guard or {}
        self.guard_seen = set()
        self.initial_pm = initial_pm
        self.cycles, self.ms = start_cycles, start_ms
        self.frozen_gap, self.frozen_ms, self.delay_jump = frozen_gap, frozen_ms, delay_jump
        self.want_blocked = blocked
        self.active = None
        self.fatal = self.returned = self.blocked = False
        self.restoring = False
        self.low_sp = STACK_TOP
        self.last_high = None
        self.tx_i = self.rx_i = self.sr_polls = self.frame_clock_calls = 0
        self.frames = self.storage_reads = self.cycle_calls = self.delays = self.polls = 0
        self.raw_bytes = self.mmio_reads = self.mmio_writes = 0
        self.loop = (None, 0)
        self.recovery_displayed = False
        self.blt_full = 0

        self.stubs = {MOCK + i * 4: name for i, name in enumerate(SERVICES)}
        for addr in (*self.stubs, STOP):
            uc.mem_write(addr, b'\x70\x47')  # bx lr; Python supplies callback body
        assert len(offsets) == len(SERVICES) + 1, 'expected T5 ABI array'
        self.size, *fields = offsets
        assert self.size == 408 and len(set(fields)) == len(fields)
        assert all(4 <= f <= self.size - 4 and f % 4 == 0 for f in fields)
        minimum_size = fields[-1] + 4
        assert minimum_size == max(fields) + 4 and fields[-1] > fields[-2]
        self.api_size = self.size if full_size else minimum_size
        if bad == 'size':
            self.api_size = minimum_size - 1
        elif bad == 'tiny-size':
            self.api_size = 4
        api = bytearray(self.size)
        struct.pack_into('<BBH', api, 0, 2 if bad == 'abi' else 1,
                         2 if bad == 'api' else api_level, self.api_size)
        for addr, off in zip(self.stubs, fields):
            if self.stubs[addr] != bad:
                struct.pack_into('<I', api, off, addr | 1)
        self.api = bytes(api)
        uc.mem_write(TABLE, self.api)
        uc.mem_protect(MOCK, 0x1000, UC_PROT_READ | UC_PROT_EXEC)
        uc.reg_write(UC_ARM_REG_R0, 0 if bad == 'null' else TABLE)
        uc.reg_write(UC_ARM_REG_SP, STACK_TOP)
        uc.reg_write(UC_ARM_REG_LR, STOP | 1)
        uc.reg_write(UC_ARM_REG_PRIMASK, initial_pm)
        self.saved = {reg: 0x12345670 + i for i, reg in enumerate(SAVED)}
        for reg, val in self.saved.items():
            uc.reg_write(reg, val)
        uc.hook_add(UC_HOOK_BLOCK, self.block_hook)
        uc.hook_add(UC_HOOK_CODE, self.callback, begin=MOCK, end=STOP)
        uc.hook_add(UC_HOOK_MEM_READ, self.read_hook)
        uc.hook_add(UC_HOOK_MEM_WRITE, self.write_hook)

    def primask(self):
        return self.uc.reg_read(UC_ARM_REG_PRIMASK)

    def check_restored(self):
        assert self.primask() == self.initial_pm, 'PRIMASK not restored'
        self.restoring = False

    def block_hook(self, uc, addr, n, _data):
        sp = uc.reg_read(UC_ARM_REG_SP)
        self.low_sp = min(sp, self.low_sp)
        assert STACK_BOTTOM <= sp <= STACK_TOP, f'unsafe SP {sp:#x}'
        assert in_range(addr, n, VMA, VMA + len(self.code)) or (addr in self.stubs or addr == STOP), (
            f'unexpected execution {addr:#x}/{n}')
        if self.fatal:
            # A fatal result must never return or call the resident API. Only
            # accept an intentional, repeating NOP/branch loop, not an arbitrary
            # emulator exception or instruction-budget exhaustion.
            self.loop = (addr, self.loop[1] + 1 if self.loop[0] == addr else 1)
            if self.loop[1] == 64:
                instructions = bytes(uc.mem_read(addr, n))
                halfwords = struct.unpack('<' + 'H' * (n // 2), instructions)
                assert halfwords[:-1] and all(h in (0xbf00, 0x46c0) for h in halfwords[:-1])
                assert halfwords[-1] & 0xf800 == 0xe000
                displacement = (halfwords[-1] & 0x7ff) * 2
                if displacement & 0x800:
                    displacement -= 0x1000
                assert addr + n + 2 + displacement == addr, 'not a deliberate NOP loop'
                assert self.want_blocked and self.active is None and not self.events
                self.check_restored()
                self.blocked = True
                uc.emu_stop()

    def consume(self, expected):
        got = self.events.popleft() if self.events else None
        assert got == expected, f'event {expected!r}, expected {got!r}'

    def sr_value(self):
        f = self.active
        self.sr_polls += 1
        if f.fault == 'deadline':
            # First TXE wait hits its deadline; final idle check recovers.
            return 0 if self.sr_polls == 1 else 2
        if f.fault == 'frozen-tx':
            return 0 if self.sr_polls <= 2048 else 2
        if f.fault == 'frozen-busy':
            return 0x80
        if f.fault in ('rx-error', 'rx-error-busy') and self.tx_i:
            if f.fault == 'rx-error-busy' or self.sr_polls == 2:
                return 0x40
            return 2
        # TXE high, RXNE high only once a byte has been written and not read.
        return 2 | int(self.tx_i > self.rx_i)

    def read_hook(self, uc, _access, addr, n, _value, _data):
        if (in_range(addr, n, VMA, VMA + len(self.code)) or
            in_range(addr, n, STACK_BOTTOM, STACK_TOP) or
            in_range(addr, n, TABLE, TABLE + self.api_size)):
            return
        assert not self.fatal, f'MMIO read after fatal result {addr:#x}'
        assert self.recovery_displayed and n == 4, f'unsafe read {addr:#x}/{n}'
        self.mmio_reads += 1
        if self.active is None:
            assert addr in self.guard, f'not a guard register {addr:#x}'
            if self.blt_full == 1 and self.restoring:
                self.check_restored()
            if self.primask() and not self.initial_pm:
                self.guard_seen.add(addr)
                value = self.masked_guard.get(addr, self.guard[addr])
            else:
                value = self.guard[addr]
        else:
            assert self.primask() == 1, 'unmasked SPI access'
            if addr == SR:
                value = self.sr_value()
            else:
                assert addr == DR, f'non-SR/DR in-frame read {addr:#x}'
                assert self.tx_i == self.rx_i + 1 and not self.active.fault, 'invalid DR read'
                value = self.active.response[self.rx_i]
                self.rx_i += 1
                self.raw_bytes += 1
        uc.mem_write(addr, struct.pack('<I', value))

    def write_hook(self, _uc, _access, addr, n, value, _data):
        if in_range(addr, n, STACK_BOTTOM, STACK_TOP):
            return
        assert not self.fatal, f'MMIO/write after fatal result {addr:#x}'
        assert self.recovery_displayed and self.primask() == 1, f'unsafe/unmasked write {addr:#x}/{n}'
        self.mmio_writes += 1
        if (addr, n, value) == (BRR, 4, CS):
            assert self.active is None and not self.restoring, 'CS asserted twice / before PRIMASK restore'
            assert self.guard_seen == set(GUARD_REGS), 'incomplete masked register guard'
            self.guard_seen.clear()
            assert self.events and isinstance(self.events[0], Frame), 'unexpected SPI frame'
            f = self.events.popleft()
            assert f.opcode in (5, 0x9f, 0x35, 0x15, 3)
            assert ((f.opcode == 3 and len(f.rx) == FRAME and any(
                     in_range(f.addr, FRAME, lo, hi) for lo, hi in RANGES)) or
                    (f.opcode == 0x9f and len(f.rx) == 3) or
                    (f.opcode in (5, 0x35, 0x15) and len(f.rx) == 1))
            if self.last_high is not None:
                assert (self.cycles - self.last_high) & MASK32 >= 48, 'missing CS-high gap'
            self.active = f
            self.tx_i = self.rx_i = self.sr_polls = self.frame_clock_calls = 0
            self.frames += 1
        elif (addr, n, value) == (BSRR, 4, CS):
            f = self.active
            assert f is not None, 'CS released without assertion'
            if f.fault == 'deadline':
                assert (self.tx_i, self.rx_i, self.sr_polls) == (0, 0, 2)
            elif f.fault == 'frozen-tx':
                assert (self.tx_i, self.rx_i, self.sr_polls) == (0, 0, 2049)
            elif f.fault == 'frozen-busy':
                assert (self.tx_i, self.rx_i, self.sr_polls) == (0, 0, 4096)
            elif f.fault.startswith('rx-error'):
                assert (self.tx_i, self.rx_i, self.sr_polls) == (1, 0, 3)
            else:
                assert self.tx_i == self.rx_i == len(f.tx), 'truncated frame'
                assert self.sr_polls >= 2 * len(f.tx) + 1, 'missing status/idle checks'
            self.active = None
            self.last_high = self.cycles
            self.restoring = True
            self.fatal = f.fatal
        else:
            assert addr == DR and n == 1 and self.active, f'forbidden write {addr:#x}/{n}={value:#x}'
            f = self.active
            assert self.tx_i == self.rx_i and self.tx_i < len(f.tx), 'invalid DR write'
            assert value == f.tx[self.tx_i], f'wrong SPI wire byte {self.tx_i}: {value:#x}, expected {f.tx[self.tx_i]:#x}'
            if self.tx_i == 0:
                assert value in (5, 0x9f, 0x35, 0x15, 3), f'forbidden opcode {value:#x}'
            assert not f.fault or (f.fault.startswith('rx-error') and self.tx_i == 0), 'transmit after fault'
            self.tx_i += 1

    def c_string(self, addr, sp):
        text = bytearray()
        for p in range(addr, addr + 80):
            assert in_range(p, 1, VMA, VMA + len(self.code)) or in_range(p, 1, sp, STACK_TOP)
            b = self.uc.mem_read(p, 1)[0]
            if not b:
                return text.decode('ascii')
            text.append(b)
        raise AssertionError('unterminated display text')

    def callback(self, uc, addr, _n, _data):
        sp = uc.reg_read(UC_ARM_REG_SP)
        assert not self.fatal, f'API/return after fatal SPI result: {self.stubs.get(addr, "return")}'
        if addr == STOP:
            assert sp == STACK_TOP and self.active is None
            self.check_restored()
            assert all(uc.reg_read(r) == v for r, v in self.saved.items()), 'callee-saved register corrupted'
            assert not self.want_blocked
            self.returned = True
            uc.emu_stop()
            return
        assert addr in self.stubs and sp % 8 == 0, f'bad API execution {addr:#x}, SP={sp:#x}'
        name = self.stubs[addr]
        ret = 0
        if name == 'cycles_48mhz':
            assert self.recovery_displayed and self.blt_full == 1, 'cycle clock outside probe'
            self.cycle_calls += 1
            if self.active:
                assert self.primask() == 1
                self.frame_clock_calls += 1
                if self.active.fault == 'deadline' and self.frame_clock_calls == 1:
                    self.cycles = (self.cycles + 48000) & MASK32
                elif not self.active.fault.startswith('frozen'):
                    self.cycles = (self.cycles + 24) & MASK32
            else:
                if self.restoring:
                    self.check_restored()
                if not self.frozen_gap:
                    self.cycles = (self.cycles + 24) & MASK32
            ret = self.cycles
        else:
            assert self.active is None, f'{name} while CS low'
            self.check_restored()
            event = self.events.popleft() if self.events else None
            assert isinstance(event, tuple) and event[0] == name, f'callback {name}, expected {event!r}'
            r0, r1, r2, r3 = (uc.reg_read(r) for r in ARGS)
            if name == 'sys_storage_read':
                _, physical, prefill, payload = event
                assert (r0, r2) == (physical, BLOCK) and any(in_range(r0, r2, lo, hi) for lo, hi in RANGES)
                assert r1 % 4 == 0 and in_range(r1, r2, sp, STACK_TOP), f'unsafe resident read buffer {r1:#x}'
                assert bytes(uc.mem_read(r1, r2)) == prefill, f'wrong read prefill at {r0:#x}'
                assert len(payload) <= BLOCK
                if payload:
                    uc.mem_write(r1, payload)  # hook bypass: destination checked above
                self.storage_reads += 1
            elif name == 'print_bold':
                text = self.c_string(r0, sp)
                assert (name, text, r1, r2, r3) == event, f'unexpected bold display {text!r}, expected {event!r}'
                assert r1 < 128 and r2 < 128 and r3 < 7 and len(text) * 7 <= 128 - r1
            elif name == 'print_tiny':
                text = self.c_string(r0, sp)
                fill, = struct.unpack('<I', uc.mem_read(sp, 4))
                assert (name, text, r1, r2, r3, fill) == event, f'unexpected tiny display {text!r}'
                assert r1 + len(text) * 4 <= 128 and r2 <= (2 if r3 else 50)
            elif name == 'get_key':
                ret = event[1]
                self.polls += 1
            elif name == 'delay_ms':
                assert event == (name, r0)
                self.delays += 1
                if not self.frozen_ms:
                    self.ms = (self.ms + r0 + self.delay_jump) & MASK32
            elif name == 'ticks_ms':
                ret = self.ms
            else:
                assert event == (name,)
                if name == 'blit_full':
                    self.blt_full += 1
                    if self.blt_full == 1:
                        self.recovery_displayed = True
        uc.reg_write(UC_ARM_REG_R0, ret)
        for reg in ARGS[1:] + (UC_ARM_REG_R12,):
            uc.reg_write(reg, 0xa5a5a5a5)

    def execute(self):
        # Instruction ceiling is a watchdog, never an accepted blocked result.
        self.uc.emu_start(VMA | 1, 0, count=50000000)
        assert self.blocked if self.want_blocked else self.returned, (
            f'no expected termination, PC={self.uc.reg_read(UC_ARM_REG_PC):#x}')
        assert not self.events and self.active is None, f'missing event: {self.events[0] if self.events else None!r}'
        assert bytes(self.uc.mem_read(VMA, len(self.code))) == self.code, 'overlay modified'
        assert bytes(self.uc.mem_read(TABLE, self.size)) == self.api, 'API table modified'
        return self


def main():
    app = Path(sys.argv[1]) if len(sys.argv) > 1 else Path('build-test5/VfoRecorder-test5.app')
    abi = Path(sys.argv[2]) if len(sys.argv) > 2 else app.with_name('abi_offsets.bin')
    code = read_app(app)
    offsets = struct.unpack('<13H', abi.read_bytes())
    results = []

    def run(label, events=(), **kwargs):
        try:
            m = ArmPreflight(code, offsets, events, **kwargs).execute()
        except Exception:
            print(f'test_arm_preflight: {label} failed', file=sys.stderr)
            raise
        results.append(m)
        return m

    for bad in ('null', 'abi', 'api', 'size', 'tiny-size') + SERVICES:
        m = run(f'invalid API {bad}', bad=bad)
        assert m.frames == m.mmio_reads == m.mmio_writes == m.cycle_calls == m.storage_reads == 0
    m = run('immediate EXIT, minimum API', start(EXIT))
    assert m.frames == m.mmio_reads == m.mmio_writes == m.cycle_calls == m.storage_reads == 0

    ff = b'\xff' * 3
    guard_cases = (
        (1, RCC + 0x34, 0), (1, RCC + 0x38, 0), (1, RCC + 0x3c, 0),
        (2, GPIO, 0), (2, GPIO + 4, CS), (2, GPIO + 0x20, 0),
        (2, GPIO + 0x10, 0), (2, GPIO + 0x14, 0),
        (3, SPI, 0x347 ^ 1), (3, SPI + 4, 1), (3, SPI + 0x1c, 0x400),
        (4, SR, 0x82), (4, SR, 3),
        (5, DMA + 0x44, 3), (5, DMA + 0x58, 0x4000),
        (5, DMA + 0x48, 1), (5, DMA + 0x5c, 1), (5, DMA, 0x8000), (5, ISPR, 1 << 11),
    )
    for group, addr, val in guard_cases:
        m = run(f'guard {group} register {addr:#x}', (*start(), *result(ff, ff, guard=group), *finish()),
                guard={addr: val})
        assert m.frames == m.mmio_writes == m.cycle_calls == m.storage_reads == 0
    for label, kwargs in [('masked guard changed', {'masked_guard': {SPI: 0}}),
                          ('entry already masked', {'initial_pm': 1}),
                          ('frozen CS-high gap', {'frozen_gap': True})]:
        m = run(label, (*start(), *result(ff, ff, guard=0), *finish()), **kwargs)
        assert m.frames == m.mmio_writes == m.storage_reads == 0
        assert m.cycle_calls == (2049 if kwargs.get('frozen_gap') else 3)

    for id in (b'\xef\x20\x15', b'\x85\x21\x15', b'\x85\x65\x16', ff):
        m = run(f'unknown JEDEC {id.hex()}', (*start(), *info_frames(id),
                *result(id, b'\0\xff\xff'), *finish()))
        assert m.frames == 2 and m.storage_reads == 0

    for status in (b'\x01\0\0', b'\x02\0\0', b'\x03\0\0'):
        m = run(f'WIP/WEL {status[0]} blocks', (*start(), *info_frames(status=status)), blocked=True)
        assert m.frames == 1 and m.storage_reads == 0
    for fault, fatal in (('deadline', False), ('frozen-tx', False), ('rx-error', False),
                         ('frozen-busy', True), ('rx-error-busy', True)):
        tail = () if fatal else (*result(ff, ff, guard=0), *finish())
        m = run(fault, (*start(), Frame(5, b'\0', fault=fault, fatal=fatal), *tail), blocked=fatal)
        assert m.frames == 1 and m.storage_reads == 0

    # Known IDs, both full marker sectors and the entire physical Slot 3. The
    # second scenario makes the very last slot byte dirty and tests generation
    # wrap, both marker CRCs, independent bank, and protection reporting.
    for id, status, flash, b_kind, mark, blank, protection in (
        (KNOWN20, bytes(3), Flash({MARK_A: marker(0, 0, 4)}),
         'erased', 'MARK: SLOT M', 'S3: BLANK', 'CLEAR'),
        (KNOWN65, b'\x1c\x40\x04', Flash({MARK_A: marker(MASK32, 1, 2),
         MARK_B: marker(0, 4, 0), SLOT_END - BLOCK: ERASED[:-1] + b'\x7f'}),
         'valid', 'MARK: SLOT 4', 'S3: NONBLANK', 'CHECK'),
    ):
        m = run(f'full match {id.hex()}', (*start(), *info_frames(id, status),
                *flash.marker_reads(MARK_A, 'valid'), *flash.marker_reads(MARK_B, b_kind),
                *flash.blank_reads(), *flash.compare_reads(),
                *result(id, status, mark, blank, 'READ: MATCH', protection=protection),
                *finish((MENU, PTT, EXIT))), full_size=(id == KNOWN65))
        assert m.frames == 4 + (MARK_END - MARK_A + SLOT_END - SLOT) // FRAME
        assert m.storage_reads == 33 + (b_kind == 'valid') + 512 + 544
        assert m.raw_bytes == 10 + 36 * (m.frames - 4)
        print(f'test_arm_preflight: full match {id.hex()}, {m.frames} frames', flush=True)

    # Marker history is absent, slot is dirty; neither is treated as permission.
    # Compare still runs. Inject a direct-vs-resident mismatch in the last byte
    # of a marker frame, and a short resident read at the end of a slot block.
    for last, corrupt_addr, payload in ((MARK_A, MARK_A, ERASED[:31] + b'\x00' + ERASED[32:]),
                                       (SLOT + BLOCK - FRAME, SLOT, b'\x00' + ERASED[1:-1])):
        flash = Flash({SLOT: b'\x00' + ERASED[1:]}, {corrupt_addr: payload})
        m = run(f'mismatch at {last:#x}', (*start(), *info_frames(),
                *flash.marker_reads(MARK_A, 'erased'), *flash.blank_reads(SLOT),
                *flash.compare_reads(last=last), *result(KNOWN20, bytes(3),
                'MARK: BLOCKED', 'S3: NONBLANK', 'READ: FAIL', protection='CLEAR'), *finish()))
        assert m.frames == 4 + (1 if last == MARK_A else (MARK_END - MARK_A) // FRAME + BLOCK // FRAME)

    # Fault during compare after the resident buffer has been checked: no
    # additional flash/display/key service is allowed on a blocked path.
    flash = Flash({SLOT: b'\0' + ERASED[1:]})
    for fault, fatal in (('deadline', False), ('frozen-busy', True)):
        tail = () if fatal else (*result(KNOWN20, bytes(3), 'MARK: BLOCKED', 'S3: NONBLANK',
                                         'READ: FAIL', protection='CLEAR'), *finish())
        run(f'compare {fault}', (*start(), *info_frames(), *flash.marker_reads(MARK_A, 'erased'),
            *flash.blank_reads(SLOT), *flash.compare_reads(last=MARK_A, fault=(fault, fatal)), *tail), blocked=fatal)

    # The exit timeout and finite poll cap are independent of the SPI clock.
    ui = (*start(), *result(ff, ff, guard=1))
    m = run('elapsed timeout across wrap', (*ui, *finish((NONE, NONE), timeout=True)),
            guard={RCC + 0x34: 0}, delay_jump=29960)
    assert (m.polls, m.delays) == (3, 2)
    m = run('frozen ticks poll cap', (*ui, *finish((NONE,) * 1500)),
            guard={RCC + 0x34: 0}, frozen_ms=True)
    assert (m.polls, m.delays) == (1501, 1500)

    print(f'test_arm_preflight T5: {len(results)} cases, {sum(m.frames for m in results)} SPI frames, '
          f'{sum(m.storage_reads for m in results)} resident 256-byte reads, '
          f'{sum(m.blocked for m in results)} deliberate blocks, no forbidden opcodes/MMIO/non-stack writes, '
          f'max app stack {max(STACK_TOP - m.low_sp for m in results)} B')


if __name__ == '__main__':
    main()
