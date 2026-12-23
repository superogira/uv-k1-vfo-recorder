#!/usr/bin/env python3
"""Validate the exact diagnostic package and native ARM link output."""
import struct
import subprocess
import sys
import zlib
from pathlib import Path


def read_app(path, stage=1):
    data = Path(path).read_bytes()
    fields = struct.unpack_from('<4sHBBIIHH16s16sIIHH', data)
    magic, hdr, abi, api, size, crc, entry, flags, name, version, vma, caps, assets, acrc = fields
    assert (magic, hdr, abi, api) == (b'FAP1', 1, 1, 3)
    stage = str(stage)
    assert stage in ('1', '2', '3', '4', '4a', '5', '5a', '5b', 'loud',
                     'short-record', 'short-library', 'burst-record', 'burst-library', 'burst-clear')
    expected_name = {'loud': 'VFO S3 LOUD', 'short-record': 'VFO Record',
                     'short-library': 'VFO Library', 'burst-record': 'Record',
                     'burst-library': 'Rec. Library',
                     'burst-clear': 'Rec. Clear'}.get(stage, f'VFO Rec T{stage.upper()}')
    expected_version = ('0.1.4-beta.8' if stage.startswith('burst-') else
                        '0.1.2-beta.3' if stage.startswith('short-') else
                        '0.1.1-loud.1' if stage == 'loud' else f'0.1.1-test.{stage}')
    assert name.rstrip(b'\0') == expected_name.encode('ascii')
    assert version.rstrip(b'\0') == expected_version.encode('ascii')
    expected_caps = {'1': 0x10, '2': 0x10, '3': 0x18, '4': 0x08, '4a': 0x08,
                     '5': 0x08, '5a': 0x18, '5b': 0x08, 'loud': 0x08,
                     'short-record': 0x18, 'short-library': 0x08,
                     'burst-record': 0x18, 'burst-library': 0x08, 'burst-clear': 0x08}[stage]
    assert (entry, flags, vma, caps, assets, acrc) == (0, 5, 0x20000280, expected_caps, 0, 0)
    assert 0 < size <= 4096 and len(data) == 64 + size
    code = data[64:]
    assert zlib.crc32(code) == crc
    return code


def main():
    path, elf, cross, *stage = sys.argv[1:]
    stage = stage[0] if stage else '1'
    code = read_app(path, stage)
    assert not subprocess.check_output([cross + 'nm', '-u', elf]).strip()
    syms = subprocess.check_output([cross + 'nm', '-P', elf], text=True)
    entries = [s.split() for s in syms.splitlines() if s.startswith('app_main ')]
    assert len(entries) == 1 and int(entries[0][2], 16) & ~1 == 0x20000280
    assert Path(elf).with_suffix('.bin').read_bytes() == code
    forbidden = ('load_blob', 'hw_flash_', 'hw_capture_', 'spi_xfer', 'blob_entry',
                 'flash_write_allowed', 'clip_hdr_', 'rec_cfg_', 'clip_slot_addr')
    if stage not in ('3', '5a', '5b', 'loud', 'short-record', 'short-library', 'burst-record', 'burst-library'):
        forbidden += ('adpcm_',)
    if stage in ('4a', '5b', 'loud'):
        forbidden += ('t5_probe_', 't5_program_', 'recorder_wire_', 'adpcm_encode')
    if stage == 'loud':
        forbidden += ('rs_scan', 'rs_validate_clip', 'rs_read_payload_page')
    if stage in ('short-library', 'burst-library', 'burst-clear'):
        forbidden += ('t5_program_', 'recorder_wire_', 'recorder_page_program', 'adpcm_encode')
    if stage in ('5a', 'short-record', 'burst-record'):
        forbidden += ('adpcm_decode',)
    for symbol in forbidden:
        assert symbol not in syms
    print(f'check_diagnostic: {len(code)} B, no assets, correct FAP1/CRC/entry/caps, no undefined symbols')


if __name__ == '__main__':
    main()
