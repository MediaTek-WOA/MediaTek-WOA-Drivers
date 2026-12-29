#!/usr/bin/env python3
"""
patch_mtk_usbxhci.py - Patch Windows 11 ARM64 USBXHCI.SYS for MediaTek xHCI (MT6895/MT8195/etc.)

Root cause (Linux drivers/usb/host/xhci-mtk-sch.c):
  MediaTek SSUSB xHCI hardware requires vendor-specific scheduling parameters in
  Input Endpoint Context DW5/DW6 (reserved[0..1]) BEFORE submitting Configure Endpoint:
    - Direct LS/FS periodic endpoint (tt == 0): DW5 = 0x0001 (EP_BPKTS(1)), DW6 = 0
    - HS Hub TT LS/FS periodic endpoint:        DW5 = 0x0301 (EP_BPKTS(1)|EP_BCSCOUNT(3)), DW6 = dci & 3
    - HS/SS periodic endpoint:                  DW5 = 0x0801 (EP_BPKTS(1)|EP_BBM(1)), DW6 = dci & 7
  Microsoft's inbox USBXHCI.SYS leaves DW5=0, causing devices (keyboards/mice) to enumerate
  cleanly over EP0 but never receive Interrupt IN polling tokens.

This tool dynamically locates UsbDevice_SendConfigureEndpointCommand from the matching
Microsoft PDB (pure Python S_PUB32 parser, zero clang/llvm dependency), injects a 188-byte
ARM64 cave into .text trailing zero padding, updates VirtualSize & PE CheckSum, and
optionally re-signs with Windows SDK signtool.exe.

SPDX-License-Identifier: BSD-2-Clause-Patent
"""

import argparse
import os
import shutil
import struct
import subprocess
import sys
import urllib.request

try:
    import pefile
except ImportError:
    sys.exit("ERROR: missing dependency 'pefile'. Install via: pip install pefile")


# Pre-assembled 188-byte ARM64 cave (verified on Redmi K50 MT6895 Win11 ARM64 Build 22621/22631).
# Entry contract at UsbDevice_SendConfigureEndpointCommand hook point:
#   x0  = UsbDevice*
#   x9  = InputContextVA (may be NULL)
#   x11 = &UsbDevice->InputContextBuffer (preserved)
#   x12 = CRB* (preserved)
#   x1..x8, x10, x13 are caller-saved scratch registers, dead at hook point.
# First 4 bytes are replaced with the original displaced `str x9, [x0, #imm]` instruction.
# Last 4 bytes are replaced with `b <return_va>`.
CAVE_TEMPLATE = bytes.fromhex(
    "090801f9"  # +0x00: str  x9, [x0, #0x210]  (replaced with original displaced insn)
    "a90500b4"  # +0x04: cbz  x9, done
    "080440f9"  # +0x08: ldr  x8, [x0, #0x8]    (ControllerData)
    "680500b4"  # +0x0c: cbz  x8, done
    "082d40f9"  # +0x10: ldr  x8, [x8, #0x58]   (RegisterData)
    "280500b4"  # +0x14: cbz  x8, done
    "086940b9"  # +0x18: ldr  w8, [x8, #0x68]   (HCCPARAMS1)
    "01048052"  # +0x1c: mov  w1, #32
    "48001036"  # +0x20: tbz  w8, #2, stride_ok
    "01088052"  # +0x24: mov  w1, #64
    "220540b9"  # +0x28: ldr  w2, [x9, #4]      (AddContextFlags)
    "2301018b"  # +0x2c: add  x3, x9, x1        (SlotContext)
    "640040b9"  # +0x30: ldr  w4, [x3]
    "845c1453"  # +0x34: ubfx w4, w4, #20, #4   (Speed: 1=FS, 2=LS, 3=HS, 4=SS)
    "650840b9"  # +0x38: ldr  w5, [x3, #8]
    "a51c0012"  # +0x3c: and  w5, w5, #0xff     (TTHubSlotId)
    "46008052"  # +0x40: mov  w6, #2            (dci = 2)
    "27008052"  # +0x44: mov  w7, #1            (loop:)
    "e720c61a"  # +0x48: lsl  w7, w7, w6
    "5f00076a"  # +0x4c: tst  w2, w7
    "c0020054"  # +0x50: b.eq next_ep
    "c7040091"  # +0x54: add  x7, x6, #1
    "e77c019b"  # +0x58: mul  x7, x7, x1
    "2701078b"  # +0x5c: add  x7, x9, x7        (ep = InputCtx + (dci+1)*stride)
    "e80440b9"  # +0x60: ldr  w8, [x7, #4]      (DW1)
    "28021836"  # +0x64: tbz  w8, #3, next_ep   (bit 3 == 1 iff Periodic EP)
    "9f040071"  # +0x68: cmp  w4, #1            (FS?)
    "e0000054"  # +0x6c: b.eq is_lsfs
    "9f080071"  # +0x70: cmp  w4, #2            (LS?)
    "a0000054"  # +0x74: b.eq is_lsfs
    "a4000034"  # +0x78: cbz  w4, is_direct_lsfs
    "2a008152"  # +0x7c: mov  w10, #0x801       (HS/SS: EP_BPKTS(1)|EP_BBM(1))
    "cd080012"  # +0x80: and  w13, w6, #7       (offset = dci & 7)
    "07000014"  # +0x84: b    write_ep
    "85000035"  # +0x88: cbnz w5, is_tt_lsfs    (is_lsfs:)
    "2a008052"  # +0x8c: mov  w10, #1           (is_direct_lsfs: EP_BPKTS(1))
    "0d008052"  # +0x90: mov  w13, #0
    "03000014"  # +0x94: b    write_ep
    "2a608052"  # +0x98: mov  w10, #0x301       (is_tt_lsfs: EP_BPKTS(1)|EP_BCSCOUNT(3))
    "cd040012"  # +0x9c: and  w13, w6, #3       (offset = dci & 3)
    "ea1400b9"  # +0xa0: str  w10, [x7, #0x14]  (write_ep: DW5)
    "ed1800b9"  # +0xa4: str  w13, [x7, #0x18]  (DW6)
    "c6040011"  # +0xa8: add  w6, w6, #1        (next_ep:)
    "df800071"  # +0xac: cmp  w6, #32
    "a3fcff54"  # +0xb0: b.lo loop
    "9f3f03d5"  # +0xb4: dsb  sy
    "1f2003d5"  # +0xb8: nop                    (done: replaced with `b ret_va`)
)
assert len(CAVE_TEMPLATE) == 188

# Pre-assembled 188-byte ARM64 cave for Win11 24H2/25H2 (Build 26100/26200).
# Entry contract at UsbDevice_SendConfigureEndpointCommand hook point (`str x20, [x19, #imm]`):
#   x19 = UsbDevice* (preserved)
#   x20 = InputContextVA (may be NULL, preserved)
#   x8  = LIVE pointer to InputContextBuffer slot (MUST BE PRESERVED!)
#   x0..x7, x9..x15 are dead caller-saved scratch registers at hook point.
CAVE_TEMPLATE_24H2 = bytes.fromhex(
    "740e01f9"  # +0x00: str  x20, [x19, #0x218] (replaced with original displaced insn)
    "b40500b4"  # +0x04: cbz  x20, done
    "600640f9"  # +0x08: ldr  x0, [x19, #0x8]    (ControllerData)
    "600500b4"  # +0x0c: cbz  x0, done
    "002c40f9"  # +0x10: ldr  x0, [x0, #0x58]    (RegisterData)
    "200500b4"  # +0x14: cbz  x0, done
    "006840b9"  # +0x18: ldr  w0, [x0, #0x68]    (HCCPARAMS1)
    "01048052"  # +0x1c: mov  w1, #32
    "40001036"  # +0x20: tbz  w0, #2, stride_ok
    "01088052"  # +0x24: mov  w1, #64
    "820640b9"  # +0x28: ldr  w2, [x20, #4]      (AddContextFlags)
    "8302018b"  # +0x2c: add  x3, x20, x1        (SlotContext)
    "640040b9"  # +0x30: ldr  w4, [x3]
    "845c1453"  # +0x34: ubfx w4, w4, #20, #4    (Speed: 1=FS, 2=LS, 3=HS, 4=SS)
    "650840b9"  # +0x38: ldr  w5, [x3, #8]
    "a51c0012"  # +0x3c: and  w5, w5, #0xff      (TTHubSlotId)
    "46008052"  # +0x40: mov  w6, #2             (dci = 2)
    "27008052"  # +0x44: mov  w7, #1             (loop:)
    "e720c61a"  # +0x48: lsl  w7, w7, w6
    "5f00076a"  # +0x4c: tst  w2, w7
    "c0020054"  # +0x50: b.eq next_ep
    "c7040091"  # +0x54: add  x7, x6, #1
    "e77c019b"  # +0x58: mul  x7, x7, x1
    "8702078b"  # +0x5c: add  x7, x20, x7        (ep = InputCtx + (dci+1)*stride)
    "e00440b9"  # +0x60: ldr  w0, [x7, #4]       (DW1)
    "20021836"  # +0x64: tbz  w0, #3, next_ep    (bit 3 == 1 iff Periodic EP)
    "9f040071"  # +0x68: cmp  w4, #1             (FS?)
    "e0000054"  # +0x6c: b.eq is_lsfs
    "9f080071"  # +0x70: cmp  w4, #2             (LS?)
    "a0000054"  # +0x74: b.eq is_lsfs
    "a4000034"  # +0x78: cbz  w4, is_direct_lsfs
    "2a008152"  # +0x7c: mov  w10, #0x801        (HS/SS: EP_BPKTS(1)|EP_BBM(1))
    "cd080012"  # +0x80: and  w13, w6, #7        (offset = dci & 7)
    "07000014"  # +0x84: b    write_ep
    "85000035"  # +0x88: cbnz w5, is_tt_lsfs     (is_lsfs:)
    "2a008052"  # +0x8c: mov  w10, #1            (is_direct_lsfs: EP_BPKTS(1))
    "0d008052"  # +0x90: mov  w13, #0
    "03000014"  # +0x94: b    write_ep
    "2a608052"  # +0x98: mov  w10, #0x301        (is_tt_lsfs: EP_BPKTS(1)|EP_BCSCOUNT(3))
    "cd040012"  # +0x9c: and  w13, w6, #3        (offset = dci & 3)
    "ea1400b9"  # +0xa0: str  w10, [x7, #0x14]   (write_ep: DW5)
    "ed1800b9"  # +0xa4: str  w13, [x7, #0x18]   (DW6)
    "c6040011"  # +0xa8: add  w6, w6, #1         (next_ep:)
    "df800071"  # +0xac: cmp  w6, #32
    "a3fcff54"  # +0xb0: b.lo loop
    "9f3f03d5"  # +0xb4: dsb  sy
    "1f2003d5"  # +0xb8: nop                     (done: replaced with `b ret_va`)
)
assert len(CAVE_TEMPLATE_24H2) == 188


def encode_arm64_b(src_va: int, dst_va: int) -> bytes:
    diff = dst_va - src_va
    if diff % 4 != 0 or not (-0x8000000 <= diff <= 0x7FFFFFC):
        raise ValueError(f"Branch out of +/-128MB range: {hex(src_va)} -> {hex(dst_va)}")
    imm26 = (diff >> 2) & 0x03FFFFFF
    return struct.pack("<I", 0x14000000 | imm26)


def extract_pdb_info(pe: pefile.PE):
    for d in getattr(pe, "DIRECTORY_ENTRY_DEBUG", []):
        if d.struct.Type == 2:  # IMAGE_DEBUG_TYPE_CODEVIEW
            raw = pe.get_data(d.struct.AddressOfRawData, d.struct.SizeOfData)
            if raw[:4] == b"RSDS":
                d1, d2, d3 = struct.unpack("<IHH", raw[4:12])
                d4 = raw[12:20]
                age = struct.unpack("<I", raw[20:24])[0]
                pdb = raw[24:].split(b"\x00")[0].decode("ascii", errors="ignore")
                key = f"{d1:08X}{d2:04X}{d3:04X}{d4.hex().upper()}{age:X}"
                return pdb, key
    raise RuntimeError("No RSDS CodeView debug directory found in USBXHCI.SYS")


def download_pdb(pdb_name: str, key: str, dest_path: str, proxy: str | None = None):
    url = f"https://msdl.microsoft.com/download/symbols/{pdb_name}/{key}/{pdb_name}"
    print(f"[*] Downloading PDB: {url}")
    handlers = []
    if proxy:
        handlers.append(urllib.request.ProxyHandler({"http": proxy, "https": proxy}))
    opener = urllib.request.build_opener(*handlers)
    opener.addheaders = [("User-Agent", "Microsoft-Symbol-Server/10.0.0.0")]
    with opener.open(url, timeout=60) as resp, open(dest_path, "wb") as out:
        shutil.copyfileobj(resp, out)
    print(f"[+] Saved PDB ({os.path.getsize(dest_path)} bytes) -> {dest_path}")


def find_pub32_in_pdb(pdb_path: str, symbol_name: str):
    """Pure-Python S_PUB32 (0x110E) scanner inside a Microsoft PDB."""
    blob = open(pdb_path, "rb").read()
    needle = symbol_name.encode("ascii") + b"\x00"
    pos = 0
    while True:
        idx = blob.find(needle, pos)
        if idx < 0:
            break
        if idx >= 14:
            rec_len, rec_typ, pub_flags, seg_off, seg = struct.unpack_from("<HHIIH", blob, idx - 14)
            # S_PUB32 = 0x110E, function flag bit 1 (0x2), 4-byte aligned record length
            min_len = 12 + len(needle)
            if rec_typ == 0x110E and 1 <= seg <= 16 and (pub_flags & 2) and min_len <= rec_len <= min_len + 4:
                return seg, seg_off
        pos = idx + 1
    raise RuntimeError(f"Symbol {symbol_name!r} not found in PDB {pdb_path}")


def locate_hook_site(data: bytearray, pe: pefile.PE, fn_rva: int):
    """
    Scan UsbDevice_SendConfigureEndpointCommand for either:
      - Win11 22H2/23H2 (22621/22631):
          str x9, [x0, #imm]
          ldr x9, [x11]        (0xf9400169)
          cbz x9, ...
      - Win11 24H2/25H2 (26100/26200):
          str x20, [x19, #imm]
          ldr x8, [x8]         (0xf9400108)
          cbz x8, ...
    Returns (hook_rva, hook_off, orig_insn, cave_template).
    """
    fn_off = pe.get_offset_from_rva(fn_rva)
    for i in range(0, 200):
        off = fn_off + i * 4
        if off + 12 > len(data):
            break
        i0, i1, i2 = struct.unpack_from("<III", data, off)
        # 22H2/23H2: str x9, [x0, #imm]; ldr x9, [x11]; cbz x9, ...
        if (i0 & 0xFFC003FF) == 0xF9000009 and i1 == 0xF9400169 and (i2 & 0xFF00001F) == 0xB4000009:
            return fn_rva + i * 4, off, i0, CAVE_TEMPLATE
        # 24H2/25H2: str x20, [x19, #imm]; ldr x8, [x8]; cbz x8, ...
        if (i0 & 0xFFC003FF) == 0xF9000274 and i1 == 0xF9400108 and (i2 & 0xFF00001F) == 0xB4000008:
            return fn_rva + i * 4, off, i0, CAVE_TEMPLATE_24H2
    raise RuntimeError(
        "Could not locate hook pattern in UsbDevice_SendConfigureEndpointCommand. "
        "Please inspect disassembly for this OS build."
    )


def find_text_cave(data: bytearray, pe: pefile.PE, needed: int):
    text_sec = pe.sections[0]
    sec_raw = text_sec.PointerToRawData
    sec_rva = text_sec.VirtualAddress
    raw_end = sec_raw + text_sec.SizeOfRawData
    for align in (16, 4):
        start_scan = (sec_raw + text_sec.Misc_VirtualSize + align - 1) & ~(align - 1)
        if start_scan + needed <= raw_end and all(b == 0 for b in data[start_scan : start_scan + needed]):
            cave_rva = sec_rva + (start_scan - sec_raw)
            return cave_rva, start_scan
    start_scan = (sec_raw + text_sec.Misc_VirtualSize + 3) & ~3
    raise RuntimeError(
        f"Not enough trailing zero padding in .text (need {needed}B, have {raw_end - start_scan}B)"
    )


def main():
    ap = argparse.ArgumentParser(description="Patch Windows 11 ARM64 USBXHCI.SYS for MediaTek xHCI EP_BPKTS.")
    ap.add_argument("input", help="Path to original ARM64 USBXHCI.SYS")
    ap.add_argument("-o", "--output", required=True, help="Path to write patched USBXHCI.SYS")
    ap.add_argument("--pdb", help="Path to matching usbxhci.pdb (auto-downloaded if omitted)")
    ap.add_argument("--proxy", default=os.environ.get("HTTPS_PROXY") or os.environ.get("https_proxy"),
                    help="HTTP proxy for Microsoft Symbol Server (default: $HTTPS_PROXY)")
    ap.add_argument("--sign-pfx", help="Optional .pfx certificate to remove old signature and re-sign")
    ap.add_argument("--sign-pass", default="", help="Password for --sign-pfx")
    ap.add_argument("--signtool", default=r"C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64\signtool.exe",
                    help="Path to Windows SDK signtool.exe")
    args = ap.parse_args()

    pe = pefile.PE(args.input)
    if pe.FILE_HEADER.Machine != 0xAA64:
        sys.exit(f"ERROR: input is not ARM64 (Machine=0x{pe.FILE_HEADER.Machine:x})")

    pdb_name, key = extract_pdb_info(pe)
    print(f"[*] Input: {args.input} (ImageBase=0x{pe.OPTIONAL_HEADER.ImageBase:x}, PDB={pdb_name}, KEY={key})")

    pdb_path = args.pdb
    if not pdb_path:
        pdb_path = os.path.join(os.path.dirname(os.path.abspath(args.output)), f"{key}_{pdb_name}")
        if not os.path.exists(pdb_path):
            download_pdb(pdb_name, key, pdb_path, args.proxy)

    seg, seg_off = find_pub32_in_pdb(pdb_path, "UsbDevice_SendConfigureEndpointCommand")
    fn_rva = pe.sections[seg - 1].VirtualAddress + seg_off
    print(f"[+] UsbDevice_SendConfigureEndpointCommand: seg={seg} off=0x{seg_off:x} -> RVA=0x{fn_rva:x}")

    data = bytearray(open(args.input, "rb").read())
    hook_rva, hook_off, orig_insn, cave_template = locate_hook_site(data, pe, fn_rva)
    cave_rva, cave_off = find_text_cave(data, pe, len(cave_template))

    image_base = pe.OPTIONAL_HEADER.ImageBase
    hook_va = image_base + hook_rva
    ret_va = hook_va + 4
    cave_va = image_base + cave_rva
    print(f"[+] Hook VA=0x{hook_va:x} (orig=0x{orig_insn:08x}) -> Cave VA=0x{cave_va:x} ({len(cave_template)}B)")

    cave = bytearray(cave_template)
    struct.pack_into("<I", cave, 0, orig_insn)
    cave[-4:] = encode_arm64_b(cave_va + len(cave) - 4, ret_va)

    data[hook_off : hook_off + 4] = encode_arm64_b(hook_va, cave_va)
    data[cave_off : cave_off + len(cave)] = cave

    with open(args.output, "wb") as f:
        f.write(data)

    pe2 = pefile.PE(args.output)
    new_vsize = (cave_rva - pe2.sections[0].VirtualAddress) + len(cave)
    if new_vsize > pe2.sections[0].Misc_VirtualSize:
        pe2.sections[0].Misc_VirtualSize = pe2.sections[0].SizeOfRawData
    pe2.OPTIONAL_HEADER.CheckSum = pe2.generate_checksum()
    pe2.write(args.output)
    print(f"[+] Wrote patched driver -> {args.output} (CheckSum=0x{pe2.OPTIONAL_HEADER.CheckSum:x})")

    if args.sign_pfx:
        subprocess.check_call([args.signtool, "remove", "/s", args.output])
        cmd = [args.signtool, "sign", "/fd", "SHA256", "/f", args.sign_pfx]
        if args.sign_pass:
            cmd += ["/p", args.sign_pass]
        cmd.append(args.output)
        subprocess.check_call(cmd)
        print(f"[+] Re-signed {args.output} with {args.sign_pfx}")
    else:
        print("[!] Remember to strip old MS signature & re-sign (with testsigning/nointegritychecks enabled):")
        print(f'    signtool remove /s "{args.output}"')
        print(f'    signtool sign /fd SHA256 /f <your_test.pfx> /p <pass> "{args.output}"')


if __name__ == "__main__":
    main()
