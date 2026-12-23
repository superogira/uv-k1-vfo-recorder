#!/usr/bin/env python3
"""Pack a relocatable Thumb-1 blob (.bin linked at 0x10000000) into:
  [code+data][nrel:u16][bss_size:u16][rel0:u16]... (.blob) + mem_size (.txt).
blob.ld emits .bss inside the PROGBITS .blob section, so objcopy -O binary
places .bss (all zeros) at the end of .bin; we strip .bss from assets.bin and
record bss_size so load_blob() zeroes .bss cleanly at runtime."""
import struct
import subprocess
import sys
from pathlib import Path

SENTINEL = 0x10000000


def main() -> None:
    if len(sys.argv) != 4:
        sys.exit("usage: pack_blobs.py <in.bin> <in.elf> <out.blob>")
    in_path = Path(sys.argv[1])
    elf_path = Path(sys.argv[2])
    out_blob = Path(sys.argv[3])

    nm_out = subprocess.check_output(
        ["arm-none-eabi-nm", "-P", str(elf_path)], text=True
    )
    syms = {}
    for line in nm_out.splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[0] in ("__bss_start", "__bss_end"):
            syms[parts[0]] = int(parts[2], 16)
    bss_sz = syms["__bss_end"] - syms["__bss_start"]

    raw = in_path.read_bytes()
    if bss_sz > len(raw) or any(b != 0 for b in raw[len(raw) - bss_sz:]):
        sys.exit("unexpected non-zero bytes in .bss tail")
    code = raw[: len(raw) - bss_sz]
    mem_sz = len(raw)
    end = SENTINEL + mem_sz
    relocs = []
    for off in range(0, len(code) - 3, 4):
        val = struct.unpack_from("<I", code, off)[0]
        if SENTINEL <= val < end:
            relocs.append(off)

    padded_len = (len(code) + 1) & ~1
    out = bytearray(code)
    if len(out) < padded_len:
        out.append(0)
    for off in relocs:
        out += struct.pack("<H", off)
    out += struct.pack("<HH", len(relocs), bss_sz)

    out_blob.write_bytes(bytes(out))
    out_blob.with_suffix(".txt").write_text(f"{mem_sz}\n", encoding="utf-8")
    print(f"  blob {out_blob.stem}: code={len(code)} B bss={bss_sz} B mem={mem_sz} B relocs={len(relocs)} packed={len(out)} B")


if __name__ == "__main__":
    main()
