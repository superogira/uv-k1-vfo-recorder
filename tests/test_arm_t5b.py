#!/usr/bin/env python3
"""Run the packaged T5B read-only player in a Cortex-M0 Unicorn mock.

The synthetic NOR contents exist only in Python memory. This is a CPU/bus
contract test, not a flash writer, peripheral emulator or audio quality test.
Only the listed resident calls and the T3 DAC/PA4 MMIO whitelist are exposed.
"""
import struct
import sys
import zlib
from collections import Counter, defaultdict
from dataclasses import dataclass
from pathlib import Path

from unicorn import (Uc, UC_ARCH_ARM, UC_MODE_THUMB, UC_MODE_MCLASS,
                     UC_HOOK_BLOCK, UC_HOOK_CODE, UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE,
                     UC_PROT_ALL, UC_PROT_READ, UC_PROT_WRITE, UC_PROT_EXEC)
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
    'sys_storage_read', 'cycles_48mhz', 'sys_stack_free_now', 'draw_frequency',
    'audio_path', 'set_af', 'uidivmod')
ARGS = (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3)
SAVED = (UC_ARM_REG_R4, UC_ARM_REG_R5, UC_ARM_REG_R6, UC_ARM_REG_R7,
         UC_ARM_REG_R8, UC_ARM_REG_R9, UC_ARM_REG_R10, UC_ARM_REG_R11)
NONE, MENU, EXIT, F, PTT = 19, 10, 13, 15, 16
MUTE, FM = 0, 1
MIN_STACK, SAMPLES, PERIOD, MAX_LATE = 3456, 4096, 6000, 3000
POLL_MS, MAX_POLLS, CYCLES_PER_MS = 40, 1500, 48000
MASK32 = 0xffffffff
DACEN, PA4_MASK = 1 << 29, 3 << 8
IOPENR, AHBENR, APBENR1, APBENR2 = (0x40021034, 0x40021038, 0x4002103c, 0x40021040)
DMA_CCR1, DMA_CCR3, TIM6_CR1 = 0x40020008, 0x40020030, 0x40001000
ADC_CR2, GPIO_MODER, DAC_CR, DAC_DHR = 0x40012408, 0x50000000, 0x40007400, 0x40007408
# Busy-looking DMA/timer values with clocks OFF catch clock-gated reads.
DEFAULT_REGS = {IOPENR: 0x21, AHBENR: 0x80, APBENR1: 0x04000800,
                APBENR2: 0x204, DMA_CCR1: 1, DMA_CCR3: 1, TIM6_CR1: 1,
                ADC_CR2: 0x000e0001, GPIO_MODER: 0xa5a5a1a5, DAC_CR: 0,
                DAC_DHR: 837}
WRITABLE = (APBENR1, GPIO_MODER, DAC_CR, DAC_DHR)
BLOCK, SECTOR = 256, 4096
SLOT, SLOT_END = 0x080000, 0x0a0000
META, PAYLOAD, COMMIT = 0x081000, 0x081100, 0x081900
MARK_A, MARK_B, MARK_END = 0x100000, 0x101000, 0x102000
RANGES = ((MARK_A, MARK_END), (SLOT, SLOT_END))
ERASED, ZERO = b'\xff' * BLOCK, bytes(BLOCK)
FREQ, PP = 14552500, 4095


def in_range(addr, n, lo, hi):
    return lo <= addr and addr + n <= hi


def read_app(path):
    data = Path(path).read_bytes()
    magic, hdr, abi, api, size, crc, entry, flags, name, version, vma, caps, assets, acrc = \
        struct.unpack_from('<4sHBBIIHH16s16sIIHH', data)
    assert (magic, hdr, abi, api) == (b'FAP1', 1, 1, 3)
    assert name.rstrip(b'\0') == b'VFO Rec T5B' and version.rstrip(b'\0') == b'0.1.1-test.5b'
    assert (entry, flags, vma, caps, assets, acrc) == (0, 5, VMA, 8, 0, 0)
    assert 0 < size <= 4096 and len(data) == 64 + size
    assert zlib.crc32(data[64:]) == crc
    return data[64:]


def marker(gen=0, slot=2, bank=3):
    head = struct.pack('<4sIIIBBBB', b'FMP3', gen, 0x1d800, 0x89abcdef,
                       slot, slot ^ 255, bank, bank ^ 255)
    return (head + struct.pack('<I', zlib.crc32(head))).ljust(BLOCK, b'\xff')


def pulse(n, *, late=False):
    # Asymmetric positive/negative runs exercise low-first nibble packing,
    # predictor/index limits, and the last decoded sample of the final page.
    codes = [7] * n + [8] * 80 + [15] * n + [0] * 80
    padding = [0] * (SAMPLES - len(codes) - 6)
    # Place the medium clip's peak in its final page: a gain calculation on
    # only an early portion of the clip must not pass the clipping test.
    codes = (padding + codes if late else codes + padding) + [3, 10, 4, 14, 1, 0]
    return bytes(a | b << 4 for a, b in zip(codes[::2], codes[1::2]))


QUIET, MEDIUM, LOUD, SILENCE = pulse(8), pulse(10, late=True), pulse(14), bytes(2048)


def reference_pcm(payload, gain):
    """Independent IMA ADPCM decoder and peak-limited Q8 gain oracle."""
    steps = (7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,50,55,60,66,
        73,80,88,97,107,118,130,143,157,173,190,209,230,253,279,307,337,371,408,
        449,494,544,598,658,724,796,876,963,1060,1166,1282,1411,1552,1707,1878,
        2066,2272,2499,2749,3024,3327,3660,4026,4428,4871,5358,5894,6484,7132,
        7845,8630,9493,10442,11487,12635,13899,15289,16818,18500,20350,22385,
        24623,27086,29794,32767)
    pred = index = 0
    centered = []
    for byte in payload:
        for code in (byte & 15, byte >> 4):
            step = steps[index]
            delta = step // 8 + sum(weight for bit, weight in
                ((4, step), (2, step // 2), (1, step // 4)) if code & bit)
            pred = max(-32768, min(32767, pred + (-delta if code & 8 else delta)))
            index = max(0, min(88, index + (-1, -1, -1, -1, 2, 4, 6, 8)[code & 7]))
            centered.append(max(-2048, min(2047, (pred + 8) // 16)))
    peak = max(map(abs, centered))
    if gain == 8:
        def shape(v):
            m = abs(v)
            y = 8*m if m <= 192 else (1536 + 2*(m - 192) if m <= 320 else 1792 + (m - 320)//8)
            return 2048 + (-y if v < 0 else y)
        return [shape(v) for v in centered], peak, None
    if peak == 0:
        q8 = gain * 256  # still exactly centered silence
    elif peak >= 2048:
        q8 = 256
    else:
        q8 = min(gain * 256, 2047 * 256 // peak)
    output = [2048 + v * q8 // 256 for v in centered]
    assert len(output) == SAMPLES and all(0 <= v <= 4095 for v in output)
    return output, peak, q8


def metadata(payload):
    head = struct.pack('<4s8I', b'VR51', 1, SAMPLES, 8000, len(payload), FREQ, PP, 0,
                       zlib.crc32(payload))
    return (head + struct.pack('<I', zlib.crc32(head))).ljust(BLOCK, b'\xff')


class Flash:
    """Sparse mock-only image; unread pages are erased, not mapped into the CPU."""
    def __init__(self, payload=QUIET, *, first=None, second=ERASED):
        self.blocks = {MARK_A: marker() if first is None else first, MARK_B: second}
        if payload is not None:
            assert len(payload) == 2048
            self.blocks[META], self.blocks[COMMIT] = metadata(payload), b'\xa5' + ERASED[1:]
            for off in range(0, len(payload), BLOCK):
                self.blocks[PAYLOAD + off] = payload[off:off + BLOCK]

    def page(self, addr):
        result = self.blocks.get(addr, ERASED)
        assert len(result) == BLOCK
        return result

    def patch(self, addr, data):
        block, off = addr & ~(BLOCK - 1), addr % BLOCK
        assert off + len(data) <= BLOCK
        old = self.page(block)
        self.blocks[block] = old[:off] + data + old[off + len(data):]
        return self

    def bad_word(self, offset, value):
        # Preserve metadata CRC so the fixed-field checks must reject this.
        self.patch(META + offset, struct.pack('<I', value))
        return self.patch(META + 36, struct.pack('<I', zlib.crc32(self.page(META)[:36])))

    @property
    def payload(self):
        return b''.join(self.page(addr) for addr in range(PAYLOAD, COMMIT, BLOCK))


def complete_reads(*, second_valid=False):
    """Exact t5_load successful scan: both complete markers and entire Slot 3."""
    result = [MARK_A, MARK_A, *range(MARK_A + BLOCK, MARK_B, BLOCK), MARK_B]
    if second_valid:
        result.append(MARK_B)
    result.extend(range(MARK_B + BLOCK, MARK_END, BLOCK))
    result.extend((COMMIT, META, META))
    for addr in range(PAYLOAD, COMMIT, BLOCK):
        result.extend((addr, addr))
    result.extend(range(SLOT, META, BLOCK))
    result.extend(range(COMMIT + BLOCK, SLOT_END, BLOCK))
    return result


@dataclass(frozen=True)
class Omit:
    addr: int
    pass_no: int  # 0 means both passes
    start: int
    length: int = 1


class ArmT5B:
    status_text = 'VFO T5B  READ ONLY'

    def __init__(self, code, offsets, *, flash=None, keys=None, actions=(),
                 stack=MIN_STACK, bad=None, api_level=3, full_size=False,
                 regs=None, clock_blocked=False, external=None, omit=None,
                 start_ms=0, frozen_ms=False, delay_jump=0, start_cycle=0, step=1000, fault=None,
                 firmware_offsets=(), firmware_version=b'F4HWN v7.0.0'):
        self.uc = uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS)
        uc.ctl_set_cpu_model(UC_CPU_ARM_CORTEX_M0)
        self.code, self.flash = code, flash if flash is not None else Flash()
        self.keys, self.actions, self.stack, self.bad = keys, set(actions), stack, bad
        self.omit, self.fault_hits = omit, 0
        self.external, self.clock_blocked = external or {}, clock_blocked
        self.baseline = DEFAULT_REGS | (regs or {})
        self.regs = self.baseline.copy()
        self.ms, self.frozen_ms, self.clock, self.step = start_ms, frozen_ms, start_cycle, step
        self.delay_jump = delay_jump
        # fault = (key-read index, elapsed cycles from anchor, jump); jump=0 freezes.
        self.fault, self.fault_fired, self.frozen = fault, False, False
        self.calls, self.read_counts = Counter(), Counter()
        self.reads, self.mmio_reads, self.scratch = [], [], None
        self.previous_storage = None
        self.events, self.frames, self.status = defaultdict(list), [], []
        self.frame, self.key, self.key_index, self.key_reads, self.polls = None, NONE, -1, 0, 0
        self.cycle_reads, self.frozen_reads, self.anchor, self.seen = 0, 0, None, start_cycle
        self.speaker, self.af, self.audio_started = True, FM, False
        self.low_sp, self.guard_sp, self.returned = STACK_TOP, None, False

        uc.mem_map(SRAM, 0x4000, UC_PROT_ALL)
        uc.mem_write(SRAM, b'\xa5' * 0x4000)
        uc.mem_write(VMA, code)
        self.nonstack = (bytes(uc.mem_read(SRAM, STACK_BOTTOM - SRAM)),
                         bytes(uc.mem_read(STACK_TOP, SRAM + 0x4000 - STACK_TOP)))
        uc.mem_map(MOCK, 0x1000, UC_PROT_ALL)
        self.stubs = {MOCK + i * 4: name for i, name in enumerate(SERVICES)}
        for addr in (*self.stubs, STOP):
            uc.mem_write(addr, b'\x70\x47')  # bx lr; Python supplies resident behavior
        assert len(offsets) == len(SERVICES) + 1, 'expected T5B ABI offsets'
        self.size, *fields = offsets
        assert self.size == 408 and len(set(fields)) == len(fields)
        assert all(4 <= f <= self.size - 4 and f % 4 == 0 for f in fields)
        minimum_size = max(fields) + 4
        self.api_size = self.size if full_size else minimum_size
        if bad == 'size':
            self.api_size = minimum_size - 1
        elif bad == 'tiny-size':
            self.api_size = 4
        api = bytearray(self.size)
        struct.pack_into('<BBH', api, 0, 2 if bad == 'abi' else 1,
                         2 if bad == 'api' else api_level, self.api_size)
        for addr, offset in zip(self.stubs, fields):
            if self.stubs[addr] != bad:
                struct.pack_into('<I', api, offset, addr | 1)
        self.api = bytes(api)
        if firmware_offsets:
            assert len(firmware_offsets) == 2
            for offset, addr, text in zip(firmware_offsets, (MOCK + 0x700, MOCK + 0x720),
                                          (b'Fusion', firmware_version)):
                assert 4 <= offset <= self.size - 4 and offset % 4 == 0
                if offset + 4 > self.api_size:
                    continue  # Truncated API fixtures must not expose this field.
                uc.mem_write(addr, text + b'\0')
                api = bytearray(self.api)
                struct.pack_into('<I', api, offset, addr)
                self.api = bytes(api)
        uc.mem_write(TABLE, self.api)
        uc.mem_protect(MOCK, 0x1000, UC_PROT_READ | UC_PROT_EXEC)
        for page in {addr & ~0xfff for addr in self.regs}:
            uc.mem_map(page, 0x1000, UC_PROT_READ | UC_PROT_WRITE)
        for addr, value in self.regs.items():
            uc.mem_write(addr, struct.pack('<I', value))
        uc.reg_write(UC_ARM_REG_R0, 0 if bad == 'null' else TABLE)
        uc.reg_write(UC_ARM_REG_SP, STACK_TOP)
        uc.reg_write(UC_ARM_REG_LR, STOP | 1)
        self.saved = {reg: 0x12340000 + i for i, reg in enumerate(SAVED)}
        for reg, value in self.saved.items():
            uc.reg_write(reg, value)
        uc.hook_add(UC_HOOK_BLOCK, self.block_hook)
        uc.hook_add(UC_HOOK_CODE, self.callback, begin=MOCK, end=STOP)
        uc.hook_add(UC_HOOK_MEM_READ, self.read_hook)
        uc.hook_add(UC_HOOK_MEM_WRITE, self.write_hook)

    def sp(self):
        return self.uc.reg_read(UC_ARM_REG_SP)

    def stack_floor(self):
        if self.guard_sp is None or self.stack < MIN_STACK:
            return STACK_TOP - 512
        return max(STACK_BOTTOM, self.guard_sp - self.stack)

    def block_hook(self, _uc, addr, n, _data):
        sp = self.sp()
        self.low_sp = min(sp, self.low_sp)
        assert self.stack_floor() <= sp <= STACK_TOP, f'unsafe SP {sp:#x}'
        assert in_range(addr, n, VMA, VMA + len(self.code)) or addr in (*self.stubs, STOP), (
            f'unexpected execution {addr:#x}/{n}')
        assert self.uc.reg_read(UC_ARM_REG_PRIMASK) == 0, 'overlay masked interrupts'

    def log(self, kind, *args):
        assert self.key_index in self.actions, f'{kind} outside a fresh MENU action'
        self.events[self.key_index].append((kind, args, self.seen))

    def check_clock(self, addr):
        if addr in (DMA_CCR1, DMA_CCR3):
            enabled = self.regs[AHBENR] & 1
        elif addr == TIM6_CR1:
            enabled = self.regs[APBENR1] & 16
        elif addr == ADC_CR2:
            enabled = self.regs[APBENR2] & (1 << 9)
        elif addr == GPIO_MODER:
            enabled = self.regs[IOPENR] & 1
        elif addr in (DAC_CR, DAC_DHR):
            enabled = self.regs[APBENR1] & DACEN
        else:
            return
        assert enabled, f'clock-gated MMIO access {addr:#x}'

    def read_hook(self, uc, _access, addr, n, _value, _data):
        if (in_range(addr, n, VMA, VMA + len(self.code)) or
                in_range(addr, n, self.stack_floor(), STACK_TOP) or
                in_range(addr, n, TABLE, TABLE + self.api_size)):
            return
        assert n == 4 and addr in self.regs, f'unexpected read {addr:#x}/{n}'
        assert self.key_index in self.actions and self.key == MENU, 'MMIO outside fresh MENU'
        self.check_clock(addr)
        self.mmio_reads.append((self.key_index, addr))
        uc.mem_write(addr, struct.pack('<I', self.regs[addr]))

    def write_hook(self, _uc, _access, addr, n, value, _data):
        # PUSH hooks can run before SP writeback. The stack floor is derived
        # from the startup free-stack check, never from an arbitrary SRAM span.
        if in_range(addr, n, self.stack_floor(), STACK_TOP):
            self.low_sp = min(addr, self.low_sp)
            return
        assert n == 4 and addr in WRITABLE, f'non-stack/forbidden MMIO write {addr:#x}/{n}'
        assert self.key_index in self.actions and self.key == MENU
        self.check_clock(addr)
        self.log('write', addr, value)
        old = self.regs[addr]
        if addr == APBENR1:
            assert not ((old ^ value) & ~DACEN), 'changed unrelated RCC bits'
            assert not self.audio_started or not self.speaker
            if self.clock_blocked:
                return
        elif addr == GPIO_MODER:
            assert not self.speaker and not ((old ^ value) & ~PA4_MASK)
        elif addr == DAC_CR:
            assert not self.speaker and value in (0, 1), 'unexpected DAC control'
        elif addr == DAC_DHR:
            assert 0 <= value <= 4095, 'unclamped DAC output'
            if self.speaker:
                assert self.af == MUTE and self.regs[DAC_CR] == 1
        self.regs[addr] = value

    def restored(self):
        assert self.regs == self.baseline, 'MMIO not restored at UI/return boundary'
        if self.audio_started:
            assert not self.speaker and self.af == MUTE, 'speaker/AF not muted after playback'
        else:
            assert self.speaker and self.af == FM

    def c_string(self, addr):
        data = bytearray()
        for p in range(addr, addr + 80):
            assert in_range(p, 1, VMA, VMA + len(self.code)) or in_range(p, 1, self.sp(), STACK_TOP)
            b = self.uc.mem_read(p, 1)[0]
            if not b:
                return data.decode('ascii')
            data.append(b)
        raise AssertionError('unterminated display text')

    def storage_read(self, addr, dest, n):
        self.restored()
        assert self.key_index == 0, 'storage read after initial scan/key'
        self.state('CHECKING SLOT 3', key=0)
        assert n == BLOCK and addr % BLOCK == 0 and any(in_range(addr, n, lo, hi) for lo, hi in RANGES)
        assert dest % 4 == 0 and in_range(dest, n, self.sp(), STACK_TOP), 'unsafe resident read buffer'
        if self.scratch is None:
            self.scratch = dest
        assert dest == self.scratch, 'expected one aligned scratch buffer'
        self.reads.append(addr)
        self.read_counts[addr] += 1
        pass_no = self.read_counts[addr]
        assert pass_no <= 2 and len(self.reads) <= len(complete_reads(second_valid=True))
        if pass_no == 1:
            prefill = ZERO
        else:
            prefix = {MARK_A: 24, MARK_B: 24, META: 64}.get(addr, BLOCK)
            assert self.previous_storage is not None and self.previous_storage[0] == addr
            prior = self.previous_storage[1]
            prefill = bytes(x ^ 255 for x in prior[:prefix]) + bytes(BLOCK - prefix)
        assert bytes(self.uc.mem_read(dest, n)) == prefill, f'wrong read prefill at {addr:#x}/{pass_no}'
        raw = self.flash.page(addr)
        omit = self.omit
        if omit and addr == omit.addr and omit.pass_no in (0, pass_no):
            assert 0 <= omit.start < BLOCK and 0 < omit.length <= BLOCK - omit.start
            self.fault_hits += 1
            end = omit.start + omit.length
            raw = raw[:omit.start] + prefill[omit.start:end] + raw[end:]
        self.uc.mem_write(dest, raw)  # hook bypass, destination validated above
        self.previous_storage = addr, raw

    def callback(self, uc, addr, _n, _data):
        sp = self.sp()
        if addr == STOP:
            assert sp == STACK_TOP and all(uc.reg_read(r) == v for r, v in self.saved.items())
            self.returned = True
            uc.emu_stop()
            return
        assert addr in self.stubs and sp % 8 == 0, f'bad API execution {addr:#x}/SP={sp:#x}'
        name = self.stubs[addr]
        self.calls[name] += 1
        r0, r1, r2, r3 = (uc.reg_read(r) for r in ARGS)
        # While output is active, only the cycle helper and eventual mute are
        # legal; 5-ms setup delays precede the first cycle-counter anchor.
        if self.audio_started and self.speaker and self.anchor is not None:
            assert name == 'cycles_48mhz' or (name == 'audio_path' and r0 == 0), f'{name} during DAC playback'
        if name not in ('backlight_on', 'status_clear', 'print_tiny', 'blit_status',
                        'sys_stack_free_now', 'display_clear', 'print_bold', 'blit_full', 'delay_ms'):
            assert self.guard_sp is not None and self.stack >= MIN_STACK, 'service before stack guard'
        ret, remainder = 0, 0xa5a5a5a5
        if name == 'sys_stack_free_now':
            assert self.calls[name] == self.calls['blit_status'] == 1
            self.guard_sp = sp
            ret = self.stack
        elif name == 'display_clear':
            self.restored()
            assert self.frame is None
            self.frame = []
        elif name == 'print_bold':
            text = self.c_string(r0)
            assert self.frame is not None and r1 < 128 and r2 < 128 and r3 < 7
            assert len(text) * 7 <= (r2 - r1 + 1 if r2 > r1 else 128 - r1)
            self.frame.append(text)
        elif name == 'print_tiny':
            text = self.c_string(r0)
            assert r1 + 4 * len(text) <= 128 and r3 in (0, 1) and r2 <= (2 if r3 else 56)
            assert struct.unpack('<I', uc.mem_read(sp, 4))[0] == 1
            if r3:
                assert text == self.status_text and (r1, r2) == (2, 0)
                self.status.append(text)
            else:
                assert self.frame is not None
                self.frame.append(text)
        elif name == 'blit_full':
            assert self.frame is not None
            self.frames.append((self.key_index, tuple(self.frame)))
            self.frame = None
        elif name == 'blit_status':
            assert self.calls['status_clear'] == 1 and len(self.status) == 1
        elif name == 'draw_frequency':
            assert self.frame is not None and r0 == FREQ and r1 < 128 and r2 < 7
        elif name == 'get_key':
            self.restored()
            i = self.key_reads
            assert i <= MAX_POLLS, 'unbounded key polling'
            if self.keys is not None:
                assert i < len(self.keys), 'polled after scripted EXIT'
            self.key_index, self.key_reads = i, i + 1
            self.key = self.keys[i] if self.keys is not None else NONE
            if i in self.external:
                self.baseline.update(self.external[i])
                self.regs.update(self.external[i])
            self.anchor = None
            self.cycle_reads = 0
            self.fault_fired = self.frozen = False
            ret = self.key
        elif name == 'sys_storage_read':
            self.storage_read(r0, r1, r2)
        elif name == 'ticks_ms':
            ret = self.ms
        elif name == 'delay_ms':
            self.clock += r0 * CYCLES_PER_MS
            if not self.frozen_ms:
                self.ms = (self.ms + r0) & MASK32
            if r0 == POLL_MS:
                self.restored()
                assert self.polls < MAX_POLLS
                self.polls += 1
                if not self.frozen_ms:
                    self.ms = (self.ms + self.delay_jump) & MASK32
            elif r0 == 5:
                self.log('delay', r0)
            else:
                assert r0 == 1500 and self.stack < MIN_STACK
                self.restored()
        elif name == 'uidivmod':
            assert r1 != 0, 'division by zero on silence'
            ret, remainder = divmod(r0, r1)
        elif name == 'audio_path':
            assert r0 in (0, 1)
            if r0:
                assert self.audio_started and self.af == MUTE and not self.speaker
                assert self.regs[DAC_CR] == 1 and self.regs[DAC_DHR] == 2048
                assert self.regs[GPIO_MODER] & PA4_MASK == PA4_MASK
            self.audio_started = True
            self.speaker = bool(r0)
            self.log('path', r0)
        elif name == 'set_af':
            assert not self.speaker and r0 == MUTE, 'unexpected AF mode'
            self.af = r0
            self.log('af', r0)
        elif name == 'cycles_48mhz':
            assert self.speaker and self.af == MUTE and self.regs[DAC_CR] == 1
            assert self.cycle_reads < 100000, 'unbounded cycle-counter spin'
            self.cycle_reads += 1
            if self.anchor is None:
                self.anchor = self.seen = self.clock
                self.log('anchor')
            if self.fault and self.key_index == self.fault[0] and not self.fault_fired:
                _, at, jump = self.fault
                if self.clock - self.anchor >= at:
                    self.fault_fired = True
                    self.clock += jump
                    self.frozen = jump == 0
            self.seen = self.clock
            if self.frozen:
                self.frozen_reads += 1
            else:
                self.clock += self.step
            ret = self.seen
        else:
            assert name in ('backlight_on', 'status_clear'), f'unmocked callback {name}'
        uc.reg_write(UC_ARM_REG_R0, ret & MASK32)
        uc.reg_write(UC_ARM_REG_R1, remainder)
        for reg in ARGS[2:] + (UC_ARM_REG_R12,):
            uc.reg_write(reg, 0xa5a5a5a5)  # resident calls may clobber caller-saved registers

    def execute(self):
        self.uc.emu_start(VMA | 1, 0, count=15000000)
        assert self.returned, f'no clean return, PC={self.uc.reg_read(UC_ARM_REG_PC):#x}'
        assert bytes(self.uc.mem_read(SRAM, STACK_BOTTOM - SRAM)) == self.nonstack[0]
        assert bytes(self.uc.mem_read(STACK_TOP, SRAM + 0x4000 - STACK_TOP)) == self.nonstack[1]
        assert bytes(self.uc.mem_read(TABLE, self.size)) == self.api, 'modified resident API'
        assert self.uc.reg_read(UC_ARM_REG_PRIMASK) == 0 and self.frame is None
        self.restored()
        if self.bad:
            assert not self.calls and not self.reads and not self.events and not self.mmio_reads
        else:
            assert self.calls['sys_stack_free_now'] == self.calls['blit_status'] == 1
            if self.stack >= MIN_STACK and self.keys is not None:
                assert self.key_reads == len(self.keys), 'did not reach scripted EXIT'
        return self

    def no_audio(self):
        assert not self.events and not self.mmio_reads and not self.audio_started
        assert not self.calls['cycles_48mhz'] and not self.calls['uidivmod']
        self.restored()

    def state(self, text, *, key=None, gain=None):
        assert any(text in frame and (key is None or key == i) and
                   (gain is None or f'GAIN UP TO {gain}X' in frame) for i, frame in self.frames), (
                       f'missing UI state {text!r} at key {key}, gain {gain}; frames={self.frames!r}')

    def consume(self, key):
        assert key in self.events, f'missing action at key {key}'
        events = iter(self.events.pop(key))

        def take(kind, *args):
            e = next(events, None)
            assert e is not None and e[:2] == (kind, args), f'key {key}: got {e}, expected {(kind, args)}'
            return e[2]

        def finish():
            assert next(events, None) is None, f'extra events at key {key}'
        return take, finish

    def expect_play(self, key, gain, *, count=SAMPLES, first_late=0, end_at=None):
        take, finish = self.consume(key)
        if not self.baseline[APBENR1] & DACEN:
            take('write', APBENR1, self.baseline[APBENR1] | DACEN)
        take('path', 0)
        take('af', MUTE)
        take('write', GPIO_MODER, self.baseline[GPIO_MODER] | PA4_MASK)
        take('write', DAC_DHR, 2048)
        take('write', DAC_CR, 1)
        take('write', DAC_DHR, 2048)
        take('delay', 5)
        take('path', 1)
        take('delay', 5)
        anchor = take('anchor')
        pcm, _, _ = reference_pcm(self.flash.payload, gain)
        for i in range(count):
            t = take('write', DAC_DHR, pcm[i])
            assert t - anchor == (i + 1) * PERIOD + (first_late if not i else 0)
        end = take('path', 0)
        assert end - anchor == ((SAMPLES + 1) * PERIOD if end_at is None else end_at)
        take('write', DAC_DHR, 2048)
        take('write', DAC_CR, 0)
        take('write', DAC_DHR, self.baseline[DAC_DHR])
        take('write', GPIO_MODER, self.baseline[GPIO_MODER])
        if not self.baseline[APBENR1] & DACEN:
            take('write', APBENR1, self.baseline[APBENR1])
        finish()
        self.state('PLAYING...', key=key, gain=gain)
        self.state('PLAY OK' if count == SAMPLES and end_at is None else 'PLAY FAILED', key=key, gain=gain)
        return anchor


def main():
    app = Path(sys.argv[1]) if len(sys.argv) > 1 else Path('build-test5b/VfoRecorder-test5b.app')
    abi = Path(sys.argv[2]) if len(sys.argv) > 2 else app.with_name('abi_offsets.bin')
    code = read_app(app)
    offsets = struct.unpack('<' + 'H' * (len(SERVICES) + 1), abi.read_bytes())
    results = []

    def run(label, **kwargs):
        try:
            m = ArmT5B(code, offsets, **kwargs).execute()
        except Exception:
            print(f'test_arm_t5b: {label} failed', file=sys.stderr)
            raise
        results.append((STACK_TOP - m.low_sp, len(m.reads)))
        return m

    for bad in ('null', 'abi', 'api', 'size', 'tiny-size') + SERVICES:
        run(f'invalid API {bad}', bad=bad).no_audio()
    for stack in (0, MIN_STACK - 1):
        m = run(f'low stack {stack}', stack=stack)
        m.no_audio()
        m.state('LOW STACK')
        assert not m.reads and not m.key_reads
    m = run('immediate EXIT before scan', keys=(EXIT,))
    assert not m.reads
    m.no_audio()

    # Invalid clips receive attempted MENU requests and gain presses, not
    # merely an immediate EXIT. None of them may touch audio MMIO at all.
    reject_keys = (MENU, MENU, NONE, MENU, NONE, F, F, NONE, MENU, PTT, EXIT)

    def reject(label, flash, *, stop_addr=None, no_slot=False, omit=None, hits=None):
        m = run(label, flash=flash, keys=reject_keys, omit=omit)
        m.no_audio()
        m.state('NO VALID CLIP')
        assert m.reads and all('CLIP READY' not in frame and 'PLAYING...' not in frame for _, frame in m.frames)
        if no_slot:
            assert all(MARK_A <= addr < MARK_END for addr in m.reads)
        if stop_addr is not None:
            assert m.reads[-1] == stop_addr, f'{label} did not stop at failing block'
        if hits is not None:
            assert m.fault_hits == hits, f'{label} did not inject the expected read fault'

    reject('blank slot', Flash(None), stop_addr=COMMIT)
    reject('missing commit', Flash().patch(COMMIT, b'\xff'), stop_addr=COMMIT)
    reject('torn commit', Flash().patch(COMMIT, b'\xe5'), stop_addr=COMMIT)
    reject('dirty commit tail', Flash().patch(COMMIT + 255, b'\xfe'), stop_addr=COMMIT)
    reject('commit without body', Flash(None).patch(COMMIT, b'\xa5'), stop_addr=META)
    reject('torn payload with commit', Flash().patch(PAYLOAD + 7 * BLOCK, ERASED))
    reject('bad metadata CRC', Flash().patch(META + 36, b'\0'), stop_addr=META)
    reject('wrong rate with matching CRC', Flash().bad_word(12, 16000), stop_addr=META)
    reject('invalid P-P with matching CRC', Flash().bad_word(24, 4096), stop_addr=META)
    reject('non-FM with matching CRC', Flash().bad_word(28, 1), stop_addr=META)
    reject('zero display frequency with matching CRC', Flash().bad_word(20, 0))
    reject('out-of-range display frequency with matching CRC', Flash().bad_word(20, 130000000))
    reject('dirty metadata padding', Flash().patch(META + 63, b'\xfe'), stop_addr=META)
    reject('dirty firmware header', Flash().patch(META - 1, b'\xfe'), stop_addr=META - BLOCK)
    reject('dirty final slot byte', Flash().patch(SLOT_END - 1, b'\xfe'), stop_addr=SLOT_END - BLOCK)

    # Strict marker history: reject even a superseded reference to Slot 3,
    # absent A, non-adjacent generations, torn successor or dirty erased B.
    for label, flash in (
            ('both markers erased', Flash(first=ERASED)),
            ('B only', Flash(first=ERASED, second=marker())),
            ('A nonzero generation and no B', Flash(first=marker(1))),
            ('older marker references S3', Flash(first=marker(7, 3), second=marker(8, 4))),
            ('newest marker references S3', Flash(second=marker(1, 3))),
            ('equal generations', Flash(second=marker(0, 4))),
            ('nonadjacent generations', Flash(second=marker(2, 4))),
            ('torn B', Flash(second=marker(1, 4)[:19].ljust(BLOCK, b'\xff'))),
            ('dirty erased B tail', Flash().patch(MARK_END - 1, b'\xfe'))):
        reject(label, flash, no_slot=True)

    # The resident API is void: no read error return exists. In particular,
    # omitted zero bytes could pass CRC without complementary second prefill.
    for label, fault, hits, no_slot in (
            ('omitted zero generation byte', Omit(MARK_A, 0, 4), 2, True),
            ('missing marker-tail byte', Omit(MARK_END - BLOCK, 1, BLOCK - 1), 1, True),
            ('missing commit byte', Omit(COMMIT, 1, 0), 1, False),
            ('omitted zero mode byte', Omit(META, 0, 28), 2, False),
            ('omitted zero payload byte', Omit(PAYLOAD + BLOCK, 0, 0), 2, False),
            ('missing second read of payload page', Omit(PAYLOAD, 2, 0, BLOCK), 1, False),
            ('missing final erased byte', Omit(SLOT_END - BLOCK, 1, BLOCK - 1), 1, False)):
        reject(label, Flash(), omit=fault, hits=hits, no_slot=no_slot, stop_addr=fault.addr)

    # Establish the oracle's gain fixture properties explicitly; these catch
    # accidental loss of coverage if someone changes the synthetic waveform.
    assert reference_pcm(QUIET, 2)[2] == 512 and reference_pcm(QUIET, 4)[2] == 1024
    assert 256 < reference_pcm(MEDIUM, 4)[2] < 512
    assert reference_pcm(LOUD, 4)[1:] == (2048, 256)
    assert reference_pcm(SILENCE, 4) == ([2048] * SAMPLES, 0, 1024)

    m = run('valid clip but no fresh MENU', keys=(MENU, MENU, NONE, F, F, NONE, PTT, EXIT))
    assert m.reads == complete_reads()
    m.state('CLIP READY', gain=1)
    m.no_audio()

    # Replay at each gain, held MENU/F and wrap to 1x. No storage reads after
    # the initial scan; every output value and absolute sample slot is checked.
    keys = (MENU, MENU, MENU, NONE, MENU, MENU, NONE, F, F, NONE, MENU, MENU,
            NONE, F, F, NONE, MENU, NONE, F, NONE, MENU, PTT, EXIT)
    gains = {4: 1, 10: 2, 16: 4, 20: 1}
    m = run('fresh MENU and gain cycling including held keys', keys=keys, actions=gains)
    assert m.reads == complete_reads()
    m.state('CLIP READY', gain=1)
    for key, gain in gains.items():
        m.expect_play(key, gain)
    assert not m.events

    # Both marker directions, generation wrap, actual amplification limit and
    # silence (including the zero-divisor guard). Preserve an already-on DAC
    # clock and allow inactive timer/DMA while their bus clocks are enabled.
    active_idle = {AHBENR: DEFAULT_REGS[AHBENR] | 1,
                   APBENR1: DEFAULT_REGS[APBENR1] | DACEN | 16,
                   DMA_CCR1: 0x20, DMA_CCR3: 0x80, TIM6_CR1: 0x10,
                   GPIO_MODER: 0x12345278, DAC_DHR: 3671}
    gain4 = (F, F, NONE, F, NONE, F, F, NONE, MENU, MENU, EXIT)
    for label, payload, ga, gb in (('peak-limited gain', MEDIUM, MASK32, 0),
                                   ('full-scale protection', LOUD, 0, MASK32),
                                   ('zero signal', SILENCE, 11, 12)):
        flash = Flash(payload, first=marker(ga, 1, 4), second=marker(gb, 4, 0))
        m = run(label, flash=flash, keys=gain4, actions=(8,), regs=active_idle)
        assert m.reads == complete_reads(second_valid=True)
        m.expect_play(8, 4)
        assert m.calls['uidivmod'] == (1 if payload == MEDIUM else 0)
        assert not m.events

    script = (NONE, MENU, EXIT)
    # All failures restore the inherited audio registers before returning to UI.
    for label, regs, blocked, writes in (
            ('GPIO clock off', {IOPENR: 0x20}, False, ()),
            ('ADC clock off', {APBENR2: 4}, False, ()),
            ('ADC disabled', {ADC_CR2: 0x000e0000}, False, ()),
            ('ADC DMA active', {ADC_CR2: 0x000e0101}, False, ()),
            ('ADC continuous', {ADC_CR2: 0x000e0003}, False, ()),
            ('DMA1 active', {AHBENR: 0x81, DMA_CCR3: 0}, False, ()),
            ('DMA3 active', {AHBENR: 0x81, DMA_CCR1: 0}, False, ()),
            ('TIM6 active', {APBENR1: DEFAULT_REGS[APBENR1] | 16}, False, ()),
            ('DAC busy with gated clock', {DAC_CR: 1}, False, (True, False)),
            ('DAC busy without EN1', {DAC_CR: 2, APBENR1: DEFAULT_REGS[APBENR1] | DACEN}, False, ()),
            ('DAC clock enable refused', {}, True, (True,))):
        m = run(label, keys=script, actions=(1,), regs=regs, clock_blocked=blocked)
        assert m.reads == complete_reads() and m.mmio_reads and not m.audio_started
        m.state('PLAY FAILED', key=1)
        if writes:
            take, finish = m.consume(1)
            for enabled in writes:
                take('write', APBENR1, DEFAULT_REGS[APBENR1] | (DACEN if enabled else 0))
            finish()
        assert not m.events and not m.calls['cycles_48mhz']

    # Ownership is checked on every replay, not cached from loading or a prior play.
    m = run('new DMA owner after successful replay', keys=(NONE, MENU, NONE, MENU, EXIT),
            actions=(1, 3), external={3: {AHBENR: 0x81, DMA_CCR1: 1}})
    m.expect_play(1, 1)
    m.state('PLAY FAILED', key=3)
    assert (3, DMA_CCR1) in m.mmio_reads and not m.events

    # Cycle wrap and a deadline exactly at the maximum accepted lateness.
    m = run('cycle wrap and accepted lateness', keys=script, actions=(1,),
            start_cycle=MASK32 - 2500 - 10 * CYCLES_PER_MS, fault=(1, PERIOD, MAX_LATE), step=500)
    assert m.expect_play(1, 1, first_late=MAX_LATE) == MASK32 - 2500
    last = SAMPLES * PERIOD
    for label, at, jump, count in (
            ('frozen playback', 500, 0, 0),
            ('late playback', 2 * PERIOD, MAX_LATE + 500, 1),
            ('frozen final hold', last + 500, 0, SAMPLES),
            ('late final hold', last + PERIOD, MAX_LATE + 500, SAMPLES)):
        m = run(label, keys=script, actions=(1,), fault=(1, at, jump), step=500)
        m.expect_play(1, 1, count=count, end_at=at + jump)
        assert m.frozen_reads == (20000 if jump == 0 else 0) and not m.events

    # Exercise elapsed-time checking independently of the poll ceiling.
    # Two 30-second poll intervals cross uint32 wrap and end at exactly 60 s.
    m = run('elapsed timeout independent of poll cap', start_ms=0xffffff9b, delay_jump=30000 - POLL_MS)
    m.no_audio()
    assert m.polls == 2 and m.key_reads == 3 and m.reads == complete_reads()

    # 60-second timeout across the uint32 tick wrap, and independent finite
    # poll cap even when resident ticks freeze; neither may activate audio.
    for frozen in (False, True):
        m = run(f'idle timeout / frozen ticks={frozen}', start_ms=0xffffff9b, frozen_ms=frozen)
        m.no_audio()
        assert m.polls == MAX_POLLS and m.key_reads == MAX_POLLS + 1
        assert m.reads == complete_reads()

    print(f'test_arm_t5b T5B: {len(results)} cases, {sum(n for _, n in results)} mock-only flash reads, '
          'clean Thumb return, exact paced/gain-limited DAC samples and cleanup, '
          f'approved API/MMIO only, max app stack {max(n for n, _ in results)} B')


if __name__ == '__main__':
    main()
