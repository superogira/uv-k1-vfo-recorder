#!/usr/bin/env python3
"""Run the packaged T4/T4A Thumb entry with a read-only synthetic Fusion API.

The external flash is accessible only through sys_storage_read. No MMIO, host
service or other resident service is mapped; this is not a real radio emulator.
Usage: test_arm_slots.py APP ABI_OFFSETS [4|4a]
"""
import struct
import sys
import zlib
from dataclasses import dataclass, field
from pathlib import Path

from unicorn import (Uc, UC_ARCH_ARM, UC_MODE_THUMB, UC_MODE_MCLASS,
                     UC_HOOK_CODE, UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE,
                     UC_PROT_ALL, UC_PROT_READ, UC_PROT_EXEC)
from unicorn.arm_const import (UC_CPU_ARM_CORTEX_M0, UC_ARM_REG_PC,
    UC_ARM_REG_LR, UC_ARM_REG_SP, UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2,
    UC_ARM_REG_R3, UC_ARM_REG_R4, UC_ARM_REG_R5, UC_ARM_REG_R6, UC_ARM_REG_R7,
    UC_ARM_REG_R8, UC_ARM_REG_R9, UC_ARM_REG_R10, UC_ARM_REG_R11, UC_ARM_REG_R12)
from check_diagnostic import read_app

SRAM = 0x20000000
VMA = SRAM + 0x280
STACK_TOP = 0x20003D68  # Fusion v7.0.0 cold-resume app entry
STACK_BOTTOM = 0x20002CEC  # resident _ebss
MOCK = 0x08000000
TABLE = MOCK + 0x800
STOP = MOCK + 0x100
SERVICES = ('display_clear', 'status_clear', 'print_bold', 'print_tiny',
    'blit_full', 'blit_status', 'get_key', 'delay_ms', 'ticks_ms',
    'backlight_on', 'sys_storage_read')
REC_SERVICES = SERVICES + ('sys_stack_free_now',)
MIN_STACK = 3456
# The ordinary survey needs only a small frame plus its 256-byte buffer.
# The 2048-byte clip must not be allocated before the optional guard succeeds.
SURVEY_STACK_LIMIT = 512
ARGS = (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3)
SAVED = (UC_ARM_REG_R4, UC_ARM_REG_R5, UC_ARM_REG_R6, UC_ARM_REG_R7,
         UC_ARM_REG_R8, UC_ARM_REG_R9, UC_ARM_REG_R10, UC_ARM_REG_R11)
NONE, MENU, EXIT, F, PTT = 19, 10, 13, 15, 16
MASK32 = 0xffffffff
BLOCK_SIZE = 256
ERASED = b'\xff' * BLOCK_SIZE
ZERO = bytes(BLOCK_SIZE)
# Physical Fusion slots 1--4, deliberately not logical slot-relative addresses.
SLOTS = ((0x040000, 0x060000), (0x060000, 0x080000),
         (0x080000, 0x0a0000), (0x0a0000, 0x0c0000))
READS_PER_SURVEY = 2048
POLL_MS, MAX_POLLS = 40, 1500


def in_range(addr, n, lo, hi):
    return lo <= addr and addr + n <= hi


def block(data, offset=0):
    assert 0 <= offset <= BLOCK_SIZE - len(data)
    return ERASED[:offset] + data + ERASED[offset + len(data):]


def header(*, magic=b'FMB1', version=1, flags=1, size=1):
    # The survey recognizes only a plausible header, not a verified image.
    return block(struct.pack('<4sHBBI', magic, version, flags, 0xff, size))


@dataclass
class Survey:
    rows: tuple  # manually specified (classification, non-FF sector count) for each slot
    blocks: dict = field(default_factory=dict)
    # Each physical block's mock read payload (default all FF). A short or
    # empty payload simulates a void-return resident API's partial/no-copy read.
    stack_free: int | None = None  # expect the optional guard only after S3's survey
    record_reads: tuple = ()      # exact follow-up t5_load trace, if any

    def events(self):
        assert not self.record_reads or (self.stack_free is not None and self.stack_free >= MIN_STACK)
        assert len(self.rows) == len(SLOTS)
        assert all(addr % BLOCK_SIZE == 0 and SLOTS[0][0] <= addr < SLOTS[-1][1]
                   and len(data) <= BLOCK_SIZE for addr, data in self.blocks.items())
        yield ('display_clear',)
        yield ('print_bold', 'SCANNING 1-4', 0, 127, 0)
        yield ('blit_full',)
        for slot, ((base, end), (kind, count)) in enumerate(zip(SLOTS, self.rows), 1):
            for addr in range(base, end, BLOCK_SIZE):
                yield ('sys_storage_read', addr, self.blocks.get(addr, ERASED), ZERO)
            if slot == 3 and self.stack_free is not None:
                assert (kind, count) in (('DIRTY', 1), ('REC', 1))
                yield ('sys_stack_free_now', self.stack_free)
                yield from self.record_reads
            yield ('print_bold', f'S{slot} {kind:<8}{count:02d}/32', 0, 0, slot)
            yield ('blit_full',)
        yield ('print_bold', 'NON-FF SECTORS    ', 0, 0, 0)
        yield ('print_tiny', 'MENU:Rescan EXIT:Main', 2, 41, 0, 1)
        yield ('print_tiny', 'BLANK is not reserved', 2, 49, 0, 1)
        yield ('blit_full',)


def transcript(keys, surveys, timeout_tick, stage):
    """Expected API trace, with surveys explicitly assigned to key-read indices.

    Between the SCANNING frame and final result frame the only permitted calls
    are the exact storage reads and progress display calls in Survey.events().
    """
    yield ('backlight_on',)
    yield ('status_clear',)
    yield ('print_tiny', f'VFO REC T{stage.upper()}  READ ONLY', 2, 0, 1, 1)
    yield ('blit_status',)
    for i, key in enumerate(keys):
        if i == 1:
            yield ('ticks_ms',)  # timeout origin, after initial survey
        if i:
            yield ('ticks_ms',)
        yield ('get_key', key)
        if i in surveys:
            yield from surveys[i].events()
        if i and key != EXIT:
            yield ('delay_ms', POLL_MS)
    if timeout_tick:
        yield ('ticks_ms',)  # elapsed-time limit reached before next key poll


class ArmSlots:
    def __init__(self, code, offsets, *, stage='4', keys=(EXIT,), surveys=None, bad=None,
                 api_level=4, full_size=False, api_size=None, stack_callback=True,
                 start_ms=0, frozen_ms=False, delay_jump=None, timeout_tick=False):
        self.uc = uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS)
        uc.ctl_set_cpu_model(UC_CPU_ARM_CORTEX_M0)
        self.code, self.bad, self.stage = code, bad, stage
        self.guard_sp, self.stack_free = None, 0
        self.guard_calls = 0
        self.ms, self.frozen_ms = start_ms, frozen_ms
        self.delay_jump = delay_jump or {}
        self.reads = self.polls = self.delays = self.tick_reads = 0
        self.low_sp, self.returned = STACK_TOP, False
        surveys = surveys or {}
        assert set(surveys) <= set(range(len(keys)))
        self.expected_reads = sum(READS_PER_SURVEY + len(s.record_reads) for s in surveys.values())
        self.expected_guards = sum(s.stack_free is not None for s in surveys.values())
        self.events = iter(()) if bad else transcript(keys, surveys, timeout_tick, stage)

        uc.mem_map(SRAM, 0x4000, UC_PROT_ALL)
        uc.mem_write(VMA, code)
        # Uninitialized stack data must never accidentally resemble an erased block.
        uc.mem_write(STACK_BOTTOM, b'\xa5' * (STACK_TOP - STACK_BOTTOM))
        uc.mem_map(MOCK, 0x1000, UC_PROT_ALL)
        services = REC_SERVICES if stage == '4a' else SERVICES
        self.stubs = {MOCK + i * 4: name for i, name in enumerate(services)}
        for addr in (*self.stubs, STOP):
            uc.mem_write(addr, b'\x70\x47')  # bx lr, callback body supplied by hook
        assert len(offsets) == len(services) + 1, 'expected T4/T4A ABI offsets (no beam metadata)'
        self.size, *fields = offsets
        assert self.size == 408
        assert len(set(fields)) == len(fields)
        assert all(4 <= f <= self.size - 4 and f % 4 == 0 for f in fields)
        minimum_size = fields[len(SERVICES) - 1] + 4  # through sys_storage_read, inclusive
        assert minimum_size == max(fields[:len(SERVICES)]) + 4
        if stage == '4a':
            assert fields[-1] == minimum_size, 'sys_stack_free_now must follow sys_storage_read'
        self.api_size = self.size if full_size else minimum_size
        if api_size is not None:
            self.api_size = api_size
        abi = 2 if bad == 'abi' else 1
        if bad == 'api':
            api_level = 2
        if bad == 'size':
            self.api_size = minimum_size - 1
        api = bytearray(self.size)
        struct.pack_into('<BBH', api, 0, abi, api_level, self.api_size)
        for addr, off in zip(self.stubs, fields):
            name = self.stubs[addr]
            if name != bad and (name != 'sys_stack_free_now' or stack_callback):
                # Keep a non-NULL optional pointer even past the advertised
                # size: blindly reading it must fault in read_hook.
                struct.pack_into('<I', api, off, addr | 1)
        self.api = bytes(api)
        uc.mem_write(TABLE, self.api)
        uc.mem_protect(MOCK, 0x1000, UC_PROT_READ | UC_PROT_EXEC)
        uc.reg_write(UC_ARM_REG_R0, 0 if bad == 'null' else TABLE)
        uc.reg_write(UC_ARM_REG_SP, STACK_TOP)
        uc.reg_write(UC_ARM_REG_LR, STOP | 1)
        self.saved = {reg: 0x12345670 + i for i, reg in enumerate(SAVED)}
        for reg, val in self.saved.items():
            uc.reg_write(reg, val)
        uc.hook_add(UC_HOOK_CODE, self.code_hook)
        uc.hook_add(UC_HOOK_MEM_READ, self.read_hook)
        uc.hook_add(UC_HOOK_MEM_WRITE, self.write_hook)

    def stack_floor(self):
        if self.stage == '4':
            return STACK_BOTTOM
        if self.guard_sp is None or self.stack_free < MIN_STACK:
            return STACK_TOP - SURVEY_STACK_LIMIT
        return max(STACK_BOTTOM, self.guard_sp - self.stack_free)

    def read_hook(self, _uc, _access, addr, n, _value, _data):
        assert (in_range(addr, n, VMA, VMA + len(self.code)) or
                in_range(addr, n, self.stack_floor(), STACK_TOP) or
                in_range(addr, n, TABLE, TABLE + self.api_size)), f'forbidden read {addr:#x}/{n}'

    def write_hook(self, _uc, _access, addr, n, _value, _data):
        # PUSH can trigger hooks before SP writeback. Only the pinned app stack
        # allocation is writable, never the overlay, resident RAM or MMIO.
        assert in_range(addr, n, self.stack_floor(), STACK_TOP), f'non-stack/unguarded write {addr:#x}/{n}'

    def c_string(self, addr, sp):
        text = bytearray()
        for p in range(addr, addr + 80):
            assert (in_range(p, 1, VMA, VMA + len(self.code)) or
                    in_range(p, 1, sp, STACK_TOP)), f'bad display pointer {p:#x}'
            b = self.uc.mem_read(p, 1)[0]
            if not b:
                return text.decode('ascii')
            text.append(b)
        raise AssertionError('unterminated display text')

    def code_hook(self, uc, addr, n, _data):
        sp = uc.reg_read(UC_ARM_REG_SP)
        self.low_sp = min(sp, self.low_sp)
        assert self.stack_floor() <= sp <= STACK_TOP, f'unsafe SP {sp:#x}'
        if addr == STOP:
            assert sp == STACK_TOP, 'entry did not restore SP'
            assert all(uc.reg_read(r) == v for r, v in self.saved.items()), 'callee-saved register corrupted'
            self.returned = True
            uc.emu_stop()
            return
        if in_range(addr, n, VMA, VMA + len(self.code)):
            return
        assert addr in self.stubs, f'unexpected execution {addr:#x}'
        assert sp % 8 == 0, 'misaligned public API call'
        name = self.stubs[addr]
        event = next(self.events, None)
        assert event is not None and event[0] == name, (
            f'callback {name}, expected {None if event is None else event[0]} after {self.reads} reads')
        r0, r1, r2, r3 = (uc.reg_read(r) for r in ARGS)
        ret = 0
        if name == 'sys_storage_read':
            _, physical, payload, prefill = event
            assert (r0, r2) == (physical, BLOCK_SIZE), (
                f'read {r0:#x}/{r2}, expected {physical:#x}/{BLOCK_SIZE}')
            assert r1 % 4 == 0 and in_range(r1, r2, sp, STACK_TOP), f'unsafe read buffer {r1:#x}'
            assert bytes(uc.mem_read(r1, r2)) == prefill, f'incorrect read prefill at {r0:#x}'
            # Python mem_write bypasses CPU memory hooks: check the complete
            # destination above ourselves, and leave the uncopied bytes alone.
            if payload:
                uc.mem_write(r1, payload)
            self.reads += 1
        elif name == 'sys_stack_free_now':
            assert self.guard_sp is None and STACK_TOP - sp <= SURVEY_STACK_LIMIT, 'large frame before guard'
            self.guard_sp, self.stack_free = sp, event[1]
            self.guard_calls += 1
            ret = self.stack_free
        elif name == 'print_bold':
            text = self.c_string(r0, sp)
            assert (name, text, r1, r2, r3) == event, f'unexpected bold text/position: {text!r}'
            assert r1 < 128 and r2 < 128 and r3 < 7
            assert len(text) * 7 <= (r2 - r1 + 1 if r2 > r1 else 128 - r1)
            if r3 == 3:  # S3 result is drawn only after the verification frame unwinds.
                self.guard_sp, self.stack_free = None, 0
                assert sp >= self.stack_floor(), 'verification frame still allocated at row display'
        elif name == 'print_tiny':
            text = self.c_string(r0, sp)
            fill, = struct.unpack('<I', uc.mem_read(sp, 4))
            assert (name, text, r1, r2, r3, fill) == event, f'unexpected tiny text/position: {text!r}'
            assert r1 + 4 * len(text) <= 128 and r2 <= (2 if r3 else 50)
        elif name == 'get_key':
            ret = event[1]
            self.polls += 1
        elif name == 'delay_ms':
            assert (name, r0) == event
            self.delays += 1
            if not self.frozen_ms:
                self.ms = (self.ms + r0 + self.delay_jump.get(self.delays, 0)) & MASK32
        elif name == 'ticks_ms':
            self.tick_reads += 1
            ret = self.ms
        else:
            assert event == (name,), f'unexpected callback arguments: {event}'
        uc.reg_write(UC_ARM_REG_R0, ret & MASK32)
        for r in ARGS[1:] + (UC_ARM_REG_R12,):
            uc.reg_write(r, 0xa5a5a5a5)  # caller-saved registers are volatile

    def execute(self):
        self.uc.emu_start(VMA | 1, 0, count=10000000)
        assert self.returned, f'no clean return, PC={self.uc.reg_read(UC_ARM_REG_PC):#x}'
        missing = next(self.events, None)
        assert missing is None, f'returned before expected callback {missing[0]}'
        assert self.reads == (0 if self.bad else self.expected_reads)
        assert self.guard_calls == (0 if self.bad else self.expected_guards)
        assert self.guard_sp is None
        assert bytes(self.uc.mem_read(VMA, len(self.code))) == self.code, 'overlay modified'
        assert bytes(self.uc.mem_read(TABLE, self.size)) == self.api, 'resident API table modified'
        return self


# T5 on-flash geometry. These addresses are physical, not slot-relative.
MARK_A, MARK_B, MARK_END = 0x100000, 0x101000, 0x102000
S3, S3_END = SLOTS[2]
META, PAYLOAD, COMMIT = 0x081000, 0x081100, 0x081900
FREQ_MAX = 130000000  # exclusive, as in T5B (10 Hz units)


def marker(generation=0, slot=2, bank=3):
    head = struct.pack('<4sIIIBBBB', b'FMP3', generation, 0x1d800, 0x89abcdef,
                       slot, slot ^ 255, bank, bank ^ 255)
    return block(head + struct.pack('<I', zlib.crc32(head)))


class Record:
    """Synthetic committed record and explicitly bounded load transcript.

    Scan and load see the same sparse flash, except intentionally injected
    load-only transfer faults. Expected stop points/labels are supplied by
    each test, not inferred by implementing t5_load again in Python.
    """
    def __init__(self, *, freq=14552500, first=None, second=ERASED):
        # Nontrivial data, with a zero final byte on each page: a short first
        # read can coincide with the correct CRC but the inverse-prefilled
        # verification read must detect the same missing byte.
        clip = bytes((i ^ (i >> 8)) & 255 if i % BLOCK_SIZE != 255 else 0
                     for i in range(2048))
        head = struct.pack('<4s8I', b'VR51', 1, 4096, 8000, len(clip), freq,
                           4095, 0, zlib.crc32(clip))
        self.blocks = {META: block(head + struct.pack('<I', zlib.crc32(head))),
                       COMMIT: block(b'\xa5'), MARK_A: marker() if first is None else first,
                       MARK_B: second}
        self.blocks.update({PAYLOAD + i: clip[i:i + BLOCK_SIZE]
                            for i in range(0, len(clip), BLOCK_SIZE)})
        self.second_valid = second != ERASED
        self.faults = {}  # (physical block, 1-based load read number) -> partial response

    def page(self, addr):
        return self.blocks.get(addr, ERASED)

    def patch(self, addr, data):
        physical, off = addr & ~(BLOCK_SIZE - 1), addr % BLOCK_SIZE
        assert off + len(data) <= BLOCK_SIZE
        old = self.page(physical)
        self.blocks[physical] = old[:off] + data + old[off + len(data):]
        return self

    def bad_word(self, offset, value):
        # Recompute metadata CRC to exercise semantic checks separately.
        self.patch(META + offset, struct.pack('<I', value))
        return self.patch(META + 36, struct.pack('<I', zlib.crc32(self.page(META)[:36])))

    def omit_tail(self, addr, pass_no, length=1):
        self.faults[addr, pass_no] = self.page(addr)[:BLOCK_SIZE - length]
        return self

    def load_events(self, *, stop=None):
        # The exact normal read order and inverse-prefill lengths. A rejected
        # case may stop at a specified (address, pass number). The erased-A
        # special case uses only single reads up to the end of the first sector.
        def single(start, end):
            return [(addr, 0) for addr in range(start, end, BLOCK_SIZE)]

        def pair(addr, prefix):
            return [(addr, 0), (addr, prefix)]

        layout = (([(MARK_A, 0)] if self.page(MARK_A) == ERASED else pair(MARK_A, 24)) +
                  single(MARK_A + BLOCK_SIZE, MARK_B) +
                  (pair(MARK_B, 24) if self.second_valid else [(MARK_B, 0)]) +
                  single(MARK_B + BLOCK_SIZE, MARK_END) +
                  [(COMMIT, 0)] + pair(META, 64) +
                  [item for addr in range(PAYLOAD, COMMIT, BLOCK_SIZE) for item in pair(addr, BLOCK_SIZE)] +
                  single(S3, META) + single(COMMIT + BLOCK_SIZE, S3_END))
        counts, responses, used_faults = {}, {}, set()
        events = []
        for addr, prefix in layout:
            counts[addr] = counts.get(addr, 0) + 1
            key = (addr, counts[addr])
            prefill = (bytes(b ^ 255 for b in responses[addr][:prefix]) + ZERO[prefix:]
                       if prefix else ZERO)
            payload = self.faults.get(key, self.page(addr))
            if key in self.faults:
                used_faults.add(key)
            responses[addr] = payload + prefill[len(payload):]
            events.append(('sys_storage_read', addr, payload, prefill))
            if key == stop:
                break
        else:
            assert stop is None, f'unreachable expected stop {stop}'
        assert used_faults == set(self.faults), 'fault fixture never exercised'
        return tuple(events)

    def survey(self, *, kind='DIRTY', count=1, stack_free=MIN_STACK, stop=None,
               load=True, other_slots=None):
        blocks = {addr: data for addr, data in self.blocks.items() if S3 <= addr < S3_END}
        rows = [('BLANK', 0), ('BLANK', 0), (kind, count), ('BLANK', 0)]
        if other_slots:
            for slot, (label, sectors, data) in other_slots.items():
                rows[slot - 1] = (label, sectors)
                blocks.update(data)
        return Survey(tuple(rows), blocks, stack_free,
                      self.load_events(stop=stop) if load else ())


def test_record_surveys(run, optional_size):
    def scan(label, survey, **kwargs):
        return run(label, keys=(NONE, EXIT), surveys={0: survey},
                   api_size=kwargs.pop('api_size', optional_size), api_level=3, **kwargs)

    # All optional guard combinations retain T4's DIRTY display and scan.
    # A truncated API with a non-null backing pointer tests size before use.
    for size in range(optional_size - 4, optional_size):
        scan(f'optional stack field truncated at {size}',
             Record().survey(stack_free=None, load=False), api_size=size)
    scan('optional stack callback NULL', Record().survey(stack_free=None, load=False),
         stack_callback=False)
    for free in (0, MIN_STACK - 1):
        scan(f'low stack {free}', Record().survey(stack_free=free, load=False))

    # The exact threshold succeeds. Both ends of the T5B frequency range
    # count as a valid record; 0 and its exclusive upper bound do not.
    scan('valid record at minimum stack and API size', Record().survey(kind='REC'))
    scan('valid record at lowest nonzero frequency', Record(freq=1).survey(kind='REC'))
    scan('valid record at highest frequency, adjacent wrapped markers',
         Record(freq=FREQ_MAX - 1, first=marker(MASK32, 1), second=marker(0, 4)).survey(
             kind='REC', stack_free=3600), api_size=408)
    for freq in (0, FREQ_MAX, MASK32):
        scan(f'invalid frequency {freq} with valid CRC', Record(freq=freq).survey())

    # Only S3 DIRTY 01/32 is eligible. A valid-looking record in other slots,
    # or a plausible firmware header/invalid header/extra sector in S3, must
    # cause no stack callback and no marker or validation reads whatsoever.
    other = {slot: ('DIRTY', 1, {addr + (slot - 3) * 0x20000: data
                                  for addr, data in Record().blocks.items() if S3 <= addr < S3_END})
             for slot in (1, 2, 4)}
    scan('record-shaped data in S1, S2, S4; S3 blank',
         Survey((('DIRTY', 1), ('DIRTY', 1), ('BLANK', 0), ('DIRTY', 1)),
                {addr: data for _, _, blocks in other.values() for addr, data in blocks.items()}))
    scan('S3 valid firmware header, one sector', Survey(
         (('BLANK', 0), ('BLANK', 0), ('FW-HDR', 1), ('BLANK', 0)), {S3: header()}))
    scan('S3 invalid firmware header, one sector', Survey(
         (('BLANK', 0), ('BLANK', 0), ('INVALID', 1), ('BLANK', 0)), {S3: header(magic=b'FMB2')}))
    scan('S3 record and extra programmed sector at final byte',
         Record().patch(S3_END - 1, b'\xfe').survey(count=2, stack_free=None, load=False))

    # For each rejection, assert the exact last read before the unchanged
    # loader returns false; the slot survey still finishes and draws DIRTY.
    for label, record, stop in (
            ('missing marker A', Record(first=ERASED), (MARK_B - BLOCK_SIZE, 1)),
            ('older marker references S3', Record(first=marker(7, 3), second=marker(8, 4)), (MARK_A, 2)),
            ('newer marker references S3', Record(second=marker(1, 3)), (MARK_B, 2)),
            ('nonadjacent generations', Record(second=marker(2, 4)), (MARK_END - BLOCK_SIZE, 1)),
            ('dirty marker B tail', Record().patch(MARK_END - 1, b'\xfe'), (MARK_END - BLOCK_SIZE, 1)),
            ('missing commit', Record().patch(COMMIT, b'\xff'), (COMMIT, 1)),
            ('torn commit', Record().patch(COMMIT, b'\xe5'), (COMMIT, 1)),
            ('dirty commit tail', Record().patch(COMMIT + 255, b'\xfe'), (COMMIT, 1)),
            ('bad metadata CRC', Record().patch(META + 36, b'\0' * 4), (META, 2)),
            ('bad fixed field with matching CRC', Record().bad_word(12, 16000), (META, 2)),
            ('dirty metadata reserved bytes', Record().patch(META + 63, b'\xfe'), (META, 2)),
            ('dirty metadata page tail', Record().patch(META + 255, b'\xfe'), (META, 1)),
            ('payload CRC mismatch', Record().patch(COMMIT - 1, b'\xff'), (COMMIT - BLOCK_SIZE, 2)),
            ('extra data in record sector', Record().patch(COMMIT + BLOCK_SIZE, b'\xfe'), (COMMIT + BLOCK_SIZE, 1)),
            ('marker read dropped after scan', Record().omit_tail(MARK_A, 1, BLOCK_SIZE), (MARK_A, 1)),
            ('commit read dropped after scan', Record().omit_tail(COMMIT, 1, BLOCK_SIZE), (COMMIT, 1)),
            ('metadata verification read short', Record().omit_tail(META, 2), (META, 2)),
            ('payload second read dropped', Record().omit_tail(PAYLOAD, 2, BLOCK_SIZE), (PAYLOAD, 2)),
            ('payload zero byte missed on both reads', Record().omit_tail(PAYLOAD, 1).omit_tail(PAYLOAD, 2), (PAYLOAD, 2)),
            ('final erased byte missed in validation', Record().omit_tail(S3_END - BLOCK_SIZE, 1), (S3_END - BLOCK_SIZE, 1))):
        scan(label, record.survey(stop=stop))

    # The guard is checked on each candidate rescan. Failed validation must
    # not leave a stale REC result, and held MENU/F/PTT must not add scans.
    script = (MENU, MENU, NONE, MENU, MENU, F, PTT, MENU, MENU, NONE, MENU, EXIT)
    m = run('rescans: low stack -> REC -> DIRTY -> BLANK', keys=script, full_size=True,
            surveys={0: Record().survey(stack_free=MIN_STACK - 1, load=False),
                     3: Record().survey(kind='REC'),
                     7: Record().patch(COMMIT, b'\xe5').survey(stop=(COMMIT, 1)),
                     10: Survey((('BLANK', 0),) * 4)})
    assert m.polls == len(script) and m.guard_calls == 3 and m.delays == len(script) - 2


def main():
    # Default to T4 for existing Makefile callers; detect the T4A header when
    # the stage is not passed. read_app validates every package header field,
    # exact payload length/CRC and the SYSINFO-only capability for both stages.
    stage = sys.argv[3] if len(sys.argv) > 3 else (
        '4a' if Path(sys.argv[1]).read_bytes()[20:36].rstrip(b'\0') == b'VFO Rec T4A' else '4')
    assert stage in ('4', '4a')
    code = read_app(sys.argv[1], stage)
    offsets = struct.unpack('<13H' if stage == '4a' else '<12H', Path(sys.argv[2]).read_bytes())
    results = []

    def run(label, **kwargs):
        try:
            m = ArmSlots(code, offsets, stage=stage, **kwargs).execute()
        except Exception:
            print(f'test_arm_slots T{stage.upper()}: {label} failed', file=sys.stderr)
            raise
        results.append((m.reads, STACK_TOP - m.low_sp, m.guard_calls))
        return m

    for bad in ('null', 'abi', 'api', 'size') + SERVICES:
        run(f'bad API: {bad}', bad=bad)
    m = run('minimum API level/size, immediate EXIT', api_level=3)
    assert m.reads == m.delays == m.tick_reads == 0 and m.polls == 1

    # Four classifications in one scan. Dirty sectors include two programmed
    # blocks in the same sector, an adjacent sector and the slot's final byte.
    # Plausible header with smallest image and 11 distinct used sectors; an
    # invalid slot with all 32 sectors used checks two-digit/max counts.
    mixed = Survey((('BLANK', 0), ('DIRTY', 3), ('FW-HDR', 11), ('INVALID', 32)), {
        0x060000: block(b'\x7f', 255), 0x060f00: block(b'\x00', 255),
        0x061000: block(b'\xfe'), 0x07ff00: block(b'\x00', 255),
        0x080000: header(flags=0x81),
        **{0x080000 + i * 4096: block(b'\x00', 255) for i in range(1, 11)},
        0x0a0000: header(magic=b'FMB2'),
        **{0x0a0000 + i * 4096 + 0xf00: block(b'\x00', 255) for i in range(1, 32)},
    })
    run('all classifications, count boundaries', keys=(NONE, EXIT), surveys={0: mixed}, full_size=True)

    malformed = Survey((('INVALID', 1), ('INVALID', 1), ('INVALID', 1), ('INVALID', 1)), {
        0x040000: header(version=0x0101),  # full 16-bit version check
        0x060000: header(flags=2),
        0x080000: header(size=0),
        0x0a0000: header(size=0x1d801),
    })
    # A no-copy header and interior read, a partial block at a sector's end,
    # and a no-copy last block all leave non-FF bytes in the prefilled buffer.
    # The prior block in each case is erased (or, for the first read, unknown).
    faults = Survey((('DIRTY', 1), ('DIRTY', 2), ('FW-HDR', 1), ('DIRTY', 1)), {
        0x040000: b'',
        0x061000: b'', 0x07ff00: ERASED[:255],
        0x080000: header(size=0x1d800),
        0x0a0000: block(bytes(4)),  # magic zero, not INVALID
    })
    blank = Survey((('BLANK', 0),) * 4)
    # Initial held MENU must not rescan; release/repress twice triggers exactly
    # two fresh full surveys with changed data. Other keys do not trigger one.
    script = (MENU, MENU, NONE, F, PTT, 0xfd, 0xfe, MENU, MENU, NONE, MENU, EXIT)
    m = run('held MENU, rescans, malformed headers and failed/short copies', keys=script,
            surveys={0: malformed, 7: faults, 10: blank}, start_ms=0xffffff9b, api_level=3)
    assert m.polls == len(script) and m.delays == len(script) - 2

    # Both the elapsed-time timeout (exactly 60000 ms across wrap, before the
    # poll cap) and the finite poll cap independently stop the entry cleanly.
    m = run('elapsed timeout across wrap', keys=(NONE,) * 3, surveys={0: blank},
            start_ms=0xffffff9b, delay_jump={2: 60000 - 2 * POLL_MS}, timeout_tick=True)
    assert (m.polls, m.delays, m.tick_reads) == (3, 2, 4)
    for frozen in (False, True):
        m = run(f'poll cap / frozen ticks={frozen}', keys=(NONE,) * (MAX_POLLS + 1),
                surveys={0: blank}, start_ms=0xffffff9b, frozen_ms=frozen)
        assert (m.polls, m.delays, m.tick_reads) == (MAX_POLLS + 1, MAX_POLLS, MAX_POLLS + 1)

    if stage == '4a':
        test_record_surveys(run, offsets[-1] + 4)

    print(f'test_arm_slots T{stage.upper()}: {len(results)} cases, {sum(r[0] for r in results)} exact 256-byte reads, '
          f'clean Thumb return, approved API only, no MMIO/non-stack writes, '
          f'max app stack {max(r[1] for r in results)} B')


if __name__ == '__main__':
    main()
