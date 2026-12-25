#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Apfelkern: generate display data only in the private launcher scratch directory."""
import argparse
from contextlib import contextmanager
import os
from pathlib import Path
import plistlib
import re
import tempfile
import subprocess

RESOURCE = 'System/Library/PrivateFrameworks/AppleSystemInfo.framework/Versions/A/Resources/AppleSystemInfo.loctable'
MODEL = 'Apfelkern PC (Native)'
FILE = 'apfelkern-about.loctable'


def host_cpu():
    for line in Path('/proc/cpuinfo').read_text().splitlines():
        k, _, v = line.partition(':')
        if k.strip()=='model name':
            brand=' '.join(v.split())
            return brand if re.fullmatch(r'[ -~]{1,96}',brand) else None
    return None


def generate(root, processor=None):
    root=Path(root).resolve(strict=True)
    path=root/RESOURCE
    if path.resolve(strict=True)!=path or not path.is_file() or path.stat().st_size>131072:
        raise ValueError('unexpected AppleSystemInfo input')
    identity=root/'System/Library/Caches/idroid/identity'
    if identity.resolve(strict=True)!=identity or 'board=MacBookPro16,2' not in identity.read_text().splitlines():
        raise ValueError('not the prepared Intel profile')
    obj=plistlib.loads(path.read_bytes())
    if obj.get('en',{}).get('MacBookPro')!='MacBook Pro':
        raise ValueError('unknown family key')
    # This Intel parser splits off a final pair of parentheses as a subtitle.
    # Keep the requested parentheses in the heading and the subtitle empty.
    for locale, table in obj.items():
        if locale=='LocProvenance' or not isinstance(table,dict):
            continue
        if 'MacBookPro' in table:
            table['MacBookPro']=MODEL+' ()'
        if processor:
            # Intel's CPU family table has no AMD entry. Keep the speed
            # field and the localized word order from the OS.
            if 'UnknownCPUKind' in table:
                table['UnknownCPUKind']=processor
            # ASI requests the Intel-specific key on this platform, even
            # though the bundled table ships only the generic one.
            fmt=table.get('SpeedAndTypeFormat','%1$@ %2$@')
            if isinstance(fmt,str) and '%1$@' in fmt:
                table['IntelSpeedAndTypeFormat']=fmt.replace('%2$@',processor.replace('%','%%'))
    return plistlib.dumps(obj,fmt=plistlib.FMT_BINARY,sort_keys=False)


def prepare(root, scratch, cpu=False):
    scratch=Path(scratch).resolve(strict=True)
    root=Path(root).resolve(strict=True)
    if scratch.is_relative_to(root) or scratch.stat().st_uid!=os.getuid():
        raise ValueError('expected a separate, private scratch directory')
    data=generate(root,host_cpu() if cpu else None)
    target=scratch/FILE
    with tempfile.NamedTemporaryFile(dir=scratch,delete=False) as f:
        name=Path(f.name)
        try:
            f.write(data)
            f.flush()
            os.fchmod(f.fileno(),0o400)
            # Publish atomically, refusing to replace any pre-existing file.
            os.link(name,target)
        finally:
            name.unlink(missing_ok=True)
    return target


@contextmanager
def display_table(root, scratch, cpu=False):
    target=prepare(root,scratch,cpu)
    inode=target.stat().st_ino
    try:
        yield target
    finally:
        if target.exists() and target.lstat().st_ino==inode:
            target.unlink()


def hardware_data(monitor):
    def number(path):
        try:return int(Path(path).read_text().strip())
        except (OSError,ValueError):return 0
    cores=0
    try:
        seen=set()
        for cpu in Path('/sys/devices/system/cpu').glob('cpu[0-9]*/topology'):
            first=int((cpu/'physical_package_id').read_text())
            second=int((cpu/'core_id').read_text())
            if first>=0 and second>=0:seen.add((first,second))
        cores=len(seen)
    except (ValueError,OSError): pass
    base='/sys/devices/system/cpu/cpu0/'
    mhz=number(base+'cpufreq/base_frequency')//1000 or number(base+'acpi_cppc/nominal_freq')
    peak=number(base+'cpufreq/cpuinfo_max_freq')//1000
    total=0
    try:
        # The kernel DMI inventory lists DIMMs. Do not report page allocator
        # capacity as installed RAM or read the EEPROM containing serials.
        info=subprocess.check_output(['/usr/bin/udevadm','info','-q','property','-p','/sys/devices/virtual/dmi/id'],
             text=True,stderr=subprocess.DEVNULL,timeout=1.5)
        total=sum(map(int,re.findall(r'^MEMORY_DEVICE_[0-9]+_SIZE=([0-9]+)$',info,re.M)))
    except (OSError,ValueError,subprocess.SubprocessError):pass
    w=h=0
    if monitor:
        try:
            xrandr=subprocess.check_output(['/usr/bin/xrandr','--listactivemonitors'],text=True,stderr=subprocess.DEVNULL,timeout=1.5)
            for line in xrandr.splitlines():
                fields=line.split()
                if len(fields)<4 or monitor not in fields[3:]:continue
                m=re.match(r'\d+/(\d+)x\d+/(\d+)',fields[2])
                if m:w,h=map(int,m.groups())
                break
        except (OSError,ValueError,subprocess.SubprocessError):pass
    return ','.join(map(str,(cores,mhz,peak,total,w,h)))


def panel_identity(monitor):
    """Pass only the public model fields from a matching external EDID."""
    if not monitor or not re.fullmatch(r'(DP|HDMI)-[0-9]+',monitor):
        return None
    key=monitor.replace('HDMI-', 'HDMI-A-')
    match=[]
    for path in Path('/sys/class/drm').glob('card[0-9]*-'+key+'/edid'):
        if not re.fullmatch(r'card[0-9]+-'+key,path.parent.name):
            continue
        try:
            with path.open('rb') as f:
                data=f.read(128)
        except OSError:
            continue
        if len(data)!=128 or data[:8]!=bytes.fromhex('00ffffffffffff00') or sum(data)%256:
            continue
        vendor=int.from_bytes(data[8:10],'big')
        product=int.from_bytes(data[10:12],'little')
        for index in (54,72,90,108):
            if data[index:index+5]!=bytes.fromhex('000000fc00'): continue
            model=data[index+5:index+18].split(b'\n')[0].strip()
            if 0<vendor<32768 and product and re.fullmatch(rb'[ -~]{1,13}',model):
                match.append(f'{vendor},{product},'+model.decode('ascii'))
    return match[0] if len(match)==1 else None


def video_device():
    """Only pair an unambiguous physical card with its Vulkan name."""
    try:
        result=subprocess.check_output(['/usr/bin/nvidia-smi','--query-gpu=name,memory.total','--format=csv,noheader,nounits'],
                     text=True,stderr=subprocess.DEVNULL,timeout=2)
        rows=result.splitlines()
        if len(rows)==1:
            model,sep,size=rows[0].rpartition(', ')
            if sep and re.fullmatch(r'[ -~]{1,255}',model) and 0<int(size)<=(1<<22):
                return model,int(size)
    except (OSError,ValueError,subprocess.SubprocessError):
        pass
    return None


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('root',type=Path)
    parser.add_argument('scratch',type=Path)
    parser.add_argument('--cpu',action='store_true',help='resolve unknown CPU only from the current host')
    args=parser.parse_args()
    print(prepare(args.root,args.scratch,args.cpu))
