#!/usr/bin/env python3
"""Validate the FLV2 package, root BSS and bounded leaf images."""
import argparse
import struct
import subprocess
import zlib
from pathlib import Path


def inspect(path, cross='arm-none-eabi-'):
    data=path.read_bytes()
    fields=struct.unpack_from('<4sHBBIIHH16s16sIIHH',data)
    assert fields[:4]==(b'FAP1',2,1,5)
    magic,hdr,abi,api,size,crc,entry,flags,name,version,vma,caps,assets,acrc=fields
    assert (entry,flags,vma,caps,assets,acrc)==(0,0x1001,0x20000280,0x98,0,0)
    assert name.rstrip(b'\0')==b'Rx Recorder' and version.rstrip(b'\0')==b'0.2.7'
    body=data[64:]
    assert len(body)==size and zlib.crc32(body)==crc
    leaf_magic,root_crc,root_off,root_size,win_off,win_size,count=struct.unpack_from('<IIHHHHB3x',body)
    assert leaf_magic==0x32564c46 and count==11 and win_size==0x580
    assert win_off+win_size==4096 and root_size<=win_off
    assert root_off>=(20+count*12) and root_off%4==0
    root=body[root_off:root_off+root_size]
    assert zlib.crc32(root)==root_crc
    leaves=[]
    last=root_off+root_size
    for i in range(count):
        off,n,reserved,c=struct.unpack_from('<IHHI',body,20+12*i)
        assert off>=last and off%4==0 and 0<n<=win_size and reserved==0 and off+n<=len(body)
        leaf=body[off:off+n]
        assert zlib.crc32(leaf)==c
        leaves.append(leaf)
        last=off+n
    elf=path.with_name('recorder.elf')
    assert not subprocess.check_output([cross+'nm','-u',str(elf)]).strip()
    symbols={}
    for line in subprocess.check_output([cross+'nm','-P',str(elf)],text=True).splitlines():
        row=line.split()
        if len(row)>=3: symbols[row[0]]=int(row[2],16)
    assert symbols['app_main']==vma and symbols['__root_end']<=vma+win_off
    assert symbols['state']>=vma+root_size
    assert symbols['state']+2100<=vma+win_off
    assert all(address & ~1==vma+win_off for name,address in symbols.items() if name.startswith('entry_leaf_'))
    print(f'paged package: root {root_size} B + state {symbols["__root_end"]-vma-root_size} B, '
          f'window {win_size} B, {count} CRC-valid leaves, {1+(size+4095)//4096} pool pages')
    return root,leaves,win_off,win_size,symbols


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('app',type=Path)
    parser.add_argument('--cross',default='arm-none-eabi-')
    args=parser.parse_args()
    inspect(args.app,args.cross)
