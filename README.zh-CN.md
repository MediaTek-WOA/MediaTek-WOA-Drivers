[English](README.md) | **简体中文**

# MediaTek-WOA-Drivers

**[MediaTek-WOA](https://github.com/MediaTek-WOA)** 社区维护的 **MediaTek 天玑 / Helio** 原生 **Windows 11 ARM64** 内核驱动仓库（与 UEFI 仓库 [`Mu-MediaTek`](https://github.com/MediaTek-WOA/Mu-MediaTek) 独立分开存放）。

> **免责声明：** 非官方社区项目，与联发科（MediaTek Inc.）官方无任何关联。

## 目录规范

驱动严格按 **公共基础 / SoC 通用 / 设备特有** 三层拆分：

```text
common/
├── include/win_wdm.h            # 公共 ARM64 WDM 头文件与 klog 辅助函数
└── tools/sign_pe.py             # 纯 Linux Authenticode PE 签名工具

soc/
└── mt6895/                      # MT6895 平台通用（yuechu、pearl 等复用）
    ├── mtkufs/                  # UFSHCI 3.1 Storport 迷你端口（仅暴露 LUN 2 + GPT 防写）
    └── mtkkeys/                 # MT6363 SPMI / KPD 电源与音量键 HID 迷你端口

devices/
└── xiaomi/
    └── yuechu/                  # Xiaomi Civi 3 设备特有外设
        ├── syna3907/            # Synaptics S3907 SPI2 TCM 触摸屏 HID 迷你端口
        └── mtkbat/              # TI BQ28Z610 电量计 + MT6375 充电/OTG
```

## 驱动状态

| 层级 | ACPI ID | 驱动文件 | 设备名称 | 供应商 | 状态 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `soc/mt6895` | `ACPI\MTKU0001` | `mtkufs.sys` | MediaTek MT6895 UFS 3.1 Host Controller | MediaTek | 已启动；已枚举真实型号与 256 GB（`SAMSUNG KLUEG8UHGC-B0E1`）；`READ(10/16)` 调试中 |
| `soc/mt6895` | `ACPI\MTKK0001` | `mtkkeys.sys` | MediaTek MT6363 Power & Volume Buttons | MediaTek | 已启动；SPMI/KPD 空闲状态已验证 |
| `devices/xiaomi/yuechu` | `ACPI\SYNA3907` | `syna3907.sys` | Synaptics S3907 SPI Touchscreen | Synaptics | 已启动；SPI2 TCM Mode 3 通信已打通；触摸上报调试中 |
| `devices/xiaomi/yuechu` | `ACPI\MTKB6375` | `mtkbat.sys` | TI BQ28Z610 Fuel Gauge Battery (MT6375) | Texas Instruments / MediaTek | 已启动；实时电量百分比正常显示 |

## 编译

在 Linux 上使用 `clang` + `lld-link` 及 ARM64 导入库（`ntoskrnl.lib`、`storport.lib`、`hidclass.lib`、`battc.lib`）交叉编译：

```bash
# 编译全部
make LIBDIR=/path/to/arm64-libs all

# 或按 SoC / 机型编译
make LIBDIR=/path/to/arm64-libs mt6895
make LIBDIR=/path/to/arm64-libs yuechu
```

## 贡献规范

- 平台通用驱动（UFS、USB、时钟、PMIC/SPMI 等）放入 `soc/<soc>/`；
- 机型特有外设驱动（触摸屏、电量计、音频编解码等）放入 `devices/<vendor>/<codename>/`；
- 请勿提交签名私钥、编译产物 `.sys` 或固件 dump。

## 许可证

BSD-2-Clause-Patent
