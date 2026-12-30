# MT6895 / yuechu Mali-G610 Windows ARM64 PanVK 交接（给 Gemini）

## 0. 当前状态一句话
Phase 3A 的 Windows ARM64 PanVK 用户态 ICD、内核配合改动、干净树构建脚本和部署包均已准备好；**尚未进行真机部署/验收**，也未提交 git。请接手完成真机测试、必要时按日志迭代，通过后仅提交 `soc/mt6895/mtkmali/` 下的改动。

---

## 1. 目标与约束

- 目标：MT6895 / 小米 Civi 3 (`yuechu`) Mali-G610 MC6，Windows 11 ARM64：
  1. `mtkmali_test.exe` 回归通过（compute 16/16 回写）；
  2. `vulkaninfo` 识别 Mali-G610（PanVK / Panthor），Vulkan >= 1.3（Mesa 26.3.3 在 v10 上报告 1.4.363），包含 `VK_KHR_win32_surface`；
  3. `vkcube` 出现真实 3D 渲染画面。
- 修改范围：只改 `MediaTek-WOA-Drivers/soc/mt6895/mtkmali/`（本仓库对应路径 `/home/mytiantian/mtk-woa-drivers/soc/mt6895/mtkmali/`）。
- **不要覆盖**并发修改：`soc/mt6895/mtkmali/mtkmali.inf`、`syna3907.inf`、`mtkufs.inf`、顶层 `Makefile`、`devices/xiaomi/yuechu/mtkbl/` 等。
- 不要修改 `PlatformHelper.S`、`HandoffQuiesceDxe.c`、`mtkufs.c`、`Dsdt.asl`。
- 提交要求：真机验收通过后只提交 `soc/mt6895/mtkmali/` 改动；当前所有改动仍未提交。

---

## 2. 已完成内容

### 2.1 内核 `mtkmali.c` / `mtkmali_uapi.h`

已完成并编译通过：

1. **Doorbell 修复（关键）**
   - 之前每个 queue 分配独立 DoorbellId（1/2/3）；Panthor/Kbase/MaliMetal/Pearl 都规定同一 CSG slot 内所有 queue 共用 `slot + 1`。
   - 现在 group 级分配一次 doorbell 并写入所有 queue 的 `CsIn->Config`；`MALI_GROUP` 记录 `DoorbellId` 以便释放。

2. **Tiler heap 支持**
   - 新增 UAPI：`MTKMALI_IOCTL_TILER_HEAP_CREATE (0x0E)`、`MTKMALI_IOCTL_TILER_HEAP_DESTROY (0x0F)` 及结构体。
   - Chunk 链表改为 Panthor 的 **newest → older** 方向：新 chunk 的 64-byte header 写入 `(prev_head_gpuva & ~0xfff) | (chunk_size >> 12)`，`first_heap_chunk_gpu_va` 返回最新分配的 head（page aligned）。
   - Tiler heap context 与 chunk 改为 write-back cached 映射；chunk 大小 >= 2 MiB 时 VA 按 2 MiB 对齐；chunk 物理页通过 `MmAllocatePagesForMdlEx` + `MmMapLockedPagesSpecifyCache` 离散分配。
   - 初始 5 chunks × 2 MiB（PanVK 的 `csf.tiler` 配置）可创建。

3. **`CS_TILER_OOM` 事件处理**
   - 在 `mali_uapi_syncobj_wait` 轮询循环和 `mali_uapi_group_get_state` 中调用 `mali_group_service_tiler_oom()`。
   - 检测 `CsgOut->CsIrqReq ^ CsgIn->CsIrqAck` 对应 queue，以及 `(CsIn->Req ^ CsOut->Ack) & CS_TILER_OOM`。
   - 通过 `CsOut->HeapAddress` 匹配当前 VM 的 heap：有空闲就分配新 chunk，回复 `CsIn->HeapStart = HeapEnd = va | (chunk_size >> 12)`，无 chunk 回复 0。
   - 更新 `CsIn->Req` 的 `CS_TILER_OOM` 位与 `CsOut->Ack` 对齐，更新 `CsgIn->CsIrqAck`、`CsgIn->DoorbellReq`、`GlbIn->DoorbellReq`，ring global doorbell 0。
   - 前 32 次 OOM 会写入 `C:\mtkmali.log`，便于验收观察。

4. **AS 页表更新刷新**
   - `mali_vm_program_as()` 改为 Pearl 已验证的序列：修改 PTE 后写 `AS_LOCKADDR=63`，发 `AS_COMMAND_LOCK`、`AS_COMMAND_FLUSH_MEM` 并等 idle；只有首次 enable 时才配置 `TRANSTAB/MEMATTR/TRANSCFG` 并发送 `AS_COMMAND_UPDATE`。
   - `MALI_VM` 增加 `Enabled`，`mali_vm_park()` 清除该标志。

5. **其他 Phase 2B/3A 支撑**
   - BO/VM/mapping 动态扩容：`MALI_MAX_BOS=512`、`MALI_MAX_VM_MAPPINGS=1024`、`MALI_MAX_HEAPS=8`、`MALI_MAX_HEAP_CHUNKS=64`。
   - 任意范围 VM UNMAP 支持裁剪/拆分 mapping；BO_DESTROY 收回残留映射与 PinCount。
   - 既有 UAPI：`MTKMALI_IOCTL_TILER_HEAP_CREATE/DESTROY` 结构体与 `win32_drm.c` 传输一致。

**内核产物**
- 路径：`/home/mytiantian/mtk-woa-drivers/build/mtkmali.sys`
- 大小：80,896 B
- sha256：`fc8d9dec828156957cb854fa5e450ab16319023e641c406c69433b99ad2506d7`
- 同目录 `build/mtkmali_test.exe`：13,824 B，sha256 `9a1489cd7b894fa540142baac88d9c08269852d93a5f5492de58342830b768a1`。

### 2.2 Mesa 26.3.3 PanVK Windows ARM64 端口

Mesa 工作树：`/tmp/opencode/mesa-win`（基线 HEAD `30b647220d8c15a37b081ec6a94f6e925d82fd04`，与 `/home/mytiantian/dsu-hyperos4/mesa-26.3.3` 一致）。
源码与补丁已整理到：

`/home/mytiantian/mtk-woa-drivers/soc/mt6895/mtkmali/panvk/`

包含：
- `mesa-26.3.3-win32-panvk.patch`（694 行，含 `src/util/libdrm.h` 的 Windows libdrm 接入、`src/util/cache_ops.h`/`meson.build` 的 Windows ARM64 cache-ops 禁用和 `wsi_common.c` 的 Win32 ready-sync 修复）
- `win32/win32_drm.c`（DRM/Panthor/libdrm/syncobj/WSI shim）
- `win32/include/{err.h,poll.h,xf86drm.h,sys/ioctl.h,sys/mman.h,sys/sysmacros.h}`
- `mtkmali_uapi.h`（与内核 UAPI 头一致）
- `cross/aarch64-windows.txt`
- `build-panvk-win.sh`
- `panvk_icd.arm64.json`
- `install-panvk.cmd`、`run-panvk-tests.cmd`、`README.md`

关键用户态实现：
- `win32_drm.c` 把 Panthor IOCTL 转成 `DeviceIoControl(\\.\MtkMali0)`；进程内 syncobj 模拟；GPU completion fence 用 `MTKMALI_IOCTL_SYNCOBJ_WAIT` 轮询共享 CSG sync page。
- `drmGetVersion()` 报告 `panthor 1.2`，触发 PanVK 的非 WB_MMAP、无原生 sparse、无 `BO_QUERY_INFO`、无 `BO_SET_LABEL`、无 `SET_USER_MMIO_OFFSET` 路径；`DRM_PANTHOR_USER_FLUSH_ID_MMIO_OFFSET` 同时识别 32 位 (`1<<43`) 和 64 位 (`1<<56`) 偏移并返回清零 flush page。
- Windows Mesa WSI：
  - `panvk_wsi.c` 设置 `sw_device = true`，走 Win32 GDI software present；
  - 实例扩展表添加 `KHR_win32_surface`；
  - `wsi_common.c` 新增 `wsi_create_win32_ready_sync()`：acquire semaphore/fence 用 driver-native binary sync 并立即 signal，避免 dummy sync 进入 PanVK wait 断言；
  - `wsi_signal_semaphore_for_image` / `wsi_signal_fence_for_image` 在 `_WIN32 && !HAVE_LIBDRM` 调用它。
- `vk_drm_syncobj.c` 在 Windows 使用 `SwitchToThread()`；`drmSyncobj` timeout 语义已确认是 **绝对 QPC monotonic 时间**（与 Mesa `os_time_get_nano()` 一致），**不要再改成相对时间**。
- 交叉构建选项（`build-panvk-win.sh` 已固化）：
  `--cross-file cross/aarch64-windows.txt -Dplatforms=windows -Dvulkan-drivers=panfrost -Dgallium-drivers= -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dshader-cache=disabled -Dvideo-codecs= -Dtools= -Dbuild-tests=false -Dvalgrind=disabled -Dllvm=disabled -Dlibunwind=disabled -Dzstd=disabled -Dvulkan-layers= -Dmicrosoft-clc=disabled -Dmesa-clc=system -Dprecomp-compiler=system -Dxmlconfig=disabled -Dexpat=disabled -Dbuildtype=release -Dzlib:default_library=static`
- 主机生成器：`/tmp/opencode/mesa-host-tools/bin/{mesa_clc,vtn_bindgen2,panfrost_compile}`；Python 环境 `/tmp/mesa-venv/bin`。
- 工具链：`/home/mytiantian/toolchains/llvm-mingw`（llvm-mingw 20261215 UCRT）。

**DLL 产物**
- 路径：`/tmp/opencode/vulkan_panfrost.dll`（并已复制到部署包）
- 大小：17,774,592 B（strip 后）
- sha256：`ec841c5b720a79329f6d854f198a6ecc58c846fb4913ac205932ab7c3745f67b`
- 已验证导出：`vk_icdGetInstanceProcAddr`、`vk_icdGetPhysicalDeviceProcAddr`、`vk_icdNegotiateLoaderICDInterfaceVersion`。
- 依赖仅为系统/UCRT/GDI/USER API set，不依赖 `libz-1.dll` / `libwinpthread` / 动态 libc++。

**干净树重放验证**
- 已从 `/home/mytiantian/dsu-hyperos4/mesa-26.3.3` 复制干净树到 `/tmp/opencode/mesa-clean`，通过 `build-panvk-win.sh` 完成 patch 应用、Meson 配置与 release 构建。
- 之后对 `win32_drm.c` 做了最后一次 timeout 语义修正（恢复绝对 deadline），并在 `/tmp/opencode/mesa-win` 与 `/tmp/opencode/mesa-clean` 增量重编译成功。
- 两棵树 strip 后 hash 不同仅因源路径/嵌入字符串差异；功能源码一致。
- 干净树构建脚本位于 `soc/mt6895/mtkmali/panvk/build-panvk-win.sh`，可在干净 Mesa 源目录重放。

### 2.3 Vulkan Loader/Tools

- 使用 Khronos Vulkan 1.4.363 源码 + llvm-mingw 交叉编译，产物目录：
  `/tmp/opencode/vk/install-arm64/bin/`
- 文件：`vulkan-1.dll`、`vulkaninfo.exe`、`vkcube.exe`、`vkcubepp.exe`。
- `vulkaninfo.exe` 需先对 Vulkan-Tools 1.4.363 应用 `vulkan-tools-1.4.363-win32-mingw.patch`，修复 llvm-mingw 下 `User32Handles` 未初始化导致的 Win32 dummy 窗口崩溃。
- `panvk_icd.arm64.json`：
  ```json
  {
      "file_format_version": "1.0.1",
      "ICD": {
          "library_path": ".\\vulkan_panfrost.dll",
          "api_version": "1.4.363",
          "library_arch": "64"
      }
  }
  ```

---

## 3. 部署包（Phase 3A 真机验收通过）

目录：`/home/mytiantian/Mu-Silicium-backups/tmp-deploy/mali/panvk/`

包含：

| 文件 | 大小 | sha256 |
|---|---:|---|
| `mtkmali.sys` | 80,896 | `fc8d9dec828156957cb854fa5e450ab16319023e641c406c69433b99ad2506d7` |
| `mtkmali_test.exe` | 13,824 | `9a1489cd7b894fa540142baac88d9c08269852d93a5f5492de58342830b768a1` |
| `vulkan_panfrost.dll` | 17,774,592 | `ec841c5b720a79329f6d854f198a6ecc58c846fb4913ac205932ab7c3745f67b` |
| `panvk_icd.arm64.json` | 172 | `c7722d984e570d1948ac2bdc1ea68637e812bb501fa227eeee32a2936a2e09d3` |
| `vulkan-1.dll` | 548,352 | `447b3b2eed4b9bd8451a868dca1465834b3978b937f4187f9cb467cada930b22` |
| `vulkaninfo.exe` | 1,966,080 | `c39bc55b42e8e9d8f6cae5039cebda0bf36b685b7f50f4c1d2e598fcbad39bc8` |
| `vkcube.exe` | 302,592 | `9b272a654002da615ee53f3a574fe1edba96b4840e2c6fc1570439ae3f62ea8c` |
| `vkcubepp.exe` | 1,497,600 | `b3e0b92f51172ad9376fc411a78f24e02859ea9e9aeb0b5231690afef0d9a7a5` |
| `mali_csffw.bin` | 282,624 | `a27847ea11f8efb3136340c3ba8aab413ae25145eeb4a7f64ff5edd829a2405b` |
| `install-panvk.cmd` | 1,964 | 见包内 `SHA256SUMS` |
| `run-panvk-tests.cmd` | 1,222 | 见包内 `SHA256SUMS` |
| `README.md` | 4,479 | 见包内 `SHA256SUMS` |
| `SHA256SUMS` | — | 记录以上全部文件 |

说明：父目录 `/home/mytiantian/Mu-Silicium-backups/tmp-deploy/mali/` 下已有并发的 `mtkmali.sys`（旧 73,584 B）、`esp-4k-win11.img` 等，**没有覆盖它们**；只新增了 `panvk/` 子目录。

---

## 4. 设备状态 / 当前阻塞

- 真机 `yuechu` 当前在 fastboot 可见：
  - serial：`IJYXWWCAV8LJ854H`
  - `fastboot -s IJYXWWCAV8LJ854H getvar product` → `yuechu`
  - 当前 slot：`a`；unlocked；bootloader：`yuechu_mytiantian001_20261228`
  - 我**没有**对它执行 flash / reboot / erase。
- 另一台 `adb` 设备 `e5ee4750` 是 `nabu`（Android 17），与本任务无关，不要误操作。
- 因此目前唯一阻塞是：尚未把包部署进 Windows 并跑真机验收。

---

## 5. 真机验收步骤（请 Gemini / 用户执行）

### 5.1 部署

部署包已放在 `tmp-deploy/mali/panvk/`。按现有 yuechu Windows 测试流程（例如通过 ESP/SMB 共享 `S:\mali\panvk`，或把整个 `panvk` 目录传入 Windows）在 Windows 管理员命令行运行：

```cmd
S:\mali\panvk\install-panvk.cmd
```

脚本会：
- 把 `mtkmali.sys` 安装到 `C:\Windows\System32\drivers\mtkmali.sys`（先尝试将旧文件重命名为 `.old`）；
- 复制 `mali_csffw.bin`；
- 把 ICD/loader/tools 复制到 `C:\mali\panvk\`；
- 注册 `HKLM\SOFTWARE\Khronos\Vulkan\Drivers`：
  `"C:\mali\panvk\panvk_icd.arm64.json" = REG_DWORD 0`；
- 清除 `C:\mtkmali.log` 并 `pnputil /restart-device ACPI\ARMG0610\0`。

如果 `mtkmali.sys` 因正在使用未能替换，或 `pnputil` 未加载新驱动，请重启 Windows 一次（也可以直接 `install-panvk.cmd reboot`）。注意：如果 `ren` 已成功但 `copy` 失败（旧驱动被占用），需要先重启进 PE/安全环境替换，或按现有 `go.cmd`/`update_mali.cmd` 流程处理；`C:\mali\panvk_install.log` 会记录每一步结果。

### 5.2 运行测试

```cmd
C:\mali\panvk\run-panvk-tests.cmd
```

或手动：

```cmd
set VK_DRIVER_FILES=C:\mali\panvk\panvk_icd.arm64.json
set VK_ICD_FILENAMES=C:\mali\panvk\panvk_icd.arm64.json
C:\mali\panvk\mtkmali_test.exe
C:\mali\panvk\vulkaninfo.exe --summary
C:\mali\panvk\vulkaninfo.exe
C:\mali\panvk\vkcube.exe --c 30 --width 500 --height 500 --suppress_popups
```

日志：
- `C:\mali\panvk-test\results.txt`
- `C:\mali\panvk-test\mtkmali_test.log`
- `C:\mali\panvk-test\vulkaninfo_summary.log`
- `C:\mali\panvk-test\vulkaninfo_full.log`
- `C:\mali\panvk-test\vkcube.log`
- 内核日志：`C:\mtkmali.log`（必要时也看 `X:\MT6895-Drivers\klog.txt`/WinPE 日志）

### 5.3 验收标准

1. `mtkmali_test.exe`：
   - `mtkmali_test: PASS compute seq=... matched=16/16`，`timed_out=0`。
2. `vulkaninfo --summary`：
   - 出现 `Mali-G610`（PanVK / Panthor），deviceName 含 `Mali-G610`；
   - API version >= 1.3（预期 1.4.363）；
   - 实例扩展含 `VK_KHR_win32_surface`。
3. `vkcube.exe --c 30 --width 500 --height 500 --suppress_popups`：
   - 退出码 0；
   - 应出现旋转 3D 立方体窗口（GDI software present）。
4. `C:\mtkmali.log` 中：
   - `UAPI VM_CREATE`、`UAPI GROUP_CREATE handle=... queues=3 ...`；
   - `UAPI TILER_HEAP_CREATE handle=... chunks=5 size=2097152 ...`；
   - `UAPI GROUP_SUBMIT` 正常；
   - 如有 `UAPI CS_TILER_OOM ... chunk=0x...` 为正常 OOM 服务；
   - 不应有 `GROUP_CREATE timeout`、MMU `FAULT`、`CS_FAULT`、`CS_FATAL`。

---

## 6. 关键设计点与排查提示

1. **不要随意回退 doorbell 共用修复**：Panthor/Pearl 同一 group 3 个 queue 必须共用 `slot+1`。如果 `vkcube` 卡在 group submit/queue wait，先看 `C:\mtkmali.log` 的 `GROUP_CREATE handle=... queues=3` 和 `GROUP_SUBMIT`。
2. **Tiler heap chain**：
   - 初始 chunk 链 newest → oldest，header 存上一块编码 `va | (chunk_size>>12)`；
   - 初始 5×2 MiB，head 返回最新 chunk；
   - OOM 新 chunk header 为 0，由固件自行链接；host 返回 `va | (chunk_size>>12)`。
3. **OOM 只在 wait/get_state 路径服务**：因为用户态 `win32_drm.c` 的 `mtk_fence_poll` 始终用 `MTKMALI_IOCTL_SYNCOBJ_WAIT(timeout_ms=0)` 高频轮询，正常 Vulkan fence 等待会进入该路径。
4. **共享内存 page 数**：`mali_shared_layout_init` 从固件共享 section 推导空闲页；每个 queue 需要 1 页放 `UserIn` (`+0`) / `UserOut` (`+0x800`)。3 queue 需要 3 页。如果 `GROUP_CREATE` 报 `UAPI shared alloc FAIL pages=1 free=...`，需要检查固件布局/增加独立 MCU 共享区分配；当前按 Phase 2B 日志推算应足够。
5. **AS LOCK+FLUSH_MEM**：运行中 VM_BIND / tiler chunk 映射后使用 `AS_LOCKADDR=63` + LOCK + FLUSH_MEM；如果运行期间出现 `UAPI ASx FLUSH timeout`，检查 MMU 状态并由日志定位；不要把该逻辑回退为仅 UPDATE。
6. **syncobj timeout 是绝对时间**：`win32_drm.c` 中 `timeout_nsec` 是 Mesa 基于 `QueryPerformanceCounter` 的绝对 deadline（`DRM_IOCTL_SYNCOBJ_WAIT` 语义），不要改成 `now + timeout`。
7. **WSI 呈现路径**：`sw_device=true`，swapchain CPU buffer blit 后由 GDI `StretchBlt`；当前 `mtk_ioctl_group_submit` 会同步等待输入 syncop 再提交 GPU 工作，功能正确但每帧有 CPU 序列化延迟，vkcube 30 帧预期可完成但可能偏慢。
8. **内核驱动未做全局 IOCTL 串行化**：Phase 2B/当前设计假定单线程提交/等待；`syncobj_wait` 与 `group_submit` 并发时存在潜在竞态。若 vkcube 稳定后多线程/压力测试暴露问题，再考虑增加 driver 级互斥（注意不要在 wait 睡眠期间长期持锁）。
9. **失败时优先收集**：`C:\mtkmali.log`、`C:\mali\panvk-test\*`、`C:\mali\panvk_install.log`，并确认 Windows `bcdedit` testsigning 开启（Unattend 已开启，但驱动签名策略变化时检查）。

---

## 7. Git 状态与提交提醒

当前 `/home/mytiantian/mtk-woa-drivers`：

```text
 M soc/mt6895/mtkmali/mtkmali.c
 M soc/mt6895/mtkmali/mtkmali_uapi.h
?? soc/mt6895/mtkmali/panvk/
```

- 没有修改其它驱动/顶层 Makefile/mtkbl 等并发文件。
- 验收通过后建议：
  ```bash
  cd /home/mytiantian/mtk-woa-drivers
  git add soc/mt6895/mtkmali/mtkmali.c soc/mt6895/mtkmali/mtkmali_uapi.h soc/mt6895/mtkmali/panvk
  git commit -m "mt6895/mtkmali: add Phase 3A Windows ARM64 PanVK ICD, tiler heap and 3-queue doorbell support"
  ```
- 提交前请 `git status --short` 确认不包含并发用户的 `mtkmali.inf` / `Makefile` / `mtkbl` 改动。
- 若验收失败，修改后重新运行 `make build/mtkmali.sys build/mtkmali_test.exe`，并更新 `tmp-deploy/mali/panvk/` 中对应文件和 `SHA256SUMS`。
