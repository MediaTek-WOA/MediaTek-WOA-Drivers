/*
 * MediaTek MT6895 / MT6637 Wi-Fi CLI (mtkwifi.exe)
 *
 * Usage:
 *   mtkwifi [run]         Run the W1 power/LDO/CONN/POS3/ADIE/RFSPI probe
 *   mtkwifi status        Print last stored W1 result (no hardware access)
 *   mtkwifi w2|run-w2     Run the W2 firmware/EMI/WFDMA/N9/NVRAM probe
 *   mtkwifi w2status      Print last stored W2 result (no hardware access)
 *   mtkwifi scan|w3 [fem] Run W3 control init + dual-band scan and print APs
 *                        fem: 0=nofem, 1=wlan7207h+wlan7207c (default),
 *                             2=wlan7207h+wlan7205c, 3=qm42195+qm45197
 *   mtkwifi w3status      Print last stored W3 scan result (no hardware access)
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include <stdint.h>
#include <stddef.h>
#include "mtkwifi_uapi.h"

typedef void *HANDLE;
typedef uint32_t DWORD;
typedef int BOOL;
typedef uint16_t WCHAR;

#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)
#define GENERIC_READ         0x80000000u
#define GENERIC_WRITE        0x40000000u
#define OPEN_EXISTING        3u
#define STD_OUTPUT_HANDLE    ((DWORD)-11)

__declspec(dllimport) HANDLE CreateFileW(const WCHAR *, DWORD, DWORD, void *, DWORD, DWORD, HANDLE);
__declspec(dllimport) BOOL DeviceIoControl(HANDLE, DWORD, void *, DWORD, void *, DWORD, DWORD *, void *);
__declspec(dllimport) BOOL CloseHandle(HANDLE);
__declspec(dllimport) HANDLE GetStdHandle(DWORD);
__declspec(dllimport) BOOL WriteFile(HANDLE, const void *, DWORD, DWORD *, void *);
__declspec(dllimport) DWORD GetLastError(void);
__declspec(dllimport) const char *GetCommandLineA(void);
__declspec(dllimport) void ExitProcess(DWORD);

static HANDLE g_Out;

static void put_str(const char *s)
{
    DWORD len = 0;
    while (s[len]) len++;
    DWORD written = 0;
    WriteFile(g_Out, s, len, &written, NULL);
}

static void put_u32(uint32_t v)
{
    char buf[16];
    int i = 0;
    if (v == 0) {
        buf[i++] = '0';
    } else {
        while (v > 0) {
            buf[i++] = (char)('0' + (v % 10u));
            v /= 10u;
        }
    }
    char out[16];
    for (int j = 0; j < i; j++) out[j] = buf[i - 1 - j];
    out[i] = 0;
    put_str(out);
}

static void put_hex32(uint32_t v)
{
    static const char hex[] = "0123456789ABCDEF";
    char out[11];
    out[0] = '0';
    out[1] = 'x';
    for (int i = 0; i < 8; i++) {
        out[2 + i] = hex[(v >> (28 - i * 4)) & 0xFu];
    }
    out[10] = 0;
    put_str(out);
}

static void put_hex8(uint32_t v)
{
    static const char hex[] = "0123456789ABCDEF";
    char out[5];
    out[0] = '0';
    out[1] = 'x';
    out[2] = hex[(v >> 4) & 0xFu];
    out[3] = hex[v & 0xFu];
    out[4] = 0;
    put_str(out);
}

static void put_hex2(uint32_t v)
{
    static const char hex[] = "0123456789ABCDEF";
    char out[3];
    out[0] = hex[(v >> 4) & 0xFu];
    out[1] = hex[v & 0xFu];
    out[2] = 0;
    put_str(out);
}

static void put_i32(int32_t v)
{
    if (v < 0) {
        put_str("-");
        put_u32((uint32_t)(-(v + 1)) + 1u);
    } else {
        put_u32((uint32_t)v);
    }
}

static int str_eq(const char *a, const char *b)
{
    while (*a && *b) {
        if (*a != *b) return 0;
        a++;
        b++;
    }
    return *a == 0 && *b == 0;
}

static int parse_small_u32(const char *s, uint32_t *out)
{
    uint32_t v = 0;
    if (s == NULL || *s == 0) return 0;
    while (*s) {
        if (*s < '0' || *s > '9') return 0;
        v = v * 10u + (uint32_t)(*s - '0');
        if (v > 1024u) return 0;
        s++;
    }
    *out = v;
    return 1;
}

static uint32_t str_len(const char *s)
{
    uint32_t n = 0;
    if (s == NULL) return 0;
    while (s[n]) n++;
    return n;
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int parse_mac(const char *s, uint8_t out[6])
{
    uint32_t i;
    if (s == NULL || str_len(s) != 17u) return 0;
    for (i = 0; i < 6u; ++i) {
        int hi, lo;
        if (i != 5u && s[i * 3u + 2u] != ':') return 0;
        hi = hex_nibble(s[i * 3u]);
        lo = hex_nibble(s[i * 3u + 1u]);
        if (hi < 0 || lo < 0) return 0;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return 1;
}

static int split_args(const char *cmd, char *buf, size_t buf_sz, char *argv[], int max_args)
{
    int argc = 0;
    size_t pos = 0;
    const char *p = cmd;
    while (*p && argc < max_args) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        argv[argc++] = &buf[pos];
        int in_quote = 0;
        while (*p && (in_quote || (*p != ' ' && *p != '\t'))) {
            if (*p == '"') {
                in_quote = !in_quote;
                p++;
                continue;
            }
            if (pos + 1 < buf_sz) buf[pos++] = *p;
            p++;
        }
        if (pos < buf_sz) buf[pos++] = 0;
    }
    return argc;
}

static const char *stage_name(uint32_t stage)
{
    switch (stage) {
    case MTK_WIFI_STAGE_NONE: return "NONE";
    case MTK_WIFI_STAGE_MMAP: return "MMAP";
    case MTK_WIFI_STAGE_PMIF_PROBE: return "PMIF_PROBE";
    case MTK_WIFI_STAGE_PREFLIGHT: return "PREFLIGHT";
    case MTK_WIFI_STAGE_OWNERSHIP: return "OWNERSHIP";
    case MTK_WIFI_STAGE_PROTECTION: return "PROTECTION";
    case MTK_WIFI_STAGE_SPM_ENABLE: return "SPM_ENABLE";
    case MTK_WIFI_STAGE_POWER_ON: return "POWER_ON";
    case MTK_WIFI_STAGE_CLOCK: return "CLOCK";
    case MTK_WIFI_STAGE_IDENTIFY: return "IDENTIFY";
    case MTK_WIFI_STAGE_D_DIE_CFG: return "D_DIE_CFG";
    case MTK_WIFI_STAGE_POS3: return "POS3";
    case MTK_WIFI_STAGE_WT_SLP: return "WT_SLP";
    case MTK_WIFI_STAGE_ADIE_PINMUX: return "ADIE_PINMUX";
    case MTK_WIFI_STAGE_ADIE_SUPPLIES: return "ADIE_SUPPLIES";
    case MTK_WIFI_STAGE_ADIE_RESET: return "ADIE_RESET";
    case MTK_WIFI_STAGE_ADIE_ID: return "ADIE_ID";
    case MTK_WIFI_STAGE_ADIE_EFUSE: return "ADIE_EFUSE";
    case MTK_WIFI_STAGE_ADIE_INIT: return "ADIE_INIT";
    case MTK_WIFI_STAGE_ADIE_RELEASE: return "ADIE_RELEASE";
    case MTK_WIFI_STAGE_POWER_OFF: return "POWER_OFF";
    case MTK_WIFI_STAGE_RESTORE: return "RESTORE";
    case MTK_WIFI_STAGE_DONE: return "DONE";
    default: return "UNKNOWN";
    }
}

static const char *w2_stage_name(uint32_t stage)
{
    switch (stage) {
    case MTK_WIFI_W2_STAGE_NONE: return "NONE";
    case MTK_WIFI_W2_STAGE_PRELOAD: return "PRELOAD";
    case MTK_WIFI_W2_STAGE_MMAP: return "MMAP";
    case MTK_WIFI_W2_STAGE_W1_BRINGUP: return "W1_BRINGUP";
    case MTK_WIFI_W2_STAGE_WFSYS_POWER: return "WFSYS_POWER";
    case MTK_WIFI_W2_STAGE_EMI_STAGE: return "EMI_STAGE";
    case MTK_WIFI_W2_STAGE_ROM_RELEASE: return "ROM_RELEASE";
    case MTK_WIFI_W2_STAGE_OWNERSHIP: return "OWNERSHIP";
    case MTK_WIFI_W2_STAGE_WFDMA_INIT: return "WFDMA_INIT";
    case MTK_WIFI_W2_STAGE_AP2WF: return "AP2WF";
    case MTK_WIFI_W2_STAGE_FW_START: return "FW_START";
    case MTK_WIFI_W2_STAGE_N9_READY: return "N9_READY";
    case MTK_WIFI_W2_STAGE_NIC_CAP: return "NIC_CAP";
    case MTK_WIFI_W2_STAGE_NVRAM: return "NVRAM";
    case MTK_WIFI_W2_STAGE_DMA_STOP: return "DMA_STOP";
    case MTK_WIFI_W2_STAGE_ROM_RESTORE: return "ROM_RESTORE";
    case MTK_WIFI_W2_STAGE_WFSYS_OFF: return "WFSYS_OFF";
    case MTK_WIFI_W2_STAGE_POWER_OFF: return "POWER_OFF";
    case MTK_WIFI_W2_STAGE_DONE: return "DONE";
    default: return "UNKNOWN";
    }
}

static void print_mac_words(uint32_t lo, uint32_t hi)
{
    put_hex8(lo & 0xFFu); put_str(":");
    put_hex8((lo >> 8) & 0xFFu); put_str(":");
    put_hex8((lo >> 16) & 0xFFu); put_str(":");
    put_hex8((lo >> 24) & 0xFFu); put_str(":");
    put_hex8(hi & 0xFFu); put_str(":");
    put_hex8((hi >> 8) & 0xFFu);
}

static void print_ldo_array(const char *name, const uint32_t *v)
{
    put_str("  ");
    put_str(name);
    put_str(": ");
    for (uint32_t i = 0; i < MTK_WIFI_LDO_FIELD_COUNT; i++) {
        if (i) put_str(" ");
        put_hex8(v[i]);
    }
    put_str("\r\n");
}

static void print_result(const MTK_WIFI_W1_RESULT *r)
{
    if (r->version == 0 || r->size != sizeof(MTK_WIFI_W1_RESULT)) {
        put_str("mtkwifi: no W1 result stored yet (run 'mtkwifi run')\r\n");
        return;
    }

    put_str("mtkwifi: W1 ");
    put_str(r->success ? "PASS" : "FAIL");
    put_str(" error_stage=");
    put_u32(r->error_stage);
    put_str(" (");
    put_str(stage_name(r->error_stage));
    put_str(") error_detail=");
    put_hex32(r->error_detail);
    put_str("\r\n");

    put_str("  pmif: status=");
    put_u32(r->pmif_status);
    put_str(" err_stage=");
    put_u32(r->pmif_error_stage);
    put_str(" tx=");
    put_u32(r->pmif_tx_count);
    put_str(" channel_initial=");
    put_u32(r->pmif_channel_initial);
    put_str(" channel_enabled=");
    put_u32(r->pmif_channel_enabled);
    put_str("\r\n       init_done=");
    put_hex32(r->pmif_init_done);
    put_str(" inf_en=");
    put_hex32(r->pmif_inf_en);
    put_str(" arb_en=");
    put_hex32(r->pmif_arb_en);
    put_str(" cmdissue=");
    put_hex32(r->pmif_cmdissue_en);
    put_str("\r\n       swinf3_sta=");
    put_hex32(r->pmif_swinf3_sta);
    put_str(" last_sta=");
    put_hex32(r->pmif_last_sta);
    put_str(" last_cmd=");
    put_hex32(r->pmif_last_cmd);
    put_str(" hwcid4/5=");
    put_hex8(r->pmif_hwcid63);
    put_str("/");
    put_hex8(r->pmif_hwcid68);
    put_str(" ok=");
    put_u32(r->pmif_hwcid_ok);
    put_str("\r\n");

    put_str("  power: initial_conn=");
    put_hex32(r->conn_initial_power);
    put_str(" initial_en=");
    put_hex32(r->conn_initial_enable);
    put_str(" initial_clk=");
    put_hex32(r->conn_initial_clock);
    put_str(" powered=");
    put_hex32(r->conn_powered_status);
    put_str("\r\n         final_conn=");
    put_hex32(r->conn_final_power);
    put_str(" final_en=");
    put_hex32(r->spm_final_enable);
    put_str(" final_clk=");
    put_hex32(r->top_final_clock);
    put_str(" power_ok=");
    put_u32(r->power_restore_ok);
    put_str(" prot_ok=");
    put_u32(r->protection_restored_ok);
    put_str("\r\n");

    put_str("  conn: ip=");
    put_hex32(r->conn_ip);
    put_str(" ip_ok=");
    put_u32(r->conn_ip_ok);
    put_str(" clock_detector=");
    put_hex32(r->clock_detector);
    put_str(" bus_irq=");
    put_hex32(r->bus_timeout_irq);
    put_str("\r\n");

    put_str("  d_die: ok=");
    put_u32(r->d_die_cfg_ok);
    put_str(" efuse=");
    put_hex32(r->d_die_efuse);
    put_str(" pos3=");
    put_u32(r->pos3_ok);
    put_str(" wt_slp=");
    put_u32(r->wt_slp_ok);
    put_str("\r\n");

    put_str("  adie: ok=");
    put_u32(r->adie_ok);
    put_str(" init_ok=");
    put_u32(r->adie_init_ok);
    put_str(" id=");
    put_hex32(r->adie_id);
    put_str(" id_ok=");
    put_u32(r->adie_id_ok);
    put_str(" efuse_valid=");
    put_u32(r->efuse_valid);
    put_str(" efuse_ctrl=");
    put_hex32(r->efuse_ctrl);
    put_str("\r\n        efuse=");
    put_hex32(r->efuse[0]);
    put_str("/");
    put_hex32(r->efuse[1]);
    put_str("/");
    put_hex32(r->efuse[2]);
    put_str("/");
    put_hex32(r->efuse[3]);
    put_str(" gpio20=");
    put_hex32(r->adie_gpio20_before);
    put_str("->");
    put_hex32(r->adie_gpio20_after);
    put_str(" gpio21=");
    put_hex32(r->adie_gpio21_before);
    put_str("->");
    put_hex32(r->adie_gpio21_after);
    put_str(" final=");
    put_hex32(r->adie_gpio21_final);
    put_str("\r\n        top_ck=");
    put_hex32(r->adie_top_ck_before);
    put_str("->");
    put_hex32(r->adie_top_ck_after);
    put_str("\r\n");

    put_str("  ldo: ok=");
    put_u32(r->ldo_ok);
    put_str(" restore_ok=");
    put_u32(r->ldo_restore_ok);
    put_str(" mon=");
    put_hex8(r->ldo_mon[0]);
    put_str("/");
    put_hex8(r->ldo_mon[1]);
    put_str("/");
    put_hex8(r->ldo_mon[2]);
    put_str("/");
    put_hex8(r->ldo_mon[3]);
    put_str("\r\n");
    print_ldo_array("saved", r->ldo_saved);
    print_ldo_array("final", r->ldo_final);

    put_str("  cleanup: ok=");
    put_u32(r->cleanup_ok);
    put_str(" log=C:\\mtkwifi.log\r\n");
}

static void print_w2_result(const MTK_WIFI_W2_RESULT *r)
{
    if (r->version == 0 || r->size != sizeof(MTK_WIFI_W2_RESULT)) {
        put_str("mtkwifi: no W2 result stored yet (run 'mtkwifi w2')\r\n");
        return;
    }

    put_str("mtkwifi: W2 ");
    put_str(r->success ? "PASS" : "FAIL");
    put_str(" error_stage=");
    put_u32(r->error_stage);
    put_str(" (");
    put_str(w2_stage_name(r->error_stage));
    put_str(") error_detail=");
    put_hex32(r->error_detail);
    put_str("\r\n");

    put_str("  w1: conn_ip=");
    put_hex32(r->w1.conn_ip);
    put_str(" adie_id=");
    put_hex32(r->w1.adie_id);
    put_str(" efuse_valid=");
    put_u32(r->w1.efuse_valid);
    put_str(" pos3=");
    put_u32(r->w1.pos3_ok);
    put_str(" ldo_ok=");
    put_u32(r->w1.ldo_ok);
    put_str(" ldo_restore=");
    put_u32(r->w1.ldo_restore_ok);
    put_str(" w1_stage=");
    put_u32(r->w1.error_stage);
    put_str("\r\n");

    put_str("  preload: source=");
    put_u32(r->nv_source);
    put_str(" wifi_size=");
    put_u32(r->wifi_size);
    put_str(" tags=");
    put_u32(r->wifi_tags);
    put_str(" enabled=");
    put_u32(r->wifi_enabled);
    put_str(" mac=");
    print_mac_words(r->wifi_mac_lo, r->wifi_mac_hi);
    put_str(" country=");
    put_u32(r->wifi_country & 0xFFu); put_str(",");
    put_u32((r->wifi_country >> 8) & 0xFFu);
    put_str("\r\n           rom_size=");
    put_u32(r->rom_file_size);
    put_str(" ram_size=");
    put_u32(r->ram_file_size);
    put_str(" regions=");
    put_u32(r->ram_region_count);
    put_str(" emi=");
    put_u32(r->ram_emi_regions);
    put_str(" dyn=");
    put_u32(r->ram_dyn_regions);
    put_str("\r\n");

    put_str("  emi: segments=");
    put_u32(r->emi_segments);
    put_str(" bytes=");
    put_u32(r->emi_bytes);
    put_str(" verify=");
    put_u32(r->emi_verify_ok);
    put_str(" first=");
    put_hex32(r->emi_first_word);
    put_str(" date=");
    put_hex32(r->emi_date_word);
    put_str(" last=");
    put_hex32(r->emi_last_word);
    put_str(" coredump0=");
    put_u32(r->emi_coredump_zeroed);
    put_str("\r\n");

    put_str("  wfsys: ip=");
    put_hex32(r->wfsys_ip);
    put_str(" ip_ok=");
    put_u32(r->wfsys_ip_ok);
    put_str(" powered=");
    put_u32(r->wfsys_powered);
    put_str(" rom_mailbox=");
    put_hex32(r->rom_mailbox);
    put_str(" rom_ready=");
    put_u32(r->rom_ready);
    put_str(" polls=");
    put_u32(r->rom_polls);
    put_str(" rom_index=");
    put_hex32(r->rom_index);
    put_str("\r\n");

    put_str("  ap2wf: original=");
    put_hex32(r->ap2wf_original);
    put_str(" final=");
    put_hex32(r->ap2wf_final);
    put_str(" regions=");
    put_u32(r->ap2wf_regions);
    put_str(" bytes=");
    put_u32(r->ap2wf_bytes);
    put_str(" mismatch=");
    put_u32(r->ap2wf_verify_mismatch);
    put_str(" restore=");
    put_u32(r->ap2wf_restore_ok);
    put_str("\r\n");

    put_str("  wfdma: base=");
    put_hex32(r->dma_base);
    put_str(" size=");
    put_hex32(r->dma_size);
    put_str(" GLO=");
    put_hex32(r->wfdma_glo);
    put_str(" INT=");
    put_hex32(r->wfdma_int_sta);
    put_str("/");
    put_hex32(r->wfdma_int_ena);
    put_str(" cleanup=");
    put_u32(r->dma_cleanup_ok);
    put_str("\r\n         TX15=");
    put_hex32(r->tx15_base); put_str("/");
    put_u32(r->tx15_count); put_str("/");
    put_u32(r->tx15_cidx); put_str("/");
    put_u32(r->tx15_didx);
    put_str(" TX0=");
    put_hex32(r->tx0_base); put_str("/");
    put_u32(r->tx0_count); put_str("/");
    put_u32(r->tx0_cidx); put_str("/");
    put_u32(r->tx0_didx);
    put_str("\r\n         RX0=");
    put_hex32(r->rx0_base); put_str("/");
    put_u32(r->rx0_count); put_str("/");
    put_u32(r->rx0_cidx); put_str("/");
    put_u32(r->rx0_didx);
    put_str(" RX1=");
    put_hex32(r->rx1_base); put_str("/");
    put_u32(r->rx1_count); put_str("/");
    put_u32(r->rx1_cidx); put_str("/");
    put_u32(r->rx1_didx);
    put_str("\r\n         RX2=");
    put_hex32(r->rx2_base); put_str("/");
    put_u32(r->rx2_count); put_str("/");
    put_u32(r->rx2_cidx); put_str("/");
    put_u32(r->rx2_didx);
    put_str(" RX3=");
    put_hex32(r->rx3_base); put_str("/");
    put_u32(r->rx3_count); put_str("/");
    put_u32(r->rx3_cidx); put_str("/");
    put_u32(r->rx3_didx);
    put_str("\r\n");

    put_str("  owner: lpctl_initial=");
    put_hex32(r->lpctl_initial);
    put_str(" driver_owned=");
    put_u32(r->lpctl_driver_owned);
    put_str(" restored=");
    put_u32(r->lpctl_restored_ok);
    put_str("\r\n");

    put_str("  fw_start: tx=");
    put_u32(r->fw_start_tx_ok);
    put_str(" result=");
    put_u32(r->fw_start_result_seen);
    put_str(" status=");
    put_u32(r->fw_start_status);
    put_str(" cid=");
    put_hex8(r->fw_start_cid);
    put_str(" seq=");
    put_u32(r->fw_start_seq);
    put_str("\r\n  n9: ready=");
    put_u32(r->n9_ready);
    put_str(" value=");
    put_hex32(r->n9_ready_value);
    put_str(" polls=");
    put_u32(r->n9_polls);
    put_str("\r\n");

    put_str("  nic_cap: tx=");
    put_u32(r->nic_cap_tx_ok);
    put_str(" seen=");
    put_u32(r->nic_cap_seen);
    put_str(" v2=");
    put_u32(r->nic_cap_v2);
    put_str(" fallback=");
    put_u32(r->nic_cap_fallback);
    put_str(" parse=");
    put_u32(r->nic_cap_parse_ok);
    put_str(" eid=");
    put_hex8(r->nic_cap_eid);
    put_str(" seq=");
    put_u32(r->nic_cap_seq);
    put_str(" tags=");
    put_u32(r->nic_cap_tags);
    put_str(" sku=");
    put_u32(r->nic_cap_single_sku);
    put_str("\r\n           mac=");
    print_mac_words(r->nic_cap_mac_lo, r->nic_cap_mac_hi);
    put_str(" fw=");
    put_hex32(r->nic_cap_fw_ver);
    put_str(" hw=");
    put_hex32(r->nic_cap_hw_ver);
    put_str(" adie=");
    put_hex32(r->nic_cap_adie_id);
    put_str(" p0=");
    put_hex32(r->nic_cap_payload0);
    put_str(" p1=");
    put_hex32(r->nic_cap_payload1);
    put_str("\r\n");

    put_str("  nvram: fragments=");
    put_u32(r->nvram_fragments);
    put_str("/");
    put_u32(r->nvram_expected);
    put_str(" bytes=");
    put_u32(r->nvram_bytes_sent);
    put_str(" last=");
    put_u32(r->nvram_last_used);
    put_str(" ok=");
    put_u32(r->nvram_ok);
    put_str(" failed_idx=");
    put_u32(r->nvram_failed_index);
    put_str("\r\n");

    put_str("  cleanup: ok=");
    put_u32(r->cleanup_ok);
    put_str(" wfsys_off=");
    put_u32(r->wfsys_power_restored);
    put_str(" reset=");
    put_u32(r->wfsys_reset_restored);
    put_str(" config=");
    put_u32(r->rom_config_restored_ok);
    put_str(" w1_cleanup=");
    put_u32(r->w1.cleanup_ok);
    put_str(" failed_reg=");
    put_hex32(r->failed_register);
    put_str(" log=C:\\mtkwifi.log\r\n");
}

static const char *w3_stage_name(uint32_t stage)
{
    switch (stage) {
    case MTK_WIFI_W3_STAGE_NONE: return "NONE";
    case MTK_WIFI_W3_STAGE_W2_BOOT: return "W2_BOOT";
    case MTK_WIFI_W3_STAGE_PHY_INIT: return "PHY_INIT";
    case MTK_WIFI_W3_STAGE_CTRL_INIT: return "CTRL_INIT";
    case MTK_WIFI_W3_STAGE_SCAN_BUILD: return "SCAN_BUILD";
    case MTK_WIFI_W3_STAGE_SCAN_SUBMIT: return "SCAN_SUBMIT";
    case MTK_WIFI_W3_STAGE_SCAN_WAIT: return "SCAN_WAIT";
    case MTK_WIFI_W3_STAGE_CLEANUP: return "CLEANUP";
    case MTK_WIFI_W3_STAGE_DONE: return "DONE";
    default: return "UNKNOWN";
    }
}

static void print_bssid(uint32_t lo, uint32_t hi)
{
    put_hex2(lo & 0xFFu); put_str(":");
    put_hex2((lo >> 8) & 0xFFu); put_str(":");
    put_hex2((lo >> 16) & 0xFFu); put_str(":");
    put_hex2((lo >> 24) & 0xFFu); put_str(":");
    put_hex2(hi & 0xFFu); put_str(":");
    put_hex2((hi >> 8) & 0xFFu);
}

static void print_w3_result(const MTK_WIFI_W3_RESULT *r)
{
    uint32_t order[MTK_WIFI_W3_MAX_APS];
    uint32_t i, j;

    if (r->version == 0 || r->size != sizeof(MTK_WIFI_W3_RESULT)) {
        put_str("mtkwifi: no W3 scan result stored yet (run 'mtkwifi scan')\r\n");
        return;
    }
    put_str("mtkwifi: W3 ");
    put_str(r->success ? "PASS" : "FAIL");
    put_str(" error_stage=");
    put_u32(r->error_stage);
    put_str(" (");
    put_str(w3_stage_name(r->error_stage));
    put_str(") error_detail=");
    put_hex32(r->error_detail);
    put_str("\r\n");

    put_str("  wifi: mac=");
    print_mac_words(r->w2.wifi_mac_lo, r->w2.wifi_mac_hi);
    put_str(" country=");
    put_u32(r->w2.wifi_country & 0xFFu);
    put_str(",");
    put_u32((r->w2.wifi_country >> 8) & 0xFFu);
    put_str(" tags=");
    put_u32(r->w2.wifi_tags);
    put_str(" emi=");
    put_u32(r->w2.emi_segments);
    put_str("/");
    put_u32(r->w2.emi_bytes);
    put_str(" wfsys_ip=");
    put_hex32(r->w2.wfsys_ip);
    put_str(" n9=");
    put_u32(r->w2.n9_ready);
    put_str("\r\n        nic_cap=");
    put_u32(r->w2.nic_cap_seen);
    put_str(" v2=");
    put_u32(r->w2.nic_cap_v2);
    put_str(" tags=");
    put_u32(r->w2.nic_cap_tags);
    put_str(" sku=");
    put_u32(r->w2.nic_cap_single_sku);
    put_str(" nvram=");
    put_u32(r->w2.nvram_fragments);
    put_str("/");
    put_u32(r->w2.nvram_expected);
    put_str(" wfdma_cleanup=");
    put_u32(r->w2.dma_cleanup_ok);
    put_str("\r\n");

    put_str("  phy: config=");
    put_u32(r->phy_config_ok);
    put_str(" cal=");
    put_u32(r->phy_cal_ok);
    put_str(" nvram_bytes=");
    put_u32(r->phy_nvram_bytes);
    put_str(" payload=");
    put_u32(r->phy_config_bytes);
    put_str("/");
    put_u32(r->phy_cal_bytes);
    put_str(" event=");
    put_hex8(r->phy_event);
    put_str(" status=");
    put_u32(r->phy_status);
    put_str(" polls=");
    put_u32(r->phy_polls);
    put_str("\r\n");

    put_str("  ctrl: ok=");
    put_u32(r->control_ok);
    put_str(" domain_mode=");
    put_str(r->use_v2_domain ? "v2" : "legacy");
    put_str(" power=");
    put_u32(r->cmd_power_ok);
    put_str(" basic=");
    put_u32(r->basic_config_ok);
    put_str(" domain=");
    put_u32(r->domain_ok);
    put_str(" country_power=");
    put_u32(r->country_power_ok);
    put_str(" nvram=");
    put_u32(r->nvram_ok);
    put_str(" rxfilter=");
    put_u32(r->rx_filter_ok);
    put_str(" bssinfo=");
    put_u32(r->bss_info_ok);
    put_str(" bssact=");
    put_u32(r->bss_activate_ok);
    put_str(" ps=");
    put_u32(r->ps_profile_ok);
    put_str(" next_seq=");
    put_u32(r->command_seq);
    put_str("\r\n");

    put_str("  scan: rounds=");
    put_u32(r->scan_rounds_done);
    put_str("/");
    put_u32(r->scan_rounds_requested);
    put_str(" done_events=");
    put_u32(r->scan_done_events);
    put_str(" last_seq=");
    put_u32(r->scan_seq_last);
    put_str(" channels=");
    put_u32(r->scan_channels_last);
    put_str(" polls=");
    put_u32(r->scan_polls_last);
    put_str(" aps=");
    put_u32(r->ap_count);
    put_str(" (2.4G=");
    put_u32(r->band_unique_2g);
    put_str(" 5G=");
    put_u32(r->band_unique_5g);
    put_str(") frames=");
    put_u32(r->frames_seen);
    put_str(" rejected=");
    put_u32(r->frames_rejected);
    put_str("\r\n");

    put_str("  scan done: event_seq=");
    put_u32(r->scan_event_seq_last);
    put_str(" state=");
    put_u32(r->scan_done_state_last);
    put_str(" version=");
    put_u32(r->scan_done_version_last);
    put_str(" sparse=");
    put_u32(r->scan_sparse_ch_last);
    put_str("\r\n        stats valid=");
    put_u32(r->scan_stats_valid);
    put_str(" rounds=");
    put_u32(r->scan_stats_rounds);
    put_str(" bp=");
    put_u32(r->scan_bp_total_last);
    put_str(" mdrdy=");
    put_u32(r->scan_mdrdy_total_last);
    put_str(" dur_bcn=");
    put_u32(r->scan_dur_bcn_last);
    put_str(" bcn2g=");
    put_u32(r->scan_bcn_2g4_last);
    put_str(" bcn5g=");
    put_u32(r->scan_bcn_5g_last);
    put_str(" time_ms=");
    put_u32(r->scan_time_ms_last);
    put_str(" bp_ch=");
    put_u32(r->scan_chan_bp_nonzero_last);
    put_str(" mdrdy_ch=");
    put_u32(r->scan_chan_mdrdy_nonzero_last);
    put_str("\r\n");

    put_str("  rx: snap_rounds=");
    put_u32(r->rx_snapshot_rounds);
    put_str(" glo=");
    put_hex32(r->rx_snap_glo);
    put_str(" int_sta=");
    put_hex32(r->rx_snap_int_sta);
    put_str(" int_ena=");
    put_hex32(r->rx_snap_int_ena);
    put_str("\r\n");
    for (i = 0; i < 4u; ++i) {
        put_str("      rx");
        put_u32(i);
        put_str(": base=");
        put_hex32(r->rx_hw_base[i]);
        put_str(" cnt=");
        put_u32(r->rx_hw_count[i]);
        put_str(" cidx=");
        put_u32(r->rx_hw_cidx[i]);
        put_str(" didx=");
        put_u32(r->rx_hw_didx[i]);
        put_str(" sw=");
        put_u32(r->rx_sw_cidx[i]);
        put_str(" raw=");
        put_u32(r->rx_ring_raw[i]);
        put_str(" rej=");
        put_u32(r->rx_ring_reject[i]);
        put_str("\r\n");
    }

    put_str("  diag: wfdma_glo=");
    put_hex32(r->w2.wfdma_glo);
    put_str(" dmashdl=");
    put_u32(r->dmashdl_ok);
    put_str(" opt=");
    put_hex32(r->dmashdl_opt);
    put_str(" page=");
    put_hex32(r->dmashdl_page);
    put_str(" refill=");
    put_hex32(r->dmashdl_refill);
    put_str(" g0=");
    put_hex32(r->dmashdl_g0);
    put_str(" g15=");
    put_hex32(r->dmashdl_g15);
    put_str("\r\n        cmd_results=");
    put_u32(r->cmd_results_seen);
    put_str("/");
    put_u32(r->cmd_results_failed);
    put_str(" last_cmd=");
    put_hex8(r->last_cmd_result_cid);
    put_str("/");
    put_u32(r->last_cmd_result_status);
    put_str(" seq=");
    put_u32(r->last_cmd_result_seq);
    put_str("\r\n");

    /* Sort APs by RSSI descending for the display only. */
    for (i = 0; i < r->ap_count && i < MTK_WIFI_W3_MAX_APS; ++i) order[i] = i;
    for (i = 0; i < r->ap_count && i < MTK_WIFI_W3_MAX_APS; ++i) {
        for (j = i + 1u; j < r->ap_count && j < MTK_WIFI_W3_MAX_APS; ++j) {
            if (r->aps[order[j]].rssi > r->aps[order[i]].rssi) {
                uint32_t t = order[i];
                order[i] = order[j];
                order[j] = t;
            }
        }
    }
    put_str("  AP list (");
    put_u32(r->ap_count);
    put_str("):\r\n");
    put_str("   #  BSSID              CH  BAND  RSSI  SSID\r\n");
    for (i = 0; i < r->ap_count && i < MTK_WIFI_W3_MAX_APS; ++i) {
        const MTK_WIFI_W3_AP *a = &r->aps[order[i]];
        char ssid[33];
        uint32_t len = a->ssid_len;
        uint32_t k;
        if (len > 32u) len = 32u;
        for (k = 0; k < len; ++k) {
            uint8_t ch = a->ssid[k];
            if (ch < 32u || ch == 127u) ch = (uint8_t)'?';
            ssid[k] = (char)ch;
        }
        ssid[len] = 0;
        put_str("  ");
        put_u32(i + 1u);
        put_str("  ");
        print_bssid(a->bssid_lo, a->bssid_hi);
        put_str("  ");
        put_u32(a->channel);
        put_str("   ");
        put_str((a->band == 1u) ? "2.4G" : "5G  ");
        put_str("  ");
        put_i32(a->rssi);
        put_str("  ");
        if (len == 0u) put_str("(hidden)");
        else put_str(ssid);
        put_str("\r\n");
    }

    put_str("  cleanup: ok=");
    put_u32(r->cleanup_ok);
    put_str(" wfsys_off=");
    put_u32(r->w2.wfsys_power_restored);
    put_str(" reset=");
    put_u32(r->w2.wfsys_reset_restored);
    put_str(" config=");
    put_u32(r->w2.rom_config_restored_ok);
    put_str(" w1_cleanup=");
    put_u32(r->w2.w1.cleanup_ok);
    put_str(" failed_reg=");
    put_hex32(r->failed_register);
    put_str(" log=C:\\mtkwifi.log\r\n");
}

static const char *w4_stage_name(uint32_t stage)
{
    switch (stage) {
    case MTK_WIFI_W4_STAGE_NONE: return "NONE";
    case MTK_WIFI_W4_STAGE_W2_BOOT: return "W2_BOOT";
    case MTK_WIFI_W4_STAGE_SCAN: return "SCAN";
    case MTK_WIFI_W4_STAGE_TARGET: return "TARGET";
    case MTK_WIFI_W4_STAGE_STATION: return "STATION";
    case MTK_WIFI_W4_STAGE_AUTH: return "AUTH";
    case MTK_WIFI_W4_STAGE_ASSOC: return "ASSOC";
    case MTK_WIFI_W4_STAGE_HANDSHAKE: return "HANDSHAKE";
    case MTK_WIFI_W4_STAGE_KEY_INSTALL: return "KEY_INSTALL";
    case MTK_WIFI_W4_STAGE_DATA_TX: return "DATA_TX";
    case MTK_WIFI_W4_STAGE_DATA_RX: return "DATA_RX";
    case MTK_WIFI_W4_STAGE_CLEANUP: return "CLEANUP";
    case MTK_WIFI_W4_STAGE_DONE: return "DONE";
    default: return "UNKNOWN";
    }
}

static const char *wf4_phase_name_cli(uint32_t phase)
{
    switch (phase) {
    case 0: return "DOWN";
    case 1: return "CONFIG";
    case 2: return "CHANNEL";
    case 3: return "AUTH";
    case 4: return "ASSOC";
    case 5: return "KEYS";
    case 6: return "INSTALL";
    case 7: return "RUN";
    case 8: return "FAILED";
    case 9: return "DISCONNECTING";
    default: return "UNKNOWN";
    }
}

static void print_w4_result(const MTK_WIFI_W4_RESULT *r)
{
    char ssid[33];
    uint32_t len, k;

    if (r->version == 0 || r->size != sizeof(MTK_WIFI_W4_RESULT)) {
        put_str("mtkwifi: no W4 result stored yet (run 'mtkwifi w4 ...')\r\n");
        return;
    }
    put_str("mtkwifi: W4 ");
    put_str(r->success ? "PASS" : "FAIL");
    put_str(" error_stage=");
    put_u32(r->error_stage);
    put_str(" (");
    put_str(w4_stage_name(r->error_stage));
    put_str(") error_detail=");
    put_hex32(r->error_detail);
    put_str("\r\n");

    put_str("  wifi: mac=");
    print_mac_words(r->w3.w2.wifi_mac_lo, r->w3.w2.wifi_mac_hi);
    put_str(" country=");
    put_u32(r->w3.w2.wifi_country & 0xFFu);
    put_str(",");
    put_u32((r->w3.w2.wifi_country >> 8) & 0xFFu);
    put_str(" scan_rounds=");
    put_u32(r->w3.scan_rounds_done);
    put_str("/");
    put_u32(r->w3.scan_rounds_requested);
    put_str(" aps=");
    put_u32(r->w3.ap_count);
    put_str(" frames=");
    put_u32(r->w3.frames_seen);
    put_str(" domain_mode=");
    put_str(r->w3.use_v2_domain ? "v2" : "legacy");
    put_str("\r\n");

    put_str("  target: found=");
    put_u32(r->target_found);
    put_str(" ssid_len=");
    put_u32(r->target_ssid_len);
    put_str(" ssid=");
    len = r->target_ssid_len;
    if (len > 32u) len = 32u;
    for (k = 0; k < len; ++k) {
        uint8_t ch = r->target_ssid[k];
        ssid[k] = (ch >= 32u && ch < 127u) ? (char)ch : '?';
    }
    ssid[len] = 0;
    if (len == 0u) put_str("(hidden)");
    else put_str(ssid);
    put_str("\r\n          bssid=");
    print_bssid(r->target_bssid_lo, r->target_bssid_hi);
    put_str(" ch=");
    put_u32(r->target_channel);
    put_str(" band=");
    put_u32(r->target_band);
    put_str(" rssi=");
    put_i32(r->target_rssi);
    put_str(" flags=");
    put_hex32(r->target_flags);
    put_str(" ie_bytes=");
    put_u32(r->target_ie_bytes);
    put_str(" auth_upper=");
    put_u32(r->auth_upper);
    put_str(" pmk_source=");
    put_u32(r->pmk_source);
    put_str("\r\n");

    put_str("  station: phase=");
    put_u32(r->station_phase);
    put_str(" (");
    put_str(wf4_phase_name_cli(r->station_phase));
    put_str(") result=");
    put_u32(r->station_result);
    put_str(" error=");
    put_i32(r->station_error);
    put_str(" failed_phase=");
    put_u32(r->failed_phase);
    put_str(" failed_cmd=");
    put_u32(r->failed_command);
    put_str("\r\n           ch=");
    put_u32(r->channel);
    put_str(" aid=");
    put_u32(r->aid);
    put_str(" rssi=");
    put_i32(r->station_rssi);
    put_str(" ch_ack=");
    put_u32(r->channel_ack);
    put_str(" grant=");
    put_u32(r->channel_grant);
    put_str(" grant_fw=");
    put_u32(r->channel_fw_status);
    put_str("\r\n           tx_done=");
    put_u32(r->tx_done);
    put_str(" tx_status=");
    put_u32(r->tx_status);
    put_str(" retries=");
    put_u32(r->tx_retries);
    put_str(" rate=");
    put_u32(r->tx_rate);
    put_str(" pid=");
    put_u32(r->tx_pid);
    put_str(" rx_packets=");
    put_u32(r->rx_packets);
    put_str(" rx_auth=");
    put_u32(r->rx_auth);
    put_str(" addr_mismatch=");
    put_u32(r->rx_addr_mismatch);
    put_str(" reject_code=");
    put_u32(r->rx_reject_code);
    put_str("\r\n");

    put_str("  security: handshake=");
    put_u32(r->handshake);
    put_str(" keys_installed=");
    put_u32(r->keys_installed);
    put_str(" m1=");
    put_u32(r->m1_seen);
    put_str(" m2=");
    put_u32(r->m2_tx);
    put_str(" m3=");
    put_u32(r->m3_seen);
    put_str(" m4_built=");
    put_u32(r->m4_built);
    put_str(" m4_tx=");
    put_u32(r->m4_tx);
    put_str(" mic_fail=");
    put_u32(r->m3_mic_fail);
    put_str(" gtk=");
    put_u32(r->gtk_found);
    put_str(" port_open=");
    put_u32(r->port_open);
    put_str("\r\n            key_cmds: pair=");
    put_u32(r->pairwise_key_cmds);
    put_str(" group=");
    put_u32(r->group_key_cmds);
    put_str(" port=");
    put_u32(r->port_open_cmds);
    put_str(" failures=");
    put_u32(r->key_cmd_failures);
    put_str("\r\n");

    put_str("  data: tx_total=");
    put_u32(r->tx_total);
    put_str(" tx_data=");
    put_u32(r->tx_data);
    put_str(" rx_data=");
    put_u32(r->rx_data);
    put_str(" rx_rejected=");
    put_u32(r->rx_rejected);
    put_str(" tx0_sent=");
    put_u32(r->tx0_sent);
    put_str(" tx0_complete=");
    put_u32(r->tx0_complete);
    put_str(" tx0_fault=");
    put_u32(r->tx0_fault);
    put_str("\r\n        probe: ms=");
    put_u32(r->data_probe_ms);
    put_str(" tx=");
    put_u32(r->data_probe_tx);
    put_str(" rx_base=");
    put_u32(r->data_probe_rx_base);
    put_str(" ok=");
    put_u32(r->data_probe_ok);
    put_str(" dhcp_offer=");
    put_u32(r->dhcp_offer_seen);
    put_str(" first_rx_et=");
    put_hex32(r->first_rx_ethertype);
    put_str(" first_rx_len=");
    put_u32(r->first_rx_len);
    put_str("\r\n");

    put_str("  cleanup: ok=");
    put_u32(r->cleanup_ok);
    put_str(" station_cleanup=");
    put_u32(r->station_cleanup_ok);
    put_str(" wfdma=");
    put_u32(r->w3.w2.dma_cleanup_ok);
    put_str(" wfsys_off=");
    put_u32(r->w3.w2.wfsys_power_restored);
    put_str(" reset=");
    put_u32(r->w3.w2.wfsys_reset_restored);
    put_str(" config=");
    put_u32(r->w3.w2.rom_config_restored_ok);
    put_str(" w1_cleanup=");
    put_u32(r->w3.w2.w1.cleanup_ok);
    put_str(" failed_reg=");
    put_hex32(r->failed_register);
    put_str(" log=C:\\mtkwifi.log\r\n");
}

static void print_w5_result(const MTK_WIFI_W5_RESULT *r)
{
    if (r->version == 0 || r->size != sizeof(MTK_WIFI_W5_RESULT)) {
        put_str("mtkwifi: no W5 result stored yet (run 'mtkwifi w5 ...')\r\n");
        return;
    }
    put_str("mtkwifi: W5 ");
    put_str(r->success ? "PASS" : "FAIL");
    put_str(" stage=");
    put_u32(r->error_stage);
    put_str(" detail=");
    put_hex32(r->error_detail);
    put_str(" active=");
    put_u32(r->active);
    put_str(" link_up=");
    put_u32(r->link_up);
    put_str(" hook=");
    put_u32(r->ndis_hook_ready);
    put_str("\r\n");
    put_str("  runtime: worker_ticks=");
    put_u32(r->worker_ticks);
    put_str(" worker_errors=");
    put_u32(r->worker_errors);
    put_str(" tx_queued=");
    put_u32(r->tx_queued);
    put_str(" tx_frames=");
    put_u32(r->tx_frames);
    put_str(" tx_bytes=");
    put_u32(r->tx_bytes);
    put_str(" tx_dropped=");
    put_u32(r->tx_dropped);
    put_str(" tx_errors=");
    put_u32(r->tx_errors);
    put_str("\r\n           rx_frames=");
    put_u32(r->rx_frames);
    put_str(" rx_bytes=");
    put_u32(r->rx_bytes);
    put_str(" rx_short=");
    put_u32(r->rx_short);
    put_str(" rx_last_len=");
    put_u32(r->rx_last_len);
    put_str(" rx_last_et=");
    put_hex32(r->rx_last_ethertype);
    put_str("\r\n");
    print_w4_result(&r->w4);
}

void mainCRTStartup(void)

{
    g_Out = GetStdHandle(STD_OUTPUT_HANDLE);

    char argbuf[512];
    char *argv[8];
    int argc = split_args(GetCommandLineA(), argbuf, sizeof(argbuf), argv, 8);

    if (argc > 1 && (str_eq(argv[1], "help") || str_eq(argv[1], "-h") ||
                     str_eq(argv[1], "--help") || str_eq(argv[1], "/?"))) {
        put_str("Usage: mtkwifi [run|status|w2|w2status|w3|w3status|w4|w4status|w5|w5status|w5disconnect]\r\n");
        put_str("  run (default): execute W1 power/LDO/CONN/POS3/ADIE/RFSPI probe\r\n");
        put_str("  status: return last stored W1 result without hardware access\r\n");
        put_str("  w2|run-w2: execute W2 firmware/EMI/WFDMA/N9/NVRAM probe\r\n");
        put_str("  w2status: return last stored W2 result without hardware access\r\n");
        put_str("  scan|w3|run-w3 [fem]: W3 control init + dual-band AP scan\r\n");
        put_str("    fem: 0=nofem, 1=wlan7207h+wlan7207c(default), 2=...7205c, 3=qm42195+qm45197\r\n");
        put_str("    diag: 4=pinmux-only+zero-fem, 5=no-pinmux+id-only, 6=no-pinmux+full, 7=pinmux+id-only\r\n");
        put_str("  w3status|scanstatus: return last stored W3 scan result (no HW)\r\n");
        put_str("  w4|connect <ssid> <psk|-> [bssid] [channel]: W4 scan+station+WPA2-PSK+TX0/RX\r\n");
        put_str("    psk: 8..63 passphrase or 64 hex PMK; '-' = open; bssid optional xx:xx:xx:xx:xx:xx\r\n");
        put_str("  w4status: return last stored W4 connection/data-plane result (no HW)\r\n");
        put_str("  w5|w5connect|run-w5 <ssid> <psk|-> [bssid] [channel]: W5 persistent connect + NDIS link\r\n");
        put_str("  w5status|status-w5: return live W5/NDIS runtime status (no HW)\r\n");
        put_str("  w5disconnect|disconnect: tear down W5 link and clean up hardware\r\n");
        ExitProcess(0);
    }

    int mode = 0; /* 0=W1 run, 1=W1 status, 2=W2 run, 3=W2 status, 4=W3 scan, 5=W3 status, 6=W4 run, 7=W4 status */
    uint32_t fem_profile = MTK_WIFI_W3_FEM_DEFAULT;
    int fem_profile_set = 0;
    MTK_WIFI_W4_REQUEST w4req;
    uint32_t w4_channel = 0;
    uint8_t w4_bssid[6] = {0,0,0,0,0,0};
    if (argc > 1) {
        if (str_eq(argv[1], "status")) mode = 1;
        else if (str_eq(argv[1], "w2") || str_eq(argv[1], "run-w2")) mode = 2;
        else if (str_eq(argv[1], "w2status") || str_eq(argv[1], "status-w2")) mode = 3;
        else if (str_eq(argv[1], "scan") || str_eq(argv[1], "w3") ||
                 str_eq(argv[1], "run-w3")) mode = 4;
        else if (str_eq(argv[1], "w3status") || str_eq(argv[1], "scanstatus") ||
                 str_eq(argv[1], "status-w3")) mode = 5;
        else if (str_eq(argv[1], "w4") || str_eq(argv[1], "connect") ||
                 str_eq(argv[1], "run-w4")) mode = 6;
        else if (str_eq(argv[1], "w4status") || str_eq(argv[1], "status-w4")) mode = 7;
        else if (str_eq(argv[1], "w5") || str_eq(argv[1], "w5connect") ||
                 str_eq(argv[1], "run-w5")) mode = 8;
        else if (str_eq(argv[1], "w5status") || str_eq(argv[1], "status-w5")) mode = 9;
        else if (str_eq(argv[1], "w5disconnect") || str_eq(argv[1], "disconnect")) mode = 10;
        else if (!str_eq(argv[1], "run")) {
            put_str("Usage: mtkwifi [run|status|w2|w2status|w3|w3status|w4|w4status|w5|w5status|w5disconnect]\r\n");
            ExitProcess(3);
        }
    }
    if (mode == 4 && argc > 2) {
        if (!parse_small_u32(argv[2], &fem_profile) ||
            fem_profile > MTK_WIFI_W3_FEM_MAX_PROFILE) {
            put_str("mtkwifi: invalid FEM profile (expected 0..7)\r\n");
            ExitProcess(3);
        }
        fem_profile_set = 1;
    }

    if (mode == 6 || mode == 8) {
        uint32_t slen, plen;
        int o;
        if (argc < 4) {
            put_str(mode == 8 ? "Usage: mtkwifi w5 <ssid> <psk|-> [bssid] [channel]\r\n"
                              : "Usage: mtkwifi w4 <ssid> <psk|-> [bssid] [channel]\r\n");
            ExitProcess(3);
        }
        slen = str_len(argv[2]);
        plen = str_len(argv[3]);
        if (slen == 0u || slen > MTK_WIFI_W4_SSID_MAX) {
            put_str("mtkwifi: invalid SSID length (expected 1..32 bytes)\r\n");
            ExitProcess(3);
        }
        if (str_eq(argv[3], "-")) plen = 0u;
        if (!(plen == 0u || (plen >= 8u && plen <= MTK_WIFI_W4_PSK_MAX))) {
            put_str("mtkwifi: invalid PSK (expected '-' open, 8..63 passphrase, or 64 hex PMK)\r\n");
            ExitProcess(3);
        }
        if (argc > 4) {
            if (!parse_mac(argv[4], w4_bssid)) {
                put_str("mtkwifi: invalid BSSID (expected xx:xx:xx:xx:xx:xx)\r\n");
                ExitProcess(3);
            }
        }
        if (argc > 5) {
            if (!parse_small_u32(argv[5], &w4_channel) ||
                w4_channel > 177u) {
                put_str("mtkwifi: invalid channel (expected 0..177)\r\n");
                ExitProcess(3);
            }
        }
        for (o = 0; o < (int)sizeof(w4req); ++o) ((uint8_t *)&w4req)[o] = 0;
        w4req.version = MTK_WIFI_W4_UAPI_VERSION;
        w4req.size = (uint32_t)sizeof(w4req);
        w4req.ssid_len = slen;
        for (o = 0; o < (int)slen; ++o) w4req.ssid[o] = (uint8_t)argv[2][o];
        w4req.bssid[0] = w4_bssid[0];
        w4req.bssid[1] = w4_bssid[1];
        w4req.bssid[2] = w4_bssid[2];
        w4req.bssid[3] = w4_bssid[3];
        w4req.bssid[4] = w4_bssid[4];
        w4req.bssid[5] = w4_bssid[5];
        w4req.channel = w4_channel;
        w4req.psk_len = plen;
        for (o = 0; o < (int)plen; ++o) w4req.psk[o] = (uint8_t)argv[3][o];
        w4req.probe_timeout_ms = MTK_WIFI_W4_PROBE_DEFAULT_MS;
    }

    HANDLE h = CreateFileW(MTK_WIFI_DEVICE_PATH_W,
                           GENERIC_READ | GENERIC_WRITE,
                           0,
                           NULL,
                           OPEN_EXISTING,
                           0,
                           NULL);
    if (h == INVALID_HANDLE_VALUE) {
        put_str("mtkwifi: failed to open \\\\.\\MtkWifi0 (err=");
        put_u32(GetLastError());
        put_str(")\r\n");
        ExitProcess(1);
    }

    DWORD ret = 0;
    if (mode == 8 || mode == 9 || mode == 10) {
        static MTK_WIFI_W5_RESULT res;
        DWORD code = (mode == 8) ? MTK_WIFI_IOCTL_CONNECT_W5 :
                      (mode == 9) ? MTK_WIFI_IOCTL_GET_STATUS_W5 :
                                    MTK_WIFI_IOCTL_DISCONNECT_W5;
        void *inbuf = (mode == 8) ? (void *)&w4req : NULL;
        DWORD inlen = (mode == 8) ? (DWORD)sizeof(w4req) : 0u;
        BOOL ok = DeviceIoControl(h, code, inbuf, inlen,
                                  &res, (DWORD)sizeof(res), &ret, NULL);
        for (uint32_t z = 0; z < sizeof(w4req); ++z) {
            ((volatile uint8_t *)&w4req)[z] = 0;
        }
        if (!ok) {
            put_str("mtkwifi: W5 IOCTL failed (err=");
            put_u32(GetLastError());
            put_str(")\r\n");
            CloseHandle(h);
            ExitProcess(2);
        }
        if (ret < sizeof(res)) {
            put_str("mtkwifi: short W5 IOCTL output (ret=");
            put_u32(ret);
            put_str(")\r\n");
            CloseHandle(h);
            ExitProcess(2);
        }
        print_w5_result(&res);
        CloseHandle(h);
        if (mode == 10) ExitProcess(0u);
        if (mode == 9) ExitProcess(res.version ? (res.success ? 0u : 3u) : 4u);
        ExitProcess(res.success ? 0u : 3u);
    }
    if (mode == 6 || mode == 7) {
        static MTK_WIFI_W4_RESULT res;
        DWORD code = (mode == 6) ? MTK_WIFI_IOCTL_RUN_W4 :
                                   MTK_WIFI_IOCTL_GET_STATUS_W4;
        void *inbuf = (mode == 6) ? (void *)&w4req : NULL;
        DWORD inlen = (mode == 6) ? (DWORD)sizeof(w4req) : 0u;
        BOOL ok = DeviceIoControl(h, code, inbuf, inlen,
                                  &res, (DWORD)sizeof(res), &ret, NULL);
        for (uint32_t z = 0; z < sizeof(w4req); ++z) {
            ((volatile uint8_t *)&w4req)[z] = 0;
        }
        if (!ok) {
            put_str("mtkwifi: W4 IOCTL failed (err=");
            put_u32(GetLastError());
            put_str(")\r\n");
            CloseHandle(h);
            ExitProcess(2);
        }
        if (ret < sizeof(res)) {
            put_str("mtkwifi: short W4 IOCTL output (ret=");
            put_u32(ret);
            put_str(")\r\n");
            CloseHandle(h);
            ExitProcess(2);
        }
        print_w4_result(&res);
        CloseHandle(h);
        if (mode == 7) ExitProcess(res.version ? (res.success ? 0u : 3u) : 4u);
        ExitProcess(res.success ? 0u : 3u);
    }
    if (mode == 4 || mode == 5) {
        static MTK_WIFI_W3_RESULT res;
        DWORD code = (mode == 4) ? MTK_WIFI_IOCTL_RUN_W3 :
                                   MTK_WIFI_IOCTL_GET_STATUS_W3;
        if (mode == 4 && fem_profile_set) {
            DWORD set_ret = 0;
            if (!DeviceIoControl(h, MTK_WIFI_IOCTL_SET_W3_FEM,
                                 &fem_profile, sizeof(fem_profile),
                                 NULL, 0, &set_ret, NULL)) {
                put_str("mtkwifi: W3 SET_FEM IOCTL failed (err=");
                put_u32(GetLastError());
                put_str(")\r\n");
                CloseHandle(h);
                ExitProcess(2);
            }
        }
        if (!DeviceIoControl(h, code, NULL, 0, &res, sizeof(res), &ret, NULL)) {
            put_str("mtkwifi: W3 IOCTL failed (err=");
            put_u32(GetLastError());
            put_str(")\r\n");
            CloseHandle(h);
            ExitProcess(2);
        }
        if (ret < sizeof(res)) {
            put_str("mtkwifi: short W3 IOCTL output (ret=");
            put_u32(ret);
            put_str(")\r\n");
            CloseHandle(h);
            ExitProcess(2);
        }
        print_w3_result(&res);
        CloseHandle(h);
        if (mode == 5) ExitProcess(res.version ? (res.success ? 0u : 3u) : 4u);
        ExitProcess(res.success ? 0u : 3u);
    }
    if (mode == 2 || mode == 3) {
        MTK_WIFI_W2_RESULT res;
        DWORD code = (mode == 2) ? MTK_WIFI_IOCTL_RUN_W2 :
                                   MTK_WIFI_IOCTL_GET_STATUS_W2;
        if (!DeviceIoControl(h, code, NULL, 0, &res, sizeof(res), &ret, NULL)) {
            put_str("mtkwifi: W2 IOCTL failed (err=");
            put_u32(GetLastError());
            put_str(")\r\n");
            CloseHandle(h);
            ExitProcess(2);
        }
        if (ret < sizeof(res)) {
            put_str("mtkwifi: short W2 IOCTL output (ret=");
            put_u32(ret);
            put_str(")\r\n");
            CloseHandle(h);
            ExitProcess(2);
        }
        print_w2_result(&res);
        CloseHandle(h);
        if (mode == 3) ExitProcess(res.version ? (res.success ? 0u : 3u) : 4u);
        ExitProcess(res.success ? 0u : 3u);
    }

    MTK_WIFI_W1_RESULT res;
    DWORD code = (mode == 0) ? MTK_WIFI_IOCTL_RUN_W1 : MTK_WIFI_IOCTL_GET_STATUS;
    if (!DeviceIoControl(h, code, NULL, 0, &res, sizeof(res), &ret, NULL)) {
        put_str("mtkwifi: IOCTL failed (err=");
        put_u32(GetLastError());
        put_str(")\r\n");
        CloseHandle(h);
        ExitProcess(2);
    }
    if (ret < sizeof(res)) {
        put_str("mtkwifi: short IOCTL output (ret=");
        put_u32(ret);
        put_str(")\r\n");
        CloseHandle(h);
        ExitProcess(2);
    }

    print_result(&res);
    CloseHandle(h);
    if (mode == 1) ExitProcess(res.version ? (res.success ? 0u : 3u) : 4u);
    ExitProcess(res.success ? 0u : 3u);
}
