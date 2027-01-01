/*
 * MediaTek MT6895 / MT6637 Wi-Fi W1 UAPI (Xiaomi Civi 3 / yuechu)
 *
 * W1 is a bounded power/identification probe:
 *   AO/SPM/INFRACFG/TOP MMIO
 *   -> PMIF SWINF3 -> MT6363/MT6368 RF LDO snapshot + enable + restore
 *   -> CONN power/clock/reset/protection
 *   -> CONN IP identify (0x18011000 == 0x02050100)
 *   -> D-die SYSRAM/efuse, POS3, WT_SLP, A-die pinmux/reset
 *   -> RFSPI MT6637 CHIP_ID (0x02C) + efuse (0x108/0x130..0x13C)
 *   -> clean CONN power-down and restore of SPM/clock/protection/PMIC.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#pragma once

#include <stdint.h>

#define MTK_WIFI_DEVICE_PATH_W     L"\\\\.\\MtkWifi0"
#define MTK_WIFI_UAPI_VERSION      1u
#define MTK_WIFI_W2_UAPI_VERSION   1u
#define MTK_WIFI_LDO_FIELD_COUNT   9u
#define MTK_WIFI_LDO_MON_COUNT     4u
#define MTK_WIFI_EFUSE_WORD_COUNT  4u
#define MTK_WIFI_NVRAM_MAX         8192u

/* CTL_CODE(FILE_DEVICE_UNKNOWN=0x22, fn=0x800.., METHOD_BUFFERED=0, FILE_ANY_ACCESS=0) */
#define MTK_WIFI_IOCTL_RUN_W1      0x00222000u
#define MTK_WIFI_IOCTL_GET_STATUS  0x00222004u
#define MTK_WIFI_IOCTL_RUN_W2      0x00222008u
#define MTK_WIFI_IOCTL_GET_STATUS_W2 0x0022200Cu
#define MTK_WIFI_IOCTL_SET_NVRAM   0x00222010u
#define MTK_WIFI_IOCTL_RUN_W3      0x00222014u
#define MTK_WIFI_IOCTL_GET_STATUS_W3 0x00222018u
#define MTK_WIFI_IOCTL_SET_W3_FEM  0x0022201Cu
#define MTK_WIFI_W3_UAPI_VERSION   2u
#define MTK_WIFI_W3_MAX_APS        64u
/* W3 FEM profiles.  Input to SET_W3_FEM is one uint32_t profile index:
 *   0=nofem (no pinmux, zero COM_FEM)
 *   1=wlan7207h+wlan7207c (pinmux + full COM_FEM)
 *   2=wlan7207h+wlan7205c (pinmux + full COM_FEM)
 *   3=qm42195+qm45197 (pinmux + full COM_FEM)
 *   4=pinmux-only (pinmux + zero COM_FEM)
 *   5=COM_FEM ID-only, no pinmux (id=0x00220407, count=0)
 *   6=COM_FEM full mapping, no pinmux (id=0x00220407, count=15)
 *   7=pinmux + COM_FEM ID-only (id=0x00220407, count=0)
 */
/* Rev5 default is 0 (nofem), matching Android DT epa_elna_mtk parts[0..1]
 * and the observed board strap; 1..3/7 remain selectable for FEM variants. */
#define MTK_WIFI_W3_FEM_DEFAULT    0u
#define MTK_WIFI_W3_FEM_MAX_PROFILE 7u

/* Error/status stage. 0 means no error. */
enum {
    MTK_WIFI_STAGE_NONE = 0,
    MTK_WIFI_STAGE_MMAP = 1,
    MTK_WIFI_STAGE_PMIF_PROBE = 2,
    MTK_WIFI_STAGE_PREFLIGHT = 3,
    MTK_WIFI_STAGE_OWNERSHIP = 4,
    MTK_WIFI_STAGE_PROTECTION = 5,
    MTK_WIFI_STAGE_SPM_ENABLE = 6,
    MTK_WIFI_STAGE_POWER_ON = 7,
    MTK_WIFI_STAGE_CLOCK = 8,
    MTK_WIFI_STAGE_IDENTIFY = 9,
    MTK_WIFI_STAGE_D_DIE_CFG = 10,
    MTK_WIFI_STAGE_POS3 = 11,
    MTK_WIFI_STAGE_WT_SLP = 12,
    MTK_WIFI_STAGE_ADIE_PINMUX = 13,
    MTK_WIFI_STAGE_ADIE_SUPPLIES = 14,
    MTK_WIFI_STAGE_ADIE_RESET = 15,
    MTK_WIFI_STAGE_ADIE_ID = 16,
    MTK_WIFI_STAGE_ADIE_EFUSE = 17,
    MTK_WIFI_STAGE_ADIE_INIT = 18,
    MTK_WIFI_STAGE_ADIE_RELEASE = 19,
    MTK_WIFI_STAGE_POWER_OFF = 20,
    MTK_WIFI_STAGE_RESTORE = 21,
    MTK_WIFI_STAGE_DONE = 22
};

/*
 * Structured W1 result returned by both RUN_W1 and GET_STATUS.
 * All fields are 32-bit, little-endian, and fixed-size for ARM64 user mode.
 * LDO field indices follow the driver's snapshot/restore table:
 *   0 MT6363 SID4 VRFIO18 VOSEL  0x1F2C
 *   1 MT6363 SID4 VRFIO18 CON0   0x1BCD
 *   2 MT6363 SID4 VCN13 VOSEL    0x1B3F
 *   3 MT6363 SID4 VCN13 VOCAL    0x1F88
 *   4 MT6363 SID4 VCN13 CON0     0x1D07
 *   5 MT6368 SID5 VCN33_1 VOSEL  0x1DB1
 *   6 MT6368 SID5 VCN33_1 CON0   0x1CC0
 *   7 MT6368 SID5 VCN33_2 VOSEL  0x1DB5
 *   8 MT6368 SID5 VCN33_2 CON0   0x1CCE
 * ldo_mon[] = VRFIO18 MON, VCN13 MON, VCN33_1 MON, VCN33_2 MON.
 */
typedef struct _MTK_WIFI_W1_RESULT {
    uint32_t version;              /* MTK_WIFI_UAPI_VERSION; 0 = never run */
    uint32_t size;                 /* sizeof(MTK_WIFI_W1_RESULT) */

    uint32_t success;              /* 1 only if probe + cleanup/restore passed */
    uint32_t error_stage;          /* MTK_WIFI_STAGE_* */
    uint32_t error_detail;         /* sub-stage / failed field / raw value */

    /* PMIF SWINF3 (0x08C0..0x08E8). SWINF2 is never touched by this driver. */
    uint32_t pmif_status;          /* 0=ok, 1..8 driver PMIF error code */
    uint32_t pmif_error_stage;     /* PMIF transaction sub-stage */
    uint32_t pmif_tx_count;
    uint32_t pmif_init_done;       /* 0x000 */
    uint32_t pmif_inf_en;          /* 0x024 (after own channel enable) */
    uint32_t pmif_arb_en;          /* 0x150 (after own channel enable) */
    uint32_t pmif_cmdissue_en;     /* 0x3B8 */
    uint32_t pmif_swinf3_sta;      /* 0x8E8 final snapshot */
    uint32_t pmif_last_sta;        /* last SWINF3 STA observed */
    uint32_t pmif_last_cmd;        /* last SWINF3 ACC command */
    uint32_t pmif_channel_initial; /* 1 if bit13 was already set in both regs */
    uint32_t pmif_channel_enabled; /* 1 if bit13 verified enabled in both regs */
    uint32_t pmif_hwcid63;         /* SID4 addr 0x09 (expected 0x63) */
    uint32_t pmif_hwcid68;         /* SID5 addr 0x09 (expected 0x68) */
    uint32_t pmif_hwcid_ok;

    /* CONN power/clock/SPM snapshots (AO registers only after cleanup). */
    uint32_t conn_initial_power;   /* SPM+0xE04 before any write */
    uint32_t conn_initial_enable;  /* SPM+0x000 before any write */
    uint32_t conn_initial_clock;   /* TOP+0x150 before any write */
    uint32_t conn_powered_status;  /* SPM+0xE04 when CONN is powered */
    uint32_t conn_final_power;     /* SPM+0xE04 after cleanup */
    uint32_t spm_final_enable;     /* SPM+0x000 after cleanup */
    uint32_t top_final_clock;      /* TOP+0x150 after cleanup */
    uint32_t power_restore_ok;
    uint32_t protection_restored_ok;

    /* CONN IP / clock detector. */
    uint32_t conn_ip;              /* 0x18011000, expected 0x02050100 */
    uint32_t conn_ip_ok;
    uint32_t clock_detector;       /* 0x18023000+0x000 */
    uint32_t bus_timeout_irq;      /* 0x18023000+0x400 */

    /* D-die / POS3 / WT_SLP. */
    uint32_t d_die_efuse;          /* CFG_ON+0x20, also SYSRAM+0x3820 */
    uint32_t d_die_cfg_ok;
    uint32_t pos3_ok;
    uint32_t wt_slp_ok;
    uint32_t adie_gpio20_before;
    uint32_t adie_gpio20_after;
    uint32_t adie_gpio21_before;
    uint32_t adie_gpio21_after;
    uint32_t adie_gpio21_final;
    uint32_t adie_top_ck_before;
    uint32_t adie_top_ck_after;

    /* MT6637 A-die identification. */
    uint32_t adie_id;              /* RFSPI 0x02C, high16 expected 0x6637 */
    uint32_t adie_id_ok;
    uint32_t efuse_valid;          /* RFSPI 0x108 bit29 valid */
    uint32_t efuse_ctrl;           /* final RFSPI 0x108 value */
    uint32_t efuse[4];             /* RFSPI 0x130..0x13C -> SYSRAM 0x3804.. */
    uint32_t adie_init_ok;
    uint32_t adie_ok;              /* full ADIE handoff including release */

    /* ADIE LDO snapshot/restore through PMIF SWINF3. */
    uint32_t ldo_ok;               /* snapshot + enable + monitor passed */
    uint32_t ldo_restore_ok;       /* all touched fields restored + verified */
    uint32_t ldo_mon[4];           /* VRFIO18/VCN13/VCN33_1/VCN33_2 MON */
    uint32_t ldo_saved[9];         /* pre-W1 masked values */
    uint32_t ldo_final[9];         /* post-restore masked values (0xffffffff if unknown) */

    /* Overall cleanup snapshot. */
    uint32_t cleanup_ok;
    uint32_t reserved[8];
} MTK_WIFI_W1_RESULT;

/* W2 boot/download probe stages. */
enum {
    MTK_WIFI_W2_STAGE_NONE = 0,
    MTK_WIFI_W2_STAGE_PRELOAD = 1,
    MTK_WIFI_W2_STAGE_MMAP = 2,
    MTK_WIFI_W2_STAGE_W1_BRINGUP = 3,
    MTK_WIFI_W2_STAGE_WFSYS_POWER = 4,
    MTK_WIFI_W2_STAGE_EMI_STAGE = 5,
    MTK_WIFI_W2_STAGE_ROM_RELEASE = 6,
    MTK_WIFI_W2_STAGE_OWNERSHIP = 7,
    MTK_WIFI_W2_STAGE_WFDMA_INIT = 8,
    MTK_WIFI_W2_STAGE_AP2WF = 9,
    MTK_WIFI_W2_STAGE_FW_START = 10,
    MTK_WIFI_W2_STAGE_N9_READY = 11,
    MTK_WIFI_W2_STAGE_NIC_CAP = 12,
    MTK_WIFI_W2_STAGE_NVRAM = 13,
    MTK_WIFI_W2_STAGE_DMA_STOP = 14,
    MTK_WIFI_W2_STAGE_ROM_RESTORE = 15,
    MTK_WIFI_W2_STAGE_WFSYS_OFF = 16,
    MTK_WIFI_W2_STAGE_POWER_OFF = 17,
    MTK_WIFI_W2_STAGE_DONE = 18
};

/*
 * Optional runtime NVRAM injection interface (future LUN2/UFS extraction).
 * The CLI can read /APCFG/APRDEB/WIFI from the raw UFS LUN2 and submit it via
 * MTK_WIFI_IOCTL_SET_NVRAM.  If no blob has been injected, W2 reads
 * C:\Windows\System32\drivers\mtkwifi\WIFI instead.
 * source is informational: 1=local file, 2=injected/CLI extraction.
 */
typedef struct _MTK_WIFI_NVRAM_BLOB {
    uint32_t version;
    uint32_t size;
    uint32_t source;
    uint32_t reserved;
    uint8_t  data[MTK_WIFI_NVRAM_MAX];
} MTK_WIFI_NVRAM_BLOB;

/*
 * Structured W2 result returned by RUN_W2/GET_STATUS_W2.
 * Layout is fixed (all 32-bit little-endian fields) for ARM64 user mode.
 * w1 contains the complete W1 power/PMIF/LDO/ADIE snapshot.
 */
typedef struct _MTK_WIFI_W2_RESULT {
    uint32_t version;              /* MTK_WIFI_W2_UAPI_VERSION; 0 = never run */
    uint32_t size;                 /* sizeof(MTK_WIFI_W2_RESULT) */
    uint32_t success;
    uint32_t error_stage;          /* MTK_WIFI_W2_STAGE_* */
    uint32_t error_detail;

    MTK_WIFI_W1_RESULT w1;

    /* Runtime file preload / firmware validation. */
    uint32_t nv_source;            /* 1=local file, 2=injected blob */
    uint32_t wifi_size;
    uint32_t wifi_tags;            /* yuechu WIFI expected 22 */
    uint32_t wifi_enabled;
    uint32_t wifi_declared_size;
    uint32_t wifi_mac_lo;          /* bytes 0..3 */
    uint32_t wifi_mac_hi;          /* bytes 4..5 in low 16 bits */
    uint32_t wifi_country;         /* [0] in bits 7:0, [1] in bits 15:8 */
    uint32_t rom_file_size;
    uint32_t ram_file_size;
    uint32_t ram_region_count;
    uint32_t ram_emi_regions;
    uint32_t ram_dyn_regions;

    /* EMI staging at 0x8E500000. */
    uint32_t emi_segments;
    uint32_t emi_bytes;
    uint32_t emi_verify_ok;
    uint32_t emi_first_word;
    uint32_t emi_date_word;
    uint32_t emi_last_word;
    uint32_t emi_coredump_zeroed;

    /* WFSYS + ROM. */
    uint32_t wfsys_ip;
    uint32_t wfsys_ip_ok;
    uint32_t wfsys_powered;
    uint32_t rom_mailbox;
    uint32_t rom_index;
    uint32_t rom_ready;
    uint32_t rom_polls;
    uint32_t rom_config_restored_ok;

    /* AP2WF dynamic window copy. */
    uint32_t ap2wf_original;
    uint32_t ap2wf_final;
    uint32_t ap2wf_regions;
    uint32_t ap2wf_bytes;
    uint32_t ap2wf_verify_mismatch;
    uint32_t ap2wf_restore_ok;

    /* WFDMA0 at 0xBD000000 (TX15/TX0/RX0..3). */
    uint32_t dma_base;
    uint32_t dma_size;
    uint32_t wfdma_glo;
    uint32_t wfdma_int_sta;
    uint32_t wfdma_int_ena;
    uint32_t tx15_base, tx15_count, tx15_cidx, tx15_didx;
    uint32_t tx0_base, tx0_count, tx0_cidx, tx0_didx;
    uint32_t rx0_base, rx0_count, rx0_cidx, rx0_didx;
    uint32_t rx1_base, rx1_count, rx1_cidx, rx1_didx;
    uint32_t rx2_base, rx2_count, rx2_cidx, rx2_didx;
    uint32_t rx3_base, rx3_count, rx3_cidx, rx3_didx;
    uint32_t dma_cleanup_ok;

    /* HIF ownership / FW_START / N9 ready. */
    uint32_t lpctl_initial;
    uint32_t lpctl_driver_owned;
    uint32_t lpctl_restored_ok;
    uint32_t fw_start_tx_ok;
    uint32_t fw_start_result_seen;
    uint32_t fw_start_status;
    uint32_t fw_start_cid;
    uint32_t fw_start_seq;
    uint32_t ready_reg;
    uint32_t n9_ready;
    uint32_t n9_ready_value;
    uint32_t n9_polls;

    /* POST-START GET_NIC_CAPABILITY. */
    uint32_t nic_cap_tx_ok;
    uint32_t nic_cap_seen;
    uint32_t nic_cap_v2;
    uint32_t nic_cap_fallback;
    uint32_t nic_cap_eid;
    uint32_t nic_cap_seq;
    uint32_t nic_cap_tags;
    uint32_t nic_cap_single_sku;
    uint32_t nic_cap_parse_ok;
    uint32_t nic_cap_fw_ver;
    uint32_t nic_cap_hw_ver;
    uint32_t nic_cap_adie_id;
    uint32_t nic_cap_mac_lo;
    uint32_t nic_cap_mac_hi;
    uint32_t nic_cap_payload0;
    uint32_t nic_cap_payload1;

    /* WIFI NVRAM fragments (normal-space CID 0x48). */
    uint32_t nvram_expected;
    uint32_t nvram_fragments;
    uint32_t nvram_bytes_sent;
    uint32_t nvram_last_used;
    uint32_t nvram_ok;
    uint32_t nvram_failed_index;

    /* Cleanup. */
    uint32_t wfsys_power_restored;
    uint32_t wfsys_reset_restored;
    uint32_t cleanup_ok;
    uint32_t failed_register;
    uint32_t last_event[4];
    uint32_t reserved[16];
} MTK_WIFI_W2_RESULT;

/* W3 control initialization + dual-band scan stages. */
enum {
    MTK_WIFI_W3_STAGE_NONE = 0,
    MTK_WIFI_W3_STAGE_W2_BOOT = 1,
    MTK_WIFI_W3_STAGE_PHY_INIT = 2,
    MTK_WIFI_W3_STAGE_CTRL_INIT = 3,
    MTK_WIFI_W3_STAGE_SCAN_BUILD = 4,
    MTK_WIFI_W3_STAGE_SCAN_SUBMIT = 5,
    MTK_WIFI_W3_STAGE_SCAN_WAIT = 6,
    MTK_WIFI_W3_STAGE_CLEANUP = 7,
    MTK_WIFI_W3_STAGE_DONE = 8
};

typedef struct _MTK_WIFI_W3_AP {
    uint32_t bssid_lo;             /* bytes 0..3 */
    uint32_t bssid_hi;             /* bytes 4..5 in bits 15:0 */
    uint32_t channel;
    int32_t  rssi;                 /* dBm, signed */
    uint32_t band;                 /* 1=2.4GHz, 2=5GHz */
    uint32_t flags;                /* bit0=privacy/capability privacy */
    uint32_t ssid_len;
    uint8_t  ssid[32];
    uint8_t  reserved[4];
} MTK_WIFI_W3_AP;

typedef struct _MTK_WIFI_W3_RESULT {
    uint32_t version;              /* MTK_WIFI_W3_UAPI_VERSION; 0 = never run */
    uint32_t size;                 /* sizeof(MTK_WIFI_W3_RESULT) */
    uint32_t success;
    uint32_t error_stage;          /* MTK_WIFI_W3_STAGE_* */
    uint32_t error_detail;

    MTK_WIFI_W2_RESULT w2;

    /* Pre-FW PHY Action (CID 0x08): NVRAM+FEM+LAA config then force cal. */
    uint32_t phy_config_ok;
    uint32_t phy_cal_ok;
    uint32_t phy_nvram_bytes;
    uint32_t phy_config_bytes;
    uint32_t phy_cal_bytes;
    uint32_t phy_event;
    uint32_t phy_status;
    uint32_t phy_polls;

    /* Control initialization. */
    uint32_t use_v2_domain;
    uint32_t control_ok;
    uint32_t command_seq;
    uint32_t seq_last;
    uint32_t cmd_power_ok;
    uint32_t basic_config_ok;
    uint32_t domain_ok;
    uint32_t country_power_ok;
    uint32_t nvram_ok;
    uint32_t rx_filter_ok;
    uint32_t bss_info_ok;
    uint32_t bss_activate_ok;
    uint32_t ps_profile_ok;

    /* Scan / RX aggregation. */
    uint32_t scan_rounds_requested;
    uint32_t scan_rounds_done;
    uint32_t scan_done_events;
    uint32_t scan_seq_last;
    uint32_t scan_channels_last;
    uint32_t scan_polls_last;
    uint32_t frames_seen;
    uint32_t frames_rejected;
    uint32_t raw_rx;
    uint32_t rx2_data;
    uint32_t rx2_sw;
    uint32_t band_frames_2g;
    uint32_t band_frames_5g;
    uint32_t band_unique_2g;
    uint32_t band_unique_5g;
    uint32_t ap_count;

    /* WFDMA / DMASHDL profile diagnostics. */
    uint32_t dmashdl_ok;
    uint32_t dmashdl_opt;
    uint32_t dmashdl_page;
    uint32_t dmashdl_refill;
    uint32_t dmashdl_g0;
    uint32_t dmashdl_g15;

    /* Control command result diagnostics (normal-space CMD_RESULT). */
    uint32_t cmd_results_seen;
    uint32_t cmd_results_failed;
    uint32_t last_cmd_result_cid;
    uint32_t last_cmd_result_status;
    uint32_t last_cmd_result_seq;

    /* EVENT_SCAN_DONE v4 firmware stats (last matching event). */
    uint32_t scan_event_seq_last;
    uint32_t scan_done_state_last;
    uint32_t scan_done_version_last;
    uint32_t scan_sparse_ch_last;
    uint32_t scan_stats_valid;
    uint32_t scan_stats_rounds;
    uint32_t scan_bp_total_last;
    uint32_t scan_mdrdy_total_last;
    uint32_t scan_dur_bcn_last;
    uint32_t scan_bcn_2g4_last;
    uint32_t scan_bcn_5g_last;
    uint32_t scan_time_ms_last;
    uint32_t scan_chan_bp_nonzero_last;
    uint32_t scan_chan_mdrdy_nonzero_last;

    /* Per-ring RX telemetry across the scan rounds. */
    uint32_t rx_ring_raw[4];
    uint32_t rx_ring_reject[4];
    uint32_t rx_hw_base[4];
    uint32_t rx_hw_count[4];
    uint32_t rx_hw_cidx[4];
    uint32_t rx_hw_didx[4];
    uint32_t rx_sw_cidx[4];
    uint32_t rx_snapshot_rounds;
    uint32_t rx_snap_glo;
    uint32_t rx_snap_int_sta;
    uint32_t rx_snap_int_ena;

    uint32_t cleanup_ok;
    uint32_t failed_register;
    uint32_t last_event[4];
    uint32_t reserved[16];
    MTK_WIFI_W3_AP aps[MTK_WIFI_W3_MAX_APS];
} MTK_WIFI_W3_RESULT;

/* ------------------------------------------------------------------------- */
/* W4: Station authentication/association + WPA2-PSK 4-way + TX0/RX data      */
/* ------------------------------------------------------------------------- */
#define MTK_WIFI_W4_UAPI_VERSION    1u
#define MTK_WIFI_IOCTL_RUN_W4       0x00222020u
#define MTK_WIFI_IOCTL_GET_STATUS_W4 0x00222024u
#define MTK_WIFI_W4_SSID_MAX        32u
#define MTK_WIFI_W4_PSK_MAX         64u
#define MTK_WIFI_W4_PROBE_DEFAULT_MS 5000u
#define MTK_WIFI_W4_PROBE_MAX_MS    15000u

enum {
    MTK_WIFI_W4_STAGE_NONE = 0,
    MTK_WIFI_W4_STAGE_W2_BOOT = 1,
    MTK_WIFI_W4_STAGE_SCAN = 2,
    MTK_WIFI_W4_STAGE_TARGET = 3,
    MTK_WIFI_W4_STAGE_STATION = 4,
    MTK_WIFI_W4_STAGE_AUTH = 5,
    MTK_WIFI_W4_STAGE_ASSOC = 6,
    MTK_WIFI_W4_STAGE_HANDSHAKE = 7,
    MTK_WIFI_W4_STAGE_KEY_INSTALL = 8,
    MTK_WIFI_W4_STAGE_DATA_TX = 9,
    MTK_WIFI_W4_STAGE_DATA_RX = 10,
    MTK_WIFI_W4_STAGE_CLEANUP = 11,
    MTK_WIFI_W4_STAGE_DONE = 12
};

/*
 * Input to MTK_WIFI_IOCTL_RUN_W4.  psk is an 8..63 byte WPA2 passphrase or a
 * 64-character hex PMK; an empty psk (or "-" in the CLI) requests an open
 * network.  bssid all-zero selects the strongest matching SSID; channel 0
 * accepts any scanned band.  Secrets are never logged or stored in results.
 */
typedef struct _MTK_WIFI_W4_REQUEST {
    uint32_t version;              /* MTK_WIFI_W4_UAPI_VERSION */
    uint32_t size;                 /* sizeof(MTK_WIFI_W4_REQUEST) */
    uint32_t flags;                /* reserved, must be 0 */
    uint32_t ssid_len;             /* 1..32 */
    uint8_t  ssid[MTK_WIFI_W4_SSID_MAX];
    uint8_t  bssid[6];             /* optional target BSSID, all-zero=any */
    uint8_t  reserved0[2];
    uint32_t channel;              /* 0=any, otherwise exact channel */
    uint32_t psk_len;              /* 0=open, 8..63 passphrase, 64=hex PMK */
    uint8_t  psk[MTK_WIFI_W4_PSK_MAX];
    uint32_t probe_timeout_ms;     /* 0=5000, clamp 1000..15000 */
    uint32_t reserved[8];
} MTK_WIFI_W4_REQUEST;

typedef struct _MTK_WIFI_W4_RESULT {
    uint32_t version;              /* MTK_WIFI_W4_UAPI_VERSION */
    uint32_t size;                 /* sizeof(MTK_WIFI_W4_RESULT) */
    uint32_t success;
    uint32_t error_stage;          /* MTK_WIFI_W4_STAGE_* */
    uint32_t error_detail;

    /* Complete W2/W3 boot + scan substage snapshot (version=2). */
    MTK_WIFI_W3_RESULT w3;

    /* Selected/scanned target AP. */
    uint32_t target_found;
    uint32_t target_ssid_len;
    uint8_t  target_ssid[MTK_WIFI_W4_SSID_MAX];
    uint8_t  target_bssid[6];
    uint8_t  target_reserved[2];
    uint32_t target_bssid_lo;
    uint32_t target_bssid_hi;
    uint32_t target_channel;
    int32_t  target_rssi;
    uint32_t target_band;
    uint32_t target_flags;          /* bit0=privacy, bit1=RSN IE, bit2=IE valid */
    uint32_t target_ie_bytes;
    uint32_t auth_upper;            /* 0=open, 8=WPA2-PSK */
    uint32_t pmk_source;            /* 1=passphrase PBKDF2, 2=hex PMK, 0=open */

    /* Station engine status snapshot (captured before final disconnect). */
    uint32_t station_phase;
    uint32_t station_result;
    int32_t  station_error;
    uint32_t failed_phase;
    uint32_t failed_command;
    uint32_t channel;
    uint32_t aid;
    int32_t  station_rssi;
    uint32_t channel_ack;
    uint32_t channel_grant;
    uint32_t channel_fw_status;
    uint32_t tx_pid;
    uint32_t tx_done;
    uint32_t tx_status;
    uint32_t tx_retries;
    uint32_t tx_rate;
    uint32_t rx_packets;
    uint32_t rx_auth;
    uint32_t rx_addr_mismatch;
    uint32_t rx_mgmt_status;
    uint32_t rx_reject_code;
    uint32_t rx_reject_rxd[4];
    uint32_t tx_total;
    uint32_t tx_data;
    uint32_t rx_data;
    uint32_t rx_rejected;
    uint32_t handshake;
    uint32_t keys_installed;
    uint32_t m1_seen;
    uint32_t m2_tx;
    uint32_t m3_seen;
    uint32_t m3_mic_fail;
    uint32_t m4_built;
    uint32_t m4_tx;
    uint32_t gtk_found;
    uint32_t port_open;
    uint32_t pairwise_key_cmds;
    uint32_t group_key_cmds;
    uint32_t port_open_cmds;
    uint32_t key_cmd_failures;

    /* TX0/RX data-plane probe (DHCPDISCOVER broadcast; any decrypted RX). */
    uint32_t tx0_sent;
    uint32_t tx0_complete;
    uint32_t tx0_fault;
    uint32_t data_probe_ms;
    uint32_t data_probe_tx;
    uint32_t data_probe_rx_base;
    uint32_t data_probe_ok;
    uint32_t dhcp_offer_seen;
    uint32_t data_rx_logged;
    uint32_t first_rx_ethertype;
    uint32_t first_rx_len;

    uint32_t station_cleanup_ok;
    uint32_t cleanup_ok;
    uint32_t failed_register;
    uint32_t last_event[4];
    uint32_t reserved[16];
} MTK_WIFI_W4_RESULT;

/* ------------------------------------------------------------------------- */
/* W5: persistent WPA2 station + NDIS 6.x Ethernet miniport                  */
/* ------------------------------------------------------------------------- */
#define MTK_WIFI_W5_UAPI_VERSION     1u
#define MTK_WIFI_IOCTL_CONNECT_W5    0x00222028u
#define MTK_WIFI_IOCTL_DISCONNECT_W5 0x0022202Cu
#define MTK_WIFI_IOCTL_GET_STATUS_W5 0x00222030u

/*
 * CONNECT_W5 takes MTK_WIFI_W4_REQUEST (same SSID/PSK/BSSID/channel input)
 * and returns MTK_WIFI_W5_RESULT.  Unlike RUN_W4 (one-shot probe + cleanup),
 * a successful CONNECT_W5 keeps the firmware, WFDMA, keys and station in RUN
 * state; the NDIS miniport link is brought up so Windows DHCP can use it.
 * DISCONNECT_W5 tears the link down and cleans up hardware; GET_STATUS_W5
 * returns a live snapshot without touching hardware.
 */
typedef struct _MTK_WIFI_W5_RESULT {
    uint32_t version;              /* MTK_WIFI_W5_UAPI_VERSION */
    uint32_t size;                 /* sizeof(MTK_WIFI_W5_RESULT) */
    uint32_t success;              /* 1 if connected and link up */
    uint32_t error_stage;          /* MTK_WIFI_W4_STAGE_* */
    uint32_t error_detail;

    /* Complete W4 station/data-plane snapshot. */
    MTK_WIFI_W4_RESULT w4;

    /* Persistent runtime state and NDIS forwarding counters. */
    uint32_t active;               /* worker/runtime active */
    uint32_t link_up;              /* NDIS link connected */
    uint32_t ndis_hook_ready;      /* miniport RX/link hooks registered */
    uint32_t worker_ticks;
    uint32_t worker_errors;
    uint32_t tx_queued;
    uint32_t tx_frames;
    uint32_t tx_bytes;
    uint32_t tx_dropped;
    uint32_t tx_errors;
    uint32_t rx_frames;
    uint32_t rx_bytes;
    uint32_t rx_short;
    uint32_t rx_last_len;
    uint32_t rx_last_ethertype;
    uint32_t reserved[8];
} MTK_WIFI_W5_RESULT;
