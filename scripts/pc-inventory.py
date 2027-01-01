#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Tuxintosh: generate display data only in the private launcher scratch directory."""
import argparse
from contextlib import contextmanager
import os
from pathlib import Path
import plistlib
import re
import tempfile
import subprocess

RESOURCE = 'System/Library/PrivateFrameworks/AppleSystemInfo.framework/Versions/A/Resources/AppleSystemInfo.loctable'
MODEL = 'Tuxintosh PC'
FILE = 'tuxintosh-about.loctable'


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
    for locale, table in obj.items():
        if locale=='LocProvenance' or not isinstance(table,dict):
            continue
        if 'MacBookPro' in table:
            table['MacBookPro']=MODEL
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


def panel_identity(monitor, drm=Path('/sys/class/drm')):
    """Pass only the public model fields from a matching display EDID."""
    if not monitor or not re.fullmatch(r'(DP|eDP|HDMI)-[0-9]+',monitor):
        return None
    key=monitor.replace('HDMI-', 'HDMI-A-')
    match=[]
    for path in Path(drm).glob('card[0-9]*-'+key+'/edid'):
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


MESA_VENDORS = {'amd': 0x1002, 'intel': 0x8086}


def _drm_vram_mib(device, vendor_id=None):
    # amdgpu exposes the total in sysfs. Intel's i915 does not, so use a
    # driver-provided local-memory attribute or Intel's discrete local-memory
    # BAR2. Do not mistake BAR0 MMIO for VRAM.
    for name in ('mem_info_vram_total', 'lmem_total_bytes', 'vram_total_bytes'):
        path = device / name
        if not path.is_file():
            continue
        try:
            total = int(path.read_text())
        except (OSError, ValueError):
            if vendor_id == 0x8086:
                continue
            return None
        if 0 < total <= 1 << 42:
            return total >> 20
        if vendor_id != 0x8086:
            return None
    try:
        lines = (device / 'resource').read_text().splitlines()
    except OSError:
        lines = []

    def bar_size(line):
        fields = line.split()
        if len(fields) < 3:
            return None
        try:
            start, end = int(fields[0], 16), int(fields[1], 16)
        except ValueError:
            return None
        if end < start:
            return None
        total = end - start + 1
        return total if 0 < total <= 1 << 42 else None

    if vendor_id == 0x8086:
        # Without Resizable BAR, i915 exposes a small 256 MiB local-memory
        # aperture in BAR2 rather than the card's total VRAM. Do not report
        # that as discrete VRAM; omitting the override lets the caller use
        # safe defaults instead of a bogus capacity.
        minimum_discrete_bar = 512 << 20
        total = bar_size(lines[2]) if len(lines) > 2 else None
        if total:
            return total >> 20 if total >= minimum_discrete_bar else None
        # Some Intel sysfs layouts expose BAR2 through resource2 only. A
        # missing/zero BAR2 must not fall back to an unrelated small BAR0.
        try:
            total = (device / 'resource2').stat().st_size
        except OSError:
            total = 0
        if minimum_discrete_bar <= total <= 1 << 42:
            return total >> 20
        return None
    bars = [total for line in lines if (total := bar_size(line))]
    if bars:
        return max(bars) >> 20
    try:
        total = (device / 'resource2').stat().st_size
    except OSError:
        total = 0
    if 0 < total <= 1 << 42:
        return total >> 20
    return None


def _mesa_video_device(env, drm, vendor_id):
    # The PCI marketing name can omit Mesa's suffix. intel_display.h accepts
    # a VRAM override only for an exact match with the GPU host's Vulkan name.
    node = env.get('TUXINTOSH_RENDER_NODE')
    if node:
        node = Path(node).resolve()
        if node.parent != Path('/dev/dri') or not re.fullmatch(r'renderD[0-9]+', node.name):
            return None
    devices = []
    for render in drm.glob('renderD[0-9]*'):
        if node and node.name != render.name:
            continue
        device = render / 'device'
        try:
            if int((device / 'vendor').read_text(), 16) == vendor_id:
                devices.append(device)
        except (OSError, ValueError):
            continue
    if len(devices) != 1:
        return None
    device = devices[0]
    try:
        pci_id = int((device / 'device').read_text(), 16)
    except (OSError, ValueError):
        return None
    mib = _drm_vram_mib(device, vendor_id)
    if not mib or mib > 1 << 22:
        return None

    probe = dict(env, LC_ALL='C')
    if vendor_id == 0x8086:
        for key in ('DRI_PRIME', 'MESA_VK_DEVICE_SELECT', 'VK_LOADER_DEVICE_SELECT',
                    'MESA_VK_DEVICE_SELECT_FORCE_DEFAULT_DEVICE', 'VK_LOADER_DRIVERS_SELECT',
                    'VK_LOADER_DRIVERS_DISABLE', 'LIBGL_ALWAYS_SOFTWARE', 'GALLIUM_DRIVER',
                    'LP_NUM_THREADS'):
            probe.pop(key, None)
    if env.get('TUX_GPU_ICD'):
        probe.update(VK_DRIVER_FILES=env['TUX_GPU_ICD'], VK_ICD_FILENAMES=env['TUX_GPU_ICD'])
    summary = subprocess.check_output(['/usr/bin/vulkaninfo', '--summary'], env=probe,
                                      text=True, stderr=subprocess.DEVNULL, timeout=2)
    matches = []
    for block in re.split(r'(?m)^GPU[0-9]+:', summary)[1:]:
        fields = dict(re.findall(r'(?m)^[ \t]*(\w+)[ \t]*=[ \t]*(.+)$', block))
        # Integrated GPUs share system RAM and are not dedicated VRAM.
        try:
            vendor = int(fields.get('vendorID', '0'), 16)
            device_id = int(fields.get('deviceID', '0'), 16)
        except ValueError:
            continue
        if (fields.get('deviceType') == 'PHYSICAL_DEVICE_TYPE_DISCRETE_GPU'
                and vendor == vendor_id and device_id == pci_id):
            matches.append(fields.get('deviceName', ''))
    if len(matches) == 1 and re.fullmatch(r'[ -~]{1,255}', matches[0]):
        return matches[0], mib
    return None


def _amd_video_device(env, drm):
    return _mesa_video_device(env, drm, MESA_VENDORS['amd'])


def _intel_video_device(env, drm):
    return _mesa_video_device(env, drm, MESA_VENDORS['intel'])


def video_device(env=None, drm=Path('/sys/class/drm')):
    """Only pair an unambiguous physical card with its Vulkan name."""
    if env is None:
        env = os.environ
    try:
        vendor = env.get('TUX_GPU_VENDOR')
        if vendor in MESA_VENDORS:
            return _mesa_video_device(env, drm, MESA_VENDORS[vendor])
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
