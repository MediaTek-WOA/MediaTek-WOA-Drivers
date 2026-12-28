#!/usr/bin/python3
"""Package the tested CNBYDJPE layout, always to a new image. Run with python3 -I.
No device I/O, host certificate installation, BCD changes or UFS driver changes.
"""
from pathlib import Path
import hashlib
import shutil
import struct
import subprocess
import sys
import hivex

HERE = Path(__file__).resolve().parent
BUILD = HERE.parents[3] / 'build'
ORIGINAL = BUILD / 'CNBYDJPE-original/CNBYDJPE.img'
DRIVER = BUILD / 'RothkoDrv'
FILES = ['rothkotouch.inf', 'rothkotouch.sys', 'rothkotouch.cat', 'rothkotouch.cer', 'RothkoDiag.exe']


def run(*args, **kw):
    subprocess.run(list(map(str, args)), check=True, **kw)


def digest(path):
    with path.open('rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


def cert_blob(der):
    # Serialized Windows certificate store properties: thumbprint and DER.
    return (struct.pack('<III', 3, 1, 20) + hashlib.sha1(der).digest() +
            struct.pack('<III', 32, 1, len(der)) + der)


def test_publisher(source, dest, der):
    # Only this offline PE copy; a code-signing end certificate, not a CA.
    hive = hivex.Hivex(str(source), write=True)
    for store in ['ROOT', 'TrustedPublisher']:
        key = hive.root()
        for name in ['Microsoft', 'SystemCertificates', store, 'Certificates']:
            key = hive.node_get_child(key, name)
            if not key:
                raise RuntimeError('Unexpected PE certificate store layout')
        thumb = hashlib.sha1(der).hexdigest().upper()
        entry = hive.node_add_child(key, thumb)
        hive.node_set_value(entry, {'key':'Blob', 't':3, 'value':cert_blob(der)})
    hive.commit(str(dest))


def main():
    if digest(ORIGINAL) != '518a88d9bafc061fc4c9e5e1e1e7547086f562529b052ae2e16d9693521c743a':
        sys.exit('Unexpected PE source. Inspect startup and certificate stores before using another base.')
    out = BUILD / 'rothko-pe'
    out.mkdir()
    work = out / 'work'
    work.mkdir()
    drv = work / 'RothkoDrv'
    drv.mkdir()
    for name in FILES:
        shutil.copyfile(DRIVER/name, drv/name)
    for name in ['rothkotouch.cat','rothkotouch.sys']:
        run(BUILD/'sign-tool/usr/bin/osslsigncode', 'verify','-CAfile',BUILD/'rothko-signing/test.pem','-in',drv/name)
    der = (drv/'rothkotouch.cer').read_bytes()
    if der != subprocess.check_output(['openssl','x509','-in',BUILD/'rothko-signing/test.pem','-outform','DER']):
        sys.exit('Unexpected publisher')
    test_publisher(BUILD/'pe-software/SOFTWARE', work/'SOFTWARE', der)
    for name in ['startnet.cmd','winpeshl.ini']:
        old = (BUILD/'pe-inspect'/name).read_bytes()
        if b'YunluoDrv' not in old:
            sys.exit('Unexpected launch configuration')
        (work/name).write_bytes(old.replace(b'YunluoDrv',b'RothkoDrv'))
    for name, folder in [('boot.cmd',drv), ('PECMD.INI',work)]:
        (folder/name).write_bytes((HERE/name).read_text().replace('\n','\r\n').encode('ascii'))
    payload = {
        'RothkoDrv':'Windows/System32/RothkoDrv', 'PECMD.INI':'Windows/PECMD.INI',
        'startnet.cmd':'Windows/System32/startnet.cmd', 'winpeshl.ini':'Windows/System32/winpeshl.ini',
        'SOFTWARE':'Windows/System32/config/SOFTWARE'}
    wim = work/'boot.wim'
    shutil.copyfile(BUILD/'pe-wim/boot.wim',wim)
    commands = ''.join(f'add "{work/name}" "/{dst}"\n' for name,dst in payload.items())
    run('wimlib-imagex','update',wim,'1','--check','--rebuild','--threads=4',input=commands.encode())
    if wim.stat().st_size > (BUILD/'pe-wim/boot.wim').stat().st_size + 44000000:
        sys.exit('New WIM does not fit the FAT volume')
    img = out/'CNBYDJPE-rothko-GT9916.img'
    shutil.copyfile(ORIGINAL,img)
    run('mcopy','-o','-i',img,wim,'::/sources/boot.wim')
    check = out/'readback'
    check.mkdir()
    run('mcopy','-i',img,'::/sources/boot.wim',check/'boot.wim')
    if digest(wim) != digest(check/'boot.wim'):
        sys.exit('Readback mismatch')
    run('wimlib-imagex','verify',check/'boot.wim')
    extracted = out/'verification'
    extracted.mkdir()
    run('wimlib-imagex','extract',check/'boot.wim','1',*['/'+x for x in payload.values()],
        '--no-acls','--dest-dir='+str(extracted))
    for name in list(payload)[1:] + ['RothkoDrv/'+n for n in FILES+['boot.cmd']]:
        if digest(work/name) != digest(extracted/name):
            sys.exit('Payload mismatch: '+name)
    print('Verified image:',img, digest(img), flush=True)


if __name__ == '__main__':
    main()
