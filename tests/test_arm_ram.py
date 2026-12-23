#!/usr/bin/env python3
"""Run the packaged T3 Thumb entry with a synthetic Fusion API and MMIO.

This is a binary safety/behavior test, not a peripheral or real-time radio
emulator. Only the resident calls listed below and four writable registers
are provided; the ADC waveform and 48 MHz cycle counter are deterministic.
"""
import struct
import sys
from collections import Counter, defaultdict
from pathlib import Path

from unicorn import (Uc, UC_ARCH_ARM, UC_MODE_THUMB, UC_MODE_MCLASS,
                     UC_HOOK_CODE, UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE,
                     UC_PROT_ALL, UC_PROT_READ, UC_PROT_WRITE, UC_PROT_EXEC)
from unicorn.arm_const import (UC_CPU_ARM_CORTEX_M0, UC_ARM_REG_PC,
    UC_ARM_REG_LR, UC_ARM_REG_SP, UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2,
    UC_ARM_REG_R3, UC_ARM_REG_R4, UC_ARM_REG_R5, UC_ARM_REG_R6, UC_ARM_REG_R7,
    UC_ARM_REG_R8, UC_ARM_REG_R9, UC_ARM_REG_R10, UC_ARM_REG_R11, UC_ARM_REG_R12)
from check_diagnostic import read_app

SRAM = 0x20000000
VMA = SRAM + 0x280
STACK_TOP = 0x20003D68  # Fusion v7.0.0 cold-resume entry
STACK_BOTTOM = 0x20002CEC  # resident _ebss
MOCK = 0x08000000
TABLE = MOCK + 0x800
STOP = MOCK + 0x100
SERVICES = ('display_clear', 'status_clear', 'print_bold', 'print_tiny',
    'blit_full', 'blit_status', 'draw_frequency', 'rx_freq', 'beam_get',
    'get_key', 'delay_ms', 'ticks_ms', 'backlight_on', 'bk_read', 'append_u32',
    'audio_path', 'set_af', 'sys_stack_free_now', 'af_capture_open',
    'af_capture_sample', 'af_capture_close', 'cycles_48mhz')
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
# Non-trivial register values reveal accidental changes to unrelated bits.
# DMA and TIM6 deliberately look busy with clocks OFF: don't read them then.
DEFAULT_REGS = {IOPENR: 0x21, AHBENR: 0x80, APBENR1: 0x04000800,
                APBENR2: 0x204, DMA_CCR1: 1, DMA_CCR3: 1, TIM6_CR1: 1,
                ADC_CR2: 0x000e0001, GPIO_MODER: 0xa5a5a1a5, DAC_CR: 0,
                DAC_DHR: 837}
WRITABLE = (APBENR1, GPIO_MODER, DAC_CR, DAC_DHR)


def adc_value(i):
    # Irregular deterministic waveform, with extrema at the final two samples.
    if i == SAMPLES - 2:
        return 79
    if i == SAMPLES - 1:
        return 3941
    return 128 + (i * 149 + (i >> 3) * 53) % 3800


def reference_pcm():
    """Independent IMA ADPCM round-trip, without the app's nibble packing."""
    steps = (7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,50,55,60,66,
        73,80,88,97,107,118,130,143,157,173,190,209,230,253,279,307,337,371,408,
        449,494,544,598,658,724,796,876,963,1060,1166,1282,1411,1552,1707,1878,
        2066,2272,2499,2749,3024,3327,3660,4026,4428,4871,5358,5894,6484,7132,
        7845,8630,9493,10442,11487,12635,13899,15289,16818,18500,20350,22385,
        24623,27086,29794,32767)
    pred = index = 0
    out = []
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
        out.append(max(0, min(4095, (pred + 8) // 16 + 2048)))
    return out


PCM = reference_pcm()
SPAN = f'P-P: {max(map(adc_value, range(SAMPLES))) - min(map(adc_value, range(SAMPLES)))}'


def in_range(addr, n, lo, hi):
    return lo <= addr and addr + n <= hi


class ArmRam:
    def __init__(self, code, offsets, *, keys=None, mode=0, stack=MIN_STACK,
                 bad=None, regs=None, clock_blocked=False, sql=(), step=1000,
                 start_cycle=0, start_ms=0, frozen_ms=False, fault=None,
                 slow_adc=None, bad_adc=None, external=None, api_level=4):
        self.uc = uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS)
        uc.ctl_set_cpu_model(UC_CPU_ARM_CORTEX_M0)
        self.code = code
        self.keys, self.mode, self.stack, self.sql = keys, mode, stack, sql
        self.clock_blocked = clock_blocked
        self.step, self.clock, self.ms = step, start_cycle, start_ms
        self.frozen_ms = frozen_ms
        # (poll, elapsed cycles since first cycles() call, jump); jump=0 freezes.
        # slow_adc / bad_adc are poll numbers, applied at that poll's first sample.
        self.fault, self.slow_adc, self.bad_adc = fault, slow_adc, bad_adc
        self.external = external or {}
        self.baseline = DEFAULT_REGS.copy()
        self.baseline.update(regs or {})
        self.regs = self.baseline.copy()
        # The resident API also snapshots two ADC registers inaccessible to the
        # overlay. Model them by name; no direct app accesses are allowed.
        self.adc_config = {'SQR3': 0x00102382, 'SMPR3': 0x00543210}
        self.initial_adc_config = self.adc_config.copy()
        self.resident_snapshot = None
        self.speaker, self.af = True, FM
        self.calls = Counter()
        self.frames, self.status = [], []
        self.frame = None
        self.events = defaultdict(list)
        self.mmio_reads = []
        self.polls = self.key_reads = self.sample_count = 0
        self.cycle_reads = self.frozen_reads = 0
        self.anchor = None
        self.seen = start_cycle
        self.fault_fired = self.frozen = False
        self.low_sp, self.guard_sp = STACK_TOP, None
        self.returned = False
        self.bad = bad

        uc.mem_map(SRAM, 0x4000, UC_PROT_ALL)
        uc.mem_write(VMA, code)
        uc.mem_map(MOCK, 0x1000, UC_PROT_ALL)
        self.stubs = {MOCK + i * 4: name for i, name in enumerate(SERVICES)}
        for addr in self.stubs:
            uc.mem_write(addr, b'\x70\x47')  # bx lr (hook supplies resident behavior)
        uc.mem_write(STOP, b'\x70\x47')
        assert len(offsets) == len(SERVICES) + 4, 'expected stage-three ABI offsets'
        self.size, *rest = offsets
        fields = rest[:len(SERVICES)]
        self.ch_size, self.mod_off, self.bw_off = rest[len(SERVICES):]
        assert self.size == 408 and self.ch_size == 44
        assert len(set(fields)) == len(fields) and all(4 <= f <= self.size - 4 and f % 4 == 0 for f in fields)
        assert 4 <= self.mod_off < self.ch_size and 4 <= self.bw_off < self.ch_size
        api = bytearray(self.size)
        minimum_size = fields[SERVICES.index('append_u32')] + 4
        struct.pack_into('<BBH', api, 0, 1, api_level, minimum_size)
        for addr, field in zip(self.stubs, fields):
            struct.pack_into('<I', api, field, addr | 1)
        if bad == 'abi':
            api[0] = 2
        if bad == 'api':
            api[1] = 2
        if bad == 'size':
            struct.pack_into('<H', api, 2, minimum_size - 1)
        if bad in SERVICES:
            struct.pack_into('<I', api, fields[SERVICES.index(bad)], 0)
        self.api = bytes(api)
        uc.mem_write(TABLE, self.api)
        uc.mem_protect(MOCK, 0x1000, UC_PROT_READ | UC_PROT_EXEC)
        for page in {addr & ~0xfff for addr in self.regs}:
            uc.mem_map(page, 0x1000, UC_PROT_READ | UC_PROT_WRITE)
        for addr, val in self.regs.items():
            uc.mem_write(addr, struct.pack('<I', val))
        uc.reg_write(UC_ARM_REG_R0, 0 if bad == 'null' else TABLE)
        uc.reg_write(UC_ARM_REG_SP, STACK_TOP)
        uc.reg_write(UC_ARM_REG_LR, STOP | 1)
        self.saved_regs = {reg: 0x12340000 + i for i, reg in enumerate(SAVED)}
        for reg, val in self.saved_regs.items():
            uc.reg_write(reg, val)
        uc.hook_add(UC_HOOK_CODE, self.code_hook)
        uc.hook_add(UC_HOOK_MEM_READ, self.read_hook)
        uc.hook_add(UC_HOOK_MEM_WRITE, self.write_hook)

    def sp(self):
        return self.uc.reg_read(UC_ARM_REG_SP)

    def log(self, kind, *args):
        self.events[self.polls].append((kind, args, self.seen))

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
                in_range(addr, n, STACK_BOTTOM, STACK_TOP) or
                in_range(addr, n, TABLE, TABLE + self.size)):
            return
        assert n == 4 and addr in DEFAULT_REGS, f'unexpected read {addr:#x}/{n}'
        self.check_clock(addr)
        self.mmio_reads.append((self.polls, addr))
        # The model controls readback, including a refused DAC clock enable;
        # mem_write from a Python hook is not an emulated CPU write.
        uc.mem_write(addr, struct.pack('<I', self.regs[addr]))

    def write_hook(self, _uc, _access, addr, n, value, _data):
        # Unicorn's PUSH write hooks can run before SP writeback, so use the
        # pinned stack allocation bounds, not the instantaneous SP here.
        if in_range(addr, n, STACK_BOTTOM, STACK_TOP):
            return
        assert n == 4 and addr in WRITABLE, f'non-stack/forbidden MMIO write {addr:#x}/{n}'
        self.check_clock(addr)
        assert self.resident_snapshot is None, 'app touched MMIO during resident capture'
        self.log('write', addr, value)
        old = self.regs[addr]
        if addr == APBENR1:
            assert not ((old ^ value) & ~DACEN), 'changed unrelated RCC bits'
            if self.clock_blocked:
                return
        elif addr == GPIO_MODER:
            assert not self.speaker and not ((old ^ value) & ~PA4_MASK)
        elif addr == DAC_CR:
            assert not self.speaker and value in (0, 1), 'unexpected DAC control'
        elif addr == DAC_DHR:
            assert 0 <= value <= 4095
            if self.speaker:
                assert self.af == MUTE and self.regs[DAC_CR] == 1
        self.regs[addr] = value

    def c_string(self, addr):
        result = bytearray()
        for p in range(addr, addr + 80):
            assert (in_range(p, 1, VMA, VMA + len(self.code)) or
                    in_range(p, 1, self.sp(), STACK_TOP)), f'bad string pointer {p:#x}'
            ch = self.uc.mem_read(p, 1)[0]
            if not ch:
                return result.decode('ascii')
            result.append(ch)
        raise AssertionError('unterminated display text')

    def stack_write(self, addr, data):
        assert in_range(addr, len(data), self.sp(), STACK_TOP)
        self.uc.mem_write(addr, bytes(data))

    def restored(self):
        assert self.regs == self.baseline, 'MMIO not restored at UI boundary'
        assert self.adc_config == self.initial_adc_config, 'resident ADC snapshot not restored'
        assert self.resident_snapshot is None, 'resident capture left open'

    def code_hook(self, uc, addr, n, _data):
        sp = self.sp()
        self.low_sp = min(sp, self.low_sp)
        assert STACK_BOTTOM <= sp <= STACK_TOP, f'unsafe SP {sp:#x}'
        if self.guard_sp is None or self.stack < MIN_STACK:
            assert STACK_TOP - sp <= 512, 'large frame allocated before passing stack guard'
        elif self.guard_sp is not None:
            assert sp >= self.guard_sp - self.stack, 'exceeded reported stack space'
        if addr == STOP:
            assert sp == STACK_TOP, 'entry did not restore SP'
            assert all(uc.reg_read(r) == v for r, v in self.saved_regs.items()), 'callee-saved register corrupted'
            self.returned = True
            uc.emu_stop()
            return
        if in_range(addr, n, VMA, VMA + len(self.code)):
            return
        assert addr in self.stubs, f'unexpected execution {addr:#x}'
        assert sp % 8 == 0, 'misaligned public API call'
        name = self.stubs[addr]
        self.calls[name] += 1
        r0, r1, r2, r3 = (uc.reg_read(r) for r in ARGS)
        ret = self.api_call(name, r0, r1, r2, r3)
        uc.reg_write(UC_ARM_REG_R0, ret & MASK32)
        for r in ARGS[1:] + (UC_ARM_REG_R12,):
            uc.reg_write(r, 0xa5a5a5a5)  # all caller-saved arguments are volatile

    def api_call(self, name, r0, r1, r2, r3):
        if name not in ('backlight_on', 'status_clear', 'print_tiny', 'blit_status',
                        'sys_stack_free_now', 'display_clear', 'print_bold',
                        'blit_full', 'delay_ms'):
            assert self.guard_sp is not None and self.stack >= MIN_STACK
        if name == 'sys_stack_free_now':
            assert self.calls[name] == 1 and self.calls['blit_status'] == 1
            self.guard_sp = self.sp()
            return self.stack
        if name == 'display_clear':
            assert self.frame is None
            self.restored()
            self.frame = {}
        elif name == 'print_bold':
            text = self.c_string(r0)
            assert self.frame is not None and r3 in (2, 3, 4) and r3 not in self.frame
            assert r1 < 128 and r2 < 128
            assert len(text) * 7 <= (r2-r1+1 if r2 > r1 else 128-r1)
            self.frame[r3] = text
        elif name == 'print_tiny':
            text = self.c_string(r0)
            assert r1 == 2 and r3 in (0, 1) and r1 + 4*len(text) <= 128
            assert struct.unpack('<I', self.uc.mem_read(self.sp(), 4))[0] == 1
            if r3:
                assert r2 == 0 and text == 'VFO REC T3  RAM ONLY'
                self.status.append(text)
            else:
                assert self.frame is not None
                assert (r2, text) in ((41, 'F:Record MENU:Play'), (49, 'EXIT:Main  RAM only'))
        elif name == 'blit_full':
            assert self.frame is not None and 3 in self.frame
            if self.stack >= MIN_STACK:
                assert self.frame.keys() == {2, 3, 4}
                assert self.frame[2] == ('FM  RAM 0.512s' if self.mode == 0 else 'FM ONLY')
            self.frames.append((self.polls, self.frame[3], self.frame.get(4)))
            self.frame = None
        elif name == 'blit_status':
            assert self.calls['status_clear'] == 1 and len(self.status) == 1
        elif name == 'beam_get':
            ch = bytearray(self.ch_size)
            struct.pack_into('<I', ch, 0, 14551000)  # not the displayed RX frequency
            ch[self.mod_off], ch[self.bw_off] = self.mode, 1
            self.stack_write(r0, ch)
        elif name == 'rx_freq':
            return 14550000
        elif name == 'draw_frequency':
            assert self.frame is not None and (r0, r1, r2) == (14550000, 0, 0)
        elif name == 'get_key':
            self.restored()
            assert self.key_reads <= MAX_POLLS
            i = self.key_reads
            self.key_reads += 1
            if i in self.external:  # new resident ownership between actions
                self.baseline.update(self.external[i])
                self.regs.update(self.external[i])
            if self.keys is not None:
                assert i < len(self.keys), 'polled after scripted EXIT'
                return self.keys[i]
            return NONE
        elif name == 'bk_read':
            assert r0 == 0x0c and self.calls[name] == self.polls + 1
            return self.sql[self.polls] if self.polls < len(self.sql) else 1
        elif name == 'ticks_ms':
            return self.ms
        elif name == 'delay_ms':
            self.clock += r0 * CYCLES_PER_MS
            if not self.frozen_ms:
                self.ms = (self.ms + r0) & MASK32
            if r0 == POLL_MS:
                self.restored()
                assert self.polls < MAX_POLLS and self.calls['bk_read'] == self.polls + 1
                self.polls += 1
                self.cycle_reads = 0
                self.anchor = None
                self.fault_fired = self.frozen = False
            else:
                assert r0 in (5, 50, 1500)
                self.log('delay', r0)
        elif name == 'append_u32':
            data = str(r1).encode('ascii')
            self.stack_write(r0, data)  # resident does not append NUL
            return r0 + len(data)
        elif name == 'audio_path':
            assert self.mode == 0 and r0 in (0, 1)
            if r0:
                assert self.resident_snapshot is None and self.af == MUTE
                assert self.regs[DAC_CR] == 1 and self.regs[DAC_DHR] == 2048
                assert self.regs[GPIO_MODER] & PA4_MASK == PA4_MASK
            self.speaker = bool(r0)
            self.log('path', r0)
        elif name == 'set_af':
            assert self.mode == 0 and not self.speaker
            assert r0 == MUTE or (r0 == FM and self.resident_snapshot is not None)
            self.af = r0
            self.log('af', r0)
        elif name == 'af_capture_open':
            assert self.mode == 0 and not self.speaker and self.resident_snapshot is None
            assert self.regs[APBENR1] & DACEN and self.regs[DAC_CR] == 0
            assert self.regs[ADC_CR2] & 0x000e0903 == 0x000e0001
            self.resident_snapshot = ({r: self.regs[r] for r in WRITABLE}, self.adc_config.copy())
            self.regs[GPIO_MODER] |= PA4_MASK
            self.regs[DAC_CR], self.regs[DAC_DHR] = 3, 2048  # EN1 | BOFF1; bias PA4
            self.adc_config.update(SQR3=4, SMPR3=0x00001234)
            self.sample_count = 0
            self.log('open')
        elif name == 'af_capture_sample':
            assert self.resident_snapshot is not None and not self.speaker and self.af == FM
            assert self.regs[DAC_CR] == 3 and self.regs[DAC_DHR] == 2048
            assert self.adc_config['SQR3'] == 4 and self.sample_count < SAMPLES
            i = self.sample_count
            self.sample_count += 1
            v = 4096 if self.bad_adc == self.polls and i == 0 else adc_value(i)
            self.log('sample', i, v)
            if self.slow_adc == self.polls and i == 0:
                self.clock += PERIOD
            return v
        elif name == 'af_capture_close':
            assert self.resident_snapshot is not None and not self.speaker and self.af == MUTE
            self.log('close')
            regs, adc = self.resident_snapshot
            self.regs.update(regs)
            self.adc_config = adc
            self.resident_snapshot = None
        elif name == 'cycles_48mhz':
            assert self.resident_snapshot is not None or (self.speaker and self.regs[DAC_CR] == 1)
            assert self.cycle_reads < 100000, 'unbounded cycle-counter spin'
            self.cycle_reads += 1
            if self.anchor is None:
                self.anchor = self.seen = self.clock
                self.log('anchor')
            if self.fault and self.fault[0] == self.polls and not self.fault_fired:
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
            return self.seen
        else:
            assert name in ('backlight_on', 'status_clear'), f'unmocked callback {name}'
        return 0

    def execute(self):
        self.uc.emu_start(VMA | 1, 0, count=10000000)
        assert self.returned, f'no clean return, PC={self.uc.reg_read(UC_ARM_REG_PC):#x}'
        assert bytes(self.uc.mem_read(VMA, len(self.code))) == self.code, 'overlay modified'
        assert bytes(self.uc.mem_read(TABLE, self.size)) == self.api, 'resident API table modified'
        assert self.frame is None
        self.restored()
        if self.bad:
            assert not self.calls and not self.mmio_reads and not self.events
        else:
            assert self.calls['sys_stack_free_now'] == self.calls['blit_status'] == 1
            assert self.calls['backlight_on'] == self.calls['status_clear'] == 1
            if self.stack >= MIN_STACK:
                assert self.calls['beam_get'] == self.calls['rx_freq'] == 1
                assert self.calls['bk_read'] == self.polls
                if self.keys is not None:
                    assert self.key_reads == len(self.keys)
        return self

    def expect_no_audio(self):
        assert not self.events and not self.mmio_reads and self.speaker and self.af == FM

    def expect_quiet(self):
        assert not self.speaker and self.af == MUTE

    def consume(self, poll):
        """Consume an action's exact sequence, including the ordered restoration."""
        assert poll in self.events, f'missing action at poll {poll}'
        events = iter(self.events.pop(poll))

        def take(kind, *args):
            e = next(events, None)
            assert e is not None and e[:2] == (kind, args), f'poll {poll}: got {e}, expected {(kind, args)}'
            return e[2]

        def finish():
            assert next(events, None) is None, f'extra events at poll {poll}'
        return take, finish

    def expect_claim(self, take):
        if not self.baseline[APBENR1] & DACEN:
            take('write', APBENR1, self.baseline[APBENR1] | DACEN)

    def expect_release(self, take):
        take('write', DAC_CR, 0)
        take('write', DAC_DHR, self.baseline[DAC_DHR])
        take('write', GPIO_MODER, self.baseline[GPIO_MODER])
        if not self.baseline[APBENR1] & DACEN:
            take('write', APBENR1, self.baseline[APBENR1])

    def expect_capture(self, poll, count=SAMPLES, *, invalid=False, first_late=0):
        take, finish = self.consume(poll)
        self.expect_claim(take)
        take('path', 0)
        take('open')
        take('af', FM)
        take('delay', 50)
        anchor = take('anchor')
        for i in range(count):
            t = take('sample', i, 4096 if invalid and i == 0 else adc_value(i))
            assert t - anchor == (i + 1) * PERIOD + (first_late if i == 0 else 0)
        take('af', MUTE)
        take('close')
        self.expect_release(take)
        finish()
        return anchor

    def expect_play(self, poll, count=SAMPLES, *, first_late=0, end_at=None):
        take, finish = self.consume(poll)
        self.expect_claim(take)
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
        for i in range(count):
            t = take('write', DAC_DHR, PCM[i])
            assert t - anchor == (i + 1) * PERIOD + (first_late if i == 0 else 0)
        end = take('path', 0)
        assert end - anchor == ((SAMPLES + 1) * PERIOD if end_at is None else end_at)
        take('write', DAC_DHR, 2048)
        self.expect_release(take)
        finish()
        return anchor


def main():
    code = read_app(sys.argv[1], 3)
    data = Path(sys.argv[2]).read_bytes()
    offsets = struct.unpack('<' + 'H' * (len(data)//2), data)
    results = []

    def run(label, **kwargs):
        try:
            m = ArmRam(code, offsets, **kwargs).execute()
        except Exception:
            print(f'test_arm_ram: {label} failed', file=sys.stderr)
            raise
        results.append(m)
        return m

    for bad in ('null', 'abi', 'api', 'size') + SERVICES:
        m = run(f'bad API: {bad}', bad=bad)
        m.expect_no_audio()
    for stack in (0, MIN_STACK - 1):
        m = run(f'low stack: {stack}', stack=stack)
        assert m.frames == [(0, 'LOW STACK', None)] and not m.key_reads
        assert not m.calls['beam_get'] and not m.calls['rx_freq'] and not m.mmio_reads
        take, finish = m.consume(0)
        take('delay', 1500)
        finish()
        m.expect_no_audio()
    m = run('minimum stack / API level 3 / immediate EXIT', keys=(EXIT,), api_level=3)
    assert not m.frames and not m.calls['ticks_ms']
    m.expect_no_audio()

    m = run('held F at entry, unrecorded MENU, PTT, SQL changes',
            keys=(F, F, F, NONE, MENU, MENU, PTT, EXIT), sql=(3, 3, 1))
    assert m.frames == [(0, 'READY', 'SQL: CLOSED'), (0, 'READY', 'SQL: OPEN'),
                        (2, 'READY', 'SQL: CLOSED')]
    m.expect_no_audio()
    script = (NONE, F, NONE, MENU, EXIT)
    for mode in (1, 2, 3, 255):
        m = run(f'unsupported modulation {mode}', mode=mode, keys=script)
        assert m.frames == [(0, 'FM REQUIRED', 'SQL: CLOSED')]
        m.expect_no_audio()
    for frozen in (False, True):
        m = run(f'idle tick wrap / frozen={frozen}', start_ms=0xffffff9b, frozen_ms=frozen)
        assert m.polls == MAX_POLLS and m.key_reads == MAX_POLLS + 1
        assert m.frames == [(0, 'READY', 'SQL: CLOSED')]
        m.expect_no_audio()

    # Complete capture and playback twice: hold both keys to check edge-triggering.
    # Active clocks with idle DMA/TIM6 are permitted; preserve pre-enabled DAC clock.
    # An exactly MAX_LATE playback slot is accepted, without shifting later slots.
    active_idle = {AHBENR: DEFAULT_REGS[AHBENR] | 1,
                   APBENR1: DEFAULT_REGS[APBENR1] | DACEN | 16,
                   DMA_CCR1: 0x20, DMA_CCR3: 0x80, TIM6_CR1: 0x10,
                   GPIO_MODER: 0x12345278, DAC_DHR: 3671}
    m = run('record + two exact replays with held keys',
            keys=(NONE, F, F, NONE, MENU, MENU, NONE, MENU, EXIT),
            regs=active_idle, fault=(3, PERIOD, MAX_LATE))
    assert m.frames == [(0, 'READY', 'SQL: CLOSED'), (0, 'RECORDING...', 'SQL: CLOSED'),
        (0, 'REC OK / MENU', SPAN), (3, 'PLAYING...', SPAN), (3, 'PLAY OK', SPAN),
        (6, 'PLAYING...', SPAN), (6, 'PLAY OK', SPAN)]
    m.expect_capture(0)
    m.expect_play(3, first_late=MAX_LATE)
    m.expect_play(6)
    assert not m.events
    m.expect_quiet()

    # Cross uint32 wrap during both capture and replay in separate runs. Also
    # exercises enabling and restoring a previously gated DAC clock.
    for wrap_play in (False, True):
        step = 500
        near_wrap = MASK32 - 2500
        between_anchors = SAMPLES * PERIOD + 2 * step + (2 * POLL_MS + 10) * CYCLES_PER_MS
        start = near_wrap - 50 * CYCLES_PER_MS - (between_anchors if wrap_play else 0)
        m = run(f'cycle wrap: playback={wrap_play}', keys=script, step=step, start_cycle=start)
        assert m.frames[-1] == (2, 'PLAY OK', SPAN)
        a = m.expect_capture(0)
        b = m.expect_play(2)
        assert (b if wrap_play else a) == near_wrap
        assert not m.events
        m.expect_quiet()

    for label, kwargs, count, invalid in (
            ('frozen capture', dict(fault=(0, 500, 0)), 0, False),
            ('late capture', dict(fault=(0, 2*PERIOD, MAX_LATE+500)), 1, False),
            ('ADC conversion overrun', dict(slow_adc=0), 1, False),
            ('invalid ADC sample', dict(bad_adc=0), 1, True)):
        m = run(label, keys=script, step=500, **kwargs)
        assert m.frames[-1] == (0, 'REC FAILED', 'SQL: CLOSED') and len(m.frames) == 3
        m.expect_capture(0, count, invalid=invalid)
        assert m.frozen_reads == (20000 if label == 'frozen capture' else 0)
        assert not m.events  # MENU cannot play an invalid/partial clip.
        m.expect_quiet()

    last = SAMPLES * PERIOD
    for label, at, jump, count in (
            ('frozen playback', 500, 0, 0),
            ('late playback', 2*PERIOD, MAX_LATE+500, 1),
            ('frozen final hold', last+500, 0, SAMPLES),
            ('late final hold', last+PERIOD, MAX_LATE+500, SAMPLES)):
        m = run(label, keys=script, step=500, fault=(2, at, jump))
        assert m.frames[-1] == (2, 'PLAY FAILED', SPAN)
        m.expect_capture(0)
        m.expect_play(2, count, end_at=at+jump)
        assert m.frozen_reads == (20000 if jump == 0 else 0)
        assert not m.events
        m.expect_quiet()

    # A failed re-record must discard the old good clip, even if one sample was read.
    m = run('failed re-record invalidates old clip', bad_adc=2,
            keys=(NONE, F, NONE, F, NONE, MENU, EXIT))
    assert m.frames[-1] == (2, 'REC FAILED', 'SQL: CLOSED') and len(m.frames) == 5
    m.expect_capture(0)
    m.expect_capture(2, 1, invalid=True)
    assert not m.events
    m.expect_quiet()

    # Each ownership refusal occurs before any AF/speaker changes or capture.
    # If the attempt temporarily enables the DAC clock, it must restore it.
    for label, regs, blocked, clock_writes in (
            ('GPIO clock off', {IOPENR: 0x20}, False, ()),
            ('ADC clock off', {APBENR2: 4}, False, ()),
            ('ADC off', {ADC_CR2: 0x000e0000}, False, ()),
            ('ADC DMA active', {ADC_CR2: 0x000e0101}, False, ()),
            ('ADC continuous', {ADC_CR2: 0x000e0003}, False, ()),
            ('DMA channel 1 active', {AHBENR: 0x81, DMA_CCR3: 0}, False, ()),
            ('DMA channel 3 active', {AHBENR: 0x81, DMA_CCR1: 0}, False, ()),
            ('TIM6 active', {APBENR1: DEFAULT_REGS[APBENR1] | 16}, False, ()),
            ('DAC enabled, clock initially gated', {DAC_CR: 1}, False, (True, False)),
            ('DAC busy without EN1', {DAC_CR: 2, APBENR1: DEFAULT_REGS[APBENR1] | DACEN}, False, ()),
            ('DAC clock enable refused', {}, True, (True,))):
        m = run(label, keys=script, regs=regs, clock_blocked=blocked)
        assert m.frames[-1] == (0, 'REC FAILED', 'SQL: CLOSED') and len(m.frames) == 3
        assert m.mmio_reads and m.speaker and m.af == FM
        if clock_writes:
            take, finish = m.consume(0)
            for enabled in clock_writes:
                take('write', APBENR1, DEFAULT_REGS[APBENR1] | (DACEN if enabled else 0))
            finish()
        assert not m.events

    # Playback independently rechecks ownership, even for a valid captured clip.
    m = run('new owner before playback', keys=script, external={3: {DMA_CCR1: 1, AHBENR: 0x81}})
    assert m.frames[-1] == (2, 'PLAY FAILED', SPAN)
    m.expect_capture(0)
    assert not m.events and (2, DMA_CCR1) in m.mmio_reads
    m.expect_quiet()

    print(f'test_arm_ram T3: {len(results)} cases, clean Thumb return, approved API/MMIO only, '
          f'no non-stack SRAM writes, exact 4096-sample capture/replays and cleanup, '
          f'max app stack {max(STACK_TOP - m.low_sp for m in results)} B')


if __name__ == '__main__':
    main()
