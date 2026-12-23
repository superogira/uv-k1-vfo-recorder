#!/usr/bin/env python3
"""Execute the exact packaged T5A Thumb image with a mock-only NOR and AF source.

SysInf and the radio's physical slot identity are out-of-band prerequisites.
This checks the binary's CPU/API/wire contract, not real NOR or ISR timing.
No real flash device, driver or programmer is involved in this test.
"""
import struct
import sys
import zlib
from collections import Counter, deque
from dataclasses import dataclass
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
    'blit_full', 'blit_status', 'get_key', 'delay_ms', 'ticks_ms', 'backlight_on',
    'sys_storage_read', 'cycles_48mhz', 'sys_stack_free_now', 'rx_freq', 'beam_get',
    'audio_path', 'set_af', 'af_capture_open', 'af_capture_sample', 'af_capture_close')
ARGS = (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3)
SAVED = (UC_ARM_REG_R4, UC_ARM_REG_R5, UC_ARM_REG_R6, UC_ARM_REG_R7,
         UC_ARM_REG_R8, UC_ARM_REG_R9, UC_ARM_REG_R10, UC_ARM_REG_R11)
NONE, MENU, EXIT, F, PTT = 19, 10, 13, 15, 16
MUTE, FM = 0, 1
MIN_STACK, SAMPLES, PERIOD = 3456, 4096, 6000
MASK32 = 0xffffffff
SPI, GPIO, RCC, DMA = 0x40003800, 0x50000000, 0x40021000, 0x40020000
SR, DR = SPI + 8, SPI + 12
BRR, BSRR, CS = GPIO + 0x28, GPIO + 0x18, 8
ISPR = 0xe000e200
GUARD_REGS = {RCC + 0x34: 1, RCC + 0x38: 1, RCC + 0x3c: 1 << 14,
              GPIO: 0xa5a5a16a, GPIO + 4: 0, GPIO + 0x20: 0x998,
              GPIO + 0x10: CS, GPIO + 0x14: CS,
              SPI: 0x347, SPI + 4: 0, SPI + 0x1c: 0, SR: 2,
              DMA + 0x44: 1, DMA + 0x58: 1, DMA + 0x48: 0, DMA + 0x5c: 0,
              DMA: 0, ISPR: 0}
DACEN, PA4_MASK = 1 << 29, 3 << 8
APBENR1, APBENR2 = RCC + 0x3c, RCC + 0x40
DAC_CR, DAC_DHR = 0x40007400, 0x40007408
ADC_CR2, TIM6_CR1 = 0x40012408, 0x40001000
CAPTURE_REGS = {RCC + 0x34, RCC + 0x38, APBENR1, APBENR2, GPIO, DAC_CR, DAC_DHR,
                ADC_CR2, DMA + 8, DMA + 0x30, TIM6_CR1}
BASELINE = GUARD_REGS | {APBENR2: 1 << 9, ADC_CR2: 0x000e0001,
    DMA + 8: 0, DMA + 0x30: 0, TIM6_CR1: 1, DAC_CR: 0, DAC_DHR: 837}
BLOCK, SECTOR = 256, 4096
SLOT, SLOT_END = 0x080000, 0x0a0000
MARK_A, MARK_B, MARK_END = 0x100000, 0x101000, 0x102000
RANGES = ((MARK_A, MARK_END), (SLOT, SLOT_END))
META, PAYLOAD, COMMIT = 0x081000, 0x081100, 0x081900
ERASED, ZERO = b'\xff' * BLOCK, bytes(BLOCK)
JEDEC, FREQ = b'\x85\x20\x15', 14552500


def in_range(addr, n, lo, hi):
    return lo <= addr and addr + n <= hi


def read_app(path):
    data = Path(path).read_bytes()
    magic, hdr, abi, api, size, crc, entry, flags, name, version, vma, caps, assets, acrc = \
        struct.unpack_from('<4sHBBIIHH16s16sIIHH', data)
    assert (magic, hdr, abi, api) == (b'FAP1', 1, 1, 3)
    assert name.rstrip(b'\0') == b'VFO Rec T5A' and version.rstrip(b'\0') == b'0.1.1-test.5a'
    assert (entry, flags, vma, caps, assets, acrc) == (0, 5, VMA, 0x18, 0, 0)
    assert 0 < size <= 4096 and len(data) == 64 + size
    assert zlib.crc32(data[64:]) == crc
    return data[64:]


def canonical_marker():
    head = struct.pack('<4sIIIBBBB', b'FMP3', 0, 0x1d800, 0x89abcdef, 0, 255, 3, 252)
    return (head + struct.pack('<I', zlib.crc32(head))).ljust(BLOCK, b'\xff')


def adc_value(i):
    # Irregular waveform, with extrema in the last encoded byte.
    if i == SAMPLES - 2:
        return 79
    if i == SAMPLES - 1:
        return 3941
    return 128 + (i * 149 + (i >> 3) * 53) % 3800


def reference_payload():
    """Independent IMA ADPCM oracle, including low-first nibble packing."""
    steps = (7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,50,55,60,66,
        73,80,88,97,107,118,130,143,157,173,190,209,230,253,279,307,337,371,408,
        449,494,544,598,658,724,796,876,963,1060,1166,1282,1411,1552,1707,1878,
        2066,2272,2499,2749,3024,3327,3660,4026,4428,4871,5358,5894,6484,7132,
        7845,8630,9493,10442,11487,12635,13899,15289,16818,18500,20350,22385,
        24623,27086,29794,32767)
    pred = index = 0
    codes = []
    for i in range(SAMPLES):
        error = (adc_value(i) - 2048) * 16 - pred
        step = steps[index]
        left = abs(error)
        magnitude = 0
        for bit, weight in ((4, step), (2, step // 2), (1, step // 4)):
            if left >= weight:
                magnitude += bit
                left -= weight
        delta = step // 8 + sum(weight for bit, weight in
            ((4, step), (2, step // 2), (1, step // 4)) if magnitude & bit)
        pred = max(-32768, min(32767, pred + (-delta if error < 0 else delta)))
        index = max(0, min(88, index + (-1, -1, -1, -1, 2, 4, 6, 8)[magnitude]))
        codes.append(magnitude | (8 if error < 0 else 0))
    return bytes(a | b << 4 for a, b in zip(codes[::2], codes[1::2]))


CLIP = reference_payload()
PP = max(map(adc_value, range(SAMPLES))) - min(map(adc_value, range(SAMPLES)))
META_HEAD = struct.pack('<4s8I', b'VR51', 1, 4096, 8000, 2048, FREQ, PP, 0,
                        zlib.crc32(CLIP))
METADATA = (META_HEAD + struct.pack('<I', zlib.crc32(META_HEAD))).ljust(64, b'\xff')
PROGRAMS = tuple((PAYLOAD + off, CLIP[off:off + BLOCK]) for off in range(0, 2048, BLOCK)) + (
    (META, METADATA), (COMMIT, b'\xa5'))


@dataclass(frozen=True)
class Frame:
    opcode: int
    rx: bytes = b''
    addr: int = 0
    data: bytes = b''

    @property
    def tx(self):
        address = self.addr.to_bytes(3, 'big') if self.opcode in (2, 3) else b''
        return bytes([self.opcode]) + address + self.data + b'\xff' * len(self.rx)


class Flash:
    """Only Python bytes; a PP consumes WEL, goes busy and clears bits."""
    def __init__(self, case):
        self.case = case
        self.initial = {MARK_A: canonical_marker()}
        self.blocks = self.initial.copy()
        self.wel = False
        self.busy = 0
        self.programs = []

    def page(self, addr):
        return self.blocks.get(addr, ERASED)

    def reply(self, f):
        op = f.opcode
        assert not self.busy or op == 5, 'command while NOR WIP'
        if op == 5:
            return bytes([(2 if self.wel else 0) | bool(self.busy)])
        if op == 0x9f:
            return JEDEC
        if op in (0x35, 0x15):
            return b'\0'
        if op == 3:
            assert not self.wel and any(in_range(f.addr, len(f.rx), lo, hi) for lo, hi in RANGES)
            start, off = f.addr & ~255, f.addr & 255
            assert off + len(f.rx) <= BLOCK
            result = self.page(start)[off:off + len(f.rx)]
            if self.case == 'mismatch' and f.addr == MARK_A:
                # Independent SPI corruption, not resident marker bytes.
                result = bytes([result[0] ^ 1]) + result[1:]
            return result
        if op == 6:
            assert not self.wel
        elif op == 2:
            assert self.wel and len(self.programs) < len(PROGRAMS)
            assert (f.addr, f.data) == PROGRAMS[len(self.programs)]
            assert f.addr % BLOCK == 0 and self.page(f.addr) == ERASED
        elif op == 4:
            assert self.wel and not self.busy, 'WRDI must be idle cleanup only'
        else:
            raise AssertionError(f'forbidden opcode {op:#x}')
        return b''

    def finish(self, f):
        if f.opcode == 5 and self.busy:
            self.busy -= 1
            if not self.busy and self.case == 'cleanup':
                self.wel = True  # abnormal: WEL remains set after PP
        elif f.opcode == 6:
            self.wel = True
        elif f.opcode == 4:
            self.wel = False
        elif f.opcode == 2:
            old = self.page(f.addr)
            self.blocks[f.addr] = bytes(a & b for a, b in zip(old, f.data)) + old[len(f.data):]
            self.programs.append((f.addr, f.data))
            self.wel = False
            self.busy = 2  # two WIP responses, then idle on next RDSR


def bold(text, row):
    return ('print_bold', text, 0, 127, row)


def tiny(text, row, status=0):
    return ('print_tiny', text, 2, row, status, 1)


def draw(state):
    yield ('display_clear',)
    if state == 'CHECKING SLOT 3':
        yield bold(state, 0)
        yield tiny('Do not switch off', 15)
        yield tiny('If stuck >10s: power off', 31)
        yield tiny('Hold EXIT on power-on', 44)
    else:
        yield bold(state, 1)
        yield tiny('EXIT:Main / No erase', 49)
    yield ('blit_full', state)


def capture_events():
    yield ('write', APBENR1, BASELINE[APBENR1] | DACEN)
    yield ('audio_path', 0)
    yield ('af_capture_open',)
    yield ('set_af', FM)
    yield ('delay_ms', 50)
    for i in range(SAMPLES):
        yield ('af_capture_sample', adc_value(i))
    yield ('set_af', MUTE)
    yield ('af_capture_close',)
    yield ('write', DAC_CR, 0)
    yield ('write', DAC_DHR, BASELINE[DAC_DHR])
    yield ('write', GPIO, BASELINE[GPIO])
    yield ('write', APBENR1, BASELINE[APBENR1])


def info():
    yield Frame(5, b'\0')
    yield Frame(0x9f, JEDEC)
    yield Frame(0x35, b'\0')
    yield Frame(0x15, b'\0')


def idle():
    yield Frame(5, b'\0')
    yield Frame(0x35, b'\0')


def save_events(case):
    yield from draw('CHECKING SLOT 3')
    yield from info()
    # One canonical A.gen0/slot0 marker and a fully erased B sector.
    yield ('sys_storage_read', MARK_A, ZERO)
    yield ('sys_storage_read', MARK_A, bytes(x ^ 255 for x in canonical_marker()[:24]) + bytes(232))
    for addr in range(MARK_A + BLOCK, MARK_END, BLOCK):
        yield ('sys_storage_read', addr, ZERO)
    # Exact resident/raw interleaved comparison of both complete markers and
    # all 128 KiB of Slot 3, including the firmware header and final page.
    for lo, hi in RANGES:
        for addr in range(lo, hi, BLOCK):
            yield ('sys_storage_read', addr, ZERO)
            raw = canonical_marker() if addr == MARK_A else ERASED
            if case == 'mismatch':
                assert addr == MARK_A
                yield Frame(3, bytes([raw[0] ^ 1]) + raw[1:], addr)
                yield from draw('SLOT 3 BLOCKED')
                return
            yield Frame(3, raw, addr)
    yield from info()
    for addr, data in PROGRAMS:
        yield from idle()
        yield Frame(3, ERASED, addr)  # recheck the exact destination page before WREN
        yield Frame(6)
        yield Frame(5, b'\x02')      # WEL observed before PP
        yield Frame(2, addr=addr, data=data)
        yield Frame(5, b'\x01')
        yield Frame(5, b'\x01')
        if case == 'cleanup':
            yield Frame(5, b'\x02')  # idle but WEL unexpectedly retained
            yield Frame(0x35, b'\0')
            yield Frame(4)
            yield from idle()
            yield from draw('SAVE FAILED')
            return                  # never retry or reach metadata/commit
        yield from idle()
        yield Frame(3, data, addr)   # immediate readback
        if len(data) < BLOCK:
            yield Frame(3, b'\xff' * (BLOCK - len(data)), addr + len(data))
    yield from draw('SAVE OK')


def script(case):
    yield ('backlight_on',)
    yield ('status_clear',)
    yield tiny('VFO T5A  SLOT 3', 0, 1)
    yield ('blit_status',)
    yield ('sys_stack_free_now',)
    yield ('beam_get',)
    yield ('rx_freq',)
    yield ('get_key', F)            # F held on entry must not record
    yield from draw('F: RECORD FM')
    yield ('ticks_ms',)
    # MENU before capture and MENU without release are inert. After the one
    # attempted save, later F and fresh MENU must not record or write again.
    keys = (F, NONE, MENU, NONE, F, F, MENU, MENU, NONE, MENU, MENU,
            NONE, F, NONE, MENU, PTT, EXIT)
    for i, key in enumerate(keys):
        yield ('ticks_ms',)
        yield ('get_key', key)
        if i == 4:
            yield from draw('RECORDING...')
            yield from capture_events()
            yield from draw('MENU: SAVE TO S3')
        if i == 9:
            yield from save_events(case)
        if key != EXIT:
            yield ('delay_ms', 40)


class ArmT5A:
    def __init__(self, code, offsets, case):
        self.uc = uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS)
        uc.ctl_set_cpu_model(UC_CPU_ARM_CORTEX_M0)
        self.code, self.case, self.flash = code, case, Flash(case)
        self.events = deque(script(case))
        self.regs = BASELINE.copy()
        self.calls, self.frames = Counter(), Counter()
        self.phase = None
        self.speaker, self.af = True, FM
        self.snapshot = None
        self.settled = False
        self.anchor = None
        self.samples = self.mmio_reads = self.mmio_writes = 0
        self.active = None
        self.after_frame = False
        self.guard_seen = set()
        self.last_high = self.selected_at = None
        self.max_cs = self.cs_halfwords = self.max_cs_halfwords = 0
        self.clock, self.ms, self.seen = MASK32 - 50 * 48000 - 4 * 40 * 48000 - 2500, 0xffffff9b, 0
        self.low_sp, self.guard_sp = STACK_TOP, None
        self.returned = False
        self.scratch = None
        self.storage_reads = 0
        self.drawn = None
        self.tx_i = self.rx_i = 0
        self.last_sr = None

        uc.mem_map(SRAM, 0x4000, UC_PROT_ALL)
        uc.mem_write(SRAM, b'\xa5' * 0x4000)
        uc.mem_write(VMA, code)
        self.nonstack = (bytes(uc.mem_read(SRAM, STACK_BOTTOM - SRAM)),
                         bytes(uc.mem_read(STACK_TOP, SRAM + 0x4000 - STACK_TOP)))
        uc.mem_map(MOCK, 0x1000, UC_PROT_ALL)
        self.stubs = {MOCK + i * 4: name for i, name in enumerate(SERVICES)}
        for addr in (*self.stubs, STOP):
            uc.mem_write(addr, b'\x70\x47')  # bx lr
        assert len(offsets) == len(SERVICES) + 3, 'expected T5A ABI offsets'
        self.size, *fields, self.ch_size, self.mod_off = offsets
        assert (self.size, self.ch_size, self.mod_off) == (408, 44, 12)
        assert len(set(fields)) == len(fields) and all(4 <= f <= self.size - 4 and f % 4 == 0 for f in fields)
        self.api_size = fields[SERVICES.index('cycles_48mhz')] + 4
        assert self.api_size == max(fields) + 4
        api = bytearray(self.size)
        struct.pack_into('<BBH', api, 0, 1, 3, self.api_size)
        for addr, field in zip(self.stubs, fields):
            struct.pack_into('<I', api, field, addr | 1)
        self.api = bytes(api)
        uc.mem_write(TABLE, self.api)
        uc.mem_protect(MOCK, 0x1000, UC_PROT_READ | UC_PROT_EXEC)
        for page in {addr & ~0xfff for addr in self.regs}:
            uc.mem_map(page, 0x1000, UC_PROT_READ | UC_PROT_WRITE)
        uc.reg_write(UC_ARM_REG_R0, TABLE)
        uc.reg_write(UC_ARM_REG_SP, STACK_TOP)
        uc.reg_write(UC_ARM_REG_LR, STOP | 1)
        uc.reg_write(UC_ARM_REG_PRIMASK, 0)
        self.saved = {reg: 0x12345670 + i for i, reg in enumerate(SAVED)}
        for reg, value in self.saved.items():
            uc.reg_write(reg, value)
        uc.hook_add(UC_HOOK_BLOCK, self.block_hook)
        uc.hook_add(UC_HOOK_CODE, self.callback, begin=MOCK, end=STOP)
        uc.hook_add(UC_HOOK_MEM_READ, self.read_hook)
        uc.hook_add(UC_HOOK_MEM_WRITE, self.write_hook)

    def sp(self):
        return self.uc.reg_read(UC_ARM_REG_SP)

    def pm(self):
        return self.uc.reg_read(UC_ARM_REG_PRIMASK)

    def floor(self):
        return STACK_TOP - 512 if self.guard_sp is None else max(STACK_BOTTOM, self.guard_sp - MIN_STACK)

    def block_hook(self, _uc, addr, n, _data):
        sp = self.sp()
        self.low_sp = min(self.low_sp, sp)
        assert self.floor() <= sp <= STACK_TOP, f'unsafe SP {sp:#x}'
        assert in_range(addr, n, VMA, VMA + len(self.code)) or addr in self.stubs or addr == STOP, (
            f'unexpected execution {addr:#x}/{n}')
        if self.phase != 'CHECKING SLOT 3':
            assert self.pm() == 0, 'interrupts masked outside flash action'
        if self.active is not None:
            assert self.pm() == 1, 'interrupts unmasked while CS low'
            # Count translated Thumb halfwords as a separate path-length metric.
            # The first/last basic block may straddle CS edges, so this is only
            # an estimate, not a measured instruction count or wall-clock time.
            self.cs_halfwords += n // 2

    def consume(self, want):
        got = self.events.popleft() if self.events else None
        assert got == want, f'event {want!r}, expected {got!r}'

    def check_restored(self):
        assert self.pm() == 0, 'PRIMASK not restored'
        self.after_frame = False

    def capture_restored(self):
        assert self.regs == BASELINE and self.snapshot is None, 'capture MMIO not restored'
        if self.samples:
            assert not self.speaker and self.af == MUTE
        else:
            assert self.speaker and self.af == FM

    def capture_mmio(self, addr, n):
        assert self.phase == 'RECORDING...' and self.guard_sp is not None
        assert n == 4 and addr in CAPTURE_REGS and self.pm() == 0 and self.snapshot is None
        if addr in (DAC_CR, DAC_DHR):
            assert self.regs[APBENR1] & DACEN
        if addr == TIM6_CR1:
            assert self.regs[APBENR1] & 16
        if addr in (DMA + 8, DMA + 0x30):
            assert self.regs[RCC + 0x38] & 1

    def read_hook(self, uc, _access, addr, n, _value, _data):
        if (in_range(addr, n, VMA, VMA + len(self.code)) or
            in_range(addr, n, self.floor(), STACK_TOP) or
            in_range(addr, n, TABLE, TABLE + self.api_size)):
            return
        self.mmio_reads += 1
        if self.phase == 'RECORDING...':
            self.capture_mmio(addr, n)
            value = self.regs[addr]
        else:
            assert self.phase == 'CHECKING SLOT 3' and n == 4, f'unsafe read {addr:#x}/{n}'
            if self.active is None:
                assert addr in GUARD_REGS, f'not a guard register {addr:#x}'
                if self.after_frame:
                    self.check_restored()
                if self.pm():
                    self.guard_seen.add(addr)
                value = self.regs[addr]
            else:
                assert self.pm() == 1, 'unmasked SPI access'
                if addr == SR:
                    value = self.last_sr = 2 | int(self.tx_i > self.rx_i)
                else:
                    assert addr == DR and self.last_sr is not None and self.last_sr & 1
                    assert self.tx_i == self.rx_i + 1, 'invalid DR read'
                    value = 0xfeed0000 | self.response[self.rx_i]
                    self.rx_i += 1
                    self.last_sr = None
        uc.mem_write(addr, struct.pack('<I', value))

    def write_hook(self, _uc, _access, addr, n, value, _data):
        # PUSH can fire a write hook before SP writeback.
        if in_range(addr, n, self.floor(), STACK_TOP):
            self.low_sp = min(self.low_sp, addr)
            return
        self.mmio_writes += 1
        if self.phase == 'RECORDING...':
            self.capture_mmio(addr, n)
            self.consume(('write', addr, value))
            self.regs[addr] = value
            return
        assert self.phase == 'CHECKING SLOT 3' and self.pm() == 1, f'unsafe/unmasked write {addr:#x}/{n}'
        if (addr, n, value) == (BRR, 4, CS):
            assert self.active is None and not self.after_frame
            assert self.guard_seen == set(GUARD_REGS), 'incomplete masked register guard'
            self.guard_seen.clear()
            assert self.events and isinstance(self.events[0], Frame), 'unexpected SPI frame'
            f = self.active = self.events.popleft()
            if self.last_high is not None:
                assert self.clock - self.last_high >= 48, 'missing CS-high gap'
            self.selected_at = self.clock
            self.cs_halfwords = 0
            # The expected MOSI bytes and observed MISO bytes are independent.
            # Header/dummy response bytes are arbitrary, unused values.
            raw = self.flash.reply(f)
            assert raw == f.rx, f'wrong NOR state for {f!r}'
            self.wire = f.tx
            self.response = b'\xab' * (len(self.wire) - len(raw)) + raw
            self.tx_i = self.rx_i = 0
            self.last_sr = None
        elif (addr, n, value) == (BSRR, 4, CS):
            f = self.active
            assert f is not None and self.tx_i == self.rx_i == len(self.wire), 'truncated SPI frame'
            assert self.last_sr == 2, 'missing final SR idle check'
            elapsed = self.clock - self.selected_at
            assert elapsed < 48000, f'modeled CS-low time {elapsed} cycles'
            self.max_cs = max(self.max_cs, elapsed)
            self.max_cs_halfwords = max(self.max_cs_halfwords, self.cs_halfwords)
            self.flash.finish(f)
            self.frames[f.opcode] += 1
            self.active = None
            self.last_high = self.clock
            self.after_frame = True
        else:
            assert addr == DR and n == 1 and self.active is not None, f'forbidden MMIO write {addr:#x}/{n}'
            assert self.last_sr is not None and self.last_sr & 2 and self.tx_i == self.rx_i < len(self.wire)
            assert value == self.wire[self.tx_i], (
                f'wrong MOSI byte {self.tx_i}: {value:#x}, expected {self.wire[self.tx_i]:#x}')
            self.tx_i += 1
            self.last_sr = None
            self.clock += 16  # 8 wire clocks at APB/2; still not a real cycle-accurate model

    def c_string(self, addr):
        out = bytearray()
        for p in range(addr, addr + 80):
            assert in_range(p, 1, VMA, VMA + len(self.code)) or in_range(p, 1, self.sp(), STACK_TOP)
            ch = self.uc.mem_read(p, 1)[0]
            if not ch:
                return out.decode('ascii')
            out.append(ch)
        raise AssertionError('unterminated display string')

    def stack_write(self, addr, data):
        assert addr % 4 == 0 and in_range(addr, len(data), self.sp(), STACK_TOP)
        self.uc.mem_write(addr, bytes(data))  # hook bypass, after explicit validation

    def callback(self, uc, addr, _n, _data):
        sp = self.sp()
        if addr == STOP:
            assert sp == STACK_TOP and self.active is None and not self.events
            assert all(uc.reg_read(reg) == v for reg, v in self.saved.items()), 'corrupted callee-saved register'
            self.check_restored()
            self.capture_restored()
            self.returned = True
            uc.emu_stop()
            return
        assert addr in self.stubs and sp % 8 == 0, f'bad API call {addr:#x}/SP={sp:#x}'
        name = self.stubs[addr]
        self.calls[name] += 1
        ret = 0
        if name == 'cycles_48mhz':
            if self.phase == 'RECORDING...':
                assert self.snapshot is not None and self.settled and self.pm() == 0
                self.seen = self.clock
                if self.anchor is None:
                    self.anchor = self.seen
                self.clock += 500
            else:
                assert self.phase == 'CHECKING SLOT 3' and self.samples == SAMPLES
                if self.active is not None:
                    assert self.pm() == 1
                elif self.after_frame:
                    self.check_restored()
                elif self.pm():
                    # Start timestamp follows the masked guard, before CS assert.
                    assert self.guard_seen == set(GUARD_REGS)
                self.seen = self.clock
                self.clock += 24
            ret = self.seen & MASK32
        else:
            assert self.active is None and not self.flash.busy and not self.flash.wel, f'{name} while NOR not idle'
            self.check_restored()
            event = self.events[0] if self.events else None
            assert isinstance(event, tuple) and event[0] == name, f'callback {name}, expected {event!r}'
            r0, r1, r2, r3 = (uc.reg_read(r) for r in ARGS)
            if name == 'print_bold':
                text = self.c_string(r0)
                assert self.drawn == '' and r1 < 128 and r2 < 128 and r3 < 7 and len(text) * 7 <= 128 - r1
                self.drawn = text
                self.consume((name, text, r1, r2, r3))
            elif name == 'print_tiny':
                text = self.c_string(r0)
                fill, = struct.unpack('<I', uc.mem_read(sp, 4))
                assert r1 + len(text) * 4 <= 128 and r2 <= (2 if r3 else 50)
                self.consume((name, text, r1, r2, r3, fill))
            elif name == 'display_clear':
                self.capture_restored()
                assert self.drawn is None
                self.drawn = ''
                self.consume((name,))
            elif name == 'blit_full':
                self.consume((name, self.drawn))
                self.phase, self.drawn = self.drawn, None
            elif name == 'sys_stack_free_now':
                assert self.guard_sp is None
                self.guard_sp = sp
                ret = MIN_STACK
                self.consume((name,))
            elif name == 'beam_get':
                ch = bytearray(self.ch_size)
                struct.pack_into('<I', ch, 0, FREQ + 1)  # use rx_freq, not the channel copy
                ch[self.mod_off] = 0
                self.stack_write(r0, ch)
                self.consume((name,))
            elif name == 'rx_freq':
                ret = FREQ
                self.consume((name,))
            elif name == 'get_key':
                self.capture_restored()
                _, ret = event
                self.consume((name, ret))
            elif name == 'ticks_ms':
                ret = self.ms
                self.consume((name,))
            elif name == 'delay_ms':
                self.consume((name, r0))
                self.clock += r0 * 48000
                self.ms = (self.ms + r0) & MASK32
                if self.snapshot is not None:
                    assert r0 == 50 and self.af == FM
                    self.settled = True
            elif name == 'audio_path':
                self.consume((name, r0))
                assert self.speaker and r0 == 0 and self.phase == 'RECORDING...'
                self.speaker = False
            elif name == 'af_capture_open':
                self.consume((name,))
                assert self.snapshot is None and not self.speaker and self.regs[APBENR1] & DACEN
                assert self.regs[DAC_CR] == 0 and self.regs[ADC_CR2] & 0x000e0903 == 0x000e0001
                self.snapshot = self.regs.copy()
                self.regs[GPIO] |= PA4_MASK
                self.regs[DAC_CR], self.regs[DAC_DHR] = 3, 2048
            elif name == 'set_af':
                self.consume((name, r0))
                assert self.snapshot is not None and not self.speaker
                self.af = r0
            elif name == 'af_capture_sample':
                assert self.snapshot is not None and self.settled and not self.speaker and self.af == FM
                assert self.regs[DAC_CR] == 3 and self.regs[DAC_DHR] == 2048
                assert self.samples < SAMPLES and self.seen - self.anchor == (self.samples + 1) * PERIOD
                ret = adc_value(self.samples)
                self.samples += 1
                self.consume((name, ret))
            elif name == 'af_capture_close':
                self.consume((name,))
                assert self.samples == SAMPLES and self.snapshot is not None and not self.speaker and self.af == MUTE
                self.regs = self.snapshot
                self.snapshot = None
            elif name == 'sys_storage_read':
                self.capture_restored()
                assert self.phase == 'CHECKING SLOT 3' and self.samples == SAMPLES
                _, physical, prefill = event
                assert (r0, r2) == (physical, BLOCK) and any(in_range(r0, r2, lo, hi) for lo, hi in RANGES)
                assert bytes(uc.mem_read(r1, r2)) == prefill, f'wrong resident read prefill at {r0:#x}'
                if self.scratch is None:
                    self.scratch = r1
                assert r1 == self.scratch
                self.stack_write(r1, self.flash.page(r0))
                self.storage_reads += 1
                self.consume((name, r0, prefill))
            else:
                self.consume((name,))
        uc.reg_write(UC_ARM_REG_R0, ret)
        for reg in ARGS[1:] + (UC_ARM_REG_R12,):
            uc.reg_write(reg, 0xa5a5a5a5)

    def execute(self):
        self.uc.emu_start(VMA | 1, 0, count=50000000)
        assert self.returned and not self.events, f'no clean return, PC={self.uc.reg_read(UC_ARM_REG_PC):#x}'
        assert bytes(self.uc.mem_read(SRAM, STACK_BOTTOM - SRAM)) == self.nonstack[0]
        assert bytes(self.uc.mem_read(STACK_TOP, SRAM + 0x4000 - STACK_TOP)) == self.nonstack[1]
        assert bytes(self.uc.mem_read(TABLE, self.size)) == self.api
        assert self.samples == SAMPLES and self.calls['af_capture_open'] == self.calls['af_capture_close'] == 1
        assert self.calls['get_key'] == 18 and not self.flash.busy and not self.flash.wel
        n = {'success': 10, 'mismatch': 0, 'cleanup': 1}[self.case]
        assert self.flash.programs == list(PROGRAMS[:n])
        expected = self.flash.initial | {addr: data.ljust(BLOCK, b'\xff') for addr, data in PROGRAMS[:n]}
        assert self.flash.blocks == expected, 'NOR content outside approved record changed'
        assert self.frames[6] == self.frames[2] == n and self.frames[4] == int(self.case == 'cleanup')
        assert self.storage_reads == (34 if self.case == 'mismatch' else 577)
        return self


def main():
    app = Path(sys.argv[1]) if len(sys.argv) > 1 else Path('build-test5a/VfoRecorder-test5a.app')
    abi = Path(sys.argv[2]) if len(sys.argv) > 2 else app.with_name('abi_offsets.bin')
    code = read_app(app)
    offsets = struct.unpack('<23H', abi.read_bytes())
    results = []
    for case in ('success', 'mismatch', 'cleanup'):
        try:
            m = ArmT5A(code, offsets, case).execute()
        except Exception:
            print(f'test_arm_t5a: {case} failed', file=sys.stderr)
            raise
        results.append((STACK_TOP - m.low_sp, m.max_cs, m.max_cs_halfwords))
        print(f'test_arm_t5a: {case}: {sum(m.frames.values())} SPI frames, '
              f'{m.storage_reads} resident reads, {len(m.flash.programs)} PPs', flush=True)
    print(f'test_arm_t5a T5A: {len(results)} cases, exact 4096-sample captures and record bytes, '
          'one confirmed attempt, clean Thumb return, approved API/MMIO only, '
          f'max app stack {max(n for n, _, _ in results)} B, '
          f'max modeled CS-low {max(t for _, t, _ in results)} cycles, '
          f'{max(i for _, _, i in results)} Thumb halfwords under CS-low '
          '(neither is a hardware timing bound)')


if __name__ == '__main__':
    main()
