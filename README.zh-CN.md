[English](README.md) | **简体中文**

# MediaTek-WOA-Drivers

**[MediaTek-WOA](https://github.com/MediaTek-WOA)** 社区维护的 **MediaTek 天玑 / Helio** 原生 **Windows 11 ARM64** 内核驱动仓库（与 UEFI 仓库 [`Mu-MediaTek`](https://github.com/MediaTek-WOA/Mu-MediaTek) 独立分开存放）。

> **免责声明：** 非官方社区项目，与联发科（MediaTek Inc.）官方无任何关联。

## 目录规范

驱动严格按 **公共基础 / SoC 通用 / 设备特有** 三层拆分：

```text
common/
├── include/win_wdm.h            # 公共 ARM64 WDM 头文件与 klog 辅助函数
└── tools/
    ├── sign_pe.py               # 纯 Linux Authenticode PE 签名工具
    └── patch_mtk_usbxhci.py     # ARM64 USBXHCI.SYS MediaTek EP_BPKTS 周期端点自动补丁工具

soc/
├── mt6789/
│   └── mtkufs/                  # yunluo Storport 迷你端口
└── mt6895/                      # MT6895 平台通用（yuechu、pearl 等复用）
    ├── mtkufs/                  # UFSHCI 3.1 Storport 迷你端口（仅暴露 LUN 2 + GPT 防写）
    └── mtkkeys/                 # MT6363 SPMI / KPD 电源与音量键 HID 迷你端口

devices/
└── xiaomi/
    ├── yunluo/                  # Redmi Pad
    │   └── nt36523/             # Novatek GPIO SPI 触摸屏
    ├── yuechu/                  # Xiaomi Civi 3 设备特有外设
    │   ├── syna3907/            # Synaptics S3907 SPI2 TCM 触摸屏 HID 迷你端口
    │   └── mtkbat/              # TI BQ28Z610 电量计 + MT6375 充电/OTG
    └── rubens/                  # Redmi K50（MT6895）设备特有外设
        ├── mtkbat/              # TI BQ28Z610（5500 mAh）+ MT6375 完整 OTG 升压补偿/关 WDT
        ├── mtkkeys/             # MT6363 / KPD 电源与音量键（rubens 极性）
        └── stfts/               # STMicroelectronics FingerTip S (SALIXP) SPI2 5 点触控 HID 迷你端口
```

## 驱动状态

| 层级 | ACPI ID | 驱动文件 | 设备名称 | 供应商 | 状态 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `soc/mt6789` | `ACPI\MTK0F01` | `yunluo_ufs.sys` | Redmi Pad UFS | MediaTek | r9（0.9.0.0）源码。LUN2 直通读写，LUN0/1 写入仅保存在内存中 |
| `devices/xiaomi/yunluo` | `ACPI\YUNT0001` | `yunluo_touch_hid.sys` | NT36523 HID 触摸屏 | Novatek | v1.0.0.0 此前已在 WinPE 实机验证 |
| `soc/mt6895` | `ACPI\MTKU0001` | `mtkufs.sys` | MediaTek MT6895 UFS 3.1 Host Controller | MediaTek | 已启动；已枚举真实型号与 256 GB（`SAMSUNG KLUEG8UHGC-B0E1`）；单段 DMA 已验证 |
| `soc/mt6895` | `ACPI\MTKK0001` | `mtkkeys.sys` | MediaTek MT6363 Power & Volume Buttons | MediaTek | 正常可用（电源/音量键实机验证通过） |
| `devices/xiaomi/yuechu` | `ACPI\SYNA3907` | `syna3907.sys` | Synaptics S3907 SPI Touchscreen | Synaptics | 已启动；SPI2 TCM Mode 3 通信已打通；触摸上报调试中 |
| `devices/xiaomi/yuechu` | `ACPI\MTKB6375` | `mtkbat.sys` | TI BQ28Z610 Fuel Gauge Battery (MT6375) | Texas Instruments / MediaTek | 已启动；实时电量百分比正常显示 |
| `devices/xiaomi/rubens` | `ACPI\MTKB6375` | `mtkbat.sys` | TI BQ28Z610 Fuel Gauge Battery (MT6375, Redmi K50) | Texas Instruments / MediaTek | Redmi K50 实机验证通过；实时电量 + MT6375 完整 5V OTG 升压补偿与关 WDT |
| `devices/xiaomi/rubens` | `ACPI\MTKK0001` | `mtkkeys.sys` | MediaTek MT6363 Power & Volume Buttons (Redmi K50) | MediaTek | Redmi K50 实机验证通过（KPD=音量下，MT6363=音量上/电源键） |
| `devices/xiaomi/rubens` | `ACPI\STFT0001` | `stfts.sys` | STMicroelectronics FingerTip S SPI Touchscreen (Redmi K50) | STMicroelectronics | Redmi K50 实机验证通过；SALIXP（`0x3640`）SPI2 5 点超分多点触控正常可用 |
| `common/tools` | `ACPI\PNP0D10` | `patch_mtk_usbxhci.py` | MediaTek xHCI 周期端点（`EP_BPKTS`）自动补丁工具 | MediaTek / Community | Redmi K50（MT6895）实机验证通过；解决微软原生 ARM64 `USBXHCI.SYS` 键鼠无输入与热插拔问题 |
| `devices/xiaomi/rothko` | `ACPI\ROTH0001` | `rothkotouch.sys` | Redmi K70 Ultra Goodix GT9916 HID 触摸屏 | Goodix | 驱动与 WinPE 诊断已加入；主机回环测试通过，待实机验证 |

## 编译

yunluo 源码使用 ARM64 WDK 26100 单独构建。触控依赖 KMDF 1.15，需自行提供由 yunluo L83 固件生成、定义了 `kNvtFw01` 的 `nt36523_fw01.h`。

> **避坑提醒（KMDF / 错误 39 / 487）：** 切勿使用 LLVM `lld-link` 18/20 链接 KMDF 驱动（如 `yunluo_touch_hid.sys`）。WDK 的 `wdfdriverentry.lib`（`stub.obj`）包含 `.impcall`（`Imp_Call_V1`）元数据，旧版 `lld-link` 不会消费该节而会原样带入最终 `.sys`（且 `LoadConfig.DynamicValueRelocTable = 0`），导致 Windows 加载驱动时报错 **Code 39** / `sc start` **487**。请使用微软 ARM64 `link.exe`（MSVC Build Tools / EWDK 中的 `Hostx64\arm64\link.exe`）进行链接，并确认最终 `.sys` 节表中不包含 `.impcall`。

在 Linux 上使用 `clang` + `lld-link` 及 ARM64 导入库（`ntoskrnl.lib`、`storport.lib`、`hidclass.lib`、`battc.lib`）交叉编译：

```bash
# 编译全部
make LIBDIR=/path/to/arm64-libs all

# 或按 SoC / 机型编译
make LIBDIR=/path/to/arm64-libs mt6895
make LIBDIR=/path/to/arm64-libs yuechu
make LIBDIR=/path/to/arm64-libs rubens
```

## 贡献规范

- 平台通用驱动（UFS、USB、时钟、PMIC/SPMI 等）放入 `soc/<soc>/`；
- 机型特有外设驱动（触摸屏、电量计、音频编解码等）放入 `devices/<vendor>/<codename>/`；
- 请勿提交签名私钥、编译产物 `.sys` 或固件 dump。

## 许可证

BSD-2-Clause-Patent
