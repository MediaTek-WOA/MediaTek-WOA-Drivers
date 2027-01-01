#!/usr/bin/env python3
"""Build and sign a SHA-256 Windows driver catalog (.cat) without Windows tools.

This produces a CATALOG_LIST (CTL) PKCS#7 SignedData package compatible with
Windows 10/11 test signing.  PE files use their Authenticode SHA-256 digest
(the same digest used by Windows catalog verification, excluding the PE
checksum, security data directory and certificate table); non-PE files such as
INF use their flat SHA-256 digest.

Usage:
  python3 make_cat.py --package-dir DIR --inf FILE.inf --sys FILE.sys \
      --cat FILE.cat --cert CERT.pem --key CERT.key
  # or --cert-dir DIR expecting mt6895_test.pem and mt6895_test.key

Requires: Python 3.8+ and the `cryptography` package.
"""
from __future__ import annotations

import argparse
import datetime
import hashlib
import struct
import sys
import uuid
from pathlib import Path

from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import padding


# ---- Minimal DER encoder -------------------------------------------------

def der_len(n: int) -> bytes:
    if n < 0x80:
        return bytes([n])
    raw = n.to_bytes((n.bit_length() + 7) // 8, "big")
    return bytes([0x80 | len(raw)]) + raw


def der(tag: int, data: bytes) -> bytes:
    return bytes([tag]) + der_len(len(data)) + data


def seq(*fields: bytes) -> bytes:
    return der(0x30, b"".join(fields))


def set_of(*fields: bytes) -> bytes:
    # DER requires SET OF elements sorted by their encodings.
    return der(0x31, b"".join(sorted(fields)))


def integer(value: int) -> bytes:
    if value == 0:
        return der(0x02, b"\x00")
    raw = value.to_bytes((value.bit_length() + 7) // 8, "big")
    if raw[0] & 0x80:
        raw = b"\x00" + raw
    return der(0x02, raw)


def octets(data: bytes) -> bytes:
    return der(0x04, data)


def null() -> bytes:
    return b"\x05\x00"


def oid(dotted: str) -> bytes:
    parts = [int(x) for x in dotted.split(".")]
    if len(parts) < 2:
        raise ValueError("OID must have at least two arcs")
    body = bytearray([parts[0] * 40 + parts[1]])
    for arc in parts[2:]:
        if arc < 0:
            raise ValueError("negative OID arc")
        if arc == 0:
            body.append(0)
            continue
        chunks = []
        while arc:
            chunks.append(arc & 0x7F)
            arc >>= 7
        for i, chunk in enumerate(reversed(chunks)):
            body.append(chunk | (0x80 if i != len(chunks) - 1 else 0))
    return der(0x06, bytes(body))


def ms(value: str) -> bytes:
    return oid("1.3.6.1.4.1.311." + value)


def bmp_string(text: str) -> bytes:
    return der(0x1E, text.encode("utf-16-be"))


def utc_time(when: datetime.datetime) -> bytes:
    when = when.astimezone(datetime.timezone.utc).replace(microsecond=0)
    if 1950 <= when.year < 2050:
        return der(0x17, when.strftime("%y%m%d%H%M%SZ").encode("ascii"))
    return der(0x18, when.strftime("%Y%m%d%H%M%SZ").encode("ascii"))


def sha256_alg() -> bytes:
    return seq(oid("2.16.840.1.101.3.4.2.1"), null())


def rsa_alg() -> bytes:
    return seq(oid("1.2.840.113549.1.1.1"), null())


# ---- Authenticode / catalog hashing -------------------------------------

def pe_authenticode_sha256(data: bytes) -> bytes:
    if data[:2] != b"MZ":
        raise ValueError("not a PE file (missing MZ)")
    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    if data[pe_off:pe_off + 4] != b"PE\x00\x00":
        raise ValueError("not a PE file (missing PE signature)")
    coff = pe_off + 4
    num_sections = struct.unpack_from("<H", data, coff + 2)[0]
    size_opt = struct.unpack_from("<H", data, coff + 16)[0]
    opt = coff + 20
    magic = struct.unpack_from("<H", data, opt)[0]
    if magic == 0x10B:
        datadir_off = opt + 96
    elif magic == 0x20B:
        datadir_off = opt + 112
    else:
        raise ValueError(f"unsupported PE optional header magic 0x{magic:04x}")
    checksum_off = opt + 64
    size_headers = struct.unpack_from("<I", data, opt + 60)[0]
    sec_dir_off = datadir_off + 4 * 8
    sec_va, sec_sz = struct.unpack_from("<II", data, sec_dir_off)

    # If a certificate table is present at EOF, omit it from the image hash.
    end = len(data)
    if sec_va and sec_sz and sec_va + sec_sz == len(data):
        end = sec_va
    img = data[:end]
    if end < size_headers:
        raise ValueError("truncated PE image")

    sections = []
    table = opt + size_opt
    for i in range(num_sections):
        s = table + i * 40
        if s + 40 > len(data):
            raise ValueError("truncated PE section table")
        raw_size, raw_ptr = struct.unpack_from("<II", data, s + 16)
        if raw_size:
            sections.append((raw_ptr, raw_size))
    sections.sort()

    h = hashlib.sha256()
    h.update(img[:checksum_off])
    h.update(img[checksum_off + 4:sec_dir_off])
    h.update(img[sec_dir_off + 8:size_headers])
    covered = size_headers
    for raw_ptr, raw_size in sections:
        if raw_ptr + raw_size > len(img):
            # signed image may have the security directory trimmed at end
            raise ValueError("PE section extends past image end")
        h.update(img[raw_ptr:raw_ptr + raw_size])
        covered += raw_size
    if covered < len(img):
        h.update(img[covered:])
    return h.digest()


# ---- Catalog / CTL writer ------------------------------------------------

def namevalue(name: str, value: str) -> bytes:
    # CAT_NAMEVALUE object: SEQUENCE { BMPString name, INTEGER 0x10001,
    # OCTET STRING little-endian UTF-16 value including NUL }
    return seq(
        bmp_string(name),
        integer(0x10001),
        octets((value + "\0").encode("utf-16-le")),
    )


def spc_indirect_data(digest: bytes, is_pe: bool) -> bytes:
    link = der(0xA2, der(0x80, b""))
    if is_pe:
        # SpcPeImageData: flags BIT STRING '01010...'? Keep the exact
        # encoding emitted by Windows/Inf2Cat: 03 02 05 a0 + file [0] link.
        pe_data = seq(der(0x03, b"\x05\xa0"), der(0xA0, link))
        subject = seq(ms("2.1.15"), pe_data)
    else:
        # Non-PE (INF etc.): SpcAttributeTypeAndOptionalValue using
        # SPC_CAB_DATA_OBJID (1.3.6.1.4.1.311.2.1.25) as used by MakeCat.
        subject = seq(ms("2.1.25"), link)
    digest_info = seq(sha256_alg(), octets(digest))
    return seq(subject, digest_info)


def member(name: str, digest: bytes, is_pe: bool, os_attr: str) -> bytes:
    def member_attr(kind: str, value_der: bytes) -> bytes:
        return seq(ms(kind), set_of(value_der))

    attributes = [
        member_attr("12.2.3", der(0x80 if is_pe else 0x82, b"")),
        member_attr("12.2.1", namevalue("File", name)),
        member_attr("12.2.1", namevalue("OSAttr", os_attr)),
        member_attr("2.1.4", spc_indirect_data(digest, is_pe)),
    ]
    return seq(octets(digest), set_of(*attributes))


def ctl_attribute(name: str, value: str) -> bytes:
    return seq(ms("12.2.1"), octets(namevalue(name, value)))


def spc_sp_opus_info(program: str, url: str | None = None) -> bytes:
    fields = [der(0xA0, der(0x80, program.encode("utf-16-be")))]
    if url:
        fields.append(der(0xA1, der(0x80, url.encode("ascii"))))
    return seq(*fields)


def parse_tlv(data: bytes, offset: int = 0) -> tuple[int, bytes, int, int]:
    """Return (tag, raw_tlv, content_start, end)."""
    start = offset
    if offset + 2 > len(data):
        raise ValueError("truncated DER")
    tag = data[offset]
    offset += 1
    ln = data[offset]
    offset += 1
    if ln & 0x80:
        n = ln & 0x7F
        if n == 0 or offset + n > len(data):
            raise ValueError("bad DER length")
        ln = int.from_bytes(data[offset:offset + n], "big")
        offset += n
    end = offset + ln
    if end > len(data):
        raise ValueError("truncated DER content")
    return tag, data[start:end], offset, end


def tlv_children(data: bytes) -> list[tuple[int, bytes, int, int]]:
    out = []
    pos = 0
    while pos < len(data):
        tag, raw, cstart, end = parse_tlv(data, pos)
        out.append((tag, raw, cstart, end))
        pos = end
    return out


def cert_issuer_and_serial(cert_der: bytes) -> tuple[bytes, bytes]:
    tag, _, cstart, cend = parse_tlv(cert_der, 0)
    if tag != 0x30:
        raise ValueError("bad certificate")
    children = tlv_children(cert_der[cstart:cend])
    if len(children) < 3 or children[0][0] != 0x30:
        raise ValueError("bad certificate TBSCertificate")
    tbs = children[0][1]
    _, _, tbs_start, tbs_end = parse_tlv(tbs, 0)
    tbs_children = tlv_children(tbs[tbs_start:tbs_end])
    idx = 0
    if tbs_children and tbs_children[0][0] == 0xA0:
        idx = 1
    if len(tbs_children) < idx + 4:
        raise ValueError("bad TBSCertificate fields")
    serial = tbs_children[idx][1]
    issuer = tbs_children[idx + 2][1]
    return issuer, serial


def build_signed_catalog(
    sys_path: Path,
    inf_path: Path,
    cert_path: Path,
    key_path: Path,
    cat_name: str | None = None,
    os_attr: str = "2:10.0",
    program: str = "mtk-woa-drivers",
    url: str | None = None,
    hwid: str | None = None,
) -> bytes:
    sys_bytes = sys_path.read_bytes()
    inf_bytes = inf_path.read_bytes()
    if sys_bytes[:2] != b"MZ":
        raise ValueError(f"{sys_path} is not a PE driver")
    sys_digest = pe_authenticode_sha256(sys_bytes)
    inf_digest = hashlib.sha256(inf_bytes).digest()

    entries = [
        member(sys_path.name, sys_digest, True, os_attr),
        member(inf_path.name, inf_digest, False, os_attr),
    ]

    ctl_attrs = [ctl_attribute("OSAttr", os_attr)]
    if hwid:
        ctl_attrs.append(ctl_attribute("HWID1", hwid))

    now = datetime.datetime.now(datetime.timezone.utc)
    # The CTL content (everything inside the outer SEQUENCE) is what the
    # catalog PKCS#7 messageDigest covers.
    ctl_content = b"".join([
        seq(ms("12.1.1")),
        octets(uuid.uuid4().bytes_le),
        utc_time(now),
        seq(ms("12.1.3"), null()),
        seq(*entries),
        der(0xA0, seq(*ctl_attrs)),
    ])
    ctl = der(0x30, ctl_content)

    content_info = seq(oid("1.3.6.1.4.1.311.10.1"), der(0xA0, ctl))

    # Signer certificate (public material only).
    cert = (x509.load_pem_x509_certificate(cert_path.read_bytes())
            if cert_path.read_bytes().lstrip().startswith(b"-----")
            else x509.load_der_x509_certificate(cert_path.read_bytes()))
    cert_der = cert.public_bytes(serialization.Encoding.DER)
    key = serialization.load_pem_private_key(key_path.read_bytes(), password=None)
    if not hasattr(key, "sign"):
        raise ValueError("private key is not an RSA signing key")

    issuer_der, serial_der = cert_issuer_and_serial(cert_der)
    sid = seq(issuer_der, serial_der)
    digest_alg = sha256_alg()

    attrs = [
        seq(oid("1.2.840.113549.1.9.3"),
            set_of(oid("1.3.6.1.4.1.311.10.1"))),
        seq(oid("1.3.6.1.4.1.311.2.1.11"),
            set_of(oid("1.3.6.1.4.1.311.2.1.21"))),
        seq(oid("1.2.840.113549.1.9.4"),
            set_of(octets(hashlib.sha256(ctl_content).digest()))),
        seq(oid("1.3.6.1.4.1.311.2.1.12"),
            set_of(spc_sp_opus_info(program, url))),
    ]
    signed_attrs_set = set_of(*attrs)
    signature = key.sign(signed_attrs_set, padding.PKCS1v15(), hashes.SHA256())
    _, _, sa_start, sa_end = parse_tlv(signed_attrs_set, 0)

    signer_info = seq(
        integer(1),
        sid,
        digest_alg,
        der(0xA0, signed_attrs_set[sa_start:sa_end]),
        rsa_alg(),
        octets(signature),
    )
    signed_data = seq(
        integer(1),
        set_of(digest_alg),
        content_info,
        der(0xA0, cert_der),
        set_of(signer_info),
    )
    return seq(oid("1.2.840.113549.1.7.2"), der(0xA0, signed_data))


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--package-dir", type=Path, default=Path("."))
    ap.add_argument("--inf", default=None, help="INF filename in package dir")
    ap.add_argument("--sys", default=None, help="SYS filename in package dir")
    ap.add_argument("--cat", default=None, help="output catalog filename")
    ap.add_argument("--cert-dir", type=Path, default=None,
                    help="directory containing mt6895_test.pem/.key")
    ap.add_argument("--cert", type=Path, default=None)
    ap.add_argument("--key", type=Path, default=None)
    ap.add_argument("--os-attr", default="2:10.0")
    ap.add_argument("--hwid", default=None)
    ap.add_argument("--program", default="mtk-woa-drivers")
    ap.add_argument("--url", default=None)
    args = ap.parse_args()

    pkg = args.package_dir
    inf_name = args.inf
    sys_name = args.sys
    if inf_name is None or sys_name is None:
        infs = sorted(p.name for p in pkg.glob("*.inf"))
        syss = sorted(p.name for p in pkg.glob("*.sys"))
        if len(infs) != 1 or len(syss) != 1:
            ap.error("specify --inf and --sys (or have exactly one of each in package-dir)")
        inf_name, sys_name = infs[0], syss[0]
    cat_name = args.cat or (Path(inf_name).stem + ".cat")
    cert = args.cert
    key = args.key
    if args.cert_dir:
        cert = cert or (args.cert_dir / "mt6895_test.pem")
        key = key or (args.cert_dir / "mt6895_test.key")
    if cert is None or key is None:
        ap.error("provide --cert and --key, or --cert-dir")

    data = build_signed_catalog(
        pkg / sys_name, pkg / inf_name, cert, key,
        cat_name=cat_name, os_attr=args.os_attr, program=args.program,
        url=args.url, hwid=args.hwid,
    )
    out = pkg / cat_name
    tmp = out.with_name(out.name + ".tmp")
    tmp.write_bytes(data)
    tmp.replace(out)
    print(f"wrote {out} ({len(data)} bytes)")
    print(f"  {sys_name}: Authenticode SHA-256 {pe_authenticode_sha256((pkg / sys_name).read_bytes()).hex()}")
    print(f"  {inf_name}: SHA-256 {hashlib.sha256((pkg / inf_name).read_bytes()).hexdigest()}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
