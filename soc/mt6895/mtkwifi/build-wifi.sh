#!/usr/bin/env bash
# Build the MT6895 / MT6637 Wi-Fi W5 driver (mtkwifi.sys) and CLI
# (mtkwifi.exe) for Windows 11 ARM64.
#
# mtkwifi.sys contains:
#   - the freestanding WDM/hardware/W4 station runtime core (win_wdm.h ABI)
#   - the NDIS WDI miniport (W5B-1) + \\.\MtkWifi0 control device front-end
#     (mtkwifi_wdi.c + mtkwifi_wdi_tlv.cpp, compiled against WDK WDI/NDIS
#     headers and linked with ndis.lib + TLVGeneratorParser.lib)
#
# Usage: build-wifi.sh [output.sys] [output.exe]
# Env:   LIBDIR, BUILD_TMP_DIR, WDK_KITS_DIR, NDIS_INC_TREE
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
LIBDIR="${LIBDIR:-/home/mytiantian/Mu-Silicium-backups/windrv-tools/libs}"
KITS="${WDK_KITS_DIR:-/home/mytiantian/toolchains/nuget-26100.6584}"
WDK_ROOT="$KITS/microsoft.windows.wdk.arm64/c"
SDK_ROOT="$KITS/microsoft.windows.sdk.cpp/c"
WDK_VER="10.0.26100.0"
WDK_LIB="$WDK_ROOT/Lib/$WDK_VER/km/ARM64"
INC_TREE="${NDIS_INC_TREE:-/tmp/opencode/mtkwifi-ndis-inc}"
OUT="${1:-$ROOT/build/mtkwifi.sys}"
OUT_CLI="${2:-$ROOT/build/mtkwifi.exe}"
OBJ_DIR="${BUILD_TMP_DIR:-$ROOT/build/wifi/obj}"

for p in "$LIBDIR/ntoskrnl.lib" "$ROOT/common/include/win_wdm.h" \
         "$WDK_ROOT/Include/$WDK_VER/km/ndis.h" \
         "$WDK_ROOT/Include/$WDK_VER/km/dot11wdi.h" \
         "$WDK_ROOT/Include/$WDK_VER/km/wditypes.hpp" \
         "$WDK_ROOT/Include/$WDK_VER/km/wlan/1.0/TlvGeneratorParser.hpp" \
         "$WDK_LIB/ndis.lib" \
         "$WDK_LIB/wlan/1.0/TLVGeneratorParser.lib" \
         "$WDK_LIB/libcntpr.lib" \
         "$WDK_LIB/bufferoverflowfastfailk.lib"; do
    if [ ! -e "$p" ]; then
        echo "error: missing build dependency: $p" >&2
        exit 1
    fi
done

mkdir -p "$(dirname "$OUT")" "$(dirname "$OUT_CLI")" "$OBJ_DIR"

# Generate a case-sensitive-filesystem friendly include closure for ndis.h
# (same approach as mtkmali/wddm/build-wddm.sh).
if [ ! -e "$INC_TREE/ndis.h" ] || [ ! -e "$INC_TREE/dot11wdi.h" ] || \
   [ ! -e "$INC_TREE/wditypes.hpp" ] || [ ! -e "$INC_TREE/pshpack8.h" ] || \
   [ ! -e "$INC_TREE/poppack.h" ]; then
    rm -rf "$INC_TREE"
    mkdir -p "$INC_TREE"
    python3 - "$INC_TREE" "$WDK_ROOT/Include/$WDK_VER" "$SDK_ROOT/Include/$WDK_VER" <<'PY'
import os, re, sys
from collections import deque
out, winc, sinc = sys.argv[1:4]
roots = [os.path.join(winc, 'km'), os.path.join(winc, 'shared'),
         os.path.join(sinc, 'shared'), os.path.join(sinc, 'um'),
         os.path.join(sinc, 'ucrt')]
index = {}
for root in roots:
    if not os.path.isdir(root):
        continue
    for dp, dn, files in os.walk(root):
        for fn in files:
            full = os.path.join(dp, fn)
            rel = os.path.relpath(full, root).replace(os.sep, '/')
            key = rel.lower()
            if key not in index:
                index[key] = full
            bkey = fn.lower()
            if bkey not in index:
                index[bkey] = full
inc_re = re.compile(r'^\s*#\s*include\s*[<"]([^">]+)[">]', re.M)
seeds = ['ntddk.h', 'ndis.h', 'ntstatus.h', 'netevent.h', 'netpnp.h',
         'ndis/oidrequest.h', 'ndis/nblapi.h', 'ndis/mdlapi.h',
         'dot11wdi.h', 'wditypes.hpp', 'pshpack8.h', 'poppack.h']
queue = deque((s.lower(), s) for s in seeds)
parsed = set()
while queue:
    key, req = queue.popleft()
    src = index.get(key)
    if src is None:
        continue
    dst = os.path.join(out, req)
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    if not os.path.lexists(dst):
        os.symlink(src, dst)
    if key in parsed:
        continue
    parsed.add(key)
    try:
        text = open(src, 'rb').read().decode('latin-1')
    except OSError:
        continue
    root = next((r for r in roots if src == r or src.startswith(r + os.sep)), None)
    rel_dir = os.path.relpath(os.path.dirname(src), root).replace(os.sep, '/') if root else '.'
    for m in inc_re.finditer(text):
        inc = m.group(1).strip().replace('\\', '/')
        if '..' in inc or inc.startswith('/'):
            continue
        ikey = inc.lower()
        if ikey in index:
            queue.append((ikey, inc))
        if rel_dir != '.':
            relkey = (rel_dir + '/' + ikey).lower()
            if relkey in index:
                queue.append((relkey, rel_dir + '/' + inc))
PY
fi

COMMON_FLAGS=(
    --target=aarch64-pc-windows-msvc
    -std=c11 -O2 -Wall -Wextra
    -Wno-unused-parameter -Wno-microsoft-anon-tag
    -ffreestanding -fno-stack-protector -fno-builtin -mno-red-zone
    -fms-extensions -fms-compatibility
)

clang "${COMMON_FLAGS[@]}" \
    -I"$ROOT/common/include" -I"$SCRIPT_DIR" \
    -c "$SCRIPT_DIR/mtkwifi.c" \
    -o "$OBJ_DIR/mtkwifi.obj"

clang "${COMMON_FLAGS[@]}" \
    -I"$SCRIPT_DIR" \
    -c "$SCRIPT_DIR/mtkwifi_w4.c" \
    -o "$OBJ_DIR/mtkwifi_w4.obj"

clang "${COMMON_FLAGS[@]}" \
    -D_ARM64_ -D_KERNEL_MODE \
    -DNTDDI_VERSION=0x0A000008 -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 \
    -isystem "$INC_TREE" -I"$SCRIPT_DIR" \
    -I"$WDK_ROOT/Include/$WDK_VER/km/wlan/1.0" \
    -c "$SCRIPT_DIR/mtkwifi_wdi.c" \
    -o "$OBJ_DIR/mtkwifi_wdi.obj"

clang++ --target=aarch64-pc-windows-msvc -std=c++17 -O2 -Wall -Wextra \
    -Wno-unused-parameter -fno-exceptions -fno-rtti \
    -ffreestanding -fno-stack-protector -fno-builtin -mno-red-zone \
    -fms-extensions -fms-compatibility \
    -D_ARM64_ -D_KERNEL_MODE \
    -DNTDDI_VERSION=0x0A000008 -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 \
    -isystem "$INC_TREE" -I"$SCRIPT_DIR" \
    -c "$SCRIPT_DIR/mtkwifi_wdi_tlv.cpp" \
    -o "$OBJ_DIR/mtkwifi_wdi_tlv.obj"

clang "${COMMON_FLAGS[@]}" \
    -I"$SCRIPT_DIR" \
    -c "$SCRIPT_DIR/mtkwifi_cli.c" \
    -o "$OBJ_DIR/mtkwifi_cli.obj"

llvm-dlltool -m arm64 -k -d "$SCRIPT_DIR/mtkwifi_cli.def" \
    -l "$OBJ_DIR/mtkwifi_kernel32.lib"

lld-link /machine:arm64 /subsystem:native,10.00 /osversion:10.00 /driver:wdm \
    /entry:DriverEntry /nodefaultlib /tsaware:no /fixed:no /dynamicbase \
    /base:0x140000000 /opt:ref /opt:icf /incremental:no /integritycheck:no \
    /out:"$OUT" \
    "$OBJ_DIR/mtkwifi.obj" "$OBJ_DIR/mtkwifi_w4.obj" \
    "$OBJ_DIR/mtkwifi_wdi.obj" "$OBJ_DIR/mtkwifi_wdi_tlv.obj" \
    "$WDK_LIB/wlan/1.0/TLVGeneratorParser.lib" \
    "$WDK_LIB/ndis.lib" "$WDK_LIB/libcntpr.lib" \
    "$WDK_LIB/bufferoverflowfastfailk.lib" "$LIBDIR/ntoskrnl.lib"

lld-link /machine:arm64 /subsystem:console /entry:mainCRTStartup /nodefaultlib \
    /out:"$OUT_CLI" \
    "$OBJ_DIR/mtkwifi_cli.obj" "$OBJ_DIR/mtkwifi_kernel32.lib"

echo "built: $OUT"
ls -l "$OUT"
sha256sum "$OUT"
echo "built: $OUT_CLI"
ls -l "$OUT_CLI"
sha256sum "$OUT_CLI"
