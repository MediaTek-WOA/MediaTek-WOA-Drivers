#!/usr/bin/env bash
# Build the Phase 4A WDDM KMDOD + Phase 3A PanVK kernel driver (mtkmali.sys).
#
# The legacy top-level Makefile target still builds the Phase 3A WDM-only
# mtkmali.sys without -DMTKMALI_WDDM.  This script defines MTKMALI_WDDM,
# compiles mtkmali_wddm.c against the real WDK 26100 headers, and links
# against displib.lib (DxgkInitializeDisplayOnlyDriver) and ntoskrnl.
#
# Usage: build-wddm.sh [output.sys]
# Env:   WDK_KITS_DIR, WDDM_INC_TREE, BUILD_TMP
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../../.." && pwd)"
KITS="${WDK_KITS_DIR:-/home/mytiantian/toolchains/nuget-26100.6584}"
WDK_ROOT="$KITS/microsoft.windows.wdk.arm64/c"
SDK_ROOT="$KITS/microsoft.windows.sdk.cpp/c"
WDK_VER="10.0.26100.0"
OUT="${1:-$ROOT/build/wddm/mtkmali.sys}"
OUT_DIR="$(dirname "$OUT")"
OBJ_DIR="${BUILD_TMP_DIR:-$ROOT/build/wddm/obj}"
INC_TREE="${WDDM_INC_TREE:-/tmp/opencode/mtkmali-wddm-inc}"

for p in \
    "$WDK_ROOT/Include/$WDK_VER/km/ntddk.h" \
    "$WDK_ROOT/Include/$WDK_VER/km/dispmprt.h" \
    "$WDK_ROOT/Include/$WDK_VER/shared/d3dkmddi.h" \
    "$SDK_ROOT/Include/$WDK_VER/shared/d3dkmdt.h" \
    "$WDK_ROOT/Lib/$WDK_VER/km/ARM64/displib.lib" \
    "$WDK_ROOT/Lib/$WDK_VER/km/ARM64/ntoskrnl.lib"; do
    if [ ! -e "$p" ]; then
        echo "error: missing WDK/SDK file: $p" >&2
        exit 1
    fi
done

mkdir -p "$OUT_DIR" "$OBJ_DIR"

# Generate a case-sensitive-filesystem friendly include tree containing only
# the transitive #include closure of the headers used by mtkmali_wddm.c.
rm -rf "$INC_TREE"
mkdir -p "$INC_TREE"
python3 - "$INC_TREE" "$WDK_ROOT/Include/$WDK_VER" "$SDK_ROOT/Include/$WDK_VER" <<'PY'
import os
import re
import sys
from collections import deque

out, winc, sinc = sys.argv[1:4]
roots = [
    os.path.join(winc, 'km'),
    os.path.join(winc, 'shared'),
    os.path.join(sinc, 'shared'),
    os.path.join(sinc, 'um'),
    os.path.join(sinc, 'ucrt'),
]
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
seeds = [
    'ntddk.h', 'windef.h', 'winerror.h', 'wingdi.h', 'winddi.h',
    'ntddvdeo.h', 'd3dkmddi.h', 'd3dkmdt.h', 'd3dkmthk.h', 'dispmprt.h',
]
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

COMMON_FLAGS=(
    --target=aarch64-pc-windows-msvc
    -std=c11 -O2 -Wall -Wextra
    -Wno-unused-parameter -Wno-microsoft-anon-tag
    -ffreestanding -fno-stack-protector -fno-builtin -mno-red-zone
    -fms-extensions -fms-compatibility
)

clang "${COMMON_FLAGS[@]}" \
    -I"$ROOT/common/include" -DMTKMALI_WDDM \
    -c "$ROOT/soc/mt6895/mtkmali/mtkmali.c" \
    -o "$OBJ_DIR/mtkmali_main.obj"

# Compile the KMDOD as a self-consistent WDDM 2.4 DDI contract:
# Data.Version = DXGKDDI_INTERFACE_VERSION_WDDM2_4 (0x9006) and
# DXGK_DRIVERCAPS.WDDMVersion = DXGKDDI_WDDMv2_4 (0x2400).  Building the
# headers with the same 2.4 interface version avoids struct-size / DDI
# version skew between KMDOD initialization and QueryAdapterInfo.
clang "${COMMON_FLAGS[@]}" \
    -D_ARM64_ -D_KERNEL_MODE \
    -DNTDDI_VERSION=0x0A000008 -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 \
    -DDXGKDDI_INTERFACE_VERSION=0x9006 \
    -isystem "$INC_TREE" -I"$ROOT/soc/mt6895/mtkmali" \
    -c "$ROOT/soc/mt6895/mtkmali/mtkmali_wddm.c" \
    -o "$OBJ_DIR/mtkmali_wddm.obj"

LIB="$WDK_ROOT/Lib/$WDK_VER/km/ARM64"
lld-link /machine:arm64 /subsystem:native,10.00 /osversion:10.00 /driver:wdm \
    /entry:DriverEntry /nodefaultlib /tsaware:no /fixed:no /dynamicbase \
    /base:0x140000000 /opt:ref /opt:icf /incremental:no /integritycheck:no \
    /out:"$OUT" \
    "$OBJ_DIR/mtkmali_main.obj" "$OBJ_DIR/mtkmali_wddm.obj" \
    "$LIB/displib.lib" "$LIB/ntoskrnl.lib" "$LIB/hal.lib" \
    "$LIB/bufferoverflowfastfailk.lib" "$LIB/libcntpr.lib"

echo "built: $OUT"
ls -l "$OUT"
sha256sum "$OUT"
