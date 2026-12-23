#!/usr/bin/env python3
"""Execute the packaged Thumb code on a Cortex-M0 CPU model with mock API.

Only the overlay, mock API table, callback stubs and SRAM are mapped. Real
peripherals are deliberately unmapped. This is not a full radio emulator.
"""
import struct
import sys
from pathlib import Path

from unicorn import Uc, UC_ARCH_ARM, UC_MODE_THUMB, UC_MODE_MCLASS
from unicorn import UC_HOOK_CODE, UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE
from unicorn import UC_PROT_ALL, UC_PROT_READ, UC_PROT_EXEC
from unicorn.arm_const import (UC_CPU_ARM_CORTEX_M0, UC_ARM_REG_PC, UC_ARM_REG_LR,
    UC_ARM_REG_SP, UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3)
from check_diagnostic import read_app

SRAM = 0x20000000
VMA = SRAM + 0x280
STACK_TOP = 0x20003D68  # pinned Fusion v7.0.0 cold-resume app entry
STACK_BOTTOM = 0x20002CEC  # resident _ebss, not writable by this app
MOCK = 0x08000000
TABLE = MOCK + 0x800
STOP = MOCK + 0x100
SERVICES = ('display_clear', 'status_clear', 'print_bold', 'print_tiny',
    'blit_full', 'blit_status', 'draw_frequency', 'rx_freq', 'beam_get',
    'get_key', 'delay_ms', 'ticks_ms', 'backlight_on')
REGS = (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3)


def execute(code, offsets, *, stage=1, keys=(), mode=0, wide=True, freq=14550000,
            start=0, frozen=False, bad=None, sql_values=(), rssi=-103):
    services = SERVICES + (('bk_read', 'rssi_dbm', 'append_i32', 'audio_path', 'set_af') if stage == 2 else ())
    uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS)
    uc.ctl_set_cpu_model(UC_CPU_ARM_CORTEX_M0)
    uc.mem_map(SRAM, 0x4000, UC_PROT_ALL)
    uc.mem_write(VMA, code)
    uc.mem_map(MOCK, 0x1000, UC_PROT_ALL)
    stubs = {MOCK + i * 4: name for i, name in enumerate(services)}
    for addr in stubs:
        uc.mem_write(addr, b'\x70\x47')  # bx lr
    size, *rest = offsets
    fields = rest[:len(services)]
    ch_size, mod_off, bw_off = rest[len(services):]
    assert size == 408 and ch_size == 44
    api = bytearray(size)
    struct.pack_into('<BBH', api, 0, 1, 4, size)
    for addr, field in zip(stubs, fields):
        struct.pack_into('<I', api, field, addr | 1)
    if bad == 'abi': api[0] = 2
    if bad == 'api': api[1] = 2
    if bad == 'size': struct.pack_into('<H', api, 2, fields[6])
    if bad in services: struct.pack_into('<I', api, fields[services.index(bad)], 0)
    uc.mem_write(TABLE, bytes(api))
    uc.mem_protect(MOCK, 0x1000, UC_PROT_READ | UC_PROT_EXEC)
    uc.reg_write(UC_ARM_REG_R0, 0 if bad == 'null' else TABLE)
    uc.reg_write(UC_ARM_REG_SP, STACK_TOP)
    uc.reg_write(UC_ARM_REG_LR, STOP | 1)
    calls, labels, stages, draws = [], [], [], []
    polls = delays = 0
    now = start
    low_sp = STACK_TOP
    returned = False
    sql_reads = 0
    audio_events = []
    gate = False
    af = 0

    def in_range(addr, n, lo, hi):
        return lo <= addr and addr + n <= hi

    def read_hook(_uc, _access, addr, n, _value, _data):
        assert (in_range(addr, n, VMA, VMA + len(code)) or
                in_range(addr, n, STACK_BOTTOM, STACK_TOP) or
                in_range(addr, n, TABLE, TABLE + size)), f'unexpected read {addr:#x}/{n}'

    def write_hook(_uc, _access, addr, n, _value, _data):
        assert in_range(addr, n, STACK_BOTTOM, STACK_TOP), f'non-stack write {addr:#x}/{n}'

    def c_string(addr):
        result = bytearray()
        for i in range(80):
            p = addr + i
            assert (in_range(p, 1, VMA, VMA + len(code)) or
                    in_range(p, 1, STACK_BOTTOM, STACK_TOP))
            ch = uc.mem_read(p, 1)[0]
            if ch == 0:
                return result.decode('ascii')
            result.append(ch)
        raise AssertionError('unterminated display text')

    def hook(_uc, addr, n, _data):
        nonlocal returned, polls, delays, now, low_sp, sql_reads, gate, af
        sp = uc.reg_read(UC_ARM_REG_SP)
        low_sp = min(sp, low_sp)
        assert STACK_BOTTOM <= sp <= STACK_TOP
        if addr == STOP:
            assert sp == STACK_TOP
            returned = True
            uc.emu_stop()
            return
        if VMA <= addr < VMA + len(code):
            return
        assert addr in stubs, f'unexpected execution {addr:#x}'
        assert sp % 8 == 0, 'misaligned public API call'
        name = stubs[addr]
        calls.append(name)
        r0, r1, r2, r3 = (uc.reg_read(r) for r in REGS)
        ret = 0
        if name == 'print_bold':
            text = c_string(r0)
            assert r1 < 128 and r2 < 128 and r3 < 7
            assert len(text)*7 <= (r2-r1+1 if r2 > r1 else 128-r1)
            labels.append(text)
            if text.startswith(('1 ', '2 ', '3 ')):
                stages.append(text[0])
                assert stages == list('123'[:len(stages)])
        elif name == 'print_tiny':
            text = c_string(r0)
            assert r3 in (0, 1) and r2 <= (2 if r3 else 50)
            assert r1 + 4*len(text) <= 128
            assert struct.unpack('<I', uc.mem_read(sp, 4))[0] == 1
            labels.append(text)
        elif name == 'rx_freq':
            assert stages == ['1']; ret = freq
        elif name == 'beam_get':
            assert stages == (['1', '2'] if stage == 1 else ['1'])
            assert in_range(r0, ch_size, sp, STACK_TOP)
            ch = bytearray(ch_size)
            struct.pack_into('<I', ch, 0, freq + 1000)
            ch[mod_off] = mode
            ch[bw_off] = 0 if wide else 1
            uc.mem_write(r0, bytes(ch))
        elif name == 'draw_frequency':
            assert stages == (['1', '2', '3'] if stage == 1 else ['1', '2'])
            assert r0 == freq and r1 <= 33 and r2 <= 5
            draws.append(r0)
        elif name == 'get_key':
            ret = keys[polls] if polls < len(keys) else 19
            polls += 1
        elif name == 'ticks_ms': ret = now
        elif name == 'delay_ms':
            assert r0 == 40
            delays += 1
            if not frozen: now = (now + r0) & 0xffffffff
        elif name == 'bk_read':
            assert r0 == 0x0c and stages == ['1', '2']
            ret = sql_values[sql_reads] if sql_reads < len(sql_values) else 0
            sql_reads += 1
        elif name == 'rssi_dbm':
            ret = rssi & 0xffffffff
        elif name == 'append_i32':
            value = struct.unpack('<i', struct.pack('<I', r1))[0]
            text = str(value).encode('ascii')
            assert in_range(r0, len(text), sp, STACK_TOP)
            uc.mem_write(r0, text)
            ret = r0 + len(text)
        elif name == 'audio_path':
            assert mode <= 2 and r0 in (0, 1)
            if r0: assert af == (5 if mode == 2 else 1)
            gate = bool(r0)
            audio_events.append(('gate', r0, (now-start) & 0xffffffff))
        elif name == 'set_af':
            assert not gate and mode <= 2 and r0 in (0, 5 if mode == 2 else 1)
            af = r0
            audio_events.append(('af', r0, (now-start) & 0xffffffff))
        uc.reg_write(UC_ARM_REG_R0, ret)
        # Clobber other caller-saved registers to exercise the ARM calling convention.
        for r in REGS[1:]: uc.reg_write(r, 0xA5A5A5A5)

    uc.hook_add(UC_HOOK_CODE, hook)
    uc.hook_add(UC_HOOK_MEM_READ, read_hook)
    uc.hook_add(UC_HOOK_MEM_WRITE, write_hook)
    uc.emu_start(VMA | 1, 0, count=500000)
    assert returned, f'no clean return, PC={uc.reg_read(UC_ARM_REG_PC):#x}'
    assert bytes(uc.mem_read(VMA, len(code))) == code, 'overlay modified'
    if bad:
        assert not calls
    else:
        assert stages == (['1', '2', '3'] if stage == 1 else ['1', '2'])
        assert calls.count('rx_freq') == calls.count('beam_get') == 1
        assert calls.count('blit_status') == 1
        if stage == 1:
            assert 'VFO / UI OK' in labels and 'KEY: --' in labels and draws
        elif sql_reads:
            assert f'RSSI: {rssi} dBm' in labels and draws
            assert sql_reads == delays
        if draws:
            assert ('FM', 'AM', 'USB')[mode] in labels if mode < 3 else 'OTHER' in labels
            assert ('WIDE' if wide else 'NARROW') in labels
    assert not gate and af == 0, 'audio left enabled on return'
    return polls, delays, STACK_TOP - low_sp, labels, audio_events


def main():
    stage = int(sys.argv[3]) if len(sys.argv) > 3 else 1
    code = read_app(sys.argv[1], stage)
    data = Path(sys.argv[2]).read_bytes()
    offsets = struct.unpack('<' + 'H' * (len(data)//2), data)
    results = []

    def run(**kwargs):
        r = execute(code, offsets, stage=stage, **kwargs)
        results.append(r)
        return r

    for bad in ('null', 'abi', 'api', 'size', 'beam_get', 'blit_status'):
        run(bad=bad)
    if stage == 1:
        script = (19, 10, 10, 19, 16, 11, 12, 18, 253, 254, 13)
        r = run(keys=script)
        assert r[:2] == (len(script), len(script)-1)
        assert all('KEY: ' + str(k) in r[3] for k in (10, 11, 12, 18))
        assert 'KEY: 16' not in r[3]
        for mode in (1, 2, 3, 4):
            assert run(keys=(13,), mode=mode, wide=False, freq=43350000)[:2] == (1, 0)
        for frozen in (False, True):
            assert run(start=0xffffff9b, frozen=frozen)[:2] == (1500, 1500)
    else:
        for bad in ('bk_read', 'rssi_dbm', 'append_i32', 'audio_path', 'set_af'):
            run(bad=bad)
        # Initial key sample precedes the first squelch poll.
        assert run(keys=(13,))[:2] == (1, 0)
        r = run(keys=(19, 19, 19, 19, 13), sql_values=(1, 3, 1), rssi=-32768)
        assert r[:2] == (5, 3) and not r[4]
        assert 'SQL: OPEN' in r[3] and 'SQL: CLOSED' in r[3] and 'SPK: OFF' in r[3]
        # F held at launch is not an opt-in edge, even with open squelch.
        assert not run(keys=(15, 15, 15, 13), sql_values=(2, 2))[4]
        for mode in (0, 1, 2, 3, 4):
            r = run(keys=(19, 15, 13), mode=mode, wide=False, freq=43350000, sql_values=(2,))
            assert r[:2] == (3, 1)
            expected = [('gate', 0, 0), ('af', 5 if mode == 2 else 1, 0),
                        ('gate', 1, 0), ('gate', 0, 40), ('af', 0, 40)] if mode < 3 else []
            assert r[4] == expected
        # Carrier closes at 80ms, reopens during tail and closes again at 160ms.
        # The final tail must end exactly at 560ms, even across uint32 wrap.
        sql = [1, 2, 1, 3] + [1]*11 + [2, 2]
        keys = [19, 15] + [19]*15 + [15, 13]
        r = run(keys=keys, sql_values=sql, start=0xffffff00, rssi=32767)
        assert all(t in r[3] for t in ('SPK: WAIT', 'SPK: ON', 'SPK: TAIL', 'SPK: OFF'))
        assert r[4] == [('gate', 0, 0), ('af', 1, 0), ('gate', 1, 40),
                        ('gate', 0, 560), ('gate', 1, 600), ('gate', 0, 640), ('af', 0, 640)]
        for frozen in (False, True):
            r = run(keys=(19, 15), sql_values=(2,), start=0xffffff9b, frozen=frozen)
            assert r[:2] == (1501, 1500)
            assert r[4][-2:][0][:2] == ('gate', 0) and r[4][-1][:2] == ('af', 0)
    print(f'test_arm T{stage}: {len(results)} cases, clean Thumb return, only approved API calls, '
          f'no writes outside app stack, max app stack {max(r[2] for r in results)} B')


if __name__ == '__main__':
    main()
