# MT6895 Mali-G610 Windows ARM64 PanVK ICD (Phase 3A)

This directory contains the Windows ARM64 userspace Vulkan driver and build /
deployment assets for the MT6895 Mali-G610 MC6 (`yuechu` / Xiaomi Civi 3).

## Architecture

- **`vulkan_panfrost.dll`** — Mesa 26.3.3 PanVK Vulkan ICD cross-compiled with
  llvm-mingw UCRT for Windows ARM64. It advertises `VK_KHR_win32_surface` and
  uses Mesa's Win32 GDI software present path (`wsi_device.sw_device = true`)
  so `vkcube` / Win32 swapchains work without D3D12 composition.
- **`win32/win32_drm.c`** — user-mode DRM/Panthor shim. It translates the
  Panthor IOCTLs consumed by Mesa's `pan_kmod` and Vulkan runtime into
  `DeviceIoControl` calls on `\\.\MtkMali0`. DRM syncobjs are emulated
  in-process; GPU group completion fences are polled through
  `MTKMALI_IOCTL_SYNCOBJ_WAIT` against the kernel CSG sync page.
- **`mtkmali.sys`** (built from the parent directory) — WDM kernel driver:
  - one shared doorbell per CSG slot (`slot + 1`), all queues in a group share
    it, matching Panthor/Kbase/MaliMetal/Pearl;
  - `TILER_HEAP_CREATE` / `TILER_HEAP_DESTROY` IOCTLs, newest-first chunk
    chaining with write-back cached mappings, 2 MiB alignment for large chunks;
  - CS_TILER_OOM servicing from the wait path (allocate a new chunk, update
    `HeapStart`/`HeapEnd`, flip `CS_TILER_OOM`, toggle CSG/global doorbells);
  - AS LOCK + FLUSH_MEM after page-table edits so runtime VM_BINDs are visible
    to a live MMU.
- **Windows ARM64 cache ops**: Meson builds `cache_ops_null.c` on Windows
  (no `CTR_EL0` / `dc cvac` / `dc civac`), and PanVK uses the 64-byte
  `nonCoherentAtomSize` fallback.
- **`vulkan-1.dll`**, **`vulkaninfo.exe`**, **`vkcube.exe`** — Khronos Vulkan
  Loader/Tools 1.4.363 cross-compiled with the same llvm-mingw toolchain.

## Build

Host generators (`mesa_clc`, `vtn_bindgen2`, `panfrost_compile`) must be built
natively from the same Mesa 26.3.3 tree. By default the script looks in
`/tmp/opencode/mesa-host-tools/bin` and the llvm-mingw toolchain in
`/home/mytiantian/toolchains/llvm-mingw`; override with `MESA_HOST_TOOLS_DIR`
and `LLVM_MINGW_ROOT`.

```bash
PATH=/tmp/opencode/mesa-host-tools/bin:/tmp/mesa-venv/bin:$PATH \
  ./build-panvk-win.sh /path/to/clean/mesa-26.3.3 build-win out
```

The script copies the Windows headers / `win32_drm.c` / `mtkmali_uapi.h` into
a clean Mesa 26.3.3 tree, applies `mesa-26.3.3-win32-panvk.patch` (idempotent),
runs Meson with the release cross configuration, and strips the result to
`out/vulkan_panfrost.dll`.

For `vulkaninfo.exe`, apply `vulkan-tools-1.4.363-win32-mingw.patch` to
Vulkan-Tools 1.4.363 before building: without it, `User32Handles` is only
initialized for `_MSC_VER` and llvm-mingw builds crash in `AppCreateWin32Window`.

## Files

| File | Purpose |
|---|---|
| `mesa-26.3.3-win32-panvk.patch` | Tracked Mesa modifications (PanVK, kmod, WSI, compiler bitfields, libsync, DRM syncobj, Win32 ready sync) |
| `win32/win32_drm.c`, `win32/include/` | Windows DRM/Panthor shim and compatibility headers |
| `mtkmali_uapi.h` | Copy of `../mtkmali_uapi.h` used when building the ICD |
| `cross/aarch64-windows.txt` | Meson cross file for llvm-mingw ARM64 UCRT |
| `panvk_icd.arm64.json` | Vulkan ICD manifest (`api_version` 1.4.363, relative DLL path) |
| `build-panvk-win.sh` | Reproducible clean-tree cross-build script |
| `vulkan-tools-1.4.363-win32-mingw.patch` | Fix `vulkaninfo` Win32 `User32Handles` initialization under llvm-mingw |
| `install-panvk.cmd` | Elevated Windows install/update script (driver, ICD, tools, registry) |
| `run-panvk-tests.cmd` | Regression + Vulkan validation script |

## Deployment and validation

On Windows ARM64 as Administrator, from the deployed package directory:

```cmd
install-panvk.cmd
:: If mtkmali.sys was replaced while loaded, reboot once:
shutdown /r /t 2
```

This copies `mtkmali.sys` to `C:\Windows\System32\drivers\`, stages the ICD,
loader and tools in `C:\mali\panvk\`, and registers the manifest value under
`HKLM\SOFTWARE\Khronos\Vulkan\Drivers` as `REG_DWORD 0`.

After reboot:

```cmd
C:\mali\panvk\run-panvk-tests.cmd
```

Expected results:

1. `mtkmali_test.exe`: `PASS compute ... matched=16/16`.
2. `vulkaninfo --summary`: Mali-G610 (PanVK / Panthor), API version >= 1.3
   (Mesa 26.3.3 reports 1.4.363 on v10), Win32 surface extension present.
3. `vkcube.exe --c 30 --width 500 --height 500 --suppress_popups`: exits 0 and
   displays a rotating 3D cube (GDI software present path).
4. `C:\mtkmali.log` contains `GROUP_CREATE`, `GROUP_SUBMIT`, `TILER_HEAP_CREATE`
   and (if needed) `CS_TILER_OOM` servicing lines without faults/fatal errors.

## Artifact hashes (this build)

```text
mtkmali.sys           fc8d9dec828156957cb854fa5e450ab16319023e641c406c69433b99ad2506d7  (80,896 B)
vulkan_panfrost.dll   ec841c5b720a79329f6d854f198a6ecc58c846fb4913ac205932ab7c3745f67b  (17,774,592 B, stripped)
panvk_icd.arm64.json  c7722d984e570d1948ac2bdc1ea68637e812bb501fa227eeee32a2936a2e09d3
vulkaninfo.exe        c39bc55b42e8e9d8f6cae5039cebda0bf36b685b7f50f4c1d2e598fcbad39bc8  (1,966,080 B)
install-panvk.cmd     3e3c1ccc23da4af438e2a882eedca941912a8e2b097f8d1ee9d61515cc139944
```
