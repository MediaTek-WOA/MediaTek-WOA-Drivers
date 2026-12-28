**English** | [简体中文](README.zh-CN.md)

# mtk-woa-drivers

Native **Windows 11 ARM64** kernel drivers for **MediaTek Dimensity / Helio** devices under **[MediaTek-WOA](https://github.com/MediaTek-WOA)** (kept separate from the UEFI repository [`Mu-MediaTek`](https://github.com/MediaTek-WOA/Mu-MediaTek)).

> **Disclaimer:** Unofficial community project. Not affiliated with or endorsed by MediaTek Inc.

## MT6895 Drivers (Xiaomi Civi 3 `yuechu` / Redmi Note 12T Pro `pearl`)

| ACPI ID | Driver | Device Description | Vendor | Status |
| :--- | :--- | :--- | :--- | :--- |
| `ACPI\MTKU0001` | `mtkufs.sys` | MediaTek MT6895 UFS 3.1 Host Controller | MediaTek | Started; real model & 256 GB enumerated (`SAMSUNG KLUEG8UHGC-B0E1`); `READ(10/16)` WIP |
| `ACPI\SYNA3907` | `syna3907.sys` | Synaptics S3907 SPI Touchscreen | Synaptics | Started; SPI2 TCM Mode 3 communication verified; touch report WIP |
| `ACPI\MTKB6375` | `mtkbat.sys` | TI BQ28Z610 Fuel Gauge Battery (MT6375) | Texas Instruments / MediaTek | Started; live battery % working |
| `ACPI\MTKK0001` | `mtkkeys.sys` | MediaTek MT6363 Power & Volume Buttons | MediaTek | Started; SPMI/KPD idle state verified |

## Building

Drivers are cross-compiled on Linux using `clang` + `lld-link` and ARM64 import libraries (`ntoskrnl.lib`, `storport.lib`, `hidclass.lib`, `battc.lib`):

```bash
make -C MT6895 LIBDIR=/path/to/arm64-libs all
```

Never commit private signing keys, `.sys` binaries, or firmware dumps.

## License

BSD-2-Clause-Patent
