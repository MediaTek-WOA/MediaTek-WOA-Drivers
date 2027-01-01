# yunluo Mali-G57 MC2 UMD（Mesa Panfrost d3d10umd）

`yunluo_mali_umd.dll` 的完整用户态源码，与 `devices/xiaomi/yunluo/mali` 中的内核驱动
`yunluomali.sys`（WDDM KMD，服务 `yunluomali_trace`）配套，版本 **0.3.0.7**。

Mesa 基线：`26.3` 分支，HEAD `d49ebef13186ddc4a0219dd79fc4c70b56b01b85`（详见 `mesa-git-info.txt`）。

## 目录结构

```text
umd/
├── src/gallium/frontends/d3d10umd/   # D3D10/11 UMD 前端源码（38 个文件，Mesa 上游未跟踪的本地前端）
├── mesa-local-changes.patch           # 相对 Mesa 26.3 d49ebef 的本地修改（43 个文件）
├── mesa-git-info.txt                  # Mesa 基线 commit、作者与修改文件清单
├── runtime/                           # Mali WDDM KMT 传输 / DRM 兼容层 / CRT 源码（17 个文件）
├── build/                             # 0.3.0.7 最终链接脚本、入口、导出表、资源与版本信息
├── LICENSE                            # MIT（Mesa / runtime 第三方代码）
└── README.md
```

仓库遵循贡献规范，**不提交编译产物**（`.obj`/`.lib`/`.dll`/`.map`）和预编译依赖。

## 本地修改范围（`mesa-local-changes.patch` + `d3d10umd/`）

- **d3d10umd 前端**：从 Mesa 删除后恢复的 D3D10 DDI 前端，并做了 WDDM/ARM64/MSVC 适配、
  D3D9 兼容路径、共享 BGRA 主表面、Present 拷贝与缩放、`SV_VertexID` 修正、
  双源混合（DirectWrite 字形）降级与 `SAMPLE`/`SAMPLE_I` 分离采样器输出 swizzle。
- **Mesa 公共层**：`tgsi_to_nir` 支持 TGSI `SAMPLE`/`SAMPLE_I` 分离采样器视图与资源 swizzle、
  纹理计数与 TTN 跟踪；`renderonly` 辅助接口；`libsync`/`os_mman`/`blake3` 的 Windows 适配。
- **Panfrost 后端**：WDDM KMT 设备封装、Valhall v9 (Mali-G57) 双核支持、无 VBO 的渲染支撑、
  16 MiB tiler heap、着色器磁盘/内存缓存、同步与 fence（Windows 事件）、混合状态与
  双源混合补丁、大量 WDDM 跟踪点（`yunluo_umd_trace`，写 `YunluoUmd-0307.log`）。
- **runtime/**：复用 Mali WDDM 内核接口的 `mali_drm.cpp`、`mali_wddm_kmt.c` 及最小
  C/C++ 运行时，导出 `OpenAdapter10_2`、`D3DKMT*` 等入口（见 `build/d3d10_arm64.def`）。

## 构建说明

`build/build-0307.py` 与 `build/compile-vertex-0297.py` 是从维护者构建工作区原样归档的
最终构建脚本，依赖原工作区的目录布局（`umd-build/{mesa-build,obj,kits,msvc,bin,libs-arm64,libs,cross}`
及同级的 `mesa-src`），本仓库不携带这些二进制依赖（`.obj`/`.lib`/`.a`/工具链）：

1. 准备 Mesa 源码（`26.3`，`d49ebef13186ddc4a0219dd79fc4c70b56b01b85`），应用
   `mesa-local-changes.patch`，并把 `src/gallium/frontends/d3d10umd/` 放回 Mesa 对应路径；
2. 准备 ARM64 WDK 26100、Windows SDK 导入库、MSVC ARM64 `link.exe`（Wine 下运行）以及
   Panfrost/WDDM 预编译的 `libmesa_arm64.lib` 等；
3. 按原目录布局放置 `runtime/` 与 `build/` 中的文件，运行 `python3 build/build-0307.py`
   生成 `yunluo_mali_umd.dll`（0.3.0.7，导出表见 `build/d3d10_arm64.def`）。

## 已知问题（0.3.0.7）

- DirectWrite / D2D 界面文字不渲染（其余 UI、图片正常）；字形着色器路径使用
  `ld`（映射到 TGSI `SAMPLE_I`）与双源混合，相关线索见 `TRACE.txt` 与 `ShaderNir.c`；
- 面板默认按原生竖屏 `1200x2000` 暴露，VidPn 未固定 90° 旋转（`mali/display/src/MtkDispVidPn.c`）；
- 模糊背景（Mica/Acrylic）外围出现一圈灰边（疑与采样地址模式/采样器翻译有关）；
- 60/90 Hz 切换仍在排查。

## 许可

Mesa 及其衍生代码（`src/gallium/frontends/d3d10umd`、`mesa-local-changes.patch` 修改的
Mesa 代码）与 `runtime/` 采用 **MIT** 许可，见 `LICENSE`；仓库整体为 BSD-2-Clause-Patent。
