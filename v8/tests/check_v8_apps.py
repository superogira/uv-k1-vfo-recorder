#!/usr/bin/env python3
"""Check flat v8 FAP1 packages and the matching target ELF/bin files."""
import argparse
import struct
import subprocess
import zlib
from pathlib import Path

EXPECTED = {
    'RecordV8.app': ('Record v8', 0x98, 'record'),
    'LibraryV8.app': ('Rec. Library v8', 0x88, 'library'),
    'ClearV8.app': ('Rec. Clear v8', 0x88, 'clear'),
}


def check(path, cross):
    data = path.read_bytes()
    fields = struct.unpack_from('<4sHBBIIHH16s16sIIHH', data)
    magic, hdr, abi, api, size, crc, entry, flags, name, version, vma, caps, assets, acrc = fields
    expected_name, expected_caps, stem = EXPECTED[path.name]
    assert (magic, hdr, abi, api) == (b'FAP1', 2, 1, 5)
    assert name.rstrip(b'\0').decode() == expected_name
    assert version.rstrip(b'\0') == b'0.2.0-v8.0.0'
    assert (entry, flags, vma, caps, assets, acrc) == (0, 5, 0x20000280, expected_caps, 0, 0)
    assert 0 < size <= 4096 and len(data) == 64 + size
    assert zlib.crc32(data[64:]) == crc
    assert (size + 4095) // 4096 <= 64
    assert path.with_name(stem + '.bin').read_bytes() == data[64:]
    elf = path.with_name(stem + '.elf')
    assert not subprocess.check_output([cross + 'nm', '-u', str(elf)]).strip()
    symbols = subprocess.check_output([cross + 'nm', '-P', str(elf)], text=True)
    entry_symbol = [line.split() for line in symbols.splitlines() if line.startswith('app_main ')]
    assert len(entry_symbol) == 1 and int(entry_symbol[0][2], 16) & ~1 == vma
    for symbol in ('spi_wait', 'transfer', 'wait_cs', 'guarded', 'hw_flash_'):
        assert symbol not in symbols
    print(f'{path.name}: {size} B, header v2/API5/CRC/caps/entry/link OK')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cross', default='arm-none-eabi-')
    parser.add_argument('apps', type=Path, nargs='+')
    args = parser.parse_args()
    for app in args.apps:
        check(app, args.cross)
