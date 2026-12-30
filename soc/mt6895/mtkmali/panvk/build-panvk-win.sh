#!/usr/bin/env bash
# Cross-build the Windows ARM64 Mesa PanVK Vulkan ICD for MT6895 / Mali-G610.
#
# Usage:
#   MESA_HOST_TOOLS_DIR=/path/to/mesa-host-tools/bin \
#     ./build-panvk-win.sh /path/to/clean/mesa-26.3.3 [build-dir] [out-dir]
#
# The Mesa tree is patched in place, built with the llvm-mingw UCRT toolchain,
# and the resulting DLL is stripped into <out-dir>/vulkan_panfrost.dll.
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

if [ "$#" -lt 1 ] || [ "$#" -gt 3 ]; then
   echo "usage: $0 <clean-mesa-26.3.3-src> [build-dir] [out-dir]" >&2
   exit 2
fi

mesa_src="$(cd "$1" && pwd)"
if [ ! -f "$mesa_src/meson.build" ]; then
   echo "error: '$mesa_src' is not a Mesa source tree (meson.build missing)" >&2
   exit 2
fi

build_dir="${2:-$here/build-win}"
out_dir="${3:-$here/out}"
mkdir -p "$(dirname "$build_dir")" "$out_dir"

# The Windows cross build needs Native host generators built from the same
# Mesa version.  They are not part of the Windows package; point this variable
# at a Linux host build's bin directory, or ensure they are already on PATH.
MESA_HOST_TOOLS_DIR="${MESA_HOST_TOOLS_DIR:-/tmp/opencode/mesa-host-tools/bin}"
if [ -d "$MESA_HOST_TOOLS_DIR" ]; then
   export PATH="$MESA_HOST_TOOLS_DIR:$PATH"
fi
LLVM_MINGW_ROOT="${LLVM_MINGW_ROOT:-/home/mytiantian/toolchains/llvm-mingw}"
if [ -d "$LLVM_MINGW_ROOT/bin" ]; then
   export PATH="$LLVM_MINGW_ROOT/bin:$PATH"
fi

for tool in meson ninja aarch64-w64-mingw32-clang aarch64-w64-mingw32-strip \
            mesa_clc vtn_bindgen2 panfrost_compile; do
   if ! command -v "$tool" >/dev/null 2>&1; then
      echo "error: required host tool '$tool' not found on PATH" >&2
      echo "       set MESA_HOST_TOOLS_DIR to Mesa's native build bin directory" >&2
      exit 1
   fi
done

# Install the Windows compatibility headers and PanVK DRM/Panthor shim.
mkdir -p "$mesa_src/cross" \
         "$mesa_src/include/sys" \
         "$mesa_src/src/panfrost/vulkan"
# Rewrite the toolchain prefix in the cross file so LLVM_MINGW_ROOT is honored.
sed "s#/home/mytiantian/toolchains/llvm-mingw#${LLVM_MINGW_ROOT}#g" \
   "$here/cross/aarch64-windows.txt" > "$mesa_src/cross/aarch64-windows.txt"
for hdr in err.h poll.h xf86drm.h; do
   install -m 0644 "$here/win32/include/$hdr" "$mesa_src/include/$hdr"
done
for hdr in "$here"/win32/include/sys/*.h; do
   install -m 0644 "$hdr" "$mesa_src/include/sys/$(basename "$hdr")"
done
install -m 0644 "$here/win32/win32_drm.c" \
   "$mesa_src/src/panfrost/vulkan/win32_drm.c"
install -m 0644 "$here/mtkmali_uapi.h" \
   "$mesa_src/src/panfrost/vulkan/mtkmali_uapi.h"

patch_file="$here/mesa-26.3.3-win32-panvk.patch"
if git -C "$mesa_src" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
   if git -C "$mesa_src" apply --check "$patch_file" 2>/dev/null; then
      git -C "$mesa_src" apply "$patch_file"
   elif git -C "$mesa_src" apply --reverse --check "$patch_file" 2>/dev/null; then
      echo "Mesa patch already applied"
   else
      echo "error: Mesa patch does not apply cleanly or is partially applied" >&2
      exit 1
   fi
elif patch -d "$mesa_src" -p1 --forward --dry-run < "$patch_file" >/dev/null 2>&1; then
   patch -d "$mesa_src" -p1 --forward < "$patch_file"
elif patch -d "$mesa_src" -p1 --reverse --dry-run < "$patch_file" >/dev/null 2>&1; then
   echo "Mesa patch already applied"
else
   echo "error: Mesa patch does not apply cleanly or is partially applied" >&2
   exit 1
fi

if [ -d "$build_dir" ] && [ -n "$(ls -A "$build_dir" 2>/dev/null)" ]; then
   echo "error: build directory '$build_dir' is not empty; use a fresh path" >&2
   exit 1
fi

meson setup "$build_dir" "$mesa_src" \
   --cross-file "$mesa_src/cross/aarch64-windows.txt" \
   -Dplatforms=windows \
   -Dvulkan-drivers=panfrost \
   -Dgallium-drivers= \
   -Dglx=disabled \
   -Degl=disabled \
   -Dgbm=disabled \
   -Dshader-cache=disabled \
   -Dvideo-codecs= \
   -Dtools= \
   -Dbuild-tests=false \
   -Dvalgrind=disabled \
   -Dllvm=disabled \
   -Dlibunwind=disabled \
   -Dzstd=disabled \
   -Dvulkan-layers= \
   -Dmicrosoft-clc=disabled \
   -Dmesa-clc=system \
   -Dprecomp-compiler=system \
   -Dxmlconfig=disabled \
   -Dexpat=disabled \
   -Dbuildtype=release \
   -Dzlib:default_library=static

ninja -C "$build_dir" src/panfrost/vulkan/libvulkan_panfrost.dll

built_dll="$build_dir/src/panfrost/vulkan/libvulkan_panfrost.dll"
aarch64-w64-mingw32-strip --strip-unneeded "$built_dll" \
   -o "$out_dir/vulkan_panfrost.dll"
install -m 0644 "$here/panvk_icd.arm64.json" \
   "$out_dir/panvk_icd.arm64.json"

echo "Built $out_dir/vulkan_panfrost.dll"
sha256sum "$out_dir/vulkan_panfrost.dll" "$out_dir/panvk_icd.arm64.json"
