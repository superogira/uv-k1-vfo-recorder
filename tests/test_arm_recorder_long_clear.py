#!/usr/bin/env python3
"""Execute the stock-linked clear-only Thumb image with mock SPI NOR and LCD."""
import hashlib
import argparse
import re
import struct
import sys
import zlib
from pathlib import Path

from unicorn import UC_HOOK_CODE
from unicorn.arm_const import UC_ARM_REG_PRIMASK, UC_ARM_REG_R0, UC_ARM_REG_R1

from test_arm_library_fixed import ArmFixed, IDR, ODR, SLOTS
from test_arm_recorder_short import clip_programs, marker, page_map, reservation, seal
from test_arm_t5a import BRR, BSRR, CS, DR
from test_arm_t5b import BLOCK, ERASED, EXIT, Flash, MASK32, MENU, NONE, SRAM, STACK_BOTTOM, STACK_TOP, TABLE, VMA

MARK_A, MARK_B, MARK_END = 0x100000, 0x101000, 0x102000
SECTOR, SLOT_SIZE = 4096, 0x20000
STAR = 14
READ, SR1, WREN, ERASE, CONFIG, SR2, JEDEC = 3, 5, 6, 0x20, 0x15, 0x35, 0x9F
LENGTH = {READ: 260, SR1: 2, WREN: 1, ERASE: 4, CONFIG: 2, SR2: 2, JEDEC: 4}
BURST_DATA, BURST_STRIDE, BURST_CLIPS = 0x2000, 0xa00, 48
BURST_META, BURST_COMMIT = 0x800, 0x900


def burst_programs(base, clips):
    assert 0 <= clips <= BURST_CLIPS
    manifest = struct.pack('<4s7I', b'VRM3', 3, base, base + BURST_DATA,
                           BURST_STRIDE, BURST_CLIPS, 4000, 1)
    programs = [(base + 0x1000, seal(manifest, 36)), (base + 0x1100, b'\xa5')]
    for i in range(clips):
        payload = bytes((offset * 13 + i * 7 + 7) & 255 for offset in range(2048))
        extent = base + BURST_DATA + i * BURST_STRIDE
        metadata = struct.pack('<4s7I', b'VRC3', 3, i + 1, 4096, 4000,
                               2048, 14550000, zlib.crc32(payload))
        programs.extend((extent + off, payload[off:off + BLOCK])
                        for off in range(0, len(payload), BLOCK))
        programs.extend(((extent + BURST_META, seal(metadata, 36)),
                         (extent + BURST_COMMIT, b'\xa5')))
    return programs


def fixture(slot, *, legacy=False, burst=False, burst_clips=48, samples=4097):
    base = SLOTS[slot - 1]
    flash = Flash(None, first=marker(0, 0, 0))
    # Canaries in neighbors, main/backup, the gap, marker reserve's exterior.
    for addr in (0, 0x20000, 0x3ff00, 0xc0000, 0xfff00, MARK_END):
        flash.blocks[addr] = bytes([addr >> 12 & 255]) * BLOCK
    for other in SLOTS:
        if other != base:
            for off in (0, 0x1000, 0x2000, SLOT_SIZE - BLOCK):
                flash.blocks[other + off] = bytes([other >> 17]) * BLOCK
    if legacy:
        flash.blocks.update(page_map(reservation(base)))
        for i in range(7):
            flash.blocks.update(page_map(clip_programs(base, i)))
    elif burst:
        flash.blocks.update(page_map(burst_programs(base, burst_clips)))
    else:
        data = bytearray((i * 13 + 7) & 255 for i in range((samples + 1) // 2))
        if samples & 1:
            data[-1] &= 15
        programs = [(base + 0x1000, seal(struct.pack('<4s6I', b'VRM2', 2, base,
                     base + 0x2000, 122880, 4000, 1), 32)), (base + 0x1100, b'\xa5'),
                    (base + 0x1200, seal(struct.pack('<4s7I', b'VRC2', 2, base, samples,
                     len(data), 4000, 14550000, zlib.crc32(data)), 36)),
                    (base + 0x1300, b'\xa5')]
        programs.extend((base + 0x2000 + off, bytes(data[off:off + BLOCK]))
                        for off in range(0, len(data), BLOCK))
        flash.blocks.update(page_map(programs))
    return flash


class ArmClear(ArmFixed):
    def __init__(self, code, offsets, *, slot=3, script=(STAR, NONE, MENU), fault=None,
                 fail_sector=2, expect_cancel=False, **kwargs):
        self.base = SLOTS[slot - 1]
        self.slot = slot
        self.nor_fault, self.fail_sector = fault, fail_sector
        self.erase_log, self.verified = [], []
        self.wren_count = 0
        self.wel = False
        self.remaining_busy = 0
        self.current = None
        self.verify_pages = []
        self.read_pages = set()
        self.confirmed = False
        self.power_lost = False
        self.expect_cancel = expect_cancel
        self.previous_key = NONE
        self.unmasked_clocks = 0
        super().__init__(code, offsets[:-3], firmware_offsets=offsets[-3:-1],
                         blit_offset=offsets[-1], script=script, **kwargs)
        # Hook only the fail-stop instructions, as per-instruction Python
        # callbacks make full-slot reads unnecessarily slow.
        stops = [VMA + i for i in range(0, len(code), 2) if code[i:i + 2] == b'\x30\xbf']
        assert stops
        for address in stops:
            self.uc.hook_add(UC_HOOK_CODE, self.fail_stop, begin=address, end=address)

    def choose_key(self):
        assert not self.wire and not self.wel and not self.remaining_busy
        assert not self.uc.reg_read(UC_ARM_REG_PRIMASK)
        frame = self.frames[-1][1] if self.frames else ()
        if not frame or 'SCAN' in frame or 'Rec. Clear' in frame:
            return NONE
        if 'CLEARING' in frame:
            assert self.confirmed
            return EXIT if self.expect_cancel else NONE
        key = self.script.popleft() if self.script else EXIT
        if 'SLOT M? CLEAR' in frame:
            assert f'S{self.slot}' in frame
            if key == MENU and self.previous_key == NONE:
                self.confirmed = True
        self.previous_key = key
        return key

    def callback(self, uc, addr, n, data):
        name = self.stubs.get(addr)
        if self.wel or self.remaining_busy:
            assert name in ('cycles_48mhz', 'display_clear', 'print_bold', 'blit_page')
        if name == 'cycles_48mhz' and not uc.reg_read(UC_ARM_REG_PRIMASK):
            assert self.wire is None and self.current is not None and self.sp() % 8 == 0
            self.unmasked_clocks += 1
            if self.nor_fault == 'busy' and len(self.erase_log) == self.fail_sector:
                self.clock += 48_000_000
            else:
                self.clock += 64
            uc.reg_write(UC_ARM_REG_R0, self.clock & MASK32)
            uc.reg_write(UC_ARM_REG_R1, 0xa5a5a5a5)
            return
        erase_failed = name == 'blit_page' and self.frame == ['ERASE FAIL']
        if name == 'delay_ms' and uc.reg_read(UC_ARM_REG_R0) == 1500 and self.stack >= 3456:
            assert not self.wel and not self.remaining_busy and self.wire is None
            assert any(s in self.frames[-1][1] for s in ('CLEARED', 'BLOCKED'))
            self.calls[name] += 1
            return
        super().callback(uc, addr, n, data)
        if erase_failed:
            self.fatal_drawn = True

    def reply(self, pos):
        op = self.wire[0]
        if op == SR1 and pos == 1:
            return (2 if self.wel else 0) | bool(self.remaining_busy)
        if op == SR2 and pos == 1:
            self.wip_checked = not (self.wel or self.remaining_busy or self.sus or self.unknown)
            return self.sus
        if op == CONFIG and pos == 1:
            return 0
        if op == JEDEC and 1 <= pos <= 3:
            return (b'\x00\x20\x15' if self.unknown else b'\x85\x20\x15')[pos - 1]
        if op == READ and pos >= 4:
            addr = int.from_bytes(self.wire[1:4], 'big')
            assert addr % BLOCK == 0 and (SLOTS[0] <= addr < SLOTS[-1] + SLOT_SIZE or MARK_A <= addr < MARK_END)
            if pos == 4:
                self.reads.append(addr)
                self.read_pages.add(addr)
                self.read_counts[addr] += 1
            value = self.flash.page(addr)[pos - 4]
            if self.current is not None and self.nor_fault == 'readback' and len(self.erase_log) == self.fail_sector and pos == 4:
                value ^= 1
            return value
        return 0

    def finish_wire(self, wire):
        op = wire[0]
        addr = int.from_bytes(wire[1:4], 'big') if op in (READ, ERASE) else 0
        assert len(wire) == LENGTH[op]
        if op == WREN:
            assert self.confirmed and not self.wel and not self.remaining_busy and self.current is None
            assert all(addr in self.read_pages
                       for addr in range(self.base, self.base + SLOT_SIZE, BLOCK))
            assert self.wren_count == len(self.erase_log) == len(self.verified)
            assert [w[0] for w in self.wires[-4:]] == [SR1, JEDEC, SR2, CONFIG]
            self.wren_count += 1
            self.wel = self.nor_fault != 'wren'
            self.wip_checked = False
        elif op == ERASE:
            assert self.wel and not self.remaining_busy and self.current is None
            assert [w[0] for w in self.wires[-2:]] == [WREN, SR1]
            index = len(self.erase_log)
            assert index < 31
            assert addr == self.base + (index + 2 if index < 30 else 1) * SECTOR
            self.erase_log.append(addr)
            self.wel = False
            self.current = addr
            self.verify_pages = []
            # Model an interrupted erase by leaving its contents unchanged.
            if self.nor_fault == 'power' and len(self.erase_log) == self.fail_sector:
                self.power_lost = True
                return
            for p in range(addr, addr + SECTOR, BLOCK):
                self.flash.blocks.pop(p, None)
            self.remaining_busy = 2
            if self.nor_fault == 'busy' and len(self.erase_log) == self.fail_sector:
                self.remaining_busy = 100000
        elif op == SR1:
            if self.remaining_busy:
                self.remaining_busy -= 1
        elif op == READ:
            if self.current is not None:
                assert not self.remaining_busy and not self.wel
                assert addr == self.current + len(self.verify_pages) * BLOCK
                if not self.verify_pages:
                    assert [w[0] for w in self.wires[-4:]] == [SR1, JEDEC, SR2, CONFIG]
                self.verify_pages.append(addr)
                if len(self.verify_pages) == SECTOR // BLOCK:
                    self.verified.append(self.current)
                    self.current = None
        if op != ERASE and op != READ:
            assert wire[1:] == b'\xff' * (len(wire) - 1)
        if op == READ:
            assert wire[4:] == ERASED

    def write_hook(self, uc, access, addr, n, value, data):
        if addr not in (BSRR, DR):
            return super().write_hook(uc, access, addr, n, value, data)
        assert uc.reg_read(UC_ARM_REG_PRIMASK) == 1
        if addr == BSRR:
            assert n == 4 and value == CS and self.wire is not None
            if not self.wire:
                assert not self.cs_settled(BRR)
            else:
                self.finish_wire(bytes(self.wire))
            self.wires.append(bytes(self.wire))
            self.regs[IDR] = self.regs[ODR] = CS
            self.cs_edge, self.cs_reads = BSRR, {IDR: 0, ODR: 0}
            self.wire = self.rx = None
            self.released = True
            if self.power_lost:
                uc.emu_stop()
        else:
            assert n == 1 and self.wire is not None and self.rx is None
            pos = len(self.wire)
            if not pos:
                assert self.cs_settled(BRR)
                assert value in LENGTH
                assert not self.remaining_busy or value == SR1
                assert not self.wel or value in (SR1, ERASE)
                if value == READ:
                    assert self.wip_checked
            elif self.wire[0] not in (READ, ERASE) or pos > 3:
                assert value == 255
            self.wire.append(value)
            self.rx = self.reply(pos)
            self.rxne_pending = self.rxne_delay

    def execute(self, *, fatal=None, count=0):
        self.uc.emu_start(VMA | 1, 0, count=120000000)
        assert self.power_lost == (self.nor_fault == 'power')
        assert self.blocked == bool(fatal) and self.returned == (not fatal and not self.power_lost)
        assert self.fatal_drawn == bool(fatal)
        if fatal:
            assert self.frames[-1][1] == (fatal,)
        assert bool(self.uc.reg_read(UC_ARM_REG_PRIMASK)) == bool(fatal or self.power_lost)
        assert bytes(self.uc.mem_read(SRAM, STACK_BOTTOM - SRAM)) == self.nonstack[0]
        assert bytes(self.uc.mem_read(STACK_TOP, SRAM + 0x4000 - STACK_TOP)) == self.nonstack[1]
        assert bytes(self.uc.mem_read(TABLE, self.size)) == self.api
        assert not self.events and self.wire is None and self.frame is None
        self.restored()
        assert len(self.erase_log) == count
        # No bytes outside the explicitly issued target sectors can change.
        changed = set(self.erase_log)
        for addr in self.immutable_flash.keys() | self.flash.blocks.keys():
            if addr & ~(SECTOR - 1) not in changed:
                assert self.flash.page(addr) == self.immutable_flash.get(addr, ERASED)
        if count == 31 and not fatal and not self.power_lost:
            assert self.verified == self.erase_log and self.wren_count == 31
            assert all(self.flash.page(p) == ERASED for p in range(self.base, self.base + SLOT_SIZE, BLOCK))
            assert self.frames[-1][1] == (f'S{self.slot}', 'CLEARED')
        elif count < 31 or self.power_lost:
            assert self.flash.page(self.base + 0x1000) == self.immutable_flash.get(self.base + 0x1000, ERASED)
        if self.nor_fault in ('busy', 'readback', 'power'):
            assert self.wren_count == count
            assert self.verified == self.erase_log[:-1]
        if self.nor_fault == 'wren':
            assert self.wren_count == 1 and not self.erase_log
        if self.returned and self.wires:
            assert [w[0] for w in self.wires[-4:]] == [SR1, JEDEC, SR2, CONFIG]
        return self


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('binary', type=Path)
    parser.add_argument('abi', type=Path)
    parser.add_argument('--match', help='run only cases matching this regular expression')
    parser.add_argument('--burst-clear', '--burst', dest='burst_clear', action='store_true',
                        help='test the RECORDER_BURST_CLEAR image against VRM1 and VRM3')
    args = parser.parse_args()
    code = args.binary.read_bytes()
    assert 0 < len(code) <= 4096
    offsets = struct.unpack('<21H', args.abi.read_bytes())
    results = []

    def run(label, *, slot=3, flash=None, fatal=None, count=0, **kwargs):
        if args.match and not re.search(args.match, label):
            return
        try:
            initial = flash if flash is not None else fixture(
                slot, burst=args.burst_clear, burst_clips=1)
            m = ArmClear(code, offsets, slot=slot, flash=initial, **kwargs)
            m.execute(fatal=fatal, count=count)
            if count == 0 and kwargs.get('fault') != 'wren':
                assert m.wren_count == 0
            results.append(STACK_TOP - m.low_sp)
            print(f'PASS {label}', flush=True)
            return m
        except Exception:
            print(f'FAIL {label}', file=sys.stderr)
            raise

    if args.burst_clear:
        run('VRM3 full 48-clip slot S4', slot=4,
            flash=fixture(4, burst=True, burst_clips=48), count=31)
        run('VRM3 partial three-clip prefix S2', slot=2,
            flash=fixture(2, burst=True, burst_clips=3), count=31)
        run('VRM3 empty reservation S1', slot=1,
            flash=fixture(1, burst=True, burst_clips=0), count=31)
        run('unshipped VRM2 ignored', flash=fixture(3),
            script=(STAR, NONE, MENU, EXIT))
    else:
        for slot in range(1, 5):
            run(f'VRM2 S{slot}', slot=slot, count=31)

    for slot in (3, 4):
        run(f'dense seven-clip VRM1 S{slot}', slot=slot,
            flash=fixture(slot, legacy=True), count=31)
    run('confirmed with held STAR and delayed CS', script=(STAR, STAR, NONE, MENU), count=31,
        cs_delays={(BRR, IDR): 2, (BSRR, IDR): 3})
    run('direct STAR to MENU without release', script=(STAR, MENU, MENU, NONE, EXIT))
    run('EXIT cancels confirmation', script=(STAR, NONE, EXIT, NONE, EXIT))
    run('EXIT cancels preflight', expect_cancel=True)
    run('MENU alone never confirms', script=(MENU, MENU, NONE, EXIT))

    base = SLOTS[2]
    if args.burst_clear:
        burst_bad = [
            ('native header', base),
            ('manifest CRC', base + 0x1000 + 32),
            ('seal tail', base + 0x1101),
            ('reserved gap', base + 0x1200),
            ('metadata CRC', base + BURST_DATA + BURST_META + 32),
            ('metadata control tail', base + BURST_DATA + BURST_META + 36),
            ('commit value', base + BURST_DATA + BURST_COMMIT),
            ('commit tail', base + BURST_DATA + BURST_COMMIT + 1),
            ('payload CRC', base + BURST_DATA),
            ('unused extent data', base + BURST_DATA + 3 * BURST_STRIDE),
        ]
        for label, addr in burst_bad:
            flash = fixture(3, burst=True, burst_clips=3)
            value = flash.page(addr & ~(BLOCK - 1))[addr % BLOCK]
            flash.patch(addr, bytes([value ^ 1]))
            run(label, flash=flash)
        flash = fixture(3, burst=True, burst_clips=3)
        missing = base + BURST_DATA + BURST_STRIDE
        for off in range(0, BURST_STRIDE, BLOCK):
            flash.blocks.pop(missing + off, None)
        run('VRM3 sparse prefix refused', flash=flash)
    else:
        for label, addr in [('native header', base), ('manifest CRC', base+0x1000+28),
                            ('seal tail', base+0x1101), ('metadata CRC', base+0x1200+32),
                            ('commit tail', base+0x1301), ('payload CRC', base+0x2000),
                            ('reserved gap', base+0x1400), ('unused data', base+0x5000)]:
            flash = fixture(3)
            flash.patch(addr, bytes([flash.page(addr & ~(BLOCK-1))[addr % BLOCK] ^ 1]))
            run(label, flash=flash)

    for label, addr in [('legacy intent CRC', base+0x1200+12), ('legacy metadata CRC', base+0x1300+40),
                        ('legacy payload CRC', base+0x2000), ('legacy gap', base+0x2800),
                        ('legacy torn commit', base+0x5f00), ('legacy reserve tail', base+0x1e000)]:
        flash = fixture(3, legacy=True)
        flash.patch(addr, bytes([flash.page(addr & ~(BLOCK-1))[addr % BLOCK] ^ 1]))
        run(label, flash=flash)
    for label, first, second in [('historical target veto', marker(4,3,0), marker(5,0,0)),
                                  ('active target veto', marker(4,0,0), marker(5,3,0)),
                                  ('non-main active veto', marker(4,0,0), marker(5,2,0)),
                                  ('nonadjacent marker veto', marker(4,0,0), marker(6,0,0)),
                                  ('bad marker CRC', marker(0,0,0)[:20]+b'\0'+marker(0,0,0)[21:], ERASED)]:
        flash = fixture(3, burst=args.burst_clear, burst_clips=1)
        flash.blocks.update({MARK_A: first, MARK_B: second})
        run(label, flash=flash)
    flash = fixture(3, burst=args.burst_clear, burst_clips=1)
    flash.patch(MARK_B + BLOCK, b'\0')
    run('dirty marker reserve', flash=flash)
    for fault, fatal, count in (('wren','RESET',0), ('busy','RESET',2),
                                ('readback','ERASE FAIL',2), ('power',None,2)):
        run(f'{fault} fault', fatal=fatal, count=count, fault=fault)
    run('power cut attempting metadata sector', fault='power', fail_sector=31, count=31)
    assert results, 'no matching cases'
    mode = 'VRM1/VRM3' if args.burst_clear else 'VRM1/VRM2'
    print(f'{len(results)} exact Thumb Clear cases ({mode}), {len(code)} B, '
          f'max app stack {max(results)} B, SHA256 {hashlib.sha256(code).hexdigest()}')



if __name__ == '__main__':
    main()
