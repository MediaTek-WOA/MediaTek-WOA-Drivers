**English** | [简体中文](README.zh-CN.md)

# MediaTek-WOA-Drivers

Native **Windows 11 ARM64** kernel drivers for **MediaTek Dimensity / Helio** devices under **[MediaTek-WOA](https://github.com/MediaTek-WOA)** (maintained separately from the UEFI repository [`Mu-MediaTek`](https://github.com/MediaTek-WOA/Mu-MediaTek)).

> **Disclaimer:** Unofficial community project. Not affiliated with or endorsed by MediaTek Inc.

## Directory Layout

Drivers are separated into **common**, **SoC-shared**, and **device-specific** layers:

```text
common/
├── include/win_wdm.h            # Shared ARM64 WDM headers & klog helpers
└── tools/
    ├── sign_pe.py               # Pure-Linux Authenticode PE signer
    └── patch_mtk_usbxhci.py     # ARM64 USBXHCI.SYS MediaTek EP_BPKTS periodic scheduler patcher

soc/
├── mt6789/
│   └── mtkufs/                  # yunluo Storport miniport
└── mt6895/                      # Shared across MT6895 devices (yuechu, pearl, ...)
    ├── mtkufs/                  # UFSHCI 3.1 Storport miniport (LUN 2 only + GPT write guard)
    └── mtkkeys/                 # MT6363 SPMI / KPD Power & Volume buttons HID miniport

devices/
└── xiaomi/
    ├── yunluo/                  # Redmi Pad (MT6789)
    │   ├── nt36523/             # Novatek GPIO SPI touchscreen
    │   ├── mali/                # Mali-G57 MC2 WDDM KMD (yunluomali_trace), display & tests
    │   ├── umd/                 # Mali-G57 MC2 UMD (Mesa 26.3 Panfrost d3d10umd, runtime & build scripts)
    │   ├── gpu/                 # Legacy experimental DOD driver (yunluodod)
    │   ├── keys/                # PMIC & Power/Volume buttons (YUNB0001)
    │   ├── power/               # Fuel gauge & I2C0/5 charging (YBAT0001)
    │   ├── i2c/                 # MT6789 I2C controller (YUNI0001)
    │   ├── connectivity/        # Experimental BTIF / connectivity transport
    │   ├── package.py           # Packaging & signing helper
    │   └── TESTING.txt          # Hardware testing & safety notes
    ├── yuechu/                  # Xiaomi Civi 3 specific peripherals
    │   ├── syna3907/            # Synaptics S3907 SPI2 TCM touchscreen HID miniport
    │   └── mtkbat/              # TI BQ28Z610 fuel gauge + MT6375 charger/OTG
    └── rubens/                  # Redmi K50 (MT6895) specific peripherals
        ├── mtkbat/              # TI BQ28Z610 (5500 mAh) + MT6375 full OTG boost / WDT-off
        ├── mtkkeys/             # MT6363 / KPD Power & Volume buttons (rubens polarity)
        └── stfts/               # STMicroelectronics FingerTip S (SALIXP) SPI2 5-point touch HID miniport
```

## Driver Status

| Scope | ACPI ID | Driver | Device Description | Vendor | Status |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `soc/mt6789` | `ACPI\MTK0F01` | `yunluo_ufs.sys` | MediaTek MT6789 UFS Host Controller (LUN0/1 write-protected) | MediaTek | r9 (0.9.0.0) source. LUN2 uses direct I/O. Writes to LUN0/1 are volatile. |
| `devices/xiaomi/yunluo` | `ACPI\YUNT0001` | `yunluo_touch_hid.sys` | Novatek NT36523 HID Touchscreen | Novatek | v1.0.0.0 previously verified in WinPE |
| `devices/xiaomi/yunluo/mali` | `ACPI\ARMG0057` | `yunluomali.sys` (+ `umd/` `yunluo_mali_umd.dll`) | ARM Mali-G57 MC2 GPU (MT6789) | ARM / MediaTek | `0.3.0.7` UMD source. `0.3.0.2` displayed Win11 desktop with D3D11 readback pass and ~89 Hz; DirectWrite / D2D text rendering fixed in UMD (typed integer VS vertex inputs). 60/90 Hz switching WIP. Vendored core under MIT (`mali/vendor/LICENSE/LICENSE`). |
| `devices/xiaomi/yunluo/keys` | `ACPI\YUNB0001` | `yunluo_keys.sys` | MediaTek MT6366 Power & Volume Buttons | MediaTek | `0.1.0.0` source (required by `yunluomali` and `yunluo_power`) |
| `devices/xiaomi/yunluo/power` | `ACPI\YBAT0001` | `yunluo_power.sys` | MediaTek MT6366 Fuel Gauge Battery (TI BQ25890 Charger) | Texas Instruments / MediaTek | `0.1.0.0` experimental source (depends on `yunluo_keys`; no fast-charge/full thermal policy yet) |
| `devices/xiaomi/yunluo/i2c` | `ACPI\YUNI0001` | `yunluo_i2c.sys` | MediaTek MT6789 I2C Controller | MediaTek | `1.0.0.0` experimental source |
| `devices/xiaomi/yunluo/gpu` | `ACPI\ARMG0057` | `yunluodod.sys` | MediaTek MT6789 Display-Only Driver (WDDM) | MediaTek | `0.1.0.0` experimental source; do not install alongside `mali/yunluomali.inf` |
| `devices/xiaomi/yunluo/connectivity` | — | KMDF source | Redmi Pad BTIF / connectivity transport | Community | Experimental source + host tests |
| `soc/mt6895` | `ACPI\MTKU0001` | `mtkufs.sys` | MediaTek MT6895 UFS 3.1 Host Controller | MediaTek | Started; real model & 256 GB enumerated (`SAMSUNG KLUEG8UHGC-B0E1`); single-segment DMA verified |
| `soc/mt6895` | `ACPI\MTKK0001` | `mtkkeys.sys` | MediaTek MT6363 Power & Volume Buttons | MediaTek | Working (Power / Volume keys verified on hardware) |
| `devices/xiaomi/yuechu` | `ACPI\SYNA3907` | `syna3907.sys` | Synaptics S3907 SPI Touchscreen | Synaptics | Started; SPI2 TCM Mode 3 communication verified; touch report WIP |
| `devices/xiaomi/yuechu` | `ACPI\MTKB6375` | `mtkbat.sys` | TI BQ28Z610 Fuel Gauge Battery (MT6375) | Texas Instruments / MediaTek | Started; live battery % working |
| `devices/xiaomi/rubens` | `ACPI\MTKB6375` | `mtkbat.sys` | TI BQ28Z610 Fuel Gauge Battery (MT6375, Redmi K50) | Texas Instruments / MediaTek | Verified on Redmi K50; live battery % + 5V OTG boost (full compensation, WDT off) |
| `devices/xiaomi/rubens` | `ACPI\MTKK0001` | `mtkkeys.sys` | MediaTek MT6363 Power & Volume Buttons (Redmi K50) | MediaTek | Verified on Redmi K50 (KPD=VolDown, MT6363=VolUp/Power) |
| `devices/xiaomi/rubens` | `ACPI\STFT0001` | `stfts.sys` | STMicroelectronics FingerTip S SPI Touchscreen (Redmi K50) | STMicroelectronics | Verified on Redmi K50; SALIXP (`0x3640`) SPI2 5-point super-res multi-touch working |
| `common/tools` | `ACPI\PNP0D10` | `patch_mtk_usbxhci.py` | MediaTek xHCI Periodic Endpoint (`EP_BPKTS`) Patcher | MediaTek / Community | Verified on Redmi K50 (MT6895); fixes USB keyboard, mouse & hotplug on inbox ARM64 `USBXHCI.SYS` |
| `devices/xiaomi/rothko` | `ACPI\ROTH0001` | `rothkotouch.sys` | Redmi K70 Ultra Goodix GT9916 HID Touchscreen | Goodix | Driver and WinPE diagnostics added; host loopback test passed, pending hardware verification |

## Building

The yunluo sources use the ARM64 WDK 26100 separately from the Makefile targets below. Touch requires KMDF 1.15 and an external `nt36523_fw01.h` defining `kNvtFw01` from the yunluo L83 firmware. `devices/xiaomi/yunluo/mali` is packaged via `devices/xiaomi/yunluo/package.py` using the `yunluomali_trace` service (keep the legacy `yunluomali` service disabled) and pairs with the ARM64 Mesa Panfrost `d3d10umd` UMD source in `devices/xiaomi/yunluo/umd` (`yunluo_mali_umd.dll`). See `devices/xiaomi/yunluo/TESTING.txt` and `devices/xiaomi/yunluo/mali/TRACE.txt` for safety and recovery notes.

> **Warning (KMDF / Error 39 / 487):** Do **not** link KMDF drivers (e.g. `yunluo_touch_hid.sys`) with LLVM `lld-link` 18/20. WDK `wdfdriverentry.lib` (`stub.obj`) contains `.impcall` (`Imp_Call_V1`) metadata that older `lld-link` leaves unconsumed in the final `.sys` (with `LoadConfig.DynamicValueRelocTable = 0`), causing Windows to reject the image with **Code 39** / `sc start` **error 487**. Link KMDF `.sys` binaries with Microsoft ARM64 `link.exe` (`Hostx64\arm64\link.exe` from MSVC Build Tools / EWDK) and verify that the final `.sys` has no `.impcall` section.

Drivers are cross-compiled on Linux using `clang` + `lld-link` and ARM64 import libraries (`ntoskrnl.lib`, `storport.lib`, `hidclass.lib`, `battc.lib`):

```bash
# Build all
make LIBDIR=/path/to/arm64-libs all

# Or build by target
make LIBDIR=/path/to/arm64-libs mt6895
make LIBDIR=/path/to/arm64-libs yuechu
make LIBDIR=/path/to/arm64-libs rubens
```

## Contributing

- Place SoC-wide drivers (UFS, USB, clocks, PMIC/SPMI) under `soc/<soc>/`.
- Place board-specific peripherals (touchscreen panel, fuel gauge, audio codec) under `devices/<vendor>/<codename>/`.
- Never commit private signing keys, compiled `.sys` binaries, or firmware dumps.

## License

BSD-2-Clause-Patent
