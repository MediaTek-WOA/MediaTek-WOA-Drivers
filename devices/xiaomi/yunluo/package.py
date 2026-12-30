#!/usr/bin/env python3
"""Package the three locally built yunluo test drivers. Invoke at repo root:
python3 -I devices/xiaomi/yunluo/package.py CERT_DIRECTORY NEW_BUILD_NAME [--gpu-only]

No key generation, network requests, timestamp service or machine trust changes.
"""
from pathlib import Path
import datetime
import hashlib
import re
import runpy
import shutil
import struct
import subprocess
import sys
import uuid
import zipfile
from asn1crypto import core

ROOT = Path(__file__).resolve().parents[3]
BUILD = ROOT / 'build'
TOOL = BUILD / 'sign-tool/usr/bin/osslsigncode'
PIN = 'ac629c4d0487a87dee1d35fa9c9b6bbb2fb5b70a7ff705bf4dce7556b0a89778'
DRIVERS = {'keys': ('yunluo_keys', 'YUNB0001'), 'power': ('yunluo_power', 'YBAT0001'),
           'mali': ('yunluomali', 'ARMG0057')}
TARGETS = ','.join('_v100_ARM64_' + s for s in ('Vb','21H2','22H2','24H2','25H2'))


def require(valid, message):
    if not valid:
        raise ValueError(message)


def validate_pe(path):
    b = path.read_bytes()
    pe = struct.unpack_from('<I', b, 60)[0]
    require(b[:2] == b'MZ' and b[pe:pe+6] == b'PE\0\0\x64\xaa', str(path))
    opt = pe + 24
    require(struct.unpack_from('<H', b, opt)[0] == 0x20b, 'Expected PE32+')
    if path.suffix == '.sys':
        require(struct.unpack_from('<H', b, opt+68)[0] == 1, 'Not native')
        require(struct.unpack_from('<II', b, opt+144) == (0,0), 'Expected unsigned build product')
    count = struct.unpack_from('<H', b, pe+6)[0]
    table = opt + struct.unpack_from('<H', b, pe+20)[0]
    sections = [b[table+i*40:table+i*40+8].rstrip(b'\0') for i in range(count)]
    require(b'.impcall' not in sections and len(sections)==len(set(sections)), 'Check PE sections')


def sign(src, dst, pem, key):
    require(not dst.exists(), str(dst))
    subprocess.run([TOOL, 'sign', '-certs', pem, '-key', key, '-h', 'sha256',
                    '-in', src, '-out', dst], check=True, stdin=subprocess.DEVNULL)
    return subprocess.check_output([TOOL, 'verify', '-CAfile', pem, '-in', dst], text=True)


def catalog(dst, driver, inf, digest, ids, extra_pe=()):
    # Reuse the repository's DER encoders, not the other board's CLI / HWIDs.
    fmt = runpy.run_path(str(ROOT / 'devices/xiaomi/rothko/winpe/catalog.py'))
    seq, der, ms, oid, octets, attr, member = (fmt[k] for k in ('seq','der','ms','oid','octets','attr','member'))
    fields = [('OS', TARGETS)] + [('HWID'+str(i+1), 'acpi\\'+v.lower()) for i,v in enumerate(ids)]
    props = seq(*(seq(ms('12.2.1'), octets(attr(k, v))) for k,v in fields))
    # CTL v2 indexes by the raw subject digest. The two unsorted 0.2.7.1
    # catalogs failed Windows' membership lookup (SetupAPI 0xE000024B).
    # Sort the subject identifiers, NOT the differently sized DER sequences.
    items = [(digest,driver.name,True), (hashlib.sha256(inf.read_bytes()).digest(),inf.name,False)]
    for path, extra_digest in extra_pe:
        items.append((extra_digest, path.name, True))
    members = seq(*(member(name,sha,is_pe) for sha,name,is_pe in sorted(items)))
    now = datetime.datetime.now(datetime.timezone.utc).replace(microsecond=0)
    ctl = seq(seq(ms('12.1.1')), octets(uuid.uuid4().bytes_le), core.UTCTime(now).dump(),
              seq(ms('12.1.3'), core.Null().dump()), members, der(0xa0, props))
    unsigned = seq(core.Integer(1).dump(), der(0x31,b''), seq(ms('10.1'),der(0xa0,ctl)),der(0x31,b''))
    with dst.open('xb') as stream:
        stream.write(seq(oid('1.2.840.113549.1.7.2'),der(0xa0,unsigned)))
    return ctl


def main():
    require(Path.cwd().resolve() == ROOT and BUILD.resolve().parent == ROOT, 'Use the driver repository root')
    certdir, label, *options = sys.argv[1:]
    require(options in ([], ['--gpu-only']), 'Expected --gpu-only or no options')
    only_gpu = bool(options)
    mali = BUILD / 'yunluo-mali'
    sys_bytes = (mali/'yunluomali.sys').read_bytes()
    require('AddService=yunluomali_trace,' in (mali/'yunluomali.inf').read_text() and
            (b'Trace.Armed' in sys_bytes or b'Trace.BootLoad' in sys_bytes), 'Refuse unguarded Mali package')
    validate_pe(mali / 'yunluo-watch.exe')
    require(re.fullmatch(r'yunluo-[a-z0-9-]+', label), 'Expected a new yunluo-... build name')
    certdir = Path(certdir).resolve()
    key, pem, cer = (certdir / n for n in ('test.key','test.pem','test.cer'))
    public = subprocess.check_output(['openssl','x509','-in',pem,'-outform','DER'])
    require(hashlib.sha256(public).hexdigest()==PIN and cer.read_bytes()==public,
            'Certificate differs from the previous yunluo touch/UFS package')
    work, package, archive = BUILD / (label+'-catalogs'), BUILD / label, BUILD / (label+'.zip')
    require(not any(x.exists() for x in (work,package,archive)), 'Choose a new build name')
    require(key.is_file() and TOOL.is_file(), 'Missing local signer or signing key')
    work.mkdir(); package.mkdir()
    (package / 'yunluo-touch-test.cer').write_bytes(public)
    for kind,(name,hid) in DRIVERS.items():
        if only_gpu and kind != 'mali':
            continue
        src = BUILD / ('yunluo-'+kind)
        folder = package / kind
        folder.mkdir()
        driver, inf, cat = (folder / (name+x) for x in ('.sys','.inf','.cat'))
        validate_pe(src / driver.name)
        shutil.copyfile(src / inf.name, inf)
        text = inf.read_text(encoding='ascii')
        ids = re.findall(r'(?im)^%[^%]+%\s*=\s*\w+\s*,\s*ACPI\\([A-Z0-9_&]+)\s*$',text)
        require(ids==[hid,'VEN_'+hid[:4]+'&DEV_'+hid[4:]], 'Unexpected HWIDs: '+str(ids))
        require('NTarm64.10.0...19041' in text and cat.name in text and
                '%13%\\'+driver.name in text and 'yunluodod' not in text, 'INF mismatch')
        result = sign(src / driver.name,driver,pem,key)
        digests = re.findall(r'Calculated message digest\s*:\s*([A-Fa-f0-9]{64})\b',result)
        require(len(digests)==1, 'Missing verified PE digest')
        extra_pe = []
        if kind == 'mali' and (src / 'yunluo_mali_umd.dll').is_file():
            umd_src = src / 'yunluo_mali_umd.dll'
            umd_dst = folder / 'yunluo_mali_umd.dll'
            validate_pe(umd_src)
            umd_res = sign(umd_src, umd_dst, pem, key)
            umd_digests = re.findall(r'Calculated message digest\s*:\s*([A-Fa-f0-9]{64})\b', umd_res)
            require(len(umd_digests) == 1, 'Missing verified UMD PE digest')
            extra_pe.append((umd_dst, bytes.fromhex(umd_digests[0])))
        ctl = work / cat.name
        expected_ctl = catalog(ctl,driver,inf,bytes.fromhex(digests[0]),ids,extra_pe=extra_pe)
        sign(ctl,cat,pem,key)
        subprocess.check_output([TOOL,'verify','-CAfile',pem,'-catalog',cat,'-in',driver])
        for umd_dst, _ in extra_pe:
            subprocess.check_output([TOOL,'verify','-CAfile',pem,'-catalog',cat,'-in',umd_dst])
            print('Verified',umd_dst.name,cat.name,flush=True)
        # Verify the signed catalog still contains exactly our CTL and the
        # corresponding flat INF SHA-256, not a hash copied from a prior build.
        signed = cat.read_bytes()
        require(signed.count(expected_ctl)==1 and
                signed.count(hashlib.sha256(inf.read_bytes()).digest())==2 and
                all(('acpi\\'+i.lower()).encode('utf-16le') in signed for i in ids), 'Mismatch in CAT')
        print('Verified',driver.name,cat.name,inf.name,*ids,flush=True)
    tools = package / 'gpu-tests'
    tools.mkdir()
    for name in ('yunluo-kmt.dll','yunluo-jm.exe','yunluo-triangle.exe','LICENSE.txt'):
        src = BUILD / 'yunluo-mali' / name
        if src.suffix != '.txt': validate_pe(src)
        shutil.copyfile(src,tools / name)
    for name in ('umd-probe.exe', 'yunluo-pixels.exe'):
        probe = BUILD / 'yunluo-mali' / name
        if probe.is_file():
            validate_pe(probe)
            shutil.copyfile(probe, tools / probe.name)
    shutil.copyfile(mali / 'yunluo-watch.exe',package / 'yunluo-watch.exe')
    notes = ROOT / 'devices/xiaomi/yunluo'
    shutil.copyfile(notes / 'mali/TRACE.txt',package / 'TRACE.txt')
    if not only_gpu:
        shutil.copyfile(notes / 'TESTING.txt',package / 'TESTING.txt')
    files = sorted(p for p in package.rglob('*') if p.is_file())
    sums = package / 'SHA256SUMS.txt'
    sums.write_text(''.join(hashlib.sha256(p.read_bytes()).hexdigest()+'  '+str(p.relative_to(package))+'\n' for p in files),encoding='ascii')
    with zipfile.ZipFile(archive,'x',zipfile.ZIP_DEFLATED) as z:
        for p in files+[sums]: z.write(p,str(p.relative_to(package)))
    with zipfile.ZipFile(archive) as z:
        require(z.testzip() is None, 'Archive verification failed')
    print(archive,hashlib.sha256(archive.read_bytes()).hexdigest())


if __name__=='__main__':
    main()
