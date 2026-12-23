#!/usr/bin/env python3
import struct
import sys
import zlib
from pathlib import Path

APP = Path(sys.argv[1] if len(sys.argv) > 1 else "build/VfoRecorder.app")
data = APP.read_bytes()
assert len(data) >= 64
magic, hv, abi, api_min, code_size, code_crc, entry, flags, name, ver, vma, caps, asset_size, asset_crc = struct.unpack_from("<4sHBBIIHH16s16sIIHH", data)
assert magic == b"FAP1"
assert hv == 1 and abi == 1
assert api_min >= 3
assert code_size <= 4096 and code_size > 0
assert entry == 0 and vma == 0x20000280
assert caps == 0x18
assert flags & 0x1 and flags & 0x4 and not flags & 0x2
assert len(data) == 64 + code_size + asset_size
assert zlib.crc32(data[64:64 + code_size]) & 0xffffffff == code_crc
assert zlib.crc32(data[64 + code_size:]) & 0xffff == asset_crc
print(f"check_app: ok name={name.split(bytes([0]))[0].decode()} code={code_size} assets={asset_size}")
