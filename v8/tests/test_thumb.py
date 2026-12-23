#!/usr/bin/env python3
"""Short exact-Thumb v8 entry/ABI/storage checks with synthetic flash."""
import argparse
import struct
import zlib
from collections import deque
from pathlib import Path

from unicorn import Uc, UC_ARCH_ARM, UC_MODE_THUMB, UC_MODE_MCLASS, UC_HOOK_CODE, UC_HOOK_MEM_WRITE
from unicorn.arm_const import UC_CPU_ARM_CORTEX_M0, UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_LR, UC_ARM_REG_SP

SERVICES = ('display_clear', 'print_bold', 'blit_page', 'get_key', 'delay_ms',
    'sys_stack_free_now', 'cycles_48mhz', 'draw_frequency', 'rx_freq', 'beam_get',
    'bk_read', 'audio_path', 'set_af', 'af_capture_open', 'af_capture_close',
    'backlight_on', 'uidivmod', 'flash_ctl')
VMA, STACK, API, STUB, STOP = 0x20000280, 0x20004000, 0x08001000, 0x08000000, 0x08000800
NONE, MENU, EXIT, STAR = 19, 10, 13, 14
BASE = 0xa0000


def sealed(words):
    data = struct.pack('<' + 'I' * len(words), *words)
    return data + struct.pack('<I', zlib.crc32(data))


def run(kind, path, offsets):
    package = path.read_bytes()
    code = package[64:]
    assert package[:4] == b'FAP1' and len(code) <= 4096
    flash = bytearray(b'\xff' * 0x200000)
    marker = struct.pack('<4sIIIBBBB', b'FMP3', 0, 0x1d800, 0x12345678, 0, 255, 0, 255)
    flash[0x100000:0x100018] = marker + struct.pack('<I', zlib.crc32(marker))
    if kind in ('clear', 'library'):
        manifest = sealed([0x334d5256, 3, BASE, BASE + 0x2000, 0xa00, 48, 4000, 1])
        flash[BASE+0x1000:BASE+0x1000+len(manifest)] = manifest
        flash[BASE+0x1100] = 0xa5
    before = bytes(flash)
    keys = deque({'record': [NONE, MENU, NONE, MENU, NONE, EXIT],
                  'clear': [NONE, STAR, NONE, MENU], 'library': [NONE, EXIT]}[kind])
    uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS)
    uc.ctl_set_cpu_model(UC_CPU_ARM_CORTEX_M0)
    uc.mem_map(0x20000000, 0x4000)
    uc.mem_write(VMA, code)
    uc.mem_map(STUB, 0x2000)
    table = bytearray(offsets[0])
    struct.pack_into('<BBH', table, 0, 1, 5, offsets[0])
    functions = {STUB+4*i: name for i, name in enumerate(SERVICES)}
    for (address, name), off in zip(functions.items(), offsets[1:]):
        uc.mem_write(address, b'\x70\x47')
        struct.pack_into('<I', table, off, address | 1)
    for i, (off, text) in enumerate(zip(offsets[-3:], ('Fusion', 'F4HWN v8.0.0', '11dae87e'))):
        address = API+0x400+0x40*i
        uc.mem_write(address, text.encode()+b'\0')
        struct.pack_into('<I', table, off, address)
    uc.mem_write(API, bytes(table))
    uc.mem_write(STOP, b'\x70\x47')
    uc.reg_write(UC_ARM_REG_R0, API)
    uc.reg_write(UC_ARM_REG_SP, STACK)
    uc.reg_write(UC_ARM_REG_LR, STOP | 1)
    mutations, frames = [], []
    returned = False
    clock = 0
    min_sp = STACK

    def write_hook(machine, access, address, size, value, data):
        nonlocal min_sp
        assert VMA+4096 <= address and address+size <= STACK, f'nonstack target write {address:#x}'
        min_sp = min(min_sp, address)

    def callback(machine, address, size, data):
        nonlocal returned, clock
        if address == STOP:
            returned = True
            machine.emu_stop()
            return
        name = functions[address]
        args = [machine.reg_read(r) for r in (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3)]
        ret = 0
        if name == 'get_key':
            assert keys, 'unexpected key poll'
            ret = keys.popleft()
        elif name == 'sys_stack_free_now':
            ret = 4000
        elif name == 'cycles_48mhz':
            ret = clock & 0xffffffff
            clock += 500
        elif name == 'delay_ms':
            clock += args[0]*48000
        elif name == 'rx_freq':
            ret = 14500000
        elif name == 'beam_get':
            machine.mem_write(args[0], bytes(44))
        elif name == 'draw_frequency':
            assert args[:3] == [14500000, 0, 0]
        elif name == 'print_bold':
            text = bytearray()
            for p in range(args[0], args[0]+64):
                value = machine.mem_read(p, 1)[0]
                if not value:
                    break
                text.append(value)
            frames.append(text.decode())
        elif name == 'blit_page':
            assert args[0] == 8
        elif name == 'flash_ctl':
            op, at, buf, count = args
            assert at < len(flash) and count <= 256
            if op == 0:
                machine.mem_write(buf, struct.pack('<IIIHH', len(flash), 0, 0x17000, 4096, 256))
            elif op == 1:
                assert count and at+count <= len(flash)
                machine.mem_write(buf, bytes(flash[at:at+count]))
            elif op == 6:
                assert not at % 4096 and not count and not buf
            elif op in (2, 3):
                assert BASE+4096 <= at < BASE+0x20000
                if op == 2:
                    assert not count and not buf and not at % 4096
                    flash[at:at+4096] = b'\xff' * 4096
                else:
                    assert count and count <= 256 and not at % 256
                    assert flash[at:at+count] == b'\xff'*count
                    flash[at:at+count] = machine.mem_read(buf, count)
                mutations.append((op, at))
            else:
                raise AssertionError(op)
        else:
            assert name in ('display_clear', 'backlight_on'), f'unexpected callback {name}'
        machine.reg_write(UC_ARM_REG_R0, ret)
        for register in (UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3):
            machine.reg_write(register, 0xa5a5a5a5)

    uc.hook_add(UC_HOOK_CODE, callback, begin=STUB, end=STOP)
    uc.hook_add(UC_HOOK_MEM_WRITE, write_hook, begin=0x20000000, end=0x20003fff)
    uc.emu_start(VMA | 1, 0, count=30000000)
    assert returned and not keys
    assert bytes(uc.mem_read(VMA, len(code))) == code
    assert bytes(uc.mem_read(API, len(table))) == bytes(table)
    assert flash[:BASE+4096] == before[:BASE+4096]
    assert flash[BASE+0x20000:] == before[BASE+0x20000:]
    if kind == 'record':
        assert len(mutations) == 33 and mutations[-2:] == [(3, BASE+0x1000), (3, BASE+0x1100)]
        assert 'IDLE' in frames
    elif kind == 'clear':
        assert mutations == [(2, BASE+sector*4096) for sector in (*range(2, 32), 1)]
        assert flash[BASE+4096:BASE+0x20000] == b'\xff'*0x1f000
        assert 'CLEARED' in frames
    else:
        assert not mutations
    print(f'v8 exact Thumb {kind}: entry/ABI/storage passed, observed app stack {STACK-min_sp} B')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('build', type=Path)
    args = parser.parse_args()
    raw = (args.build/'abi.bin').read_bytes()
    offsets = struct.unpack('<'+'H'*(len(raw)//2), raw)
    assert offsets[0] == 440 and offsets[18] == 436
    for kind, file in [('record', 'RecordV8.app'), ('library', 'LibraryV8.app'), ('clear', 'ClearV8.app')]:
        run(kind, args.build/file, offsets)
