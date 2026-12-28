[English](README.md) | **简体中文**

# mtk-woa-drivers

**[MediaTek-WOA](https://github.com/MediaTek-WOA)** 社区维护的 **MediaTek 天玑 / Helio** 原生 **Windows 11 ARM64** 内核驱动仓库（与 UEFI 仓库 [`Mu-MediaTek`](https://github.com/MediaTek-WOA/Mu-MediaTek) 独立分开存放）。

> **免责声明：** 非官方社区项目，与联发科（MediaTek Inc.）官方无关。

## MT6895 驱动（Xiaomi Civi 3 `yuechu` / Redmi Note 12T Pro `pearl`）

| ACPI ID | 驱动文件 | 设备名称 | 供应商 | 状态 |
| :--- | :--- | :--- | :--- | :--- |
| `ACPI\MTKU0001` | `mtkufs.sys` | MediaTek MT6895 UFS 3.1 Host Controller | MediaTek | 已启动；已枚举真实型号与 256 GB（`SAMSUNG KLUEG8UHGC-B0E1`）；`READ(10/16)` 调试中 |
| `ACPI\SYNA3907` | `syna3907.sys` | Synaptics S3907 SPI Touchscreen | Synaptics | 已启动；SPI2 TCM Mode 3 通信已打通；触摸上报调试中 |
| `ACPI\MTKB6375` | `mtkbat.sys` | TI BQ28Z610 Fuel Gauge Battery (MT6375) | Texas Instruments / MediaTek | 已启动；实时电量百分比正常显示 |
| `ACPI\MTKK0001` | `mtkkeys.sys` | MediaTek MT6363 Power & Volume Buttons | MediaTek | 已启动；SPMI/KPD 空闲状态已验证 |

## 编译

在 Linux 上使用 `clang` + `lld-link` 及 ARM64 导入库（`ntoskrnl.lib`、`storport.lib`、`hidclass.lib`、`battc.lib`）交叉编译：

```bash
make -C MT6895 LIBDIR=/path/to/arm64-libs all
```

请勿提交签名私钥、编译产物 `.sys` 或固件 dump。

## 许可证

BSD-2-Clause-Patent
