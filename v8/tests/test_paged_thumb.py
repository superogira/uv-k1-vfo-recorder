#!/usr/bin/env python3
"""Execute the combined paged ARM app, copying real leaf bytes on API calls."""
import argparse
import struct
import zlib
from collections import deque
from pathlib import Path
from unicorn import Uc, UC_ARCH_ARM, UC_MODE_THUMB, UC_MODE_MCLASS, UC_HOOK_CODE, UC_HOOK_MEM_WRITE, UC_HOOK_MEM_READ
from unicorn.arm_const import UC_CPU_ARM_CORTEX_M0, UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_R12, UC_ARM_REG_LR, UC_ARM_REG_SP
from check_paged import inspect

FB=0x20005000
VMA,STACK,API,STUB,STOP=0x20000280,0x20004000,0x08001000,0x08000000,0x08000800
SERVICES=('display_clear','print_bold','blit_page','get_key','delay_ms','sys_stack_free_now',
          'cycles_48mhz','draw_frequency','rx_freq','beam_get','bk_read','audio_path','set_af',
          'af_capture_open','af_capture_close','backlight_on','uidivmod','flash_ctl','leaf_load','append_u32','print_tiny','rssi_dbm')
NONE,MENU,EXIT,F,DOWN,STAR=19,10,13,15,12,14
ADC,GPIO,RCC,DMA,DAC=0x40012400,0x50000000,0x40021000,0x40020000,0x40007400


def run(path,offsets,mode='workflow',free=2048,fail_leaf=None,rate=4,modulation=0):
    root,leaves,win_off,win_size,symbols=inspect(path)
    uc=Uc(UC_ARCH_ARM,UC_MODE_THUMB|UC_MODE_MCLASS)
    uc.ctl_set_cpu_model(UC_CPU_ARM_CORTEX_M0)
    uc.mem_map(0x20000000,0x4000); uc.mem_write(VMA,root)
    uc.mem_map(STUB,0x2000)
    table=bytearray(offsets[0]); struct.pack_into('<BBH',table,0,1,5,offsets[0])
    uc.mem_map(FB,4096)
    struct.pack_into('<I',table,4,FB)
    callbacks={STUB+4*i:name for i,name in enumerate(SERVICES)}
    for (addr,name),off in zip(callbacks.items(),offsets[1:]):
        uc.mem_write(addr,b'\x70\x47'); struct.pack_into('<I',table,off,addr|1)
    for i,(off,text) in enumerate(zip(offsets[-3:],('Fusion','F4HWN v8.0.0','11dae87e'))):
        at=API+0x400+0x40*i; uc.mem_write(at,text.encode()+b'\0'); struct.pack_into('<I',table,off,at)
    uc.mem_write(API,bytes(table)); uc.mem_write(STOP,b'\x70\x47')
    uc.reg_write(UC_ARM_REG_R0,API); uc.reg_write(UC_ARM_REG_SP,STACK); uc.reg_write(UC_ARM_REG_LR,STOP|1)
    flash=bytearray(b'\xff'*0x200000)
    mark=struct.pack('<4sIIIBBBB',b'FMP3',0,0x1d800,0x12345678,0,255,0,255)
    flash[0x100000:0x100018]=mark+struct.pack('<I',zlib.crc32(mark))
    radio_frequency=11900000 if modulation else 14500000
    if mode=='browse':
        for base,count in ((0xa0000,2),(0x40000,1)):
            head=struct.pack('<8I',0x334d5256,3,base,base+0x2000,0xa00,48,4000,1)
            flash[base+0x1000:base+0x1024]=head+struct.pack('<I',zlib.crc32(head))
            flash[base+0x1100]=0xa5
            for index in range(count):
                at=base+0x2000+index*0xa00
                payload=bytes([index+33])*2048
                flash[at:at+2048]=payload
                meta=struct.pack('<8I',0x33435256,3,index+1,4096,4000,2048,14500000,zlib.crc32(payload))
                flash[at+0x800:at+0x824]=meta+struct.pack('<I',zlib.crc32(meta))
                flash[at+0x900]=0xa5
    before=bytes(flash)
    script=[(NONE,False),(MENU,False), # initial / home record
            (NONE,False),(MENU,False),(NONE,False),(MENU,False),
            (NONE,False),(F,True),(EXIT,False),(EXIT,False),(EXIT,False), # held while record -> home
            (NONE,False),(DOWN,False),(NONE,False),(MENU,False), # home library
            (NONE,False),(MENU,False),(EXIT,False),
            (NONE,False),(DOWN,False),(NONE,False),(MENU,False), # home clear
            (NONE,False),(STAR,False),(NONE,False),(MENU,False),
            (EXIT,False),(NONE,False),(EXIT,False)]
    if mode=='workflow':
        choices=[]
        for value in range(4,rate,2):
            choices.extend([(F,False),(F,False),(NONE,False)])
        script=script[:3]+choices+script[3:]
    if mode=='adc-mode':
        script=[(NONE,False),(MENU,False),(NONE,False),(MENU,False),(NONE,False),(MENU,False),
                (NONE,False),(F,True),(EXIT,False),(EXIT,False),(NONE,False),(EXIT,False)]
    if mode=='browse':
        script=[(NONE,False),(DOWN,False),(NONE,False),(MENU,False),(NONE,False),(11,False),
                (NONE,False),(EXIT,False),(NONE,False),(EXIT,False)]
    if mode=='low': script=[(EXIT,False)]
    if mode=='loadfail': script=[(NONE,False),(EXIT,False)]
    keys=deque(script)
    regs={RCC+0x34:1,RCC+0x38:1,RCC+0x40:1<<9,RCC+0x3c:0,GPIO:0x6a,
          DAC:0,DAC+8:837,ADC+8:0xe0001,ADC:0,ADC+4:0,ADC+0x30:0,ADC+0x38:4,
          DMA+8:0,DMA+0x30:0,0x40001000:0}
    if mode=='workflow': regs[ADC]=32  # inherited OVR from the idle previous owner
    if mode=='adc-mode': regs[ADC+8]|=0x100
    for page in {address&~4095 for address in (*regs,ADC+0x50)}: uc.mem_map(page,4096)
    now=0; current=-1; carrier=False; capture=False; audible=False
    samples=played=emitted=0; programs=[]; erases=[]; loads=[]; texts=[]; capture_af=[]
    returned=False; low=STACK
    sample_ticks=[]; dac_ticks=[]; pcm=[]
    period={4:12000,6:8000,8:6000}[rate]
    persisted_rate=None

    def cstring(addr):
        data=bytearray()
        for i in range(100):
            b=uc.mem_read(addr+i,1)[0]
            if not b: return data.decode()
            data.append(b)
        raise AssertionError('unterminated text')

    def memory_write(machine,access,address,size,value,data):
        nonlocal low,emitted
        if FB<=address and address+size<=FB+896:
            assert not capture and not audible
            return
        if 0x20000000<=address<STACK:
            if STACK-free<=address and address+size<=STACK:
                low=min(low,address)
            else:
                assert VMA+len(root)<=address and address+size<=symbols['__root_end'], f'unsafe target write {address:#x}'
            return
        assert address in regs, f'forbidden MMIO write {address:#x}'
        if address==ADC:
            assert value==0xffffffcd; regs[address]=0; return
        if address==ADC+8:
            regs[address]=value&~(1<<22)
            if value&(1<<22): regs[ADC]=2
            return
        if address==DAC+8 and audible:
            dac_ticks.append(now); pcm.append(value)
            emitted+=1
        regs[address]=value

    def memory_read(machine,access,address,size,value,data):
        nonlocal samples
        assert address in regs or address==ADC+0x50, f'forbidden MMIO read {address:#x}'
        if address==ADC+0x50:
            assert capture and regs[ADC]==2
            sample_ticks.append(now)
            samples+=1; regs[ADC]=0; val=2048+(samples&127)
        else: val=regs[address]
        machine.mem_write(address,struct.pack('<I',val))

    def callback(machine,address,size,data):
        nonlocal now,current,carrier,capture,audible,played,emitted,returned,low,persisted_rate,radio_frequency
        sp=machine.reg_read(UC_ARM_REG_SP)
        assert sp>=STACK-free, f'stack limit exceeded {STACK-sp} > {free}'
        low=min(low,sp)
        if address==STOP:
            returned=True; machine.emu_stop(); return
        name=callbacks[address]
        a,b,c,d=[machine.reg_read(r) for r in (UC_ARM_REG_R0,UC_ARM_REG_R1,UC_ARM_REG_R2,UC_ARM_REG_R3)]
        ret=0; rem=0
        if name in ('display_clear','draw_frequency','print_bold','print_tiny','blit_page','rssi_dbm'):
            assert not capture and not audible, f'UI/RSSI inside timed audio: {name}'
        if name=='sys_stack_free_now': ret=free-(STACK-sp)
        elif name=='get_key':
            assert not capture and not audible
            if current==8: ret=NONE
            else:
                assert keys, f'extra key in leaf {current}, texts {texts[-8:]}'
                ret,carrier=keys.popleft()
        elif name=='leaf_load':
            assert not capture and not audible and 0<=a<len(leaves)
            loads.append(a)
            if a==fail_leaf: ret=0
            else:
                preserved=bytes(machine.mem_read(VMA,win_off))
                machine.mem_write(VMA+win_off,b'\0'*win_size)
                machine.mem_write(VMA+win_off,leaves[a])
                machine.ctl_remove_cache(VMA+win_off,VMA+win_off+win_size)
                assert bytes(machine.mem_read(VMA,win_off))==preserved
                current=a; ret=1
        elif name=='cycles_48mhz': ret=now&0xffffffff; now+=500
        elif name=='delay_ms': now+=a*48000
        elif name=='rx_freq': ret=radio_frequency
        elif name=='draw_frequency': assert (a,b,c)==(radio_frequency,0,0)
        elif name=='beam_get':
            channel=bytearray(44); channel[12]=modulation  # app_beam_channel_t.modulation
            machine.mem_write(a,bytes(channel))
        elif name=='bk_read': assert a==0x0c; ret=2 if carrier else 0
        elif name=='audio_path':
            if current==10:
                if a: audible=True; played+=1
                elif audible: audible=False
        elif name=='af_capture_open':
            assert current==7 and not capture
            capture=True; regs[GPIO]|=3<<8; regs[DAC]=0x3f
        elif name=='af_capture_close': assert capture; capture=False
        elif name=='rssi_dbm': ret=-93
        elif name=='set_af':
            if capture:
                capture_af.append(a)
                assert a in (0,1), f'capture AF selector must be FM or muted, got {a}'
        elif name=='print_tiny':
            assert c+6<=56 and b<128 and d==0
            text=cstring(a); assert b+len(text)*4<=128, (text,b)
            assert struct.unpack('<I',machine.mem_read(sp,4))[0]==1
            assert 'EXIT' not in text
            if text=='-93dBm': assert (b,c)==(104,0)
            if text in ('FM','AM'): assert (b,c)==(103,8)
            texts.append(text)
        elif name=='print_bold':
            text=cstring(a); assert 'EXIT' not in text
            assert d<7
            if current==0 and b==16 and 2<=d<=4:
                assert all(pixel&0x10 for pixel in machine.mem_read(FB+128,128)), 'menu separator missing'
            if text in ('RECORDING','SAVING'):
                assert bytes(machine.mem_read(FB+4*128,128))==bytes(128), 'status row not cleared'
            row=bytearray(machine.mem_read(FB+d*128,128))
            for index,char in enumerate(text):
                if char!=' ' and b+index<128: row[b+index]|=0x15
            machine.mem_write(FB+d*128,bytes(row))
            texts.append(text)
        elif name=='append_u32':
            text=str(b).encode(); machine.mem_write(a,text); ret=a+len(text)
        elif name=='blit_page': assert a==8
        elif name=='uidivmod': ret,rem=divmod(a,b)
        elif name=='flash_ctl':
            assert not capture and not audible
            op,at,buf,n=a,b,c,d
            assert at<len(flash) and n<=256
            if op==0: machine.mem_write(buf,struct.pack('<IIIHH',len(flash),0,0x17000,4096,256))
            elif op==6: assert at%4096==0 and not buf and not n
            elif op==1:
                assert n and at+n<=len(flash); machine.mem_write(buf,bytes(flash[at:at+n]))
            elif op in (2,3):
                assert 0xa1000<=at<0xc0000
                if op==2:
                    assert at%4096==0 and not buf and not n
                    if len(erases)==31:
                        persisted_rate=struct.unpack_from('<I',flash,0xa1018)[0]
                        assert persisted_rate==rate*1000
                        assert struct.unpack_from('<I',flash,0xa2810)[0]==persisted_rate
                        assert struct.unpack_from('<II',flash,0xa1000)==(0x344d5256,4)
                        assert struct.unpack_from('<II',flash,0xa2800)==(0x34435256,4)
                        assert struct.unpack_from('<I',flash,0xa2820)[0]==modulation
                        assert zlib.crc32(flash[0xa2800:0xa2824])==struct.unpack_from('<I',flash,0xa2824)[0]
                    erases.append(at); flash[at:at+4096]=b'\xff'*4096
                else:
                    assert n and at%256==0 and flash[at:at+n]==b'\xff'*n
                    programs.append(at); flash[at:at+n]=machine.mem_read(buf,n)
            else: raise AssertionError(op)
        elif name=='display_clear': machine.mem_write(FB,bytes(896))
        else: assert name in ('set_af','backlight_on')
        machine.reg_write(UC_ARM_REG_R0,ret&0xffffffff); machine.reg_write(UC_ARM_REG_R1,rem)
        for reg in (UC_ARM_REG_R2,UC_ARM_REG_R3,UC_ARM_REG_R12): machine.reg_write(reg,0xa5a5a5a5)

    uc.hook_add(UC_HOOK_CODE,callback,begin=STUB,end=STOP)
    uc.hook_add(UC_HOOK_MEM_WRITE,memory_write,begin=0x20000000,end=STACK-1)
    uc.hook_add(UC_HOOK_MEM_WRITE,memory_write,begin=FB,end=FB+895)
    uc.hook_add(UC_HOOK_MEM_WRITE,memory_write,begin=0x40000000,end=0x50001000)
    uc.hook_add(UC_HOOK_MEM_READ,memory_read,begin=0x40000000,end=0x50001000)
    uc.emu_start(VMA|1,0,count=100000000)
    assert returned and not keys and not capture and not audible
    assert bytes(uc.mem_read(VMA,len(root)))==root
    assert bytes(uc.mem_read(API,len(table)))==bytes(table)
    assert flash[:0xa1000]==before[:0xa1000] and flash[0xc0000:]==before[0xc0000:]
    if mode=='workflow':
        assert samples==4096 and emitted==4096 and played==1
        assert 1 in capture_af
        assert len(erases)==62 and len(programs)==12
        assert set(loads)==set(range(11))
        assert 'CLEARED' in texts and 'PLAY OK' in texts
        assert 'Rx Recorder' in texts and ('AM' if modulation else 'FM') in texts and '-93dBm' in texts and f'{rate}kHz' in texts
        assert 'RECORDING' in texts and 'SAVING' in texts and 'PLAYING' in texts
        assert texts.index('RECORDING')<texts.index('SAVING',texts.index('RECORDING'))
        assert persisted_rate==rate*1000
        assert all(b-a==period for a,b in zip(sample_ticks,sample_ticks[1:]))
        assert all(b-a==period for a,b in zip(dac_ticks,dac_ticks[1:]))
        assert regs[GPIO]==0x6a and not regs[RCC+0x3c] and not regs[DAC] and regs[DAC+8]==837
    elif mode=='browse':
        assert 'S4 0/2' in texts and 'S1 0/1' in texts
        assert not samples and not emitted and not programs and not erases
    elif mode=='adc-mode':
        assert samples==0 and emitted==0 and len(programs)==2 and len(erases)==31
        assert 'ADC MODE' in texts
    else:
        assert not programs and not erases
        assert ('LOW RAM' if mode=='low' else 'LEAF LOAD FAILED') in texts
    print(f'paged exact Thumb {mode}/{rate}k/{"AM" if modulation else "FM"}: {len(loads)} loads, {STACK-low} B observed stack, {samples} ADC/{emitted} DAC samples')


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__);parser.add_argument('build',type=Path);args=parser.parse_args()
    raw=(args.build/'abi.bin').read_bytes(); offsets=struct.unpack('<'+'H'*(len(raw)//2),raw)
    for rate in (4,6,8):
        for modulation in (0,1):
            run(args.build/'RecorderV8.app',offsets,'workflow',free=1536,rate=rate,modulation=modulation)
    run(args.build/'RecorderV8.app',offsets,'browse',free=1536)
    run(args.build/'RecorderV8.app',offsets,'adc-mode',free=1536)
    run(args.build/'RecorderV8.app',offsets,'low',free=1024)
    run(args.build/'RecorderV8.app',offsets,'loadfail',fail_leaf=0)
