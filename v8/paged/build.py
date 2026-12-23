#!/usr/bin/env python3
"""Build the root and private leaves with the pinned v8 packer."""
import argparse
import subprocess
from pathlib import Path

LEAVES = ('home', 'record_ui', 'library_ui', 'clear_ui', 'guard', 'erase',
          'write', 'capture', 'scan', 'load', 'play')


def build(out, cross, python):
    out.mkdir(parents=True, exist_ok=True)
    flags = [cross+'gcc', '-mcpu=cortex-m0plus', '-mthumb', '-std=c11', '-Os',
             '-ffreestanding', '-fno-builtin', '-ffunction-sections', '-fdata-sections',
             '-fno-common', '-fno-jump-tables', '-fstack-usage', '-Wall', '-Wextra', '-Werror',
             '-Iv8/sdk', '-Iv8/src', '-Iv8/paged', '-Isrc']
    objects = []
    for name in ('root', *('leaf_'+n for n in LEAVES)):
        obj = out/(name+'.o')
        subprocess.run(flags+['-DREC_LEAF_ENTRY=entry_'+name, '-c',
                             'v8/paged/'+name+'.c', '-o', str(obj)], check=True)
        objects.append(str(obj))
    subprocess.run(flags+['-c', 'src/adpcm.c', '-o', str(out/'codec.o')], check=True)
    objects.append(str(out/'codec.o'))
    elf = out/'recorder.elf'
    subprocess.run([cross+'gcc', '-mcpu=cortex-m0plus', '-mthumb', '-nostdlib',
                    '-nostartfiles', '-Tv8/paged/app.ld',
                    '-Wl,--gc-sections,--build-id=none,--no-warn-rwx-segments,-Map='+str(out/'recorder.map'),
                    *objects, '-o', str(elf)], check=True)
    for section, name in [('.app', 'root'), *((f'.leaf{i}', n) for i, n in enumerate(LEAVES))]:
        subprocess.run([cross+'objcopy', '-O', 'binary', '-j', section, str(elf),
                        str(out/(name+'.bin'))], check=True)
    command = [python, '-I', 'v8/sdk/pack_app.py', str(out/'root.bin'), str(out/'RecorderV8.app'),
               '--name', 'Rx Recorder', '--ver', '0.2.6', '--api-min', '5',
               '--vma', '0x20000280', '--require', 'sysinfo', '--require', 'beam2',
               '--require', 'flashrw', '--win-size', '0x580']
    for name in LEAVES:
        command += ['--leaf', str(out/(name+'.bin'))]
    subprocess.run(command, check=True)


def host_test(out, cc, python):
    host=out/'host'
    host.mkdir(parents=True,exist_ok=True)
    sdk=out/'host-sdk'/'app_api.h'
    subprocess.run([python,'-I','v8/tests/host_sdk.py','v8/sdk/app_api.h',str(sdk)],check=True)
    flags=[cc,'-O2','-std=c11','-Wall','-Wextra','-Werror','-Wno-unused-function',
           '-DHOST_TEST','-I'+str(sdk.parent),'-Iv8/paged','-Iv8/src','-Isrc']
    objects=[]
    for name in LEAVES:
        obj=host/('leaf_'+name+'.o')
        subprocess.run(flags+['-DREC_LEAF_ENTRY=entry_leaf_'+name,'-c',
                              'v8/paged/leaf_'+name+'.c','-o',str(obj)],check=True)
        objects.append(str(obj))
    test=host/'test-paged'
    subprocess.run(flags+['v8/tests/test_paged.c','v8/src/recorder_v8_flash.c',
                          'v8/src/recorder_v8_guard.c','src/adpcm.c',*objects,'-o',str(test)],check=True)
    subprocess.run([str(test)],check=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('out', type=Path)
    parser.add_argument('--cross', default='arm-none-eabi-')
    parser.add_argument('--python', default='python3')
    parser.add_argument('--host-only', action='store_true')
    parser.add_argument('--cc', default='cc')
    args = parser.parse_args()
    if args.host_only:
        host_test(args.out,args.cc,args.python)
    else:
        build(args.out, args.cross, args.python)
