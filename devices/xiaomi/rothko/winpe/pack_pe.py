#!/usr/bin/python3
"""Package the tested CNBYDJPE layout, always to a new image. Run with /usr/bin/python3 -I.
No device I/O, host certificate installation, BCD changes or UFS driver changes.
"""
from pathlib import Path
import hashlib
import shutil
import subprocess
import sys
import hivex

HERE = Path(__file__).resolve().parent
BUILD = HERE.parents[3] / 'build'
ORIGINAL = BUILD / 'CNBYDJPE-original/CNBYDJPE.img'
DRIVER = BUILD / 'RothkoDrv'
UFS = BUILD / 'RothkoUfs'
TOUCH_FILES = ['rothkotouch.inf', 'rothkotouch.sys', 'rothkotouch.cat',
               'yunluo-touch-test.cer']
UFS_FILES = ['mtkufs.inf', 'mtkufs.sys', 'mtkufs.cat', 'yunluo-touch-test.cer']
CERT_THUMB = 'EDE59505DE3DD779ED049E2A07F3261AE9A771F8'
CERT_SHA256 = 'ac629c4d0487a87dee1d35fa9c9b6bbb2fb5b70a7ff705bf4dce7556b0a89778'


def run(*args, **kw):
    subprocess.run(list(map(str, args)), check=True, **kw)


def digest(path):
    with path.open('rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


def test_publisher(source, dest, der):
    # Original CNBYDJPE format: raw DER in the Blob value of both stores.
    if hashlib.sha1(der).hexdigest().upper() != CERT_THUMB:
        raise RuntimeError('Unexpected certificate thumbprint')
    if hashlib.sha256(der).hexdigest() != CERT_SHA256:
        raise RuntimeError('Unexpected certificate DER')
    hive = hivex.Hivex(str(source), write=True)
    for store in ['ROOT', 'TrustedPublisher']:
        key = hive.root()
        for name in ['Microsoft', 'SystemCertificates', store, 'Certificates']:
            key = hive.node_get_child(key, name)
            if not key:
                raise RuntimeError('Unexpected PE certificate store layout')
        entry = hive.node_get_child(key, CERT_THUMB)
        if not entry:
            entry = hive.node_add_child(key, CERT_THUMB)
            hive.node_set_value(entry, {'key': 'Blob', 't': 3, 'value': der})
        else:
            value_node = hive.node_get_value(entry, 'Blob')
            vtype, value = hive.value_value(value_node)
            if vtype != 3 or value != der:
                hive.node_set_value(entry, {'key': 'Blob', 't': 3, 'value': der})
    hive.commit(str(dest))
    check = hivex.Hivex(str(dest))
    for store in ['ROOT', 'TrustedPublisher']:
        key = check.root()
        for name in ['Microsoft', 'SystemCertificates', store, 'Certificates']:
            key = check.node_get_child(key, name)
        entry = check.node_get_child(key, CERT_THUMB)
        if not entry:
            raise RuntimeError('Certificate missing after hive commit: ' + store)
        vtype, value = check.value_value(check.node_get_value(entry, 'Blob'))
        if vtype != 3 or value != der:
            raise RuntimeError('Unexpected certificate Blob after commit: ' + store)


def main():
    if digest(ORIGINAL) != '518a88d9bafc061fc4c9e5e1e1e7547086f562529b052ae2e16d9693521c743a':
        sys.exit('Unexpected PE source. Inspect startup and certificate stores before using another base.')
    out = BUILD / 'rothko-pe-v6'
    out.mkdir()
    work = out / 'work'
    work.mkdir()
    drv = work / 'RothkoDrv'
    drv.mkdir()
    ufs = work / 'RothkoUfs'
    ufs.mkdir()
    for name in TOUCH_FILES:
        shutil.copyfile(DRIVER / name, drv / name)
    for name in UFS_FILES:
        shutil.copyfile(UFS / name, ufs / name)

    der = (drv / 'yunluo-touch-test.cer').read_bytes()
    if der != (ufs / 'yunluo-touch-test.cer').read_bytes():
        sys.exit('Touch/UFS publisher certificates differ')
    cert_pem = out / 'yunluo-touch-test.pem'
    run('openssl', 'x509', '-inform', 'DER', '-in', drv / 'yunluo-touch-test.cer',
        '-out', cert_pem)
    tool = BUILD / 'sign-tool/usr/bin/osslsigncode'
    for folder, sysname, catname in [(drv, 'rothkotouch.sys', 'rothkotouch.cat'),
                                      (ufs, 'mtkufs.sys', 'mtkufs.cat')]:
        run(tool, 'verify', '-CAfile', cert_pem, '-in', folder / sysname)
        run(tool, 'verify', '-CAfile', cert_pem, '-in', folder / catname)
        run(tool, 'verify', '-CAfile', cert_pem, '-catalog', folder / catname,
            '-in', folder / sysname)

    test_publisher(BUILD / 'pe-software/SOFTWARE', work / 'SOFTWARE', der)
    for name in ['startnet.cmd', 'winpeshl.ini']:
        old = (BUILD / 'pe-inspect' / name).read_bytes()
        if b'YunluoDrv' not in old:
            sys.exit('Unexpected launch configuration')
        (work / name).write_bytes(old.replace(b'YunluoDrv', b'RothkoDrv'))
    for name, folder in [('boot.cmd', drv), ('import-cert.cmd', drv),
                         ('diag.cmd', drv), ('PECMD.INI', work)]:
        (folder / name).write_bytes((HERE / name).read_text().replace('\n', '\r\n').encode('ascii'))

    payload = {}
    for name in TOUCH_FILES + ['boot.cmd', 'import-cert.cmd', 'diag.cmd']:
        payload['RothkoDrv/' + name] = 'Windows/System32/RothkoDrv/' + name
    for name in UFS_FILES:
        payload['RothkoUfs/' + name] = 'Windows/System32/RothkoUfs/' + name
    payload.update({
        'PECMD.INI': 'Windows/PECMD.INI',
        'startnet.cmd': 'Windows/System32/startnet.cmd',
        'winpeshl.ini': 'Windows/System32/winpeshl.ini',
        'SOFTWARE': 'Windows/System32/config/SOFTWARE',
    })
    wim = work / 'boot.wim'
    shutil.copyfile(BUILD / 'pe-wim/boot.wim', wim)
    commands = ''.join(f'add "{work / name}" "/{dst}"\n' for name, dst in payload.items())
    run('wimlib-imagex', 'update', wim, '1', '--check', '--rebuild', '--threads=4',
        input=commands.encode())
    if wim.stat().st_size > (BUILD / 'pe-wim/boot.wim').stat().st_size + 44000000:
        sys.exit('New WIM does not fit the FAT volume')
    img = out / 'CNBYDJPE-rothko-GT9916-UFS-v6.img'
    shutil.copyfile(ORIGINAL, img)
    run('mcopy', '-o', '-i', img, wim, '::/sources/boot.wim')
    check = out / 'readback'
    check.mkdir()
    run('mcopy', '-i', img, '::/sources/boot.wim', check / 'boot.wim')
    if digest(wim) != digest(check / 'boot.wim'):
        sys.exit('Readback mismatch')
    run('wimlib-imagex', 'verify', check / 'boot.wim')
    extracted = out / 'verification'
    extracted.mkdir()
    run('wimlib-imagex', 'extract', check / 'boot.wim', '1',
        *['/' + x for x in payload.values()], '--no-acls',
        '--preserve-dir-structure', '--dest-dir=' + str(extracted))
    for name, dst in payload.items():
        if digest(work / name) != digest(extracted / dst):
            sys.exit('Payload mismatch: ' + name)
    print('Verified image:', img, digest(img), flush=True)


if __name__ == '__main__':
    main()
