**English** | [简体中文](README.zh-CN.md)

# MediaTek-WOA-Drivers

Native **Windows 11 ARM64** kernel drivers for **MediaTek Dimensity / Helio** devices under **[MediaTek-WOA](https://github.com/MediaTek-WOA)** (maintained separately from the UEFI repository [`Mu-MediaTek`](https://github.com/MediaTek-WOA/Mu-MediaTek)).

> **Disclaimer:** Unofficial community project. Not affiliated with or endorsed by MediaTek Inc.

## Directory Layout

Drivers are separated into **common**, **SoC-shared**, and **device-specific** layers:

```text
common/
├── include/win_wdm.h            # Shared ARM64 WDM headers & klog helpers
└── tools/sign_pe.py             # Pure-Linux Authenticode PE signer

soc/
└── mt6895/                      # Shared across MT6895 devices (yuechu, pearl, ...)
    ├── mtkufs/                  # UFSHCI 3.1 Storport miniport (LUN 2 only + GPT write guard)
    └── mtkkeys/                 # MT6363 SPMI / KPD Power & Volume buttons HID miniport

devices/
└── xiaomi/
    └── yuechu/                  # Xiaomi Civi 3 specific peripherals
        ├── syna3907/            # Synaptics S3907 SPI2 TCM touchscreen HID miniport
        └── mtkbat/              # TI BQ28Z610 fuel gauge + MT6375 charger/OTG
```

## Driver Status

| Scope | ACPI ID | Driver | Device Description | Vendor | Status |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `soc/mt6895` | `ACPI\MTKU0001` | `mtkufs.sys` | MediaTek MT6895 UFS 3.1 Host Controller | MediaTek | Started; real model & 256 GB enumerated (`SAMSUNG KLUEG8UHGC-B0E1`); single-segment DMA verified |
| `soc/mt6895` | `ACPI\MTKK0001` | `mtkkeys.sys` | MediaTek MT6363 Power & Volume Buttons | MediaTek | Working (Power / Volume keys verified on hardware) |
| `devices/xiaomi/yuechu` | `ACPI\SYNA3907` | `syna3907.sys` | Synaptics S3907 SPI Touchscreen | Synaptics | Started; SPI2 TCM Mode 3 communication verified; touch report WIP |
| `devices/xiaomi/yuechu` | `ACPI\MTKB6375` | `mtkbat.sys` | TI BQ28Z610 Fuel Gauge Battery (MT6375) | Texas Instruments / MediaTek | Started; live battery % working |

## Building

Drivers are cross-compiled on Linux using `clang` + `lld-link` and ARM64 import libraries (`ntoskrnl.lib`, `storport.lib`, `hidclass.lib`, `battc.lib`):

```bash
# Build all
make LIBDIR=/path/to/arm64-libs all

# Or build by target
make LIBDIR=/path/to/arm64-libs mt6895
make LIBDIR=/path/to/arm64-libs yuechu
```

## Contributing

- Place SoC-wide drivers (UFS, USB, clocks, PMIC/SPMI) under `soc/<soc>/`.
- Place board-specific peripherals (touchscreen panel, fuel gauge, audio codec) under `devices/<vendor>/<codename>/`.
- Never commit private signing keys, compiled `.sys` binaries, or firmware dumps.

## License

BSD-2-Clause-Patent
