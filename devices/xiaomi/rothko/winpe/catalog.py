"""Build a fresh SHA-256 Windows driver catalog for an already signed SYS.

Usage: python3 -I catalog.py PACKAGE_DIR OSSLSIGNCODE TEST_CERT_PEM OUTPUT_CAT [SYS_NAME] [INF_NAME]
The output is a CTL without signers. Sign it with osslsigncode afterwards.
"""
import datetime
import hashlib
from pathlib import Path
import re
import subprocess
import sys
import uuid
from asn1crypto import core


def der(tag, data):
    size = len(data)
    n = (size.bit_length() + 7) // 8
    return bytes([tag]) + (bytes([size]) if size < 128 else bytes([128+n]) + size.to_bytes(n, 'big')) + data


def seq(*fields):
    return der(0x30, b''.join(fields))


def oid(value):
    return core.ObjectIdentifier(value).dump()


def ms(value):
    return oid('1.3.6.1.4.1.311.' + value)


def octets(data):
    return core.OctetString(data).dump()


def attr(name, value):
    return seq(core.BMPString(name).dump(), core.Integer(0x10010001).dump(),
               octets((value + '\0').encode('utf-16-le')))


def member(name, digest, pe):
    def prop(kind, data):
        return seq(ms(kind), der(0x31, data))
    link = der(0xa2, der(0x80, b''))
    subject = seq(ms('2.1.15'), seq(der(3, b'\x05\xa0'), der(0xa0, link))) if pe else seq(ms('2.1.25'), link)
    sha256 = seq(oid('2.16.840.1.101.3.4.2.1'), core.Null().dump())
    attributes = [prop('12.2.3', der(0x80 if pe else 0x82, b'')),
                  prop('12.2.1', attr('File', name)), prop('12.2.1', attr('OSAttr', '2:10.0')),
                  prop('2.1.4', seq(subject, seq(sha256, octets(digest))))]
    return seq(octets(digest), der(0x31, b''.join(sorted(attributes))))


def main():
    folder, tool, cert, output = map(Path, sys.argv[1:5])
    sys_name = sys.argv[5] if len(sys.argv) > 5 else 'rothkotouch.sys'
    inf_name = sys.argv[6] if len(sys.argv) > 6 else 'rothkotouch.inf'
    driver = folder / sys_name
    inf = folder / inf_name
    result = subprocess.check_output([tool, 'verify', '-CAfile', cert, '-in', driver], text=True)
    matches = re.findall(r'Calculated message digest\s*:\s*([A-Fa-f0-9]{64})\b', result)
    inf_text = inf.read_text()
    if len(matches) != 1 or ('ACPI\\ROTH0001' not in inf_text and 'ACPI\\MTKU0001' not in inf_text):
        raise ValueError('Driver verification or INF match failed')
    entries = [member(driver.name, bytes.fromhex(matches[0]), True),
               member(inf.name, hashlib.sha256(inf.read_bytes()).digest(), False)]
    hwid = 'acpi\\mtku0001' if 'ACPI\\MTKU0001' in inf_text else 'acpi\\roth0001'
    attributes = seq(*(seq(ms('12.2.1'), octets(attr(k, v))) for k, v in [
        ('OS', '_v100_ARM64_21H2,_v100_ARM64_22H2'), ('HWID1', hwid)]))
    ctl = seq(seq(ms('12.1.1')), octets(uuid.uuid4().bytes_le),
              core.UTCTime(datetime.datetime.now(datetime.timezone.utc).replace(microsecond=0)).dump(),
              seq(ms('12.1.3'), core.Null().dump()), seq(*entries), der(0xa0, attributes))
    content = seq(ms('10.1'), der(0xa0, ctl))
    unsigned = seq(core.Integer(1).dump(), der(0x31, b''), content, der(0x31, b''))
    with output.open('xb') as f:
        f.write(seq(oid('1.2.840.113549.1.7.2'), der(0xa0, unsigned)))


if __name__ == '__main__':
    main()
