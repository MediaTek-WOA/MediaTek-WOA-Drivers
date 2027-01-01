/*
 * MediaTek MT6895 / MT6637 Wi-Fi W1 probe driver (mtkwifi.sys)
 * Xiaomi Civi 3 (yuechu) - Windows 11 ARM64
 *
 * Standalone legacy/demand-start WDM control driver.  It exposes
 * \\.\MtkWifi0 and performs a bounded W1 bring-up probe:
 *   AO/SPM/INFRACFG/TOP MMIO
 *   -> PMIF SWINF3 (never SWINF2, owned by mtkkeys) LDO snapshot/enable
 *   -> CONN power/clock/reset/protection
 *   -> CONN IP 0x18011000 == 0x02050100
 *   -> D-die cfg/efuse, POS3, WT_SLP, A-die pinmux/reset
 *   -> RFSPI MT6637 CHIP_ID (0x02C) + efuse (0x108/0x130..0x13C)
 *   -> clean CONN power-down and restore of SPM/clock/protection/PMIC.
 *
 * Reference timing: Pearl-XNU MT6895 xnu_wifi_power.c + mt6895_pos_gen.c.
 * No firmware is loaded in W1; future W2 firmware will be read at runtime
 * from \SystemRoot\System32\drivers\mtkwifi\ (never committed to git).
 * All hardware waits are bounded and failures return a structured snapshot.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include "win_wdm.h"
#include "mtkwifi_uapi.h"
#include "mtkwifi_w4.h"
#include "mtkwifi_ndis_bridge.h"
#include <stdarg.h>

DECLSPEC_IMPORT LARGE_INTEGER NTAPI KeQueryPerformanceCounter(PLARGE_INTEGER PerformanceFrequency);
DECLSPEC_IMPORT LONG NTAPI KeResetEvent(PKEVENT Event);
DECLSPEC_IMPORT LONG NTAPI KeSetEvent(PKEVENT Event, LONG Increment, BOOLEAN Wait);
DECLSPEC_IMPORT NTSTATUS NTAPI KeWaitForSingleObject(
    PVOID Object, KWAIT_REASON WaitReason, KPROCESSOR_MODE WaitMode,
    BOOLEAN Alertable, PLARGE_INTEGER Timeout);
DECLSPEC_IMPORT NTSTATUS NTAPI PsCreateSystemThread(
    PVOID *ThreadHandle, ACCESS_MASK DesiredAccess, POBJECT_ATTRIBUTES ObjectAttributes,
    PVOID ProcessHandle, PVOID ClientId, PKSTART_ROUTINE StartRoutine,
    PVOID StartContext);
DECLSPEC_IMPORT NTSTATUS NTAPI PsTerminateSystemThread(NTSTATUS ExitStatus);
DECLSPEC_IMPORT VOID NTAPI KeInitializeSpinLock(PKSPIN_LOCK SpinLock);
DECLSPEC_IMPORT KIRQL NTAPI KeAcquireSpinLockRaiseToDpc(PKSPIN_LOCK SpinLock);
DECLSPEC_IMPORT VOID NTAPI KeReleaseSpinLock(PKSPIN_LOCK SpinLock, KIRQL NewIrql);
DECLSPEC_IMPORT NTSTATUS NTAPI ZwClose(PVOID Handle);
DECLSPEC_IMPORT NTSTATUS NTAPI IoCreateSymbolicLink(PUNICODE_STRING SymbolicLinkName, PUNICODE_STRING DeviceName);
DECLSPEC_IMPORT NTSTATUS NTAPI IoDeleteSymbolicLink(PUNICODE_STRING SymbolicLinkName);
DECLSPEC_IMPORT NTSTATUS NTAPI ZwReadFile(
    PVOID FileHandle, PVOID Event, PVOID ApcRoutine, PVOID ApcContext,
    PIO_STATUS_BLOCK IoStatusBlock, PVOID Buffer, ULONG Length,
    PLARGE_INTEGER ByteOffset, PULONG Key);

#define WF_STATUS_END_OF_FILE ((NTSTATUS)0xC0000011L)
#define WF_W2_POOL_TAG        0x32465757U /* 'WWF2' style pool tag */

/* ------------------------------------------------------------------------- */
/* Physical MMIO windows (MT6895 / yuechu)                                    */
/* ------------------------------------------------------------------------- */
#define WF_PA_SPM              0x1C001000ULL
#define WF_PA_PMIF             0x1C804000ULL
#define WF_PA_INFRA_AO         0x10001000ULL
#define WF_PA_TOP              0x10000000ULL
#define WF_PA_RGU              0x18000000ULL
#define WF_PA_CFG_ON           0x18001000ULL
#define WF_PA_WT_SLP           0x18003000ULL
#define WF_PA_BCRON            0x1800E000ULL
#define WF_PA_CONN_CFG         0x18011000ULL
#define WF_PA_CLKGEN           0x18012000ULL
#define WF_PA_DEBUG            0x18023000ULL
#define WF_PA_THERM            0x18040000ULL
#define WF_PA_AFE              0x18041000ULL
#define WF_PA_RF_SPI           0x18042000ULL
#define WF_PA_BUS_CR           0x1804B000ULL
#define WF_PA_ODBG             0x1804D000ULL
#define WF_PA_SYSRAM           0x18050000ULL
#define WF_PA_HOST             0x18060000ULL
#define WF_PA_SEMA             0x18070000ULL
#define WF_PA_GPIO             0x10005000ULL
#define WF_PA_IOCFG_RT         0x11C30000ULL
#define WF_PA_IOCFG_RTT        0x11EA0000ULL
#define WF_PA_IOCFG_TR         0x11EB0000ULL
#define WF_PA_SRCLKEN_RC       0x1C00D000ULL

/* W2-only windows (WFSYS/N9 + WFDMA + EMI/AP2WF + host WFDMA RAM). */
#define WF_PA_WFDMA0           0x18024000ULL
#define WF_PA_DMASHDL          0x18026000ULL
#define WF_PA_WF_BUS_CR        0x18400000ULL
#define WF_PA_WF_TOP_CFG       0x184B0000ULL
#define WF_PA_WF_TOP_ON        0x184C1000ULL
#define WF_PA_WF_SLP_ON        0x184C3000ULL
#define WF_PA_WF_LS            0x184F0000ULL
#define WF_PA_AP2WF_WIN        0x18500000ULL
#define WF_PA_EMI              0x8E500000ULL
#define WF_PA_DMA              0xBD000000ULL

#define WF_PAGE_SIZE           0x1000U
#define WF_SYSRAM_SIZE         0x5000U
#define WF_SEMA_SIZE           0x3000U
#define WF_AP2WF_WIN_SIZE      0x10000U
#define WF_EMI_MAP_SIZE        0x800000U
#define WF_DMA_MAP_SIZE        0x238000U

/* W2 firmware/EMI/WFDMA constants (Pearl-XNU SOC7_0 live path). */
#define WF_W2_EMI_ROM_OFFSET   0x380000U
#define WF_W2_EMI_ROM_HDR_OFF  0x4954E0U
#define WF_W2_EMI_COREDUMP_OFF 0x495400U
#define WF_W2_EMI_COREDUMP_LEN 0x18000U
#define WF_W2_ROM_FILE_SIZE    479640U
#define WF_W2_RAM_FILE_SIZE    1203356U
#define WF_W2_NVRAM_MIN_SIZE   2048U
#define WF_W2_MAX_REGIONS      10U
#define WF_W2_FRAGMENT_MAX     1500U

/* Pearl-XNU validated SOC7_0 live WFDMA layout in 0xBD000000 (0x238000). */
#define WF_W2_TX_DESC_OFF      0x000000U
#define WF_W2_FW_PKT_OFF       0x002000U
#define WF_W2_RX_DESC_OFF      0x004000U
#define WF_W2_TX_BUF_OFF       0x006000U
#define WF_W2_RX_BUF_OFF       0x016000U
#define WF_W2_RX_RINGS         4U
#define WF_W2_RX_COUNT         128U
#define WF_W2_TX_SLOTS         16U
#define WF_W2_BUF_SIZE         4096U
#define WF_W2_TX0_DESC_OFF     0x216000U
#define WF_W2_TX0_BUF_OFF      0x218000U
#define WF_W2_TX0_COUNT        128U
#define WF_W2_TX0_SLOTS        64U
#define WF_W2_TX0_BUF_SIZE     2048U
#define WF_W2_TX_RING_COUNT    512U

#define WF_W2_REG_INT_STA      0x200U
#define WF_W2_REG_INT_ENA      0x204U
#define WF_W2_REG_GLO_CFG      0x208U
#define WF_W2_REG_RST_DTX      0x20CU
#define WF_W2_REG_RST_DRX      0x280U
#define WF_W2_REG_TX_RING(n)   (0x300U + (n) * 0x10U)
#define WF_W2_REG_RX_RING(n)   (0x500U + (n) * 0x10U)
#define WF_W2_REG_TX_EXT(n)    (0x600U + (n) * 4U)
#define WF_W2_REG_RX_EXT(n)    (0x680U + (n) * 4U)

#define WF_W2_GLO_TX_EN        0x1U
#define WF_W2_GLO_TX_BUSY      0x2U
#define WF_W2_GLO_RX_EN        0x4U
#define WF_W2_GLO_RX_BUSY      0x8U
#define WF_W2_GLO_PDMA_BT_SIZE 0x30U
#define WF_W2_GLO_TX_WB_DDONE  0x40U
#define WF_W2_GLO_DUMMY         (1U << 10)
#define WF_W2_GLO_FIFO_LE      0x1000U
#define WF_W2_GLO_CHAIN        0x8000U
#define WF_W2_GLO_OMIT_RX_P2   (1U << 21)
#define WF_W2_GLO_ADDR_EXT     (1U << 26)
#define WF_W2_GLO_OMIT_RX      (1U << 27)
#define WF_W2_GLO_OMIT_TX      (1U << 28)
#define WF_W2_GLO_CLK_GATE_DIS (1U << 30)
#define WF_W2_GLO_CTRL_MASK    (WF_W2_GLO_TX_EN | WF_W2_GLO_TX_BUSY | \
                                WF_W2_GLO_RX_EN | WF_W2_GLO_RX_BUSY | \
                                WF_W2_GLO_PDMA_BT_SIZE | \
                                WF_W2_GLO_TX_WB_DDONE | WF_W2_GLO_DUMMY | \
                                WF_W2_GLO_FIFO_LE | WF_W2_GLO_CHAIN | \
                                WF_W2_GLO_OMIT_RX_P2 | \
                                WF_W2_GLO_ADDR_EXT | WF_W2_GLO_OMIT_RX | \
                                WF_W2_GLO_OMIT_TX | WF_W2_GLO_CLK_GATE_DIS)
#define WF_W2_EXT_COUNT        17U
#define WF_W2_DMASHDL_COUNT    26U
#define WF_W2_DESC_DMADONE     (1U << 31)
#define WF_W2_DESC_SDLEN_SHIFT 16U
#define WF_W2_DESC_SDLEN_MASK  0x3FFFU
#define WF_W2_TXD_LASTSEC0     (1U << 30)
#define WF_W2_TX15_EXT_VAL     0x02C00004U
#define WF_W2_TX0_EXT_VAL      0x02000004U
#define WF_W2_READY_BITS       0x3U
#define WF_W2_READY_REG_OFS    0x0F0U
#define WF_W2_RX_EVENT_OFS     24U

/* W2 GPIO/bus/clock quirk registers. */
#define WF_W2_HOST_LPCTL       0x010U
#define WF_W2_HOST_OWN_IRQ     0x014U
#define WF_W2_HOST_FORCE_ON    0x1A4U
#define WF_W2_HOST_MON_A10     0xA10U
#define WF_W2_HOST_MON_B10     0xB10U
#define WF_W2_HOST_MON_B00     0xB00U
#define WF_W2_HOST_MON_B04     0xB04U
#define WF_W2_CFGON_ADIE_RST   0x010U
#define WF_W2_CFGON_PROT       0x440U
#define WF_W2_CFGON_SLEEP      0x444U
#define WF_W2_CLKGEN_COEX0     0x060U
#define WF_W2_CLKGEN_COEX1     0x070U
#define WF_W2_CLKGEN_COEX0_SET 0x064U
#define WF_W2_CLKGEN_COEX0_CLR 0x068U
#define WF_W2_CLKGEN_COEX1_SET 0x074U
#define WF_W2_CLKGEN_COEX1_CLR 0x078U
#define WF_W2_RGU_WF_POWER     0x010U
#define WF_W2_RGU_WF_RESET     0x120U
#define WF_W2_RGU_WF_SWRSTB   0x140U
#define WF_W2_TOP_IP_OFS       0x010U
#define WF_W2_TOP_ROM_INDEX    0x604U
#define WF_W2_SLP_STATUS_OFS   0x00CU
#define WF_W2_LS_TIMEOUT_OFS   0x440U
#define WF_W2_BUS_REMAP_OFS    0x120U

/* ------------------------------------------------------------------------- */
/* PMIF SWINF3 (0x08C0..0x08E8).  SWINF2 (0x0880..0x08A8) is NEVER accessed.  */
/* ------------------------------------------------------------------------- */
#define WF_PMIF_INIT_DONE      0x000U
#define WF_PMIF_INF_EN         0x024U
#define WF_PMIF_ARB_EN         0x150U
#define WF_PMIF_CMDISSUE_EN    0x3B8U
#define WF_PMIF_SWINF3_ACC     0x8C0U
#define WF_PMIF_SWINF3_WDATA   0x8C4U
#define WF_PMIF_SWINF3_RDATA   0x8D4U
#define WF_PMIF_SWINF3_RDY     0x8E4U
#define WF_PMIF_SWINF3_STA     0x8E8U

/* MT6895 PMIF has SWINF0..3 at enable bits 10..13 (LK: ch_start=10, no=2). */
#define WF_PMIF_SWINF3_EN_BIT  (1U << 13)

#define WF_PMIF_CMD_EXT_LONG   3U
#define WF_PMIF_CMD_WRITE      (1U << 29)
#define WF_PMIF_FSM_MASK       0x0000000EU
#define WF_PMIF_FSM_SHIFT      1U
#define WF_PMIF_STA_ERR        (1U << 18)

#define WF_PMIF_TIMEOUT_US     10000U
#define WF_PMIF_POLL_US        10U

#define WF_PMIF_OK             0U
#define WF_PMIF_E_ARG          1U
#define WF_PMIF_E_INIT         2U
#define WF_PMIF_E_DISABLED     3U
#define WF_PMIF_E_BUSY         4U
#define WF_PMIF_E_NAK          5U
#define WF_PMIF_E_TIMEOUT      6U
#define WF_PMIF_E_STUCK        7U
#define WF_PMIF_E_IO           8U

/* ------------------------------------------------------------------------- */
/* PMIC LDO fields (single-byte SPMI, SID4=MT6363, SID5=MT6368)              */
/* ------------------------------------------------------------------------- */
#define WF_SID_MT6363          4U
#define WF_SID_MT6368          5U
#define WF_SID_MT6685          9U
#define WF_MT6685_DCXO_DIGCLK_ELR 0x07F4U
#define WF_SRCLKEN_RC_CENTRAL_CFG1 0x004U

#define WF_MT6363_VRFIO18_VOSEL 0x1F2CU
#define WF_MT6363_VRFIO18_CON0  0x1BCDU
#define WF_MT6363_VRFIO18_MON   0x1BD1U
#define WF_MT6363_VCN13_VOSEL   0x1B3FU
#define WF_MT6363_VCN13_VOCAL   0x1F88U
#define WF_MT6363_VCN13_CON0    0x1D07U
#define WF_MT6363_VCN13_MON     0x1D0BU
#define WF_MT6368_VCN33_1_VOSEL 0x1DB1U
#define WF_MT6368_VCN33_1_CON0  0x1CC0U
#define WF_MT6368_VCN33_1_MON   0x1CC4U
#define WF_MT6368_VCN33_2_VOSEL 0x1DB5U
#define WF_MT6368_VCN33_2_CON0  0x1CCEU
#define WF_MT6368_VCN33_2_MON   0x1CD2U

typedef struct _WIFI_SUPPLY_FIELD {
    uint32_t sid;
    uint32_t addr;
    uint32_t mask;
    uint32_t value;
    uint8_t  saved;
    uint8_t  touched;
    uint8_t  pad[2];
} WIFI_SUPPLY_FIELD;

static const WIFI_SUPPLY_FIELD g_supply_template[MTK_WIFI_LDO_FIELD_COUNT] = {
    { WF_SID_MT6363, WF_MT6363_VRFIO18_VOSEL, 0x0FU, 0x0BU, 0, 0, {0, 0} },
    { WF_SID_MT6363, WF_MT6363_VRFIO18_CON0,  0x03U, 0x01U, 0, 0, {0, 0} },
    { WF_SID_MT6363, WF_MT6363_VCN13_VOSEL,   0x0FU, 0x04U, 0, 0, {0, 0} },
    { WF_SID_MT6363, WF_MT6363_VCN13_VOCAL,   0x0FU, 0x05U, 0, 0, {0, 0} },
    { WF_SID_MT6363, WF_MT6363_VCN13_CON0,    0x03U, 0x01U, 0, 0, {0, 0} },
    { WF_SID_MT6368, WF_MT6368_VCN33_1_VOSEL, 0x0FU, 0x0DU, 0, 0, {0, 0} },
    { WF_SID_MT6368, WF_MT6368_VCN33_1_CON0,  0x03U, 0x01U, 0, 0, {0, 0} },
    { WF_SID_MT6368, WF_MT6368_VCN33_2_VOSEL, 0x0FU, 0x0DU, 0, 0, {0, 0} },
    { WF_SID_MT6368, WF_MT6368_VCN33_2_CON0,  0x03U, 0x01U, 0, 0, {0, 0} },
};

/* ------------------------------------------------------------------------- */
/* CONN / A-die constants (mt6895_pos_gen.c reference)                        */
/* ------------------------------------------------------------------------- */
#define WF_SPM_ENABLE_OFS      0x000U
#define WF_SPM_POWER_STATUS    0xE04U
#define WF_SPM_MFG1_STATUS     0xEBCU
#define WF_INFRA_PROT_BANK0    0xC40U
#define WF_INFRA_PROT_BANK1    0xC50U
#define WF_INFRA_PROT_BANK2    0xC90U

#define WF_TOP_CLK_SEL         0x150U
#define WF_TOP_CLK_SRC_SEL     0x154U
#define WF_TOP_CLK_GATE        0x158U
#define WF_TOP_CONN_CG         0x00CU

#define WF_CONN_READY_POWER    0xC000000DU
#define WF_CONN_READY_MASK     0xC000001FU
#define WF_CONN_IDLE_POWER     0x12U

#define WF_ADIE_RADIO_OFS      0x3834U
#define WF_ADIE_CLKTYPE_OFS    0x383CU
#define WF_ADIE_ADIE_ID_OFS    0x3800U
#define WF_ADIE_D_DIE_EFUSE_OFS 0x3820U
#define WF_ADIE_EFUSE_SYSRAM_OFS 0x3804U
#define WF_ADIE_SEMA_RFSPI     12U
#define WF_ADIE_SEMA_STA_OFS   (0x2000U + WF_ADIE_SEMA_RFSPI * 4U)
#define WF_ADIE_SEMA_REL_OFS   (0x2200U + WF_ADIE_SEMA_RFSPI * 4U)

#define WF_WAIT_TIMEOUT_US     50000U
#define WF_WAIT_STEP_US        500U

/* ------------------------------------------------------------------------- */
/* Logging: append ASCII lines to C:\mtkwifi.log at PASSIVE_LEVEL             */
/* ------------------------------------------------------------------------- */
static const WCHAR g_WfLogPath[] = L"\\??\\C:\\mtkwifi.log";

static char *wf_fmt_char(char *p, char *end, char c)
{
    if (p < end) *p++ = c;
    return p;
}

static char *wf_fmt_str(char *p, char *end, const char *s)
{
    if (s == NULL) s = "(null)";
    while (*s != 0) p = wf_fmt_char(p, end, *s++);
    return p;
}

static char *wf_fmt_unsigned(char *p, char *end, uint32_t v, uint32_t base,
                             int width, char pad)
{
    static const char digits[] = "0123456789ABCDEF";
    char tmp[16];
    int n = 0;
    int pad_count;

    do {
        tmp[n++] = digits[v % base];
        v /= base;
    } while (v != 0);

    pad_count = width - n;
    if (pad != '0') {
        while (pad_count-- > 0) p = wf_fmt_char(p, end, ' ');
    } else {
        while (pad_count-- > 0) p = wf_fmt_char(p, end, '0');
    }
    while (n > 0) p = wf_fmt_char(p, end, tmp[--n]);
    return p;
}

static void wf_log_write(const char *buf, ULONG len)
{
    UNICODE_STRING us;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    PVOID handle = NULL;
    LARGE_INTEGER off;
    NTSTATUS st;

    if (len == 0) return;
    RtlInitUnicodeString(&us, g_WfLogPath);
    oa.Length = sizeof(oa);
    oa.RootDirectory = NULL;
    oa.ObjectName = &us;
    oa.Attributes = 0x00000240u; /* OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE */
    oa.SecurityDescriptor = NULL;
    oa.SecurityQualityOfService = NULL;
    iosb.Status = 0;
    iosb.Information = 0;

    /* FILE_APPEND_DATA | SYNCHRONIZE, FILE_OPEN_IF, FILE_SYNCHRONOUS_IO_NONALERT */
    st = ZwCreateFile(&handle, 0x00100004u, &oa, &iosb, NULL, 0x80u,
                      0x3u, 3u, 0x20u, NULL, 0);
    if (!NT_SUCCESS(st) || handle == NULL) return;

    off.QuadPart = -1; /* append */
    (void)ZwWriteFile(handle, NULL, NULL, NULL, &iosb, (PVOID)buf, len,
                      &off, NULL);
    (void)ZwClose(handle);
}

static void wf_vlogf(const char *fmt, va_list ap)
{
    char line[512];
    char *end = line + sizeof(line) - 1;
    char *p = line;

    while (*fmt != 0 && p < end) {
        char c = *fmt++;
        if (c != '%') {
            p = wf_fmt_char(p, end, c);
            continue;
        }
        if (*fmt == '%') {
            p = wf_fmt_char(p, end, '%');
            fmt++;
            continue;
        }

        char pad = ' ';
        int width = 0;
        if (*fmt == '0') {
            pad = '0';
            fmt++;
        }
        while (*fmt >= '0' && *fmt <= '9') {
            width = width * 10 + (int)(*fmt - '0');
            fmt++;
        }
        while (*fmt == 'l') fmt++;
        char spec = *fmt ? *fmt++ : 0;

        if (spec == 's') {
            const char *s = va_arg(ap, const char *);
            p = wf_fmt_str(p, end, s);
        } else if (spec == 'c') {
            int v = va_arg(ap, int);
            p = wf_fmt_char(p, end, (char)(v & 0xFF));
        } else if (spec == 'x') {
            uint32_t v = va_arg(ap, uint32_t);
            p = wf_fmt_unsigned(p, end, v, 16u, width, pad);
        } else if (spec == 'u') {
            uint32_t v = va_arg(ap, uint32_t);
            p = wf_fmt_unsigned(p, end, v, 10u, width, pad);
        } else if (spec == 'd') {
            int32_t v = va_arg(ap, int32_t);
            if (v < 0) {
                p = wf_fmt_char(p, end, '-');
                uint32_t mag = (uint32_t)(-(v + 1)) + 1u;
                p = wf_fmt_unsigned(p, end, mag, 10u, width, pad);
            } else {
                p = wf_fmt_unsigned(p, end, (uint32_t)v, 10u, width, pad);
            }
        } else {
            p = wf_fmt_char(p, end, spec ? spec : '?');
        }
    }

    p = wf_fmt_char(p, end, '\r');
    p = wf_fmt_char(p, end, '\n');
    *p = 0;
    wf_log_write(line, (ULONG)(p - line));
}

static void wf_logf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    wf_vlogf(fmt, ap);
    va_end(ap);
}

void mtk_wifi_core_logf(const char *fmt, ...)
{
    va_list ap;
    if (fmt == NULL) return;
    va_start(ap, fmt);
    wf_vlogf(fmt, ap);
    va_end(ap);
}

/* ------------------------------------------------------------------------- */
/* Small memory / MMIO / bounded-wait helpers                                 */
/* ------------------------------------------------------------------------- */
static void wf_zero(void *dst, SIZE_T n)
{
    uint8_t *p = (uint8_t *)dst;
    while (n-- != 0) *p++ = 0;
}

static void wf_copy(void *dst, const void *src, SIZE_T n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n-- != 0) *d++ = *s++;
}

static void wf_delay_us(uint32_t us)
{
    while (us != 0) {
        uint32_t chunk = (us > 1000U) ? 1000U : us;
        KeStallExecutionProcessor(chunk);
        us -= chunk;
    }
}

static uint32_t wf_rd(volatile void *base, uint32_t off)
{
    return mmio_read32(base, off);
}

static void wf_wr(volatile void *base, uint32_t off, uint32_t value)
{
    mmio_write32(base, off, value);
}

static void wf_rmw(volatile void *base, uint32_t off, uint32_t mask,
                   uint32_t value)
{
    uint32_t cur = mmio_read32(base, off);
    mmio_write32(base, off, (cur & ~mask) | (value & mask));
}

static int wf_wait_mask(volatile void *base, uint32_t off, uint32_t mask,
                        uint32_t wanted, uint32_t timeout_us,
                        uint32_t step_us, uint32_t *last_out)
{
    uint32_t elapsed = 0;
    uint32_t v = 0;

    if (step_us == 0) step_us = 1000U;
    for (;;) {
        v = mmio_read32(base, off);
        if ((v & mask) == wanted) {
            if (last_out != NULL) *last_out = v;
            return 1;
        }
        if (elapsed >= timeout_us) {
            if (last_out != NULL) *last_out = v;
            return 0;
        }
        uint32_t d = step_us;
        if (d > timeout_us - elapsed) d = timeout_us - elapsed;
        wf_delay_us(d);
        elapsed += d;
    }
}

/* ------------------------------------------------------------------------- */
/* Context and device extension                                               */
/* ------------------------------------------------------------------------- */
typedef struct _WIFI_PMIF_STATE {
    volatile void *base;
    uint32_t status;
    uint32_t error_stage;
    uint32_t last_error_status;
    uint32_t last_error_stage;
    uint32_t tx_count;
    uint32_t last_sta;
    uint32_t last_cmd;
    uint32_t channel_initial;
    uint32_t channel_enabled;
    int failed;
} WIFI_PMIF_STATE;

typedef struct _WIFI_POWER {
    volatile void *spm;
    volatile void *infra;
    volatile void *top;
    uint32_t initial_power;
    uint32_t initial_enable;
    uint32_t initial_clock;
    int touched;
    int clock_touched;
} WIFI_POWER;

typedef struct _WIFI_W2_REGION {
    uint32_t address;
    uint32_t offset;
    uint32_t size;
    uint32_t features;
} WIFI_W2_REGION;

typedef struct _WIFI_W2_SAVED_REG {
    uint32_t addr;
    uint32_t old;
    uint32_t mask;
} WIFI_W2_SAVED_REG;

typedef struct _WIFI_W2_STATE {
    uint32_t fail_stage;
    uint32_t fail_detail;
    uint32_t failed_register;

    uint8_t *nv;
    uint32_t nv_size;
    uint32_t nv_owned;
    uint32_t nv_source;
    uint8_t *rom;
    uint32_t rom_size;
    uint8_t *ram;
    uint32_t ram_size;
    uint8_t *scratch;
    WIFI_W2_REGION regions[WF_W2_MAX_REGIONS];
    uint32_t region_count;
    uint32_t emi_regions;
    uint32_t dyn_regions;

    WIFI_W2_SAVED_REG saved[32];
    uint32_t saved_count;

    uint32_t wfsys_power_touched;
    uint32_t wfsys_power_initial;
    uint32_t wfsys_reset_initial;
    uint32_t wfsys_reset_touched;
    uint32_t rgu140_initial;
    uint32_t rgu140_touched;
    uint32_t on440_initial;
    uint32_t on440_touched;
    uint32_t host1a4_initial;
    uint32_t host1a4_touched;
    uint32_t clk_coex0;
    uint32_t clk_coex1;
    uint32_t coexist_touched;
    uint32_t rom_released;
    uint32_t lpctl_initial;
    uint32_t lpctl_requested;
    uint32_t lpctl_acquired;
    uint32_t lpctl_restored;

    uint32_t ap2wf_original;
    uint32_t ap2wf_restore_ok;
    uint32_t ap2wf_touched;
    uint32_t dyn_copied;
    uint32_t dyn_bytes;
    uint32_t dyn_mismatch;

    uint32_t dma_snapshot_valid;
    uint32_t dma_touched;
    uint32_t dma_started;
    uint32_t dma_tx_next;
    uint32_t retain_hw;
    uint32_t rx_cidx[WF_W2_RX_RINGS];
    uint32_t saved_glo;
    uint32_t saved_int_ena;
    uint32_t saved_int_sta;
    uint32_t saved_tx15[4];
    uint32_t saved_tx0[4];
    uint32_t saved_rx[WF_W2_RX_RINGS][4];
    uint32_t saved_ext[WF_W2_EXT_COUNT];
    uint32_t dmashdl_original[WF_W2_DMASHDL_COUNT];
    uint32_t dmashdl_written;
    uint32_t dma_restored;
    uint32_t event_count;
} WIFI_W2_STATE;

typedef struct _WIFI_W3_STATE {
    uint32_t fail_stage;
    uint32_t fail_detail;
    uint32_t seq;
    uint32_t use_v2;
    uint32_t scan_active_seq;
    uint32_t scan_done_flag;
    uint32_t scan_cmd_seq;
    uint32_t scan_round;
    uint32_t logged_rejects;
    uint32_t logged_frames;
    uint32_t logged_events;
    uint32_t logged_aps;
    uint32_t logged_ring_first[WF_W2_RX_RINGS];
    uint32_t scan_collecting;
    uint32_t fem_profile;
    uint32_t fem_pinmux_saved;
    uint32_t fem_pinmux_applied;
    uint32_t fem_pinmux_before[3U];
    uint32_t fem_pinmux_after[3U];
    uint32_t fem_pinmux_restored[3U];
    uint32_t phy_rx_logged;
    uint32_t phy_rx_frames;
    uint32_t phy_last_eid;
    uint32_t phy_last_eseq;
    uint32_t phy_last_len;
} WIFI_W3_STATE;

typedef struct _WIFI_W4_STATE {
    uint32_t capture_enabled;
    uint32_t req_ssid_len;
    uint8_t  req_ssid[WF4_SSID_MAX];
    uint8_t  req_bssid[6];
    uint32_t req_bssid_set;
    uint32_t req_channel;
    uint32_t req_has_psk;
    WF4_BSS  candidate;
    uint32_t candidate_valid;
    uint32_t candidate_seen;
    uint32_t candidate_rejected_security;

    WF4_STATION sta;
    uint32_t station_started;
    uint32_t submitted_cmd;
    uint32_t aux_seq;
    uint32_t station_cleanup_ok;
    uint32_t station_phase_logged;
    uint32_t logged_tx_done;
    uint32_t logged_m1;
    uint32_t logged_m2;
    uint32_t logged_m3;
    uint32_t logged_m4;
    uint32_t logged_error;

    uint32_t tx0_next;
    uint32_t tx0_token;
    uint32_t tx0_fault;
    uint32_t tx0_sent;
    uint32_t tx0_complete;
    uint32_t tx0_used[WF_W2_TX0_SLOTS];
    uint32_t tx0_ids[WF_W2_TX0_SLOTS];

    uint32_t probe_started;
    uint32_t probe_tx;
    uint32_t probe_ok;
    uint32_t dhcp_offer_seen;
    uint32_t probe_timeout_ms;
    uint32_t data_probe_ms;
    uint64_t probe_deadline_us;
    uint64_t probe_next_tx_us;
    uint32_t probe_rx_base;
    uint32_t rx_after_probe;
    uint32_t probe_xid;
    uint32_t data_rx_logged;
    uint32_t data_tx_logged;
    uint32_t first_rx_ethertype;
    uint32_t first_rx_len;
    uint32_t logged_events;
    uint32_t logged_cmds;
    uint32_t logged_mgmt;
    uint32_t logged_rx_reject;
    uint32_t pair_key_cmds;
    uint32_t group_key_cmds;
    uint32_t port_open_cmds;
    uint32_t key_failures;
    uint32_t cleanup_command_error;

    uint64_t now_us;
    uint64_t next_own_us;
    uint32_t rng_state;
} WIFI_W4_STATE;

typedef struct _MTK_WIFI_DEVICE *PMTK_WIFI_DEVICE;

typedef struct _WIFI_RUN_CTX {
    PMTK_WIFI_DEVICE dev;
    MTK_WIFI_W1_RESULT *res;
    MTK_WIFI_W2_RESULT *w2res;
    MTK_WIFI_W3_RESULT *w3res;
    MTK_WIFI_W4_RESULT *w4res;
    WIFI_W2_STATE w2;
    WIFI_W3_STATE w3;
    WIFI_W4_STATE w4;

    volatile void *spm;
    volatile void *infra;
    volatile void *top;
    volatile void *rgu;
    volatile void *cfg_on;
    volatile void *wt_slp;
    volatile void *conn_cfg;
    volatile void *clkgen;
    volatile void *host;
    volatile void *bcron;
    volatile void *bus_cr;
    volatile void *odbg;
    volatile void *debug;
    volatile void *sysram;
    volatile void *sema;
    volatile void *therm;
    volatile void *afe;
    volatile void *rf_spi;
    volatile void *gpio;
    volatile void *iocfg_rt;
    volatile void *iocfg_rtt;
    volatile void *iocfg_tr;
    volatile void *srclken_rc;
    volatile void *pmif;

    /* W2-only windows. */
    volatile void *wf_dma;
    volatile void *wf_dmashdl;
    volatile void *wf_bus_cr;
    volatile void *wf_top_cfg;
    volatile void *wf_top_on;
    volatile void *wf_slp_on;
    volatile void *wf_ls;
    volatile void *wf_ap2wf;
    volatile void *wf_emi;
    volatile void *wf_hif_dma;

    WIFI_PMIF_STATE pbus;
    WIFI_POWER pp;
    WIFI_SUPPLY_FIELD supplies[MTK_WIFI_LDO_FIELD_COUNT];
    int adie_supplies_owned;

    uint32_t fail_stage;
    uint32_t fail_detail;
    uint32_t adie_id;
    uint32_t efuse[MTK_WIFI_EFUSE_WORD_COUNT];
    uint32_t efuse_valid;
    uint32_t efuse_ctrl;
    uint32_t d_die_efuse;
    uint32_t clock_det;
    uint32_t bus_irq;
    uint32_t conn_ip;
    uint32_t conn_powered_status;
    uint32_t adie_gpio20_before;
    uint32_t adie_gpio20_after;
    uint32_t adie_gpio21_before;
    uint32_t adie_gpio21_after;
    uint32_t adie_gpio21_final;
    uint32_t adie_top_ck_before;
    uint32_t adie_top_ck_after;
    uint32_t is_52m;
    uint32_t ldo_mon[MTK_WIFI_LDO_MON_COUNT];
} WIFI_RUN_CTX;

#define WF_W5_TX_SLOTS        64u
#define WF_W5_TX_FRAME_MAX    1600u
#define WF_W5_POOL_TAG        0x35574657U /* 'WFW5' */

typedef struct _WIFI_W5_TX_SLOT {
    uint32_t len;
    uint8_t  data[WF_W5_TX_FRAME_MAX];
} WIFI_W5_TX_SLOT;

typedef struct _WIFI_W5_STATE {
    volatile LONG Active;
    volatile LONG LinkUp;
    volatile LONG Stop;
    volatile LONG WorkerRunning;
    KSPIN_LOCK TxLock;
    WIFI_W5_TX_SLOT *TxSlots;
    uint32_t TxHead;
    uint32_t TxTail;
    uint32_t TxCount;
    KEVENT WakeEvent;
    KEVENT ExitEvent;
    uint32_t WorkerCreated;
    uint32_t WorkerTicks;
    uint32_t WorkerErrors;
    uint32_t TxQueued;
    uint32_t TxFrames;
    uint32_t TxBytes;
    uint32_t TxDropped;
    uint32_t TxErrors;
    uint32_t RxFrames;
    uint32_t RxBytes;
    uint32_t RxShort;
    uint32_t RxLastLen;
    uint32_t RxLastEthertype;
    uint32_t LinkDownLogged;
    uint32_t Tx0FaultLogged;
} WIFI_W5_STATE;

/* W5B WDI persistent station runtime / native scan cache. */
typedef struct _WF_W5B_BSS {
    uint8_t  valid;
    uint8_t  is_probe;
    uint8_t  bssid[6];
    uint8_t  pad[2];
    uint32_t channel;
    uint32_t band;
    int32_t  rssi;
    uint32_t ssid_len;
    uint8_t  ssid[32];
    uint32_t body_len;
    uint8_t  body[MTK_WIFI_W5B_BODY_MAX];
} WF_W5B_BSS;

#define WF_W5B_POOL_TAG       0x42355746U /* 'FW5B' */

typedef struct _WF_W5B_FRAME {
    uint32_t len;
    uint8_t  data[MTK_WIFI_W5B_FRAME_MAX];
} WF_W5B_FRAME;

typedef struct _WIFI_W5B_STATE {
    volatile LONG Active;
    volatile LONG ScanAbort;
    uint32_t BootOk;
    uint32_t LastScanAborted;
    uint32_t ScanCount;
    uint32_t LastScanOk;
    uint32_t LastScanStage;
    uint32_t LastScanDetail;
    uint32_t NextScanSeq;
    uint32_t BssCount;
    WF_W5B_BSS Bss[MTK_WIFI_W5B_MAX_BSS];

    KSPIN_LOCK DataLock;
    WF_W5B_FRAME *TxSlots;
    WF_W5B_FRAME *RxSlots;
    uint32_t TxHead;
    uint32_t TxTail;
    uint32_t TxCount;
    uint32_t RxHead;
    uint32_t RxTail;
    uint32_t RxCount;
    uint32_t TxDropped;
    uint32_t TxSent;
    uint32_t TxErrors;
    uint32_t RxDropped;
    uint32_t RxDelivered;
    uint32_t ServiceErrors;

    volatile LONG StationActive;
    volatile LONG LinkPhase;      /* 0 idle, 1 associated/wait keys, 2 run */
    volatile LONG Authorized;
    uint8_t  ConnBssid[6];
    uint8_t  ConnPad[2];
    uint32_t ConnChannel;
    uint32_t ConnBand;
    int32_t  ConnRssi;
    uint32_t ConnAuthUpper;

    volatile LONG DisconnectPending;
    uint32_t DefaultKeyId;
    uint32_t DefaultKeySet;
    uint8_t  DiscBssid[6];
    uint8_t  DiscIsDeauth;
    uint8_t  DiscByPeer;
    uint32_t DiscReason;
    uint32_t DiscStatusCode;
} WIFI_W5B_STATE;

/* NDIS bridge hooks (registered by mtkwifi_ndis.c MiniportInitializeEx). */
static void *g_NdisHookCtx;
static MTK_WIFI_NDIS_RX_CB g_NdisRxCb;
static MTK_WIFI_NDIS_LINK_CB g_NdisLinkCb;

typedef struct _MTK_WIFI_DEVICE {
    volatile LONG Busy;
    volatile LONG Unloading;
    ULONG         HasResult;
    MTK_WIFI_W1_RESULT LastResult;
    ULONG         HasResultW2;
    MTK_WIFI_W2_RESULT LastResultW2;
    ULONG         HasResultW3;
    MTK_WIFI_W3_RESULT LastResultW3;
    ULONG         HasResultW4;
    MTK_WIFI_W4_RESULT LastResultW4;
    ULONG         HasResultW5;
    MTK_WIFI_W5_RESULT LastResultW5;
    uint32_t      W3FemProfile;
    uint32_t      W4Seed;
    ULONG         NvBlobValid;
    ULONG         NvBlobSize;
    UCHAR         NvBlob[MTK_WIFI_NVRAM_MAX];
    WIFI_W5_STATE W5;
    WIFI_W5B_STATE W5B;
    WIFI_RUN_CTX  Run;
} MTK_WIFI_DEVICE, *PMTK_WIFI_DEVICE;

static MTK_WIFI_DEVICE g_WifiDev;
static PMTK_WIFI_DEVICE g_WifiDevPtr = &g_WifiDev;

static void wf_fail(WIFI_RUN_CTX *c, uint32_t stage, uint32_t detail)
{
    if (c->fail_stage == 0) {
        c->fail_stage = stage;
        c->fail_detail = detail;
    }
}

/* ------------------------------------------------------------------------- */
/* MMIO mapping                                                               */
/* ------------------------------------------------------------------------- */
static volatile void *wf_map_pa(uint64_t pa, SIZE_T size)
{
    PHYSICAL_ADDRESS phys;
    phys.QuadPart = (LONGLONG)pa;
    return (volatile void *)MmMapIoSpace(phys, size, MmNonCached);
}

static void wf_unmap_all(WIFI_RUN_CTX *c)
{
#define WF_UNMAP_FIELD(field, size)                                            \
    do {                                                                       \
        if (c->field != NULL) {                                                \
            MmUnmapIoSpace((PVOID)c->field, (size));                           \
            c->field = NULL;                                                   \
        }                                                                      \
    } while (0)

    WF_UNMAP_FIELD(spm, WF_PAGE_SIZE);
    WF_UNMAP_FIELD(infra, WF_PAGE_SIZE);
    WF_UNMAP_FIELD(top, WF_PAGE_SIZE);
    WF_UNMAP_FIELD(rgu, WF_PAGE_SIZE);
    WF_UNMAP_FIELD(cfg_on, WF_PAGE_SIZE);
    WF_UNMAP_FIELD(wt_slp, WF_PAGE_SIZE);
    WF_UNMAP_FIELD(conn_cfg, WF_PAGE_SIZE);
    WF_UNMAP_FIELD(clkgen, WF_PAGE_SIZE);
    WF_UNMAP_FIELD(host, WF_PAGE_SIZE);
    WF_UNMAP_FIELD(bcron, WF_PAGE_SIZE);
    WF_UNMAP_FIELD(bus_cr, WF_PAGE_SIZE);
    WF_UNMAP_FIELD(odbg, WF_PAGE_SIZE);
    WF_UNMAP_FIELD(debug, WF_PAGE_SIZE);
    WF_UNMAP_FIELD(sysram, WF_SYSRAM_SIZE);
    WF_UNMAP_FIELD(sema, WF_SEMA_SIZE);
    WF_UNMAP_FIELD(therm, WF_PAGE_SIZE);
    WF_UNMAP_FIELD(afe, WF_PAGE_SIZE);
    WF_UNMAP_FIELD(rf_spi, WF_PAGE_SIZE);
    WF_UNMAP_FIELD(gpio, WF_PAGE_SIZE);
    WF_UNMAP_FIELD(iocfg_rt, WF_PAGE_SIZE);
    WF_UNMAP_FIELD(iocfg_rtt, WF_PAGE_SIZE);
    WF_UNMAP_FIELD(iocfg_tr, WF_PAGE_SIZE);
    WF_UNMAP_FIELD(srclken_rc, WF_PAGE_SIZE);
    WF_UNMAP_FIELD(pmif, WF_PAGE_SIZE);
    WF_UNMAP_FIELD(wf_dma, WF_PAGE_SIZE);
    WF_UNMAP_FIELD(wf_dmashdl, WF_PAGE_SIZE);
    WF_UNMAP_FIELD(wf_bus_cr, WF_PAGE_SIZE);
    WF_UNMAP_FIELD(wf_top_cfg, WF_PAGE_SIZE);
    WF_UNMAP_FIELD(wf_top_on, WF_PAGE_SIZE);
    WF_UNMAP_FIELD(wf_slp_on, WF_PAGE_SIZE);
    WF_UNMAP_FIELD(wf_ls, WF_PAGE_SIZE);
    WF_UNMAP_FIELD(wf_ap2wf, WF_AP2WF_WIN_SIZE);
    WF_UNMAP_FIELD(wf_emi, WF_EMI_MAP_SIZE);
    WF_UNMAP_FIELD(wf_hif_dma, WF_DMA_MAP_SIZE);
#undef WF_UNMAP_FIELD
}

static int wf_map_all(WIFI_RUN_CTX *c)
{
    struct map_item {
        const char *name;
        uint64_t pa;
        SIZE_T size;
        volatile void **slot;
    };
    struct map_item items[] = {
        { "SPM",        WF_PA_SPM,       WF_PAGE_SIZE,   &c->spm },
        { "INFRA_AO",   WF_PA_INFRA_AO,  WF_PAGE_SIZE,   &c->infra },
        { "TOP",        WF_PA_TOP,       WF_PAGE_SIZE,   &c->top },
        { "PMIF",       WF_PA_PMIF,      WF_PAGE_SIZE,   &c->pmif },
        { "RGU",        WF_PA_RGU,       WF_PAGE_SIZE,   &c->rgu },
        { "CFG_ON",     WF_PA_CFG_ON,    WF_PAGE_SIZE,   &c->cfg_on },
        { "WT_SLP",     WF_PA_WT_SLP,    WF_PAGE_SIZE,   &c->wt_slp },
        { "BCRON",      WF_PA_BCRON,     WF_PAGE_SIZE,   &c->bcron },
        { "CONN_CFG",   WF_PA_CONN_CFG,  WF_PAGE_SIZE,   &c->conn_cfg },
        { "CLKGEN",     WF_PA_CLKGEN,    WF_PAGE_SIZE,   &c->clkgen },
        { "DEBUG",      WF_PA_DEBUG,     WF_PAGE_SIZE,   &c->debug },
        { "THERM",      WF_PA_THERM,     WF_PAGE_SIZE,   &c->therm },
        { "AFE",        WF_PA_AFE,       WF_PAGE_SIZE,   &c->afe },
        { "RF_SPI",     WF_PA_RF_SPI,    WF_PAGE_SIZE,   &c->rf_spi },
        { "BUS_CR",     WF_PA_BUS_CR,    WF_PAGE_SIZE,   &c->bus_cr },
        { "ODBG",       WF_PA_ODBG,      WF_PAGE_SIZE,   &c->odbg },
        { "SYSRAM",     WF_PA_SYSRAM,    WF_SYSRAM_SIZE, &c->sysram },
        { "HOST",       WF_PA_HOST,      WF_PAGE_SIZE,   &c->host },
        { "SEMA",       WF_PA_SEMA,      WF_SEMA_SIZE,   &c->sema },
        { "GPIO",       WF_PA_GPIO,      WF_PAGE_SIZE,   &c->gpio },
        { "IOCFG_RT",   WF_PA_IOCFG_RT,  WF_PAGE_SIZE,   &c->iocfg_rt },
        { "IOCFG_RTT",  WF_PA_IOCFG_RTT, WF_PAGE_SIZE,   &c->iocfg_rtt },
        { "IOCFG_TR",   WF_PA_IOCFG_TR,  WF_PAGE_SIZE,   &c->iocfg_tr },
        { "SRCLKEN_RC", WF_PA_SRCLKEN_RC, WF_PAGE_SIZE,  &c->srclken_rc },
    };
    uint32_t i;

    for (i = 0; i < (uint32_t)(sizeof(items) / sizeof(items[0])); ++i) {
        *items[i].slot = wf_map_pa(items[i].pa, items[i].size);
        if (*items[i].slot == NULL) {
            wf_logf("mtkwifi: W1 MMIO map failed %s pa=%08x size=%08x",
                    items[i].name, (uint32_t)items[i].pa,
                    (uint32_t)items[i].size);
            wf_fail(c, MTK_WIFI_STAGE_MMAP, (uint32_t)items[i].pa);
            wf_unmap_all(c);
            return 0;
        }
    }
    wf_logf("mtkwifi: W1 MMIO map ok windows=%u", i);
    return 1;
}

/* ------------------------------------------------------------------------- */
/* PMIF SWINF3 read/write (single byte extended-long SPMI)                    */
/* ------------------------------------------------------------------------- */
static void wf_pmif_sync(WIFI_RUN_CTX *c)
{
    MTK_WIFI_W1_RESULT *r = c->res;

    r->pmif_status = c->pbus.last_error_status;
    r->pmif_error_stage = c->pbus.last_error_stage;
    r->pmif_tx_count = c->pbus.tx_count;
    r->pmif_last_sta = c->pbus.last_sta;
    r->pmif_last_cmd = c->pbus.last_cmd;
    if (c->pmif != NULL)
        r->pmif_swinf3_sta = mmio_read32(c->pmif, WF_PMIF_SWINF3_STA);
}

static void wf_pmif_set_error(WIFI_RUN_CTX *c, uint32_t status,
                              uint32_t stage, uint32_t sta)
{
    c->pbus.status = status;
    c->pbus.error_stage = stage;
    c->pbus.last_error_status = status;
    c->pbus.last_error_stage = stage;
    c->pbus.last_sta = sta;
    c->pbus.failed = 1;
}

static int wf_pmif_wait_idle(WIFI_RUN_CTX *c, uint32_t timeout_us,
                             uint32_t *last_out)
{
    uint32_t elapsed = 0;
    int ack_sent = 0;

    for (;;) {
        uint32_t sta = mmio_read32(c->pmif, WF_PMIF_SWINF3_STA);
        uint32_t fsm = (sta & WF_PMIF_FSM_MASK) >> WF_PMIF_FSM_SHIFT;
        c->pbus.last_sta = sta;
        if (last_out != NULL) *last_out = sta;

        if ((sta & WF_PMIF_STA_ERR) != 0) {
            c->pbus.status = WF_PMIF_E_NAK;
            return 0;
        }
        if (fsm == 0) return 1;
        if (fsm == 6 && !ack_sent) {
            /* Retire a stale valid word from a previous owner of SWINF3. */
            mmio_write32(c->pmif, WF_PMIF_SWINF3_RDY, 1U);
            ack_sent = 1;
            continue;
        }
        if (elapsed >= timeout_us) {
            c->pbus.status = (fsm == 6) ? WF_PMIF_E_STUCK : WF_PMIF_E_BUSY;
            return 0;
        }
        uint32_t d = WF_PMIF_POLL_US;
        if (d > timeout_us - elapsed) d = timeout_us - elapsed;
        wf_delay_us(d);
        elapsed += d;
    }
}

static int wf_pmif_wait_read_valid(WIFI_RUN_CTX *c, uint32_t timeout_us,
                                   uint32_t *last_out)
{
    uint32_t elapsed = 0;

    for (;;) {
        uint32_t sta = mmio_read32(c->pmif, WF_PMIF_SWINF3_STA);
        uint32_t fsm = (sta & WF_PMIF_FSM_MASK) >> WF_PMIF_FSM_SHIFT;
        c->pbus.last_sta = sta;
        if (last_out != NULL) *last_out = sta;

        if ((sta & WF_PMIF_STA_ERR) != 0) {
            c->pbus.status = WF_PMIF_E_NAK;
            return 0;
        }
        if (fsm == 6) return 1;
        if (elapsed >= timeout_us) {
            c->pbus.status = WF_PMIF_E_TIMEOUT;
            return 0;
        }
        uint32_t d = WF_PMIF_POLL_US;
        if (d > timeout_us - elapsed) d = timeout_us - elapsed;
        wf_delay_us(d);
        elapsed += d;
    }
}

static int wf_pmif_sid_supported(uint32_t sid)
{
    return sid == WF_SID_MT6363 || sid == WF_SID_MT6368 ||
           sid == WF_SID_MT6685;
}

static int wf_pmif_read8(WIFI_RUN_CTX *c, uint32_t sid, uint32_t addr,
                         uint8_t *out)
{
    uint32_t sta = 0xFFFFFFFFU;
    uint32_t data;
    uint32_t cmd;

    if (c->pmif == NULL || out == NULL || !wf_pmif_sid_supported(sid) ||
        addr > 0xFFFFU) {
        c->pbus.status = WF_PMIF_E_ARG;
        c->pbus.error_stage = 0;
        c->pbus.last_error_status = WF_PMIF_E_ARG;
        c->pbus.last_error_stage = 0;
        return 0;
    }
    if (c->pbus.failed) return 0;

    c->pbus.error_stage = 1;
    if (!wf_pmif_wait_idle(c, WF_PMIF_TIMEOUT_US, &sta)) {
        wf_pmif_set_error(c, c->pbus.status, 1, sta);
        return 0;
    }

    c->pbus.error_stage = 2;
    cmd = (WF_PMIF_CMD_EXT_LONG << 30) | (sid << 24) | addr;
    c->pbus.last_cmd = cmd;
    mmio_write32(c->pmif, WF_PMIF_SWINF3_ACC, cmd);

    c->pbus.error_stage = 3;
    if (!wf_pmif_wait_read_valid(c, WF_PMIF_TIMEOUT_US, &sta)) {
        wf_pmif_set_error(c, c->pbus.status, 3, sta);
        return 0;
    }

    c->pbus.error_stage = 4;
    data = mmio_read32(c->pmif, WF_PMIF_SWINF3_RDATA);

    c->pbus.error_stage = 5;
    mmio_write32(c->pmif, WF_PMIF_SWINF3_RDY, 1U);

    c->pbus.error_stage = 6;
    if (!wf_pmif_wait_idle(c, WF_PMIF_TIMEOUT_US, &sta)) {
        wf_pmif_set_error(c, c->pbus.status, 6, sta);
        return 0;
    }

    c->pbus.tx_count++;
    c->pbus.status = WF_PMIF_OK;
    c->pbus.error_stage = 0;
    *out = (uint8_t)(data & 0xFFU);
    return 1;
}

static int wf_pmif_write8(WIFI_RUN_CTX *c, uint32_t sid, uint32_t addr,
                          uint32_t value)
{
    uint32_t sta = 0xFFFFFFFFU;
    uint32_t cmd;

    if (c->pmif == NULL || !wf_pmif_sid_supported(sid) ||
        addr > 0xFFFFU || value > 0xFFU) {
        c->pbus.status = WF_PMIF_E_ARG;
        c->pbus.error_stage = 0;
        c->pbus.last_error_status = WF_PMIF_E_ARG;
        c->pbus.last_error_stage = 0;
        return 0;
    }
    if (c->pbus.failed) return 0;

    c->pbus.error_stage = 10;
    if (!wf_pmif_wait_idle(c, WF_PMIF_TIMEOUT_US, &sta)) {
        wf_pmif_set_error(c, c->pbus.status, 10, sta);
        return 0;
    }

    c->pbus.error_stage = 11;
    mmio_write32(c->pmif, WF_PMIF_SWINF3_WDATA, value);
    cmd = (WF_PMIF_CMD_EXT_LONG << 30) | WF_PMIF_CMD_WRITE |
          (sid << 24) | addr;
    c->pbus.last_cmd = cmd;
    mmio_write32(c->pmif, WF_PMIF_SWINF3_ACC, cmd);

    c->pbus.error_stage = 12;
    if (!wf_pmif_wait_idle(c, WF_PMIF_TIMEOUT_US, &sta)) {
        wf_pmif_set_error(c, c->pbus.status, 12, sta);
        return 0;
    }

    c->pbus.tx_count++;
    c->pbus.status = WF_PMIF_OK;
    c->pbus.error_stage = 0;
    return 1;
}

static int wf_pmif_update8(WIFI_RUN_CTX *c, uint32_t sid, uint32_t addr,
                           uint32_t mask, uint32_t value)
{
    uint8_t old = 0;
    uint8_t next;
    uint8_t verify = 0;
    uint8_t m8 = (uint8_t)(mask & 0xFFU);
    uint8_t v8 = (uint8_t)(value & 0xFFU);

    if (!wf_pmif_read8(c, sid, addr, &old)) return 0;
    next = (uint8_t)((old & (uint8_t)~m8) | (v8 & m8));
    if (next != old) {
        if (!wf_pmif_write8(c, sid, addr, (uint32_t)next)) return 0;
    }
    if (!wf_pmif_read8(c, sid, addr, &verify)) return 0;
    if ((verify & m8) != (next & m8)) {
        c->pbus.status = WF_PMIF_E_IO;
        c->pbus.error_stage = 13;
        c->pbus.last_error_status = WF_PMIF_E_IO;
        c->pbus.last_error_stage = 13;
        return 0;
    }
    return 1;
}

static int wf_pmif_probe(WIFI_RUN_CTX *c)
{
    MTK_WIFI_W1_RESULT *r = c->res;
    uint32_t init_done;
    uint32_t inf_en;
    uint32_t arb_en;
    uint32_t cmdissue_en;
    uint32_t sta;
    uint32_t bit = WF_PMIF_SWINF3_EN_BIT;
    uint8_t id63 = 0;
    uint8_t id68 = 0;

    if (c->pmif == NULL) {
        wf_fail(c, MTK_WIFI_STAGE_PMIF_PROBE, 0);
        return 0;
    }

    init_done = mmio_read32(c->pmif, WF_PMIF_INIT_DONE);
    inf_en = mmio_read32(c->pmif, WF_PMIF_INF_EN);
    arb_en = mmio_read32(c->pmif, WF_PMIF_ARB_EN);
    cmdissue_en = mmio_read32(c->pmif, WF_PMIF_CMDISSUE_EN);
    sta = mmio_read32(c->pmif, WF_PMIF_SWINF3_STA);
    r->pmif_init_done = init_done;
    r->pmif_inf_en = inf_en;
    r->pmif_arb_en = arb_en;
    r->pmif_cmdissue_en = cmdissue_en;
    r->pmif_swinf3_sta = sta;

    wf_logf("mtkwifi: PMIF pre init_done=%08x inf_en=%08x arb_en=%08x cmdissue=%08x swinf3_sta=%08x",
            init_done, inf_en, arb_en, cmdissue_en, sta);

    if ((init_done & 0x00000001U) == 0U && (init_done & 0x00008000U) == 0U) {
        wf_logf("mtkwifi: PMIF not initialized (init_done=%08x)", init_done);
        c->pbus.last_error_status = WF_PMIF_E_INIT;
        c->pbus.last_error_stage = 0;
        wf_fail(c, MTK_WIFI_STAGE_PMIF_PROBE, 1);
        return 0;
    }
    if ((cmdissue_en & 1U) == 0U) {
        /* Global command issue is required; preserve all other bits. */
        mmio_write32(c->pmif, WF_PMIF_CMDISSUE_EN, cmdissue_en | 1U);
        cmdissue_en = mmio_read32(c->pmif, WF_PMIF_CMDISSUE_EN);
        r->pmif_cmdissue_en = cmdissue_en;
        wf_logf("mtkwifi: PMIF CMDISSUE enabled=%08x", cmdissue_en);
        if ((cmdissue_en & 1U) == 0U) {
            c->pbus.last_error_status = WF_PMIF_E_INIT;
            c->pbus.last_error_stage = 0;
            wf_fail(c, MTK_WIFI_STAGE_PMIF_PROBE, 2);
            return 0;
        }
    }

    c->pbus.channel_initial = (((inf_en & bit) != 0U) &&
                               ((arb_en & bit) != 0U)) ? 1U : 0U;
    r->pmif_channel_initial = c->pbus.channel_initial;
    if (((inf_en & bit) == 0U) || ((arb_en & bit) == 0U)) {
        wf_logf("mtkwifi: PMIF enabling SWINF3 channel bit13 (inf_en=%08x arb_en=%08x)",
                inf_en, arb_en);
        if ((inf_en & bit) == 0U) {
            mmio_write32(c->pmif, WF_PMIF_INF_EN, inf_en | bit);
            inf_en = mmio_read32(c->pmif, WF_PMIF_INF_EN);
        }
        if ((arb_en & bit) == 0U) {
            mmio_write32(c->pmif, WF_PMIF_ARB_EN, arb_en | bit);
            arb_en = mmio_read32(c->pmif, WF_PMIF_ARB_EN);
        }
        r->pmif_inf_en = inf_en;
        r->pmif_arb_en = arb_en;
        if (((inf_en & bit) == 0U) || ((arb_en & bit) == 0U)) {
            wf_logf("mtkwifi: PMIF SWINF3 enable failed inf_en=%08x arb_en=%08x",
                    inf_en, arb_en);
            c->pbus.last_error_status = WF_PMIF_E_DISABLED;
            c->pbus.last_error_stage = 0;
            wf_fail(c, MTK_WIFI_STAGE_PMIF_PROBE, 3);
            return 0;
        }
    }
    c->pbus.channel_enabled = 1;
    r->pmif_channel_enabled = 1;

    if (!wf_pmif_wait_idle(c, WF_PMIF_TIMEOUT_US, &sta)) {
        wf_logf("mtkwifi: PMIF SWINF3 initial idle failed sta=%08x status=%u stage=%u",
                sta, c->pbus.status, c->pbus.error_stage);
        wf_pmif_set_error(c, c->pbus.status, 0, sta);
        wf_fail(c, MTK_WIFI_STAGE_PMIF_PROBE, 4);
        return 0;
    }
    wf_logf("mtkwifi: PMIF SWINF3 idle ok sta=%08x channel_initial=%u",
            c->pbus.last_sta, c->pbus.channel_initial);

    if (!wf_pmif_read8(c, WF_SID_MT6363, 0x0009U, &id63) ||
        !wf_pmif_read8(c, WF_SID_MT6368, 0x0009U, &id68)) {
        wf_logf("mtkwifi: PMIF SWINF3 HWCID read failed status=%u stage=%u sta=%08x",
                c->pbus.last_error_status, c->pbus.last_error_stage,
                c->pbus.last_sta);
        wf_fail(c, MTK_WIFI_STAGE_PMIF_PROBE, 5);
        return 0;
    }
    r->pmif_hwcid63 = id63;
    r->pmif_hwcid68 = id68;
    r->pmif_hwcid_ok = (id63 == 0x63U && id68 == 0x68U) ? 1U : 0U;
    wf_logf("mtkwifi: PMIF SWINF3 HWCID sid4=%02x sid5=%02x ok=%u tx=%u",
            id63, id68, r->pmif_hwcid_ok, c->pbus.tx_count);
    if (r->pmif_hwcid_ok == 0U) {
        wf_fail(c, MTK_WIFI_STAGE_PMIF_PROBE, 6);
        return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------------- */
/* CONN power / protection / clock                                            */
/* ------------------------------------------------------------------------- */
static void wf_power_snapshot(WIFI_RUN_CTX *c, const char *stage)
{
    uint32_t conn = wf_rd(c->spm, WF_SPM_POWER_STATUS);
    uint32_t mcu0 = wf_rd(c->infra, WF_INFRA_PROT_BANK2);
    uint32_t mcu1 = wf_rd(c->infra, WF_INFRA_PROT_BANK2 + 0x0CU);
    uint32_t infra1 = wf_rd(c->infra, WF_INFRA_PROT_BANK1);
    uint32_t infra1r = wf_rd(c->infra, WF_INFRA_PROT_BANK1 + 0x0CU);
    uint32_t infra0 = wf_rd(c->infra, WF_INFRA_PROT_BANK0);
    uint32_t infra0r = wf_rd(c->infra, WF_INFRA_PROT_BANK0 + 0x0CU);
    uint32_t clk = wf_rd(c->top, WF_TOP_CLK_SEL);
    uint32_t en = wf_rd(c->spm, WF_SPM_ENABLE_OFS);

    wf_logf("mtkwifi: W1 %s CONN=%08x MCU=%08x/%08x INFRA1=%08x/%08x INFRA0=%08x/%08x CLK20=%08x SPM_EN=%08x",
            stage, conn, mcu0, mcu1, infra1, infra1r, infra0, infra0r,
            clk, en);
}

static int wf_power_bits(WIFI_RUN_CTX *c, uint32_t clear, uint32_t set)
{
    uint32_t value = wf_rd(c->spm, WF_SPM_POWER_STATUS);
    if (value == 0xFFFFFFFFU) {
        wf_logf("mtkwifi: W1 power_bits invalid read SPM+E04");
        return 0;
    }
    wf_wr(c->spm, WF_SPM_POWER_STATUS, (value & ~clear) | set);
    return 1;
}

static int wf_protect(WIFI_RUN_CTX *c, uint32_t bank, uint32_t mask,
                      int enable)
{
    uint32_t actual = 0;

    /* SET/CLR aliases touch only CONN's bits; never RMW shared protection. */
    wf_wr(c->infra, bank + (enable ? 4U : 8U), mask);

    /* MT6895 POS does not wait for CONN2AP clear RDY; scpsys uses BUS_PROT_IGN.
     * Confirm the request bit cleared in the status register instead. */
    if (!enable &&
        ((bank == WF_INFRA_PROT_BANK2 && mask == 2U) ||
         (bank == WF_INFRA_PROT_BANK0 && mask == (1U << 8)))) {
        if (!wf_wait_mask(c->infra, bank, mask, 0U, WF_WAIT_TIMEOUT_US,
                          WF_WAIT_STEP_US, &actual)) {
            wf_logf("mtkwifi: W1 protection clear request timeout bank=%03x mask=%08x actual=%08x",
                    bank, mask, actual);
            return 0;
        }
        wf_logf("mtkwifi: W1 CONN2AP CLR request confirmed bank=%03x mask=%08x RDY=%08x (no clear ACK in MT6895 ABI)",
                bank, mask, wf_rd(c->infra, bank + 12U));
        return 1;
    }

    if (!wf_wait_mask(c->infra, bank + 12U, mask, enable ? mask : 0U,
                      WF_WAIT_TIMEOUT_US, WF_WAIT_STEP_US, &actual)) {
        wf_logf("mtkwifi: W1 protection wait failed bank=%03x mask=%08x wanted=%08x actual=%08x",
                bank, mask, enable ? mask : 0U, actual);
        return 0;
    }
    return 1;
}

static int wf_clock(WIFI_RUN_CTX *c, uint32_t selection)
{
    uint32_t actual = 0;

    wf_wr(c->top, WF_TOP_CLK_GATE, 15U);
    wf_wr(c->top, WF_TOP_CLK_SRC_SEL, selection);
    wf_wr(c->top, WF_TOP_CONN_CG, 1U << 18);
    if (!wf_wait_mask(c->top, WF_TOP_CLK_SEL, 15U, selection,
                      WF_WAIT_TIMEOUT_US, WF_WAIT_STEP_US, &actual)) {
        wf_logf("mtkwifi: W1 TOP clock wait failed selection=%u actual=%08x",
                selection, actual);
        return 0;
    }
    return 1;
}

static int wf_hold_protection(WIFI_RUN_CTX *c)
{
    return wf_protect(c, WF_INFRA_PROT_BANK1, 1U << 12, 1) &&
           wf_protect(c, WF_INFRA_PROT_BANK2, 1U, 1) &&
           wf_protect(c, WF_INFRA_PROT_BANK2, 2U, 1) &&
           wf_protect(c, WF_INFRA_PROT_BANK0, 1U << 8, 1);
}

static void wf_request_protection(WIFI_RUN_CTX *c)
{
    /* Stage all requests before power; confirm RDY only when the bus clock
     * and reset are available. No CONN MMIO is permitted in between. */
    wf_wr(c->infra, WF_INFRA_PROT_BANK1 + 4U, 1U << 12);
    wf_wr(c->infra, WF_INFRA_PROT_BANK2 + 4U, 1U);
    wf_wr(c->infra, WF_INFRA_PROT_BANK2 + 4U, 2U);
    wf_wr(c->infra, WF_INFRA_PROT_BANK0 + 4U, 1U << 8);
}

static int wf_conn_ready(WIFI_RUN_CTX *c)
{
    uint32_t conn = wf_rd(c->spm, WF_SPM_POWER_STATUS);
    uint32_t infra1 = wf_rd(c->infra, WF_INFRA_PROT_BANK2 + 0x0CU);
    uint32_t infra0 = wf_rd(c->infra, WF_INFRA_PROT_BANK1 + 0x0CU);
    uint32_t clk = wf_rd(c->top, WF_TOP_CLK_SEL);

    return ((conn & WF_CONN_READY_MASK) == WF_CONN_READY_POWER) &&
           ((infra1 & 1U) == 0U) &&
           ((infra0 & (1U << 12)) == 0U) &&
           ((clk & 15U) == 1U);
}

static int wf_power_on(WIFI_RUN_CTX *c)
{
    WIFI_POWER *p = &c->pp;
    MTK_WIFI_W1_RESULT *r = c->res;
    static const uint32_t protection_offsets[6] = {
        WF_INFRA_PROT_BANK2, WF_INFRA_PROT_BANK2 + 0x0CU,
        WF_INFRA_PROT_BANK1, WF_INFRA_PROT_BANK1 + 0x0CU,
        WF_INFRA_PROT_BANK0, WF_INFRA_PROT_BANK0 + 0x0CU
    };
    uint32_t i;
    uint32_t mfg1;
    uint32_t v = 0;

    p->initial_power = wf_rd(c->spm, WF_SPM_POWER_STATUS);
    p->initial_enable = wf_rd(c->spm, WF_SPM_ENABLE_OFS);
    p->initial_clock = wf_rd(c->top, WF_TOP_CLK_SEL);
    r->conn_initial_power = p->initial_power;
    r->conn_initial_enable = p->initial_enable;
    r->conn_initial_clock = p->initial_clock;
    wf_power_snapshot(c, "baseline");

    for (i = 0; i < 6U; ++i) {
        if (wf_rd(c->infra, protection_offsets[i]) == 0xFFFFFFFFU) {
            wf_logf("mtkwifi: W1 invalid AO protection read off=%03x",
                    protection_offsets[i]);
            wf_fail(c, MTK_WIFI_STAGE_PREFLIGHT, protection_offsets[i]);
            return 0;
        }
    }

    mfg1 = wf_rd(c->spm, WF_SPM_MFG1_STATUS);
    if (p->initial_power == 0xFFFFFFFFU ||
        p->initial_enable == 0xFFFFFFFFU ||
        p->initial_clock == 0xFFFFFFFFU) {
        wf_logf("mtkwifi: W1 initial power read failed CONN=%08x MFG1=%08x EN=%08x CLK=%08x",
                p->initial_power, mfg1, p->initial_enable, p->initial_clock);
        wf_fail(c, MTK_WIFI_STAGE_PREFLIGHT, 1);
        return 0;
    }

    if ((p->initial_power & WF_CONN_READY_MASK) != WF_CONN_IDLE_POWER) {
        wf_logf("mtkwifi: W1 initial power ownership gate rejected CONN=%08x MFG1=%08x EN=%08x CLK=%08x (expected idle CONN & mask = 0x12)",
                p->initial_power, mfg1, p->initial_enable, p->initial_clock);
        wf_fail(c, MTK_WIFI_STAGE_OWNERSHIP, p->initial_power);
        return 0;
    }
    if ((mfg1 & 0xC0000000U) != 0U) {
        wf_logf("mtkwifi: W1 persistent GPU owner MFG1=%08x; CONN idle, continuing",
                mfg1);
    }

    wf_request_protection(c);
    wf_power_snapshot(c, "pre-power-protection-requested");

    p->touched = 1;
    wf_wr(c->spm, WF_SPM_ENABLE_OFS,
          0x0B160000U | (p->initial_enable & 0xFFFFU) | 1U);
    if (!wf_wait_mask(c->spm, WF_SPM_ENABLE_OFS, 1U, 1U,
                      WF_WAIT_TIMEOUT_US, WF_WAIT_STEP_US, &v)) {
        wf_logf("mtkwifi: W1 SPM enable timeout SPM+0=%08x", v);
        wf_fail(c, MTK_WIFI_STAGE_SPM_ENABLE, v);
        return 0;
    }

    if (!wf_power_bits(c, 0U, 4U)) {
        wf_fail(c, MTK_WIFI_STAGE_POWER_ON, 1);
        return 0;
    }
    if (!wf_wait_mask(c->spm, WF_SPM_POWER_STATUS, 1U << 30, 1U << 30,
                      WF_WAIT_TIMEOUT_US, WF_WAIT_STEP_US, &v)) {
        wf_logf("mtkwifi: W1 primary power ACK timeout E04=%08x", v);
        wf_fail(c, MTK_WIFI_STAGE_POWER_ON, 2);
        return 0;
    }

    if (!wf_power_bits(c, 0U, 8U)) {
        wf_fail(c, MTK_WIFI_STAGE_POWER_ON, 3);
        return 0;
    }
    if (!wf_wait_mask(c->spm, WF_SPM_POWER_STATUS, 0xC0000000U, 0xC0000000U,
                      WF_WAIT_TIMEOUT_US, WF_WAIT_STEP_US, &v)) {
        wf_logf("mtkwifi: W1 secondary power ACK timeout E04=%08x", v);
        wf_fail(c, MTK_WIFI_STAGE_POWER_ON, 4);
        return 0;
    }
    if (!wf_power_bits(c, 16U, 0U)) {
        wf_fail(c, MTK_WIFI_STAGE_POWER_ON, 5);
        return 0;
    }
    wf_delay_us(1);
    if (!wf_power_bits(c, 2U, 0U) ||
        !wf_power_bits(c, 0U, 1U) ||
        !wf_wait_mask(c->spm, WF_SPM_POWER_STATUS, WF_CONN_READY_MASK,
                      WF_CONN_READY_POWER, WF_WAIT_TIMEOUT_US,
                      WF_WAIT_STEP_US, &v)) {
        wf_logf("mtkwifi: W1 CONN power ACK timeout E04=%08x", v);
        wf_fail(c, MTK_WIFI_STAGE_POWER_ON, 6);
        return 0;
    }
    wf_delay_us(500);

    if (!wf_hold_protection(c)) {
        wf_fail(c, MTK_WIFI_STAGE_PROTECTION, 1);
        return 0;
    }
    wf_power_snapshot(c, "powered-protected");

    if (!wf_protect(c, WF_INFRA_PROT_BANK2, 1U, 0) ||
        !wf_protect(c, WF_INFRA_PROT_BANK1, 1U << 12, 0) ||
        !wf_protect(c, WF_INFRA_PROT_BANK0, 1U << 8, 0) ||
        !wf_protect(c, WF_INFRA_PROT_BANK2, 2U, 0)) {
        wf_fail(c, MTK_WIFI_STAGE_PROTECTION, 2);
        return 0;
    }
    wf_delay_us(5000);

    p->clock_touched = 1;
    if (!wf_clock(c, 1U)) {
        wf_fail(c, MTK_WIFI_STAGE_CLOCK, 1);
        return 0;
    }
    wf_power_snapshot(c, "powered");

    r->conn_powered_status = wf_rd(c->spm, WF_SPM_POWER_STATUS);
    c->conn_powered_status = r->conn_powered_status;
    int pass = ((r->conn_powered_status & WF_CONN_READY_MASK) ==
                WF_CONN_READY_POWER);
    wf_logf("mtkwifi: W1 power ACK/clock/reset/protection %s",
            pass ? "PASS" : "FAIL");
    if (!pass) {
        wf_fail(c, MTK_WIFI_STAGE_POWER_ON, 9);
        return 0;
    }
    return 1;
}

static int wf_identify(WIFI_RUN_CTX *c)
{
    MTK_WIFI_W1_RESULT *r = c->res;
    uint32_t clocks = 0;
    uint32_t irq = 0;
    uint32_t ip = 0;
    uint32_t i;

    if (!wf_conn_ready(c)) {
        wf_fail(c, MTK_WIFI_STAGE_IDENTIFY, 1);
        return 0;
    }

    for (i = 0; i < 4U; ++i) {
        if (!wf_conn_ready(c)) {
            wf_fail(c, MTK_WIFI_STAGE_IDENTIFY, 2);
            return 0;
        }
        uint32_t v = wf_rd(c->debug, 0x000U);
        if (v == 0xFFFFFFFFU) {
            wf_fail(c, MTK_WIFI_STAGE_IDENTIFY, 3);
            return 0;
        }
        wf_wr(c->debug, 0x000U, v | 1U);
        wf_delay_us(20);
        if (!wf_conn_ready(c)) {
            wf_fail(c, MTK_WIFI_STAGE_IDENTIFY, 4);
            return 0;
        }
        clocks = wf_rd(c->debug, 0x000U);
        if (clocks != 0xFFFFFFFFU && (clocks & 6U) == 6U) break;
        wf_delay_us(1000);
    }
    c->clock_det = clocks;
    r->clock_detector = clocks;
    wf_logf("mtkwifi: W1 clock detector=%08x bus=%u osc=%u",
            clocks, (clocks >> 1) & 1U, (clocks >> 2) & 1U);
    if (clocks == 0xFFFFFFFFU || (clocks & 6U) != 6U) {
        wf_fail(c, MTK_WIFI_STAGE_IDENTIFY, 5);
        return 0;
    }

    if (!wf_conn_ready(c)) {
        wf_fail(c, MTK_WIFI_STAGE_IDENTIFY, 6);
        return 0;
    }
    irq = wf_rd(c->debug, 0x400U);
    c->bus_irq = irq;
    r->bus_timeout_irq = irq;
    if (irq == 0xFFFFFFFFU || (irq & 7U) != 0U) {
        wf_logf("mtkwifi: W1 bus timeout IRQ=%08x; IP access skipped", irq);
        wf_fail(c, MTK_WIFI_STAGE_IDENTIFY, 7);
        return 0;
    }
    if (!wf_conn_ready(c)) {
        wf_fail(c, MTK_WIFI_STAGE_IDENTIFY, 8);
        return 0;
    }

    for (i = 0; i < 11U; ++i) {
        if (!wf_conn_ready(c)) {
            wf_fail(c, MTK_WIFI_STAGE_IDENTIFY, 9);
            return 0;
        }
        ip = wf_rd(c->conn_cfg, 0x000U);
        if (ip == 0x02050100U) break;
        if (ip == 0xFFFFFFFFU) break;
        wf_delay_us(1000);
    }
    c->conn_ip = ip;
    r->conn_ip = ip;
    r->conn_ip_ok = (ip == 0x02050100U) ? 1U : 0U;
    wf_logf("mtkwifi: W1 CONN IP=%08x expected=02050100 %s at=18011000; no firmware/RF",
            ip, (ip == 0x02050100U) ? "PASS" : "FAIL");
    if (ip != 0x02050100U) {
        wf_fail(c, MTK_WIFI_STAGE_IDENTIFY, 10);
        return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------------- */
/* D-die cfg / POS3 / WT_SLP                                                  */
/* ------------------------------------------------------------------------- */
static int wf_d_die_cfg(WIFI_RUN_CTX *c)
{
    MTK_WIFI_W1_RESULT *r = c->res;
    uint32_t wf;
    uint32_t bt;
    uint32_t wf_reset;
    uint32_t bt_reset;
    uint32_t pdn;
    uint32_t slp;
    uint32_t efuse;
    uint32_t off;
    int ok;

    wf = wf_rd(c->rgu, 0x010U);
    bt = wf_rd(c->rgu, 0x020U);
    wf_reset = wf_rd(c->rgu, 0x120U);
    bt_reset = wf_rd(c->rgu, 0x124U);
    if (wf == 0xFFFFFFFFU || bt == 0xFFFFFFFFU ||
        wf_reset == 0xFFFFFFFFU || bt_reset == 0xFFFFFFFFU ||
        ((wf | bt) & 128U) != 0U || ((wf_reset | bt_reset) & 1U) != 0U) {
        wf_logf("mtkwifi: W1 D_DIE_CFG rejected active WFSYS/BGF wf=%08x bt=%08x reset=%08x/%08x; shared RAM retained",
                wf, bt, wf_reset, bt_reset);
        wf_fail(c, MTK_WIFI_STAGE_D_DIE_CFG, 1);
        return 0;
    }

    pdn = wf_rd(c->rgu, 0x050U);
    slp = wf_rd(c->rgu, 0x054U);
    wf_wr(c->rgu, 0x050U, 0U);
    wf_wr(c->rgu, 0x054U, 3U);
    wf_wr(c->rgu, 0x070U, 0U);
    wf_wr(c->rgu, 0x074U, 1U);

    for (off = 0; off < WF_SYSRAM_SIZE; off += 4U) {
        wf_wr(c->sysram, off, 0U);
    }
    wf_wr(c->bus_cr, 0x070U, 0x04000000U);
    wf_wr(c->bus_cr, 0x074U, 0x43FFFFFFU);

    efuse = wf_rd(c->conn_cfg, 0x020U);
    if (efuse == 0xFFFFFFFFU) {
        wf_logf("mtkwifi: W1 D_DIE_CFG efuse read invalid");
        wf_fail(c, MTK_WIFI_STAGE_D_DIE_CFG, 2);
        return 0;
    }
    wf_wr(c->sysram, WF_ADIE_D_DIE_EFUSE_OFS, efuse);
    c->d_die_efuse = efuse;
    r->d_die_efuse = efuse;

    ok = (wf_rd(c->sysram, WF_ADIE_RADIO_OFS) == 0U) &&
         (wf_rd(c->sysram, WF_ADIE_D_DIE_EFUSE_OFS) == efuse) &&
         (wf_rd(c->bus_cr, 0x070U) == 0x04000000U) &&
         (wf_rd(c->bus_cr, 0x074U) == 0x43FFFFFFU) &&
         (wf_rd(c->rgu, 0x050U) == 0U) &&
         (wf_rd(c->rgu, 0x054U) == 3U) &&
         (wf_rd(c->rgu, 0x070U) == 0U) &&
         (wf_rd(c->rgu, 0x074U) == 1U);
    r->d_die_cfg_ok = ok ? 1U : 0U;
    wf_logf("mtkwifi: W1 D_DIE_CFG sysram %08x/%08x -> %08x/%08x coext %08x/%08x",
            pdn, slp, wf_rd(c->rgu, 0x050U), wf_rd(c->rgu, 0x054U),
            wf_rd(c->rgu, 0x070U), wf_rd(c->rgu, 0x074U));
    wf_logf("mtkwifi: W1 D_DIE_CFG shared-ram-reset=%d bytes=%u efuse=%08x",
            ok, (uint32_t)WF_SYSRAM_SIZE, efuse);
    if (!ok) {
        wf_fail(c, MTK_WIFI_STAGE_D_DIE_CFG, 3);
        return 0;
    }
    return 1;
}

static int wf_conn_pos3(WIFI_RUN_CTX *c)
{
    uint32_t r0 = wf_rd(c->rgu, 0x010U);
    uint32_t r2 = wf_rd(c->rgu, 0x020U);
    uint32_t ctl;
    uint32_t spi;
    uint32_t wake;
    int ok;

    wf_rmw(c->rgu, 0x020U, 0xFFFF0040U, 0x42540000U);
    wf_rmw(c->rgu, 0x010U, 0xFFFF0040U, 0x57460000U);
    wf_wr(c->conn_cfg, 0x100U, wf_rd(c->conn_cfg, 0x100U) | (1U << 18));
    wf_rmw(c->conn_cfg, 0x100U, 0x00007FF0U, 0x00003FF0U);
    wf_wr(c->conn_cfg, 0x100U, wf_rd(c->conn_cfg, 0x100U) | (1U << 15));
    wf_wr(c->bcron, 0x110U, wf_rd(c->bcron, 0x110U) | (1U << 14));
    wf_wr(c->bcron, 0x110U, wf_rd(c->bcron, 0x110U) | (1U << 16));
    wf_wr(c->bcron, 0x104U, wf_rd(c->bcron, 0x104U) | (1U << 14));
    wf_wr(c->bcron, 0x104U, wf_rd(c->bcron, 0x104U) | (1U << 16));
    wf_rmw(c->bus_cr, 0x374U, 0x00000C63U, 0x00000C63U);
    wf_rmw(c->bus_cr, 0x024U, 0x000007F8U, 0x00000110U);
    wf_wr(c->bus_cr, 0x024U, wf_rd(c->bus_cr, 0x024U) | 1U);
    wf_rmw(c->bcron, 0x038U, 0x000007F8U, 0x00000188U);
    wf_wr(c->bcron, 0x038U, wf_rd(c->bcron, 0x038U) | 1U);
    wf_rmw(c->bcron, 0x024U, 0x000007F8U, 0x00000498U);
    wf_wr(c->bcron, 0x024U, wf_rd(c->bcron, 0x024U) | 1U);
    wf_wr(c->odbg, 0x000U, wf_rd(c->odbg, 0x000U) | (1U << 9));
    wf_rmw(c->odbg, 0x000U, 0xFFFF0000U, 0x07F40000U);
    wf_wr(c->odbg, 0x000U, wf_rd(c->odbg, 0x000U) | (1U << 2));
    wf_wr(c->odbg, 0x000U, wf_rd(c->odbg, 0x000U) | (1U << 3));
    wf_wr(c->odbg, 0x000U, wf_rd(c->odbg, 0x000U) | (1U << 4));
    wf_wr(c->odbg, 0x000U, wf_rd(c->odbg, 0x000U) & ~(1U << 9));
    wf_wr(c->clkgen, 0x000U, wf_rd(c->clkgen, 0x000U) | 1U);
    wf_wr(c->clkgen, 0x004U, wf_rd(c->clkgen, 0x004U) | 1U);
    wf_wr(c->clkgen, 0x008U, wf_rd(c->clkgen, 0x008U) | 1U);
    wf_wr(c->clkgen, 0x00CU, wf_rd(c->clkgen, 0x00CU) | 1U);
    wf_wr(c->clkgen, 0x038U, wf_rd(c->clkgen, 0x038U) & ~(1U << 7));
    wf_wr(c->clkgen, 0x038U, wf_rd(c->clkgen, 0x038U) | (1U << 6));
    wf_wr(c->clkgen, 0x038U, wf_rd(c->clkgen, 0x038U) | (1U << 4));
    wf_wr(c->host, 0x380U, wf_rd(c->host, 0x380U) | (1U << 31));
    wf_wr(c->host, 0x380U, wf_rd(c->host, 0x380U) | 1U);
    wf_wr(c->clkgen, 0x060U, 0xFFFFFFFFU);
    wf_rmw(c->clkgen, 0x070U, 0x0000FFFFU, 0x0000FFFFU);
    wf_wr(c->clkgen, 0x050U, wf_rd(c->clkgen, 0x050U) & ~1U);

    wf_logf("mtkwifi: W1 POS3 rgu %08x/%08x->%08x/%08x cfg100=%08x cg60=%08x host380=%08x",
            r0, r2, wf_rd(c->rgu, 0x010U), wf_rd(c->rgu, 0x020U),
            wf_rd(c->conn_cfg, 0x100U), wf_rd(c->clkgen, 0x060U),
            wf_rd(c->host, 0x380U));

    ctl = wf_rd(c->conn_cfg, 0x100U);
    spi = wf_rd(c->clkgen, 0x038U);
    wake = wf_rd(c->host, 0x380U);
    ok = ctl != 0xFFFFFFFFU && spi != 0xFFFFFFFFU && wake != 0xFFFFFFFFU &&
         (ctl & 0x0004FFF0U) == 0x0004BFF0U &&
         (spi & 0xD0U) == 0x50U &&
         (wake & 0x80000001U) == 0x80000001U &&
         wf_rd(c->clkgen, 0x060U) == 0xFFFFFFFFU &&
         wf_rd(c->clkgen, 0x070U) == 0x0000FFFFU;
    c->res->pos3_ok = ok ? 1U : 0U;
    if (!ok) {
        wf_logf("mtkwifi: W1 POS3 verify failed ctl=%08x spi=%08x wake=%08x cg70=%08x",
                ctl, spi, wake, wf_rd(c->clkgen, 0x070U));
        wf_fail(c, MTK_WIFI_STAGE_POS3, 1);
        return 0;
    }
    return 1;
}

static int wf_wt_slp_adie_cfg(WIFI_RUN_CTX *c)
{
    static const struct {
        uint32_t off;
        uint32_t mask;
        uint32_t value;
    } wb[] = {
        { 0x070U, 0x0FFF0FFFU, 0x0AF40A04U }, /* WB_WF_CK_ADDR   */
        { 0x074U, 0x0FFF0FFFU, 0x00A00090U }, /* WB_WF_WAKE_ADDR */
        { 0x078U, 0x0FFF0FFFU, 0x009C008CU }, /* WB_WF_ZPS_ADDR  */
        { 0x07CU, 0x00000FFFU, 0x00000A08U }, /* WB_BT_CK_ADDR   */
        { 0x080U, 0x00000FFFU, 0x00000094U }, /* WB_BT_WAKE_ADDR */
        { 0x084U, 0x00000FFFU, 0x00000A00U }, /* WB_TOP_CK_ADDR  */
        { 0x088U, 0x0FFF0FFFU, 0x0AFC0A0CU }, /* WB_GPS_CK_ADDR  */
        { 0x08CU, 0x00000FFFU, 0x000000F0U }, /* WB_WF_B0_CMD    */
        { 0x090U, 0x00000FFFU, 0x000000F4U }, /* WB_WF_B1_CMD    */
        { 0x094U, 0x00000FFFU, 0x000000FCU }, /* WB_GPS_RFBUF    */
        { 0x098U, 0x00000FFFU, 0x000000F8U }, /* WB_GPS_L5_EN    */
    };
    uint32_t i;

    for (i = 0; i < (uint32_t)(sizeof(wb) / sizeof(wb[0])); ++i) {
        uint32_t value;
        wf_rmw(c->wt_slp, wb[i].off, wb[i].mask, wb[i].value);
        value = wf_rd(c->wt_slp, wb[i].off);
        if (value == 0xFFFFFFFFU || (value & wb[i].mask) != wb[i].value) {
            wf_logf("mtkwifi: W1 WT_SLP verify failed off=%03x mask=%08x want=%08x actual=%08x",
                    wb[i].off, wb[i].mask, wb[i].value, value);
            wf_fail(c, MTK_WIFI_STAGE_WT_SLP, i + 1U);
            return 0;
        }
    }
    c->res->wt_slp_ok = 1U;
    wf_logf("mtkwifi: W1 WT_SLP wb070=%08x wb084=%08x wb098=%08x",
            wf_rd(c->wt_slp, 0x070U), wf_rd(c->wt_slp, 0x084U),
            wf_rd(c->wt_slp, 0x098U));
    return 1;
}

/* ------------------------------------------------------------------------- */
/* A-die RFSPI / supplies / prep                                              */
/* ------------------------------------------------------------------------- */
static int wf_sema_take(WIFI_RUN_CTX *c)
{
    uint32_t i;
    for (i = 0; i < 1000U; ++i) {
        uint32_t value = wf_rd(c->sema, WF_ADIE_SEMA_STA_OFS);
        if (value == 0xFFFFFFFFU) return 0;
        if ((value & 1U) != 0U) return 1;
        wf_delay_us(10);
    }
    wf_logf("mtkwifi: W1 ADIE full RFSPI sema timeout");
    return 0;
}

static void wf_sema_give(WIFI_RUN_CTX *c)
{
    wf_wr(c->sema, WF_ADIE_SEMA_REL_OFS, 1U);
    wf_delay_us(2);
}

static int wf_rfspi_wait(WIFI_RUN_CTX *c)
{
    uint32_t i;
    for (i = 0; i < 100U; ++i) {
        uint32_t value = wf_rd(c->rf_spi, 0x000U);
        if (value == 0xFFFFFFFFU) return 0;
        if ((value & (1U << 5)) == 0U) return 1;
        wf_delay_us(50);
    }
    return 0;
}

static int wf_rfspi_write(WIFI_RUN_CTX *c, uint32_t address, uint32_t value)
{
    if (!wf_rfspi_wait(c)) return 0;
    wf_wr(c->rf_spi, 0x050U, 0x0000A000U | (address & 0x0FFFU));
    wf_wr(c->rf_spi, 0x054U, value);
    wf_delay_us(1);
    return wf_rfspi_wait(c);
}

static int wf_rfspi_read(WIFI_RUN_CTX *c, uint32_t address, uint32_t *value)
{
    if (!wf_rfspi_wait(c)) return 0;
    wf_wr(c->rf_spi, 0x050U, 0x0000B000U | (address & 0x0FFFU));
    wf_wr(c->rf_spi, 0x054U, 0U);
    wf_delay_us(1);
    if (!wf_rfspi_wait(c)) return 0;
    *value = wf_rd(c->rf_spi, 0x058U);
    return 1;
}

static int wf_rfspi_write_range(WIFI_RUN_CTX *c, uint32_t address,
                                uint32_t source, uint32_t reg_ofs,
                                uint32_t value_ofs, uint32_t width)
{
    uint32_t current = 0;
    uint32_t mask;
    uint32_t field;

    if (width == 0U || width >= 32U ||
        !wf_rfspi_read(c, address, &current)) {
        return 0;
    }
    mask = ((1U << width) - 1U) << reg_ofs;
    field = ((source >> value_ofs) & ((1U << width) - 1U)) << reg_ofs;
    return wf_rfspi_write(c, address, (current & ~mask) | field);
}

static int wf_adie_supplies_restore(WIFI_RUN_CTX *c)
{
    MTK_WIFI_W1_RESULT *r = c->res;
    int ok = 1;
    int i;

    if (!c->adie_supplies_owned) {
        r->ldo_restore_ok = 1U;
        return 1;
    }
    for (i = (int)MTK_WIFI_LDO_FIELD_COUNT - 1; i >= 0; --i) {
        WIFI_SUPPLY_FIELD *f = &c->supplies[i];
        uint8_t value = 0;
        if (!f->touched) continue;
        if (!wf_pmif_update8(c, f->sid, f->addr, f->mask, f->saved) ||
            !wf_pmif_read8(c, f->sid, f->addr, &value) ||
            (value & f->mask) != (f->saved & f->mask)) {
            ok = 0;
            continue;
        }
        f->touched = 0;
        r->ldo_final[i] = (uint32_t)(value & f->mask);
    }
    if (ok) c->adie_supplies_owned = 0;
    r->ldo_restore_ok = ok ? 1U : 0U;
    wf_logf("mtkwifi: W1 ADIE supply restore=%d (CONN off)", ok);
    return ok;
}

static int wf_adie_supplies_on(WIFI_RUN_CTX *c)
{
    MTK_WIFI_W1_RESULT *r = c->res;
    uint32_t i;
    uint8_t rf = 0;
    uint8_t cn = 0;
    uint8_t shared = 0;
    uint8_t wf = 0;
    int ok;

    if (c->adie_supplies_owned) return 1;

    for (i = 0; i < MTK_WIFI_LDO_FIELD_COUNT; ++i) {
        WIFI_SUPPLY_FIELD *f = &c->supplies[i];
        uint8_t value = 0;
        if (!wf_pmif_read8(c, f->sid, f->addr, &value)) {
            wf_logf("mtkwifi: W1 ADIE supply snapshot failed sid=%u reg=%04x",
                    f->sid, f->addr);
            wf_fail(c, MTK_WIFI_STAGE_ADIE_SUPPLIES, 0x100U + i);
            return 0;
        }
        f->saved = value;
        f->touched = 0;
        r->ldo_saved[i] = (uint32_t)(value & f->mask);
        r->ldo_final[i] = 0xFFFFFFFFU;
    }
    c->adie_supplies_owned = 1;

    for (i = 0; i < MTK_WIFI_LDO_FIELD_COUNT; ++i) {
        WIFI_SUPPLY_FIELD *f = &c->supplies[i];
        uint8_t value = 0;
        /* A failed write may still have reached the PMIC; keep touched for rollback. */
        f->touched = 1;
        if (!wf_pmif_update8(c, f->sid, f->addr, f->mask, f->value) ||
            !wf_pmif_read8(c, f->sid, f->addr, &value) ||
            (value & f->mask) != f->value) {
            wf_logf("mtkwifi: W1 ADIE supply field failed sid=%u reg=%04x value=%02x pmif_status=%u stage=%u",
                    f->sid, f->addr, (uint32_t)value,
                    c->pbus.last_error_status, c->pbus.last_error_stage);
            wf_fail(c, MTK_WIFI_STAGE_ADIE_SUPPLIES, 0x200U + i);
            r->ldo_ok = 0U;
            return 0;
        }
    }
    wf_delay_us(1000);

    ok = wf_pmif_read8(c, WF_SID_MT6363, WF_MT6363_VRFIO18_MON, &rf) &&
         wf_pmif_read8(c, WF_SID_MT6363, WF_MT6363_VCN13_MON, &cn) &&
         wf_pmif_read8(c, WF_SID_MT6368, WF_MT6368_VCN33_1_MON, &shared) &&
         wf_pmif_read8(c, WF_SID_MT6368, WF_MT6368_VCN33_2_MON, &wf) &&
         rf != 0U && cn != 0U && shared != 0U && wf != 0U;
    c->ldo_mon[0] = rf;
    c->ldo_mon[1] = cn;
    c->ldo_mon[2] = shared;
    c->ldo_mon[3] = wf;
    r->ldo_mon[0] = rf;
    r->ldo_mon[1] = cn;
    r->ldo_mon[2] = shared;
    r->ldo_mon[3] = wf;
    r->ldo_ok = ok ? 1U : 0U;
    wf_logf("mtkwifi: W1 ADIE supplies ready=%d monitor=%02x/%02x/%02x/%02x (RFIO18/VCN13/VCN33_1/VCN33_2)",
            ok, rf, cn, shared, wf);
    if (!ok) {
        wf_fail(c, MTK_WIFI_STAGE_ADIE_SUPPLIES, 0x300U);
        return 0;
    }
    return 1;
}

static int wf_adie_full_init(WIFI_RUN_CTX *c)
{
    MTK_WIFI_W1_RESULT *r = c->res;
    int ok = 1;
    uint32_t adie_id = 0;
    uint32_t ctrl = 0;
    uint32_t efuse[MTK_WIFI_EFUSE_WORD_COUNT] = { 0, 0, 0, 0 };
    int efuse_valid = 0;
    int id_rc;
    static const struct {
        uint32_t address;
        uint32_t value;
    } part2[] = {
        { 0x380U, 0x000E8002U }, { 0x390U, 0x000E8002U },
        { 0x384U, 0x00002008U }, { 0x394U, 0x00002008U },
        { 0x358U, 0x000F000BU }, { 0xDF8U, 0x000C000CU },
        { 0x304U, 0x00020003U }, { 0x308U, 0x0001000BU },
        { 0x430U, 0x00010004U }, { 0x438U, 0x00020003U },
        { 0xFFCU, 0x00150008U }, { 0xB04U, 0x88000000U },
        { 0xB08U, 0x00000000U }, { 0xB18U, 0x00000000U },
        { 0x070U, 0x00000005U }, { 0x160U, 0x00000035U },
        { 0x00CU, 0xA6AAAA44U }, { 0x754U, 0x000E440AU },
        { 0x758U, 0x000E401AU },
    };
    uint32_t i;

    if (!wf_sema_take(c)) {
        wf_fail(c, MTK_WIFI_STAGE_ADIE_ID, 1);
        return 0;
    }

    id_rc = wf_rfspi_read(c, 0x02CU, &adie_id);
    r->adie_id = adie_id;
    r->adie_id_ok = (id_rc &&
                     (adie_id & 0xFFFF0000U) == 0x66370000U) ? 1U : 0U;
    wf_logf("mtkwifi: W1 ADIE id rc=%d id=%08x match=%d sta=%08x",
            id_rc, adie_id, r->adie_id_ok, wf_rd(c->rf_spi, 0x000U));
    if (!id_rc || (adie_id & 0xFFFF0000U) != 0x66370000U) {
        wf_sema_give(c);
        wf_fail(c, MTK_WIFI_STAGE_ADIE_ID, id_rc ? adie_id : 0);
        return 0;
    }
    c->adie_id = adie_id;
    wf_wr(c->sysram, WF_ADIE_ADIE_ID_OFS, adie_id);

    /* PART1 */
    if (!wf_rfspi_write(c, 0x064U, 0x00007700U) ||
        !wf_rfspi_write(c, 0x0BCU, 0x00000021U)) {
        goto spi_failure;
    }
    wf_rmw(c->rf_spi, 0x00CU, 0x000080FFU, 0U);
    wf_wr(c->therm, 0x018U, 0x50305A00U);

    /* A-die efuse -> SYSRAM; failure keeps firmware defaults. */
    r->efuse_valid = 0;
    r->efuse_ctrl = 0;
    if (wf_rfspi_read(c, 0x108U, &ctrl)) {
        (void)wf_rfspi_write(c, 0x108U, ctrl & ~(1U << 30));
        if (wf_rfspi_read(c, 0x108U, &ctrl)) {
            (void)wf_rfspi_write(c, 0x108U,
                                 (ctrl & ~0x43FF00C0U) | 0x40000000U);
            for (i = 0; i < 70U; ++i) {
                if (!wf_rfspi_read(c, 0x108U, &ctrl) ||
                    (ctrl & (1U << 30)) == 0U) {
                    break;
                }
                wf_delay_us(30);
            }
            if (wf_rfspi_read(c, 0x108U, &ctrl) &&
                ((ctrl >> 29) & 1U) != 0U) {
                efuse_valid = 1;
            }
        }
    }
    r->efuse_ctrl = ctrl;
    r->efuse_valid = (uint32_t)efuse_valid;
    c->efuse_ctrl = ctrl;
    c->efuse_valid = (uint32_t)efuse_valid;

    if (efuse_valid) {
        for (i = 0; i < MTK_WIFI_EFUSE_WORD_COUNT; ++i) {
            if (!wf_rfspi_read(c, 0x130U + i * 4U, &efuse[i])) {
                wf_fail(c, MTK_WIFI_STAGE_ADIE_EFUSE, i);
                goto spi_failure;
            }
            c->efuse[i] = efuse[i];
            r->efuse[i] = efuse[i];
        }
        wf_wr(c->sysram, WF_ADIE_EFUSE_SYSRAM_OFS + 0x0U, efuse[0]);
        wf_wr(c->sysram, WF_ADIE_EFUSE_SYSRAM_OFS + 0x4U, efuse[1]);
        wf_wr(c->sysram, WF_ADIE_EFUSE_SYSRAM_OFS + 0x8U, efuse[2]);
        wf_wr(c->sysram, WF_ADIE_EFUSE_SYSRAM_OFS + 0xCU, efuse[3]);
        if ((efuse[1] & (1U << 7)) != 0U) {
            if (!wf_rfspi_write_range(c, 0x034U, efuse[1], 12U, 3U, 4U) ||
                !wf_rfspi_write_range(c, 0x038U, efuse[1], 23U, 0U, 3U)) {
                wf_fail(c, MTK_WIFI_STAGE_ADIE_EFUSE, 9);
                goto spi_failure;
            }
        }
        if ((efuse[1] & (1U << 15)) != 0U &&
            !wf_rfspi_write_range(c, 0x038U, efuse[1], 26U, 13U, 2U)) {
            wf_fail(c, MTK_WIFI_STAGE_ADIE_EFUSE, 10);
            goto spi_failure;
        }
    }

    /* PART2 */
    for (i = 0; i < (uint32_t)(sizeof(part2) / sizeof(part2[0])); ++i) {
        if (!wf_rfspi_write(c, part2[i].address, part2[i].value)) {
            wf_fail(c, MTK_WIFI_STAGE_ADIE_INIT, 2);
            goto spi_failure;
        }
    }
    if ((adie_id & 0xFFFFU) == 0x8A01U) {
        if (!wf_rfspi_write(c, 0x344U, 0x0000E008U) ||
            !wf_rfspi_write(c, 0x374U, 0x0000E008U)) {
            wf_fail(c, MTK_WIFI_STAGE_ADIE_INIT, 3);
            goto spi_failure;
        }
    }
    wf_sema_give(c);

    /* WT_SLP sleep_mode_1 */
    wf_rmw(c->wt_slp, 0x004U, 0x1FU, 0x06U);
    wf_wr(c->wt_slp, 0x010U, 0x0000A03CU);
    wf_wr(c->wt_slp, 0x014U, 0x0000A03CU);
    wf_wr(c->wt_slp, 0x018U, 0x0000AB00U);
    wf_wr(c->wt_slp, 0x01CU, 0x0000AB00U);
    wf_wr(c->wt_slp, 0x020U, 0x0000AB00U);
    wf_wr(c->wt_slp, 0x024U, 0x0000A0C8U);
    wf_wr(c->wt_slp, 0x030U, 0U);
    wf_wr(c->wt_slp, 0x034U, 0U);
    wf_wr(c->wt_slp, 0x038U, 0xC0000000U);
    wf_wr(c->wt_slp, 0x03CU, 0xF8000000U);
    wf_wr(c->wt_slp, 0x040U, 0xFC000000U);
    wf_wr(c->wt_slp, 0x044U, 0U);
    wf_wr(c->wt_slp, 0x050U, 0x57400000U);
    wf_wr(c->wt_slp, 0x054U, 0x57400000U);
    wf_wr(c->wt_slp, 0x058U, 0U);
    wf_wr(c->wt_slp, 0x05CU, 0U);
    wf_wr(c->wt_slp, 0x060U, 0xC4000000U);
    wf_wr(c->wt_slp, 0x064U, 1U);

    /* AFE SW patch */
    wf_wr(c->afe, 0x040U, 0x21D9F417U);
    wf_wr(c->afe, 0x044U, 0x0A9100A9U);
    wf_wr(c->afe, 0x100U, 0x01D9F417U);
    wf_wr(c->afe, 0x024U, 0x58200665U);
    wf_wr(c->afe, 0x028U, 0x5504004CU);
    wf_wr(c->afe, 0x02CU, 0x8A1E0465U);
    wf_wr(c->afe, 0x030U, 0x5504004DU);
    wf_wr(c->afe, 0x034U, 0xE0380409U);

    /* AFE WBG RC/TX calibration */
    if (!ok || !wf_sema_take(c)) {
        wf_fail(c, MTK_WIFI_STAGE_ADIE_INIT, 10);
        return 0;
    }
    ok = wf_rfspi_write(c, 0x070U, 0x80000000U);
    wf_sema_give(c);
    if (!ok) {
        wf_fail(c, MTK_WIFI_STAGE_ADIE_INIT, 11);
        return 0;
    }
    wf_wr(c->afe, 0x000U, wf_rd(c->afe, 0x000U) | 1U);
    wf_delay_us(60);
    wf_wr(c->afe, 0x000U, wf_rd(c->afe, 0x000U) & ~1U);
    wf_rmw(c->afe, 0x058U, 0x03C00000U, 0U);
    wf_rmw(c->afe, 0x078U, 0x03C00000U, 0U);
    wf_rmw(c->afe, 0x094U, 0x03C00000U, 0U);
    wf_wr(c->afe, 0x008U, wf_rd(c->afe, 0x008U) | (1U << 21));
    wf_delay_us(30);
    wf_wr(c->afe, 0x008U, wf_rd(c->afe, 0x008U) | (1U << 20));
    wf_delay_us(60);
    wf_wr(c->afe, 0x000U, wf_rd(c->afe, 0x000U) |
           (1U << 21) | (1U << 20) | (1U << 19));
    wf_delay_us(800);
    wf_wr(c->afe, 0x000U, wf_rd(c->afe, 0x000U) &
           ~((1U << 21) | (1U << 20) | (1U << 19)));
    wf_wr(c->afe, 0x008U, wf_rd(c->afe, 0x008U) &
           ~((1U << 21) | (1U << 20)));
    wf_rmw(c->afe, 0x058U, 0x03C00000U, 0x01000000U);
    wf_rmw(c->afe, 0x078U, 0x03C00000U, 0x01000000U);
    wf_rmw(c->afe, 0x094U, 0x03C00000U, 0x01000000U);

    if (!wf_sema_take(c)) {
        wf_fail(c, MTK_WIFI_STAGE_ADIE_INIT, 12);
        return 0;
    }
    ok = wf_rfspi_write(c, 0x070U, 0x00000005U);
    wf_sema_give(c);
    if (!ok) {
        wf_fail(c, MTK_WIFI_STAGE_ADIE_INIT, 13);
        return 0;
    }

    /* 26 MHz subsys PLL */
    wf_rmw(c->afe, 0x0F4U, 0x7FFF7FFFU, 0x03140521U);
    wf_rmw(c->afe, 0x004U, 0x000300CFU, 0x00030047U);
    wf_rmw(c->afe, 0x00CU, 0x00078000U, 0x00068000U);

    r->adie_init_ok = 1U;
    wf_logf("mtkwifi: W1 ADIE full init id=%08x match=%d efuse=%d spi=%d",
            adie_id, r->adie_id_ok, efuse_valid, ok);
    return ok;

spi_failure:
    wf_sema_give(c);
    wf_logf("mtkwifi: W1 ADIE SPI configuration failed; analog handoff stopped");
    wf_fail(c, MTK_WIFI_STAGE_ADIE_INIT, 2);
    r->adie_init_ok = 0U;
    return 0;
}

static int wf_detect_clock_type(WIFI_RUN_CTX *c)
{
    uint8_t elr = 0;
    int ok;
    int saved_failed = c->pbus.failed;
    uint32_t saved_status = c->pbus.status;
    uint32_t saved_error_stage = c->pbus.error_stage;
    uint32_t saved_last_status = c->pbus.last_error_status;
    uint32_t saved_last_stage = c->pbus.last_error_stage;
    uint32_t saved_last_sta = c->pbus.last_sta;

    /* Android consys_co_clock_type_mt6895(): MT6685 DCXO_DIGCLK_ELR bit0
     * selects the 52 MHz co-clock strap; log as an optional probe so a
     * missing PMIC does not poison the later LDO transactions. */
    ok = wf_pmif_read8(c, WF_SID_MT6685, WF_MT6685_DCXO_DIGCLK_ELR, &elr);
    if (!ok) {
        c->pbus.failed = saved_failed;
        c->pbus.status = saved_status;
        c->pbus.error_stage = saved_error_stage;
        c->pbus.last_error_status = saved_last_status;
        c->pbus.last_error_stage = saved_last_stage;
        c->pbus.last_sta = saved_last_sta;
        elr = 0;
    }
    c->is_52m = (ok && (elr & 1U) != 0U) ? 1U : 0U;
    wf_logf("mtkwifi: W1 CLK type=%s elr=%02x sid9_ok=%d",
            c->is_52m ? "52M" : "26M", (uint32_t)elr, ok ? 1U : 0U);
    return 1;
}

static int wf_conn_rc_osc_cfg(WIFI_RUN_CTX *c)
{
    uint32_t cfg1 = 0xFFFFFFFFU;
    uint32_t rc0, rc1, osc0, osc1, osc2, osc3, ctl0, ctl1;
    int rc_mode;

    if (c->srclken_rc != NULL)
        cfg1 = wf_rd(c->srclken_rc, WF_SRCLKEN_RC_CENTRAL_CFG1);
    rc_mode = (cfg1 != 0xFFFFFFFFU && (cfg1 & 1U) != 0U) ? 1 : 0;

    /* Mirror mt6895_pos_gen.c:1776-1937 (CONN_CFG_ON RC_CTL/OSC_CTL).
     * Android live values are rc_mode=1: 0x1300=0x00080706,
     * 0x1354/64/74/84=0x02080706, 0x1340 bit30 set, 0x1348 bit20/21 set. */
    wf_rmw(c->cfg_on, 0x200U, 0x0000F000U, 0x00001000U);
    if (!rc_mode) {
        wf_wr(c->cfg_on, 0x340U, wf_rd(c->cfg_on, 0x340U) & ~(1U << 7));
        wf_rmw(c->cfg_on, 0x300U, 0x00FFFFFFU, 0x00080706U);
        wf_wr(c->cfg_on, 0x304U, wf_rd(c->cfg_on, 0x304U) & ~(1U << 16));
    } else {
        wf_wr(c->cfg_on, 0x354U, 0x02080706U);
        wf_wr(c->cfg_on, 0x350U, wf_rd(c->cfg_on, 0x350U) & ~(1U << 15));
        wf_wr(c->cfg_on, 0x364U, 0x02080706U);
        wf_wr(c->cfg_on, 0x360U, wf_rd(c->cfg_on, 0x360U) & ~(1U << 15));
        wf_wr(c->cfg_on, 0x374U, 0x02080706U);
        wf_wr(c->cfg_on, 0x370U, wf_rd(c->cfg_on, 0x370U) & ~(1U << 15));
        wf_wr(c->cfg_on, 0x384U, 0x02080706U);
        wf_wr(c->cfg_on, 0x380U, wf_rd(c->cfg_on, 0x380U) & ~(1U << 15));
        wf_wr(c->cfg_on, 0x348U, wf_rd(c->cfg_on, 0x348U) | (1U << 3));
        wf_delay_us(30);
        wf_wr(c->cfg_on, 0x348U, wf_rd(c->cfg_on, 0x348U) | 0x07U);
        wf_wr(c->cfg_on, 0x340U, wf_rd(c->cfg_on, 0x340U) | 0x70U);
        wf_wr(c->cfg_on, 0x348U, wf_rd(c->cfg_on, 0x348U) | (1U << 20));
        wf_wr(c->cfg_on, 0x340U,
              wf_rd(c->cfg_on, 0x340U) & ~((1U << 31) | 1U));
        wf_rmw(c->cfg_on, 0x300U, 0x00FFFFFFU, 0x00080706U);
        wf_wr(c->cfg_on, 0x304U, wf_rd(c->cfg_on, 0x304U) & ~(1U << 16));
        wf_wr(c->cfg_on, 0x340U, wf_rd(c->cfg_on, 0x340U) | (1U << 30));
        wf_rmw(c->cfg_on, 0x348U, 0x000000F0U, 0x000000C0U);
        wf_wr(c->cfg_on, 0x348U, wf_rd(c->cfg_on, 0x348U) | (1U << 21));
    }

    rc0 = wf_rd(c->cfg_on, 0x340U);
    rc1 = wf_rd(c->cfg_on, 0x348U);
    ctl0 = wf_rd(c->cfg_on, 0x300U);
    ctl1 = wf_rd(c->cfg_on, 0x304U);
    osc0 = wf_rd(c->cfg_on, 0x354U);
    osc1 = wf_rd(c->cfg_on, 0x364U);
    osc2 = wf_rd(c->cfg_on, 0x374U);
    osc3 = wf_rd(c->cfg_on, 0x384U);
    wf_logf("mtkwifi: W1 CONN RC_OSC rc_mode=%d cfg1=%08x ctl=%08x/%08x rc=%08x/%08x osc=%08x/%08x/%08x/%08x",
            rc_mode, cfg1, ctl0, ctl1, rc0, rc1, osc0, osc1, osc2, osc3);
    return 1;
}

static int wf_adie_prep(WIFI_RUN_CTX *c)
{
    MTK_WIFI_W1_RESULT *r = c->res;
    uint32_t adie_ctl;
    uint32_t mode20;
    uint32_t mode21;
    uint32_t ck;
    uint32_t i;
    uint32_t ctl2;
    int clock_owned = 0;
    int ok = 0;

    if (!wf_conn_ready(c)) {
        wf_fail(c, MTK_WIFI_STAGE_ADIE_PINMUX, 1);
        return 0;
    }
    if (!wf_d_die_cfg(c)) return 0;
    if (!wf_conn_pos3(c)) return 0;
    if (!wf_wt_slp_adie_cfg(c)) return 0;
    (void)wf_detect_clock_type(c);

    adie_ctl = wf_rd(c->cfg_on, 0x010U);
    if (adie_ctl == 0xFFFFFFFFU) {
        wf_fail(c, MTK_WIFI_STAGE_ADIE_RESET, 1);
        return 0;
    }
    /* A warm boot can leave reset deasserted. Assert while supplies/strap
     * are set, then release once. */
    wf_wr(c->cfg_on, 0x010U, adie_ctl & ~1U);
    if ((wf_rd(c->cfg_on, 0x010U) & 1U) != 0U) {
        wf_logf("mtkwifi: W1 ADIE reset assert failed cfg10=%08x",
                wf_rd(c->cfg_on, 0x010U));
        wf_fail(c, MTK_WIFI_STAGE_ADIE_RESET, 2);
        return 0;
    }
    if (!wf_adie_supplies_on(c)) return 0;

    mode20 = wf_rd(c->gpio, 0x440U);
    mode21 = wf_rd(c->gpio, 0x450U);
    c->adie_gpio20_before = mode20;
    c->adie_gpio21_before = mode21;
    r->adie_gpio20_before = mode20;
    r->adie_gpio21_before = mode21;

    wf_rmw(c->gpio, 0x440U, 0x77700000U, 0x11100000U);
    wf_rmw(c->gpio, 0x450U, 0x77777777U, 0x11111111U);
    wf_rmw(c->iocfg_rt, 0x020U, 0x00E00000U, 0x00200000U);
    wf_rmw(c->iocfg_rtt, 0x000U, 0x00000038U, 0x00000008U);
    wf_rmw(c->iocfg_tr, 0x010U, 0x00000E00U, 0x00000200U);
    wf_rmw(c->iocfg_tr, 0x000U, 0x0003FFC0U, 0x00009240U);
    wf_wr(c->iocfg_rtt, 0x050U,
          wf_rd(c->iocfg_rtt, 0x050U) | (1U << 2));
    wf_wr(c->iocfg_rt, 0x0A0U,
          wf_rd(c->iocfg_rt, 0x0A0U) | (1U << 16));
    wf_rmw(c->gpio, 0x450U, 0x00700000U, 0U);
    if (c->is_52m != 0u) {
        wf_wr(c->gpio, 0x150U, wf_rd(c->gpio, 0x150U) | (1U << 13));
    } else {
        wf_wr(c->gpio, 0x150U, wf_rd(c->gpio, 0x150U) & ~(1U << 13));
    }
    wf_wr(c->gpio, 0x050U, wf_rd(c->gpio, 0x050U) | (1U << 13));
    wf_logf("mtkwifi: W1 CLK strap=%s gpio150=%08x gpio050=%08x",
            c->is_52m ? "52M" : "26M", wf_rd(c->gpio, 0x150U),
            wf_rd(c->gpio, 0x050U));

    c->adie_gpio20_after = wf_rd(c->gpio, 0x440U);
    c->adie_gpio21_after = wf_rd(c->gpio, 0x450U);
    r->adie_gpio20_after = c->adie_gpio20_after;
    r->adie_gpio21_after = c->adie_gpio21_after;
    wf_logf("mtkwifi: W1 ADIE pinmux mode20 %08x->%08x mode21 %08x->%08x",
            mode20, c->adie_gpio20_after, mode21, c->adie_gpio21_after);

    /* SYSRAM was zeroed under the cold owner, so this is an exact Wi-Fi
     * owner bit, not an OR into uninitialized radio status. */
    wf_wr(c->sysram, WF_ADIE_RADIO_OFS, 1U << 3);
    wf_wr(c->sysram, WF_ADIE_CLKTYPE_OFS, c->is_52m ? 2U : 1U);
    wf_logf("mtkwifi: W1 SYSRAM clkt=%u radio=%08x efuse=%08x",
            wf_rd(c->sysram, WF_ADIE_CLKTYPE_OFS),
            wf_rd(c->sysram, WF_ADIE_RADIO_OFS),
            wf_rd(c->sysram, WF_ADIE_D_DIE_EFUSE_OFS));

    ck = wf_rd(c->wt_slp, 0x120U);
    c->adie_top_ck_before = ck;
    r->adie_top_ck_before = ck;
    if (ck == 0xFFFFFFFFU) {
        wf_fail(c, MTK_WIFI_STAGE_ADIE_PINMUX, 0x3120U);
        goto release;
    }
    clock_owned = 1;
    wf_wr(c->wt_slp, 0x120U, ck | 1U);
    for (i = 0; i < 100U; ++i) {
        ck = wf_rd(c->wt_slp, 0x120U);
        if (ck == 0xFFFFFFFFU) break;
        if ((ck & 2U) == 0U) break;
        wf_delay_us(5);
    }
    if (ck == 0xFFFFFFFFU || (ck & 2U) != 0U) {
        wf_logf("mtkwifi: W1 ADIE top_ck timeout ck=%08x", ck);
        wf_fail(c, MTK_WIFI_STAGE_ADIE_PINMUX, 0x3121U);
        goto release;
    }

    wf_wr(c->cfg_on, 0x010U, adie_ctl | 1U);
    wf_delay_us(1000);
    if ((wf_rd(c->cfg_on, 0x010U) & 1U) == 0U) {
        wf_logf("mtkwifi: W1 ADIE reset release failed cfg10=%08x",
                wf_rd(c->cfg_on, 0x010U));
        wf_fail(c, MTK_WIFI_STAGE_ADIE_RESET, 3);
        goto release;
    }

    if (!wf_adie_full_init(c)) {
        goto release;
    }
    ok = 1;

    /* PART2 resets XO buffers. Restore Wi-Fi's two values only after a
     * genuine MT6637 ID and shared initialization succeeded. */
    if (!wf_sema_take(c)) {
        wf_fail(c, MTK_WIFI_STAGE_ADIE_INIT, 20);
        ok = 0;
        goto release;
    }
    ok = wf_rfspi_write(c, 0xB04U, 0xFE000000U) &&
         wf_rfspi_write(c, 0xB08U, 0xE0000000U);
    wf_sema_give(c);
    if (!ok) {
        wf_fail(c, MTK_WIFI_STAGE_ADIE_INIT, 21);
        goto release;
    }

release:
    /* Vendor switch_to_conn_mode must run on every post-strap exit. */
    wf_rmw(c->gpio, 0x450U, 0x00700000U, 0x00100000U);
    ctl2 = wf_rd(c->gpio, 0x450U) & 0x00700000U;
    c->adie_gpio21_final = wf_rd(c->gpio, 0x450U);
    r->adie_gpio21_final = c->adie_gpio21_final;
    if (ctl2 != 0x00100000U) {
        wf_logf("mtkwifi: W1 ADIE gpio conn-mode failed ctl2=%08x",
                r->adie_gpio21_final);
        ok = 0;
        wf_fail(c, MTK_WIFI_STAGE_ADIE_RELEASE, 1);
    }
    if (clock_owned) {
        wf_wr(c->wt_slp, 0x120U, wf_rd(c->wt_slp, 0x120U) & ~1U);
        int released = 0;
        ck = 0xFFFFFFFFU;
        for (i = 0; i < 100U; ++i) {
            ck = wf_rd(c->wt_slp, 0x120U);
            if (ck == 0xFFFFFFFFU) break;
            if ((ck & 3U) == 0U) {
                released = 1;
                break;
            }
            wf_delay_us(5);
        }
        c->adie_top_ck_after = ck;
        r->adie_top_ck_after = ck;
        if (!released) {
            wf_logf("mtkwifi: W1 ADIE top_ck release timeout ck=%08x", ck);
            ok = 0;
            wf_fail(c, MTK_WIFI_STAGE_ADIE_RELEASE, 2);
        }
    }
    if (ok) {
        (void)wf_conn_rc_osc_cfg(c);
    }
    if (!ok) {
        wf_wr(c->cfg_on, 0x010U, wf_rd(c->cfg_on, 0x010U) & ~1U);
    }
    r->adie_ok = ok ? 1U : 0U;
    wf_logf("mtkwifi: W1 ADIE handoff ready=%d gpio-conn=%u top-ck=%08x",
            ok, (ctl2 == 0x00100000U) ? 1U : 0U, r->adie_top_ck_after);
    return ok;
}

/* ------------------------------------------------------------------------- */
/* Cleanup / restore                                                          */
/* ------------------------------------------------------------------------- */
static int wf_power_cleanup(WIFI_RUN_CTX *c)
{
    WIFI_POWER *p = &c->pp;
    MTK_WIFI_W1_RESULT *r = c->res;
    uint32_t v = 0;
    uint32_t value;
    uint32_t final_power;
    uint32_t final_enable;
    uint32_t final_clock;
    uint32_t c9c = 0;
    uint32_t c5c = 0;
    uint32_t c4c = 0;
    int power_ok;
    int prot_ok;
    int ldo_ok;

    r->cleanup_ok = 0;
    r->power_restore_ok = 0;
    r->protection_restored_ok = 0;
    r->ldo_restore_ok = 0;

    if (!p->touched) {
        r->cleanup_ok = 1;
        r->power_restore_ok = 1;
        r->protection_restored_ok = 1;
        r->ldo_restore_ok = 1;
        return 1;
    }

    /* Stock shutdown order: AP2CONN TX/RX, then CONN2AP TX/RX. Stop at
     * uncertain protection; never drop power with an unprotected bus. */
    if (!wf_hold_protection(c)) {
        wf_logf("mtkwifi: W1 cleanup failed: hold protection");
        wf_fail(c, MTK_WIFI_STAGE_POWER_OFF, 1);
        return 0;
    }
    if (!wf_power_bits(c, 0U, 2U) ||
        !wf_power_bits(c, 1U, 0U) ||
        !wf_power_bits(c, 0U, 16U)) {
        wf_logf("mtkwifi: W1 cleanup failed: power sequence step1");
        wf_fail(c, MTK_WIFI_STAGE_POWER_OFF, 2);
        return 0;
    }
    wf_delay_us(1);
    if (!wf_power_bits(c, 4U, 0U) ||
        !wf_power_bits(c, 8U, 0U) ||
        !wf_wait_mask(c->spm, WF_SPM_POWER_STATUS, WF_CONN_READY_MASK,
                      WF_CONN_IDLE_POWER, WF_WAIT_TIMEOUT_US,
                      WF_WAIT_STEP_US, &v)) {
        wf_logf("mtkwifi: W1 cleanup failed: CONN power-off timeout E04=%08x",
                v);
        wf_fail(c, MTK_WIFI_STAGE_POWER_OFF, 3);
        return 0;
    }

    if (p->clock_touched && !wf_clock(c, p->initial_clock & 15U)) {
        wf_logf("mtkwifi: W1 cleanup failed: clock restore");
        wf_fail(c, MTK_WIFI_STAGE_POWER_OFF, 4);
        return 0;
    }

    value = wf_rd(c->spm, WF_SPM_ENABLE_OFS);
    if (value == 0xFFFFFFFFU) {
        wf_logf("mtkwifi: W1 cleanup failed: SPM enable read invalid");
        wf_fail(c, MTK_WIFI_STAGE_RESTORE, 1);
        return 0;
    }
    wf_wr(c->spm, WF_SPM_ENABLE_OFS,
          0x0B160000U | ((value & 0xFFFFU) & ~1U) |
          (p->initial_enable & 1U));
    if (!wf_wait_mask(c->spm, WF_SPM_ENABLE_OFS, 1U,
                      p->initial_enable & 1U, WF_WAIT_TIMEOUT_US,
                      WF_WAIT_STEP_US, &v)) {
        wf_logf("mtkwifi: W1 cleanup failed: SPM enable restore timeout SPM+0=%08x",
                v);
        wf_fail(c, MTK_WIFI_STAGE_RESTORE, 2);
        return 0;
    }

    final_power = wf_rd(c->spm, WF_SPM_POWER_STATUS);
    final_enable = wf_rd(c->spm, WF_SPM_ENABLE_OFS);
    final_clock = wf_rd(c->top, WF_TOP_CLK_SEL);
    r->conn_final_power = final_power;
    r->spm_final_enable = final_enable;
    r->top_final_clock = final_clock;

    power_ok = ((final_power & WF_CONN_READY_MASK) ==
                (p->initial_power & WF_CONN_READY_MASK)) &&
               (final_clock == p->initial_clock);
    r->power_restore_ok = power_ok ? 1U : 0U;
    if (!power_ok) {
        wf_logf("mtkwifi: W1 cleanup failed: final power/clock mismatch power=%08x expected=%08x clock=%08x expected=%08x",
                final_power, p->initial_power, final_clock,
                p->initial_clock);
        wf_fail(c, MTK_WIFI_STAGE_RESTORE, 3);
        return 0;
    }

    prot_ok = wf_wait_mask(c->infra, WF_INFRA_PROT_BANK2 + 0x0CU, 3U, 3U,
                           WF_WAIT_TIMEOUT_US, WF_WAIT_STEP_US, &c9c) &&
              wf_wait_mask(c->infra, WF_INFRA_PROT_BANK1 + 0x0CU,
                           1U << 12, 1U << 12, WF_WAIT_TIMEOUT_US,
                           WF_WAIT_STEP_US, &c5c) &&
              wf_wait_mask(c->infra, WF_INFRA_PROT_BANK0 + 0x0CU,
                           1U << 8, 1U << 8, WF_WAIT_TIMEOUT_US,
                           WF_WAIT_STEP_US, &c4c);
    r->protection_restored_ok = prot_ok ? 1U : 0U;
    if (!prot_ok) {
        wf_logf("mtkwifi: W1 cleanup failed: protection restore timeout c9c=%08x c5c=%08x c4c=%08x",
                c9c, c5c, c4c);
        wf_fail(c, MTK_WIFI_STAGE_RESTORE, 4);
        return 0;
    }

    ldo_ok = wf_adie_supplies_restore(c);
    if (!ldo_ok) {
        wf_logf("mtkwifi: W1 cleanup failed: ADIE supply restore");
        wf_fail(c, MTK_WIFI_STAGE_RESTORE, 5);
        return 0;
    }
    r->cleanup_ok = 1;
    return 1;
}

/* ------------------------------------------------------------------------- */
/* W2: firmware staging (EMI + AP2WF), WFSYS/N9 boot, capability, NVRAM      */
/* ------------------------------------------------------------------------- */

static void wf_w2_barrier(void)
{
#if defined(_M_ARM64) || defined(__aarch64__)
    __asm__ __volatile__("dsb sy" ::: "memory");
#else
    __sync_synchronize();
#endif
}

static int wf_w2_fail(WIFI_RUN_CTX *c, uint32_t stage, uint32_t detail)
{
    if (c->w2.fail_stage == 0) {
        c->w2.fail_stage = stage;
        c->w2.fail_detail = detail;
    }
    if (c->w2res != NULL) {
        c->w2res->error_stage = c->w2.fail_stage;
        c->w2res->error_detail = c->w2.fail_detail;
    }
    return 0;
}

static uint32_t wf_w2_le16(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
}

static uint32_t wf_w2_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wf_w2_put16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void wf_w2_put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static int wf_w2_memcmp(const uint8_t *a, const uint8_t *b, uint32_t n)
{
    uint32_t i;
    for (i = 0; i < n; ++i) {
        if (a[i] != b[i]) return 1;
    }
    return 0;
}

static int wf_w2_map(WIFI_RUN_CTX *c)
{
    struct w2_map_item {
        const char *name;
        uint64_t pa;
        SIZE_T size;
        volatile void **slot;
    };
    struct w2_map_item items[] = {
        { "WFDMA0",   WF_PA_WFDMA0,    WF_PAGE_SIZE,      &c->wf_dma },
        { "DMASHDL",  WF_PA_DMASHDL,   WF_PAGE_SIZE,      &c->wf_dmashdl },
        { "WF_BUSCR", WF_PA_WF_BUS_CR, WF_PAGE_SIZE,      &c->wf_bus_cr },
        { "WF_TOP",   WF_PA_WF_TOP_CFG, WF_PAGE_SIZE,     &c->wf_top_cfg },
        { "WF_TOPON", WF_PA_WF_TOP_ON, WF_PAGE_SIZE,      &c->wf_top_on },
        { "WF_SLP",   WF_PA_WF_SLP_ON, WF_PAGE_SIZE,      &c->wf_slp_on },
        { "WF_LS",    WF_PA_WF_LS,     WF_PAGE_SIZE,      &c->wf_ls },
        { "AP2WF",    WF_PA_AP2WF_WIN, WF_AP2WF_WIN_SIZE, &c->wf_ap2wf },
        { "EMI",      WF_PA_EMI,       WF_EMI_MAP_SIZE,   &c->wf_emi },
        { "HIF_DMA",  WF_PA_DMA,       WF_DMA_MAP_SIZE,   &c->wf_hif_dma },
    };
    uint32_t i;
    for (i = 0; i < (uint32_t)(sizeof(items) / sizeof(items[0])); ++i) {
        *items[i].slot = wf_map_pa(items[i].pa, items[i].size);
        if (*items[i].slot == NULL) {
            wf_logf("mtkwifi: W2 MMIO map failed %s pa=%08x size=%08x",
                    items[i].name, (uint32_t)items[i].pa,
                    (uint32_t)items[i].size);
            wf_w2_fail(c, MTK_WIFI_W2_STAGE_MMAP,
                       (uint32_t)(items[i].pa));
            return 0;
        }
    }
    wf_logf("mtkwifi: W2 MMIO map ok windows=%u", i);
    return 1;
}

static volatile void *wf_w2_window(WIFI_RUN_CTX *c, uint32_t addr,
                                   uint32_t *off)
{
    if (addr >= 0x8E500000U && addr < 0x8E500000U + WF_EMI_MAP_SIZE) {
        *off = addr - 0x8E500000U;
        return c->wf_emi;
    }
    if (addr >= 0xBD000000U && addr < 0xBD000000U + WF_DMA_MAP_SIZE) {
        *off = addr - 0xBD000000U;
        return c->wf_hif_dma;
    }
    if (addr >= 0x18000000U && addr < 0x18001000U) { *off = addr - 0x18000000U; return c->rgu; }
    if (addr >= 0x18001000U && addr < 0x18002000U) { *off = addr - 0x18001000U; return c->cfg_on; }
    if (addr >= 0x18003000U && addr < 0x18004000U) { *off = addr - 0x18003000U; return c->wt_slp; }
    if (addr >= 0x18011000U && addr < 0x18012000U) { *off = addr - 0x18011000U; return c->conn_cfg; }
    if (addr >= 0x18012000U && addr < 0x18013000U) { *off = addr - 0x18012000U; return c->clkgen; }
    if (addr >= 0x18023000U && addr < 0x18024000U) { *off = addr - 0x18023000U; return c->debug; }
    if (addr >= 0x18024000U && addr < 0x18025000U) { *off = addr - 0x18024000U; return c->wf_dma; }
    if (addr >= 0x18026000U && addr < 0x18027000U) { *off = addr - 0x18026000U; return c->wf_dmashdl; }
    if (addr >= 0x18040000U && addr < 0x18041000U) { *off = addr - 0x18040000U; return c->therm; }
    if (addr >= 0x18041000U && addr < 0x18042000U) { *off = addr - 0x18041000U; return c->afe; }
    if (addr >= 0x18042000U && addr < 0x18043000U) { *off = addr - 0x18042000U; return c->rf_spi; }
    if (addr >= 0x1804B000U && addr < 0x1804C000U) { *off = addr - 0x1804B000U; return c->bus_cr; }
    if (addr >= 0x18050000U && addr < 0x18055000U) { *off = addr - 0x18050000U; return c->sysram; }
    if (addr >= 0x18060000U && addr < 0x18061000U) { *off = addr - 0x18060000U; return c->host; }
    if (addr >= 0x18400000U && addr < 0x18401000U) { *off = addr - 0x18400000U; return c->wf_bus_cr; }
    if (addr >= 0x184B0000U && addr < 0x184B1000U) { *off = addr - 0x184B0000U; return c->wf_top_cfg; }
    if (addr >= 0x184C1000U && addr < 0x184C2000U) { *off = addr - 0x184C1000U; return c->wf_top_on; }
    if (addr >= 0x184C3000U && addr < 0x184C4000U) { *off = addr - 0x184C3000U; return c->wf_slp_on; }
    if (addr >= 0x184F0000U && addr < 0x184F1000U) { *off = addr - 0x184F0000U; return c->wf_ls; }
    if (addr >= 0x18500000U && addr < 0x18500000U + WF_AP2WF_WIN_SIZE) {
        *off = addr - 0x18500000U;
        return c->wf_ap2wf;
    }
    return NULL;
}

static int wf_w2_rd(WIFI_RUN_CTX *c, uint32_t addr, uint32_t *value)
{
    uint32_t off = 0;
    volatile void *base = wf_w2_window(c, addr, &off);
    if (base == NULL || (addr & 3U) != 0U) {
        c->w2.failed_register = addr;
        return 0;
    }
    *value = wf_rd(base, off);
    return 1;
}

static int wf_w2_wr(WIFI_RUN_CTX *c, uint32_t addr, uint32_t value)
{
    uint32_t off = 0;
    volatile void *base = wf_w2_window(c, addr, &off);
    if (base == NULL || (addr & 3U) != 0U) {
        c->w2.failed_register = addr;
        return 0;
    }
    wf_wr(base, off, value);
    return 1;
}

static int wf_w2_poll(WIFI_RUN_CTX *c, uint32_t addr, uint32_t mask,
                      uint32_t wanted, uint32_t polls, uint32_t step_us,
                      uint32_t *last_out)
{
    uint32_t i;
    uint32_t v = 0;
    for (i = 0; i < polls; ++i) {
        if (!wf_w2_rd(c, addr, &v)) return 0;
        if ((v & mask) == wanted) {
            if (last_out != NULL) *last_out = v;
            return 1;
        }
        if (step_us != 0U) wf_delay_us(step_us);
    }
    if (last_out != NULL) *last_out = v;
    c->w2.failed_register = addr;
    return 0;
}

static int wf_w2_save_old(WIFI_RUN_CTX *c, uint32_t addr, uint32_t mask,
                          uint32_t *old_out)
{
    uint32_t old = 0;
    WIFI_W2_SAVED_REG *s;
    if (c->w2.saved_count >= (uint32_t)(sizeof(c->w2.saved) /
                                         sizeof(c->w2.saved[0]))) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_ROM_RELEASE, addr);
    }
    if (!wf_w2_rd(c, addr, &old) || old == 0xFFFFFFFFU) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_ROM_RELEASE, addr);
    }
    s = &c->w2.saved[c->w2.saved_count++];
    s->addr = addr;
    s->old = old;
    s->mask = mask;
    if (old_out != NULL) *old_out = old;
    return 1;
}

static int wf_w2_patch(WIFI_RUN_CTX *c, uint32_t addr, uint32_t mask,
                       uint32_t wanted)
{
    uint32_t old = 0;
    uint32_t actual = 0;
    if (!wf_w2_save_old(c, addr, mask, &old)) return 0;
    if (!wf_w2_wr(c, addr, (old & ~mask) | (wanted & mask))) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_ROM_RELEASE, addr);
    }
    if (!wf_w2_rd(c, addr, &actual)) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_ROM_RELEASE, addr);
    }
    if ((actual & mask) != (wanted & mask)) {
        wf_logf("mtkwifi: W2 patch verify fail addr=%08x mask=%08x got=%08x want=%08x",
                addr, mask, actual & mask, wanted & mask);
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_ROM_RELEASE, addr);
    }
    return 1;
}

static int wf_w2_restore_saved(WIFI_RUN_CTX *c)
{
    int ok = 1;
    while (c->w2.saved_count > 0) {
        WIFI_W2_SAVED_REG *s = &c->w2.saved[--c->w2.saved_count];
        uint32_t v = 0;
        uint32_t actual = 0;
        uint32_t wanted;
        if (!wf_w2_rd(c, s->addr, &v)) {
            ok = 0;
            c->w2.failed_register = s->addr;
            continue;
        }
        wanted = (v & ~s->mask) | (s->old & s->mask);
        if (!wf_w2_wr(c, s->addr, wanted) ||
            !wf_w2_rd(c, s->addr, &actual) ||
            (actual & s->mask) != (s->old & s->mask)) {
            /* One retry handles a posted write/readback race; the masked
             * comparison intentionally ignores reserved/status bits. */
            wf_w2_barrier();
            if (!wf_w2_wr(c, s->addr, wanted) ||
                !wf_w2_rd(c, s->addr, &actual) ||
                (actual & s->mask) != (s->old & s->mask)) {
                ok = 0;
                c->w2.failed_register = s->addr;
                wf_logf("mtkwifi: W2 config restore fail addr=%08x mask=%08x got=%08x want=%08x",
                        s->addr, s->mask, actual & s->mask,
                        s->old & s->mask);
            }
        }
    }
    return ok;
}

/* ---- runtime firmware / NVRAM file loading ---- */

static const WCHAR g_W2Dir[] =
    L"\\??\\C:\\Windows\\System32\\drivers\\mtkwifi\\";

static int wf_w2_read_file(const char *name, uint32_t min_size,
                           uint32_t max_size, uint8_t **out_buf,
                           uint32_t *out_size)
{
    WCHAR path[160];
    uint32_t n = 0;
    uint32_t i;
    UNICODE_STRING us;
    OBJECT_ATTRIBUTES oa;
    PVOID handle = NULL;
    IO_STATUS_BLOCK iosb;
    LARGE_INTEGER offset;
    NTSTATUS st;
    uint8_t *buf;
    uint32_t total = 0;
    int ok = 1;
    int eof = 0;

    while (g_W2Dir[n] != 0 && n + 1 < (uint32_t)(sizeof(path) /
                                                  sizeof(path[0]))) {
        path[n] = g_W2Dir[n];
        ++n;
    }
    for (i = 0; name[i] != 0 && n + 1 < (uint32_t)(sizeof(path) /
                                                     sizeof(path[0])); ++i) {
        path[n++] = (WCHAR)(uint8_t)name[i];
    }
    if (name[i] != 0 || n + 1 >= (uint32_t)(sizeof(path) / sizeof(path[0]))) {
        wf_logf("mtkwifi: W2 file path too long %s", name);
        return 0;
    }
    path[n] = 0;
    us.Buffer = path;
    us.Length = (USHORT)(n * sizeof(WCHAR));
    us.MaximumLength = (USHORT)(us.Length + sizeof(WCHAR));

    wf_zero(&oa, sizeof(oa));
    oa.Length = sizeof(oa);
    oa.ObjectName = &us;
    oa.Attributes = 0x00000240u;
    wf_zero(&iosb, sizeof(iosb));
    st = ZwCreateFile(&handle, 0x00100001u, &oa, &iosb, NULL, 0x80u,
                      7u, 1u, 0x60u, NULL, 0);
    if (!NT_SUCCESS(st) || handle == NULL) {
        wf_logf("mtkwifi: W2 file open failed %s status=%08x",
                name, (uint32_t)st);
        return 0;
    }
    buf = (uint8_t *)ExAllocatePoolWithTag(NonPagedPoolNx,
                                           (SIZE_T)max_size + 1u,
                                           WF_W2_POOL_TAG);
    if (buf == NULL) {
        ZwClose(handle);
        wf_logf("mtkwifi: W2 file allocation failed %s size=%u",
                name, max_size + 1u);
        return 0;
    }
    offset.QuadPart = 0;
    while (ok && !eof) {
        uint32_t remain = (max_size + 1u) - total;
        ULONG chunk;
        IO_STATUS_BLOCK rb;
        if (remain == 0u) {
            wf_logf("mtkwifi: W2 file too large %s max=%u", name, max_size);
            ok = 0;
            break;
        }
        chunk = (remain > 0x10000u) ? 0x10000u : remain;
        wf_zero(&rb, sizeof(rb));
        st = ZwReadFile(handle, NULL, NULL, NULL, &rb, buf + total, chunk,
                        &offset, NULL);
        if (st == WF_STATUS_END_OF_FILE) {
            eof = 1;
            break;
        }
        if (st == STATUS_SUCCESS) {
            if (rb.Information == 0u) {
                eof = 1;
                break;
            }
            total += (uint32_t)rb.Information;
            offset.QuadPart += (LONGLONG)rb.Information;
            continue;
        }
        wf_logf("mtkwifi: W2 file read failed %s status=%08x total=%u",
                name, (uint32_t)st, total);
        ok = 0;
    }
    ZwClose(handle);
    if (ok && (total < min_size || total > max_size)) {
        wf_logf("mtkwifi: W2 file size invalid %s got=%u expect=%u..%u",
                name, total, min_size, max_size);
        ok = 0;
    }
    if (!ok) {
        ExFreePoolWithTag(buf, WF_W2_POOL_TAG);
        return 0;
    }
    *out_buf = buf;
    *out_size = total;
    wf_logf("mtkwifi: W2 file %s loaded size=%u", name, total);
    return 1;
}

static int wf_w2_parse_rom(WIFI_RUN_CTX *c)
{
    uint8_t *p = c->w2.rom;
    uint32_t size = c->w2.rom_size;
    uint32_t i;
    if (p == NULL || size != WF_W2_ROM_FILE_SIZE) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_PRELOAD, 1);
    }
    for (i = 0; i < 14u; ++i) {
        if (p[i] < (uint8_t)'0' || p[i] > (uint8_t)'9') {
            return wf_w2_fail(c, MTK_WIFI_W2_STAGE_PRELOAD, 2);
        }
    }
    if (wf_w2_memcmp(p + 16, (const uint8_t *)"ALPS", 4) ||
        wf_w2_le16(p + 20) != 0x108aU ||
        wf_w2_le16(p + 22) != 0x108aU ||
        wf_w2_le32(p + 24) != 0xf0380000U ||
        wf_w2_le32(p + 28) != 0x04000000U) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_PRELOAD, 3);
    }
    wf_logf("mtkwifi: W2 ROM header ok size=%u payload=%u", size, size - 48u);
    return 1;
}

static int wf_w2_parse_ram(WIFI_RUN_CTX *c)
{
    uint8_t *p = c->w2.ram;
    uint32_t size = c->w2.ram_size;
    const uint8_t *common;
    uint32_t n;
    uint32_t tail;
    uint32_t off = 0;
    uint32_t i;
    uint32_t emi_count = 0;
    uint32_t dyn_count = 0;

    if (p == NULL || size < 36u) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_PRELOAD, 4);
    }
    common = p + size - 36u;
    n = common[2];
    if (n == 0u || n > WF_W2_MAX_REGIONS || common[3] > 2u ||
        size < 36u + 40u * n) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_PRELOAD, 5);
    }
    if (common[0] != 0x12u || common[1] != 0x00u || common[3] != 0x02u) {
        wf_logf("mtkwifi: W2 RAM header mismatch chip=%02x eco=%02x fmt=%u",
                common[0], common[1], common[3]);
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_PRELOAD, 6);
    }
    tail = size - 36u - 40u * n;
    for (i = 0; i < n; ++i) {
        const uint8_t *r = p + tail + 40u * i;
        uint32_t addr = wf_w2_le32(r + 16);
        uint32_t rsize = wf_w2_le32(r + 20);
        uint32_t flags = r[24];
        uint32_t j;
        if ((rsize == 0u && (flags & 0x40u) == 0u) ||
            rsize > tail - off) {
            return wf_w2_fail(c, MTK_WIFI_W2_STAGE_PRELOAD, 0x100u + i);
        }
        if ((uint64_t)addr + (uint64_t)rsize > 0x100000000ULL) {
            return wf_w2_fail(c, MTK_WIFI_W2_STAGE_PRELOAD, 0x200u + i);
        }
        c->w2.regions[i].address = addr;
        c->w2.regions[i].offset = off;
        c->w2.regions[i].size = rsize;
        c->w2.regions[i].features = flags;
        off += rsize;

        if ((flags & 0x80u) != 0u && (flags & 0x40u) == 0u &&
            rsize != 0u) {
            uint32_t dest = addr & 0x00FFFFFFU;
            if ((addr & 0xFF000000U) != 0xF0000000U ||
                dest > WF_EMI_MAP_SIZE || rsize > WF_EMI_MAP_SIZE - dest ||
                (rsize & 3u) != 0u) {
                return wf_w2_fail(c, MTK_WIFI_W2_STAGE_PRELOAD,
                                  0x300u + i);
            }
            if (dest < WF_W2_EMI_ROM_OFFSET + (c->w2.rom_size - 48u) &&
                WF_W2_EMI_ROM_OFFSET < dest + rsize) {
                return wf_w2_fail(c, MTK_WIFI_W2_STAGE_PRELOAD,
                                  0x400u + i);
            }
            if (dest < WF_W2_EMI_ROM_HDR_OFF + 16u &&
                WF_W2_EMI_ROM_HDR_OFF < dest + rsize) {
                return wf_w2_fail(c, MTK_WIFI_W2_STAGE_PRELOAD,
                                  0x500u + i);
            }
            for (j = 0; j < i; ++j) {
                WIFI_W2_REGION *pr = &c->w2.regions[j];
                if ((pr->features & 0x80u) == 0u ||
                    (pr->features & 0x40u) != 0u) continue;
                {
                    uint32_t pd = pr->address & 0x00FFFFFFU;
                    if (dest < pd + pr->size && pd < dest + rsize) {
                        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_PRELOAD,
                                          0x600u + i);
                    }
                }
            }
            ++emi_count;
        } else if ((flags & (0x80u | 0x40u | 0x01u)) == 0u &&
                   rsize != 0u) {
            if (rsize > 0x8000u || (rsize & 3u) != 0u ||
                (addr & 3u) != 0u || addr == 0u) {
                return wf_w2_fail(c, MTK_WIFI_W2_STAGE_PRELOAD,
                                  0x700u + i);
            }
            ++dyn_count;
        }
    }
    if (off != tail && common[4] == 0u) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_PRELOAD, 7);
    }
    if (emi_count == 0u || dyn_count == 0u) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_PRELOAD, 8);
    }
    c->w2.region_count = n;
    c->w2.emi_regions = emi_count;
    c->w2.dyn_regions = dyn_count;
    c->w2res->ram_region_count = n;
    c->w2res->ram_emi_regions = emi_count;
    c->w2res->ram_dyn_regions = dyn_count;
    wf_logf("mtkwifi: W2 RAM image ok regions=%u emi=%u dyn=%u tail=%u used=%u",
            n, emi_count, dyn_count, tail, off);
    return 1;
}

static int wf_w2_parse_nv(WIFI_RUN_CTX *c, const uint8_t *p, uint32_t size,
                          uint32_t source)
{
    MTK_WIFI_W2_RESULT *w2 = c->w2res;
    uint32_t version;
    uint32_t peer;
    uint32_t tags = 0;
    uint32_t at;
    uint32_t used = 0;
    uint32_t mac_any = 0;
    uint32_t mac_lo = 0;
    uint32_t mac_hi = 0;
    uint32_t i;
    uint8_t seen[256];
    static const uint8_t template_mac[6] = { 0, 8, 0x22, 0, 0, 0 };

    if (p == NULL || size < WF_W2_NVRAM_MIN_SIZE ||
        size > MTK_WIFI_NVRAM_MAX) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_PRELOAD, 0x800u);
    }
    version = wf_w2_le16(p);
    peer = wf_w2_le16(p + 2);
    if (version == 0xFFFFU || peer == 0xFFFFU || (p[4] & 1u) != 0u) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_PRELOAD, 0x801u);
    }
    for (i = 0; i < 6u; ++i) {
        mac_any |= p[4 + i];
        if (i < 4u) mac_lo |= (uint32_t)p[4 + i] << (8u * i);
        else mac_hi |= (uint32_t)p[4 + i] << (8u * (i - 4u));
    }
    if (mac_any == 0u || wf_w2_memcmp(p + 4, template_mac, 6) == 0) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_PRELOAD, 0x802u);
    }
    for (i = 0; i < 2u; ++i) {
        uint8_t ch = p[10 + i];
        if (ch != 0u && ch != (uint8_t)'0' &&
            (ch < (uint8_t)'A' || ch > (uint8_t)'Z')) {
            return wf_w2_fail(c, MTK_WIFI_W2_STAGE_PRELOAD, 0x803u);
        }
    }
    if (p[256] != 0u || wf_w2_le16(p + 257) < 3u || p[259] > 1u) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_PRELOAD, 0x804u);
    }
    if (wf_w2_le16(p + 260) > size) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_PRELOAD, 0x805u);
    }
    wf_zero(seen, sizeof(seen));
    at = 256u;
    while (at + 3u <= size) {
        uint32_t tag = p[at];
        uint32_t length = wf_w2_le16(p + at + 1u);
        uint32_t prefix = (at == 256u) ? 256u : 0u;
        if (tag == 0u && length == 0u) {
            used = at;
            break;
        }
        if (seen[tag] != 0u || length > size - at - 3u ||
            length + 3u + prefix > WF_W2_FRAGMENT_MAX) {
            return wf_w2_fail(c, MTK_WIFI_W2_STAGE_PRELOAD, 0x806u + tag);
        }
        seen[tag] = 1;
        ++tags;
        at += 3u + length;
    }
    if (used == 0u || tags == 0u) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_PRELOAD, 0x807u);
    }
    c->w2.nv_source = source;
    w2->nv_source = source;
    w2->wifi_size = size;
    w2->wifi_tags = tags;
    w2->wifi_enabled = p[259];
    w2->wifi_declared_size = wf_w2_le16(p + 260);
    w2->wifi_mac_lo = mac_lo;
    w2->wifi_mac_hi = mac_hi;
    w2->wifi_country = (uint32_t)p[10] | ((uint32_t)p[11] << 8);
    w2->nvram_expected = tags;
    wf_logf("mtkwifi: W2 NVRAM source=%u size=%u tags=%u enabled=%u mac=%02x:%02x:%02x:%02x:%02x:%02x country=%c%c",
            source, size, tags, p[259],
            p[4], p[5], p[6], p[7], p[8], p[9], p[10], p[11]);
    return 1;
}

static int wf_w2_preload(WIFI_RUN_CTX *c, PMTK_WIFI_DEVICE dev)
{
    MTK_WIFI_W2_RESULT *w2 = c->w2res;
    if (dev->NvBlobValid != 0u && dev->NvBlobSize >= WF_W2_NVRAM_MIN_SIZE &&
        dev->NvBlobSize <= MTK_WIFI_NVRAM_MAX) {
        c->w2.nv = dev->NvBlob;
        c->w2.nv_size = dev->NvBlobSize;
        c->w2.nv_owned = 0u;
        if (!wf_w2_parse_nv(c, c->w2.nv, c->w2.nv_size, 2u)) return 0;
    } else {
        uint32_t size = 0;
        if (!wf_w2_read_file("WIFI", WF_W2_NVRAM_MIN_SIZE,
                             MTK_WIFI_NVRAM_MAX, &c->w2.nv, &size)) {
            return wf_w2_fail(c, MTK_WIFI_W2_STAGE_PRELOAD, 0x900u);
        }
        c->w2.nv_size = size;
        c->w2.nv_owned = 1u;
        if (!wf_w2_parse_nv(c, c->w2.nv, size, 1u)) return 0;
    }
    if (!wf_w2_read_file("soc7_0_ram_wmmcu_1b_t_1_hdr.bin",
                         WF_W2_ROM_FILE_SIZE, WF_W2_ROM_FILE_SIZE,
                         &c->w2.rom, &c->w2.rom_size)) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_PRELOAD, 0x901u);
    }
    w2->rom_file_size = c->w2.rom_size;
    if (!wf_w2_parse_rom(c)) return 0;
    if (!wf_w2_read_file("WIFI_RAM_CODE_soc7_0_1b_t_1.bin",
                         WF_W2_RAM_FILE_SIZE, WF_W2_RAM_FILE_SIZE,
                         &c->w2.ram, &c->w2.ram_size)) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_PRELOAD, 0x902u);
    }
    w2->ram_file_size = c->w2.ram_size;
    if (!wf_w2_parse_ram(c)) return 0;
    c->w2.scratch = (uint8_t *)ExAllocatePoolWithTag(NonPagedPoolNx, 8192u,
                                                     WF_W2_POOL_TAG);
    if (c->w2.scratch == NULL) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_PRELOAD, 0x903u);
    }
    return 1;
}

/* ---- EMI staging (0x8E500000) ---- */

static int wf_w2_emi_write_verify(WIFI_RUN_CTX *c, uint32_t off,
                                  const uint8_t *src, uint32_t len)
{
    uint32_t done = 0;
    if (c->wf_emi == NULL || (off & 3u) != 0u || (len & 3u) != 0u ||
        off > WF_EMI_MAP_SIZE || len > WF_EMI_MAP_SIZE - off) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_EMI_STAGE, off);
    }
    while (done < len) {
        uint32_t chunk = len - done;
        uint32_t i;
        if (chunk > 512u) chunk = 512u;
        for (i = 0; i < chunk; i += 4u) {
            const uint8_t *q = src + done + i;
            uint32_t word = (uint32_t)q[0] | ((uint32_t)q[1] << 8) |
                            ((uint32_t)q[2] << 16) | ((uint32_t)q[3] << 24);
            wf_wr(c->wf_emi, off + done + i, word);
        }
        wf_w2_barrier();
        for (i = 0; i < chunk; i += 4u) {
            const uint8_t *q = src + done + i;
            uint32_t word = (uint32_t)q[0] | ((uint32_t)q[1] << 8) |
                            ((uint32_t)q[2] << 16) | ((uint32_t)q[3] << 24);
            uint32_t got = wf_rd(c->wf_emi, off + done + i);
            if (got != word) {
                c->w2.failed_register = off + done + i;
                wf_logf("mtkwifi: W2 EMI verify mismatch off=%08x got=%08x want=%08x",
                        off + done + i, got, word);
                return wf_w2_fail(c, MTK_WIFI_W2_STAGE_EMI_STAGE,
                                  off + done + i);
            }
        }
        done += chunk;
    }
    return 1;
}

static int wf_w2_emi_stage(WIFI_RUN_CTX *c)
{
    MTK_WIFI_W2_RESULT *w2 = c->w2res;
    uint32_t segs = 0;
    uint32_t bytes = 0;
    uint32_t i;
    uint32_t last_at = 0;
    uint32_t last_word = 0;
    uint32_t first_word;
    uint32_t date_word;
    uint32_t coredump_off;

    if (c->w2.rom == NULL || c->w2.ram == NULL) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_EMI_STAGE, 1);
    }
    for (coredump_off = 0; coredump_off < WF_W2_EMI_COREDUMP_LEN;
         coredump_off += 4u) {
        wf_wr(c->wf_emi, WF_W2_EMI_COREDUMP_OFF + coredump_off, 0u);
    }
    wf_w2_barrier();
    w2->emi_coredump_zeroed = 1;

    if (!wf_w2_emi_write_verify(c, WF_W2_EMI_ROM_OFFSET,
                                c->w2.rom + 48u,
                                c->w2.rom_size - 48u)) {
        return 0;
    }
    ++segs;
    bytes += c->w2.rom_size - 48u;
    if (!wf_w2_emi_write_verify(c, WF_W2_EMI_ROM_HDR_OFF,
                                c->w2.rom, 16u)) {
        return 0;
    }
    ++segs;
    bytes += 16u;
    for (i = 0; i < c->w2.region_count; ++i) {
        WIFI_W2_REGION *r = &c->w2.regions[i];
        if ((r->features & 0x80u) == 0u ||
            (r->features & 0x40u) != 0u || r->size == 0u) continue;
        {
            uint32_t dest = r->address & 0x00FFFFFFU;
            if (r->offset > c->w2.ram_size ||
                r->size > c->w2.ram_size - r->offset) {
                return wf_w2_fail(c, MTK_WIFI_W2_STAGE_EMI_STAGE,
                                  0x10u + i);
            }
            if (!wf_w2_emi_write_verify(c, dest,
                                        c->w2.ram + r->offset,
                                        r->size)) {
                return 0;
            }
            last_at = dest + r->size - 4u;
            ++segs;
            bytes += r->size;
        }
    }
    first_word = wf_rd(c->wf_emi, WF_W2_EMI_ROM_OFFSET);
    date_word = wf_rd(c->wf_emi, WF_W2_EMI_ROM_HDR_OFF);
    if (last_at != 0u) last_word = wf_rd(c->wf_emi, last_at);
    w2->emi_segments = segs;
    w2->emi_bytes = bytes;
    w2->emi_verify_ok = 1;
    w2->emi_first_word = first_word;
    w2->emi_date_word = date_word;
    w2->emi_last_word = last_word;
    wf_logf("mtkwifi: W2 EMI staged segments=%u bytes=%u first=%08x date=%08x last=%08x coredump=0",
            segs, bytes, first_word, date_word, last_word);
    return 1;
}

/* ---- WFSYS power-on and ROM release ---- */

static int wf_w2_wfsys_power_on(WIFI_RUN_CTX *c)
{
    MTK_WIFI_W2_RESULT *w2 = c->w2res;
    uint32_t rgu10 = 0;
    uint32_t rgu120 = 0;
    uint32_t rgu140 = 0;
    uint32_t on440 = 0;
    uint32_t hosta10 = 0;
    uint32_t host1a4 = 0;
    uint32_t clk0 = 0;
    uint32_t clk1 = 0;
    uint32_t v = 0;

    if (!wf_conn_ready(c)) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFSYS_POWER, 1);
    }
    if (!wf_w2_rd(c, 0x18000010U, &rgu10) ||
        !wf_w2_rd(c, 0x18000120U, &rgu120) ||
        !wf_w2_rd(c, 0x18000140U, &rgu140) ||
        !wf_w2_rd(c, 0x18001440U, &on440) ||
        !wf_w2_rd(c, 0x18060A10U, &hosta10) ||
        !wf_w2_rd(c, 0x180601A4U, &host1a4) ||
        !wf_w2_rd(c, 0x18012060U, &clk0) ||
        !wf_w2_rd(c, 0x18012070U, &clk1)) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFSYS_POWER, 2);
    }
    if ((rgu10 & 0x80U) != 0u || (rgu120 & 1u) != 0u ||
        (on440 & 0x0AU) != 0u || (hosta10 & (1U << 30)) != 0u ||
        clk1 == 0xFFFFFFFFU) {
        wf_logf("mtkwifi: W2 WFSYS baseline rejected rgu10=%08x rgu120=%08x on440=%08x a10=%08x clk=%08x/%08x",
                rgu10, rgu120, on440, hosta10, clk0, clk1);
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFSYS_POWER, 3);
    }
    c->w2.wfsys_power_initial = rgu10;
    c->w2.wfsys_reset_initial = rgu120;
    c->w2.on440_initial = on440;
    c->w2.host1a4_initial = host1a4;
    c->w2.clk_coex0 = clk0;
    c->w2.clk_coex1 = clk1;

    if (!wf_w2_wr(c, 0x180601A4U, host1a4 | 1U) ||
        !wf_w2_poll(c, 0x180601A4U, 1U, 1U, 20u, 100u, &v)) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFSYS_POWER, 0x20u);
    }
    c->w2.host1a4_touched = 1;

    if ((rgu140 & 1U) == 0u) {
        c->w2.rgu140_initial = rgu140;
        if (!wf_w2_wr(c, 0x18000140U, rgu140 | 1u) ||
            !wf_w2_poll(c, 0x18000140U, 1u, 1u, 20u, 100u, &v)) {
            return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFSYS_POWER, 4);
        }
        c->w2.rgu140_touched = 1;
    }

    if (!wf_w2_wr(c, 0x18001440U, on440 | 1u)) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFSYS_POWER, 5);
    }
    c->w2.on440_touched = 1;
    if (!wf_w2_wr(c, 0x18012064U, 0x01010101U) ||
        !wf_w2_wr(c, 0x18012074U, 0x00000101U)) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFSYS_POWER, 6);
    }
    c->w2.coexist_touched = 1;
    if (!wf_w2_poll(c, 0x18012060U, 0x01010101U, 0x01010101U, 20u, 500u, &v) ||
        !wf_w2_poll(c, 0x18012070U, 0x00000101U, 0x00000101U, 20u, 500u, &v)) {
        wf_logf("mtkwifi: W2 WFSYS coex clock wait failed v=%08x", v);
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFSYS_POWER, 7);
    }

    if (!wf_w2_wr(c, 0x18000010U,
                  0x57460000U | (rgu10 & 0xFFFFU) | 0x80U)) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFSYS_POWER, 8);
    }
    c->w2.wfsys_power_touched = 1;
    if (!wf_w2_poll(c, 0x18060A10U, 1U << 30, 1U << 30, 100u, 1000u, &v)) {
        wf_logf("mtkwifi: W2 WFSYS power ACK timeout a10=%08x", v);
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFSYS_POWER, 9);
    }
    if (!wf_w2_rd(c, 0x18001440U, &v) ||
        !wf_w2_wr(c, 0x18001440U, v & ~1U) ||
        !wf_w2_poll(c, 0x18001444U, 0xA0000000U, 0u, 120u, 1000u, &v)) {
        wf_logf("mtkwifi: W2 WFSYS sleep-protect clear failed v=%08x", v);
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFSYS_POWER, 10);
    }
    if (!wf_conn_ready(c)) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFSYS_POWER, 11);
    }
    if (!wf_w2_poll(c, 0x184C300CU, (1U << 23) | (1U << 21), 0u,
                    150u, 1000u, &v)) {
        wf_logf("mtkwifi: W2 WFSYS slp_prot timeout slp=%08x", v);
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFSYS_POWER, 12);
    }
    if (!wf_w2_poll(c, 0x184B0010U, 0xFFFFFFFFU, 0x02040100U,
                    30u, 1000u, &w2->wfsys_ip)) {
        wf_logf("mtkwifi: W2 WFSYS IP mismatch ip=%08x", w2->wfsys_ip);
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFSYS_POWER, 13);
    }
    w2->wfsys_ip_ok = 1;
    w2->wfsys_powered = 1;
    wf_logf("mtkwifi: W2 WFSYS powered ip=%08x a10=%08x slp=%08x",
            w2->wfsys_ip, wf_rd(c->host, WF_W2_HOST_MON_A10),
            wf_rd(c->wf_slp_on, WF_W2_SLP_STATUS_OFS));
    return 1;
}

static int wf_w2_rom_release(WIFI_RUN_CTX *c)
{
    MTK_WIFI_W2_RESULT *w2 = c->w2res;
    uint32_t old = 0;
    uint32_t v = 0;
    uint32_t actual = 0;
    uint32_t i;

    if (!wf_w2_patch(c, 0x1804B354U, 0x000FFFFFU,
                     (uint32_t)(WF_PA_EMI >> 16))) return 0;
    if (!wf_w2_patch(c, 0x1804B364U, 0x000FFFFFU, 0x00001000U)) return 0;
    if (!wf_w2_patch(c, 0x1804B370U, 0x000FFFFFU, 0x00001C60U)) return 0;
    if (!wf_w2_patch(c, 0x1804B070U, 0xFFFFFFFFU, 0x04000000U)) return 0;
    if (!wf_w2_patch(c, 0x1804B074U, 0xFFFFFFFFU, 0x43FFFFFFU)) return 0;
    if (!wf_w2_patch(c, 0x18000050U, 0xFFFFFFFFU, 0u)) return 0;
    if (!wf_w2_patch(c, 0x18000054U, 0xFFFFFFFFU, 3u)) return 0;
    if (!wf_w2_patch(c, 0x18000070U, 0xFFFFFFFFU, 0u)) return 0;
    if (!wf_w2_patch(c, 0x18000074U, 0xFFFFFFFFU, 1u)) return 0;
    if (!wf_w2_patch(c, 0x184F0440U, 0x900000FFU, 0x90000003U)) return 0;
    if (!wf_w2_patch(c, 0x18400120U, 0xFFFFFFFFU, 0x810F0000U)) return 0;

    /* Match Pearl-XNU's mask: bits outside 0xFFFF021C are reserved/status
     * and must not be forced/compared during restore. */
    if (!wf_w2_save_old(c, 0x18500000U, 0xFFFF021CU, &old)) return 0;
    v = (old & ~(0xFFFF0000U | 0x200U | 0x1CU)) | 0x04F50000U | 0x08U;
    if (!wf_w2_wr(c, 0x18500000U, v) ||
        !wf_w2_rd(c, 0x18500000U, &v) ||
        !wf_w2_wr(c, 0x18500000U, v | 0x200U) ||
        !wf_w2_wr(c, 0x18500000U, v & ~0x200U)) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_ROM_RELEASE, 0x18500000U);
    }
    if (!wf_w2_patch(c, 0x1850000CU, 0x100U, 0x100U)) return 0;
    if (!wf_w2_rd(c, 0x18500000U, &v) ||
        !wf_w2_wr(c, 0x18500000U, v | 0x1CU)) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_ROM_RELEASE, 0x18500000U);
    }
    if (!wf_w2_rd(c, 0x18500000U, &actual) ||
        (actual & 0xFFFF021CU) != 0x04F5001CU) {
        wf_logf("mtkwifi: W2 WFSYS remap verify failed val=%08x", actual);
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_ROM_RELEASE, 0x18500000U);
    }
    if (!wf_w2_patch(c, 0x18060B00U, 0x1U, 0x1U)) return 0;
    if (!wf_w2_patch(c, 0x18060B04U, 0x1FU, 0x0CU)) return 0;

    if (!wf_w2_rd(c, 0x18000120U, &v) || (v & 1U) != 0u) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_ROM_RELEASE, 0x18000120U);
    }
    c->w2.rom_released = 1;
    if (!wf_w2_wr(c, 0x18000120U, v | 1U) ||
        !wf_w2_poll(c, 0x18000120U, 1U, 1U, 20u, 100u, &actual)) {
        wf_logf("mtkwifi: W2 WFSYS CPU release failed reset=%08x", actual);
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_ROM_RELEASE, 0x18000120U);
    }
    wf_logf("mtkwifi: W2 WFSYS CPU released reset=%08x", actual);

    for (i = 0; i < 1001u; ++i) {
        if (!wf_w2_rd(c, 0x18060B10U, &w2->rom_mailbox)) {
            return wf_w2_fail(c, MTK_WIFI_W2_STAGE_ROM_RELEASE,
                              0x18060B10U);
        }
        if (w2->rom_mailbox == 0x00001D1EU) {
            w2->rom_ready = 1;
            w2->rom_polls = i;
            break;
        }
        wf_delay_us(1000u);
    }
    if (!wf_w2_rd(c, 0x184C1604U, &w2->rom_index)) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_ROM_RELEASE, 0x184C1604U);
    }
    if (!w2->rom_ready) {
        wf_logf("mtkwifi: W2 ROM idle timeout mailbox=%08x index=%08x",
                w2->rom_mailbox, w2->rom_index);
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_ROM_RELEASE,
                          0x18060B10U);
    }
    if (c->w2.host1a4_touched != 0u) {
        (void)wf_w2_wr(c, 0x180601A4U, c->w2.host1a4_initial & ~1U);
        c->w2.host1a4_touched = 0u;
    }
    wf_logf("mtkwifi: W2 ROM idle mailbox=%08x polls=%u index=%08x",
            w2->rom_mailbox, w2->rom_polls, w2->rom_index);
    return 1;
}

/* ---- HIF ownership (LPCTL) ---- */

static int wf_w2_acquire_owner(WIFI_RUN_CTX *c)
{
    MTK_WIFI_W2_RESULT *w2 = c->w2res;
    uint32_t control = 0;
    if (!wf_w2_rd(c, 0x18060010U, &control)) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_OWNERSHIP, 1);
    }
    c->w2.lpctl_initial = control;
    w2->lpctl_initial = control;
    if ((control & 4U) != 0u) {
        c->w2.lpctl_requested = 1;
        if (!wf_w2_wr(c, 0x18060010U, 2U) ||
            !wf_w2_poll(c, 0x18060010U, 4U, 0U, 120u, 1000u, &control)) {
            wf_logf("mtkwifi: W2 LPCTL driver-own request failed control=%08x",
                    control);
            return wf_w2_fail(c, MTK_WIFI_W2_STAGE_OWNERSHIP, 2);
        }
        c->w2.lpctl_acquired = 1;
    }
    w2->lpctl_driver_owned = ((control & 4U) == 0u) ? 1U : 0U;
    wf_logf("mtkwifi: W2 LPCTL initial=%08x driver_owned=%u requested=%u",
            c->w2.lpctl_initial, w2->lpctl_driver_owned,
            c->w2.lpctl_requested);
    if (w2->lpctl_driver_owned == 0u) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_OWNERSHIP, 3);
    }
    return 1;
}

static int wf_w2_restore_owner(WIFI_RUN_CTX *c)
{
    MTK_WIFI_W2_RESULT *w2 = c->w2res;
    uint32_t control = 0;
    int ok = 1;
    if (c->w2.lpctl_requested) {
        if (!wf_w2_wr(c, 0x18060010U, 1U) ||
            !wf_w2_poll(c, 0x18060010U, 4U, 4U, 120u, 1000u, &control)) {
            wf_logf("mtkwifi: W2 LPCTL restore failed control=%08x",
                    control);
            ok = 0;
        }
    } else if (!wf_w2_rd(c, 0x18060010U, &control)) {
        ok = 0;
    }
    c->w2.lpctl_restored = ok ? 1U : 0U;
    w2->lpctl_restored_ok = c->w2.lpctl_restored;
    if (ok) wf_logf("mtkwifi: W2 LPCTL restored control=%08x", control);
    return ok;
}

/* ---- AP2WF dynamic window copy (0x18400120 + 0x18500000) ---- */

static int wf_w2_ap2wf_restore(WIFI_RUN_CTX *c)
{
    MTK_WIFI_W2_RESULT *w2 = c->w2res;
    uint32_t current = 0;
    int ok = 1;
    if (c->w2.ap2wf_touched == 0u) {
        c->w2.ap2wf_restore_ok = 1u;
        w2->ap2wf_final = c->w2.ap2wf_original;
        w2->ap2wf_restore_ok = 1u;
        return 1;
    }
    if (!wf_w2_rd(c, 0x18400120U, &current) ||
        current != c->w2.ap2wf_original) {
        if (!wf_w2_wr(c, 0x18400120U, c->w2.ap2wf_original)) ok = 0;
    }
    if (!wf_w2_rd(c, 0x18400120U, &current) ||
        current != c->w2.ap2wf_original) {
        ok = 0;
    }
    w2->ap2wf_final = current;
    c->w2.ap2wf_restore_ok = ok ? 1u : 0u;
    w2->ap2wf_restore_ok = ok ? 1u : 0u;
    if (ok) c->w2.ap2wf_touched = 0u;
    return ok;
}

static int wf_w2_dyn_copy(WIFI_RUN_CTX *c)
{
    MTK_WIFI_W2_RESULT *w2 = c->w2res;
    uint32_t original = 0;
    uint32_t copied = 0;
    uint32_t bytes = 0;
    uint32_t mismatch = 0;
    uint32_t i;

    if (!wf_w2_rd(c, 0x18400120U, &original)) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_AP2WF, 1);
    }
    c->w2.ap2wf_original = original;
    w2->ap2wf_original = original;
    wf_logf("mtkwifi: W2 AP2WF remap original=%08x", original);

    for (i = 0; i < c->w2.region_count; ++i) {
        WIFI_W2_REGION *r = &c->w2.regions[i];
        uint32_t off;
        if ((r->features & (0x80u | 0x40u | 0x01u)) != 0u ||
            r->size == 0u) continue;
        if (r->offset > c->w2.ram_size ||
            r->size > c->w2.ram_size - r->offset ||
            r->size > 0x8000u || (r->size & 3u) != 0u ||
            (r->address & 3u) != 0u || r->address == 0u) {
            return wf_w2_fail(c, MTK_WIFI_W2_STAGE_AP2WF,
                              0x10u + i);
        }
        c->w2.ap2wf_touched = 1;
        if (!wf_w2_wr(c, 0x18400120U, r->address)) {
            return wf_w2_fail(c, MTK_WIFI_W2_STAGE_AP2WF, r->address);
        }
        {
            uint32_t current = 0;
            if (!wf_w2_rd(c, 0x18400120U, &current) ||
                current != r->address) {
                wf_logf("mtkwifi: W2 AP2WF remap verify fail got=%08x want=%08x",
                        current, r->address);
                goto restore;
            }
        }
        for (off = 0; off < r->size; off += 4u) {
            uint32_t word = wf_w2_le32(c->w2.ram + r->offset + off);
            wf_wr(c->wf_ap2wf, off, word);
        }
        wf_w2_barrier();
        {
            uint32_t expected = wf_w2_le32(c->w2.ram + r->offset);
            uint32_t got = wf_rd(c->wf_ap2wf, 0);
            if (got != expected) ++mismatch;
        }
        ++copied;
        bytes += r->size;
        wf_logf("mtkwifi: W2 AP2WF region[%u] addr=%08x size=%u copied=%u",
                i, r->address, r->size, copied);
    }
    if (copied != c->w2.dyn_regions) {
        wf_logf("mtkwifi: W2 AP2WF copied=%u expected=%u",
                copied, c->w2.dyn_regions);
        goto restore;
    }
restore:
    c->w2.dyn_copied = 1;
    c->w2.dyn_bytes = bytes;
    c->w2.dyn_mismatch = mismatch;
    w2->ap2wf_regions = copied;
    w2->ap2wf_bytes = bytes;
    w2->ap2wf_verify_mismatch = mismatch;
    if (!wf_w2_ap2wf_restore(c)) {
        wf_logf("mtkwifi: W2 AP2WF restore failed final=%08x",
                w2->ap2wf_final);
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_AP2WF, 0x100u);
    }
    if (copied != c->w2.dyn_regions) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_AP2WF, 0x101u);
    }
    wf_logf("mtkwifi: W2 AP2WF copied regions=%u bytes=%u mismatch=%u restored=%08x",
            copied, bytes, mismatch, w2->ap2wf_final);
    return 1;
}

/* ---- WFDMA0 host rings in 0xBD000000 ---- */

static int wf_w2_dma_wr(WIFI_RUN_CTX *c, uint32_t off, uint32_t value)
{
    if (c->wf_hif_dma == NULL || (off & 3u) != 0u ||
        off > WF_DMA_MAP_SIZE || WF_DMA_MAP_SIZE - off < 4u) {
        c->w2.failed_register = WF_PA_DMA + off;
        return 0;
    }
    wf_wr(c->wf_hif_dma, off, value);
    return 1;
}

static int wf_w2_dma_rd(WIFI_RUN_CTX *c, uint32_t off, uint32_t *value)
{
    if (c->wf_hif_dma == NULL || (off & 3u) != 0u ||
        off > WF_DMA_MAP_SIZE || WF_DMA_MAP_SIZE - off < 4u) {
        c->w2.failed_register = WF_PA_DMA + off;
        return 0;
    }
    *value = wf_rd(c->wf_hif_dma, off);
    return 1;
}

static int wf_w2_dma_write_bytes(WIFI_RUN_CTX *c, uint32_t off,
                                 const uint8_t *src, uint32_t len)
{
    uint32_t i;
    if ((off & 3u) != 0u || off > WF_DMA_MAP_SIZE ||
        len > WF_DMA_MAP_SIZE - off) return 0;
    for (i = 0; i < len; i += 4u) {
        uint32_t word = 0;
        uint32_t j;
        for (j = 0; j < 4u && i + j < len; ++j)
            word |= (uint32_t)src[i + j] << (8u * j);
        if (!wf_w2_dma_wr(c, off + i, word)) return 0;
    }
    return 1;
}

static int wf_w2_dma_read_bytes(WIFI_RUN_CTX *c, uint32_t off,
                                uint8_t *dst, uint32_t len)
{
    uint32_t i;
    if ((off & 3u) != 0u || off > WF_DMA_MAP_SIZE ||
        len > WF_DMA_MAP_SIZE - off) return 0;
    for (i = 0; i < len; i += 4u) {
        uint32_t word = 0;
        uint32_t j;
        if (!wf_w2_dma_rd(c, off + i, &word)) return 0;
        for (j = 0; j < 4u && i + j < len; ++j)
            dst[i + j] = (uint8_t)(word >> (8u * j));
    }
    return 1;
}

static int wf_w2_read4(WIFI_RUN_CTX *c, uint32_t addr, uint32_t out[4])
{
    uint32_t i;
    for (i = 0; i < 4u; ++i) {
        if (!wf_w2_rd(c, addr + i * 4u, &out[i])) return 0;
    }
    return 1;
}

typedef struct _WF_W2_EXT_REG {
    uint32_t addr;
    uint32_t prefetch;
} WF_W2_EXT_REG;

typedef struct _WF_W2_DMASHDL_PROFILE {
    uint32_t addr;
    uint32_t mask;
    uint32_t value;
} WF_W2_DMASHDL_PROFILE;

/* soc7_0asicConnac2xWfdmaManualPrefetch / xaga full EXT table. */
static const WF_W2_EXT_REG g_wf_w2_ext[WF_W2_EXT_COUNT] = {
    { 0x18024680U, 0x00000004U }, { 0x18024684U, 0x00400004U },
    { 0x18024688U, 0x00800004U }, { 0x1802468CU, 0x00C00004U },
    { 0x18024690U, 0x01000004U }, { 0x18024694U, 0x01400004U },
    { 0x18024698U, 0x01800004U }, { 0x1802469CU, 0x01C00004U },
    { 0x18024600U, 0x02000004U }, { 0x18024604U, 0x02400004U },
    { 0x18024608U, 0x02800004U }, { 0x1802463CU, 0x02C00004U },
    { 0x18024640U, 0x03000004U }, { 0x18024620U, 0x03400004U },
    { 0x18024624U, 0x03800004U }, { 0x18024628U, 0x03C00004U },
    { 0x18024638U, 0x04000004U }
};

/* soc7_0DmashdlInit (hal_dmashdl_soc7_0.c) non-tri-TX profile. */
static const WF_W2_DMASHDL_PROFILE g_wf_w2_dmashdl[WF_W2_DMASHDL_COUNT] = {
    { 0x1802601CU, 0x0FFF0FFFU, 0x00180001U },
    { 0x18026010U, 0xFFFF0000U, 0xFFF00000U },
    { 0x18026020U, 0x0FFF0FFFU, 0x02000010U },
    { 0x18026024U, 0x0FFF0FFFU, 0x02000010U },
    { 0x18026028U, 0x0FFF0FFFU, 0x02000010U },
    { 0x1802602CU, 0x0FFF0FFFU, 0x01FF0010U },
    { 0x18026030U, 0x0FFF0FFFU, 0x00000000U },
    { 0x18026034U, 0x0FFF0FFFU, 0x00000000U },
    { 0x18026038U, 0x0FFF0FFFU, 0x00000000U },
    { 0x1802603CU, 0x0FFF0FFFU, 0x00000000U },
    { 0x18026040U, 0x0FFF0FFFU, 0x00000000U },
    { 0x18026044U, 0x0FFF0FFFU, 0x00000000U },
    { 0x18026048U, 0x0FFF0FFFU, 0x00000000U },
    { 0x1802604CU, 0x0FFF0FFFU, 0x00000000U },
    { 0x18026050U, 0x0FFF0FFFU, 0x00000000U },
    { 0x18026054U, 0x0FFF0FFFU, 0x00000000U },
    { 0x18026058U, 0x0FFF0FFFU, 0x00000000U },
    { 0x1802605CU, 0x0FFF0FFFU, 0x00300030U },
    { 0x18026060U, 0xFFFFFFFFU, 0x21112000U },
    { 0x18026064U, 0xFFFFFFFFU, 0x21112000U },
    { 0x18026068U, 0xFFFFFFFFU, 0x11111000U },
    { 0x1802606CU, 0xFFFFFFFFU, 0x11111000U },
    { 0x18026070U, 0xFFFFFFFFU, 0x76543210U },
    { 0x18026074U, 0xFFFFFFFFU, 0xFEDCBA98U },
    { 0x1802600CU, 0x00010000U, 0x00000000U },
    { 0x18026008U, 0x00FFFFFFU, 0x00048007U }
};

static int wf_w2_wfdma_snapshot(WIFI_RUN_CTX *c)
{
    WIFI_W2_STATE *s = &c->w2;
    uint32_t r;
    uint32_t i;
    if (!wf_w2_rd(c, 0x18024208U, &s->saved_glo) ||
        !wf_w2_rd(c, 0x18024204U, &s->saved_int_ena) ||
        !wf_w2_rd(c, 0x18024200U, &s->saved_int_sta) ||
        s->saved_glo == 0xFFFFFFFFU ||
        s->saved_int_ena == 0xFFFFFFFFU ||
        !wf_w2_read4(c, 0x180243F0U, s->saved_tx15) ||
        !wf_w2_read4(c, 0x18024300U, s->saved_tx0)) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFDMA_INIT, 1);
    }
    for (r = 0; r < WF_W2_RX_RINGS; ++r) {
        if (!wf_w2_read4(c, 0x18024500U + r * 0x10U, s->saved_rx[r])) {
            return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFDMA_INIT,
                              0x10u + r);
        }
    }
    for (i = 0; i < WF_W2_EXT_COUNT; ++i) {
        if (!wf_w2_rd(c, g_wf_w2_ext[i].addr, &s->saved_ext[i])) {
            return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFDMA_INIT,
                              0x50u + i);
        }
    }
    s->dma_snapshot_valid = 1;
    return 1;
}

static int wf_w2_wfdma_record(WIFI_RUN_CTX *c)
{
    MTK_WIFI_W2_RESULT *w2 = c->w2res;
    uint32_t tx15[4], tx0[4], rx[4];
    uint32_t r;
    w2->dma_base = (uint32_t)WF_PA_DMA;
    w2->dma_size = WF_DMA_MAP_SIZE;
    if (!wf_w2_rd(c, 0x18024208U, &w2->wfdma_glo) ||
        !wf_w2_rd(c, 0x18024200U, &w2->wfdma_int_sta) ||
        !wf_w2_rd(c, 0x18024204U, &w2->wfdma_int_ena) ||
        !wf_w2_read4(c, 0x180243F0U, tx15) ||
        !wf_w2_read4(c, 0x18024300U, tx0) ||
        !wf_w2_read4(c, 0x18024500U, rx)) {
        return 0;
    }
    w2->tx15_base = tx15[0]; w2->tx15_count = tx15[1];
    w2->tx15_cidx = tx15[2]; w2->tx15_didx = tx15[3];
    w2->tx0_base = tx0[0]; w2->tx0_count = tx0[1];
    w2->tx0_cidx = tx0[2]; w2->tx0_didx = tx0[3];
    w2->rx0_base = rx[0]; w2->rx0_count = rx[1];
    w2->rx0_cidx = rx[2]; w2->rx0_didx = rx[3];
    for (r = 1; r < WF_W2_RX_RINGS; ++r) {
        if (!wf_w2_read4(c, 0x18024500U + r * 0x10U, rx)) return 0;
        if (r == 1) {
            w2->rx1_base = rx[0]; w2->rx1_count = rx[1];
            w2->rx1_cidx = rx[2]; w2->rx1_didx = rx[3];
        } else if (r == 2) {
            w2->rx2_base = rx[0]; w2->rx2_count = rx[1];
            w2->rx2_cidx = rx[2]; w2->rx2_didx = rx[3];
        } else {
            w2->rx3_base = rx[0]; w2->rx3_count = rx[1];
            w2->rx3_cidx = rx[2]; w2->rx3_didx = rx[3];
        }
    }
    return 1;
}

static int wf_w2_dmashdl_init(WIFI_RUN_CTX *c)
{
    WIFI_W2_STATE *s = &c->w2;
    uint32_t i;
    uint32_t actual = 0;
    uint32_t value = 0;
    uint32_t opt = 0, page = 0, refill = 0, g0 = 0, g15 = 0;

    for (i = 0; i < WF_W2_DMASHDL_COUNT; ++i) {
        if (!wf_w2_rd(c, g_wf_w2_dmashdl[i].addr,
                      &s->dmashdl_original[i])) {
            return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFDMA_INIT,
                              0x40u + i);
        }
    }
    for (i = 0; i < WF_W2_DMASHDL_COUNT; ++i) {
        uint32_t mask = g_wf_w2_dmashdl[i].mask;
        uint32_t want = g_wf_w2_dmashdl[i].value & mask;
        value = (s->dmashdl_original[i] & ~mask) | want;
        s->dmashdl_written = i + 1U;
        if (!wf_w2_wr(c, g_wf_w2_dmashdl[i].addr, value) ||
            !wf_w2_rd(c, g_wf_w2_dmashdl[i].addr, &actual)) {
            return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFDMA_INIT,
                              0x40u + i);
        }
        if ((actual & mask) != want) {
            wf_logf("mtkwifi: W2 DMASHDL verify fail addr=%08x mask=%08x got=%08x want=%08x",
                    g_wf_w2_dmashdl[i].addr, mask, actual & mask, want);
            return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFDMA_INIT,
                              0x100u + i);
        }
    }
    wf_w2_barrier();
    if (!wf_w2_rd(c, 0x18026008U, &opt) ||
        !wf_w2_rd(c, 0x1802600CU, &page) ||
        !wf_w2_rd(c, 0x18026010U, &refill) ||
        !wf_w2_rd(c, 0x18026020U, &g0) ||
        !wf_w2_rd(c, 0x1802605CU, &g15)) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFDMA_INIT, 0x180u);
    }
    if (c->w3res != NULL) {
        c->w3res->dmashdl_ok = 1u;
        c->w3res->dmashdl_opt = opt;
        c->w3res->dmashdl_page = page;
        c->w3res->dmashdl_refill = refill;
        c->w3res->dmashdl_g0 = g0;
        c->w3res->dmashdl_g15 = g15;
    }
    wf_logf("mtkwifi: W2 DMASHDL init opt=%08x page=%08x refill=%08x g0=%08x g15=%08x",
            opt, page, refill, g0, g15);
    return 1;
}

static int wf_w2_wfdma_init(WIFI_RUN_CTX *c)
{
    MTK_WIFI_W2_RESULT *w2 = c->w2res;
    WIFI_W2_STATE *s = &c->w2;
    uint32_t i;
    uint32_t r;
    uint32_t value = 0;
    uint32_t config;
    uint32_t expected;

    if (!wf_w2_wfdma_snapshot(c)) return 0;
    if ((s->saved_glo & (WF_W2_GLO_TX_EN | WF_W2_GLO_RX_EN |
                         WF_W2_GLO_TX_BUSY | WF_W2_GLO_RX_BUSY)) != 0u) {
        wf_logf("mtkwifi: W2 WFDMA not idle GLO=%08x; refusing to program",
                s->saved_glo);
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFDMA_INIT, 2);
    }
    s->dma_touched = 1;
    config = s->saved_glo &
             ~(WF_W2_GLO_TX_EN | WF_W2_GLO_RX_EN | WF_W2_GLO_CHAIN |
               WF_W2_GLO_OMIT_RX | WF_W2_GLO_OMIT_TX |
               WF_W2_GLO_OMIT_RX_P2);
    if (!wf_w2_wr(c, 0x18024208U, config)) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFDMA_INIT, 3);
    }
    if (!wf_w2_wr(c, 0x1802420CU, 0xFFFFFFFFU) ||
        !wf_w2_wr(c, 0x18024280U, 0xFFFFFFFFU)) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFDMA_INIT, 3);
    }
    for (i = 0; i < WF_W2_TX_RING_COUNT * 4U; ++i)
        if (!wf_w2_dma_wr(c, WF_W2_TX_DESC_OFF + i * 4u, 0u))
            return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFDMA_INIT, 4);
    for (i = 0; i < WF_W2_BUF_SIZE / 4U; ++i)
        if (!wf_w2_dma_wr(c, WF_W2_FW_PKT_OFF + i * 4u, 0u))
            return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFDMA_INIT, 5);
    for (i = 0; i < WF_W2_TX_SLOTS * WF_W2_BUF_SIZE / 4U; ++i)
        if (!wf_w2_dma_wr(c, WF_W2_TX_BUF_OFF + i * 4u, 0u))
            return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFDMA_INIT, 6);
    for (i = 0; i < WF_W2_RX_RINGS * WF_W2_RX_COUNT * 16U / 4U; ++i)
        if (!wf_w2_dma_wr(c, WF_W2_RX_DESC_OFF + i * 4u, 0u))
            return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFDMA_INIT, 7);
    for (i = 0; i < WF_W2_TX0_COUNT * 4U; ++i)
        if (!wf_w2_dma_wr(c, WF_W2_TX0_DESC_OFF + i * 4u, 0u))
            return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFDMA_INIT, 8);
    for (i = 0; i < WF_W2_TX0_SLOTS * WF_W2_TX0_BUF_SIZE / 4U; ++i)
        if (!wf_w2_dma_wr(c, WF_W2_TX0_BUF_OFF + i * 4u, 0u))
            return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFDMA_INIT, 9);

    for (r = 0; r < WF_W2_RX_RINGS; ++r) {
        uint32_t desc_off = WF_W2_RX_DESC_OFF +
                            r * WF_W2_RX_COUNT * 16U;
        uint32_t buf_off = WF_W2_RX_BUF_OFF +
                           r * WF_W2_RX_COUNT * WF_W2_BUF_SIZE;
        for (i = 0; i < WF_W2_RX_COUNT; ++i) {
            uint32_t d = desc_off + i * 16u;
            if (!wf_w2_dma_wr(c, d + 0u,
                              (uint32_t)(WF_PA_DMA + buf_off +
                                         i * WF_W2_BUF_SIZE)) ||
                !wf_w2_dma_wr(c, d + 4u,
                              WF_W2_BUF_SIZE << WF_W2_DESC_SDLEN_SHIFT) ||
                !wf_w2_dma_wr(c, d + 8u, 0u) ||
                !wf_w2_dma_wr(c, d + 12u, 0u))
                return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFDMA_INIT,
                                  0x20u + r);
        }
        if (!wf_w2_wr(c, 0x18024500U + r * 0x10U + 0u,
                      (uint32_t)(WF_PA_DMA + desc_off)) ||
            !wf_w2_wr(c, 0x18024500U + r * 0x10U + 4u, WF_W2_RX_COUNT) ||
            !wf_w2_wr(c, 0x18024500U + r * 0x10U + 8u,
                      WF_W2_RX_COUNT - 1U) ||
            !wf_w2_wr(c, 0x18024500U + r * 0x10U + 12u, 0u))
            return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFDMA_INIT,
                              0x30u + r);
        s->rx_cidx[r] = WF_W2_RX_COUNT - 1U;
    }
    if (!wf_w2_wr(c, 0x180243F0U, (uint32_t)(WF_PA_DMA +
                                              WF_W2_TX_DESC_OFF)) ||
        !wf_w2_wr(c, 0x180243F4U, WF_W2_TX_RING_COUNT) ||
        !wf_w2_wr(c, 0x180243F8U, 0u) ||
        !wf_w2_wr(c, 0x180243FCU, 0u) ||
        !wf_w2_wr(c, 0x18024300U, (uint32_t)(WF_PA_DMA +
                                              WF_W2_TX0_DESC_OFF)) ||
        !wf_w2_wr(c, 0x18024304U, WF_W2_TX0_COUNT) ||
        !wf_w2_wr(c, 0x18024308U, 0u) ||
        !wf_w2_wr(c, 0x1802430CU, 0u) ||
        !wf_w2_wr(c, 0x18024204U, 0u) ||
        !wf_w2_wr(c, 0x18024200U, 0xFFFFFFFFU)) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFDMA_INIT, 10);
    }

    /* soc7_0asicConnac2xWfdmaManualPrefetch: clear chain mode, program the
     * full RX/TX EXT table, reset ring pointers and republish RX cidx. */
    if (!wf_w2_rd(c, 0x18024208U, &value) ||
        !wf_w2_wr(c, 0x18024208U, value & ~WF_W2_GLO_CHAIN)) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFDMA_INIT, 0x60u);
    }
    for (i = 0; i < WF_W2_EXT_COUNT; ++i) {
        if (!wf_w2_wr(c, g_wf_w2_ext[i].addr,
                      g_wf_w2_ext[i].prefetch)) {
            return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFDMA_INIT,
                              0x60u + i);
        }
    }
    if (!wf_w2_wr(c, 0x1802420CU, 0xFFFFFFFFU) ||
        !wf_w2_wr(c, 0x18024280U, 0xFFFFFFFFU)) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFDMA_INIT, 0x70u);
    }
    for (r = 0; r < WF_W2_RX_RINGS; ++r) {
        if (!wf_w2_wr(c, 0x18024500U + r * 0x10U + 8u,
                      WF_W2_RX_COUNT - 1U)) {
            return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFDMA_INIT,
                              0x78u + r);
        }
    }
    wf_w2_barrier();

    if (!wf_w2_dmashdl_init(c)) return 0;

    config = (s->saved_glo &
              ~(WF_W2_GLO_TX_EN | WF_W2_GLO_RX_EN | WF_W2_GLO_CHAIN |
                WF_W2_GLO_OMIT_RX | WF_W2_GLO_OMIT_TX |
                WF_W2_GLO_OMIT_RX_P2)) |
             WF_W2_GLO_PDMA_BT_SIZE | WF_W2_GLO_TX_WB_DDONE |
             WF_W2_GLO_DUMMY | WF_W2_GLO_FIFO_LE | WF_W2_GLO_CHAIN |
             WF_W2_GLO_OMIT_RX_P2 | WF_W2_GLO_ADDR_EXT |
             WF_W2_GLO_OMIT_TX | WF_W2_GLO_CLK_GATE_DIS;
    if (!wf_w2_wr(c, 0x18024208U, config) ||
        !wf_w2_rd(c, 0x18024208U, &value) ||
        (value & WF_W2_GLO_CTRL_MASK) !=
            (config & WF_W2_GLO_CTRL_MASK)) {
        wf_logf("mtkwifi: W2 WFDMA GLO config verify failed GLO=%08x want=%08x",
                value, config);
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFDMA_INIT, 11);
    }
    expected = (config & ~(WF_W2_GLO_TX_BUSY | WF_W2_GLO_RX_BUSY)) |
               WF_W2_GLO_TX_EN | WF_W2_GLO_RX_EN;
    if (!wf_w2_wr(c, 0x18024208U,
                  value | WF_W2_GLO_TX_EN | WF_W2_GLO_RX_EN) ||
        !wf_w2_rd(c, 0x18024208U, &value) ||
        (value & (WF_W2_GLO_CTRL_MASK &
                  ~(WF_W2_GLO_TX_BUSY | WF_W2_GLO_RX_BUSY))) !=
            (expected & (WF_W2_GLO_CTRL_MASK &
                         ~(WF_W2_GLO_TX_BUSY | WF_W2_GLO_RX_BUSY)))) {
        wf_logf("mtkwifi: W2 WFDMA enable failed GLO=%08x", value);
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFDMA_INIT, 12);
    }
    wf_w2_barrier();
    if (!wf_w2_wfdma_record(c)) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_WFDMA_INIT, 13);
    }
    s->dma_started = 1;
    s->dma_tx_next = 0;
    wf_logf("mtkwifi: W2 WFDMA init GLO=%08x TX15=%08x/%u/%u/%u TX0=%08x/%u RX0..3=%08x/%08x/%08x/%08x",
            w2->wfdma_glo, w2->tx15_base, w2->tx15_count,
            w2->tx15_cidx, w2->tx15_didx, w2->tx0_base, w2->tx0_count,
            w2->rx0_base, w2->rx1_base, w2->rx2_base, w2->rx3_base);
    return 1;
}

static uint32_t wf_w2_build_cmd(uint8_t *pkt, uint32_t payload_len,
                                uint32_t cid, uint32_t seq, uint32_t flag,
                                uint32_t pq)
{
    uint32_t total = 64u + payload_len;
    uint32_t aligned = (total + 3u) & ~3u;
    if (aligned > 4096u) return 0u;
    wf_zero(pkt, aligned);
    wf_w2_put32(pkt, aligned | (2U << 23));
    wf_w2_put32(pkt + 4, 1U << 16);
    wf_w2_put16(pkt + 32, aligned - 32U);
    wf_w2_put16(pkt + 34, pq);
    pkt[36] = (uint8_t)cid;
    pkt[37] = 0xA0u;
    pkt[38] = (uint8_t)flag;
    pkt[39] = (uint8_t)seq;
    pkt[42] = 0u;
    return aligned;
}

static int wf_w2_tx15_send(WIFI_RUN_CTX *c, const uint8_t *packet,
                           uint32_t bytes, uint32_t *didx_out)
{
    WIFI_W2_STATE *s = &c->w2;
    uint32_t slot = s->dma_tx_next % WF_W2_TX_RING_COUNT;
    uint32_t buf_slot = slot % WF_W2_TX_SLOTS;
    uint32_t buf_off = WF_W2_TX_BUF_OFF + buf_slot * WF_W2_BUF_SIZE;
    uint32_t desc_off = WF_W2_TX_DESC_OFF + slot * 16u;
    uint32_t new_cidx;
    uint32_t i;
    uint32_t didx = 0;
    uint32_t txd1 = 0;

    if (!s->dma_started || packet == NULL || bytes < 32u ||
        bytes > WF_W2_BUF_SIZE || (bytes & 3u) != 0u) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_FW_START, bytes);
    }
    if (!wf_w2_dma_write_bytes(c, buf_off, packet, bytes) ||
        !wf_w2_dma_wr(c, desc_off + 0u,
                      (uint32_t)(WF_PA_DMA + buf_off)) ||
        !wf_w2_dma_wr(c, desc_off + 4u,
                      (bytes << WF_W2_DESC_SDLEN_SHIFT) |
                      WF_W2_TXD_LASTSEC0) ||
        !wf_w2_dma_wr(c, desc_off + 8u, 0u) ||
        !wf_w2_dma_wr(c, desc_off + 12u, 0u)) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_FW_START,
                          WF_PA_DMA + desc_off);
    }
    wf_w2_barrier();
    new_cidx = (slot + 1u) % WF_W2_TX_RING_COUNT;
    if (!wf_w2_wr(c, 0x180243F8U, new_cidx)) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_FW_START, 0x180243F8U);
    }
    for (i = 0; i < 2000u; ++i) {
        if (!wf_w2_rd(c, 0x180243FCU, &didx) ||
            !wf_w2_dma_rd(c, desc_off + 4u, &txd1)) {
            return wf_w2_fail(c, MTK_WIFI_W2_STAGE_FW_START, 0x180243FCU);
        }
        if (didx == new_cidx && (txd1 & WF_W2_DESC_DMADONE) != 0u) {
            s->dma_tx_next = new_cidx;
            if (didx_out != NULL) *didx_out = didx;
            return 1;
        }
        wf_delay_us(1000u);
    }
    c->w2.failed_register = 0x180243FCU;
    wf_logf("mtkwifi: W2 TX15 timeout cidx=%u didx=%u txd1=%08x slot=%u bytes=%u",
            new_cidx, didx, txd1, slot, bytes);
    return wf_w2_fail(c, MTK_WIFI_W2_STAGE_FW_START, 0x180243FCU);
}

static void wf_w2_record_event(WIFI_RUN_CTX *c, const uint8_t *frame,
                               uint32_t len)
{
    uint32_t i;
    uint32_t eid = 0;
    uint32_t seq = 0;
    uint32_t evlen = 0;
    if (frame != NULL && len >= 24u + 4u) {
        evlen = wf_w2_le16(frame + 24u);
        eid = frame[28];
        seq = frame[29];
        for (i = 0; i < 4u; ++i) {
            if (24u + i * 4u + 4u <= len)
                c->w2res->last_event[i] =
                    wf_w2_le32(frame + 24u + i * 4u);
        }
    }
    ++c->w2.event_count;
    if (c->w2.event_count <= 64u) {
        wf_logf("mtkwifi: W2 RX event #%u eid=%02x seq=%u len=%u frame=%u",
                c->w2.event_count, eid, seq, evlen, len);
    }
}

static int wf_w2_rx_poll(WIFI_RUN_CTX *c, uint32_t ring, uint8_t *out,
                         uint32_t capacity, uint32_t *bytes)
{
    WIFI_W2_STATE *s = &c->w2;
    uint32_t didx = 0;
    uint32_t cidx;
    uint32_t pending;
    uint32_t next;
    uint32_t desc_off;
    uint32_t buf_off;
    uint32_t buf_pa = 0;
    uint32_t w1 = 0;
    uint32_t len;
    uint32_t expected_pa;

    if (ring >= WF_W2_RX_RINGS || out == NULL || bytes == NULL ||
        capacity < 64u) return -1;
    *bytes = 0;
    if (!wf_w2_rd(c, 0x18024500U + ring * 0x10U + 12u, &didx)) return -1;
    cidx = s->rx_cidx[ring];
    pending = (didx + WF_W2_RX_COUNT - 1u - cidx) % WF_W2_RX_COUNT;
    if (pending == 0u) return 0;
    next = (cidx + 1u) % WF_W2_RX_COUNT;
    desc_off = WF_W2_RX_DESC_OFF + ring * WF_W2_RX_COUNT * 16u +
               next * 16u;
    if (!wf_w2_dma_rd(c, desc_off + 0u, &buf_pa) ||
        !wf_w2_dma_rd(c, desc_off + 4u, &w1)) return -1;
    if ((w1 & WF_W2_DESC_DMADONE) == 0u) return 0;
    len = (w1 >> WF_W2_DESC_SDLEN_SHIFT) & WF_W2_DESC_SDLEN_MASK;
    buf_off = WF_W2_RX_BUF_OFF + ring * WF_W2_RX_COUNT * WF_W2_BUF_SIZE +
              next * WF_W2_BUF_SIZE;
    expected_pa = (uint32_t)(WF_PA_DMA + buf_off);
    if (len == 0u || len > WF_W2_BUF_SIZE || len > capacity ||
        buf_pa != expected_pa) {
        c->w2.failed_register = expected_pa;
        wf_logf("mtkwifi: W2 RX%u descriptor invalid next=%u len=%u buf=%08x expect=%08x w1=%08x",
                ring, next, len, buf_pa, expected_pa, w1);
        return -1;
    }
    if (!wf_w2_dma_read_bytes(c, buf_off, out, len)) return -1;
    if (!wf_w2_dma_wr(c, desc_off + 4u,
                      WF_W2_BUF_SIZE << WF_W2_DESC_SDLEN_SHIFT) ||
        !wf_w2_dma_wr(c, desc_off + 8u, 0u) ||
        !wf_w2_dma_wr(c, desc_off + 12u, 0u) ||
        !wf_w2_wr(c, 0x18024500U + ring * 0x10U + 8u, next)) {
        return -1;
    }
    s->rx_cidx[ring] = next;
    *bytes = len;
    return 1;
}

static int wf_w2_wfdma_stop(WIFI_RUN_CTX *c)
{
    MTK_WIFI_W2_RESULT *w2 = c->w2res;
    WIFI_W2_STATE *s = &c->w2;
    uint32_t i;
    uint32_t value = 0;
    uint32_t r;
    int ok = 1;
    int disabled = 0;

    if (s->dma_touched == 0u) {
        s->dma_restored = 1;
        w2->dma_cleanup_ok = 1;
        return 1;
    }
    if (!wf_w2_rd(c, 0x18024208U, &value)) ok = 0;
    if (ok) {
        value &= ~(WF_W2_GLO_TX_EN | WF_W2_GLO_RX_EN | WF_W2_GLO_CHAIN |
                   WF_W2_GLO_OMIT_RX | WF_W2_GLO_OMIT_TX |
                   WF_W2_GLO_OMIT_RX_P2);
        if (!wf_w2_wr(c, 0x18024208U, value)) {
            ok = 0;
        } else {
            for (i = 0; i < 200u; ++i) {
                if (!wf_w2_rd(c, 0x18024208U, &value)) {
                    ok = 0;
                    break;
                }
                if ((value & (WF_W2_GLO_TX_BUSY | WF_W2_GLO_RX_BUSY)) == 0u) {
                    disabled = 1;
                    break;
                }
                wf_delay_us(1000u);
            }
            if (!disabled) {
                wf_logf("mtkwifi: W2 WFDMA stop busy timeout GLO=%08x",
                        value);
                ok = 0;
            }
        }
    }
    if (ok) {
        if (!wf_w2_wr(c, 0x1802420CU, 0xFFFFFFFFU) ||
            !wf_w2_wr(c, 0x18024280U, 0xFFFFFFFFU) ||
            !wf_w2_wr(c, 0x18024200U, 0xFFFFFFFFU) ||
            !wf_w2_wr(c, 0x18024204U, 0u)) {
            ok = 0;
        }
    }
    if (ok) {
        for (i = 0; i < 4u; ++i) {
            if (!wf_w2_wr(c, 0x180243F0U + i * 4u, s->saved_tx15[i]) ||
                !wf_w2_wr(c, 0x18024300U + i * 4u, s->saved_tx0[i])) {
                ok = 0;
            }
        }
        for (r = 0; r < WF_W2_RX_RINGS; ++r) {
            for (i = 0; i < 4u; ++i) {
                if (!wf_w2_wr(c, 0x18024500U + r * 0x10U + i * 4u,
                              s->saved_rx[r][i])) ok = 0;
            }
        }
        for (i = 0; i < WF_W2_EXT_COUNT; ++i) {
            if (!wf_w2_wr(c, g_wf_w2_ext[i].addr, s->saved_ext[i])) {
                ok = 0;
            }
        }
        if (!wf_w2_wr(c, 0x18024204U, s->saved_int_ena) ||
            !wf_w2_wr(c, 0x18024208U, s->saved_glo)) {
            ok = 0;
        }
    }
    if (ok) {
        while (s->dmashdl_written > 0u) {
            uint32_t idx = --s->dmashdl_written;
            if (!wf_w2_wr(c, g_wf_w2_dmashdl[idx].addr,
                          s->dmashdl_original[idx])) {
                wf_logf("mtkwifi: W2 DMASHDL restore fail addr=%08x",
                        g_wf_w2_dmashdl[idx].addr);
                ok = 0;
                break;
            }
        }
        if (ok) wf_w2_barrier();
    }
    if (ok && (!wf_w2_rd(c, 0x18024208U, &value) ||
               value != s->saved_glo)) {
        wf_logf("mtkwifi: W2 WFDMA GLO restore mismatch got=%08x want=%08x",
                value, s->saved_glo);
        ok = 0;
    }
    if (!ok) {
        wf_logf("mtkwifi: W2 WFDMA cleanup uncertain; CONN retained GLO=%08x",
                value);
        s->retain_hw = 1;
    } else {
        s->dma_touched = 0;
        s->dma_started = 0;
    }
    s->dma_restored = ok ? 1u : 0u;
    w2->dma_cleanup_ok = ok ? 1u : 0u;
    return ok;
}

/* ---- capability parser and NVRAM fragment builder ---- */

static int wf_w2_parse_cap_event(WIFI_RUN_CTX *c, const uint8_t *frame,
                                 uint32_t frame_len, uint32_t want_seq)
{
    MTK_WIFI_W2_RESULT *w2 = c->w2res;
    const uint8_t *ev;
    uint32_t evlen;
    uint32_t count;
    uint32_t at;
    uint32_t i;
    uint32_t sku = 0;
    uint32_t mac_lo = 0;
    uint32_t mac_hi = 0;
    uint32_t fw_ver = 0;
    uint32_t hw_ver = 0;
    uint32_t adie_id = 0;

    if (frame == NULL || frame_len < 24u + 16u) return 0;
    ev = frame + 24u;
    evlen = wf_w2_le16(ev);
    if (evlen < 16u || evlen > frame_len - 24u) return 0;
    if (ev[4] != 0xECu || ev[5] != (uint8_t)want_seq) return 0;
    count = wf_w2_le16(ev + 12u);
    if (count == 0u || count > 128u || count > (evlen - 16u) / 8u) {
        wf_logf("mtkwifi: W2 NIC_CAP V2 malformed count=%u evlen=%u",
                count, evlen);
        return -1;
    }
    at = 16u;
    for (i = 0; i < count; ++i) {
        uint32_t tag;
        uint32_t blen;
        const uint8_t *b;
        if (at + 8u > evlen) return -1;
        tag = wf_w2_le32(ev + at);
        blen = wf_w2_le32(ev + at + 4u);
        at += 8u;
        if (blen > evlen - at) return -1;
        b = ev + at;
        if (tag == 3u) {
            if (blen < 1u) return -1;
            sku = 1u;
        } else if (tag == 5u && blen >= 16u) {
            uint32_t prod = wf_w2_le16(b);
            uint32_t eco = b[2];
            hw_ver = wf_w2_le32(b + 12u);
            wf_logf("mtkwifi: W2 CAP_V2 HW prod=%04x eco=%u top_ip=%08x",
                    prod, eco, hw_ver);
        } else if (tag == 6u && blen >= 24u) {
            uint32_t fwv = wf_w2_le16(b);
            uint32_t build = wf_w2_le16(b + 2u);
            fw_ver = (build << 16) | fwv;
            wf_logf("mtkwifi: W2 CAP_V2 SW fw=%04x build=%u",
                    fwv, build);
        } else if (tag == 7u && blen >= 6u) {
            uint32_t j;
            for (j = 0; j < 4u; ++j)
                mac_lo |= (uint32_t)b[j] << (8u * j);
            mac_hi = (uint32_t)b[4] | ((uint32_t)b[5] << 8);
            wf_logf("mtkwifi: W2 CAP_V2 MAC %02x:%02x:%02x:%02x:%02x:%02x",
                    b[0], b[1], b[2], b[3], b[4], b[5]);
        } else if (tag == 0x14u && blen >= 4u) {
            adie_id = ((uint32_t)wf_w2_le16(b + 2u) << 16) |
                      wf_w2_le16(b);
        }
        at += blen;
    }
    if (evlen - at > 3u) return -1;
    while (at < evlen) {
        if (ev[at++] != 0u) return -1;
    }
    w2->nic_cap_seen = 1;
    w2->nic_cap_v2 = 1;
    w2->nic_cap_eid = 0xEC;
    w2->nic_cap_seq = want_seq;
    w2->nic_cap_tags = count;
    w2->nic_cap_single_sku = sku;
    w2->nic_cap_parse_ok = 1;
    w2->nic_cap_fw_ver = fw_ver;
    w2->nic_cap_hw_ver = hw_ver;
    w2->nic_cap_adie_id = adie_id;
    w2->nic_cap_mac_lo = mac_lo;
    w2->nic_cap_mac_hi = mac_hi;
    w2->nic_cap_payload0 = wf_w2_le32(ev + 8u);
    w2->nic_cap_payload1 = wf_w2_le32(ev + 12u);
    wf_logf("mtkwifi: W2 GET_NIC_CAPABILITY_V2 ok tags=%u sku=%u",
            count, sku);
    return 1;
}

static int wf_w2_get_capability(WIFI_RUN_CTX *c)
{
    MTK_WIFI_W2_RESULT *w2 = c->w2res;
    uint8_t *pkt = c->w2.scratch;
    uint8_t *frame = c->w2.scratch + 4096u;
    uint32_t total;
    uint32_t i;
    uint32_t didx = 0;

    total = wf_w2_build_cmd(pkt, 0u, 0x8Au, 0x18u, 0u, 0x8000u);
    if (total == 0u || !wf_w2_tx15_send(c, pkt, total, &didx)) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_NIC_CAP, 1);
    }
    w2->nic_cap_tx_ok = 1;
    for (i = 0; i < 2000u; ++i) {
        uint32_t len = 0;
        int r = wf_w2_rx_poll(c, 2u, frame, 4096u, &len);
        if (r < 0) return wf_w2_fail(c, MTK_WIFI_W2_STAGE_NIC_CAP, 2);
        if (r > 0) {
            int p;
            wf_w2_record_event(c, frame, len);
            p = wf_w2_parse_cap_event(c, frame, len, 0x18u);
            if (p > 0) return 1;
            if (p < 0) {
                wf_logf("mtkwifi: W2 NIC_CAP V2 parse error");
            }
        }
        wf_delay_us(1000u);
    }
    wf_logf("mtkwifi: W2 NIC_CAP V2 timeout; trying CID 0x80 fallback");
    total = wf_w2_build_cmd(pkt, 0u, 0x80u, 0x5Au, 1u, 0u);
    if (total == 0u || !wf_w2_tx15_send(c, pkt, total, &didx)) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_NIC_CAP, 3);
    }
    for (i = 0; i < 1000u; ++i) {
        uint32_t len = 0;
        int r = wf_w2_rx_poll(c, 2u, frame, 4096u, &len);
        if (r < 0) return wf_w2_fail(c, MTK_WIFI_W2_STAGE_NIC_CAP, 4);
        if (r > 0) {
            wf_w2_record_event(c, frame, len);
            if (len >= 24u + 8u && frame[29] == 0x5Au) {
                w2->nic_cap_seen = 1;
                w2->nic_cap_fallback = 1;
                w2->nic_cap_eid = frame[28];
                w2->nic_cap_seq = frame[29];
                w2->nic_cap_payload0 = wf_w2_le32(frame + 32u);
                w2->nic_cap_payload1 = wf_w2_le32(frame + 36u);
                w2->nic_cap_parse_ok = 1;
                wf_logf("mtkwifi: W2 GET_NIC_CAPABILITY fallback ok eid=%02x seq=%u p0=%08x p1=%08x",
                        w2->nic_cap_eid, w2->nic_cap_seq,
                        w2->nic_cap_payload0, w2->nic_cap_payload1);
                return 1;
            }
        }
        wf_delay_us(1000u);
    }
    return wf_w2_fail(c, MTK_WIFI_W2_STAGE_NIC_CAP, 5);
}

static int wf_w3_process_packet(WIFI_RUN_CTX *c, uint32_t ring,
                                const uint8_t *buf, uint32_t len);

static int wf_w2_nv_fragment(const uint8_t *p, uint32_t size, uint32_t index,
                             uint8_t *out, uint32_t capacity,
                             uint32_t *used)
{
    uint32_t at = 256u;
    uint32_t start = 0;
    uint32_t i;
    uint32_t length;
    uint32_t end;
    uint32_t bytes;

    if (p == NULL || size < WF_W2_NVRAM_MIN_SIZE || out == NULL ||
        used == NULL || index >= 256u) return 0;
    for (i = 0; i < index; ++i) {
        if (at > size - 3u) return 0;
        length = wf_w2_le16(p + at + 1u);
        if (length > size - at - 3u) return 0;
        at += 3u + length;
        start = at;
    }
    if (at > size - 3u) return 0;
    length = wf_w2_le16(p + at + 1u);
    if (length > size - at - 3u) return 0;
    end = at + 3u + length;
    bytes = end - start;
    if (bytes == 0u || bytes > capacity || bytes > WF_W2_FRAGMENT_MAX)
        return 0;
    wf_copy(out, p + start, bytes);
    *used = bytes;
    return 1;
}

static int wf_w2_send_nvram_seq(WIFI_RUN_CTX *c, uint32_t start_seq)
{
    MTK_WIFI_W2_RESULT *w2 = c->w2res;
    uint8_t *pkt = c->w2.scratch;
    uint8_t *frag = c->w2.scratch + 2048u;
    uint8_t *frame = c->w2.scratch + 4096u;
    uint32_t tags = w2->nvram_expected;
    uint32_t idx;
    uint32_t total;

    if (tags == 0u || tags > 255u) {
        return wf_w2_fail(c, MTK_WIFI_W2_STAGE_NVRAM, 1);
    }
    for (idx = 0; idx < tags; ++idx) {
        uint32_t used = 0;
        uint32_t seq = start_seq + idx;
        uint32_t didx = 0;
        uint32_t j;
        if (!wf_w2_nv_fragment(c->w2.nv, c->w2.nv_size, idx, frag, 1600u,
                               &used)) {
            w2->nvram_failed_index = idx;
            return wf_w2_fail(c, MTK_WIFI_W2_STAGE_NVRAM, 0x10u + idx);
        }
        total = wf_w2_build_cmd(pkt, WF_W2_FRAGMENT_MAX, 0x48u, seq,
                                1u, 0x8000u);
        if (total == 0u) {
            w2->nvram_failed_index = idx;
            return wf_w2_fail(c, MTK_WIFI_W2_STAGE_NVRAM, 2);
        }
        wf_copy(pkt + 64u, frag, used);
        if (!wf_w2_tx15_send(c, pkt, total, &didx)) {
            w2->nvram_failed_index = idx;
            return wf_w2_fail(c, MTK_WIFI_W2_STAGE_NVRAM, 0x20u + idx);
        }
        for (j = 0; j < 16u; ++j) {
            uint32_t len = 0;
            int r = wf_w2_rx_poll(c, 2u, frame, 4096u, &len);
            if (r < 0) {
                w2->nvram_failed_index = idx;
                return wf_w2_fail(c, MTK_WIFI_W2_STAGE_NVRAM, 3);
            }
            if (r == 0) break;
            if (c->w3res != NULL) {
                (void)wf_w3_process_packet(c, 2u, frame, len);
            } else {
                wf_w2_record_event(c, frame, len);
            }
        }
        ++w2->nvram_fragments;
        w2->nvram_bytes_sent += used;
        w2->nvram_last_used = used;
        if (idx < 3u || idx + 1u == tags) {
            wf_logf("mtkwifi: W2 NVRAM fragment %u/%u seq=%u used=%u tx=1",
                    idx + 1u, tags, seq, used);
        }
        wf_delay_us(1000u);
    }
    w2->nvram_ok = 1;
    wf_logf("mtkwifi: W2 NVRAM complete fragments=%u bytes=%u last=%u tags=%u",
            w2->nvram_fragments, w2->nvram_bytes_sent,
            w2->nvram_last_used, tags);
    return 1;
}

static int wf_w2_cleanup(WIFI_RUN_CTX *c)
{
    MTK_WIFI_W2_RESULT *w2 = c->w2res;
    int ok = 1;
    uint32_t v = 0;

    if (c->w2.dma_touched != 0u) {
        if (!wf_w2_wfdma_stop(c)) {
            ok = 0;
            c->w2.retain_hw = 1;
        }
    } else {
        w2->dma_cleanup_ok = 1;
    }
    if (!wf_w2_ap2wf_restore(c)) ok = 0;

    if (c->w2.retain_hw == 0u) {
        if (!wf_w2_restore_owner(c)) ok = 0;
        if (c->w2.rom_released != 0u) {
            if (wf_w2_wr(c, 0x18000120U, c->w2.wfsys_reset_initial) &&
                wf_w2_poll(c, 0x18000120U, 1u, 0u, 20u, 100u, &v)) {
                w2->wfsys_reset_restored = 1;
            } else {
                w2->wfsys_reset_restored = 0;
                ok = 0;
            }
        } else {
            w2->wfsys_reset_restored =
                (((c->w2.wfsys_reset_initial & 1u) == 0u) ? 1U : 0U);
        }
        if (!wf_w2_restore_saved(c)) {
            w2->rom_config_restored_ok = 0;
            ok = 0;
        } else {
            w2->rom_config_restored_ok = 1;
        }
        if (c->w2.wfsys_power_touched != 0u) {
            int off_ok = 1;
            uint32_t power_restore;
            if (!wf_w2_rd(c, 0x18001440U, &v) ||
                !wf_w2_wr(c, 0x18001440U, v | 1u)) {
                off_ok = 0;
            }
            if (off_ok &&
                !wf_w2_poll(c, 0x18001444U, 0xA2000000U, 0xA2000000U,
                            120u, 1000u, &v)) {
                wf_logf("mtkwifi: W2 WFSYS protect wait failed on444=%08x",
                        v);
                off_ok = 0;
            }
            power_restore = 0x57460000U |
                            (c->w2.wfsys_power_initial & 0xFFFFU);
            if (off_ok &&
                (!wf_w2_wr(c, 0x18000010U, power_restore) ||
                 !wf_w2_poll(c, 0x18060A10U, 1U << 30, 0u, 120u, 1000u,
                             &v))) {
                wf_logf("mtkwifi: W2 WFSYS power-off timeout a10=%08x", v);
                off_ok = 0;
            }
            if (off_ok) {
                w2->wfsys_power_restored = 1;
                c->w2.wfsys_power_touched = 0;
            } else {
                w2->wfsys_power_restored = 0;
                c->w2.retain_hw = 1;
            }
            if (!off_ok) {
                ok = 0;
            }
        } else {
            w2->wfsys_power_restored = 1;
        }
        if (c->w2.retain_hw == 0u) {
            if (c->w2.coexist_touched != 0u) {
                wf_w2_wr(c, 0x18012068U, 0x01010101U & ~c->w2.clk_coex0);
                wf_w2_wr(c, 0x18012078U, 0x00000101U & ~c->w2.clk_coex1);
                if (!wf_w2_poll(c, 0x18012060U, 0xFFFFFFFFU,
                                c->w2.clk_coex0, 20u, 500u, NULL) ||
                    !wf_w2_poll(c, 0x18012070U, 0xFFFFFFFFU,
                                c->w2.clk_coex1, 20u, 500u, NULL)) {
                    wf_logf("mtkwifi: W2 coex restore wait failed");
                    ok = 0;
                } else {
                    c->w2.coexist_touched = 0;
                }
            }
            if (c->w2.on440_touched != 0u) {
                wf_w2_wr(c, 0x18001440U, c->w2.on440_initial);
                c->w2.on440_touched = 0;
            }
            if (c->w2.rgu140_touched != 0u) {
                wf_w2_wr(c, 0x18000140U, c->w2.rgu140_initial);
                c->w2.rgu140_touched = 0;
            }
            if (c->w2.host1a4_touched != 0u) {
                wf_w2_wr(c, 0x180601A4U, c->w2.host1a4_initial & ~1U);
                c->w2.host1a4_touched = 0;
            }
        }
    } else {
        w2->lpctl_restored_ok = 0;
        w2->rom_config_restored_ok = 0;
        w2->wfsys_power_restored = 0;
        w2->wfsys_reset_restored = 0;
    }

    if (c->w2.retain_hw == 0u && c->pp.touched != 0) {
        if (!wf_power_cleanup(c)) ok = 0;
    } else if (c->w2.retain_hw != 0u) {
        c->res->cleanup_ok = 0;
        c->res->power_restore_ok = 0;
        c->res->protection_restored_ok = 0;
        c->res->ldo_restore_ok = 0;
        ok = 0;
    } else {
        c->res->cleanup_ok = 1;
        c->res->power_restore_ok = 1;
        c->res->protection_restored_ok = 1;
        c->res->ldo_restore_ok = 1;
    }
    w2->cleanup_ok = ok ? 1U : 0U;
    return ok;
}

static void wf_w2_free_buffers(WIFI_RUN_CTX *c)
{
    if (c->w2.scratch != NULL) {
        ExFreePoolWithTag(c->w2.scratch, WF_W2_POOL_TAG);
        c->w2.scratch = NULL;
    }
    if (c->w2.nv_owned != 0u && c->w2.nv != NULL) {
        ExFreePoolWithTag(c->w2.nv, WF_W2_POOL_TAG);
        c->w2.nv = NULL;
        c->w2.nv_owned = 0u;
    }
    if (c->w2.rom != NULL) {
        ExFreePoolWithTag(c->w2.rom, WF_W2_POOL_TAG);
        c->w2.rom = NULL;
    }
    if (c->w2.ram != NULL) {
        ExFreePoolWithTag(c->w2.ram, WF_W2_POOL_TAG);
        c->w2.ram = NULL;
    }
}

/* ------------------------------------------------------------------------- */
/* W2 run orchestration                                                       */
/* ------------------------------------------------------------------------- */
static NTSTATUS wf_run_w2(PMTK_WIFI_DEVICE dev)
{
    WIFI_RUN_CTX *c = &dev->Run;
    MTK_WIFI_W2_RESULT *w2 = &dev->LastResultW2;
    MTK_WIFI_W1_RESULT *r = &w2->w1;
    int pass = 0;
    int common_touched = 0;
    int common_powered = 0;
    uint32_t i;
    uint32_t ready_val = 0;
    uint32_t polls = 0;
    uint32_t pkt_total = 0;

    wf_zero(w2, sizeof(*w2));
    w2->version = MTK_WIFI_W2_UAPI_VERSION;
    w2->size = (uint32_t)sizeof(*w2);
    wf_zero(r, sizeof(*r));
    r->version = MTK_WIFI_UAPI_VERSION;
    r->size = (uint32_t)sizeof(*r);
    for (i = 0; i < MTK_WIFI_LDO_FIELD_COUNT; ++i) r->ldo_final[i] = 0xFFFFFFFFU;

    wf_zero(c, sizeof(*c));
    c->res = r;
    c->w2res = w2;
    for (i = 0; i < MTK_WIFI_LDO_FIELD_COUNT; ++i)
        c->supplies[i] = g_supply_template[i];

    wf_logf("mtkwifi: W2 start uapi=%u result_size=%u firmware_dir=C:\\Windows\\System32\\drivers\\mtkwifi",
            w2->version, w2->size);

    if (!wf_w2_preload(c, dev)) {
        goto finish;
    }
    if (!wf_map_all(c)) {
        wf_w2_fail(c, MTK_WIFI_W2_STAGE_MMAP, 1);
        goto finish;
    }
    if (!wf_pmif_probe(c)) {
        wf_w2_fail(c, MTK_WIFI_W2_STAGE_W1_BRINGUP, 0x100u);
        goto finish;
    }
    if (!wf_power_on(c)) {
        common_touched = 1;
        wf_w2_fail(c, MTK_WIFI_W2_STAGE_W1_BRINGUP, 0x200u);
        goto cleanup;
    }
    common_touched = 1;
    if (!wf_identify(c)) {
        wf_w2_fail(c, MTK_WIFI_W2_STAGE_W1_BRINGUP, 0x300u);
        goto cleanup;
    }
    if (!wf_d_die_cfg(c)) {
        wf_w2_fail(c, MTK_WIFI_W2_STAGE_W1_BRINGUP, 0x400u);
        goto cleanup;
    }
    if (!wf_conn_pos3(c)) {
        wf_w2_fail(c, MTK_WIFI_W2_STAGE_W1_BRINGUP, 0x500u);
        goto cleanup;
    }
    if (!wf_wt_slp_adie_cfg(c)) {
        wf_w2_fail(c, MTK_WIFI_W2_STAGE_W1_BRINGUP, 0x600u);
        goto cleanup;
    }
    if (!wf_adie_prep(c)) {
        wf_w2_fail(c, MTK_WIFI_W2_STAGE_W1_BRINGUP, 0x700u);
        goto cleanup;
    }
    common_powered = 1;

    if (!wf_w2_map(c)) goto cleanup;
    if (!wf_w2_wfsys_power_on(c)) goto cleanup;
    if (!wf_w2_emi_stage(c)) goto cleanup;
    if (!wf_w2_rom_release(c)) goto cleanup;
    if (!wf_w2_acquire_owner(c)) goto cleanup;
    if (!wf_w2_wfdma_init(c)) goto cleanup;
    if (!wf_w2_dyn_copy(c)) goto cleanup;

    pkt_total = wf_w2_build_cmd(c->w2.scratch, 8u, 0x41u, 1u, 0u, 0x8000u);
    if (pkt_total == 0u ||
        !wf_w2_tx15_send(c, c->w2.scratch, pkt_total, NULL)) {
        wf_w2_fail(c, MTK_WIFI_W2_STAGE_FW_START, 1);
        goto cleanup;
    }
    w2->fw_start_tx_ok = 1;
    wf_logf("mtkwifi: W2 FW_START sent cid=41 seq=1");

    for (polls = 0; polls < 3000u; ++polls) {
        if (!wf_w2_rd(c, 0x180600F0U, &ready_val)) {
            wf_w2_fail(c, MTK_WIFI_W2_STAGE_N9_READY, 1);
            goto cleanup;
        }
        if ((ready_val & WF_W2_READY_BITS) == WF_W2_READY_BITS) {
            w2->n9_ready = 1;
            w2->n9_ready_value = ready_val;
            w2->n9_polls = polls;
            break;
        }
        wf_delay_us(1000u);
    }
    if (!w2->n9_ready) {
        w2->n9_ready_value = ready_val;
        w2->n9_polls = polls;
        wf_logf("mtkwifi: W2 N9 ready timeout value=%08x", ready_val);
        wf_w2_fail(c, MTK_WIFI_W2_STAGE_N9_READY, ready_val);
        goto cleanup;
    }
    w2->ready_reg = ready_val;
    wf_logf("mtkwifi: W2 N9 ready value=%08x polls=%u",
            ready_val, polls);

    /* Drain FW_START CMD_RESULT and record it (diagnostic if late). */
    for (i = 0; i < 200u; ++i) {
        uint32_t len = 0;
        uint8_t *frame = c->w2.scratch + 4096u;
        int rr = wf_w2_rx_poll(c, 2u, frame, 4096u, &len);
        if (rr < 0) {
            wf_w2_fail(c, MTK_WIFI_W2_STAGE_N9_READY, 2);
            goto cleanup;
        }
        if (rr > 0) {
            wf_w2_record_event(c, frame, len);
            if (len >= 24u + 12u && frame[28] == 1u &&
                frame[29] == 1u) {
                w2->fw_start_result_seen = 1;
                w2->fw_start_status = frame[32];
                w2->fw_start_cid = frame[33];
                w2->fw_start_seq = frame[29];
                wf_logf("mtkwifi: W2 FW_START result seen status=%u cid=%02x seq=%u",
                        w2->fw_start_status, w2->fw_start_cid,
                        w2->fw_start_seq);
                break;
            }
            continue;
        }
        wf_delay_us(1000u);
    }

    if (!wf_w2_get_capability(c)) goto cleanup;
    if (!wf_w2_send_nvram_seq(c, 0x20u)) goto cleanup;
    (void)wf_w2_wfdma_record(c);
    pass = 1;

cleanup:
    if (common_touched) {
        (void)wf_w2_cleanup(c);
    } else {
        w2->cleanup_ok = 1;
        w2->dma_cleanup_ok = 1;
        w2->ap2wf_restore_ok = 1;
        w2->rom_config_restored_ok = 1;
        w2->wfsys_power_restored = 1;
        w2->wfsys_reset_restored = 1;
    }
    (void)common_powered;

finish:
    if (c->w2.fail_stage != 0u) {
        wf_logf("mtkwifi: W2 FAIL stage=%u (%s) detail=%08x cleanup=%u wfdma_cleanup=%u ap2wf_restore=%u",
                c->w2.fail_stage,
                (c->w2.fail_stage == MTK_WIFI_W2_STAGE_PRELOAD) ? "PRELOAD" :
                (c->w2.fail_stage == MTK_WIFI_W2_STAGE_MMAP) ? "MMAP" :
                (c->w2.fail_stage == MTK_WIFI_W2_STAGE_W1_BRINGUP) ? "W1_BRINGUP" :
                (c->w2.fail_stage == MTK_WIFI_W2_STAGE_WFSYS_POWER) ? "WFSYS_POWER" :
                (c->w2.fail_stage == MTK_WIFI_W2_STAGE_EMI_STAGE) ? "EMI_STAGE" :
                (c->w2.fail_stage == MTK_WIFI_W2_STAGE_ROM_RELEASE) ? "ROM_RELEASE" :
                (c->w2.fail_stage == MTK_WIFI_W2_STAGE_OWNERSHIP) ? "OWNERSHIP" :
                (c->w2.fail_stage == MTK_WIFI_W2_STAGE_WFDMA_INIT) ? "WFDMA_INIT" :
                (c->w2.fail_stage == MTK_WIFI_W2_STAGE_AP2WF) ? "AP2WF" :
                (c->w2.fail_stage == MTK_WIFI_W2_STAGE_FW_START) ? "FW_START" :
                (c->w2.fail_stage == MTK_WIFI_W2_STAGE_N9_READY) ? "N9_READY" :
                (c->w2.fail_stage == MTK_WIFI_W2_STAGE_NIC_CAP) ? "NIC_CAP" :
                (c->w2.fail_stage == MTK_WIFI_W2_STAGE_NVRAM) ? "NVRAM" :
                (c->w2.fail_stage == MTK_WIFI_W2_STAGE_DMA_STOP) ? "DMA_STOP" :
                (c->w2.fail_stage == MTK_WIFI_W2_STAGE_ROM_RESTORE) ? "ROM_RESTORE" :
                (c->w2.fail_stage == MTK_WIFI_W2_STAGE_WFSYS_OFF) ? "WFSYS_OFF" :
                (c->w2.fail_stage == MTK_WIFI_W2_STAGE_POWER_OFF) ? "POWER_OFF" :
                "OTHER",
                c->w2.fail_detail, w2->cleanup_ok, w2->dma_cleanup_ok,
                w2->ap2wf_restore_ok);
    }
    wf_pmif_sync(c);
    if (!common_touched) {
        w2->cleanup_ok = 1;
        w2->dma_cleanup_ok = 1;
        w2->ap2wf_restore_ok = 1;
        w2->rom_config_restored_ok = 1;
        w2->wfsys_power_restored = 1;
        w2->wfsys_reset_restored = 1;
        r->cleanup_ok = 1;
        r->power_restore_ok = 1;
        r->protection_restored_ok = 1;
        r->ldo_restore_ok = 1;
    }
    r->error_stage = c->fail_stage;
    r->error_detail = c->fail_detail;
    if (c->w2.fail_stage != 0u) {
        w2->error_stage = c->w2.fail_stage;
        w2->error_detail = c->w2.fail_detail;
    }
    w2->failed_register = c->w2.failed_register;
    r->success = (common_powered && c->w2.fail_stage == 0u &&
                  w2->cleanup_ok != 0u) ? 1U : 0U;
    w2->success = (pass && w2->cleanup_ok != 0u &&
                   c->w2.fail_stage == 0u) ? 1U : 0U;

    wf_logf("mtkwifi: W2 done success=%u stage=%u detail=%08x w1_common=%u cleanup=%u dma_cleanup=%u lpctl=%u wfsys_off=%u",
            w2->success, w2->error_stage, w2->error_detail,
            r->success, w2->cleanup_ok, w2->dma_cleanup_ok,
            w2->lpctl_restored_ok, w2->wfsys_power_restored);
    wf_logf("mtkwifi: W2 summary emi=%u/%u ap2wf=%u/%u wfdma_glo=%08x n9=%u/%08x nic_cap=%u/%u/%u tags=%u nvram=%u/%u wfsys_ip=%08x rom=%08x",
            w2->emi_segments, w2->emi_bytes, w2->ap2wf_regions,
            w2->ap2wf_bytes, w2->wfdma_glo, w2->n9_ready,
            w2->n9_ready_value, w2->nic_cap_seen, w2->nic_cap_v2,
            w2->nic_cap_parse_ok, w2->nic_cap_tags,
            w2->nvram_fragments, w2->nvram_expected, w2->wfsys_ip,
            w2->rom_mailbox);

    wf_w2_free_buffers(c);
    wf_unmap_all(c);
    dev->HasResultW2 = 1;
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------------- */
/* W3: control initialization + 2.4/5GHz scan + Beacon/ProbeResp parsing      */
/* ------------------------------------------------------------------------- */

#define WF_W3_SCAN_CMD_BYTES        (64U + 1188U)
#define WF_W3_RX_SW_TYPE_MASK       0x380FU
#define WF_W3_RX_SW_FRAME           0x3801U
#define WF_W3_RX_EVENT_OFS          24U
#define WF_W3_SCAN_ROUNDS           2U
#define WF_W3_SCAN_POLL_MAX         8000U
#define WF_W3_POWER_LIMIT_BYTES     (64U + 8U + 61U * 24U)

/* Pre-FW PHY Action (CID 0x08) carrying NVRAM 2G/5G/system + 6G common TLVs
 * plus COM_FEM/LAA capability TLVs.  Mirrors Pearl-XNU live_phy_action(). */
#define WF_W3_PHY_ACTION_CMD        0x08U
#define WF_W3_PHY_ACTION_EVENT      0x05U
#define WF_W3_PHY_ACTION_MAGIC      0x556789AAU
#define WF_W3_PHY_TAG_NVRAM         0U
#define WF_W3_PHY_TAG_CAL           1U
#define WF_W3_PHY_TAG_COM_FEM       2U
#define WF_W3_PHY_TAG_LAA           3U
#define WF_W3_PHY_FORCE_CAL_REQ     0x01U
#define WF_W3_PHY_FORCE_CAL_RSP     0x81U
#define WF_W3_PHY_NVRAM_MAX         512U
#define WF_W3_PHY_FEM_BYTES         104U
#define WF_W3_PHY_LAA_BYTES         40U
#define WF_W3_PHY_HEADER_BYTES      8U
#define WF_W3_PHY_PAYLOAD_MAX       (WF_W3_PHY_HEADER_BYTES + 8U + 4U + \
                                     WF_W3_PHY_NVRAM_MAX + 4U + \
                                     WF_W3_PHY_FEM_BYTES + 4U + \
                                     WF_W3_PHY_LAA_BYTES)
#define WF_W3_PHY_POLL_MAX          5000U

/* yuechu.dts CONNFEM ANTSEL pinmux (MT6895 GPIO mode registers at
 * 0x10005000): GPIO76/77 mode4 (reg 0x390 bits16/20),
 * GPIO176..185 mode1 (reg 0x460 bits0..31, reg 0x470 bits0/4),
 * GPIO188..190 mode2 (reg 0x470 bits16/20/24).  Only our masks are
 * RMW-ed and restored so unrelated pins in the same word are preserved. */
#define WF_W3_FEM_GPIO_OFS0        0x390U
#define WF_W3_FEM_GPIO_MASK0       0x00FF0000U
#define WF_W3_FEM_GPIO_VAL0        0x00440000U
#define WF_W3_FEM_GPIO_OFS1        0x460U
#define WF_W3_FEM_GPIO_MASK1       0xFFFFFFFFU
#define WF_W3_FEM_GPIO_VAL1        0x11111111U
#define WF_W3_FEM_GPIO_OFS2        0x470U
#define WF_W3_FEM_GPIO_MASK2       0x0FFF00FFU
#define WF_W3_FEM_GPIO_VAL2        0x02220011U
#define WF_W3_FEM_PINMUX_REGS      3U
#define WF_W3_FEM_PIN_COUNT_MAX    32U

typedef struct _WF_W3_FEM_PIN {
    uint8_t antsel;
    uint8_t fem;
    uint8_t polarity;
} WF_W3_FEM_PIN;

typedef struct _WF_W3_FEM_PROFILE {
    const char *name;
    uint32_t id;
    uint8_t wfg_vid;
    uint8_t wfg_pid;
    uint8_t wfa_vid;
    uint8_t wfa_pid;
    const WF_W3_FEM_PIN *pins;
    uint32_t pin_count;
    uint8_t use_pinmux;
    uint8_t open_loop;
} WF_W3_FEM_PROFILE;

typedef struct _WF_W3_PINMUX_REG {
    uint32_t offset;
    uint32_t mask;
    uint32_t value;
} WF_W3_PINMUX_REG;

static const WF_W3_PINMUX_REG g_wf_w3_pinmux[WF_W3_FEM_PINMUX_REGS] = {
    { WF_W3_FEM_GPIO_OFS0, WF_W3_FEM_GPIO_MASK0, WF_W3_FEM_GPIO_VAL0 },
    { WF_W3_FEM_GPIO_OFS1, WF_W3_FEM_GPIO_MASK1, WF_W3_FEM_GPIO_VAL1 },
    { WF_W3_FEM_GPIO_OFS2, WF_W3_FEM_GPIO_MASK2, WF_W3_FEM_GPIO_VAL2 },
};

static const WF_W3_FEM_PIN g_wf_w3_fem_pins_7207c[] = {
    { 0, 0x03, 0 }, { 1, 0x02, 0 }, { 2, 0x04, 0 }, { 3, 0x0B, 0 },
    { 8, 0x83, 0 }, { 9, 0x82, 0 }, { 10, 0x84, 0 },
    { 4, 0x4A, 0 }, { 20, 0x4B, 0 }, { 6, 0x4C, 0 }, { 7, 0x41, 0 },
    { 11, 0xCA, 0 }, { 21, 0xCB, 0 }, { 12, 0xCC, 0 }, { 5, 0xC1, 0 },
};

static const WF_W3_FEM_PIN g_wf_w3_fem_pins_7205c[] = {
    { 0, 0x03, 0 }, { 1, 0x02, 0 }, { 2, 0x04, 0 }, { 3, 0x0B, 0 },
    { 8, 0x83, 0 }, { 9, 0x82, 0 }, { 10, 0x84, 0 },
    { 4, 0x4C, 0 }, { 20, 0x4D, 0 }, { 6, 0x4E, 0 }, { 7, 0x4B, 0 },
    { 11, 0xCC, 0 }, { 21, 0xCD, 0 }, { 12, 0xCE, 0 }, { 5, 0xCB, 0 },
};

static const WF_W3_FEM_PIN g_wf_w3_fem_pins_qm[] = {
    { 0, 0x03, 0 }, { 1, 0x02, 0 }, { 2, 0x04, 0 }, { 3, 0x0B, 0 },
    { 8, 0x83, 0 }, { 9, 0x82, 0 }, { 10, 0x84, 0 },
    { 4, 0x4A, 0 }, { 20, 0x4B, 0 }, { 6, 0x4C, 0 },
    { 11, 0xCA, 0 }, { 21, 0xCB, 0 }, { 12, 0xCC, 0 },
};

static const WF_W3_FEM_PROFILE g_wf_w3_fem_profiles[] = {
    { "nofem", 0x00000000U, 0, 0, 0, 0, NULL, 0, 0, 0 },
    { "wlan7207h+wlan7207c", 0x00220407U, 2, 4, 2, 7,
      g_wf_w3_fem_pins_7207c,
      (uint32_t)(sizeof(g_wf_w3_fem_pins_7207c) /
                 sizeof(g_wf_w3_fem_pins_7207c[0])), 1, 1 },
    { "wlan7207h+wlan7205c", 0x00220405U, 2, 4, 2, 5,
      g_wf_w3_fem_pins_7205c,
      (uint32_t)(sizeof(g_wf_w3_fem_pins_7205c) /
                 sizeof(g_wf_w3_fem_pins_7205c[0])), 1, 1 },
    { "qm42195+qm45197", 0x00330102U, 3, 1, 3, 2,
      g_wf_w3_fem_pins_qm,
      (uint32_t)(sizeof(g_wf_w3_fem_pins_qm) /
                 sizeof(g_wf_w3_fem_pins_qm[0])), 1, 1 },
    /* Rev5 diagnostic matrix: keep pinmux and COM_FEM payload independent. */
    { "pinmux-only+zero-fem", 0x00000000U, 0, 0, 0, 0,
      NULL, 0, 1, 0 },
    { "comfem-id-only-no-pinmux", 0x00220407U, 2, 4, 2, 7,
      NULL, 0, 0, 1 },
    { "comfem-full-no-pinmux", 0x00220407U, 2, 4, 2, 7,
      g_wf_w3_fem_pins_7207c,
      (uint32_t)(sizeof(g_wf_w3_fem_pins_7207c) /
                 sizeof(g_wf_w3_fem_pins_7207c[0])), 0, 1 },
    { "pinmux+comfem-id-only", 0x00220407U, 2, 4, 2, 7,
      NULL, 0, 1, 1 },
};

static uint32_t wf_w3_reg(WIFI_RUN_CTX *c, uint32_t addr)
{
    uint32_t v = 0;
    if (!wf_w2_rd(c, addr, &v)) {
        return 0xEEEE0000U | (addr & 0xFFFFU);
    }
    return v;
}

static void wf_w3_log_hw_state(WIFI_RUN_CTX *c, const char *tag)
{
    uint32_t rc_cfg1 = 0xFFFFFFFFU;
    uint32_t clkt = wf_w3_reg(c, 0x1805383CU);
    uint32_t radio = wf_w3_reg(c, 0x18053834U);
    uint32_t efuse = wf_w3_reg(c, 0x18053804U);
    uint32_t cfg10 = wf_w3_reg(c, 0x18001010U);
    uint32_t rc0 = wf_w3_reg(c, 0x18001340U);
    uint32_t rc1 = wf_w3_reg(c, 0x18001348U);
    uint32_t ctl0 = wf_w3_reg(c, 0x18001300U);
    uint32_t ctl1 = wf_w3_reg(c, 0x18001304U);
    uint32_t osc0 = wf_w3_reg(c, 0x18001354U);
    uint32_t osc1 = wf_w3_reg(c, 0x18001364U);
    uint32_t osc2 = wf_w3_reg(c, 0x18001374U);
    uint32_t osc3 = wf_w3_reg(c, 0x18001384U);

    if (c->srclken_rc != NULL)
        rc_cfg1 = wf_rd(c->srclken_rc, WF_SRCLKEN_RC_CENTRAL_CFG1);
    wf_logf("mtkwifi: W3 HW %s clkt=%u radio=%08x efuse=%08x cfg10=%08x rc_cfg1=%08x ctl=%08x/%08x rc=%08x/%08x osc=%08x/%08x/%08x/%08x",
            tag, clkt, radio, efuse, cfg10, rc_cfg1, ctl0, ctl1, rc0, rc1,
            osc0, osc1, osc2, osc3);
    wf_logf("mtkwifi: W3 HW %s CONN=%08x/%08x/%08x/%08x CLK=%08x/%08x/%08x/%08x/%08x/%08x/%08x/%08x",
            tag,
            wf_w3_reg(c, 0x18011000U), wf_w3_reg(c, 0x18011020U),
            wf_w3_reg(c, 0x18011040U), wf_w3_reg(c, 0x18011044U),
            wf_w3_reg(c, 0x18012000U), wf_w3_reg(c, 0x18012004U),
            wf_w3_reg(c, 0x18012008U), wf_w3_reg(c, 0x1801200CU),
            wf_w3_reg(c, 0x18012038U), wf_w3_reg(c, 0x18012050U),
            wf_w3_reg(c, 0x18012060U), wf_w3_reg(c, 0x18012070U));
    wf_logf("mtkwifi: W3 HW %s WT=%08x/%08x/%08x/%08x/%08x BUS=%08x/%08x/%08x/%08x CFG=%08x/%08x",
            tag,
            wf_w3_reg(c, 0x18003070U), wf_w3_reg(c, 0x18003074U),
            wf_w3_reg(c, 0x18003084U), wf_w3_reg(c, 0x18003098U),
            wf_w3_reg(c, 0x18003120U),
            wf_w3_reg(c, 0x1804B024U), wf_w3_reg(c, 0x1804B070U),
            wf_w3_reg(c, 0x1804B074U), wf_w3_reg(c, 0x1804B374U),
            wf_w3_reg(c, 0x18001440U), wf_w3_reg(c, 0x18001444U));
    wf_logf("mtkwifi: W3 HW %s AFE=%08x/%08x/%08x RFSPI=%08x/%08x HOST=%08x/%08x/%08x/%08x DBG=%08x/%08x",
            tag,
            wf_w3_reg(c, 0x18041000U), wf_w3_reg(c, 0x18041004U),
            wf_w3_reg(c, 0x180410F4U), wf_w3_reg(c, 0x18042000U),
            wf_w3_reg(c, 0x1804200CU), wf_w3_reg(c, 0x18060010U),
            wf_w3_reg(c, 0x18060014U), wf_w3_reg(c, 0x180600F0U),
            wf_w3_reg(c, 0x18060380U), wf_w3_reg(c, 0x18023000U),
            wf_w3_reg(c, 0x18023400U));
}

static int wf_w3_fail(WIFI_RUN_CTX *c, uint32_t stage, uint32_t detail)
{
    if (c->w3.fail_stage == 0u) {
        c->w3.fail_stage = stage;
        c->w3.fail_detail = detail;
    }
    if (c->w3res != NULL) {
        c->w3res->error_stage = c->w3.fail_stage;
        c->w3res->error_detail = c->w3.fail_detail;
    }
    return 0;
}

static const WF_W3_FEM_PROFILE *wf_w3_fem_profile(uint32_t profile)
{
    uint32_t count = (uint32_t)(sizeof(g_wf_w3_fem_profiles) /
                                sizeof(g_wf_w3_fem_profiles[0]));
    if (profile >= count) profile = MTK_WIFI_W3_FEM_DEFAULT;
    return &g_wf_w3_fem_profiles[profile];
}

static int wf_w3_pinmux_apply(WIFI_RUN_CTX *c)
{
    const WF_W3_FEM_PROFILE *fem = wf_w3_fem_profile(c->w3.fem_profile);
    uint32_t i;
    int ok = 1;

    c->w3.fem_pinmux_saved = 0u;
    c->w3.fem_pinmux_applied = 0u;
    if (fem == NULL || fem->use_pinmux == 0u) {
        wf_logf("mtkwifi: W3 FEM pinmux skip profile=%u name=%s",
                c->w3.fem_profile, fem ? fem->name : "?");
        return 1;
    }
    if (c->gpio == NULL) {
        return wf_w3_fail(c, MTK_WIFI_W3_STAGE_PHY_INIT, 0x60u);
    }

    for (i = 0; i < WF_W3_FEM_PINMUX_REGS; ++i) {
        c->w3.fem_pinmux_before[i] = wf_rd(c->gpio, g_wf_w3_pinmux[i].offset);
    }
    c->w3.fem_pinmux_saved = 1u;
    for (i = 0; i < WF_W3_FEM_PINMUX_REGS; ++i) {
        wf_rmw(c->gpio, g_wf_w3_pinmux[i].offset,
               g_wf_w3_pinmux[i].mask, g_wf_w3_pinmux[i].value);
    }
    wf_delay_us(5u);
    for (i = 0; i < WF_W3_FEM_PINMUX_REGS; ++i) {
        c->w3.fem_pinmux_after[i] = wf_rd(c->gpio, g_wf_w3_pinmux[i].offset);
        if ((c->w3.fem_pinmux_after[i] & g_wf_w3_pinmux[i].mask) !=
            (g_wf_w3_pinmux[i].value & g_wf_w3_pinmux[i].mask)) {
            ok = 0;
        }
    }
    wf_logf("mtkwifi: W3 FEM pinmux apply profile=%u name=%s reg390=%08x->%08x reg460=%08x->%08x reg470=%08x->%08x",
            c->w3.fem_profile, fem->name,
            c->w3.fem_pinmux_before[0], c->w3.fem_pinmux_after[0],
            c->w3.fem_pinmux_before[1], c->w3.fem_pinmux_after[1],
            c->w3.fem_pinmux_before[2], c->w3.fem_pinmux_after[2]);
    if (!ok) {
        wf_logf("mtkwifi: W3 FEM pinmux verify failed want=%08x/%08x/%08x",
                g_wf_w3_pinmux[0].value, g_wf_w3_pinmux[1].value,
                g_wf_w3_pinmux[2].value);
        return wf_w3_fail(c, MTK_WIFI_W3_STAGE_PHY_INIT, 0x61u);
    }
    c->w3.fem_pinmux_applied = 1u;
    return 1;
}

static int wf_w3_pinmux_restore(WIFI_RUN_CTX *c)
{
    uint32_t i;
    int ok = 1;

    if (c->w3.fem_pinmux_saved == 0u) return 1;
    if (c->gpio == NULL) {
        c->w3.fem_pinmux_saved = 0u;
        return wf_w3_fail(c, MTK_WIFI_W3_STAGE_CLEANUP, 0x70u);
    }
    for (i = 0; i < WF_W3_FEM_PINMUX_REGS; ++i) {
        wf_rmw(c->gpio, g_wf_w3_pinmux[i].offset, g_wf_w3_pinmux[i].mask,
               c->w3.fem_pinmux_before[i] & g_wf_w3_pinmux[i].mask);
    }
    wf_delay_us(5u);
    for (i = 0; i < WF_W3_FEM_PINMUX_REGS; ++i) {
        c->w3.fem_pinmux_restored[i] = wf_rd(c->gpio,
                                             g_wf_w3_pinmux[i].offset);
        if ((c->w3.fem_pinmux_restored[i] & g_wf_w3_pinmux[i].mask) !=
            (c->w3.fem_pinmux_before[i] & g_wf_w3_pinmux[i].mask)) {
            ok = 0;
        }
    }
    wf_logf("mtkwifi: W3 FEM pinmux restore after=%08x/%08x/%08x saved=%08x/%08x/%08x ok=%u",
            c->w3.fem_pinmux_restored[0], c->w3.fem_pinmux_restored[1],
            c->w3.fem_pinmux_restored[2], c->w3.fem_pinmux_before[0],
            c->w3.fem_pinmux_before[1], c->w3.fem_pinmux_before[2],
            ok ? 1u : 0u);
    c->w3.fem_pinmux_saved = 0u;
    if (!ok) {
        return wf_w3_fail(c, MTK_WIFI_W3_STAGE_CLEANUP, 0x71u);
    }
    return 1;
}

static void wf_w3_log_fem_tlv(WIFI_RUN_CTX *c, const uint8_t *fem)
{
    const WF_W3_FEM_PROFILE *p = wf_w3_fem_profile(c->w3.fem_profile);
    static const char digits[] = "0123456789abcdef";
    char hex[(WF_W3_PHY_FEM_BYTES * 2u) + 1u];
    uint32_t i;

    for (i = 0; i < WF_W3_PHY_FEM_BYTES; ++i) {
        hex[2u * i] = digits[(fem[i] >> 4) & 15u];
        hex[2u * i + 1u] = digits[fem[i] & 15u];
    }
    hex[WF_W3_PHY_FEM_BYTES * 2u] = 0;
    wf_logf("mtkwifi: W3 COM_FEM tlv2 len=%u id=%08x count=%u profile=%u name=%s pinmux=%u pair=WG(%u,%u)+WFA(%u,%u) flags_open_loop=%u hex=%s",
            WF_W3_PHY_FEM_BYTES, p->id, p->pin_count, c->w3.fem_profile,
            p->name, (uint32_t)p->use_pinmux,
            (uint32_t)p->wfg_vid, (uint32_t)p->wfg_pid,
            (uint32_t)p->wfa_vid, (uint32_t)p->wfa_pid,
            (uint32_t)p->open_loop, hex);
}

static uint32_t wf_w3_country_code(WIFI_RUN_CTX *c)
{
    return c->w2res->wifi_country;
}

static int wf_w3_country_cn(WIFI_RUN_CTX *c)
{
    uint32_t cc = wf_w3_country_code(c);
    return ((cc & 0xFFu) == (uint32_t)'C') &&
           (((cc >> 8) & 0xFFu) == (uint32_t)'N');
}

static int wf_w3_upper_alpha(uint8_t ch)
{
    return ch >= (uint8_t)'A' && ch <= (uint8_t)'Z';
}

static uint32_t wf_w3_build_domain(WIFI_RUN_CTX *c, uint8_t *q,
                                   uint32_t use_v2)
{
    uint32_t cc = wf_w3_country_code(c);
    uint8_t c0 = (uint8_t)(cc & 0xFFu);
    uint8_t c1 = (uint8_t)((cc >> 8) & 0xFFu);
    static const uint8_t ch5g[] = { 36, 40, 44, 48, 149, 153, 157, 161, 165 };
    uint32_t i;

    if (!wf_w3_upper_alpha(c0) || !wf_w3_upper_alpha(c1)) {
        c0 = (uint8_t)'0';
        c1 = (uint8_t)'0';
    }
    if (use_v2) {
        uint32_t at = 12;
        uint32_t len;
        wf_zero(q, 188u);
        /* COUNTRY_CODE_CN = ('C' << 8) | 'N'; LE memory bytes are "NC"
         * (same encoding as legacy CMD_SET_DOMAIN_INFO and xaga). */
        q[0] = c1;
        q[1] = c0;
        q[4] = 1; /* CONFIG_BW_20M */
        q[5] = 1;
        q[6] = 1;
        q[8] = 13; /* 2.4GHz channels 1..13 */
        q[9] = 9;  /* 5GHz non-DFS channels */
        for (i = 0; i < 13u; ++i) {
            wf_w2_put16(q + at, i + 1u);
            at += 8u;
        }
        for (i = 0; i < 9u; ++i) {
            wf_w2_put16(q + at, ch5g[i]);
            at += 8u;
        }
        len = at; /* 12 + 22*8 = 188 */
        (void)len;
        return 188u;
    }
    wf_zero(q, 56u);
    /* Legacy CMD_SET_DOMAIN_INFO uses big-endian u16 "CN" in LE memory:
     * byte0='N', byte1='C' (COUNTRY_CODE_CN). */
    q[0] = c1;
    q[1] = c0;
    q[4] = 81; q[5] = 1; q[6] = 1; q[7] = 1; q[8] = 13;
    q[12] = 115; q[13] = 2; q[14] = 4; q[15] = 36; q[16] = 4;
    q[20] = 118; q[21] = 2; q[22] = 4; q[23] = 52; q[24] = 4;
    q[28] = 125; q[29] = 2; q[30] = 4; q[31] = 149; q[32] = 5;
    q[52] = 1;
    q[53] = 1;
    return 56u;
}

static void wf_w3_fill_cn_power(uint8_t *q, uint32_t format)
{
    static const struct {
        uint8_t first, last, step, limit;
    } subbands[] = {
        { 1, 14, 1, 40 }, { 36, 50, 2, 46 }, { 52, 64, 2, 46 },
        { 100, 144, 2, 63 }, { 149, 165, 2, 63 },
    };
    uint32_t i;
    uint32_t at = 8;
    uint32_t stride = (format == 8u) ? 24u : 15u;
    uint32_t rates = (format == 8u) ? 21u : 12u;

    wf_zero(q, 1472u);
    q[4] = (format != 1u) ? 1u : 0u;
    q[6] = (uint8_t)format;
    q[7] = 1;
    if (format == 7u) return;
    wf_w2_put16(q, ((uint32_t)'C' << 8) | (uint32_t)'N');
    for (i = 0; i < (uint32_t)(sizeof(subbands) / sizeof(subbands[0])); ++i) {
        uint32_t ch;
        for (ch = subbands[i].first; ch <= subbands[i].last;
             ch += subbands[i].step) {
            uint32_t r;
            q[at] = (uint8_t)ch;
            for (r = 0; r < rates; ++r) q[at + 1u + r] = subbands[i].limit;
            at += stride;
            q[3]++;
        }
    }
}

static int wf_w3_tx_cmd(WIFI_RUN_CTX *c, uint32_t cid, uint32_t seq,
                        uint32_t payload_len, uint32_t pq,
                        uint32_t *total_out)
{
    uint32_t total;
    if (payload_len > 1984u) return 0;
    total = wf_w2_build_cmd(c->w2.scratch, payload_len, cid, seq, 1u, pq);
    if (total == 0u) return 0;
    if (total_out != NULL) *total_out = total;
    return 1;
}

static int wf_w3_drain_idle(WIFI_RUN_CTX *c);

static int wf_w3_send_pkt(WIFI_RUN_CTX *c, uint32_t total)
{
    int ok = wf_w2_tx15_send(c, c->w2.scratch, total, NULL);
    if (ok) (void)wf_w3_drain_idle(c);
    return ok;
}

/*
 * Copy tags 7/8/9 (2G/5G/system common TLVs) as one contiguous range and
 * append tag 21 (6GHz common TLV) if present, zero-padded to 4-byte alignment.
 */
static uint32_t wf_w3_phy_nvram(WIFI_RUN_CTX *c, uint8_t *out,
                                uint32_t capacity)
{
    const uint8_t *blob = c->w2.nv;
    uint32_t size = c->w2.nv_size;
    uint32_t at = 256u;
    uint32_t start = 0u, end = 0u, common = 0u;
    uint32_t six = 0u, six_bytes = 0u;
    uint32_t length, aligned;

    if (blob == NULL || size < 259u || out == NULL ||
        blob[259] == 0u) {
        return 0u;
    }
    while (at + 3u <= size) {
        uint32_t tag = blob[at];
        uint32_t len = wf_w2_le16(blob + at + 1u);
        uint32_t total = 3u + len;
        if (tag == 0u && len == 0u) break;
        if (len > size - at - 3u) return 0u;
        if (tag == 7u) start = at;
        if (tag >= 7u && tag <= 9u && start != 0u && end == 0u) {
            common |= 1u << (tag - 7u);
        }
        if (tag == 10u && end == 0u) end = at;
        if (tag == 21u) {
            six = at;
            six_bytes = total;
        }
        at += total;
    }
    if (common != 7u || end == 0u || end <= start) return 0u;
    length = end - start;
    if (length + six_bytes > capacity ||
        length + six_bytes > WF_W3_PHY_NVRAM_MAX) {
        return 0u;
    }
    wf_copy(out, blob + start, length);
    if (six_bytes != 0u) wf_copy(out + length, blob + six, six_bytes);
    aligned = (length + six_bytes + 3u) & ~3u;
    if (aligned > capacity) return 0u;
    while (length + six_bytes < aligned) out[length + six_bytes++] = 0u;
    return aligned;
}

static uint32_t wf_w3_build_phy_payload(WIFI_RUN_CTX *c, uint8_t *out,
                                        uint32_t calibrate)
{
    uint32_t at = WF_W3_PHY_HEADER_BYTES;
    uint32_t nv;
    const WF_W3_FEM_PROFILE *fem = wf_w3_fem_profile(c->w3.fem_profile);
    uint8_t *fp;
    uint32_t i;

    wf_zero(out, WF_W3_PHY_PAYLOAD_MAX);
    if (calibrate != 0u) {
        wf_w2_put16(out + at, WF_W3_PHY_TAG_CAL);
        wf_w2_put16(out + at + 2u, 4u);
        out[at + 4u] = WF_W3_PHY_FORCE_CAL_REQ;
        at += 8u;
    }
    nv = wf_w3_phy_nvram(c, out + at + 4u, WF_W3_PHY_NVRAM_MAX);
    if (nv == 0u) return 0u;
    c->w3res->phy_nvram_bytes = nv;
    wf_w2_put16(out + at, WF_W3_PHY_TAG_NVRAM);
    wf_w2_put16(out + at + 2u, nv);
    at += 4u + nv;

    /* TLV2 COM_FEM (104B): u32 encoded FEM ID + connfem_epaelna_pin_info
     * (u32 count + 32 x {antsel, fem, polarity}).  The 104B ABI for the
     * SOC7_0 / MT6895 firmware carries no separate flags field; open-loop
     * is recorded in the DTS flags/radio init and logged for diagnostics. */
    wf_w2_put16(out + at, WF_W3_PHY_TAG_COM_FEM);
    wf_w2_put16(out + at + 2u, WF_W3_PHY_FEM_BYTES);
    fp = out + at + 4u;
    wf_w2_put32(fp, fem->id);
    wf_w2_put32(fp + 4u, fem->pin_count);
    for (i = 0; i < fem->pin_count && i < WF_W3_FEM_PIN_COUNT_MAX; ++i) {
        fp[8u + 3u * i] = fem->pins[i].antsel;
        fp[9u + 3u * i] = fem->pins[i].fem;
        fp[10u + 3u * i] = fem->pins[i].polarity;
    }
    if (calibrate == 0u) {
        wf_w3_log_fem_tlv(c, fp);
    }
    at += 4u + WF_W3_PHY_FEM_BYTES;

    wf_w2_put16(out + at, WF_W3_PHY_TAG_LAA);
    wf_w2_put16(out + at + 2u, WF_W3_PHY_LAA_BYTES);
    wf_w2_put32(out + at + 4u, 0x6895u);
    at += 4u + WF_W3_PHY_LAA_BYTES;
    wf_w2_put32(out, WF_W3_PHY_ACTION_MAGIC);
    out[4] = (uint8_t)(calibrate != 0u ? 4u : 3u);
    out[5] = 1u; /* HAL_PHY_ACTION_VERSION */
    wf_w2_put16(out + 6u, at - WF_W3_PHY_HEADER_BYTES);
    return at;
}

/* 0 = unrelated event, 1 = matching successful response, -1 = malformed or
 * failed response. */
static int wf_w3_phy_response(MTK_WIFI_W3_RESULT *w3, const uint8_t *frame,
                              uint32_t bytes, uint32_t seq,
                              uint32_t calibrate)
{
    const uint8_t *p;
    uint32_t magic, end, at, found = 0u, n;

    if (bytes < 24u + 8u) return 0;
    if (frame[24u + 4u] != WF_W3_PHY_ACTION_EVENT ||
        frame[24u + 5u] != (uint8_t)seq) {
        return 0;
    }
    p = frame + 24u + 8u;
    bytes -= 24u + 8u;
    if (bytes < WF_W3_PHY_HEADER_BYTES) return -1;
    magic = wf_w2_le32(p);
    if (magic != WF_W3_PHY_ACTION_MAGIC) return -1;
    end = WF_W3_PHY_HEADER_BYTES + wf_w2_le16(p + 6u);
    if (end > bytes) return -1;
    at = WF_W3_PHY_HEADER_BYTES;
    for (n = 0; n < (uint32_t)p[4]; ++n) {
        uint32_t tag, len;
        if (end - at < 4u) return -1;
        tag = wf_w2_le16(p + at);
        len = wf_w2_le16(p + at + 2u);
        at += 4u;
        if (len > end - at) return -1;
        if (tag == (calibrate != 0u ? WF_W3_PHY_TAG_CAL :
                                       WF_W3_PHY_TAG_NVRAM)) {
            if (found != 0u || len < 16u) return -1;
            found = 1u;
            w3->phy_event = p[at];
            w3->phy_status = p[at + 1u];
        }
        at += len;
    }
    if (found == 0u || at != end || w3->phy_status != 0u ||
        (calibrate != 0u && w3->phy_event != WF_W3_PHY_FORCE_CAL_RSP)) {
        return -1;
    }
    return 1;
}

static int wf_w3_phy_action(WIFI_RUN_CTX *c, const uint8_t *payload,
                            uint32_t length, uint32_t seq,
                            uint32_t calibrate)
{
    MTK_WIFI_W3_RESULT *w3 = c->w3res;
    uint8_t *pkt = c->w2.scratch;
    uint8_t *frame = c->w2.scratch + 4096u;
    uint32_t total;
    uint32_t polls;

    /* Pre-FW init space header: CID 0x08, query=0, PQ=0. */
    total = wf_w2_build_cmd(pkt, length, WF_W3_PHY_ACTION_CMD, seq, 0u, 0u);
    if (total == 0u) {
        return wf_w3_fail(c, MTK_WIFI_W3_STAGE_PHY_INIT,
                          0x10u + calibrate);
    }
    wf_copy(pkt + 64u, payload, length);
    wf_logf("mtkwifi: W3 PHY %s submit seq=%u payload=%u cmd=%u",
            calibrate != 0u ? "calibrate" : "config", seq, length, total);
    if (!wf_w2_tx15_send(c, pkt, total, NULL)) {
        return wf_w3_fail(c, MTK_WIFI_W3_STAGE_PHY_INIT,
                          0x20u + calibrate);
    }
    w3->phy_event = 0u;
    w3->phy_status = 0xFFu;
    c->w3.phy_rx_frames = 0u;
    c->w3.phy_last_eid = 0xFFu;
    c->w3.phy_last_eseq = 0xFFu;
    c->w3.phy_last_len = 0u;
    for (polls = 0; polls < WF_W3_PHY_POLL_MAX; ++polls) {
        uint32_t len = 0;
        int r = wf_w2_rx_poll(c, 2u, frame, 4096u, &len);
        if (r < 0) {
            return wf_w3_fail(c, MTK_WIFI_W3_STAGE_PHY_INIT,
                              0x30u + calibrate);
        }
        if (r > 0) {
            uint32_t rxd0 = wf_w2_le32(frame);
            uint32_t rxd1 = wf_w2_le32(frame + 4u);
            uint32_t rxd2 = wf_w2_le32(frame + 8u);
            uint32_t rxd3 = wf_w2_le32(frame + 12u);
            uint32_t eid = (len > 28u) ? frame[28] : 0xFFu;
            uint32_t eseq = (len > 29u) ? frame[29] : 0xFFu;
            uint32_t evlen = (len >= 26u) ? wf_w2_le16(frame + 24u) : 0u;
            int pr;
            c->w3.phy_rx_frames++;
            c->w3.phy_last_eid = eid;
            c->w3.phy_last_eseq = eseq;
            c->w3.phy_last_len = len;
            if (c->w3.phy_rx_logged < 32u) {
                c->w3.phy_rx_logged++;
                wf_logf("mtkwifi: W3 PHY rx %s seq=%u polls=%u len=%u eid=%02x eseq=%u evlen=%u rxd=%08x/%08x/%08x/%08x",
                        calibrate != 0u ? "cal" : "cfg", seq, polls,
                        len, eid, eseq, evlen, rxd0, rxd1, rxd2, rxd3);
            }
            pr = wf_w3_phy_response(w3, frame, len, seq, calibrate);
            if (pr < 0) {
                wf_logf("mtkwifi: W3 PHY malformed %s seq=%u polls=%u eid=%02x eseq=%u len=%u magic=%08x event=%02x status=%u",
                        calibrate != 0u ? "cal" : "cfg", seq, polls,
                        eid, eseq, len, wf_w2_le32(frame + 32u),
                        w3->phy_event, w3->phy_status);
                return wf_w3_fail(c, MTK_WIFI_W3_STAGE_PHY_INIT,
                                  0x400u | (w3->phy_status << 8) |
                                  (calibrate != 0u ? 2u : 1u));
            }
            if (pr > 0) {
                w3->phy_polls += polls;
                wf_logf("mtkwifi: W3 PHY %s ok seq=%u event=%02x status=%u polls=%u",
                        calibrate != 0u ? "calibration" : "config",
                        seq, w3->phy_event, w3->phy_status, polls);
                return 1;
            }
        }
        wf_delay_us(1000u);
    }
    w3->phy_polls = polls;
    wf_logf("mtkwifi: W3 PHY %s timeout seq=%u polls=%u rx=%u last_eid=%02x last_eseq=%u last_len=%u event=%02x status=%u",
            calibrate != 0u ? "cal" : "cfg", seq, polls,
            c->w3.phy_rx_frames, c->w3.phy_last_eid,
            c->w3.phy_last_eseq, c->w3.phy_last_len,
            w3->phy_event, w3->phy_status);
    return wf_w3_fail(c, MTK_WIFI_W3_STAGE_PHY_INIT,
                      0x500u | (calibrate != 0u ? 2u : 1u));
}

static int wf_w3_phy_prepare(WIFI_RUN_CTX *c)
{
    MTK_WIFI_W3_RESULT *w3 = c->w3res;
    uint8_t *payload = c->w2.scratch + 2048u;
    uint32_t len;

    len = wf_w3_build_phy_payload(c, payload, 0u);
    if (len == 0u) {
        return wf_w3_fail(c, MTK_WIFI_W3_STAGE_PHY_INIT, 0x01u);
    }
    w3->phy_config_bytes = len;
    if (!wf_w3_phy_action(c, payload, len, 1u, 0u)) return 0;
    w3->phy_config_ok = 1u;

    len = wf_w3_build_phy_payload(c, payload, 1u);
    if (len == 0u) {
        return wf_w3_fail(c, MTK_WIFI_W3_STAGE_PHY_INIT, 0x02u);
    }
    w3->phy_cal_bytes = len;
    if (!wf_w3_phy_action(c, payload, len, 2u, 1u)) return 0;
    w3->phy_cal_ok = 1u;
    return 1;
}

static int wf_w3_control_init(WIFI_RUN_CTX *c)
{
    MTK_WIFI_W2_RESULT *w2 = c->w2res;
    MTK_WIFI_W3_RESULT *w3 = c->w3res;
    uint8_t *pkt = c->w2.scratch;
    uint8_t *q;
    uint8_t domain[208];
    uint32_t total = 0;
    uint32_t seq = 0x19u;
    uint32_t use_v2;
    uint32_t dom_len;
    uint32_t i;
    uint32_t mac_lo = w2->wifi_mac_lo;
    uint32_t mac_hi = w2->wifi_mac_hi;

    use_v2 = (w2->nic_cap_single_sku != 0u) ? 1u : 0u;
    c->w3.use_v2 = use_v2;
    w3->use_v2_domain = use_v2;
    wf_logf("mtkwifi: W3 control init start domain_mode=%s cap_tags=%u sku=%u",
            use_v2 ? "v2" : "legacy",
            w2->nic_cap_tags, w2->nic_cap_single_sku);
    if (use_v2) {
        wf_logf("mtkwifi: W3 control init using DOMAIN_INFO_V2 dual-band active list (13x2.4G+9x5G)");
    }

    /* CMD_ID_NIC_POWER_CTRL (0x04, 4B): keep NIC powered (mode 0). */
    if (!wf_w3_tx_cmd(c, 0x04u, seq++, 4u, 0x8000u, &total) ||
        !wf_w3_send_pkt(c, total)) {
        return wf_w3_fail(c, MTK_WIFI_W3_STAGE_CTRL_INIT, 0x04u);
    }
    w3->cmd_power_ok = 1;

    /* CMD_ID_BASIC_CONFIG (0x02, 12B zeros). */
    if (!wf_w3_tx_cmd(c, 0x02u, seq++, 12u, 0x8000u, &total) ||
        !wf_w3_send_pkt(c, total)) {
        return wf_w3_fail(c, MTK_WIFI_W3_STAGE_CTRL_INIT, 0x02u);
    }
    w3->basic_config_ok = 1;

    /* CMD_ID_SET_DOMAIN_INFO (0x0f): CN + 2.4G/5G channel list. */
    dom_len = wf_w3_build_domain(c, domain, use_v2);
    if (!wf_w3_tx_cmd(c, 0x0Fu, seq++, dom_len, 0x8000u, &total)) {
        return wf_w3_fail(c, MTK_WIFI_W3_STAGE_CTRL_INIT, 0x0Fu);
    }
    wf_copy(pkt + 64u, domain, dom_len);
    if (!wf_w3_send_pkt(c, total)) {
        return wf_w3_fail(c, MTK_WIFI_W3_STAGE_CTRL_INIT, 0x0Fu);
    }
    w3->domain_ok = 1;
    wf_logf("mtkwifi: W3 domain sent mode=%u len=%u country=%c%c",
            use_v2, dom_len,
            (char)(wf_w3_country_code(c) & 0xFFu),
            (char)((wf_w3_country_code(c) >> 8) & 0xFFu));

    /* Country power limits are required for legacy DOMAIN_INFO CN. */
    if (!use_v2 && wf_w3_country_cn(c)) {
        static const uint32_t formats[3] = { 1u, 8u, 7u };
        for (i = 0; i < 3u; ++i) {
            if (!wf_w3_tx_cmd(c, 0x49u, seq++, 1472u, 0x8000u, &total)) {
                return wf_w3_fail(c, MTK_WIFI_W3_STAGE_CTRL_INIT,
                                  0x49u);
            }
            q = pkt + 64u;
            wf_w3_fill_cn_power(q, formats[i]);
            if (!wf_w3_send_pkt(c, total)) {
                return wf_w3_fail(c, MTK_WIFI_W3_STAGE_CTRL_INIT,
                                  0x49u);
            }
            wf_logf("mtkwifi: W3 country power type=%u seq=%u bytes=%u",
                    formats[i], seq - 1u, total);
        }
    }
    w3->country_power_ok = 1;

    /* WIFI NVRAM: 22 TLVs (cid 0x48) now in configured control state. */
    if (!wf_w2_send_nvram_seq(c, seq)) {
        return wf_w3_fail(c, MTK_WIFI_W3_STAGE_CTRL_INIT, 0x48u);
    }
    seq += w2->nvram_expected;
    w3->nvram_ok = w2->nvram_ok;
    (void)wf_w3_drain_idle(c);

    /* CMD_ID_SET_RX_FILTER (0x0a, 68B). */
    if (!wf_w3_tx_cmd(c, 0x0Au, seq++, 68u, 0x8000u, &total)) {
        return wf_w3_fail(c, MTK_WIFI_W3_STAGE_CTRL_INIT, 0x0Au);
    }
    q = pkt + 64u;
    wf_w2_put32(q, 0x0Du); /* directed | all-multicast | broadcast */
    if (!wf_w3_send_pkt(c, total)) {
        return wf_w3_fail(c, MTK_WIFI_W3_STAGE_CTRL_INIT, 0x0Au);
    }
    w3->rx_filter_ok = 1;

    /* CMD_ID_SET_BSS_INFO (0x12, 116B) for disconnected AIS BSS0. */
    if (!wf_w3_tx_cmd(c, 0x12u, seq++, 116u, 0x8000u, &total)) {
        return wf_w3_fail(c, MTK_WIFI_W3_STAGE_CTRL_INIT, 0x12u);
    }
    q = pkt + 64u;
    q[0] = 0;      /* BSS0 */
    q[1] = 1;      /* MEDIA_STATE_DISCONNECTED */
    q[2] = 0;      /* INFRASTRUCTURE */
    q[3] = 0;      /* no SSID */
    q[42] = 1;     /* ucIsQBSS */
    wf_w2_put16(q + 44u, 0x0FF0u);
    wf_w2_put16(q + 46u, 0x0150u);
    q[48] = 0xFFu; /* invalid StaRecIdx */
    wf_w2_put16(q + 50u, 0x004Bu);
    q[52] = 3;     /* OFDM non-HT */
    q[53] = 0;     /* AUTH_MODE_OPEN */
    q[54] = 1;     /* encryption disabled */
    q[55] = 0x18u; /* OFDM|HT */
    q[58] = 4u;    /* BMC WLAN index (xaga default) */
    q[68] = 0;     /* rBssRlmParam.ucBssIndex */
    q[69] = 1;     /* BAND_2G4 */
    q[70] = 1;     /* channel 1 before scan */
    q[81] = 1;     /* short slot */
    q[87] = 1;     /* ucTxNss */
    q[88] = 1;     /* ucRxNss */
    q[90] = 0xFFu; /* auto DBDC band */
    q[91] = 0;
    q[93] = 1;     /* ucNss */
    if (!wf_w3_send_pkt(c, total)) {
        return wf_w3_fail(c, MTK_WIFI_W3_STAGE_CTRL_INIT, 0x12u);
    }
    w3->bss_info_ok = 1;
    wf_delay_us(2000u);

    /* CMD_ID_BSS_ACTIVATE_CTRL (0x11, 12B): activate AIS BSS0 with own MAC. */
    if (!wf_w3_tx_cmd(c, 0x11u, seq++, 12u, 0x8000u, &total)) {
        return wf_w3_fail(c, MTK_WIFI_W3_STAGE_CTRL_INIT, 0x11u);
    }
    q = pkt + 64u;
    q[0] = 0;
    q[1] = 1; /* active */
    q[2] = 0;
    q[3] = 0; /* own MAC index 0 */
    q[4] = (uint8_t)(mac_lo & 0xFFu);
    q[5] = (uint8_t)((mac_lo >> 8) & 0xFFu);
    q[6] = (uint8_t)((mac_lo >> 16) & 0xFFu);
    q[7] = (uint8_t)((mac_lo >> 24) & 0xFFu);
    q[8] = (uint8_t)(mac_hi & 0xFFu);
    q[9] = (uint8_t)((mac_hi >> 8) & 0xFFu);
    q[10] = 4u; /* BMC WLAN index */
    q[11] = 0;
    if (!wf_w3_send_pkt(c, total)) {
        return wf_w3_fail(c, MTK_WIFI_W3_STAGE_CTRL_INIT, 0x11u);
    }
    w3->bss_activate_ok = 1;
    wf_delay_us(5000u);

    /* CMD_ID_POWER_SAVE_MODE (0x05, 8B): BSS0 CAM/active. */
    if (!wf_w3_tx_cmd(c, 0x05u, seq++, 8u, 0x8000u, &total)) {
        return wf_w3_fail(c, MTK_WIFI_W3_STAGE_CTRL_INIT, 0x05u);
    }
    q = pkt + 64u;
    q[0] = 0;
    q[1] = 0; /* CAM */
    if (!wf_w3_send_pkt(c, total)) {
        return wf_w3_fail(c, MTK_WIFI_W3_STAGE_CTRL_INIT, 0x05u);
    }
    w3->ps_profile_ok = 1;

    c->w3.seq = seq;
    w3->command_seq = seq;
    w3->seq_last = seq - 1u;
    w3->control_ok = 1;
    wf_logf("mtkwifi: W3 control init done mac=%02x:%02x:%02x:%02x:%02x:%02x next_seq=%u nvram=%u/%u",
            (uint32_t)(mac_lo & 0xFFu),
            (uint32_t)((mac_lo >> 8) & 0xFFu),
            (uint32_t)((mac_lo >> 16) & 0xFFu),
            (uint32_t)((mac_lo >> 24) & 0xFFu),
            (uint32_t)(mac_hi & 0xFFu),
            (uint32_t)((mac_hi >> 8) & 0xFFu),
            seq, w2->nvram_fragments, w2->nvram_expected);
    return 1;
}

static int wf_w3_band(uint32_t ch)
{
    if (ch >= 1u && ch <= 14u) return 1;
    if (ch >= 32u && ch <= 177u) return 2;
    return 0;
}

static void wf_w3_reject(WIFI_RUN_CTX *c, uint32_t ring)
{
    c->w3res->frames_rejected++;
    if (ring < WF_W2_RX_RINGS) c->w3res->rx_ring_reject[ring]++;
}

static void wf_w4_consider_ap(WIFI_RUN_CTX *c, const uint8_t *f,
                              uint32_t n, int32_t rssi, uint32_t channel,
                              const uint8_t *ssid, uint32_t ssid_len)
{
    WIFI_W4_STATE *w = &c->w4;
    WF4_BSS *ap = &w->candidate;
    uint32_t capability, interval, ie_len, at;
    uint32_t i;

    if (w->capture_enabled == 0u || f == NULL || n < 36u) return;
    if (ssid_len != w->req_ssid_len ||
        (ssid_len != 0u &&
         wf_w2_memcmp(ssid, w->req_ssid, ssid_len) != 0)) {
        return;
    }
    if (w->req_bssid_set != 0u &&
        wf_w2_memcmp(f + 16u, w->req_bssid, 6u) != 0) {
        return;
    }
    if (w->req_channel != 0u && channel != w->req_channel) return;
    w->candidate_seen++;
    capability = wf_w2_le16(f + 34u);
    if (((capability & 0x0010u) != 0u) != (w->req_has_psk != 0u)) {
        w->candidate_rejected_security++;
        return;
    }
    ie_len = n - 36u;
    if (ie_len > WF4_IE_MAX) {
        w->candidate_rejected_security++;
        return;
    }
    if (w->candidate_valid != 0u && rssi < ap->rssi) return;
    interval = wf_w2_le16(f + 32u);
    wf_zero(ap, sizeof(*ap));
    ap->channel = channel;
    ap->ssid_len = ssid_len;
    ap->ie_len = ie_len;
    ap->rssi = rssi;
    ap->interval = (uint16_t)interval;
    ap->capability = (uint16_t)capability;
    wf_copy(ap->bssid, f + 16u, 6u);
    if (ssid_len != 0u) wf_copy(ap->ssid, ssid, ssid_len);
    if (ie_len != 0u) wf_copy(ap->ies, f + 36u, ie_len);
    for (at = 0u; at + 2u <= ie_len;) {
        uint32_t id = ap->ies[at];
        uint32_t len = ap->ies[at + 1u];
        if (len > ie_len - at - 2u) break;
        if (id == 1u || id == 50u) {
            for (i = 0u; i < len && ap->rate_count < 15u; ++i) {
                ap->rates[ap->rate_count++] = (uint8_t)(ap->ies[at + 2u + i] & 0x7Fu);
            }
        }
        at += len + 2u;
    }
    w->candidate_valid = 1u;
    wf_logf("mtkwifi: W4 candidate bssid=%02x:%02x:%02x:%02x:%02x:%02x ch=%u rssi=%d cap=%04x ie=%u",
            (uint32_t)ap->bssid[0], (uint32_t)ap->bssid[1],
            (uint32_t)ap->bssid[2], (uint32_t)ap->bssid[3],
            (uint32_t)ap->bssid[4], (uint32_t)ap->bssid[5],
            channel, rssi, capability, ie_len);
}

static int wf_w3_parse_frame(WIFI_RUN_CTX *c, const uint8_t *buf,
                             uint32_t bytes, uint32_t ring)
{
    MTK_WIFI_W3_RESULT *w3 = c->w3res;
    uint32_t d0, d1, d2, d3;
    uint32_t total, pkt, sw, groups, off = 24, rxv3 = 0;
    uint32_t fc, n;
    const uint8_t *f;
    uint32_t any = 0;
    uint32_t rcpi0 = 255, rcpi1 = 255, rcpi = 0;
    int32_t rssi;
    uint32_t capability, ssid_len = 0, ssid_seen = 0, channel = 0;
    uint8_t ssid[32];
    int new_ap = 0;
    uint32_t at;
    uint32_t i;
    uint32_t bssid_lo = 0, bssid_hi = 0;
    uint32_t band;
    MTK_WIFI_W3_AP *ap = NULL;
    uint32_t idx;

    if (bytes < 32u) {
        wf_w3_reject(c, ring);
        if (c->w3.logged_rejects < 16u) {
            c->w3.logged_rejects++;
            wf_logf("mtkwifi: W3 scan RX reject reason=short-rxd bytes=%u",
                    bytes);
        }
        return 0;
    }
    d0 = wf_w2_le32(buf);
    d1 = wf_w2_le32(buf + 4u);
    d2 = wf_w2_le32(buf + 8u);
    d3 = wf_w2_le32(buf + 12u);
    total = d0 & 0xFFFFu;
    pkt = (d0 >> 27) & 0x1Fu;
    sw = (d0 >> 16) & WF_W3_RX_SW_TYPE_MASK;
    if (total < 24u || total > bytes) {
        wf_w3_reject(c, ring);
        if (c->w3.logged_rejects < 16u) {
            c->w3.logged_rejects++;
            wf_logf("mtkwifi: W3 scan RX reject reason=length bytes=%u total=%u",
                    bytes, total);
        }
        return 0;
    }
    if (pkt != 2u && sw != WF_W3_RX_SW_FRAME) {
        wf_w3_reject(c, ring);
        if (c->w3.logged_rejects < 16u) {
            c->w3.logged_rejects++;
            wf_logf("mtkwifi: W3 scan RX reject reason=packet-type bytes=%u d0=%08x",
                    bytes, d0);
        }
        return 0;
    }
    if ((d1 & 0x0E000000u) != 0u || (d2 & 0x01800000u) != 0u) {
        wf_w3_reject(c, ring);
        if (c->w3.logged_rejects < 16u) {
            c->w3.logged_rejects++;
            wf_logf("mtkwifi: W3 scan RX reject reason=rx-error d1=%08x d2=%08x",
                    d1, d2);
        }
        return 0;
    }
    groups = (d1 >> 11) & 0x1Fu;
    if ((groups & 8u) != 0u) off += 16u;
    if ((groups & 1u) != 0u) off += 16u;
    if ((groups & 2u) != 0u) off += 8u;
    if ((groups & 4u) != 0u) { rxv3 = off; off += 8u; }
    if ((groups & 16u) != 0u) off += 72u;
    off += ((d2 >> 14) & 3u) * 2u;
    if (off + 36u > total) {
        wf_w3_reject(c, ring);
        if (c->w3.logged_rejects < 16u) {
            c->w3.logged_rejects++;
            wf_logf("mtkwifi: W3 scan RX reject reason=layout bytes=%u off=%u total=%u groups=%x",
                    bytes, off, total, groups);
        }
        return 0;
    }
    f = buf + off;
    n = total - off;
    fc = wf_w2_le16(f);
    if ((fc & 0x00FCu) != 0x0080u && (fc & 0x00FCu) != 0x0050u) {
        return 0; /* not Beacon/ProbeResp */
    }
    if ((fc & 0x4703u) != 0u || (wf_w2_le16(f + 22u) & 15u) != 0u) {
        wf_w3_reject(c, ring);
        if (c->w3.logged_rejects < 16u) {
            c->w3.logged_rejects++;
            wf_logf("mtkwifi: W3 scan RX reject reason=frame-flags fc=%04x",
                    fc);
        }
        return 0;
    }
    if ((d1 & 0x001F0000u) != 0u || (d2 & (1u << 13)) != 0u) {
        wf_w3_reject(c, ring);
        if (c->w3.logged_rejects < 16u) {
            c->w3.logged_rejects++;
            wf_logf("mtkwifi: W3 scan RX reject reason=cipher-or-translation");
        }
        return 0;
    }
    for (i = 16u; i < 22u; ++i) any |= f[i];
    if (any == 0u) {
        wf_w3_reject(c, ring);
        if (c->w3.logged_rejects < 16u) {
            c->w3.logged_rejects++;
            wf_logf("mtkwifi: W3 scan RX reject reason=bssid");
        }
        return 0;
    }
    capability = wf_w2_le16(f + 34u);
    if (rxv3 != 0u && rxv3 + 6u <= total) {
        rcpi0 = buf[rxv3 + 4u];
        rcpi1 = buf[rxv3 + 5u];
        if (rcpi0 <= 220u) rcpi = rcpi0;
        if (rcpi1 <= 220u && rcpi1 > rcpi) rcpi = rcpi1;
    }
    rssi = (int32_t)(rcpi >> 1) - 110;
    at = 36u;
    while (at + 2u <= n) {
        uint32_t id = f[at];
        uint32_t len = f[at + 1u];
        const uint8_t *v;
        if (len > n - at - 2u) {
            wf_w3_reject(c, ring);
            if (c->w3.logged_rejects < 16u) {
                c->w3.logged_rejects++;
                wf_logf("mtkwifi: W3 scan RX reject reason=ie-length fc=%04x",
                        fc);
            }
            return 0;
        }
        v = f + at + 2u;
        if (id == 0u) {
            if (ssid_seen != 0u || len > 32u) {
                wf_w3_reject(c, ring);
                if (c->w3.logged_rejects < 16u) {
                    c->w3.logged_rejects++;
                    wf_logf("mtkwifi: W3 scan RX reject reason=ssid-length fc=%04x",
                            fc);
                }
                return 0;
            }
            ssid_seen = 1u;
            ssid_len = len;
            if (len != 0u) wf_copy(ssid, v, len);
        } else if (id == 3u && len == 1u) {
            channel = v[0];
        }
        at += len + 2u;
    }
    if (channel == 0u) channel = (d3 >> 8) & 0xFFu;
    band = (uint32_t)wf_w3_band(channel);
    if (band == 0u) {
        wf_w3_reject(c, ring);
        if (c->w3.logged_rejects < 16u) {
            c->w3.logged_rejects++;
            wf_logf("mtkwifi: W3 scan RX reject reason=channel channel=%u",
                    channel);
        }
        return 0;
    }
    if (c->w3.logged_frames == 0u) {
        c->w3.logged_frames = 1u;
        wf_logf("mtkwifi: W3 first frame ring=%u RXD=%08x/%08x/%08x/%08x groups=%x off=%u total=%u fc=%04x ch=%u rssi=%d rcpi=%u/%u ssid_len=%u",
                ring, d0, d1, d2, d3, groups, off, total, fc, channel,
                rssi, rcpi0, rcpi1, ssid_len);
    }
    w3->frames_seen++;
    if (band == 1u) w3->band_frames_2g++;
    else w3->band_frames_5g++;

    bssid_lo = (uint32_t)f[16] | ((uint32_t)f[17] << 8) |
               ((uint32_t)f[18] << 16) | ((uint32_t)f[19] << 24);
    bssid_hi = (uint32_t)f[20] | ((uint32_t)f[21] << 8);
    for (idx = 0; idx < w3->ap_count; ++idx) {
        MTK_WIFI_W3_AP *a = &w3->aps[idx];
        if (a->bssid_lo == bssid_lo &&
            (a->bssid_hi & 0xFFFFu) == bssid_hi) {
            ap = a;
            break;
        }
    }
    if (ap == NULL && w3->ap_count < MTK_WIFI_W3_MAX_APS) {
        ap = &w3->aps[w3->ap_count];
        wf_zero(ap, sizeof(*ap));
        ap->bssid_lo = bssid_lo;
        ap->bssid_hi = bssid_hi;
        w3->ap_count++;
        new_ap = 1;
        if (band == 1u) w3->band_unique_2g++;
        else w3->band_unique_5g++;
    }
    if (ap != NULL) {
        ap->channel = channel;
        ap->rssi = rssi;
        ap->band = band;
        ap->flags = (capability & 0x0010u) ? 1u : 0u;
        if (ssid_len != 0u || ap->ssid_len == 0u || new_ap != 0) {
            ap->ssid_len = ssid_len;
            wf_zero(ap->ssid, sizeof(ap->ssid));
            if (ssid_len != 0u) wf_copy(ap->ssid, ssid, ssid_len);
        }
        if (new_ap != 0 && c->w3.logged_aps < 16u) {
            char text[33];
            uint32_t k;
            for (k = 0; k < ap->ssid_len && k < 32u; ++k) {
                uint8_t ch = ap->ssid[k];
                text[k] = (ch >= 32u && ch < 127u) ? (char)ch : '?';
            }
            text[k] = 0;
            wf_logf("mtkwifi: W3 AP #%u bssid=%02x:%02x:%02x:%02x:%02x:%02x ch=%u band=%u rssi=%d ssid=%s",
                    w3->ap_count,
                    (uint32_t)f[16], (uint32_t)f[17], (uint32_t)f[18],
                    (uint32_t)f[19], (uint32_t)f[20], (uint32_t)f[21],
                    channel, band, rssi,
                    ap->ssid_len != 0u ? text : "(hidden)");
            c->w3.logged_aps++;
        }
    }
    if (c->dev != NULL && c->dev->W5B.Active != 0) {
        uint32_t blen = (n >= 24u) ? (n - 24u) : 0u;
        if (blen >= 12u && blen <= MTK_WIFI_W5B_BODY_MAX) {
            WF_W5B_BSS *e = NULL;
            uint32_t bi;
            uint8_t is_probe = ((fc & 0x00FCu) == 0x0050u) ? 1u : 0u;
            for (bi = 0u; bi < c->dev->W5B.BssCount; ++bi) {
                WF_W5B_BSS *cand = &c->dev->W5B.Bss[bi];
                if (cand->valid != 0u &&
                    wf_w2_memcmp(cand->bssid, f + 16u, 6u) == 0) {
                    e = cand;
                    break;
                }
            }
            if (e == NULL && c->dev->W5B.BssCount < MTK_WIFI_W5B_MAX_BSS) {
                e = &c->dev->W5B.Bss[c->dev->W5B.BssCount++];
                wf_zero(e, sizeof(*e));
            }
            if (e != NULL) {
                uint32_t was_valid = e->valid;
                uint32_t was_probe = e->is_probe;
                uint32_t replace_body = 0u;
                if (was_valid == 0u) {
                    replace_body = 1u;
                } else if (is_probe != 0u && was_probe == 0u) {
                    replace_body = 1u;
                } else if (is_probe == was_probe && blen > e->body_len) {
                    replace_body = 1u;
                }
                e->valid = 1u;
                wf_copy(e->bssid, f + 16u, 6u);
                e->channel = channel;
                e->band = band;
                e->rssi = rssi;
                if (ssid_len != 0u || was_valid == 0u) {
                    e->ssid_len = ssid_len;
                    wf_zero(e->ssid, sizeof(e->ssid));
                    if (ssid_len != 0u) wf_copy(e->ssid, ssid, ssid_len);
                }
                if (replace_body != 0u) {
                    e->is_probe = is_probe;
                    e->body_len = blen;
                    wf_copy(e->body, f + 24u, blen);
                }
            }
        }
    }
    if (c->w4.capture_enabled != 0u) {
        wf_w4_consider_ap(c, f, n, rssi, channel, ssid, ssid_len);
    }
    return 0;
}

static int wf_w3_process_packet(WIFI_RUN_CTX *c, uint32_t ring,
                                const uint8_t *buf, uint32_t len)
{
    MTK_WIFI_W3_RESULT *w3 = c->w3res;
    uint32_t d0;
    if (len < 8u) return 1;
    d0 = wf_w2_le32(buf);
    if ((d0 >> 27) == 6u) {
        /* TX completion report (RX3); descriptor already recycled. */
        return 1;
    }
    if (ring == 0u || ring == 1u ||
        (ring == 2u && len >= 24u &&
         ((d0 >> 27) == 2u ||
          ((d0 >> 16) & WF_W3_RX_SW_TYPE_MASK) == WF_W3_RX_SW_FRAME))) {
        if (ring == 2u) {
            if ((d0 >> 27) == 2u) w3->rx2_data++;
            else w3->rx2_sw++;
        }
        w3->raw_rx++;
        (void)wf_w3_parse_frame(c, buf, len, ring);
        return 1;
    }
    if (ring == 2u) {
        const uint8_t *p;
        uint32_t evlen, eid, seq, i;
        if (len < 24u + 12u) return 1;
        p = buf + 24u;
        evlen = wf_w2_le16(p);
        eid = p[4];
        seq = p[5];
        if (evlen < 12u || evlen > len - 24u) return 1;
        for (i = 0; i < 4u; ++i) {
            if (i * 4u + 4u <= evlen)
                w3->last_event[i] = wf_w2_le32(p + i * 4u);
        }
        if (c->w3.logged_events < 96u) {
            c->w3.logged_events++;
            wf_logf("mtkwifi: W3 event eid=%02x seq=%u len=%u type=%04x",
                    eid, seq, evlen, wf_w2_le16(p + 2u));
        }
        if (eid == 0x27u && evlen >= 24u && p[14] == 3u) {
            uint32_t n = wf_w2_le16(p + 20u);
            if (n <= evlen - 24u) {
                char msg[192];
                uint32_t j;
                if (n > sizeof(msg) - 1u) n = sizeof(msg) - 1u;
                for (j = 0; j < n; ++j) {
                    uint8_t ch = p[24u + j];
                    msg[j] = (ch >= 32u && ch < 127u) ? (char)ch : ' ';
                }
                msg[n] = 0;
                wf_logf("mtkwifi: W3 firmware: %s", msg);
            }
        }
        if (eid == 0x0Du && evlen >= 20u &&
            c->w3.scan_active_seq != 0u) {
            uint32_t scan_seq = p[12];
            if (scan_seq == c->w3.scan_active_seq) {
                uint32_t version = p[18];
                uint32_t sparse = 0, n = 0;
                uint32_t bp_total = 0, md_total = 0, time_ms = 0;
                uint32_t bp_nz = 0, md_nz = 0, logged_ch = 0;
                uint32_t dur_bcn = 0, b2g = 0, b5g = 0;
                c->w3.scan_done_flag = 1u;
                w3->scan_done_events++;
                w3->scan_channels_last = p[16];
                w3->scan_event_seq_last = seq;
                w3->scan_done_state_last = p[17];
                w3->scan_done_version_last = version;
                if (version >= 4u && evlen >= 360u) {
                    sparse = (evlen > 28u) ? p[28] : 0u;
                    if (sparse > 64u) sparse = 64u;
                    n = sparse;
                    if (n == 0u && evlen >= 488u) n = 64u;
                    dur_bcn = (evlen >= 24u) ? wf_w2_le32(p + 20u) : 0u;
                    b2g = wf_w2_le32(p + 352u);
                    b5g = wf_w2_le32(p + 356u);
                    for (i = 0; i < n; ++i) {
                        uint32_t ch = 0, bp = 0, md = 0;
                        uint32_t idle = 0, tm = 0;
                        if (32u + i < evlen) ch = p[32u + i];
                        if (224u + i < evlen) bp = p[224u + i];
                        if (288u + i < evlen) md = p[288u + i];
                        if (96u + 2u * i + 1u < evlen)
                            idle = wf_w2_le16(p + 96u + 2u * i);
                        if (360u + 2u * i + 1u < evlen)
                            tm = wf_w2_le16(p + 360u + 2u * i);
                        bp_total += bp;
                        md_total += md;
                        time_ms += tm;
                        if (bp != 0u) bp_nz++;
                        if (md != 0u) md_nz++;
                        if ((bp != 0u || md != 0u) && logged_ch < 32u) {
                            logged_ch++;
                            wf_logf("mtkwifi: W3 scan stats ch=%u bp=%u mdrdy=%u idle=%u time=%u",
                                    ch, bp, md, idle, tm);
                        }
                    }
                    w3->scan_stats_valid = 1u;
                    w3->scan_stats_rounds++;
                    w3->scan_sparse_ch_last = sparse;
                    w3->scan_bp_total_last = bp_total;
                    w3->scan_mdrdy_total_last = md_total;
                    w3->scan_dur_bcn_last = dur_bcn;
                    w3->scan_bcn_2g4_last = b2g;
                    w3->scan_bcn_5g_last = b5g;
                    w3->scan_time_ms_last = time_ms;
                    w3->scan_chan_bp_nonzero_last = bp_nz;
                    w3->scan_chan_mdrdy_nonzero_last = md_nz;
                }
                wf_logf("mtkwifi: W3 scan done event_seq=%u scan_seq=%u channels=%u state=%u version=%u evlen=%u sparse=%u bp=%u mdrdy=%u dur_bcn=%u bcn2g=%u bcn5g=%u time_ms=%u bp_nz=%u mdrdy_nz=%u",
                        seq, scan_seq, p[16], p[17], version, evlen,
                        sparse, bp_total, md_total, dur_bcn, b2g, b5g,
                        time_ms, bp_nz, md_nz);
            } else {
                wf_logf("mtkwifi: W3 scan done mismatch event_seq=%u scan_seq=%u want=%u channels=%u state=%u version=%u evlen=%u",
                        seq, scan_seq, c->w3.scan_active_seq, p[16],
                        p[17], p[18], evlen);
            }
        } else if (eid == 0x00u || eid == 0xFDu) {
            if (evlen >= 14u) {
                uint32_t cid, status;
                if (eid == 0xFDu) {
                    /* INIT_EVENT_CMD_RESULT: status[0], cid[1] */
                    status = p[12];
                    cid = p[13];
                } else {
                    /* EVENT_CMD_RESULT (normal space): cid[0], status[1] */
                    cid = p[12];
                    status = p[13];
                }
                w3->cmd_results_seen++;
                if (status != 0u) w3->cmd_results_failed++;
                w3->last_cmd_result_cid = cid;
                w3->last_cmd_result_status = status;
                w3->last_cmd_result_seq = seq;
                wf_logf("mtkwifi: W3 command result cid=%02x status=%u event_seq=%u",
                        cid, status, seq);
            }
        }
        return 1;
    }
    return 1;
}

static void wf_w3_log_ring_first(WIFI_RUN_CTX *c, uint32_t ring,
                                 const uint8_t *buf, uint32_t len)
{
    static const char digits[] = "0123456789abcdef";
    char hex[129];
    uint32_t n = (len < 64u) ? len : 64u;
    uint32_t d[4] = { 0, 0, 0, 0 };
    uint32_t i;
    for (i = 0; i < n; ++i) {
        hex[2u * i] = digits[(buf[i] >> 4) & 15u];
        hex[2u * i + 1u] = digits[buf[i] & 15u];
    }
    hex[2u * n] = 0;
    for (i = 0; i < 4u; ++i) {
        uint32_t j;
        for (j = 0; j < 4u && i * 4u + j < len; ++j)
            d[i] |= (uint32_t)buf[i * 4u + j] << (8u * j);
    }
    wf_logf("mtkwifi: W3 rx first ring=%u len=%u RXD=%08x/%08x/%08x/%08x hex=%s",
            ring, len, d[0], d[1], d[2], d[3], hex);
}

static int wf_w3_drain_rx(WIFI_RUN_CTX *c, uint32_t max_per_ring,
                          int *activity)
{
    uint32_t ring;
    uint8_t *frame = c->w2.scratch + 4096u;
    for (ring = 0; ring < WF_W2_RX_RINGS; ++ring) {
        uint32_t n;
        for (n = 0; n < max_per_ring; ++n) {
            uint32_t len = 0;
            int r = wf_w2_rx_poll(c, ring, frame, 4096u, &len);
            if (r < 0) return -1;
            if (r == 0) break;
            *activity = 1;
            if (c->w3.scan_collecting != 0u) {
                c->w3res->rx_ring_raw[ring]++;
                if (c->w3.logged_ring_first[ring] == 0u) {
                    c->w3.logged_ring_first[ring] = 1u;
                    wf_w3_log_ring_first(c, ring, frame, len);
                }
            }
            (void)wf_w3_process_packet(c, ring, frame, len);
        }
    }
    return 0;
}

static int wf_w3_drain_idle(WIFI_RUN_CTX *c)
{
    uint32_t pass;
    for (pass = 0; pass < 8u; ++pass) {
        int activity = 0;
        if (wf_w3_drain_rx(c, 16u, &activity) < 0) return -1;
        if (activity == 0) break;
    }
    return 0;
}

static void wf_w3_snapshot_rx(WIFI_RUN_CTX *c, uint32_t round)
{
    MTK_WIFI_W3_RESULT *w3 = c->w3res;
    uint32_t r;
    uint32_t glo = 0, int_sta = 0, int_ena = 0;
    wf_w2_barrier();
    (void)wf_w2_rd(c, 0x18024208U, &glo);
    (void)wf_w2_rd(c, 0x18024200U, &int_sta);
    (void)wf_w2_rd(c, 0x18024204U, &int_ena);
    w3->rx_snap_glo = glo;
    w3->rx_snap_int_sta = int_sta;
    w3->rx_snap_int_ena = int_ena;
    w3->rx_snapshot_rounds++;
    for (r = 0; r < WF_W2_RX_RINGS; ++r) {
        uint32_t regs[4] = { 0, 0, 0, 0 };
        (void)wf_w2_read4(c, 0x18024500U + r * 0x10U, regs);
        w3->rx_hw_base[r] = regs[0];
        w3->rx_hw_count[r] = regs[1];
        w3->rx_hw_cidx[r] = regs[2];
        w3->rx_hw_didx[r] = regs[3];
        w3->rx_sw_cidx[r] = c->w2.rx_cidx[r];
        wf_logf("mtkwifi: W3 RX snapshot round=%u ring=%u base=%08x count=%u cidx=%u didx=%u sw_cidx=%u raw=%u reject=%u",
                round + 1u, r, regs[0], regs[1], regs[2], regs[3],
                c->w2.rx_cidx[r], w3->rx_ring_raw[r],
                w3->rx_ring_reject[r]);
    }
    wf_logf("mtkwifi: W3 RX snapshot round=%u GLO=%08x INT_STA=%08x INT_ENA=%08x raw=%u/%u/%u/%u reject=%u/%u/%u/%u",
            round + 1u, glo, int_sta, int_ena,
            w3->rx_ring_raw[0], w3->rx_ring_raw[1],
            w3->rx_ring_raw[2], w3->rx_ring_raw[3],
            w3->rx_ring_reject[0], w3->rx_ring_reject[1],
            w3->rx_ring_reject[2], w3->rx_ring_reject[3]);
    wf_w3_log_hw_state(c, round == 0u ? "scan_r1" : "scan_r2");
}

static uint32_t wf_w3_build_scan_packet(WIFI_RUN_CTX *c, uint32_t cmd_seq,
                                        uint32_t scan_seq)
{
    static const uint8_t channels5g[9] = {
        36, 40, 44, 48, 149, 153, 157, 161, 165
    };
    uint32_t total;
    uint8_t *q;
    uint32_t active = wf_w3_country_cn(c) ? 1u : 0u;
    uint32_t i;

    total = wf_w2_build_cmd(c->w2.scratch, 1188u, 0x03u, cmd_seq, 1u,
                            0x8000u);
    if (total == 0u) return 0u;
    q = c->w2.scratch + 64u;
    q[0] = (uint8_t)scan_seq;
    q[1] = 0;
    q[2] = (uint8_t)active;
    q[3] = 1; /* SCAN_REQ_SSID_WILDCARD */
    q[5] = active ? 2u : 0u;
    q[6] = 0;
    q[7] = 1;
    wf_w2_put16(q + 152u, 0);
    wf_w2_put16(q + 154u, active ? 50u : 120u);
    wf_w2_put16(q + 156u, 5000u);
    wf_w2_put16(q + 828u, active ? 20u : 120u);
    q[158] = 4; /* SCAN_CHANNEL_SPECIFIED */
    q[159] = 22u;
    for (i = 0; i < 13u; ++i) {
        q[160u + 2u * i] = 1u;
        q[161u + 2u * i] = (uint8_t)(i + 1u);
    }
    for (i = 0; i < 9u; ++i) {
        q[160u + 2u * (13u + i)] = 2u;
        q[161u + 2u * (13u + i)] = channels5g[i];
    }
    return total;
}

static int wf_w3_scan_round_seq(WIFI_RUN_CTX *c, uint32_t round,
                                uint32_t scan_seq)
{
    MTK_WIFI_W3_RESULT *w3 = c->w3res;
    uint32_t cmd_seq = c->w3.seq++;
    uint32_t total;
    uint32_t polls;
    int done = 0;
    int aborted = 0;

    total = wf_w3_build_scan_packet(c, cmd_seq, scan_seq);
    if (total == 0u) {
        return wf_w3_fail(c, MTK_WIFI_W3_STAGE_SCAN_BUILD, round);
    }
    c->w3.scan_active_seq = scan_seq;
    c->w3.scan_cmd_seq = cmd_seq;
    c->w3.scan_done_flag = 0;
    w3->scan_seq_last = scan_seq;
    wf_logf("mtkwifi: W3 scan submit round=%u scan_seq=%u cmd_seq=%u channels=22 mode=%s nibble=%08x/%08x/%08x",
            round + 1u, scan_seq, cmd_seq,
            wf_w3_country_cn(c) ? "active" : "passive",
            wf_w2_le32(c->w2.scratch + 64u),
            wf_w2_le32(c->w2.scratch + 68u),
            wf_w2_le32(c->w2.scratch + 72u));
    if (!wf_w2_tx15_send(c, c->w2.scratch, total, NULL)) {
        return wf_w3_fail(c, MTK_WIFI_W3_STAGE_SCAN_SUBMIT, scan_seq);
    }
    c->w3.scan_collecting = 1u;
    for (polls = 0; polls < WF_W3_SCAN_POLL_MAX; ++polls) {
        int activity = 0;
        if (c->dev != NULL && c->dev->W5B.Active != 0 &&
            c->dev->W5B.ScanAbort != 0) {
            aborted = 1;
            break;
        }
        if (wf_w3_drain_rx(c, 32u, &activity) < 0) {
            wf_w3_snapshot_rx(c, round);
            c->w3.scan_collecting = 0u;
            return wf_w3_fail(c, MTK_WIFI_W3_STAGE_SCAN_WAIT, polls);
        }
        if (c->w3.scan_done_flag != 0u) {
            uint32_t extra;
            done = 1;
            for (extra = 0; extra < 20u; ++extra) {
                int activity2 = 0;
                wf_delay_us(1000u);
                if (wf_w3_drain_rx(c, 32u, &activity2) < 0) {
                    wf_w3_snapshot_rx(c, round);
                    c->w3.scan_collecting = 0u;
                    return wf_w3_fail(c, MTK_WIFI_W3_STAGE_SCAN_WAIT,
                                      0x1000u + polls);
                }
            }
            break;
        }
        wf_delay_us(1000u);
    }
    w3->scan_polls_last = polls;
    if (!done) {
        uint8_t *pkt = c->w2.scratch;
        uint32_t cancel_total;
        wf_w3_snapshot_rx(c, round);
        c->w3.scan_collecting = 0u;
        wf_logf("mtkwifi: W3 scan %s round=%u seq=%u polls=%u frames=%u",
                aborted ? "aborted" : "timeout", round + 1u, scan_seq,
                polls, w3->frames_seen);
        if (wf_w3_tx_cmd(c, 0x1Bu, c->w3.seq++, 4u, 0x8000u, &cancel_total)) {
            pkt[64] = (uint8_t)scan_seq;
            (void)wf_w3_send_pkt(c, cancel_total);
        }
        return wf_w3_fail(c, MTK_WIFI_W3_STAGE_SCAN_WAIT,
                          (aborted ? 0x4000u : 0x2000u) + polls);
    }
    wf_w3_snapshot_rx(c, round);
    c->w3.scan_collecting = 0u;
    w3->scan_rounds_done++;
    wf_logf("mtkwifi: W3 scan round %u complete polls=%u channels=%u frames=%u aps=%u",
            round + 1u, polls, w3->scan_channels_last,
            w3->frames_seen, w3->ap_count);
    return 1;
}

static int wf_w3_scan_round(WIFI_RUN_CTX *c, uint32_t round)
{
    return wf_w3_scan_round_seq(c, round, 0x70u + round);
}

static int wf_w3_scan(WIFI_RUN_CTX *c)
{
    MTK_WIFI_W3_RESULT *w3 = c->w3res;
    uint32_t round;
    w3->scan_rounds_requested = WF_W3_SCAN_ROUNDS;
    for (round = 0; round < WF_W3_SCAN_ROUNDS; ++round) {
        if (!wf_w3_scan_round(c, round)) return 0;
        if (round + 1u < WF_W3_SCAN_ROUNDS) wf_delay_us(20000u);
    }
    if (w3->ap_count == 0u) {
        return wf_w3_fail(c, MTK_WIFI_W3_STAGE_SCAN_WAIT, 0x3000u);
    }
    return 1;
}

/* ------------------------------------------------------------------------- */
/* W3 run orchestration                                                      */
/* ------------------------------------------------------------------------- */
static NTSTATUS wf_run_w3(PMTK_WIFI_DEVICE dev)
{
    WIFI_RUN_CTX *c = &dev->Run;
    MTK_WIFI_W3_RESULT *w3 = &dev->LastResultW3;
    MTK_WIFI_W2_RESULT *w2 = &w3->w2;
    MTK_WIFI_W1_RESULT *r = &w2->w1;
    int boot_ok = 0;
    int w3_ok = 0;
    int common_touched = 0;
    int common_powered = 0;
    int pinmux_restore_ok = 1;
    uint32_t i;
    uint32_t ready_val = 0;
    uint32_t polls = 0;
    uint32_t pkt_total = 0;
    uint32_t boot_fail_stage = 0;
    uint32_t boot_fail_detail = 0;

    wf_zero(w3, sizeof(*w3));
    w3->version = MTK_WIFI_W3_UAPI_VERSION;
    w3->size = (uint32_t)sizeof(*w3);
    wf_zero(w2, sizeof(*w2));
    w2->version = MTK_WIFI_W2_UAPI_VERSION;
    w2->size = (uint32_t)sizeof(*w2);
    wf_zero(r, sizeof(*r));
    r->version = MTK_WIFI_UAPI_VERSION;
    r->size = (uint32_t)sizeof(*r);
    for (i = 0; i < MTK_WIFI_LDO_FIELD_COUNT; ++i)
        r->ldo_final[i] = 0xFFFFFFFFU;

    wf_zero(c, sizeof(*c));
    c->res = r;
    c->w2res = w2;
    c->w3res = w3;
    c->w3.fem_profile = dev->W3FemProfile;
    if (c->w3.fem_profile > MTK_WIFI_W3_FEM_MAX_PROFILE) {
        c->w3.fem_profile = MTK_WIFI_W3_FEM_DEFAULT;
    }
    for (i = 0; i < MTK_WIFI_LDO_FIELD_COUNT; ++i)
        c->supplies[i] = g_supply_template[i];

    {
        const WF_W3_FEM_PROFILE *p = wf_w3_fem_profile(c->w3.fem_profile);
        wf_logf("mtkwifi: W3 start uapi=%u result_size=%u firmware_dir=C:\\Windows\\System32\\drivers\\mtkwifi scan_rounds=%u fem_profile=%u name=%s id=%08x count=%u pinmux=%u",
                w3->version, w3->size, WF_W3_SCAN_ROUNDS,
                c->w3.fem_profile, p->name, p->id, p->pin_count,
                (uint32_t)p->use_pinmux);
    }

    if (!wf_w2_preload(c, dev)) {
        boot_fail_stage = MTK_WIFI_W2_STAGE_PRELOAD;
        boot_fail_detail = c->w2.fail_detail;
        wf_w3_fail(c, MTK_WIFI_W3_STAGE_W2_BOOT, boot_fail_stage);
        goto finish;
    }
    if (!wf_map_all(c)) {
        boot_fail_stage = MTK_WIFI_W2_STAGE_MMAP;
        boot_fail_detail = 1;
        wf_w2_fail(c, MTK_WIFI_W2_STAGE_MMAP, 1);
        wf_w3_fail(c, MTK_WIFI_W3_STAGE_W2_BOOT, boot_fail_stage);
        goto finish;
    }
    if (!wf_pmif_probe(c)) {
        boot_fail_stage = MTK_WIFI_W2_STAGE_W1_BRINGUP;
        boot_fail_detail = 0x100;
        wf_w2_fail(c, MTK_WIFI_W2_STAGE_W1_BRINGUP, boot_fail_detail);
        wf_w3_fail(c, MTK_WIFI_W3_STAGE_W2_BOOT, boot_fail_stage);
        goto finish;
    }
    if (!wf_power_on(c)) {
        common_touched = 1;
        boot_fail_detail = 0x200;
        boot_fail_stage = MTK_WIFI_W2_STAGE_W1_BRINGUP;
        wf_w2_fail(c, MTK_WIFI_W2_STAGE_W1_BRINGUP, boot_fail_detail);
        goto cleanup;
    }
    common_touched = 1;
    if (!wf_identify(c)) {
        boot_fail_stage = MTK_WIFI_W2_STAGE_W1_BRINGUP;
        boot_fail_detail = 0x300u;
        wf_w2_fail(c, MTK_WIFI_W2_STAGE_W1_BRINGUP, boot_fail_detail);
        goto cleanup;
    }
    if (!wf_d_die_cfg(c)) {
        boot_fail_stage = MTK_WIFI_W2_STAGE_W1_BRINGUP;
        boot_fail_detail = 0x400u;
        wf_w2_fail(c, MTK_WIFI_W2_STAGE_W1_BRINGUP, boot_fail_detail);
        goto cleanup;
    }
    if (!wf_conn_pos3(c)) {
        boot_fail_stage = MTK_WIFI_W2_STAGE_W1_BRINGUP;
        boot_fail_detail = 0x500u;
        wf_w2_fail(c, MTK_WIFI_W2_STAGE_W1_BRINGUP, boot_fail_detail);
        goto cleanup;
    }
    if (!wf_wt_slp_adie_cfg(c)) {
        boot_fail_stage = MTK_WIFI_W2_STAGE_W1_BRINGUP;
        boot_fail_detail = 0x600u;
        wf_w2_fail(c, MTK_WIFI_W2_STAGE_W1_BRINGUP, boot_fail_detail);
        goto cleanup;
    }
    if (!wf_adie_prep(c)) {
        boot_fail_stage = MTK_WIFI_W2_STAGE_W1_BRINGUP;
        boot_fail_detail = 0x700u;
        wf_w2_fail(c, MTK_WIFI_W2_STAGE_W1_BRINGUP, boot_fail_detail);
        goto cleanup;
    }
    common_powered = 1;

    if (!wf_w2_map(c)) goto boot_fail;
    if (!wf_w2_wfsys_power_on(c)) goto boot_fail;
    if (!wf_w2_emi_stage(c)) goto boot_fail;
    if (!wf_w2_rom_release(c)) goto boot_fail;
    if (!wf_w2_acquire_owner(c)) goto boot_fail;
    if (!wf_w2_wfdma_init(c)) goto boot_fail;
    /* Apply yuechu CONNFEM ANTSEL pinmux before RF/FEM PHY setup; cleanup
     * restores the saved mode bits after the Wi-Fi power-down. */
    if (!wf_w3_pinmux_apply(c)) goto cleanup;
    wf_w3_log_hw_state(c, "pre_phy");
    /* RF/FEM bring-up must precede FW download/start: PHY config and
     * calibration use the ROM-init command space (CID 0x08) over TX15. */
    if (!wf_w3_phy_prepare(c)) goto cleanup;
    wf_w3_log_hw_state(c, "post_phy");
    if (!wf_w2_dyn_copy(c)) goto boot_fail;

    pkt_total = wf_w2_build_cmd(c->w2.scratch, 8u, 0x41u, 3u, 0u, 0x8000u);
    if (pkt_total == 0u ||
        !wf_w2_tx15_send(c, c->w2.scratch, pkt_total, NULL)) {
        wf_w2_fail(c, MTK_WIFI_W2_STAGE_FW_START, 1);
        goto boot_fail;
    }
    w2->fw_start_tx_ok = 1;
    wf_logf("mtkwifi: W3 FW_START sent cid=41 seq=3");

    for (polls = 0; polls < 3000u; ++polls) {
        if (!wf_w2_rd(c, 0x180600F0U, &ready_val)) {
            wf_w2_fail(c, MTK_WIFI_W2_STAGE_N9_READY, 1);
            goto boot_fail;
        }
        if ((ready_val & WF_W2_READY_BITS) == WF_W2_READY_BITS) {
            w2->n9_ready = 1;
            w2->n9_ready_value = ready_val;
            w2->n9_polls = polls;
            break;
        }
        wf_delay_us(1000u);
    }
    if (!w2->n9_ready) {
        w2->n9_ready_value = ready_val;
        w2->n9_polls = polls;
        wf_w2_fail(c, MTK_WIFI_W2_STAGE_N9_READY, ready_val);
        goto boot_fail;
    }
    w2->ready_reg = ready_val;
    wf_logf("mtkwifi: W3 N9 ready value=%08x polls=%u",
            ready_val, polls);

    for (i = 0; i < 200u; ++i) {
        uint32_t len = 0;
        uint8_t *frame = c->w2.scratch + 4096u;
        int rr = wf_w2_rx_poll(c, 2u, frame, 4096u, &len);
        if (rr < 0) {
            wf_w2_fail(c, MTK_WIFI_W2_STAGE_N9_READY, 2);
            goto boot_fail;
        }
        if (rr > 0) {
            wf_w2_record_event(c, frame, len);
            if (len >= 24u + 12u && frame[28] == 1u && frame[29] == 3u) {
                w2->fw_start_result_seen = 1;
                w2->fw_start_status = frame[32];
                w2->fw_start_cid = frame[33];
                w2->fw_start_seq = frame[29];
                break;
            }
            continue;
        }
        wf_delay_us(1000u);
    }

    if (!wf_w2_get_capability(c)) goto boot_fail;
    boot_ok = 1;
    w2->success = 1; /* W2 boot stage reached; final success includes cleanup */

    if (!wf_w3_control_init(c)) goto cleanup;
    wf_w3_log_hw_state(c, "post_ctrl");
    if (!wf_w3_scan(c)) goto cleanup;
    (void)wf_w2_wfdma_record(c);
    w3_ok = 1;
    goto cleanup;

boot_fail:
    boot_fail_stage = c->w2.fail_stage ? c->w2.fail_stage :
                      (c->fail_stage ? c->fail_stage : 1u);
    boot_fail_detail = c->w2.fail_stage ? c->w2.fail_detail :
                       c->fail_detail;
    wf_logf("mtkwifi: W3 W2 boot failed stage=%u detail=%08x",
            boot_fail_stage, boot_fail_detail);
    wf_w3_fail(c, MTK_WIFI_W3_STAGE_W2_BOOT, boot_fail_stage);
    goto cleanup;

cleanup:
    if (common_touched) {
        (void)wf_w2_cleanup(c);
    } else {
        w2->cleanup_ok = 1;
        w2->dma_cleanup_ok = 1;
        w2->ap2wf_restore_ok = 1;
        w2->rom_config_restored_ok = 1;
        w2->wfsys_power_restored = 1;
        w2->wfsys_reset_restored = 1;
        r->cleanup_ok = 1;
        r->power_restore_ok = 1;
        r->protection_restored_ok = 1;
        r->ldo_restore_ok = 1;
    }
    (void)common_powered;

finish:
    if (!common_touched) {
        w2->cleanup_ok = 1;
        w2->dma_cleanup_ok = 1;
        w2->ap2wf_restore_ok = 1;
        w2->rom_config_restored_ok = 1;
        w2->wfsys_power_restored = 1;
        w2->wfsys_reset_restored = 1;
        r->cleanup_ok = 1;
        r->power_restore_ok = 1;
        r->protection_restored_ok = 1;
        r->ldo_restore_ok = 1;
    }
    wf_pmif_sync(c);
    pinmux_restore_ok = wf_w3_pinmux_restore(c);
    r->error_stage = c->fail_stage;
    r->error_detail = c->fail_detail;
    if (c->w2.fail_stage != 0u) {
        w2->error_stage = c->w2.fail_stage;
        w2->error_detail = c->w2.fail_detail;
    }
    w2->failed_register = c->w2.failed_register;
    r->success = (boot_ok && w2->cleanup_ok != 0u &&
                  c->w2.fail_stage == 0u) ? 1U : 0U;
    w2->success = r->success;
    if (c->w3.fail_stage == 0u && c->w2.fail_stage != 0u) {
        wf_w3_fail(c, MTK_WIFI_W3_STAGE_W2_BOOT, c->w2.fail_stage);
    }
    if (c->w3.fail_stage != 0u) {
        w3->error_stage = c->w3.fail_stage;
        w3->error_detail = c->w3.fail_detail;
    }
    w3->failed_register = c->w2.failed_register;
    w3->cleanup_ok = (w2->cleanup_ok != 0u && pinmux_restore_ok) ? 1U : 0U;
    w3->success = (w3_ok && c->w3.fail_stage == 0u &&
                   w3->scan_rounds_done >= w3->scan_rounds_requested &&
                   w3->ap_count > 0u && w3->cleanup_ok != 0u) ? 1U : 0U;

    if (w3->error_stage != 0u) {
        wf_logf("mtkwifi: W3 FAIL stage=%u (%s) detail=%08x cleanup=%u w2_stage=%u w2_detail=%08x",
                w3->error_stage,
                (w3->error_stage == MTK_WIFI_W3_STAGE_W2_BOOT) ? "W2_BOOT" :
                (w3->error_stage == MTK_WIFI_W3_STAGE_PHY_INIT) ? "PHY_INIT" :
                (w3->error_stage == MTK_WIFI_W3_STAGE_CTRL_INIT) ? "CTRL_INIT" :
                (w3->error_stage == MTK_WIFI_W3_STAGE_SCAN_BUILD) ? "SCAN_BUILD" :
                (w3->error_stage == MTK_WIFI_W3_STAGE_SCAN_SUBMIT) ? "SCAN_SUBMIT" :
                (w3->error_stage == MTK_WIFI_W3_STAGE_SCAN_WAIT) ? "SCAN_WAIT" :
                (w3->error_stage == MTK_WIFI_W3_STAGE_CLEANUP) ? "CLEANUP" :
                "OTHER",
                w3->error_detail, w3->cleanup_ok,
                w2->error_stage, w2->error_detail);
    }
    wf_logf("mtkwifi: W3 done success=%u stage=%u detail=%08x scan=%u/%u aps=%u frames=%u rejected=%u cleanup=%u w2_cleanup=%u",
            w3->success, w3->error_stage, w3->error_detail,
            w3->scan_rounds_done, w3->scan_rounds_requested,
            w3->ap_count, w3->frames_seen, w3->frames_rejected,
            w3->cleanup_ok, w2->cleanup_ok);
    wf_logf("mtkwifi: W3 summary preload_tags=%u emi=%u/%u wfsys_ip=%08x n9=%u/%08x nic_cap=%u tags=%u nvram=%u/%u ctrl=%u domain_mode=%u clk_52m=%u scan2g=%u/%u scan5g=%u/%u",
            w2->wifi_tags, w2->emi_segments, w2->emi_bytes,
            w2->wfsys_ip, w2->n9_ready, w2->n9_ready_value,
            w2->nic_cap_seen, w2->nic_cap_tags,
            w2->nvram_fragments, w2->nvram_expected,
            w3->control_ok, w3->use_v2_domain, c->is_52m,
            w3->band_unique_2g, w3->band_frames_2g,
            w3->band_unique_5g, w3->band_frames_5g);
    wf_logf("mtkwifi: W3 diag cmd_res=%u/%u last_cmd=%02x/%u seq=%u dmashdl=%u wfdma_glo=%08x stats=%u/%u bp=%u mdrdy=%u bcn2g=%u bcn5g=%u rxraw=%u/%u/%u/%u rxrej=%u/%u/%u/%u snap=%u",
            w3->cmd_results_seen, w3->cmd_results_failed,
            w3->last_cmd_result_cid, w3->last_cmd_result_status,
            w3->last_cmd_result_seq, w3->dmashdl_ok, w2->wfdma_glo,
            w3->scan_stats_valid, w3->scan_stats_rounds,
            w3->scan_bp_total_last, w3->scan_mdrdy_total_last,
            w3->scan_bcn_2g4_last, w3->scan_bcn_5g_last,
            w3->rx_ring_raw[0], w3->rx_ring_raw[1],
            w3->rx_ring_raw[2], w3->rx_ring_raw[3],
            w3->rx_ring_reject[0], w3->rx_ring_reject[1],
            w3->rx_ring_reject[2], w3->rx_ring_reject[3],
            w3->rx_snapshot_rounds);
    {
        const WF_W3_FEM_PROFILE *fem = wf_w3_fem_profile(c->w3.fem_profile);
        wf_logf("mtkwifi: W3 FEM result profile=%u name=%s id=%08x pins=%u pinmux_applied=%u pinmux_restore=%u",
                c->w3.fem_profile, fem->name, fem->id, fem->pin_count,
                c->w3.fem_pinmux_applied, pinmux_restore_ok ? 1u : 0u);
    }

    wf_w2_free_buffers(c);
    wf_unmap_all(c);
    dev->HasResultW3 = 1;
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------------- */
/* W4: Station auth/assoc + WPA2-PSK 4-way + TX0/RX data plane               */
/* ------------------------------------------------------------------------- */
static void wf_w4_secure_zero(void *p, uint32_t n)
{
    volatile uint8_t *v = (volatile uint8_t *)p;
    while (n-- != 0u) *v++ = 0u;
}

static uint32_t wf_w4_rand32(WIFI_RUN_CTX *c)
{
    uint32_t x = c->w4.rng_state;
    if (x == 0u) x = 0x6D2B79F5u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    if (x == 0u) x = 0xA341316Cu;
    c->w4.rng_state = x;
    return x;
}

static void wf_w4_rand_bytes(void *ctx, void *out, uint32_t n)
{
    WIFI_RUN_CTX *c = (WIFI_RUN_CTX *)ctx;
    uint8_t *p = (uint8_t *)out;
    uint32_t i;
    for (i = 0u; i < n; i += 4u) {
        uint32_t r = wf_w4_rand32(c);
        uint32_t j;
        for (j = 0u; j < 4u && i + j < n; ++j) {
            p[i + j] = (uint8_t)((r >> (8u * j)) & 0xFFu);
        }
    }
}

static uint32_t wf_w4_be16(const uint8_t *p)
{
    return ((uint32_t)p[0] << 8) | (uint32_t)p[1];
}

static void wf_w4_put_be16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)((v >> 8) & 0xFFu);
    p[1] = (uint8_t)(v & 0xFFu);
}

static void wf_w4_put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)((v >> 24) & 0xFFu);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

static uint32_t wf_w4_ip_checksum(const uint8_t *p, uint32_t n)
{
    uint32_t sum = 0u;
    uint32_t i;
    for (i = 0u; i + 1u < n; i += 2u) {
        sum += ((uint32_t)p[i] << 8) | (uint32_t)p[i + 1u];
    }
    while ((sum >> 16) != 0u) sum = (sum & 0xFFFFu) + (sum >> 16);
    return (~sum) & 0xFFFFu;
}

static const char *wf_w4_phase_name(uint32_t phase)
{
    switch (phase) {
    case WF4_PHASE_DOWN: return "DOWN";
    case WF4_PHASE_CONFIG: return "CONFIG";
    case WF4_PHASE_CHANNEL: return "CHANNEL";
    case WF4_PHASE_AUTH: return "AUTH";
    case WF4_PHASE_ASSOC: return "ASSOC";
    case WF4_PHASE_KEYS: return "KEYS";
    case WF4_PHASE_INSTALL: return "INSTALL";
    case WF4_PHASE_RUN: return "RUN";
    case WF4_PHASE_FAILED: return "FAILED";
    case WF4_PHASE_DISCONNECTING: return "DISCONNECTING";
    default: return "UNKNOWN";
    }
}

static const char *wf_w4_stage_name(uint32_t stage)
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

static void wf_w4_fail_result(WIFI_RUN_CTX *c, uint32_t stage, uint32_t detail)
{
    MTK_WIFI_W4_RESULT *w4 = c->w4res;
    if (w4 == NULL) return;
    if (w4->error_stage == 0u) {
        w4->error_stage = stage;
        w4->error_detail = detail;
    }
    wf_logf("mtkwifi: W4 FAIL stage=%u (%s) detail=%08x",
            stage, wf_w4_stage_name(stage), detail);
}

static void wf_w4_format_ssid(const uint8_t *ssid, uint32_t len,
                              char *out, uint32_t cap)
{
    uint32_t i, n = 0u;
    if (cap == 0u) return;
    for (i = 0u; i < len && n + 1u < cap; ++i) {
        uint8_t ch = ssid[i];
        out[n++] = (ch >= 32u && ch < 127u) ? (char)ch : '?';
    }
    out[n] = 0;
}

static int wf_w4_driver_own(WIFI_RUN_CTX *c, int refresh)
{
    uint32_t control = 0u;
    uint32_t i;
    if (!wf_w2_rd(c, 0x18060010U, &control)) return 0;
    if (refresh || (control & 4u) != 0u) {
        if (!wf_w2_wr(c, 0x18060010U, 2u)) return 0;
        for (i = 0u; i < 101u; ++i) {
            if (!wf_w2_rd(c, 0x18060010U, &control)) return 0;
            if ((control & 4u) == 0u) break;
            wf_delay_us(1000u);
        }
        if ((control & 4u) != 0u) {
            wf_logf("mtkwifi: W4 HIF driver-own timeout control=%08x",
                    control);
            c->w2.failed_register = 0x18060010U;
            return 0;
        }
    }
    return 1;
}

static int wf_w4_tx0_complete(WIFI_RUN_CTX *c, const uint8_t *packet,
                              uint32_t bytes)
{
    uint32_t d0, d1, n, ver, count, at, found = 0u, i, b;
    uint32_t tokens[WF_W2_TX0_SLOTS];

    if (packet == NULL || bytes < 8u) return -1;
    d0 = wf_w2_le32(packet);
    d1 = wf_w2_le32(packet + 4u);
    n = d0 & 0xFFFFu;
    ver = (d1 >> 16) & 7u;
    count = (d0 >> 16) & ((ver == 3u) ? 1023u : 127u);
    if ((d0 >> 27) != 6u || n < 8u || n > bytes || bytes - n > 3u ||
        ver > 3u || count > WF_W2_TX0_SLOTS) {
        return -1;
    }
    at = 8u;
    while (found < count) {
        uint32_t stride = (ver == 0u) ? 2u : 4u;
        uint32_t word;
        if (stride > n - at) return -1;
        word = wf_w2_le16(packet + at);
        if (stride == 4u) word |= (uint32_t)wf_w2_le16(packet + at + 2u) << 16;
        at += stride;
        if (ver == 3u && (word & (1u << 31)) != 0u) continue;
        tokens[found++] = (ver == 3u) ? ((word >> 16) & 32767u) :
                          (ver == 2u) ? (word & 32767u) : (word & 65535u);
    }
    if (n - at > 3u) return -1;
    for (i = 0u; i < found; ++i) {
        for (b = 0u; b < WF_W2_TX0_SLOTS; ++b) {
            if (c->w4.tx0_used[b] != 0u &&
                c->w4.tx0_ids[b] == tokens[i]) {
                c->w4.tx0_used[b] = 0u;
                c->w4.tx0_complete++;
                break;
            }
        }
    }
    return 0;
}

static int wf_w4_tx0_data(WIFI_RUN_CTX *c, const void *frame,
                          uint32_t bytes, int protect)
{
    WIFI_W2_STATE *s = &c->w2;
    WIFI_W4_STATE *w = &c->w4;
    uint32_t didx = 0u, next, b, token = 0u, tries, i;
    uint32_t off, desc, words[16];

    if (!s->dma_started || w->tx0_fault != 0u || frame == NULL ||
        bytes < 14u || bytes > 1514u) {
        return -1;
    }
    if (!wf_w4_driver_own(c, 0)) return -1;
    if (!wf_w2_rd(c, 0x1802430CU, &didx) || didx >= WF_W2_TX0_COUNT) {
        w->tx0_fault = 1u;
        c->w2.failed_register = 0x1802430CU;
        return -1;
    }
    next = (w->tx0_next + 1u) % WF_W2_TX0_COUNT;
    if (next == didx) return -16;
    b = 0u;
    while (b < WF_W2_TX0_SLOTS && w->tx0_used[b] != 0u) b++;
    if (b == WF_W2_TX0_SLOTS) return -16;
    for (tries = 0u;; ++tries) {
        if (tries == 1024u) return -16;
        token = w->tx0_token++ & 1023u;
        i = 0u;
        while (i < WF_W2_TX0_SLOTS &&
               (w->tx0_used[i] == 0u || w->tx0_ids[i] != token)) {
            i++;
        }
        if (i == WF_W2_TX0_SLOTS) break;
    }
    off = WF_W2_TX0_BUF_OFF + b * WF_W2_TX0_BUF_SIZE;
    desc = WF_W2_TX0_DESC_OFF + w->tx0_next * 16u;
    words[0] = (32u + bytes) | (10u << 16);
    words[1] = 5u | (1u << 10) | (1u << 15) | (1u << 31);
    words[2] = 32u << 16;
    words[3] = (7u << 11) | (protect ? 2u : 0u);
    words[4] = 0u; words[5] = 0u; words[6] = 0u; words[7] = 0u;
    words[8] = token | 0x8000u;
    words[9] = 0u;
    words[10] = (uint32_t)(WF_PA_DMA + off + 64u);
    words[11] = (bytes & 4095u) | 0x8000u;
    words[12] = 0u; words[13] = 0u; words[14] = 0u; words[15] = 0u;
    for (i = 0u; i < 16u; ++i) {
        if (!wf_w2_dma_wr(c, off + i * 4u, words[i])) return -1;
    }
    if (!wf_w2_dma_write_bytes(c, off + 64u,
                               (const uint8_t *)frame, bytes)) {
        return -1;
    }
    if (!wf_w2_dma_wr(c, desc + 0u, (uint32_t)(WF_PA_DMA + off)) ||
        !wf_w2_dma_wr(c, desc + 4u,
                      (64u << WF_W2_DESC_SDLEN_SHIFT) |
                      WF_W2_TXD_LASTSEC0) ||
        !wf_w2_dma_wr(c, desc + 8u, 0u) ||
        !wf_w2_dma_wr(c, desc + 12u, 0u)) {
        return -1;
    }
    wf_w2_barrier();
    w->tx0_used[b] = 1u;
    w->tx0_ids[b] = token;
    if (!wf_w2_wr(c, 0x18024308U, next)) {
        w->tx0_fault = 1u;
        return -1;
    }
    w->tx0_next = next;
    w->tx0_sent++;
    return 0;
}

static void wf_w4_station_notify(void *ctx, const WF4_STATION *s,
                                 const WF4_STATUS *st)
{
    WIFI_RUN_CTX *c = (WIFI_RUN_CTX *)ctx;
    WIFI_W4_STATE *w = &c->w4;

    if (st->phase != w->station_phase_logged) {
        w->station_phase_logged = st->phase;
        wf_logf("mtkwifi: W4 STA phase=%u (%s) result=%u ch=%u aid=%u rssi=%d grant=%u fw=%u tx=%u data_tx=%u rx=%u err=%d fail_phase=%u fail_cmd=%u",
                st->phase, wf_w4_phase_name(st->phase), st->result,
                st->channel, st->aid, st->rssi, st->channel_grant,
                st->channel_firmware_status, st->tx, st->data_tx, st->rx,
                st->error, st->failed_phase, st->failed_command);
    }
    if (s->m1_seen != w->logged_m1) {
        w->logged_m1 = s->m1_seen;
        wf_logf("mtkwifi: W4 WPA M1 seen=%u handshake=%u phase=%u",
                s->m1_seen, s->handshake, st->phase);
    }
    if (s->m2_tx != w->logged_m2) {
        w->logged_m2 = s->m2_tx;
        wf_logf("mtkwifi: W4 WPA M2 tx=%u handshake=%u phase=%u",
                s->m2_tx, s->handshake, st->phase);
    }
    if (s->m3_seen != w->logged_m3 || s->m3_mic_fail != 0u) {
        if (s->m3_seen != w->logged_m3) {
            w->logged_m3 = s->m3_seen;
            wf_logf("mtkwifi: W4 WPA M3 seen=%u mic_fail=%u gtk=%u handshake=%u phase=%u",
                    s->m3_seen, s->m3_mic_fail, s->gtk_found,
                    s->handshake, st->phase);
        }
    }
    if (s->m4_tx != w->logged_m4) {
        w->logged_m4 = s->m4_tx;
        wf_logf("mtkwifi: W4 WPA M4 sent=%u built=%u keys=%u phase=%u",
                s->m4_tx, s->m4_built, s->keys_installed, st->phase);
    }
    if (st->tx_done != w->logged_tx_done) {
        if (st->tx_done <= 8u) {
            wf_logf("mtkwifi: W4 TX_DONE count=%u status=%u retries=%u rate=%u pid=%u",
                    st->tx_done, st->tx_status, st->tx_retries,
                    st->tx_rate, st->tx_pid);
        }
        w->logged_tx_done = st->tx_done;
    }
    if (st->error != (int32_t)w->logged_error && st->error != 0) {
        w->logged_error = (uint32_t)st->error;
        wf_logf("mtkwifi: W4 STA error=%d phase=%u failed_phase=%u failed_cmd=%u",
                st->error, st->phase, st->failed_phase,
                st->failed_command);
    }
}

static int wf_w4_send_aux(WIFI_RUN_CTX *c, uint32_t cid,
                          const uint8_t *body, uint32_t len)
{
    uint8_t *pkt = c->w2.scratch;
    uint32_t total;
    uint32_t seq = c->w4.aux_seq++ & 255u;
    total = wf_w2_build_cmd(pkt, len, cid, seq, 1u, 0x8000u);
    if (total == 0u) return 0;
    if (len != 0u && body != NULL) wf_copy(pkt + 64u, body, len);
    return wf_w2_tx15_send(c, pkt, total, NULL);
}

static int wf_w4_station_command(void *ctx, const WF4_STATION *s,
                                 uint32_t cmd, uint32_t seq)
{
    WIFI_RUN_CTX *c = (WIFI_RUN_CTX *)ctx;
    WIFI_W4_STATE *w = &c->w4;
    uint8_t *pkt = c->w2.scratch;
    uint32_t used = 0u;
    int ok;

    if (cmd == WF4_CMD_PEER_REMOVE && s->join.auth_upper != 0u &&
        s->handshake >= 3u) {
        uint32_t key;
        for (key = WF4_CMD_PAIRWISE_KEY; key <= WF4_CMD_GROUP_KEY; ++key) {
            uint32_t n = 0u;
            if (wf4_build_command(s, key, w->aux_seq++ & 255u,
                                  pkt, 2048u, &n) != 0u) {
                w->cleanup_command_error = 1u;
                return -1;
            }
            pkt[64] = 0u;
            pkt[64u + 13u] = 0u;
            wf_zero(pkt + 64u + 16u, 48u);
            if (!wf_w2_tx15_send(c, pkt, n, NULL)) {
                w->cleanup_command_error = 1u;
                return -1;
            }
        }
    }
    if (cmd == WF4_CMD_BSS_IDLE) {
        uint8_t abort_body[4] = { 0, 0, 0, 0 };
        if (!wf_w4_send_aux(c, 0x17u, abort_body, 4u)) {
            w->cleanup_command_error = 1u;
            return -1;
        }
    }
    if (cmd == WF4_CMD_PAIRWISE_KEY && s->handshake >= 3u &&
        (s->m4_tx > 0u ||
         (s->join.host_supplicant != 0u && s->host_keys_committed != 0u))) {
        /* xaga MT6637: let M4 leave unencrypted before installing keys. */
        wf_delay_us(30000u);
    }
    if (wf4_build_command(s, cmd, seq, pkt, 2048u, &used) != 0u) {
        wf_logf("mtkwifi: W4 cmd build failed cmd=%u seq=%u", cmd, seq);
        return -1;
    }
    ok = wf_w2_tx15_send(c, pkt, used, NULL);
    if (!ok) {
        if (cmd == WF4_CMD_PAIRWISE_KEY || cmd == WF4_CMD_GROUP_KEY ||
            cmd == WF4_CMD_PORT_OPEN) {
            w->key_failures++;
        }
        if (s->pending == 0u &&
            (cmd == WF4_CMD_CH_RELEASE || cmd == WF4_CMD_PEER_REMOVE ||
             cmd == WF4_CMD_BSS_IDLE)) {
            w->cleanup_command_error = 1u;
        }
        wf_logf("mtkwifi: W4 cmd TX failed cmd=%u seq=%u bytes=%u",
                cmd, seq, used);
        return -1;
    }
    if (cmd == WF4_CMD_PORT_OPEN) {
        uint8_t body[12];
        wf_zero(body, sizeof(body));
        body[1] = 1u;
        wf_w2_put16(body + 2u, s->status.aid);
        wf_w2_put16(body + 4u,
                    s->ap.interval != 0u ? (uint32_t)s->ap.interval : 100u);
        if (!wf_w4_send_aux(c, 0x16u, body, 12u)) {
            w->key_failures++;
            wf_logf("mtkwifi: W4 PM cmd TX failed");
            return -1;
        }
    } else if (cmd == WF4_CMD_CONNECTED) {
        uint8_t cam[8];
        wf_zero(cam, sizeof(cam));
        if (!wf_w4_send_aux(c, 0x05u, cam, 8u)) {
            wf_logf("mtkwifi: W4 CAM cmd TX failed (post-assoc)");
            return -1;
        }
        wf_delay_us(15000u);
    } else if (cmd == WF4_CMD_PEER) {
        wf_delay_us(20000u);
    } else if (cmd == WF4_CMD_CH_RELEASE &&
               s->status.phase == WF4_PHASE_RUN) {
        uint8_t cam[8];
        wf_zero(cam, sizeof(cam));
        if (!wf_w4_send_aux(c, 0x05u, cam, 8u)) {
            wf_logf("mtkwifi: W4 CAM cmd TX failed (post-handshake)");
        }
    }
    if (cmd == WF4_CMD_PAIRWISE_KEY) w->pair_key_cmds++;
    if (cmd == WF4_CMD_GROUP_KEY) w->group_key_cmds++;
    if (cmd == WF4_CMD_PORT_OPEN) w->port_open_cmds++;
    if (w->logged_cmds < 32u) {
        w->logged_cmds++;
        wf_logf("mtkwifi: W4 cmd=%u seq=%u bytes=%u pending=%u tx_ok=1",
                cmd, seq, used, s->pending);
    }
    if (s->pending == cmd + 1u && cmd != WF4_CMD_CH_REQUEST) {
        w->submitted_cmd = cmd + 1u;
    }
    return 0;
}

static int wf_w4_station_transmit(void *ctx, const void *frame,
                                  uint32_t bytes, int management, int protect)
{
    WIFI_RUN_CTX *c = (WIFI_RUN_CTX *)ctx;
    WIFI_W4_STATE *w = &c->w4;

    if (management) {
        uint32_t used = 0u;
        uint32_t band = (uint32_t)wf4_channel_band(w->sta.ap.channel);
        uint8_t *pkt = c->w2.scratch;
        if (wf4_build_management((const uint8_t *)frame, bytes, band,
                                 pkt, 2048u, &used) != 0u) {
            wf_logf("mtkwifi: W4 mgmt build failed len=%u band=%u",
                    bytes, band);
            return -1;
        }
        if (!wf_w2_tx15_send(c, pkt, used, NULL)) {
            wf_logf("mtkwifi: W4 mgmt TX failed len=%u used=%u",
                    bytes, used);
            return -1;
        }
        if (w->logged_mgmt < 16u) {
            w->logged_mgmt++;
            wf_logf("mtkwifi: W4 mgmt tx fc=%02x%02x len=%u band=%u used=%u",
                    bytes > 1u ? ((const uint8_t *)frame)[1] : 0u,
                    bytes > 0u ? ((const uint8_t *)frame)[0] : 0u,
                    bytes, band, used);
        }
        return 0;
    }
    {
        int e = wf_w4_tx0_data(c, frame, bytes, protect);
        if (e == 0) {
            if (w->data_tx_logged < 16u) {
                uint32_t et = (bytes >= 14u) ?
                    wf_w4_be16((const uint8_t *)frame + 12u) : 0u;
                w->data_tx_logged++;
                wf_logf("mtkwifi: W4 TX0 data #%u bytes=%u et=%04x protect=%d tokens_sent=%u",
                        w->data_tx_logged, bytes, et, protect,
                        w->tx0_sent);
            }
            return 0;
        }
        if (e == -16) return -16;
        wf_logf("mtkwifi: W4 TX0 data fail bytes=%u protect=%d",
                bytes, protect);
        return -1;
    }
}

static int wf_w4_station_random(void *ctx, void *out, uint32_t bytes)
{
    wf_w4_rand_bytes(ctx, out, bytes);
    return 0;
}

static int wf_w4_is_dhcp_offer(const uint8_t *p, uint32_t n)
{
    uint32_t ihl, off, udp, dhcp, at, end;
    if (n < 14u + 20u + 8u + 244u || wf_w4_be16(p + 12u) != 0x0800u) {
        return 0;
    }
    ihl = ((uint32_t)p[14] & 0x0Fu) * 4u;
    if (ihl < 20u || 14u + ihl + 8u > n || p[14u + 9u] != 17u) return 0;
    off = 14u + ihl;
    udp = off;
    if (wf_w4_be16(p + udp) != 67u ||
        wf_w4_be16(p + udp + 2u) != 68u) {
        return 0;
    }
    dhcp = udp + 8u;
    end = n;
    if (dhcp + 240u > end || p[dhcp] != 2u ||
        p[dhcp + 236u] != 0x63u || p[dhcp + 237u] != 0x82u ||
        p[dhcp + 238u] != 0x53u || p[dhcp + 239u] != 0x63u) {
        return 0;
    }
    at = dhcp + 240u;
    while (at + 1u < end) {
        uint32_t opt = p[at++];
        uint32_t len;
        if (opt == 255u) break;
        if (opt == 0u) continue;
        if (at >= end) break;
        len = p[at++];
        if (len > end - at) break;
        if (opt == 53u && len == 1u &&
            (p[at] == 2u || p[at] == 5u)) {
            return 1;
        }
        at += len;
    }
    return 0;
}

static void wf_w5_deliver_rx(WIFI_RUN_CTX *c, const uint8_t *frame,
                             uint32_t bytes);
static void wf_w5b_deliver_eth(WIFI_RUN_CTX *c, const uint8_t *frame,
                               uint32_t bytes);

static void wf_w4_station_ethernet(void *ctx, const void *frame,
                                   uint32_t bytes)
{
    WIFI_RUN_CTX *c = (WIFI_RUN_CTX *)ctx;
    WIFI_W4_STATE *w = &c->w4;
    const uint8_t *p = (const uint8_t *)frame;
    uint32_t et = (bytes >= 14u) ? wf_w4_be16(p + 12u) : 0u;

    if (w->first_rx_ethertype == 0u) {
        w->first_rx_ethertype = et;
        w->first_rx_len = bytes;
    }
    if (w->data_rx_logged < 8u) {
        w->data_rx_logged++;
        wf_logf("mtkwifi: W4 DATA RX #%u len=%u et=%04x dst=%02x:%02x:%02x:%02x:%02x:%02x src=%02x:%02x:%02x:%02x:%02x:%02x",
                w->data_rx_logged, bytes, et,
                bytes >= 6u ? p[0] : 0u, bytes >= 6u ? p[1] : 0u,
                bytes >= 6u ? p[2] : 0u, bytes >= 6u ? p[3] : 0u,
                bytes >= 6u ? p[4] : 0u, bytes >= 6u ? p[5] : 0u,
                bytes >= 14u ? p[6] : 0u, bytes >= 14u ? p[7] : 0u,
                bytes >= 14u ? p[8] : 0u, bytes >= 14u ? p[9] : 0u,
                bytes >= 14u ? p[10] : 0u, bytes >= 14u ? p[11] : 0u);
    }
    if (!w->dhcp_offer_seen && wf_w4_is_dhcp_offer(p, bytes)) {
        w->dhcp_offer_seen = 1u;
        wf_logf("mtkwifi: W4 DHCP offer/ack seen len=%u", bytes);
    }
    if (c->dev != NULL && c->dev->W5.Active != 0) {
        wf_w5_deliver_rx(c, p, bytes);
    }
    if (c->dev != NULL && c->dev->W5B.Active != 0) {
        wf_w5b_deliver_eth(c, p, bytes);
    }
}

static void wf_w4_process_rx_frame(WIFI_RUN_CTX *c, uint32_t ring,
                                   const uint8_t *buf, uint32_t len)
{
    WIFI_W4_STATE *w = &c->w4;
    WF4_STATION *s = &w->sta;
    uint32_t d0;

    if (len < 8u) return;
    d0 = wf_w2_le32(buf);
    if ((d0 >> 27) == 6u) {
        (void)wf_w4_tx0_complete(c, buf, len);
        return;
    }
    if (ring == 0u || ring == 1u ||
        (ring == 2u && len >= 24u &&
         ((d0 >> 27) == 2u ||
          ((d0 >> 16) & WF_W3_RX_SW_TYPE_MASK) == WF_W3_RX_SW_FRAME))) {
        if (s->status.phase >= WF4_PHASE_AUTH &&
            s->status.phase < WF4_PHASE_FAILED) {
            int e = wf4_station_receive_raw(s, buf, len, w->now_us);
            if (e < 0 && w->logged_rx_reject < 16u) {
                w->logged_rx_reject++;
                wf_logf("mtkwifi: W4 RX reject ring=%u len=%u rc=%d reject_code=%u rxd=%08x/%08x/%08x/%08x",
                        ring, len, e, s->status.rx_reject_code,
                        wf_w2_le32(buf), wf_w2_le32(buf + 4u),
                        wf_w2_le32(buf + 8u), wf_w2_le32(buf + 12u));
            }
        }
        return;
    }
    if (ring == 2u) {
        const uint8_t *p;
        uint32_t evlen, eid, seq, i;
        if (len < 24u + 12u) return;
        p = buf + 24u;
        evlen = wf_w2_le16(p);
        eid = p[4];
        seq = p[5];
        if (evlen < 12u || evlen > len - 24u) return;
        for (i = 0u; i < 4u; ++i) {
            if (i * 4u + 4u <= evlen) {
                uint32_t v = wf_w2_le32(p + i * 4u);
                c->w4res->last_event[i] = v;
                if (c->w3res != NULL) c->w3res->last_event[i] = v;
            }
        }
        if (w->logged_events < 64u) {
            w->logged_events++;
            wf_logf("mtkwifi: W4 event eid=%02x seq=%u len=%u type=%04x data=%02x%02x%02x%02x",
                    eid, seq, evlen, wf_w2_le16(p + 2u),
                    (uint32_t)p[12], (uint32_t)p[13],
                    (uint32_t)p[14], (uint32_t)p[15]);
        }
        if (eid == 0x27u && evlen >= 24u && p[14] == 3u) {
            uint32_t n = wf_w2_le16(p + 20u);
            if (n <= evlen - 24u) {
                char msg[192];
                uint32_t j;
                if (n > sizeof(msg) - 1u) n = sizeof(msg) - 1u;
                for (j = 0u; j < n; ++j) {
                    uint8_t ch = p[24u + j];
                    msg[j] = (ch >= 32u && ch < 127u) ? (char)ch : ' ';
                }
                msg[n] = 0;
                wf_logf("mtkwifi: W4 firmware: %s", msg);
            }
        }
        if (eid == 0x00u || eid == 0xFDu) {
            if (evlen >= 14u && c->w3res != NULL) {
                uint32_t status, cid;
                if (eid == 0xFDu) {
                    status = p[12];
                    cid = p[13];
                } else {
                    cid = p[12];
                    status = p[13];
                }
                c->w3res->cmd_results_seen++;
                if (status != 0u) c->w3res->cmd_results_failed++;
                c->w3res->last_cmd_result_cid = cid;
                c->w3res->last_cmd_result_status = status;
                c->w3res->last_cmd_result_seq = seq;
                wf_logf("mtkwifi: W4 command result cid=%02x status=%u event_seq=%u",
                        cid, status, seq);
            }
        }
        if (eid == 0x0Fu || eid == 0x10u) {
            int e = wf4_station_event_legacy(s, p, evlen, w->now_us);
            if (e < 0) {
                wf_logf("mtkwifi: W4 station event malformed eid=%02x seq=%u len=%u rc=%d",
                        eid, seq, evlen, e);
            }
        }
    }
}

static int wf_w4_poll_rx(WIFI_RUN_CTX *c, uint32_t max_per_ring,
                         int *activity)
{
    uint8_t *frame = c->w2.scratch + 4096u;
    uint32_t ring;
    int refresh = 0;

    if (c->w4.now_us >= c->w4.next_own_us) {
        refresh = 1;
        c->w4.next_own_us = c->w4.now_us + 20000u;
    }
    if (!wf_w4_driver_own(c, refresh)) return -1;
    for (ring = 0u; ring < WF_W2_RX_RINGS; ++ring) {
        uint32_t n;
        for (n = 0u; n < max_per_ring; ++n) {
            uint32_t len = 0u;
            int r = wf_w2_rx_poll(c, ring, frame, 4096u, &len);
            if (r < 0) return -1;
            if (r == 0) break;
            *activity = 1;
            wf_w4_process_rx_frame(c, ring, frame, len);
        }
    }
    return 0;
}

static int wf_w4_station_pump(WIFI_RUN_CTX *c)
{
    if (c->w4.submitted_cmd != 0u) {
        uint32_t cmd = c->w4.submitted_cmd - 1u;
        c->w4.submitted_cmd = 0u;
        if (wf4_station_control_sent(&c->w4.sta, cmd) < 0) {
            wf_logf("mtkwifi: W4 control_sent cmd=%u failed", cmd);
            return 0;
        }
    }
    return 1;
}

static uint32_t wf_w4_build_dhcp_discover(WIFI_RUN_CTX *c, uint8_t *f,
                                          uint32_t cap)
{
    const uint32_t dhcp_len = 300u;
    const uint32_t total = 14u + 20u + 8u + dhcp_len;
    uint8_t *ip, *udp, *dhcp;
    uint32_t sum, id;
    if (cap < total) return 0u;
    wf_zero(f, total);
    wf_zero(f, 6u);
    for (sum = 0u; sum < 6u; ++sum) f[sum] = 0xFFu;
    wf_copy(f + 6u, c->w4.sta.mac, 6u);
    wf_w4_put_be16(f + 12u, 0x0800u);
    ip = f + 14u;
    id = wf_w4_rand32(c) & 0xFFFFu;
    ip[0] = 0x45u;
    ip[2] = 0x00u; ip[3] = 0x00u;
    wf_w4_put_be16(ip + 2u, 20u + 8u + dhcp_len);
    wf_w4_put_be16(ip + 4u, id);
    wf_w4_put_be16(ip + 6u, 0u);
    ip[8] = 64u;
    ip[9] = 17u;
    wf_w4_put_be16(ip + 10u, 0u);
    wf_w4_put_be16(ip + 12u, 0u);
    wf_w4_put_be16(ip + 14u, 0u);
    wf_w4_put_be16(ip + 16u, 0xFFFFu);
    wf_w4_put_be16(ip + 18u, 0xFFFFu);
    wf_w4_put_be16(ip + 10u, wf_w4_ip_checksum(ip, 20u));
    udp = ip + 20u;
    wf_w4_put_be16(udp + 0u, 68u);
    wf_w4_put_be16(udp + 2u, 67u);
    wf_w4_put_be16(udp + 4u, 8u + dhcp_len);
    wf_w4_put_be16(udp + 6u, 0u);
    dhcp = udp + 8u;
    dhcp[0] = 1u;
    dhcp[1] = 1u;
    dhcp[2] = 6u;
    dhcp[3] = 0u;
    wf_w4_put_be32(dhcp + 4u, c->w4.probe_xid);
    wf_w4_put_be16(dhcp + 8u, 0u);
    wf_w4_put_be16(dhcp + 10u, 0x8000u);
    wf_copy(dhcp + 28u, c->w4.sta.mac, 6u);
    dhcp[236] = 0x63u;
    dhcp[237] = 0x82u;
    dhcp[238] = 0x53u;
    dhcp[239] = 0x63u;
    dhcp[240] = 53u;
    dhcp[241] = 1u;
    dhcp[242] = 1u;
    dhcp[243] = 55u;
    dhcp[244] = 3u;
    dhcp[245] = 1u;
    dhcp[246] = 3u;
    dhcp[247] = 6u;
    dhcp[248] = 255u;
    return total;
}

static int wf_w4_send_probe(WIFI_RUN_CTX *c)
{
    uint8_t *frame = c->w2.scratch + 2048u;
    uint32_t bytes = wf_w4_build_dhcp_discover(c, frame, 512u);
    int e;
    if (bytes == 0u) return -1;
    e = wf4_station_output(&c->w4.sta, frame, bytes);
    if (e == 0) {
        c->w4.probe_tx++;
        wf_logf("mtkwifi: W4 DHCP discover tx #%u xid=%08x bytes=%u tx0_sent=%u",
                c->w4.probe_tx, c->w4.probe_xid, bytes,
                c->w4.tx0_sent);
        return 1;
    }
    if (e == -16) {
        wf_logf("mtkwifi: W4 DHCP discover TX0 busy; retrying");
        return 0;
    }
    wf_logf("mtkwifi: W4 DHCP discover tx failed rc=%d", e);
    return -1;
}

static void wf_w4_fill_station_result(WIFI_RUN_CTX *c)
{
    MTK_WIFI_W4_RESULT *w4 = c->w4res;
    WIFI_W4_STATE *w = &c->w4;
    WF4_STATION *s = &w->sta;
    uint32_t i;

    w4->station_phase = s->status.phase;
    w4->station_result = s->status.result;
    w4->station_error = s->status.error;
    w4->failed_phase = s->status.failed_phase;
    w4->failed_command = s->status.failed_command;
    w4->channel = s->status.channel;
    w4->aid = s->status.aid;
    w4->station_rssi = s->status.rssi;
    w4->channel_ack = s->status.channel_ack;
    w4->channel_grant = s->status.channel_grant;
    w4->channel_fw_status = s->status.channel_firmware_status;
    w4->tx_pid = s->status.tx_pid;
    w4->tx_done = s->status.tx_done;
    w4->tx_status = s->status.tx_status;
    w4->tx_retries = s->status.tx_retries;
    w4->tx_rate = s->status.tx_rate;
    w4->rx_packets = s->status.rx_packets;
    w4->rx_auth = s->status.rx_auth;
    w4->rx_addr_mismatch = s->status.rx_address_mismatch;
    w4->rx_mgmt_status = s->status.rx_management_status;
    w4->rx_reject_code = s->status.rx_reject_code;
    for (i = 0u; i < 4u; ++i) w4->rx_reject_rxd[i] = s->status.rx_reject_rxd[i];
    w4->tx_total = s->status.tx;
    w4->tx_data = s->status.data_tx;
    w4->rx_data = s->status.rx;
    w4->rx_rejected = s->status.rejected;
    w4->handshake = s->handshake;
    w4->keys_installed = s->keys_installed;
    w4->m1_seen = s->m1_seen;
    w4->m2_tx = s->m2_tx;
    w4->m3_seen = s->m3_seen;
    w4->m3_mic_fail = s->m3_mic_fail;
    w4->m4_built = s->m4_built;
    w4->m4_tx = s->m4_tx;
    w4->gtk_found = s->gtk_found;
    w4->port_open = s->port_open;
    w4->pairwise_key_cmds = w->pair_key_cmds;
    w4->group_key_cmds = w->group_key_cmds;
    w4->port_open_cmds = w->port_open_cmds;
    w4->key_cmd_failures = w->key_failures;
    w4->tx0_sent = w->tx0_sent;
    w4->tx0_complete = w->tx0_complete;
    w4->tx0_fault = w->tx0_fault;
    w4->data_probe_ms = w->probe_timeout_ms;
    w4->data_probe_tx = w->probe_tx;
    w4->data_probe_rx_base = w->probe_rx_base;
    w4->data_probe_ok = w->probe_ok;
    w4->dhcp_offer_seen = w->dhcp_offer_seen;
    w4->data_rx_logged = w->data_rx_logged;
    w4->first_rx_ethertype = w->first_rx_ethertype;
    w4->first_rx_len = w->first_rx_len;
}

static void wf_w4_station_shutdown(WIFI_RUN_CTX *c)
{
    WIFI_W4_STATE *w = &c->w4;
    WF4_STATION *s = &w->sta;
    uint32_t i;

    if (s->io.command == NULL) {
        w->station_cleanup_ok = 1u;
        return;
    }
    if (s->status.phase == WF4_PHASE_RUN) {
        wf4_station_disconnect(s, 0);
    }
    for (i = 0u; i < 260u &&
         s->status.phase == WF4_PHASE_DISCONNECTING; ++i) {
        int activity = 0;
        (void)wf_w4_poll_rx(c, 16u, &activity);
        w->now_us += 1000ULL;
        wf4_station_tick(s, w->now_us);
        wf_delay_us(1000u);
    }
    if (s->status.phase == WF4_PHASE_DISCONNECTING) {
        uint64_t deadline = s->deadline != 0u ?
                            s->deadline : (w->now_us + 300000ULL);
        wf4_station_tick(s, deadline);
    }
    if (s->status.phase == WF4_PHASE_DOWN ||
        s->status.phase == WF4_PHASE_FAILED) {
        for (i = 0u; i < 30u; ++i) {
            int activity = 0;
            (void)wf_w4_poll_rx(c, 16u, &activity);
            w->now_us += 1000ULL;
            wf_delay_us(1000u);
        }
    }
    w->station_cleanup_ok =
        ((s->status.phase == WF4_PHASE_DOWN ||
          s->status.phase == WF4_PHASE_FAILED) &&
         w->cleanup_command_error == 0u) ? 1u : 0u;
    wf4_station_clear_secrets(s);
    wf_logf("mtkwifi: W4 station cleanup phase=%u (%s) ok=%u cleanup_cmd_err=%u",
            s->status.phase, wf_w4_phase_name(s->status.phase),
            w->station_cleanup_ok, w->cleanup_command_error);
}

static int wf_w4_station_run(WIFI_RUN_CTX *c,
                             const MTK_WIFI_W4_REQUEST *req,
                             WF4_JOIN *join, uint32_t pmk_source,
                             int persistent)
{
    WIFI_W4_STATE *w = &c->w4;
    WF4_STATION *s = &w->sta;
    MTK_WIFI_W4_RESULT *w4 = c->w4res;
    WF4_IO io;
    uint8_t mac[6];
    uint32_t lo = c->w2res->wifi_mac_lo;
    uint32_t hi = c->w2res->wifi_mac_hi;
    uint32_t elapsed = 0u;
    uint32_t max_ms = 15000u;
    int e;
    int conn_ok = 0;

    (void)pmk_source;
    mac[0] = (uint8_t)(lo & 0xFFu);
    mac[1] = (uint8_t)((lo >> 8) & 0xFFu);
    mac[2] = (uint8_t)((lo >> 16) & 0xFFu);
    mac[3] = (uint8_t)((lo >> 24) & 0xFFu);
    mac[4] = (uint8_t)(hi & 0xFFu);
    mac[5] = (uint8_t)((hi >> 8) & 0xFFu);

    io.context = c;
    io.command = wf_w4_station_command;
    io.transmit = wf_w4_station_transmit;
    io.random = wf_w4_station_random;
    io.notify = wf_w4_station_notify;
    io.ethernet = wf_w4_station_ethernet;

    w->now_us = 1000000ULL;
    w->next_own_us = 0u;
    w->aux_seq = (c->w3.seq + 0x40u) & 255u;
    w->station_phase_logged = 0xFFFFFFFFu;
    w->logged_m1 = w->logged_m2 = w->logged_m3 = w->logged_m4 = 0u;
    w->logged_tx_done = 0u;
    w->logged_error = 0u;
    w->submitted_cmd = 0u;
    w->probe_started = 0u;
    w->probe_ok = 0u;
    w->probe_rx_base = 0u;
    w->rx_after_probe = 0u;
    w->station_cleanup_ok = 1u;
    w->cleanup_command_error = 0u;
    w->now_us = 1000000ULL;

    {
        uint32_t join_auth = join->auth_upper;
        uint8_t join_bssid[6];
        wf_copy(join_bssid, join->bssid, 6u);
        e = wf4_station_begin_soc7(s, &io, mac, join, &w->candidate,
                                   w->now_us);
        wf_w4_secure_zero(join, (uint32_t)sizeof(*join));
        if (e != 0) {
            wf_w4_fail_result(c, MTK_WIFI_W4_STAGE_TARGET,
                              ((uint32_t)(-e)) & 0xFFu);
            wf_logf("mtkwifi: W4 station begin failed rc=%d", e);
            w->station_cleanup_ok = 1u;
            return 0;
        }
        w->station_started = 1u;
        wf_logf("mtkwifi: W4 station begin ok ssid_len=%u auth_upper=%u channel=%u bssid=%02x:%02x:%02x:%02x:%02x:%02x",
                req->ssid_len, join_auth, s->ap.channel,
                (uint32_t)join_bssid[0], (uint32_t)join_bssid[1],
                (uint32_t)join_bssid[2], (uint32_t)join_bssid[3],
                (uint32_t)join_bssid[4], (uint32_t)join_bssid[5]);
    }

    w->probe_timeout_ms = req->probe_timeout_ms;
    if (w->probe_timeout_ms == 0u) w->probe_timeout_ms = MTK_WIFI_W4_PROBE_DEFAULT_MS;
    if (w->probe_timeout_ms < 1000u) w->probe_timeout_ms = 1000u;
    if (w->probe_timeout_ms > MTK_WIFI_W4_PROBE_MAX_MS) {
        w->probe_timeout_ms = MTK_WIFI_W4_PROBE_MAX_MS;
    }

    while (elapsed < max_ms) {
        int activity = 0;
        if (!wf_w4_station_pump(c)) {
            if (s->status.phase == WF4_PHASE_FAILED) break;
        }
        if (wf_w4_poll_rx(c, 32u, &activity) < 0) {
            wf_w4_fail_result(c, MTK_WIFI_W4_STAGE_STATION, 0x700u);
            wf_logf("mtkwifi: W4 RX poll failed at elapsed_ms=%u", elapsed);
            break;
        }
        wf4_station_tick(s, w->now_us);

        if (s->status.phase == WF4_PHASE_RUN) {
            if (persistent) {
                wf_logf("mtkwifi: W5 station RUN link up ch=%u aid=%u handshake=%u keys=%u tx0_sent=%u",
                        s->status.channel, s->status.aid, s->handshake,
                        s->keys_installed, w->tx0_sent);
                break;
            }
            if (w->probe_started == 0u) {
                w->probe_started = 1u;
                w->probe_rx_base = s->status.rx;
                w->probe_xid = wf_w4_rand32(c);
                w->probe_next_tx_us = w->now_us;
                w->probe_deadline_us =
                    w->now_us + (uint64_t)w->probe_timeout_ms * 1000ULL;
                wf_logf("mtkwifi: W4 data probe start timeout_ms=%u xid=%08x rx_base=%u",
                        w->probe_timeout_ms, w->probe_xid,
                        w->probe_rx_base);
            }
            if (s->status.rx > w->probe_rx_base) {
                w->rx_after_probe = s->status.rx - w->probe_rx_base;
            }
            if (w->probe_tx > 0u && w->rx_after_probe > 0u) {
                w->probe_ok = 1u;
                wf_logf("mtkwifi: W4 data probe ok probe_tx=%u rx_after=%u dhcp=%u tx0_complete=%u",
                        w->probe_tx, w->rx_after_probe,
                        w->dhcp_offer_seen, w->tx0_complete);
                break;
            }
            if (w->now_us >= w->probe_next_tx_us &&
                w->probe_tx < 8u) {
                int pe = wf_w4_send_probe(c);
                if (pe < 0) {
                    wf_w4_fail_result(c, MTK_WIFI_W4_STAGE_DATA_TX,
                                      w->probe_tx);
                    break;
                }
                w->probe_next_tx_us = w->now_us +
                    (pe == 1 ? 1000000ULL : 2000ULL);
            }
            if (w->now_us >= w->probe_deadline_us) {
                wf_logf("mtkwifi: W4 data probe timeout tx=%u rx_after=%u rx_total=%u tx0_sent=%u tx0_complete=%u",
                        w->probe_tx, w->rx_after_probe,
                        s->status.rx, w->tx0_sent, w->tx0_complete);
                break;
            }
        } else if (s->status.phase == WF4_PHASE_FAILED ||
                   s->status.phase == WF4_PHASE_DOWN) {
            break;
        }
        w->now_us += 1000ULL;
        elapsed++;
        wf_delay_us(1000u);
    }

    conn_ok = (s->status.phase == WF4_PHASE_RUN &&
               s->status.result == 1u) ? 1 : 0;
    if (!conn_ok && w4->error_stage == 0u) {
        uint32_t stage = MTK_WIFI_W4_STAGE_STATION;
        uint32_t detail;
        switch (s->status.failed_phase) {
        case WF4_PHASE_AUTH:
            stage = MTK_WIFI_W4_STAGE_AUTH;
            break;
        case WF4_PHASE_ASSOC:
            stage = MTK_WIFI_W4_STAGE_ASSOC;
            break;
        case WF4_PHASE_KEYS:
            stage = MTK_WIFI_W4_STAGE_HANDSHAKE;
            break;
        case WF4_PHASE_INSTALL:
            stage = MTK_WIFI_W4_STAGE_KEY_INSTALL;
            break;
        case WF4_PHASE_CONFIG:
        case WF4_PHASE_CHANNEL:
        case WF4_PHASE_RUN:
        default:
            stage = MTK_WIFI_W4_STAGE_STATION;
            break;
        }
        detail = ((uint32_t)s->status.failed_phase << 16) |
                 ((uint32_t)s->status.failed_command << 8) |
                 ((uint32_t)(-(s->status.error)) & 0xFFu);
        if (s->status.failed_phase == 0u) {
            detail = ((uint32_t)(-(s->status.error)) & 0xFFu) |
                     (0x8000u | (elapsed & 0x3FFu));
        }
        wf_w4_fail_result(c, stage, detail);
    }
    if (!persistent && conn_ok && w4->error_stage == 0u && w->probe_ok == 0u) {
        uint32_t detail = ((w->probe_tx & 0xFFu) << 16) |
                          ((s->status.rx & 0xFFu) << 8) |
                          (w->tx0_complete & 0xFFu);
        if (w->probe_tx == 0u) {
            wf_w4_fail_result(c, MTK_WIFI_W4_STAGE_DATA_TX, detail);
        } else {
            wf_w4_fail_result(c, MTK_WIFI_W4_STAGE_DATA_RX, detail);
        }
    }

    wf_w4_fill_station_result(c);
    if (!(persistent && conn_ok && w4->error_stage == 0u)) {
        wf_w4_station_shutdown(c);
    }
    return (conn_ok && (persistent || w->probe_ok != 0u) &&
            w4->error_stage == 0u) ? 1 : 0;
}

static NTSTATUS wf_run_w4_core(PMTK_WIFI_DEVICE dev,
                               const MTK_WIFI_W4_REQUEST *req,
                               int persistent)
{
    WIFI_RUN_CTX *c = &dev->Run;
    MTK_WIFI_W4_RESULT *w4 = &dev->LastResultW4;
    MTK_WIFI_W3_RESULT *w3 = &w4->w3;
    MTK_WIFI_W2_RESULT *w2 = &w3->w2;
    MTK_WIFI_W1_RESULT *r = &w2->w1;
    WF4_JOIN join;
    LARGE_INTEGER perf;
    int boot_ok = 0;
    int scan_ok = 0;
    int station_ok = 0;
    int keep_running = 0;
    int common_touched = 0;
    int common_powered = 0;
    int pinmux_restore_ok = 1;
    uint32_t i;
    uint32_t ready_val = 0u;
    uint32_t polls = 0u;
    uint32_t pkt_total = 0u;
    uint32_t boot_fail_stage = 0u;
    uint32_t boot_fail_detail = 0u;
    char ssid_text[33];

    wf_zero(w4, sizeof(*w4));
    w4->version = MTK_WIFI_W4_UAPI_VERSION;
    w4->size = (uint32_t)sizeof(*w4);
    wf_zero(w3, sizeof(*w3));
    w3->version = MTK_WIFI_W3_UAPI_VERSION;
    w3->size = (uint32_t)sizeof(*w3);
    wf_zero(w2, sizeof(*w2));
    w2->version = MTK_WIFI_W2_UAPI_VERSION;
    w2->size = (uint32_t)sizeof(*w2);
    wf_zero(r, sizeof(*r));
    r->version = MTK_WIFI_UAPI_VERSION;
    r->size = (uint32_t)sizeof(*r);
    for (i = 0u; i < MTK_WIFI_LDO_FIELD_COUNT; ++i) {
        r->ldo_final[i] = 0xFFFFFFFFU;
    }
    wf_zero(c, sizeof(*c));
    c->dev = dev;
    c->res = r;
    c->w2res = w2;
    c->w3res = w3;
    c->w4res = w4;
    c->w3.fem_profile = dev->W3FemProfile;
    if (c->w3.fem_profile > MTK_WIFI_W3_FEM_MAX_PROFILE) {
        c->w3.fem_profile = MTK_WIFI_W3_FEM_DEFAULT;
    }
    for (i = 0u; i < MTK_WIFI_LDO_FIELD_COUNT; ++i) {
        c->supplies[i] = g_supply_template[i];
    }

    c->w4.capture_enabled = 1u;
    c->w4.req_ssid_len = req->ssid_len;
    wf_copy(c->w4.req_ssid, req->ssid, req->ssid_len);
    wf_copy(c->w4.req_bssid, req->bssid, 6u);
    c->w4.req_bssid_set = 0u;
    for (i = 0u; i < 6u; ++i) c->w4.req_bssid_set |= req->bssid[i];
    c->w4.req_bssid_set = c->w4.req_bssid_set ? 1u : 0u;
    c->w4.req_channel = req->channel;
    c->w4.req_has_psk = req->psk_len != 0u ? 1u : 0u;
    c->w4.station_cleanup_ok = 1u;
    perf = KeQueryPerformanceCounter(NULL);
    c->w4.rng_state = (uint32_t)perf.LowPart ^ (uint32_t)perf.HighPart ^
                      (uint32_t)(uintptr_t)dev ^ (++dev->W4Seed) ^ 0xA5C31E7Bu;
    if (c->w4.rng_state == 0u) c->w4.rng_state = 0x9E3779B9u;

    wf_w4_format_ssid(req->ssid, req->ssid_len, ssid_text,
                      sizeof(ssid_text));
    wf_logf("mtkwifi: W4 start uapi=%u result_size=%u firmware_dir=C:\\Windows\\System32\\drivers\\mtkwifi fem_profile=%u target_ssid_len=%u target_ssid=%s psk_mode=%s bssid_set=%u channel=%u probe_ms=%u",
            w4->version, w4->size, c->w3.fem_profile,
            req->ssid_len, ssid_text,
            req->psk_len == 0u ? "open" :
            (req->psk_len == 64u ? "wpa2-hex-pmk" : "wpa2-psk"),
            c->w4.req_bssid_set, req->channel, req->probe_timeout_ms);

    if (!wf_w2_preload(c, dev)) {
        boot_fail_stage = MTK_WIFI_W2_STAGE_PRELOAD;
        boot_fail_detail = c->w2.fail_detail;
        wf_w3_fail(c, MTK_WIFI_W3_STAGE_W2_BOOT, boot_fail_stage);
        wf_w4_fail_result(c, MTK_WIFI_W4_STAGE_W2_BOOT,
                          0x10000000u | boot_fail_detail);
        goto finish;
    }
    if (!wf_map_all(c)) {
        boot_fail_stage = MTK_WIFI_W2_STAGE_MMAP;
        boot_fail_detail = 1u;
        wf_w2_fail(c, MTK_WIFI_W2_STAGE_MMAP, 1u);
        wf_w3_fail(c, MTK_WIFI_W3_STAGE_W2_BOOT, boot_fail_stage);
        wf_w4_fail_result(c, MTK_WIFI_W4_STAGE_W2_BOOT, 0x20000001u);
        goto finish;
    }
    if (!wf_pmif_probe(c)) {
        boot_fail_stage = MTK_WIFI_W2_STAGE_W1_BRINGUP;
        boot_fail_detail = 0x100u;
        wf_w2_fail(c, MTK_WIFI_W2_STAGE_W1_BRINGUP, boot_fail_detail);
        wf_w3_fail(c, MTK_WIFI_W3_STAGE_W2_BOOT, boot_fail_stage);
        wf_w4_fail_result(c, MTK_WIFI_W4_STAGE_W2_BOOT, 0x30000000u | boot_fail_detail);
        goto finish;
    }
    if (!wf_power_on(c)) {
        common_touched = 1;
        boot_fail_stage = MTK_WIFI_W2_STAGE_W1_BRINGUP;
        boot_fail_detail = 0x200u;
        wf_w2_fail(c, MTK_WIFI_W2_STAGE_W1_BRINGUP, boot_fail_detail);
        wf_w4_fail_result(c, MTK_WIFI_W4_STAGE_W2_BOOT, 0x30000000u | boot_fail_detail);
        goto cleanup;
    }
    common_touched = 1;
    if (!wf_identify(c)) {
        boot_fail_stage = MTK_WIFI_W2_STAGE_W1_BRINGUP;
        boot_fail_detail = 0x300u;
        wf_w2_fail(c, MTK_WIFI_W2_STAGE_W1_BRINGUP, boot_fail_detail);
        wf_w4_fail_result(c, MTK_WIFI_W4_STAGE_W2_BOOT, 0x30000000u | boot_fail_detail);
        goto cleanup;
    }
    if (!wf_d_die_cfg(c)) {
        boot_fail_stage = MTK_WIFI_W2_STAGE_W1_BRINGUP;
        boot_fail_detail = 0x400u;
        wf_w2_fail(c, MTK_WIFI_W2_STAGE_W1_BRINGUP, boot_fail_detail);
        wf_w4_fail_result(c, MTK_WIFI_W4_STAGE_W2_BOOT, 0x30000000u | boot_fail_detail);
        goto cleanup;
    }
    if (!wf_conn_pos3(c)) {
        boot_fail_stage = MTK_WIFI_W2_STAGE_W1_BRINGUP;
        boot_fail_detail = 0x500u;
        wf_w2_fail(c, MTK_WIFI_W2_STAGE_W1_BRINGUP, boot_fail_detail);
        wf_w4_fail_result(c, MTK_WIFI_W4_STAGE_W2_BOOT, 0x30000000u | boot_fail_detail);
        goto cleanup;
    }
    if (!wf_wt_slp_adie_cfg(c)) {
        boot_fail_stage = MTK_WIFI_W2_STAGE_W1_BRINGUP;
        boot_fail_detail = 0x600u;
        wf_w2_fail(c, MTK_WIFI_W2_STAGE_W1_BRINGUP, boot_fail_detail);
        wf_w4_fail_result(c, MTK_WIFI_W4_STAGE_W2_BOOT, 0x30000000u | boot_fail_detail);
        goto cleanup;
    }
    if (!wf_adie_prep(c)) {
        boot_fail_stage = MTK_WIFI_W2_STAGE_W1_BRINGUP;
        boot_fail_detail = 0x700u;
        wf_w2_fail(c, MTK_WIFI_W2_STAGE_W1_BRINGUP, boot_fail_detail);
        wf_w4_fail_result(c, MTK_WIFI_W4_STAGE_W2_BOOT, 0x30000000u | boot_fail_detail);
        goto cleanup;
    }
    common_powered = 1;

    if (!wf_w2_map(c)) goto boot_fail;
    if (!wf_w2_wfsys_power_on(c)) goto boot_fail;
    if (!wf_w2_emi_stage(c)) goto boot_fail;
    if (!wf_w2_rom_release(c)) goto boot_fail;
    if (!wf_w2_acquire_owner(c)) goto boot_fail;
    if (!wf_w2_wfdma_init(c)) goto boot_fail;
    if (!wf_w3_pinmux_apply(c)) goto cleanup;
    wf_w3_log_hw_state(c, "pre_phy");
    if (!wf_w3_phy_prepare(c)) goto cleanup;
    wf_w3_log_hw_state(c, "post_phy");
    if (!wf_w2_dyn_copy(c)) goto boot_fail;

    pkt_total = wf_w2_build_cmd(c->w2.scratch, 8u, 0x41u, 3u, 0u, 0x8000u);
    if (pkt_total == 0u ||
        !wf_w2_tx15_send(c, c->w2.scratch, pkt_total, NULL)) {
        wf_w2_fail(c, MTK_WIFI_W2_STAGE_FW_START, 1u);
        goto boot_fail;
    }
    w2->fw_start_tx_ok = 1u;
    wf_logf("mtkwifi: W4 FW_START sent cid=41 seq=3");

    for (polls = 0u; polls < 3000u; ++polls) {
        if (!wf_w2_rd(c, 0x180600F0U, &ready_val)) {
            wf_w2_fail(c, MTK_WIFI_W2_STAGE_N9_READY, 1u);
            goto boot_fail;
        }
        if ((ready_val & WF_W2_READY_BITS) == WF_W2_READY_BITS) {
            w2->n9_ready = 1u;
            w2->n9_ready_value = ready_val;
            w2->n9_polls = polls;
            break;
        }
        wf_delay_us(1000u);
    }
    if (!w2->n9_ready) {
        w2->n9_ready_value = ready_val;
        w2->n9_polls = polls;
        wf_w2_fail(c, MTK_WIFI_W2_STAGE_N9_READY, ready_val);
        goto boot_fail;
    }
    w2->ready_reg = ready_val;
    wf_logf("mtkwifi: W4 N9 ready value=%08x polls=%u", ready_val, polls);

    for (i = 0u; i < 200u; ++i) {
        uint32_t len = 0u;
        uint8_t *frame = c->w2.scratch + 4096u;
        int rr = wf_w2_rx_poll(c, 2u, frame, 4096u, &len);
        if (rr < 0) {
            wf_w2_fail(c, MTK_WIFI_W2_STAGE_N9_READY, 2u);
            goto boot_fail;
        }
        if (rr > 0) {
            wf_w2_record_event(c, frame, len);
            if (len >= 24u + 12u && frame[28] == 1u &&
                frame[29] == 3u) {
                w2->fw_start_result_seen = 1u;
                w2->fw_start_status = frame[32];
                w2->fw_start_cid = frame[33];
                w2->fw_start_seq = frame[29];
                break;
            }
            continue;
        }
        wf_delay_us(1000u);
    }
    if (!wf_w2_get_capability(c)) goto boot_fail;
    boot_ok = 1;
    w2->success = 1u;

    if (!wf_w3_control_init(c)) {
        wf_w4_fail_result(c, MTK_WIFI_W4_STAGE_W2_BOOT,
                          ((uint32_t)c->w3.fail_stage << 16) |
                          (c->w3.fail_detail & 0xFFFFu));
        goto cleanup;
    }
    wf_w3_log_hw_state(c, "post_ctrl");
    if (!wf_w3_scan(c)) {
        wf_w4_fail_result(c, MTK_WIFI_W4_STAGE_SCAN,
                          ((uint32_t)c->w3.fail_stage << 16) |
                          (c->w3.fail_detail & 0xFFFFu));
        goto cleanup;
    }
    scan_ok = 1;
    (void)wf_w2_wfdma_record(c);
    wf_logf("mtkwifi: W4 scan complete aps=%u target_seen=%u target_valid=%u target_rejected_security=%u",
            w3->ap_count, c->w4.candidate_seen, c->w4.candidate_valid,
            c->w4.candidate_rejected_security);

    if (c->w4.candidate_valid == 0u) {
        wf_w4_fail_result(c, MTK_WIFI_W4_STAGE_TARGET,
                          c->w4.candidate_seen != 0u ? 2u : 1u);
        wf_logf("mtkwifi: W4 target not found or security mismatch seen=%u rejected_security=%u",
                c->w4.candidate_seen,
                c->w4.candidate_rejected_security);
        goto cleanup;
    }
    {
        WF4_BSS *ap = &c->w4.candidate;
        uint32_t at, rsn_len = 0u, rsn_found = 0u;
        uint32_t bssid_lo, bssid_hi;
        uint32_t auth_upper = req->psk_len != 0u ? 8u : 0u;
        uint8_t *rsn_ptr = NULL;

        bssid_lo = (uint32_t)ap->bssid[0] | ((uint32_t)ap->bssid[1] << 8) |
                   ((uint32_t)ap->bssid[2] << 16) |
                   ((uint32_t)ap->bssid[3] << 24);
        bssid_hi = (uint32_t)ap->bssid[4] | ((uint32_t)ap->bssid[5] << 8);
        w4->target_found = 1u;
        w4->target_ssid_len = ap->ssid_len;
        wf_copy(w4->target_ssid, ap->ssid, ap->ssid_len);
        wf_copy(w4->target_bssid, ap->bssid, 6u);
        w4->target_bssid_lo = bssid_lo;
        w4->target_bssid_hi = bssid_hi;
        w4->target_channel = ap->channel;
        w4->target_rssi = ap->rssi;
        w4->target_band = (uint32_t)wf4_channel_band(ap->channel);
        w4->target_flags = ((ap->capability & 0x0010u) != 0u) ? 1u : 0u;
        w4->target_ie_bytes = ap->ie_len;
        w4->auth_upper = auth_upper;
        w4->pmk_source = req->psk_len == 0u ? 0u :
                         (req->psk_len == 64u ? 2u : 1u);
        wf_w4_format_ssid(ap->ssid, ap->ssid_len, ssid_text,
                          sizeof(ssid_text));
        wf_logf("mtkwifi: W4 target bssid=%02x:%02x:%02x:%02x:%02x:%02x ch=%u band=%u rssi=%d cap=%04x ie=%u ssid=%s auth_upper=%u",
                (uint32_t)ap->bssid[0], (uint32_t)ap->bssid[1],
                (uint32_t)ap->bssid[2], (uint32_t)ap->bssid[3],
                (uint32_t)ap->bssid[4], (uint32_t)ap->bssid[5],
                ap->channel, w4->target_band, ap->rssi,
                (uint32_t)ap->capability, ap->ie_len, ssid_text,
                auth_upper);

        if (((ap->capability & 0x0010u) != 0u) != (auth_upper != 0u)) {
            wf_w4_fail_result(c, MTK_WIFI_W4_STAGE_TARGET, 5u);
            goto cleanup;
        }
        wf_zero(&join, sizeof(join));
        join.ssid_len = ap->ssid_len;
        wf_copy(join.ssid, ap->ssid, ap->ssid_len);
        wf_copy(join.bssid, ap->bssid, 6u);
        join.auth_upper = auth_upper;
        if (auth_upper != 0u) {
            if (wf4_derive_pmk(req->psk, req->psk_len, req->ssid,
                               req->ssid_len, join.pmk) != 0) {
                wf_w4_fail_result(c, MTK_WIFI_W4_STAGE_TARGET, 0x10u);
                wf_logf("mtkwifi: W4 invalid WPA2 passphrase/hex PMK length=%u",
                        req->psk_len);
                goto cleanup;
            }
            join.pmk_len = 32u;
            for (at = 0u; at + 2u <= ap->ie_len;) {
                uint32_t len = ap->ies[at + 1u];
                if (len > ap->ie_len - at - 2u) break;
                if (ap->ies[at] == 48u) {
                    if (rsn_found != 0u) {
                        rsn_found++;
                    } else {
                        rsn_found = 1u;
                        rsn_len = len + 2u;
                        rsn_ptr = ap->ies + at;
                    }
                }
                at += len + 2u;
            }
            if (rsn_found != 1u || rsn_len > WF4_RSN_MAX || rsn_ptr == NULL ||
                wf4_rsn_check(rsn_ptr, rsn_len, 1) != 0) {
                wf_w4_fail_result(c, MTK_WIFI_W4_STAGE_TARGET, 3u);
                wf_logf("mtkwifi: W4 target RSN IE invalid count=%u len=%u",
                        rsn_found, rsn_len);
                wf_w4_secure_zero(&join, (uint32_t)sizeof(join));
                goto cleanup;
            }
            wf_copy(join.rsn, rsn_ptr, rsn_len);
            join.rsn_len = rsn_len;
            w4->target_flags |= 2u;
            if (ap->ie_len != 0u) w4->target_flags |= 4u;
        }
        station_ok = wf_w4_station_run(c, req, &join, w4->pmk_source,
                                       persistent);
        wf_w4_secure_zero(&join, (uint32_t)sizeof(join));
    }
    if (persistent && station_ok && w4->error_stage == 0u) {
        keep_running = 1;
        goto finish;
    }
    goto cleanup;

boot_fail:
    boot_fail_stage = c->w2.fail_stage ? c->w2.fail_stage :
                      (c->fail_stage ? c->fail_stage : 1u);
    boot_fail_detail = c->w2.fail_stage ? c->w2.fail_detail :
                       c->fail_detail;
    wf_logf("mtkwifi: W4 W2 boot failed stage=%u detail=%08x",
            boot_fail_stage, boot_fail_detail);
    wf_w3_fail(c, MTK_WIFI_W3_STAGE_W2_BOOT, boot_fail_stage);
    wf_w4_fail_result(c, MTK_WIFI_W4_STAGE_W2_BOOT,
                      ((uint32_t)boot_fail_stage << 16) |
                      (boot_fail_detail & 0xFFFFu));
    goto cleanup;

cleanup:
    if (common_touched) {
        (void)wf_w2_cleanup(c);
    } else {
        w2->cleanup_ok = 1u;
        w2->dma_cleanup_ok = 1u;
        w2->ap2wf_restore_ok = 1u;
        w2->rom_config_restored_ok = 1u;
        w2->wfsys_power_restored = 1u;
        w2->wfsys_reset_restored = 1u;
        r->cleanup_ok = 1u;
        r->power_restore_ok = 1u;
        r->protection_restored_ok = 1u;
        r->ldo_restore_ok = 1u;
    }
    (void)common_powered;

finish:
    if (!keep_running) {
        if (!common_touched) {
            w2->cleanup_ok = 1u;
            w2->dma_cleanup_ok = 1u;
            w2->ap2wf_restore_ok = 1u;
            w2->rom_config_restored_ok = 1u;
            w2->wfsys_power_restored = 1u;
            w2->wfsys_reset_restored = 1u;
            r->cleanup_ok = 1u;
            r->power_restore_ok = 1u;
            r->protection_restored_ok = 1u;
            r->ldo_restore_ok = 1u;
        }
        wf_pmif_sync(c);
        pinmux_restore_ok = wf_w3_pinmux_restore(c);
    }
    r->error_stage = c->fail_stage;
    r->error_detail = c->fail_detail;
    if (c->w2.fail_stage != 0u) {
        w2->error_stage = c->w2.fail_stage;
        w2->error_detail = c->w2.fail_detail;
    }
    w2->failed_register = c->w2.failed_register;
    r->success = (boot_ok && w2->cleanup_ok != 0u &&
                  c->w2.fail_stage == 0u) ? 1U : 0U;
    w2->success = r->success;
    if (c->w3.fail_stage == 0u && c->w2.fail_stage != 0u &&
        w4->error_stage == MTK_WIFI_W4_STAGE_W2_BOOT) {
        wf_w3_fail(c, MTK_WIFI_W3_STAGE_W2_BOOT, c->w2.fail_stage);
    }
    if (c->w3.fail_stage != 0u) {
        w3->error_stage = c->w3.fail_stage;
        w3->error_detail = c->w3.fail_detail;
    }
    w3->failed_register = c->w2.failed_register;
    w3->cleanup_ok = (w2->cleanup_ok != 0u && pinmux_restore_ok) ? 1U : 0U;
    w3->success = (boot_ok && scan_ok && c->w3.fail_stage == 0u &&
                   w3->scan_rounds_done >= w3->scan_rounds_requested &&
                   w3->ap_count > 0u && w3->cleanup_ok != 0u) ? 1U : 0U;

    if (keep_running) {
        w4->station_cleanup_ok = 0u;
        w4->cleanup_ok = 0u;
        w4->failed_register = c->w2.failed_register;
        w4->success = (w4->error_stage == 0u && station_ok != 0 &&
                       w4->station_phase == WF4_PHASE_RUN) ? 1U : 0U;
    } else {
        w4->station_cleanup_ok = c->w4.station_cleanup_ok;
        w4->cleanup_ok = (w2->cleanup_ok != 0u && pinmux_restore_ok &&
                          c->w4.station_cleanup_ok != 0u) ? 1U : 0U;
        if (w4->error_stage == 0u && w4->cleanup_ok == 0u) {
            wf_w4_fail_result(c, MTK_WIFI_W4_STAGE_CLEANUP,
                              (pinmux_restore_ok ? 1u : 0u) |
                              (w2->cleanup_ok != 0u ? 2u : 0u) |
                              (c->w4.station_cleanup_ok != 0u ? 4u : 0u));
        }
        if (w4->error_stage == 0u &&
            !(station_ok != 0 && (persistent || c->w4.probe_ok != 0u))) {
            wf_w4_fail_result(c, MTK_WIFI_W4_STAGE_STATION, 0x8000u);
        }
        w4->failed_register = c->w2.failed_register;
        w4->success = (w4->error_stage == 0u && w4->cleanup_ok != 0u &&
                       station_ok != 0 && (persistent || c->w4.probe_ok != 0u) &&
                       w4->station_phase == WF4_PHASE_RUN) ? 1U : 0U;
    }

    if (w4->error_stage != 0u) {
        wf_logf("mtkwifi: W4 FAIL stage=%u (%s) detail=%08x cleanup=%u w2_stage=%u w2_detail=%08x",
                w4->error_stage, wf_w4_stage_name(w4->error_stage),
                w4->error_detail, w4->cleanup_ok,
                w2->error_stage, w2->error_detail);
    }
    wf_logf("mtkwifi: W4 done success=%u stage=%u detail=%08x scan=%u/%u aps=%u target=%u station=%u probe=%u cleanup=%u w2_cleanup=%u keep_running=%u",
            w4->success, w4->error_stage, w4->error_detail,
            w3->scan_rounds_done, w3->scan_rounds_requested,
            w3->ap_count, w4->target_found, w4->station_phase,
            w4->data_probe_ok, w4->cleanup_ok, w2->cleanup_ok,
            (uint32_t)keep_running);
    wf_logf("mtkwifi: W4 summary auth=%u handshake=%u keys=%u m1=%u m2=%u m3=%u m4=%u mic_fail=%u gtk=%u pair_cmd=%u group_cmd=%u port_cmd=%u key_fail=%u tx_total=%u tx_data=%u rx=%u rej=%u tx0_sent=%u tx0_done=%u dhcp=%u probe_tx=%u rx_after=%u",
            w4->auth_upper, w4->handshake, w4->keys_installed,
            w4->m1_seen, w4->m2_tx, w4->m3_seen, w4->m4_tx,
            w4->m3_mic_fail, w4->gtk_found, w4->pairwise_key_cmds,
            w4->group_key_cmds, w4->port_open_cmds,
            w4->key_cmd_failures, w4->tx_total, w4->tx_data,
            w4->rx_data, w4->rx_rejected, w4->tx0_sent,
            w4->tx0_complete, w4->dhcp_offer_seen, w4->data_probe_tx,
            c->w4.rx_after_probe);
    wf_logf("mtkwifi: W4 diag boot=%u scan=%u clk_52m=%u domain_mode=%u wfdma_glo=%08x failed_reg=%08x station_err=%d fail_phase=%u fail_cmd=%u first_rx_et=%04x first_rx_len=%u",
            boot_ok, scan_ok, c->is_52m, w3->use_v2_domain,
            w2->wfdma_glo, w4->failed_register, w4->station_error,
            w4->failed_phase, w4->failed_command,
            w4->first_rx_ethertype, w4->first_rx_len);

    if (!keep_running) {
        wf_w2_free_buffers(c);
        wf_unmap_all(c);
    }
    dev->HasResultW4 = 1;
    return STATUS_SUCCESS;
}

static NTSTATUS wf_run_w4(PMTK_WIFI_DEVICE dev,
                          const MTK_WIFI_W4_REQUEST *req)
{
    return wf_run_w4_core(dev, req, 0);
}

/* ------------------------------------------------------------------------- */
/* W5: persistent WPA2 station runtime + NDIS forwarding                      */
/* ------------------------------------------------------------------------- */
static void wf_w5_cleanup_hw(PMTK_WIFI_DEVICE dev);

static void wf_w5_set_link(PMTK_WIFI_DEVICE dev, uint32_t up)
{
    LONG old = dev->W5.LinkUp;
    LONG want = up ? 1 : 0;
    if (old == want) return;
    if (__sync_val_compare_and_swap(&dev->W5.LinkUp, old, want) != old) {
        return;
    }
    wf_logf("mtkwifi: W5 link %s", up ? "UP" : "DOWN");
    if (g_NdisLinkCb != NULL) {
        g_NdisLinkCb(g_NdisHookCtx, up ? 1 : 0);
    }
}

static void wf_w5_deliver_rx(WIFI_RUN_CTX *c, const uint8_t *frame,
                             uint32_t bytes)
{
    PMTK_WIFI_DEVICE dev = c->dev;
    KIRQL irql;
    MTK_WIFI_NDIS_RX_CB rx_cb;
    void *rx_ctx;

    if (dev == NULL || frame == NULL || bytes < 14u ||
        dev->W5.Active == 0) {
        return;
    }
    irql = KeAcquireSpinLockRaiseToDpc(&dev->W5.TxLock);
    if (bytes > 1514u) {
        dev->W5.RxShort++;
    } else {
        dev->W5.RxFrames++;
        dev->W5.RxBytes += bytes;
        dev->W5.RxLastLen = bytes;
        dev->W5.RxLastEthertype =
            ((uint32_t)frame[12] << 8) | (uint32_t)frame[13];
    }
    rx_cb = g_NdisRxCb;
    rx_ctx = g_NdisHookCtx;
    KeReleaseSpinLock(&dev->W5.TxLock, irql);
    if (rx_cb != NULL && bytes <= 1514u) {
        rx_cb(rx_ctx, frame, bytes);
    }
}

static void wf_w5_drain_tx(PMTK_WIFI_DEVICE dev)
{
    WIFI_RUN_CTX *c = &dev->Run;
    if (dev->W5.TxSlots == NULL) return;
    while (dev->W5.Stop == 0 &&
           c->w4.sta.status.phase == WF4_PHASE_RUN) {
        KIRQL irql;
        uint32_t idx;
        uint32_t len;
        WIFI_W5_TX_SLOT *slot;
        int e;

        irql = KeAcquireSpinLockRaiseToDpc(&dev->W5.TxLock);
        if (dev->W5.TxCount == 0u) {
            KeReleaseSpinLock(&dev->W5.TxLock, irql);
            break;
        }
        idx = dev->W5.TxTail;
        slot = &dev->W5.TxSlots[idx];
        len = slot->len;
        KeReleaseSpinLock(&dev->W5.TxLock, irql);

        e = wf4_station_output(&c->w4.sta, slot->data, len);
        if (e == -16) {
            break; /* TX0 ring busy: retry on the next worker tick */
        }

        irql = KeAcquireSpinLockRaiseToDpc(&dev->W5.TxLock);
        dev->W5.TxTail = (dev->W5.TxTail + 1u) % WF_W5_TX_SLOTS;
        if (dev->W5.TxCount != 0u) dev->W5.TxCount--;
        if (e == 0) {
            dev->W5.TxFrames++;
            dev->W5.TxBytes += len;
        } else {
            dev->W5.TxErrors++;
        }
        KeReleaseSpinLock(&dev->W5.TxLock, irql);
        if (e != 0 && dev->W5.Tx0FaultLogged < 8u) {
            dev->W5.Tx0FaultLogged++;
            wf_logf("mtkwifi: W5 TX frame drop len=%u rc=%d", len, e);
        }
    }
}

static void wf_w5_worker(PVOID context)
{
    PMTK_WIFI_DEVICE dev = (PMTK_WIFI_DEVICE)context;
    WIFI_RUN_CTX *c = &dev->Run;
    LARGE_INTEGER timeout;
    uint32_t poll_errs = 0u;

    dev->W5.WorkerRunning = 1;
    while (dev->W5.Stop == 0) {
        timeout.QuadPart = -10000LL; /* 1 ms bounded wait */
        (void)KeWaitForSingleObject(&dev->W5.WakeEvent, Executive,
                                    KernelMode, FALSE, &timeout);
        (void)KeResetEvent(&dev->W5.WakeEvent);
        if (dev->W5.Stop != 0) break;

        if (c->w4.sta.status.phase == WF4_PHASE_RUN) {
            int activity = 0;
            KIRQL irql;
            if (!wf_w4_station_pump(c)) {
                if (poll_errs < 8u) {
                    poll_errs++;
                    wf_logf("mtkwifi: W5 station pump failed phase=%u",
                            c->w4.sta.status.phase);
                }
            }
            if (wf_w4_poll_rx(c, 32u, &activity) < 0) {
                irql = KeAcquireSpinLockRaiseToDpc(&dev->W5.TxLock);
                dev->W5.WorkerErrors++;
                KeReleaseSpinLock(&dev->W5.TxLock, irql);
                if (poll_errs < 8u) {
                    poll_errs++;
                    wf_logf("mtkwifi: W5 RX poll error phase=%u",
                            c->w4.sta.status.phase);
                }
            }
            wf_w5_drain_tx(dev);
            wf4_station_tick(&c->w4.sta, c->w4.now_us);
            c->w4.now_us += 1000ULL;
            irql = KeAcquireSpinLockRaiseToDpc(&dev->W5.TxLock);
            dev->W5.WorkerTicks++;
            KeReleaseSpinLock(&dev->W5.TxLock, irql);
            if (c->w4.sta.status.phase != WF4_PHASE_RUN) {
                wf_w5_set_link(dev, 0);
                if (dev->W5.LinkDownLogged == 0u) {
                    dev->W5.LinkDownLogged = 1u;
                    wf_logf("mtkwifi: W5 station left RUN phase=%u result=%u error=%d",
                            c->w4.sta.status.phase,
                            c->w4.sta.status.result,
                            c->w4.sta.status.error);
                }
            }
        } else {
            wf_w5_set_link(dev, 0);
        }
    }
    dev->W5.WorkerRunning = 0;
    KeSetEvent(&dev->W5.ExitEvent, 0, FALSE);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static int wf_w5_start_runtime(PMTK_WIFI_DEVICE dev)
{
    PVOID thread_handle = NULL;
    NTSTATUS st;
    KIRQL irql;

    if (dev->W5.TxSlots == NULL) {
        dev->W5.TxSlots = (WIFI_W5_TX_SLOT *)ExAllocatePoolWithTag(
            NonPagedPoolNx,
            (SIZE_T)(sizeof(WIFI_W5_TX_SLOT) * WF_W5_TX_SLOTS),
            WF_W5_POOL_TAG);
        if (dev->W5.TxSlots == NULL) {
            wf_logf("mtkwifi: W5 tx ring allocation failed");
            return 0;
        }
    }
    wf_zero(dev->W5.TxSlots,
            (SIZE_T)(sizeof(WIFI_W5_TX_SLOT) * WF_W5_TX_SLOTS));
    irql = KeAcquireSpinLockRaiseToDpc(&dev->W5.TxLock);
    dev->W5.TxHead = 0u;
    dev->W5.TxTail = 0u;
    dev->W5.TxCount = 0u;
    dev->W5.WorkerTicks = 0u;
    dev->W5.WorkerErrors = 0u;
    dev->W5.TxQueued = 0u;
    dev->W5.TxFrames = 0u;
    dev->W5.TxBytes = 0u;
    dev->W5.TxDropped = 0u;
    dev->W5.TxErrors = 0u;
    dev->W5.RxFrames = 0u;
    dev->W5.RxBytes = 0u;
    dev->W5.RxShort = 0u;
    dev->W5.RxLastLen = 0u;
    dev->W5.RxLastEthertype = 0u;
    dev->W5.LinkDownLogged = 0u;
    dev->W5.Tx0FaultLogged = 0u;
    dev->W5.Stop = 0;
    dev->W5.LinkUp = 0;
    KeReleaseSpinLock(&dev->W5.TxLock, irql);
    KeResetEvent(&dev->W5.WakeEvent);
    KeResetEvent(&dev->W5.ExitEvent);
    dev->W5.Active = 1;
    st = PsCreateSystemThread(&thread_handle, 0x001F03FFu, NULL, NULL, NULL,
                              wf_w5_worker, dev);
    if (!NT_SUCCESS(st)) {
        dev->W5.Active = 0;
        wf_logf("mtkwifi: W5 worker create failed status=%08x",
                (uint32_t)st);
        if (dev->W5.TxSlots != NULL) {
            ExFreePoolWithTag(dev->W5.TxSlots, WF_W5_POOL_TAG);
            dev->W5.TxSlots = NULL;
        }
        return 0;
    }
    dev->W5.WorkerCreated = 1u;
    (void)ZwClose(thread_handle);
    wf_logf("mtkwifi: W5 worker started slots=%u", WF_W5_TX_SLOTS);
    wf_w5_set_link(dev, 1);
    return 1;
}

static void wf_w5_cleanup_hw(PMTK_WIFI_DEVICE dev)
{
    WIFI_RUN_CTX *c = &dev->Run;
    int pinmux_ok;

    if (dev->W5.WorkerCreated != 0u) {
        LARGE_INTEGER timeout;
        NTSTATUS ws;
        dev->W5.Stop = 1;
        KeSetEvent(&dev->W5.WakeEvent, 0, FALSE);
        timeout.QuadPart = -50000000LL; /* bounded 5 s */
        ws = KeWaitForSingleObject(&dev->W5.ExitEvent, Executive,
                                   KernelMode, FALSE, &timeout);
        if (!NT_SUCCESS(ws)) {
            wf_logf("mtkwifi: W5 worker exit timeout status=%08x",
                    (uint32_t)ws);
        }
        dev->W5.WorkerCreated = 0u;
    }
    dev->W5.Stop = 1;
    wf_w5_set_link(dev, 0);
    dev->W5.Active = 0;

    if (c->w4.sta.io.command != NULL) {
        wf_w4_station_shutdown(c);
        wf_w4_fill_station_result(c);
    }
    (void)wf_w2_cleanup(c);
    pinmux_ok = wf_w3_pinmux_restore(c);
    {
        MTK_WIFI_W4_RESULT *w4 = &dev->LastResultW4;
        MTK_WIFI_W2_RESULT *w2 = &w4->w3.w2;
        MTK_WIFI_W1_RESULT *r = &w2->w1;
        w4->station_cleanup_ok = c->w4.station_cleanup_ok;
        w4->cleanup_ok = (w2->cleanup_ok != 0u && pinmux_ok &&
                          c->w4.station_cleanup_ok != 0u) ? 1U : 0U;
        r->cleanup_ok = (r->cleanup_ok != 0u && w2->cleanup_ok != 0u) ? 1U : 0U;
    }
    wf_w2_free_buffers(c);
    wf_unmap_all(c);
    wf_zero(&dev->Run, sizeof(dev->Run));
    {
        WIFI_W5_TX_SLOT *slots;
        KIRQL irql = KeAcquireSpinLockRaiseToDpc(&dev->W5.TxLock);
        slots = dev->W5.TxSlots;
        dev->W5.TxSlots = NULL;
        dev->W5.TxHead = 0u;
        dev->W5.TxTail = 0u;
        dev->W5.TxCount = 0u;
        KeReleaseSpinLock(&dev->W5.TxLock, irql);
        if (slots != NULL) {
            ExFreePoolWithTag(slots, WF_W5_POOL_TAG);
        }
    }
    wf_logf("mtkwifi: W5 cleanup done station_cleanup=%u cleanup=%u pinmux=%d",
            dev->LastResultW4.station_cleanup_ok,
            dev->LastResultW4.cleanup_ok, pinmux_ok);
}

static void wf_w5_update_result(PMTK_WIFI_DEVICE dev,
                                MTK_WIFI_W5_RESULT *out,
                                int live)
{
    KIRQL irql;

    wf_zero(out, sizeof(*out));
    out->version = MTK_WIFI_W5_UAPI_VERSION;
    out->size = (uint32_t)sizeof(*out);
    if (live && dev->W5.Active != 0) {
        wf_w4_fill_station_result(&dev->Run);
    }
    wf_copy(&out->w4, &dev->LastResultW4, sizeof(out->w4));
    out->error_stage = out->w4.error_stage;
    out->error_detail = out->w4.error_detail;
    out->active = dev->W5.Active != 0 ? 1u : 0u;
    out->link_up = dev->W5.LinkUp != 0 ? 1u : 0u;
    out->ndis_hook_ready = (g_NdisRxCb != NULL && g_NdisLinkCb != NULL) ? 1u : 0u;
    irql = KeAcquireSpinLockRaiseToDpc(&dev->W5.TxLock);
    out->worker_ticks = dev->W5.WorkerTicks;
    out->worker_errors = dev->W5.WorkerErrors;
    out->tx_queued = dev->W5.TxQueued;
    out->tx_frames = dev->W5.TxFrames;
    out->tx_bytes = dev->W5.TxBytes;
    out->tx_dropped = dev->W5.TxDropped;
    out->tx_errors = dev->W5.TxErrors;
    out->rx_frames = dev->W5.RxFrames;
    out->rx_bytes = dev->W5.RxBytes;
    out->rx_short = dev->W5.RxShort;
    out->rx_last_len = dev->W5.RxLastLen;
    out->rx_last_ethertype = dev->W5.RxLastEthertype;
    KeReleaseSpinLock(&dev->W5.TxLock, irql);
    out->w4.station_phase = out->w4.station_phase;
    out->success = (out->active != 0u && out->link_up != 0u &&
                    out->error_stage == 0u &&
                    out->w4.station_phase == WF4_PHASE_RUN) ? 1u : 0u;
}

static NTSTATUS wf_w5_connect_core(PMTK_WIFI_DEVICE dev,
                                   const MTK_WIFI_W4_REQUEST *req)
{
    NTSTATUS status;
    int started = 0;

    if (dev->W5.Active != 0 || dev->W5.WorkerCreated != 0u) {
        return STATUS_DEVICE_DATA_ERROR;
    }
    wf_zero(&dev->LastResultW5, sizeof(dev->LastResultW5));
    dev->LastResultW5.version = MTK_WIFI_W5_UAPI_VERSION;
    dev->LastResultW5.size = (uint32_t)sizeof(dev->LastResultW5);
    status = wf_run_w4_core(dev, req, 1);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    wf_copy(&dev->LastResultW5.w4, &dev->LastResultW4,
            sizeof(dev->LastResultW5.w4));
    if (dev->LastResultW4.success != 0u &&
        dev->LastResultW4.error_stage == 0u &&
        dev->LastResultW4.station_phase == WF4_PHASE_RUN &&
        dev->LastResultW4.station_result == 1u) {
        started = wf_w5_start_runtime(dev);
    }
    if (!started) {
        if (dev->LastResultW4.success != 0u &&
            dev->LastResultW4.station_phase == WF4_PHASE_RUN) {
            wf_logf("mtkwifi: W5 runtime start failed; cleaning up");
            wf_w5_cleanup_hw(dev);
            wf_copy(&dev->LastResultW5.w4, &dev->LastResultW4,
                    sizeof(dev->LastResultW5.w4));
            dev->LastResultW5.w4.error_stage =
                MTK_WIFI_W4_STAGE_CLEANUP;
            dev->LastResultW5.w4.error_detail = 0xE001u;
            dev->LastResultW5.w4.success = 0u;
        }
        dev->LastResultW5.active = 0u;
        dev->LastResultW5.link_up = 0u;
        dev->LastResultW5.success = 0u;
    } else {
        dev->LastResultW5.active = 1u;
        dev->LastResultW5.link_up = 1u;
        dev->LastResultW5.success = 1u;
    }
    dev->LastResultW5.error_stage = dev->LastResultW5.w4.error_stage;
    dev->LastResultW5.error_detail = dev->LastResultW5.w4.error_detail;
    dev->LastResultW5.active = dev->W5.Active != 0 ? 1u : 0u;
    dev->LastResultW5.link_up = dev->W5.LinkUp != 0 ? 1u : 0u;
    dev->LastResultW5.ndis_hook_ready = (g_NdisRxCb != NULL) ? 1u : 0u;
    dev->HasResultW5 = 1;
    wf_logf("mtkwifi: W5 connect done success=%u stage=%u detail=%08x active=%u link_up=%u hook=%u",
            dev->LastResultW5.success, dev->LastResultW5.error_stage,
            dev->LastResultW5.error_detail, dev->LastResultW5.active,
            dev->LastResultW5.link_up, dev->LastResultW5.ndis_hook_ready);
    return STATUS_SUCCESS;
}

static NTSTATUS wf_w5_disconnect_core(PMTK_WIFI_DEVICE dev)
{
    if (dev->W5.Active == 0 && dev->W5.WorkerCreated == 0u) {
        if (dev->HasResultW5 != 0u) {
            dev->LastResultW5.active = 0u;
            dev->LastResultW5.link_up = 0u;
            dev->LastResultW5.success = 0u;
        }
        return STATUS_SUCCESS;
    }
    wf_logf("mtkwifi: W5 disconnect start");
    wf_w5_cleanup_hw(dev);
    wf_copy(&dev->LastResultW5.w4, &dev->LastResultW4,
            sizeof(dev->LastResultW5.w4));
    dev->LastResultW5.error_stage = dev->LastResultW5.w4.error_stage;
    dev->LastResultW5.error_detail = dev->LastResultW5.w4.error_detail;
    dev->LastResultW5.active = 0u;
    dev->LastResultW5.link_up = 0u;
    dev->LastResultW5.success = 0u;
    dev->LastResultW5.ndis_hook_ready =
        (g_NdisRxCb != NULL && g_NdisLinkCb != NULL) ? 1u : 0u;
    dev->HasResultW5 = 1;
    wf_logf("mtkwifi: W5 disconnect done cleanup=%u station_cleanup=%u",
            dev->LastResultW5.w4.cleanup_ok,
            dev->LastResultW5.w4.station_cleanup_ok);
    return STATUS_SUCCESS;
}

static void wf_w5_snapshot(PMTK_WIFI_DEVICE dev, MTK_WIFI_W5_RESULT *out)
{
    if (dev->HasResultW5 == 0u) {
        wf_zero(out, sizeof(*out));
        out->version = MTK_WIFI_W5_UAPI_VERSION;
        out->size = (uint32_t)sizeof(*out);
        out->ndis_hook_ready =
            (g_NdisRxCb != NULL && g_NdisLinkCb != NULL) ? 1u : 0u;
        return;
    }
    wf_w5_update_result(dev, out, dev->W5.Active != 0);
}

static int wf_wait_busy_idle(PMTK_WIFI_DEVICE dev);

static int wf_w5b_boot_core(PMTK_WIFI_DEVICE dev)
{
    WIFI_RUN_CTX *c = &dev->Run;
    MTK_WIFI_W3_RESULT *w3 = &dev->LastResultW3;
    MTK_WIFI_W2_RESULT *w2 = &w3->w2;
    MTK_WIFI_W1_RESULT *r = &w2->w1;
    int boot_ok = 0;
    int common_touched = 0;
    uint32_t i;
    uint32_t ready_val = 0;
    uint32_t polls = 0;
    uint32_t pkt_total = 0;
    uint32_t boot_fail_stage = 0;
    uint32_t boot_fail_detail = 0;

    if (dev == NULL) return 0;
    if (dev->W5B.Active != 0 && dev->W5B.BootOk != 0) return 1;
    if (dev->W5.Active != 0 || dev->W5.WorkerCreated != 0u) {
        wf_logf("mtkwifi: W5B boot refused: W5A runtime active");
        return 0;
    }
    wf_zero(w3, sizeof(*w3));
    w3->version = MTK_WIFI_W3_UAPI_VERSION;
    w3->size = (uint32_t)sizeof(*w3);
    wf_zero(w2, sizeof(*w2));
    w2->version = MTK_WIFI_W2_UAPI_VERSION;
    w2->size = (uint32_t)sizeof(*w2);
    wf_zero(r, sizeof(*r));
    r->version = MTK_WIFI_UAPI_VERSION;
    r->size = (uint32_t)sizeof(*r);
    for (i = 0; i < MTK_WIFI_LDO_FIELD_COUNT; ++i) {
        r->ldo_final[i] = 0xFFFFFFFFU;
    }

    wf_zero(c, sizeof(*c));
    c->dev = dev;
    c->res = r;
    c->w2res = w2;
    c->w3res = w3;
    c->w4res = &dev->LastResultW4;
    wf_zero(&dev->LastResultW4, sizeof(dev->LastResultW4));
    c->w3.fem_profile = dev->W3FemProfile;
    if (c->w3.fem_profile > MTK_WIFI_W3_FEM_MAX_PROFILE) {
        c->w3.fem_profile = MTK_WIFI_W3_FEM_DEFAULT;
    }
    for (i = 0; i < MTK_WIFI_LDO_FIELD_COUNT; ++i) {
        c->supplies[i] = g_supply_template[i];
    }
    dev->W5B.BootOk = 0;
    dev->W5B.ScanAbort = 0;
    dev->W5B.LastScanAborted = 0;
    dev->W5B.LastScanOk = 0;
    dev->W5B.LastScanStage = 0;
    dev->W5B.LastScanDetail = 0;
    dev->W5B.NextScanSeq = 0x70u;
    dev->W5B.BssCount = 0;
    dev->W5B.StationActive = 0;
    dev->W5B.LinkPhase = 0;
    dev->W5B.Authorized = 0;
    dev->W5B.DisconnectPending = 0;
    dev->W5B.ServiceErrors = 0;

    wf_logf("mtkwifi: W5B boot start firmware_dir=C:\\Windows\\System32\\drivers\\mtkwifi fem_profile=%u",
            c->w3.fem_profile);

    if (!wf_w2_preload(c, dev)) {
        boot_fail_stage = MTK_WIFI_W2_STAGE_PRELOAD;
        boot_fail_detail = c->w2.fail_detail;
        goto fail;
    }
    if (!wf_map_all(c)) {
        boot_fail_stage = MTK_WIFI_W2_STAGE_MMAP;
        boot_fail_detail = 1;
        goto fail;
    }
    if (!wf_pmif_probe(c)) {
        boot_fail_stage = MTK_WIFI_W2_STAGE_W1_BRINGUP;
        boot_fail_detail = 0x100;
        goto fail;
    }
    if (!wf_power_on(c)) {
        common_touched = 1;
        boot_fail_stage = MTK_WIFI_W2_STAGE_W1_BRINGUP;
        boot_fail_detail = 0x200;
        goto fail;
    }
    common_touched = 1;
    if (!wf_identify(c)) {
        boot_fail_stage = MTK_WIFI_W2_STAGE_W1_BRINGUP;
        boot_fail_detail = 0x300;
        goto fail;
    }
    if (!wf_d_die_cfg(c)) {
        boot_fail_stage = MTK_WIFI_W2_STAGE_W1_BRINGUP;
        boot_fail_detail = 0x400;
        goto fail;
    }
    if (!wf_conn_pos3(c)) {
        boot_fail_stage = MTK_WIFI_W2_STAGE_W1_BRINGUP;
        boot_fail_detail = 0x500;
        goto fail;
    }
    if (!wf_wt_slp_adie_cfg(c)) {
        boot_fail_stage = MTK_WIFI_W2_STAGE_W1_BRINGUP;
        boot_fail_detail = 0x600;
        goto fail;
    }
    if (!wf_adie_prep(c)) {
        boot_fail_stage = MTK_WIFI_W2_STAGE_W1_BRINGUP;
        boot_fail_detail = 0x700;
        goto fail;
    }

    if (!wf_w2_map(c)) goto boot_fail;
    if (!wf_w2_wfsys_power_on(c)) goto boot_fail;
    if (!wf_w2_emi_stage(c)) goto boot_fail;
    if (!wf_w2_rom_release(c)) goto boot_fail;
    if (!wf_w2_acquire_owner(c)) goto boot_fail;
    if (!wf_w2_wfdma_init(c)) goto boot_fail;
    if (!wf_w3_pinmux_apply(c)) goto boot_fail;
    wf_w3_log_hw_state(c, "w5b_pre_phy");
    if (!wf_w3_phy_prepare(c)) goto boot_fail;
    wf_w3_log_hw_state(c, "w5b_post_phy");
    if (!wf_w2_dyn_copy(c)) goto boot_fail;

    pkt_total = wf_w2_build_cmd(c->w2.scratch, 8u, 0x41u, 3u, 0u, 0x8000u);
    if (pkt_total == 0u ||
        !wf_w2_tx15_send(c, c->w2.scratch, pkt_total, NULL)) {
        boot_fail_stage = MTK_WIFI_W2_STAGE_FW_START;
        boot_fail_detail = 1;
        goto boot_fail;
    }
    w2->fw_start_tx_ok = 1;
    wf_logf("mtkwifi: W5B FW_START sent cid=41 seq=3");

    for (polls = 0; polls < 3000u; ++polls) {
        if (!wf_w2_rd(c, 0x180600F0U, &ready_val)) {
            boot_fail_stage = MTK_WIFI_W2_STAGE_N9_READY;
            boot_fail_detail = 1;
            goto boot_fail;
        }
        if ((ready_val & WF_W2_READY_BITS) == WF_W2_READY_BITS) {
            w2->n9_ready = 1;
            w2->n9_ready_value = ready_val;
            w2->n9_polls = polls;
            break;
        }
        wf_delay_us(1000u);
    }
    if (!w2->n9_ready) {
        w2->n9_ready_value = ready_val;
        w2->n9_polls = polls;
        boot_fail_stage = MTK_WIFI_W2_STAGE_N9_READY;
        boot_fail_detail = ready_val;
        goto boot_fail;
    }
    w2->ready_reg = ready_val;
    wf_logf("mtkwifi: W5B N9 ready value=%08x polls=%u",
            ready_val, polls);

    for (i = 0; i < 200u; ++i) {
        uint32_t len = 0;
        uint8_t *frame = c->w2.scratch + 4096u;
        int rr = wf_w2_rx_poll(c, 2u, frame, 4096u, &len);
        if (rr < 0) {
            boot_fail_stage = MTK_WIFI_W2_STAGE_N9_READY;
            boot_fail_detail = 2;
            goto boot_fail;
        }
        if (rr > 0) {
            wf_w2_record_event(c, frame, len);
            if (len >= 24u + 12u && frame[28] == 1u && frame[29] == 3u) {
                w2->fw_start_result_seen = 1;
                w2->fw_start_status = frame[32];
                w2->fw_start_cid = frame[33];
                w2->fw_start_seq = frame[29];
                break;
            }
            continue;
        }
        wf_delay_us(1000u);
    }

    if (!wf_w2_get_capability(c)) goto boot_fail;
    boot_ok = 1;
    w2->success = 1;
    if (!wf_w3_control_init(c)) {
        boot_fail_stage = MTK_WIFI_W3_STAGE_CTRL_INIT;
        boot_fail_detail = c->w3.fail_detail;
        goto boot_fail;
    }
    wf_w3_log_hw_state(c, "w5b_post_ctrl");
    dev->W5B.BootOk = 1;
    dev->W5B.Active = 1;
    dev->HasResultW3 = 1;
    w3->success = 1;
    w3->error_stage = 0;
    w3->error_detail = 0;
    wf_logf("mtkwifi: W5B boot ready boot=%u hw_kept=1 w3_ctrl=%u clk_52m=%u",
            boot_ok, w3->control_ok, c->is_52m);
    return 1;

boot_fail:
    boot_fail_stage = c->w2.fail_stage ? c->w2.fail_stage :
                      (c->fail_stage ? c->fail_stage :
                       (boot_fail_stage ? boot_fail_stage : 1u));
    boot_fail_detail = c->w2.fail_stage ? c->w2.fail_detail :
                       (c->fail_detail ? c->fail_detail : boot_fail_detail);
    wf_logf("mtkwifi: W5B boot failed stage=%u detail=%08x",
            boot_fail_stage, boot_fail_detail);
    if (c->w2.fail_stage == 0u) {
        (void)wf_w2_fail(c, boot_fail_stage, boot_fail_detail);
    }

fail:
    if (c->w2res != NULL) {
        if (c->w2.fail_stage == 0u && boot_fail_stage != 0u) {
            (void)wf_w2_fail(c, boot_fail_stage, boot_fail_detail);
        }
        w2->error_stage = c->w2.fail_stage;
        w2->error_detail = c->w2.fail_detail;
        w2->failed_register = c->w2.failed_register;
    }
    if (common_touched) {
        (void)wf_w2_cleanup(c);
    }
    if (c->res != NULL) {
        wf_pmif_sync(c);
        r->error_stage = c->fail_stage;
        r->error_detail = c->fail_detail;
        r->success = 0;
        if (c->w3res != NULL) {
            c->w3res->success = 0;
            c->w3res->error_stage = boot_fail_stage;
            c->w3res->error_detail = boot_fail_detail;
            c->w3res->cleanup_ok = w2->cleanup_ok;
        }
    }
    (void)wf_w3_pinmux_restore(c);
    wf_w2_free_buffers(c);
    wf_unmap_all(c);
    wf_zero(c, sizeof(*c));
    dev->W5B.BootOk = 0;
    dev->W5B.Active = 0;
    return 0;
}

static int wf_w5b_scan_core(PMTK_WIFI_DEVICE dev)
{
    WIFI_RUN_CTX *c;
    MTK_WIFI_W3_RESULT *w3;
    uint32_t round;
    uint32_t i;

    if (dev == NULL || dev->W5B.Active == 0 || dev->W5B.BootOk == 0 ||
        dev->W5B.StationActive != 0) {
        if (dev != NULL) {
            dev->W5B.LastScanOk = 0;
            dev->W5B.LastScanStage = MTK_WIFI_W3_STAGE_W2_BOOT;
            dev->W5B.LastScanDetail = 0;
        }
        return 0;
    }
    c = &dev->Run;
    w3 = &dev->LastResultW3;
    if (c->w3res == NULL || c->w2res == NULL || c->res == NULL ||
        c->w2.scratch == NULL) {
        dev->W5B.LastScanOk = 0;
        dev->W5B.LastScanStage = MTK_WIFI_W3_STAGE_SCAN_WAIT;
        dev->W5B.LastScanDetail = 0xE001u;
        return 0;
    }
    dev->W5B.LastScanAborted = 0;
    dev->W5B.LastScanOk = 0;
    dev->W5B.LastScanStage = 0;
    dev->W5B.LastScanDetail = 0;
    dev->W5B.BssCount = 0;
    dev->W5B.NextScanSeq = (dev->W5B.NextScanSeq == 0u) ? 0x70u :
                           dev->W5B.NextScanSeq;

    w3->scan_rounds_requested = WF_W3_SCAN_ROUNDS;
    w3->scan_rounds_done = 0;
    w3->scan_done_events = 0;
    w3->frames_seen = 0;
    w3->frames_rejected = 0;
    w3->raw_rx = 0;
    w3->rx2_data = 0;
    w3->rx2_sw = 0;
    w3->band_frames_2g = 0;
    w3->band_frames_5g = 0;
    w3->band_unique_2g = 0;
    w3->band_unique_5g = 0;
    w3->ap_count = 0;
    wf_zero(w3->aps, sizeof(w3->aps));
    w3->success = 0;
    w3->error_stage = 0;
    w3->error_detail = 0;
    w3->cleanup_ok = 0;
    c->w3.fail_stage = 0;
    c->w3.fail_detail = 0;
    c->w3.scan_active_seq = 0;
    c->w3.scan_cmd_seq = 0;
    c->w3.scan_done_flag = 0;
    c->w3.scan_collecting = 0;
    c->w3.scan_round = 0;

    if (dev->W5B.ScanAbort != 0) {
        dev->W5B.LastScanAborted = 1;
        dev->W5B.LastScanStage = MTK_WIFI_W3_STAGE_SCAN_WAIT;
        dev->W5B.LastScanDetail = 0x4000u;
        wf_logf("mtkwifi: W5B scan aborted before start");
        return 0;
    }
    wf_logf("mtkwifi: W5B scan start rounds=%u bss_cache=%u",
            WF_W3_SCAN_ROUNDS, dev->W5B.BssCount);
    for (round = 0; round < WF_W3_SCAN_ROUNDS; ++round) {
        uint32_t seq = dev->W5B.NextScanSeq & 0xFFu;
        dev->W5B.NextScanSeq = (seq + 1u) & 0xFFu;
        if (dev->W5B.NextScanSeq == 0u) dev->W5B.NextScanSeq = 1u;
        if (!wf_w3_scan_round_seq(c, round, seq)) {
            dev->W5B.LastScanOk = 0;
            dev->W5B.LastScanStage = c->w3.fail_stage;
            dev->W5B.LastScanDetail = c->w3.fail_detail;
            dev->W5B.LastScanAborted = (dev->W5B.ScanAbort != 0) ? 1u : 0u;
            wf_logf("mtkwifi: W5B scan FAIL round=%u stage=%u detail=%08x aborted=%u bss=%u",
                    round + 1u, dev->W5B.LastScanStage,
                    dev->W5B.LastScanDetail, dev->W5B.LastScanAborted,
                    dev->W5B.BssCount);
            return 0;
        }
        if (round + 1u < WF_W3_SCAN_ROUNDS) {
            if (dev->W5B.ScanAbort != 0) {
                dev->W5B.LastScanAborted = 1;
                dev->W5B.LastScanStage = MTK_WIFI_W3_STAGE_SCAN_WAIT;
                dev->W5B.LastScanDetail = 0x4000u;
                wf_logf("mtkwifi: W5B scan aborted between rounds bss=%u",
                        dev->W5B.BssCount);
                return 0;
            }
            wf_delay_us(20000u);
        }
    }
    dev->W5B.ScanCount++;
    dev->W5B.LastScanOk = 1;
    dev->W5B.LastScanAborted = 0;
    dev->W5B.LastScanStage = 0;
    dev->W5B.LastScanDetail = 0;
    w3->success = 1;
    w3->error_stage = 0;
    w3->error_detail = 0;
    for (i = 0u; i < dev->W5B.BssCount; ++i) {
        if (dev->W5B.Bss[i].valid != 0u && i < 8u) {
            char text[33];
            uint32_t k;
            for (k = 0u; k < dev->W5B.Bss[i].ssid_len && k < 32u; ++k) {
                uint8_t ch = dev->W5B.Bss[i].ssid[k];
                text[k] = (ch >= 32u && ch < 127u) ? (char)ch : '?';
            }
            text[k] = 0;
            wf_logf("mtkwifi: W5B BSS #%u bssid=%02x:%02x:%02x:%02x:%02x:%02x ch=%u band=%u rssi=%d body=%u probe=%u ssid=%s",
                    i + 1u,
                    (uint32_t)dev->W5B.Bss[i].bssid[0],
                    (uint32_t)dev->W5B.Bss[i].bssid[1],
                    (uint32_t)dev->W5B.Bss[i].bssid[2],
                    (uint32_t)dev->W5B.Bss[i].bssid[3],
                    (uint32_t)dev->W5B.Bss[i].bssid[4],
                    (uint32_t)dev->W5B.Bss[i].bssid[5],
                    dev->W5B.Bss[i].channel, dev->W5B.Bss[i].band,
                    dev->W5B.Bss[i].rssi, dev->W5B.Bss[i].body_len,
                    (uint32_t)dev->W5B.Bss[i].is_probe, text);
        }
    }
    wf_logf("mtkwifi: W5B scan done ok bss=%u aps=%u frames=%u 2g=%u 5g=%u seq=%u",
            dev->W5B.BssCount, w3->ap_count, w3->frames_seen,
            w3->band_unique_2g, w3->band_unique_5g,
            c->w3.scan_active_seq);
    return 1;
}

/* ------------------------------------------------------------------------- */
/* W5B-2 host-supplicant station + 802.3 TX/RX data path                     */
/* ------------------------------------------------------------------------- */
static int wf_w5b_alloc_rings(PMTK_WIFI_DEVICE dev)
{
    SIZE_T sz = (SIZE_T)sizeof(WF_W5B_FRAME) * MTK_WIFI_W5B_TX_SLOTS;
    WF_W5B_FRAME *tx;
    WF_W5B_FRAME *rx;
    KIRQL irql;

    if (dev->W5B.TxSlots != NULL && dev->W5B.RxSlots != NULL) return 1;
    tx = (WF_W5B_FRAME *)ExAllocatePoolWithTag(NonPagedPoolNx, sz,
                                               WF_W5B_POOL_TAG);
    rx = (WF_W5B_FRAME *)ExAllocatePoolWithTag(
        NonPagedPoolNx,
        (SIZE_T)sizeof(WF_W5B_FRAME) * MTK_WIFI_W5B_RX_SLOTS,
        WF_W5B_POOL_TAG);
    if (tx == NULL || rx == NULL) {
        if (tx != NULL) ExFreePoolWithTag(tx, WF_W5B_POOL_TAG);
        if (rx != NULL) ExFreePoolWithTag(rx, WF_W5B_POOL_TAG);
        wf_logf("mtkwifi: W5B data ring allocation failed");
        return 0;
    }
    wf_zero(tx, sz);
    wf_zero(rx, (SIZE_T)sizeof(WF_W5B_FRAME) * MTK_WIFI_W5B_RX_SLOTS);
    irql = KeAcquireSpinLockRaiseToDpc(&dev->W5B.DataLock);
    dev->W5B.TxSlots = tx;
    dev->W5B.RxSlots = rx;
    dev->W5B.TxHead = dev->W5B.TxTail = dev->W5B.TxCount = 0u;
    dev->W5B.RxHead = dev->W5B.RxTail = dev->W5B.RxCount = 0u;
    dev->W5B.TxDropped = 0u;
    dev->W5B.TxSent = 0u;
    dev->W5B.TxErrors = 0u;
    dev->W5B.RxDropped = 0u;
    dev->W5B.RxDelivered = 0u;
    KeReleaseSpinLock(&dev->W5B.DataLock, irql);
    wf_logf("mtkwifi: W5B data rings ready tx=%u rx=%u",
            MTK_WIFI_W5B_TX_SLOTS, MTK_WIFI_W5B_RX_SLOTS);
    return 1;
}

static void wf_w5b_free_rings(PMTK_WIFI_DEVICE dev)
{
    WF_W5B_FRAME *tx = NULL;
    WF_W5B_FRAME *rx = NULL;
    KIRQL irql;

    if (dev == NULL) return;
    irql = KeAcquireSpinLockRaiseToDpc(&dev->W5B.DataLock);
    tx = dev->W5B.TxSlots;
    rx = dev->W5B.RxSlots;
    dev->W5B.TxSlots = NULL;
    dev->W5B.RxSlots = NULL;
    dev->W5B.TxHead = dev->W5B.TxTail = dev->W5B.TxCount = 0u;
    dev->W5B.RxHead = dev->W5B.RxTail = dev->W5B.RxCount = 0u;
    KeReleaseSpinLock(&dev->W5B.DataLock, irql);
    if (tx != NULL) ExFreePoolWithTag(tx, WF_W5B_POOL_TAG);
    if (rx != NULL) ExFreePoolWithTag(rx, WF_W5B_POOL_TAG);
}

static void wf_w5b_flush_rings(PMTK_WIFI_DEVICE dev)
{
    KIRQL irql;
    if (dev == NULL) return;
    irql = KeAcquireSpinLockRaiseToDpc(&dev->W5B.DataLock);
    dev->W5B.TxHead = dev->W5B.TxTail = dev->W5B.TxCount = 0u;
    dev->W5B.RxHead = dev->W5B.RxTail = dev->W5B.RxCount = 0u;
    KeReleaseSpinLock(&dev->W5B.DataLock, irql);
}

static void wf_w5b_deliver_eth(WIFI_RUN_CTX *c, const uint8_t *frame,
                               uint32_t bytes)
{
    PMTK_WIFI_DEVICE dev = c != NULL ? c->dev : NULL;
    KIRQL irql;
    WF_W5B_FRAME *slot;

    if (dev == NULL || frame == NULL || bytes < 14u || bytes > 1514u ||
        dev->W5B.Active == 0) {
        return;
    }
    irql = KeAcquireSpinLockRaiseToDpc(&dev->W5B.DataLock);
    if (dev->W5B.RxSlots != NULL &&
        dev->W5B.RxCount < MTK_WIFI_W5B_RX_SLOTS) {
        slot = &dev->W5B.RxSlots[dev->W5B.RxHead];
        slot->len = bytes;
        wf_copy(slot->data, frame, bytes);
        dev->W5B.RxHead = (dev->W5B.RxHead + 1u) % MTK_WIFI_W5B_RX_SLOTS;
        dev->W5B.RxCount++;
        dev->W5B.RxDelivered++;
    } else {
        dev->W5B.RxDropped++;
    }
    KeReleaseSpinLock(&dev->W5B.DataLock, irql);
}

static void wf_w5b_drain_tx(PMTK_WIFI_DEVICE dev)
{
    WIFI_RUN_CTX *c = &dev->Run;
    uint8_t frame[MTK_WIFI_W5B_FRAME_MAX];

    for (;;) {
        KIRQL irql;
        uint32_t len = 0u;
        int e;

        irql = KeAcquireSpinLockRaiseToDpc(&dev->W5B.DataLock);
        if (dev->W5B.TxSlots == NULL || dev->W5B.TxCount == 0u) {
            KeReleaseSpinLock(&dev->W5B.DataLock, irql);
            break;
        }
        len = dev->W5B.TxSlots[dev->W5B.TxTail].len;
        if (len > sizeof(frame)) len = (uint32_t)sizeof(frame);
        wf_copy(frame, dev->W5B.TxSlots[dev->W5B.TxTail].data, len);
        KeReleaseSpinLock(&dev->W5B.DataLock, irql);

        e = wf4_station_output(&c->w4.sta, frame, len);
        if (e == -16) break;
        irql = KeAcquireSpinLockRaiseToDpc(&dev->W5B.DataLock);
        if (dev->W5B.TxCount != 0u) {
            dev->W5B.TxTail = (dev->W5B.TxTail + 1u) % MTK_WIFI_W5B_TX_SLOTS;
            dev->W5B.TxCount--;
        }
        if (e == 0) dev->W5B.TxSent++;
        else dev->W5B.TxErrors++;
        KeReleaseSpinLock(&dev->W5B.DataLock, irql);
    }
}

static void wf_w5b_pump_station(WIFI_RUN_CTX *c)
{
    uint32_t i;

    for (i = 0u; i < 16u; ++i) {
        if (!wf_w4_station_pump(c)) {
            if (c->w4.submitted_cmd != 0u) {
                wf_logf("mtkwifi: W5B station pump failed phase=%u",
                        c->w4.sta.status.phase);
            }
            break;
        }
        if (c->w4.submitted_cmd == 0u) break;
    }
}

static void wf_w5b_station_reset(PMTK_WIFI_DEVICE dev, uint32_t reason,
                                 int voluntary)
{
    WIFI_RUN_CTX *c = &dev->Run;
    WIFI_W4_STATE *w = &c->w4;
    WF4_STATION *s = &w->sta;
    uint32_t i;

    if (s->io.command != NULL) {
        if (voluntary &&
            s->status.phase >= WF4_PHASE_ASSOC &&
            s->status.phase <= WF4_PHASE_RUN) {
            wf4_station_disconnect_reason(s, 0, reason ? reason : 3u);
        } else if (s->status.phase != WF4_PHASE_DOWN &&
                   s->status.phase != WF4_PHASE_FAILED) {
            wf4_station_disconnect_reason(s, -1, reason ? reason : 3u);
        }
        for (i = 0u; i < 260u &&
             s->status.phase == WF4_PHASE_DISCONNECTING; ++i) {
            int activity = 0;
            wf_w5b_pump_station(c);
            (void)wf_w4_poll_rx(c, 16u, &activity);
            w->now_us += 1000ULL;
            wf4_station_tick(s, w->now_us);
            wf_delay_us(1000u);
        }
        if (s->status.phase == WF4_PHASE_DISCONNECTING) {
            uint64_t deadline = s->deadline != 0u ?
                s->deadline : (w->now_us + 300000ULL);
            wf4_station_tick(s, deadline);
        }
        for (i = 0u; i < 20u; ++i) {
            int activity = 0;
            wf_w5b_pump_station(c);
            (void)wf_w4_poll_rx(c, 16u, &activity);
            w->now_us += 1000ULL;
            wf_delay_us(1000u);
        }
        wf4_station_clear_secrets(s);
        if (c->w4res != NULL) wf_w4_fill_station_result(c);
        wf_zero(s, (uint32_t)sizeof(*s));
        w->submitted_cmd = 0u;
        w->station_started = 0u;
    }
    dev->W5B.StationActive = 0;
    dev->W5B.LinkPhase = 0;
    dev->W5B.Authorized = 0;
}

static void wf_w5b_send_key_cmd(PMTK_WIFI_DEVICE dev, uint32_t cmd,
                                int delete_key)
{
    WIFI_RUN_CTX *c = &dev->Run;
    WIFI_W4_STATE *w = &c->w4;
    WF4_STATION *s = &w->sta;
    uint8_t *pkt = c->w2.scratch;
    uint32_t seq = w->aux_seq++ & 255u;
    uint32_t used = 0u;

    if (pkt == NULL) return;
    if (wf4_build_command(s, cmd, seq, pkt, 2048u, &used) != 0u) {
        wf_logf("mtkwifi: W5B key cmd build failed cmd=%u", cmd);
        return;
    }
    if (delete_key) {
        pkt[64] = 0u;
        pkt[64u + 13u] = 0u;
        wf_zero(pkt + 64u + 16u, 48u);
    }
    if (!wf_w2_tx15_send(c, pkt, used, NULL)) {
        wf_logf("mtkwifi: W5B key cmd TX failed cmd=%u seq=%u",
                cmd, seq);
    }
}

static int wf_w5b_connect_core(PMTK_WIFI_DEVICE dev,
                               const MTK_WIFI_W5B_CONNECT_REQUEST *req,
                               MTK_WIFI_W5B_CONNECT_RESULT *res)
{
    WIFI_RUN_CTX *c;
    WIFI_W4_STATE *w;
    WF4_STATION *s;
    WF4_JOIN join;
    WF4_IO io;
    WF4_BSS *ap;
    uint8_t mac[6];
    uint32_t lo, hi;
    uint32_t ie_len, at, i;
    uint32_t elapsed = 0u;
    int e;
    static const uint8_t rsn_psk_ccmp[22] = {
        0x30u, 20u, 0x01u, 0x00u,
        0x00u, 0x0Fu, 0xACu, 0x04u,
        0x01u, 0x00u, 0x00u, 0x0Fu, 0xACu, 0x04u,
        0x01u, 0x00u, 0x00u, 0x0Fu, 0xACu, 0x02u,
        0x00u, 0x00u
    };

    if (dev == NULL || req == NULL || res == NULL) return 0;
    wf_zero(res, sizeof(*res));
    wf_copy(res->bssid, req->bssid, 6u);
    if (req->ssid_len != 0u && req->ssid_len <= 32u) {
        res->auth_upper = req->auth_upper;
        res->channel = req->channel;
        res->band = req->band;
        res->rssi = req->rssi;
    }
    if (req->body != NULL && req->body_len != 0u &&
        req->body_len <= MTK_WIFI_W5B_BODY_MAX) {
        res->beacon_body_len = req->body_len;
        wf_copy(res->beacon_body, req->body, req->body_len);
    }
    if (dev->W5B.Active == 0 || dev->W5B.BootOk == 0 ||
        req->ssid_len == 0u || req->ssid_len > 32u ||
        req->body == NULL || req->body_len < 14u ||
        req->body_len > MTK_WIFI_W5B_BODY_MAX ||
        req->channel == 0u ||
        (req->band != 1u && req->band != 2u) ||
        (req->auth_upper != 0u && req->auth_upper != 8u)) {
        wf_logf("mtkwifi: W5B connect rejected: invalid request active=%u boot=%u ssid_len=%u body=%u ch=%u band=%u auth=%u",
                dev->W5B.Active, dev->W5B.BootOk, req->ssid_len,
                req->body_len, req->channel, req->band, req->auth_upper);
        return 0;
    }
    c = &dev->Run;
    w = &c->w4;
    s = &w->sta;
    if (!wf_w5b_alloc_rings(dev)) return 0;
    if (dev->W5B.StationActive != 0 || s->io.command != NULL) {
        wf_w5b_station_reset(dev, 3u, 1);
    }
    wf_w5b_flush_rings(dev);
    dev->W5B.DisconnectPending = 0;
    dev->W5B.DefaultKeyId = 0u;
    dev->W5B.DefaultKeySet = 0u;

    w->now_us = 1000000ULL;
    w->next_own_us = 0u;
    w->aux_seq = (c->w3.seq + 0x40u) & 255u;
    w->station_phase_logged = 0xFFFFFFFFu;
    w->logged_m1 = w->logged_m2 = w->logged_m3 = w->logged_m4 = 0u;
    w->logged_tx_done = 0u;
    w->logged_error = 0u;
    w->logged_cmds = 0u;
    w->logged_mgmt = 0u;
    w->submitted_cmd = 0u;
    w->station_started = 0u;
    w->station_cleanup_ok = 1u;
    w->cleanup_command_error = 0u;
    w->data_rx_logged = 0u;
    w->data_tx_logged = 0u;
    w->pair_key_cmds = 0u;
    w->group_key_cmds = 0u;
    w->port_open_cmds = 0u;
    w->key_failures = 0u;
    if (w->rng_state == 0u) {
        LARGE_INTEGER perf = KeQueryPerformanceCounter(NULL);
        w->rng_state = (uint32_t)perf.LowPart ^ (uint32_t)perf.HighPart ^
                       (uint32_t)(uintptr_t)dev ^
                       (++dev->W4Seed) ^ 0xA5C31E7Bu;
        if (w->rng_state == 0u) w->rng_state = 0x9E3779B9u;
    }

    ap = &w->candidate;
    wf_zero(ap, (uint32_t)sizeof(*ap));
    ap->channel = req->channel;
    ap->ssid_len = req->ssid_len;
    wf_copy(ap->ssid, req->ssid, req->ssid_len);
    wf_copy(ap->bssid, req->bssid, 6u);
    ap->rssi = req->rssi;
    ap->capability = (uint16_t)wf_w2_le16(req->body + 10u);
    ap->interval = (uint16_t)wf_w2_le16(req->body + 8u);
    ie_len = req->body_len - 12u;
    if (ie_len > WF4_IE_MAX) ie_len = WF4_IE_MAX;
    ap->ie_len = ie_len;
    if (ie_len != 0u) wf_copy(ap->ies, req->body + 12u, ie_len);
    for (at = 0u; at + 2u <= ap->ie_len;) {
        uint32_t id = ap->ies[at];
        uint32_t len = ap->ies[at + 1u];
        if (len > ap->ie_len - at - 2u) break;
        if (id == 1u || id == 50u) {
            for (i = 0u; i < len && ap->rate_count < 15u; ++i) {
                ap->rates[ap->rate_count++] =
                    (uint8_t)(ap->ies[at + 2u + i] & 0x7Fu);
            }
        }
        at += len + 2u;
    }

    wf_zero(&join, (uint32_t)sizeof(join));
    join.ssid_len = req->ssid_len;
    wf_copy(join.ssid, req->ssid, req->ssid_len);
    wf_copy(join.bssid, req->bssid, 6u);
    join.auth_upper = req->auth_upper != 0u ? 8u : 0u;
    if (join.auth_upper != 0u) {
        if (req->unicast_cipher != 1u || req->multicast_cipher != 1u) {
            wf_logf("mtkwifi: W5B connect rejected: WPA2 requires CCMP u=%u m=%u",
                    req->unicast_cipher, req->multicast_cipher);
            goto fail_no_station;
        }
        join.host_supplicant = 1u;
        join.pmk_len = 0u;
        join.rsn_len = (uint32_t)sizeof(rsn_psk_ccmp);
        wf_copy(join.rsn, rsn_psk_ccmp, join.rsn_len);
        if (wf4_rsn_check(join.rsn, join.rsn_len, 1) != 0) {
            goto fail_no_station;
        }
    } else if (req->unicast_cipher != 0u || req->multicast_cipher != 0u) {
        wf_logf("mtkwifi: W5B connect rejected: open network cipher u=%u m=%u",
                req->unicast_cipher, req->multicast_cipher);
        goto fail_no_station;
    }

    lo = c->w2res->wifi_mac_lo;
    hi = c->w2res->wifi_mac_hi;
    mac[0] = (uint8_t)(lo & 0xFFu);
    mac[1] = (uint8_t)((lo >> 8) & 0xFFu);
    mac[2] = (uint8_t)((lo >> 16) & 0xFFu);
    mac[3] = (uint8_t)((lo >> 24) & 0xFFu);
    mac[4] = (uint8_t)(hi & 0xFFu);
    mac[5] = (uint8_t)((hi >> 8) & 0xFFu);

    io.context = c;
    io.command = wf_w4_station_command;
    io.transmit = wf_w4_station_transmit;
    io.random = wf_w4_station_random;
    io.notify = wf_w4_station_notify;
    io.ethernet = wf_w4_station_ethernet;

    e = wf4_station_begin_soc7(s, &io, mac, &join, ap, w->now_us);
    {
        uint32_t join_auth = join.auth_upper;
        uint32_t join_host = join.host_supplicant;
        wf_w4_secure_zero(&join, (uint32_t)sizeof(join));
        if (e != 0) {
            res->status_code = s->assoc_status_code;
            wf_logf("mtkwifi: W5B station begin failed rc=%d phase=%u",
                    e, s->status.phase);
            goto fail_station;
        }
        w->station_started = 1u;
        wf_logf("mtkwifi: W5B station begin ok ssid_len=%u auth_upper=%u host_sup=%u ch=%u band=%u bssid=%02x:%02x:%02x:%02x:%02x:%02x",
                req->ssid_len, join_auth, join_host,
                ap->channel, req->band,
                (uint32_t)req->bssid[0], (uint32_t)req->bssid[1],
                (uint32_t)req->bssid[2], (uint32_t)req->bssid[3],
                (uint32_t)req->bssid[4], (uint32_t)req->bssid[5]);
    }

    while (elapsed < 8000u) {
        int activity = 0;
        wf_w5b_pump_station(c);
        if (wf_w4_poll_rx(c, 32u, &activity) < 0) {
            wf_logf("mtkwifi: W5B connect RX poll failed elapsed=%u",
                    elapsed);
            wf4_station_disconnect_reason(s, -1, 3u);
            break;
        }
        wf4_station_tick(s, w->now_us);
        w->now_us += 1000ULL;
        if ((s->status.phase == WF4_PHASE_KEYS &&
             s->join.host_supplicant != 0u) ||
            (s->status.phase == WF4_PHASE_RUN &&
             s->status.result == 1u) ||
            s->status.phase == WF4_PHASE_FAILED ||
            s->status.phase == WF4_PHASE_DOWN) {
            break;
        }
        wf_delay_us(1000u);
        elapsed++;
    }

    if ((s->status.phase == WF4_PHASE_KEYS &&
         s->join.host_supplicant != 0u) ||
        (s->status.phase == WF4_PHASE_RUN &&
         s->status.result == 1u)) {
        uint32_t n;
        res->success = 1u;
        res->phase = (s->status.phase == WF4_PHASE_RUN) ? 2u : 1u;
        res->authorized = (res->phase == 2u) ? 1u : 0u;
        res->status_code = s->assoc_status_code;
        wf_copy(res->bssid, s->ap.bssid, 6u);
        res->channel = s->ap.channel;
        res->band = req->band;
        res->rssi = s->status.rssi;
        res->auth_upper = req->auth_upper;
        n = s->assoc_req_len;
        if (n > MTK_WIFI_W5B_ASSOC_MAX) n = MTK_WIFI_W5B_ASSOC_MAX;
        res->assoc_req_len = n;
        if (n != 0u) wf_copy(res->assoc_req, s->assoc_req, n);
        n = s->assoc_rsp_len;
        if (n > MTK_WIFI_W5B_ASSOC_MAX) n = MTK_WIFI_W5B_ASSOC_MAX;
        res->assoc_rsp_len = n;
        if (n != 0u) wf_copy(res->assoc_rsp, s->assoc_rsp, n);
        res->beacon_body_len = req->body_len;
        wf_copy(res->beacon_body, req->body, req->body_len);
        wf_copy(dev->W5B.ConnBssid, s->ap.bssid, 6u);
        dev->W5B.ConnChannel = s->ap.channel;
        dev->W5B.ConnBand = req->band;
        dev->W5B.ConnRssi = s->status.rssi;
        dev->W5B.ConnAuthUpper = req->auth_upper;
        dev->W5B.StationActive = 1;
        dev->W5B.LinkPhase = (LONG)res->phase;
        dev->W5B.Authorized = (LONG)res->authorized;
        wf_logf("mtkwifi: W5B connect ok ssid_len=%u auth=%u phase=%u ch=%u band=%u rssi=%d aid=%u bssid=%02x:%02x:%02x:%02x:%02x:%02x assoc_req=%u assoc_rsp=%u code=%u elapsed=%u",
                req->ssid_len, req->auth_upper, res->phase,
                res->channel, res->band, res->rssi, s->status.aid,
                (uint32_t)res->bssid[0], (uint32_t)res->bssid[1],
                (uint32_t)res->bssid[2], (uint32_t)res->bssid[3],
                (uint32_t)res->bssid[4], (uint32_t)res->bssid[5],
                res->assoc_req_len, res->assoc_rsp_len,
                res->status_code, elapsed);
        return 1;
    }

    res->status_code = s->assoc_status_code;
    wf_logf("mtkwifi: W5B connect failed phase=%u result=%u error=%d code=%u elapsed=%u",
            s->status.phase, s->status.result, s->status.error,
            s->assoc_status_code, elapsed);
fail_station:
    wf_w5b_station_reset(dev, 3u, 0);
    wf_w5b_flush_rings(dev);
    dev->W5B.DisconnectPending = 0;
    return 0;

fail_no_station:
    wf_w5b_station_reset(dev, 3u, 0);
    wf_w5b_flush_rings(dev);
    return 0;
}

static int wf_w5b_service_core(PMTK_WIFI_DEVICE dev)
{
    WIFI_RUN_CTX *c;
    WIFI_W4_STATE *w;
    WF4_STATION *s;
    int activity = 0;

    if (dev == NULL || dev->W5B.Active == 0 || dev->W5B.BootOk == 0 ||
        dev->W5B.StationActive == 0) {
        return 0;
    }
    c = &dev->Run;
    w = &c->w4;
    s = &w->sta;
    if (s->io.command == NULL) {
        dev->W5B.StationActive = 0;
        dev->W5B.LinkPhase = 0;
        dev->W5B.Authorized = 0;
        return 0;
    }
    wf_w5b_pump_station(c);
    if (wf_w4_poll_rx(c, 32u, &activity) < 0) {
        dev->W5B.ServiceErrors++;
    }
    wf_w5b_drain_tx(dev);
    wf4_station_tick(s, w->now_us);
    w->now_us += 1000ULL;

    if (s->status.phase == WF4_PHASE_FAILED ||
        s->status.phase == WF4_PHASE_DOWN) {
        wf_copy(dev->W5B.DiscBssid, dev->W5B.ConnBssid, 6u);
        dev->W5B.DiscIsDeauth = s->disconnect_is_deauth ? 1u : 0u;
        dev->W5B.DiscByPeer = s->disconnect_by_peer ? 1u : 0u;
        dev->W5B.DiscReason = s->disconnect_reason;
        dev->W5B.DiscStatusCode = s->assoc_status_code;
        dev->W5B.DisconnectPending = 1;
        wf_logf("mtkwifi: W5B link lost by_peer=%u deauth=%u reason=%u status_code=%u phase=%u",
                dev->W5B.DiscByPeer, dev->W5B.DiscIsDeauth,
                dev->W5B.DiscReason, dev->W5B.DiscStatusCode,
                s->status.phase);
        wf_w5b_station_reset(dev, 0u, 0);
        wf_w5b_flush_rings(dev);
        return 1;
    }
    if (s->status.phase == WF4_PHASE_RUN && dev->W5B.LinkPhase != 2) {
        dev->W5B.Authorized = 1;
        dev->W5B.LinkPhase = 2;
        wf_logf("mtkwifi: W5B link authorized ch=%u aid=%u tx0_sent=%u",
                s->status.channel, s->status.aid, w->tx0_sent);
    }
    return 1;
}

static int wf_w5b_disconnect_core(PMTK_WIFI_DEVICE dev, uint32_t reason)
{
    if (dev == NULL) return 1;
    if (dev->W5B.Active == 0 || dev->W5B.BootOk == 0) return 1;
    wf_logf("mtkwifi: W5B disconnect reason=%u active=%u phase=%u",
            reason, dev->W5B.StationActive, dev->W5B.LinkPhase);
    if (dev->W5B.StationActive != 0 ||
        dev->Run.w4.sta.io.command != NULL) {
        wf_w5b_station_reset(dev, reason ? reason : 3u, 1);
    }
    dev->W5B.DisconnectPending = 0;
    wf_w5b_flush_rings(dev);
    return 1;
}

static int wf_w5b_install_key_core(PMTK_WIFI_DEVICE dev, int pairwise,
                                   uint32_t key_index, const uint8_t key[16],
                                   const uint8_t rsc[8])
{
    WIFI_RUN_CTX *c;
    WF4_STATION *s;
    int rc;

    if (dev == NULL || key == NULL || dev->W5B.Active == 0 ||
        dev->W5B.BootOk == 0 || dev->W5B.StationActive == 0) {
        return -1;
    }
    c = &dev->Run;
    s = &c->w4.sta;
    if (s->join.host_supplicant == 0u ||
        s->status.phase < WF4_PHASE_KEYS ||
        s->status.phase > WF4_PHASE_RUN) {
        wf_logf("mtkwifi: W5B key install rejected phase=%u host_sup=%u",
                s->status.phase, s->join.host_supplicant);
        return -1;
    }
    if (pairwise) {
        rc = wf4_station_host_set_pairwise(s, key);
    } else {
        static const uint8_t zero_rsc[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
        rc = wf4_station_host_set_group(s, key, key_index,
                                        rsc != NULL ? rsc : zero_rsc);
        if (rc == 0 && s->status.phase == WF4_PHASE_KEYS &&
            dev->W5B.DefaultKeySet != 0u) {
            s->gtk_index = dev->W5B.DefaultKeyId & 3u;
        }
    }
    if (rc != 0) return -1;
    wf_logf("mtkwifi: W5B key stage %s id=%u phase=%u pair=%u group=%u",
            pairwise ? "pairwise" : "group", key_index, s->status.phase,
            s->host_pair_key, s->host_group_key);
    if (s->status.phase == WF4_PHASE_KEYS) {
        rc = wf4_station_host_commit_keys(s);
        if (rc < 0) return -1;
        if (s->status.phase != WF4_PHASE_KEYS) {
            wf_w5b_pump_station(c);
            if (s->status.phase == WF4_PHASE_RUN) {
                dev->W5B.Authorized = 1;
                dev->W5B.LinkPhase = 2;
                wf_logf("mtkwifi: W5B keys installed -> RUN ch=%u aid=%u",
                        s->status.channel, s->status.aid);
            } else {
                wf_logf("mtkwifi: W5B key commit failed phase=%u err=%d",
                        s->status.phase, s->status.error);
                return -1;
            }
        }
    } else if (s->status.phase == WF4_PHASE_RUN) {
        wf_w5b_send_key_cmd(dev, pairwise ? WF4_CMD_PAIRWISE_KEY :
                                            WF4_CMD_GROUP_KEY, 0);
    }
    return 0;
}

static int wf_w5b_delete_key_core(PMTK_WIFI_DEVICE dev, int pairwise,
                                  uint32_t key_index)
{
    WIFI_RUN_CTX *c;
    WF4_STATION *s;

    if (dev == NULL || dev->W5B.Active == 0 ||
        dev->W5B.BootOk == 0 || dev->W5B.StationActive == 0) {
        return -1;
    }
    c = &dev->Run;
    s = &c->w4.sta;
    if (s->join.host_supplicant == 0u) return -1;
    wf_logf("mtkwifi: W5B key delete %s id=%u phase=%u",
            pairwise ? "pairwise" : "group", key_index, s->status.phase);
    wf_w5b_send_key_cmd(dev, pairwise ? WF4_CMD_PAIRWISE_KEY :
                                        WF4_CMD_GROUP_KEY, 1);
    if (pairwise) {
        wf_zero(s->ptk + 32u, 16u);
        s->host_pair_key = 0u;
    } else {
        wf_zero(s->gtk, 16u);
        s->host_group_key = 0u;
    }
    return 0;
}

static int wf_w5b_set_default_key_core(PMTK_WIFI_DEVICE dev, uint32_t key_index)
{
    WIFI_RUN_CTX *c;
    WF4_STATION *s;

    if (dev == NULL || dev->W5B.Active == 0 ||
        dev->W5B.BootOk == 0 || dev->W5B.StationActive == 0) {
        return -1;
    }
    c = &dev->Run;
    s = &c->w4.sta;
    if (s->join.host_supplicant == 0u) return -1;
    {
        uint32_t old_id = s->gtk_index;
        uint32_t new_id = key_index & 3u;
        dev->W5B.DefaultKeyId = new_id;
        dev->W5B.DefaultKeySet = 1u;
        s->gtk_index = new_id;
        wf_logf("mtkwifi: W5B default key id=%u old=%u phase=%u",
                new_id, old_id, s->status.phase);
        if (s->host_group_key != 0u && s->status.phase == WF4_PHASE_RUN &&
            old_id != new_id) {
            wf_w5b_send_key_cmd(dev, WF4_CMD_GROUP_KEY, 0);
        }
    }
    return 0;
}

uint32_t mtk_wifi_core_w5b_tx_room(void)
{
    PMTK_WIFI_DEVICE dev = g_WifiDevPtr;
    KIRQL irql;
    uint32_t room = 0u;

    if (dev == NULL || dev->W5B.TxSlots == NULL) return 0;
    irql = KeAcquireSpinLockRaiseToDpc(&dev->W5B.DataLock);
    if (dev->W5B.TxCount < MTK_WIFI_W5B_TX_SLOTS) {
        room = MTK_WIFI_W5B_TX_SLOTS - dev->W5B.TxCount;
    }
    KeReleaseSpinLock(&dev->W5B.DataLock, irql);
    return room;
}

int mtk_wifi_core_w5b_tx_enqueue(const uint8_t *eth, uint32_t length)
{
    PMTK_WIFI_DEVICE dev = g_WifiDevPtr;
    KIRQL irql;
    int rc = -1;

    if (dev == NULL || eth == NULL || length < 14u || length > 1514u) {
        return -1;
    }
    irql = KeAcquireSpinLockRaiseToDpc(&dev->W5B.DataLock);
    if (dev->W5B.TxSlots != NULL &&
        dev->W5B.StationActive != 0 &&
        dev->W5B.TxCount < MTK_WIFI_W5B_TX_SLOTS) {
        WF_W5B_FRAME *slot = &dev->W5B.TxSlots[dev->W5B.TxHead];
        slot->len = length;
        wf_copy(slot->data, eth, length);
        dev->W5B.TxHead = (dev->W5B.TxHead + 1u) % MTK_WIFI_W5B_TX_SLOTS;
        dev->W5B.TxCount++;
        rc = 0;
    } else {
        dev->W5B.TxDropped++;
        rc = -16;
    }
    KeReleaseSpinLock(&dev->W5B.DataLock, irql);
    return rc;
}

uint32_t mtk_wifi_core_w5b_rx_count(void)
{
    PMTK_WIFI_DEVICE dev = g_WifiDevPtr;
    KIRQL irql;
    uint32_t n;

    if (dev == NULL) return 0u;
    irql = KeAcquireSpinLockRaiseToDpc(&dev->W5B.DataLock);
    n = dev->W5B.RxCount;
    KeReleaseSpinLock(&dev->W5B.DataLock, irql);
    return n;
}

int mtk_wifi_core_w5b_rx_pop(uint8_t *eth, uint32_t cap, uint32_t *length)
{
    PMTK_WIFI_DEVICE dev = g_WifiDevPtr;
    KIRQL irql;
    uint32_t len;

    if (dev == NULL || eth == NULL || length == NULL) return 0;
    irql = KeAcquireSpinLockRaiseToDpc(&dev->W5B.DataLock);
    if (dev->W5B.RxSlots == NULL || dev->W5B.RxCount == 0u) {
        KeReleaseSpinLock(&dev->W5B.DataLock, irql);
        return 0;
    }
    len = dev->W5B.RxSlots[dev->W5B.RxTail].len;
    if (len > cap || len > MTK_WIFI_W5B_FRAME_MAX) {
        dev->W5B.RxTail = (dev->W5B.RxTail + 1u) % MTK_WIFI_W5B_RX_SLOTS;
        dev->W5B.RxCount--;
        KeReleaseSpinLock(&dev->W5B.DataLock, irql);
        return 0;
    }
    wf_copy(eth, dev->W5B.RxSlots[dev->W5B.RxTail].data, len);
    dev->W5B.RxTail = (dev->W5B.RxTail + 1u) % MTK_WIFI_W5B_RX_SLOTS;
    dev->W5B.RxCount--;
    KeReleaseSpinLock(&dev->W5B.DataLock, irql);
    *length = len;
    return 1;
}

static int wf_w5b_api_enter(PMTK_WIFI_DEVICE dev)
{
    if (dev == NULL) return 0;
    if (__sync_val_compare_and_swap(&dev->Busy, 0, 1) != 0) return 0;
    return 1;
}

static void wf_w5b_api_leave(PMTK_WIFI_DEVICE dev)
{
    if (dev != NULL) __sync_lock_release(&dev->Busy);
}

int mtk_wifi_core_w5b_connect(const MTK_WIFI_W5B_CONNECT_REQUEST *req,
                              MTK_WIFI_W5B_CONNECT_RESULT *res)
{
    PMTK_WIFI_DEVICE dev = g_WifiDevPtr;
    int ok;

    if (dev == NULL || req == NULL || res == NULL) return 0;
    if (!wf_w5b_api_enter(dev)) {
        wf_zero(res, sizeof(*res));
        return 0;
    }
    ok = wf_w5b_connect_core(dev, req, res);
    wf_w5b_api_leave(dev);
    return ok;
}

int mtk_wifi_core_w5b_disconnect(uint32_t reason)
{
    PMTK_WIFI_DEVICE dev = g_WifiDevPtr;
    int ok;

    if (dev == NULL) return 0;
    if (!wf_w5b_api_enter(dev)) return 0;
    ok = wf_w5b_disconnect_core(dev, reason);
    wf_w5b_api_leave(dev);
    return ok;
}

int mtk_wifi_core_w5b_link_phase(void)
{
    PMTK_WIFI_DEVICE dev = g_WifiDevPtr;
    if (dev == NULL || dev->W5B.StationActive == 0) return 0;
    return (int)dev->W5B.LinkPhase;
}

int mtk_wifi_core_w5b_service(void)
{
    PMTK_WIFI_DEVICE dev = g_WifiDevPtr;
    if (dev == NULL || dev->Busy != 0) return 0;
    return wf_w5b_service_core(dev);
}

int mtk_wifi_core_w5b_take_disconnect(MTK_WIFI_W5B_DISCONNECT_EVENT *ev)
{
    PMTK_WIFI_DEVICE dev = g_WifiDevPtr;
    if (dev == NULL || ev == NULL || dev->W5B.DisconnectPending == 0) {
        return 0;
    }
    wf_zero(ev, sizeof(*ev));
    wf_copy(ev->bssid, dev->W5B.DiscBssid, 6u);
    ev->is_deauth = dev->W5B.DiscIsDeauth;
    ev->by_peer = dev->W5B.DiscByPeer;
    ev->reason = dev->W5B.DiscReason;
    ev->status_code = dev->W5B.DiscStatusCode;
    dev->W5B.DisconnectPending = 0;
    return 1;
}

int mtk_wifi_core_w5b_install_key(int pairwise, uint32_t key_index,
                                  const uint8_t key[16], const uint8_t rsc[8])
{
    PMTK_WIFI_DEVICE dev = g_WifiDevPtr;
    int rc;
    if (dev == NULL || !wf_w5b_api_enter(dev)) return -1;
    rc = wf_w5b_install_key_core(dev, pairwise, key_index, key, rsc);
    wf_w5b_api_leave(dev);
    return rc;
}

int mtk_wifi_core_w5b_delete_key(int pairwise, uint32_t key_index)
{
    PMTK_WIFI_DEVICE dev = g_WifiDevPtr;
    int rc;
    if (dev == NULL || !wf_w5b_api_enter(dev)) return -1;
    rc = wf_w5b_delete_key_core(dev, pairwise, key_index);
    wf_w5b_api_leave(dev);
    return rc;
}

int mtk_wifi_core_w5b_set_default_key(uint32_t key_index)
{
    PMTK_WIFI_DEVICE dev = g_WifiDevPtr;
    int rc;
    if (dev == NULL || !wf_w5b_api_enter(dev)) return -1;
    rc = wf_w5b_set_default_key_core(dev, key_index);
    wf_w5b_api_leave(dev);
    return rc;
}

static void wf_w5b_cleanup_hw(PMTK_WIFI_DEVICE dev)
{
    WIFI_RUN_CTX *c = &dev->Run;
    MTK_WIFI_W3_RESULT *w3 = &dev->LastResultW3;
    MTK_WIFI_W2_RESULT *w2 = &w3->w2;
    int pinmux_ok = 1;

    if (dev->W5B.StationActive != 0 ||
        dev->Run.w4.sta.io.command != NULL) {
        wf_w5b_station_reset(dev, 3u, 1);
    }
    dev->W5B.Active = 0;
    dev->W5B.BootOk = 0;
    dev->W5B.ScanAbort = 1;
    if (c->res != NULL || c->w2res != NULL) {
        (void)wf_w2_cleanup(c);
        wf_pmif_sync(c);
        pinmux_ok = wf_w3_pinmux_restore(c);
        wf_w2_free_buffers(c);
        wf_unmap_all(c);
        wf_logf("mtkwifi: W5B cleanup done cleanup=%u pinmux=%d",
                w2->cleanup_ok, pinmux_ok);
    } else {
        wf_w2_free_buffers(c);
        wf_unmap_all(c);
    }
    wf_zero(c, sizeof(*c));
    dev->W5B.ScanAbort = 0;
    dev->W5B.LastScanOk = 0;
    dev->W5B.LastScanAborted = 0;
    dev->W5B.BssCount = 0;
    dev->W5B.StationActive = 0;
    dev->W5B.LinkPhase = 0;
    dev->W5B.Authorized = 0;
    dev->W5B.DisconnectPending = 0;
    dev->W5B.DefaultKeyId = 0u;
    dev->W5B.DefaultKeySet = 0u;
    wf_w5b_free_rings(dev);
}

int mtk_wifi_core_w5b_start(void)
{
    PMTK_WIFI_DEVICE dev = g_WifiDevPtr;
    int ok;

    if (dev == NULL) return 0;
    if (dev->W5B.Active != 0 && dev->W5B.BootOk != 0) return 1;
    if (__sync_val_compare_and_swap(&dev->Busy, 0, 1) != 0) return 0;
    ok = wf_w5b_boot_core(dev);
    __sync_lock_release(&dev->Busy);
    return ok;
}

int mtk_wifi_core_w5b_scan(void)
{
    PMTK_WIFI_DEVICE dev = g_WifiDevPtr;
    int ok;

    if (dev == NULL || dev->W5B.Active == 0 || dev->W5B.BootOk == 0) {
        return 0;
    }
    if (__sync_val_compare_and_swap(&dev->Busy, 0, 1) != 0) {
        dev->W5B.LastScanOk = 0;
        dev->W5B.LastScanStage = MTK_WIFI_W3_STAGE_SCAN_WAIT;
        dev->W5B.LastScanDetail = 0xB000u;
        return 0;
    }
    ok = wf_w5b_scan_core(dev);
    __sync_lock_release(&dev->Busy);
    return ok;
}

void mtk_wifi_core_w5b_abort_scan(void)
{
    PMTK_WIFI_DEVICE dev = g_WifiDevPtr;
    if (dev != NULL && dev->W5B.Active != 0) {
        dev->W5B.ScanAbort = 1;
        wf_logf("mtkwifi: W5B scan abort requested");
    }
}

void mtk_wifi_core_w5b_clear_scan_abort(void)
{
    PMTK_WIFI_DEVICE dev = g_WifiDevPtr;
    if (dev != NULL) dev->W5B.ScanAbort = 0;
}

int mtk_wifi_core_w5b_scan_aborted(void)
{
    PMTK_WIFI_DEVICE dev = g_WifiDevPtr;
    return (dev != NULL && dev->W5B.LastScanAborted != 0) ? 1 : 0;
}

uint32_t mtk_wifi_core_w5b_bss_count(void)
{
    PMTK_WIFI_DEVICE dev = g_WifiDevPtr;
    return dev != NULL ? dev->W5B.BssCount : 0u;
}

int mtk_wifi_core_w5b_get_bss(uint32_t index,
                              MTK_WIFI_W5B_BSS_INFO *info,
                              uint8_t *body, uint32_t body_cap,
                              uint32_t *body_len_out)
{
    PMTK_WIFI_DEVICE dev = g_WifiDevPtr;
    WF_W5B_BSS *e;

    if (dev == NULL || info == NULL || index >= dev->W5B.BssCount) {
        return 0;
    }
    e = &dev->W5B.Bss[index];
    if (e->valid == 0u) return 0;
    wf_zero(info, sizeof(*info));
    wf_copy(info->bssid, e->bssid, 6u);
    info->is_probe = e->is_probe;
    info->channel = e->channel;
    info->band = e->band;
    info->rssi = e->rssi;
    info->ssid_len = e->ssid_len;
    if (e->ssid_len != 0u) wf_copy(info->ssid, e->ssid, e->ssid_len);
    info->body_len = e->body_len;
    if (body_len_out != NULL) *body_len_out = e->body_len;
    if (body_cap < e->body_len) return 0;
    if (body != NULL && e->body_len != 0u) {
        wf_copy(body, e->body, e->body_len);
    }
    return 1;
}

void mtk_wifi_core_w5b_stop(void)
{
    PMTK_WIFI_DEVICE dev = g_WifiDevPtr;
    if (dev == NULL) return;
    (void)wf_wait_busy_idle(dev);
    if (dev->W5B.Active != 0 || dev->W5B.BootOk != 0 ||
        dev->Run.res != NULL || dev->Run.w2res != NULL) {
        wf_logf("mtkwifi: W5B stop");
        wf_w5b_cleanup_hw(dev);
    }
}

/* NDIS bridge exports ------------------------------------------------ */
void mtk_wifi_core_set_ndis_hooks(void *context, MTK_WIFI_NDIS_RX_CB rx_cb,
                                  MTK_WIFI_NDIS_LINK_CB link_cb)
{
    g_NdisHookCtx = context;
    g_NdisRxCb = rx_cb;
    g_NdisLinkCb = link_cb;
    wf_logf("mtkwifi: NDIS hooks ctx=%p rx=%p link=%p",
            context, (void *)rx_cb, (void *)link_cb);
}

int mtk_wifi_core_get_mac(uint8_t mac[6])
{
    PMTK_WIFI_DEVICE dev = g_WifiDevPtr;
    const uint8_t *p = NULL;
    uint8_t *buf = NULL;
    uint32_t size = 0u;
    uint32_t i;
    uint32_t mac_any = 0u;
    int ok = 0;
    static const uint8_t template_mac[6] = { 0, 8, 0x22, 0, 0, 0 };

    if (dev == NULL || mac == NULL) return 0;
    if (dev->NvBlobValid != 0u && dev->NvBlobSize >= WF_W2_NVRAM_MIN_SIZE &&
        dev->NvBlobSize <= MTK_WIFI_NVRAM_MAX) {
        p = dev->NvBlob;
        size = dev->NvBlobSize;
    } else if (wf_w2_read_file("WIFI", WF_W2_NVRAM_MIN_SIZE,
                               MTK_WIFI_NVRAM_MAX, &buf, &size)) {
        p = buf;
    }
    if (p != NULL && size >= 10u) {
        uint32_t version = (uint32_t)p[0] | ((uint32_t)p[1] << 8);
        uint32_t peer = (uint32_t)p[2] | ((uint32_t)p[3] << 8);
        for (i = 0u; i < 6u; ++i) mac_any |= p[4u + i];
        if (version != 0xFFFFu && peer != 0xFFFFu &&
            (p[4] & 1u) == 0u && mac_any != 0u &&
            wf_w2_memcmp(p + 4u, template_mac, 6u) != 0) {
            wf_copy(mac, p + 4u, 6u);
            ok = 1;
        }
    }
    if (buf != NULL) ExFreePoolWithTag(buf, WF_W2_POOL_TAG);
    if (!ok) {
        mac[0] = 0x02u;
        mac[1] = 0x66u;
        mac[2] = 0x37u;
        mac[3] = 0x00u;
        mac[4] = 0x00u;
        mac[5] = 0x01u;
        wf_logf("mtkwifi: NDIS MAC fallback used (WIFI file unavailable)");
    } else {
        wf_logf("mtkwifi: NDIS MAC %02x:%02x:%02x:%02x:%02x:%02x",
                (uint32_t)mac[0], (uint32_t)mac[1], (uint32_t)mac[2],
                (uint32_t)mac[3], (uint32_t)mac[4], (uint32_t)mac[5]);
    }
    return ok;
}

int mtk_wifi_core_w5_link_up(void)
{
    return (g_WifiDevPtr->W5.Active != 0 && g_WifiDevPtr->W5.LinkUp != 0) ? 1 : 0;
}

int mtk_wifi_core_w5_active(void)
{
    return g_WifiDevPtr->W5.Active != 0 ? 1 : 0;
}

int mtk_wifi_core_send_frame(const uint8_t *frame, uint32_t length)
{
    PMTK_WIFI_DEVICE dev = g_WifiDevPtr;
    KIRQL irql;
    WIFI_W5_TX_SLOT *slot;
    int rc = -1;

    if (dev == NULL || frame == NULL || length < 14u || length > 1514u) {
        return -1;
    }
    if (dev->W5.Active == 0 || dev->W5.LinkUp == 0 ||
        dev->Run.w4.sta.status.phase != WF4_PHASE_RUN) {
        return -1;
    }
    irql = KeAcquireSpinLockRaiseToDpc(&dev->W5.TxLock);
    if (dev->W5.TxSlots == NULL || dev->W5.TxCount >= WF_W5_TX_SLOTS) {
        dev->W5.TxDropped++;
    } else {
        slot = &dev->W5.TxSlots[dev->W5.TxHead];
        slot->len = length;
        wf_copy(slot->data, frame, length);
        dev->W5.TxHead = (dev->W5.TxHead + 1u) % WF_W5_TX_SLOTS;
        dev->W5.TxCount++;
        dev->W5.TxQueued++;
        rc = 0;
    }
    KeReleaseSpinLock(&dev->W5.TxLock, irql);
    if (rc == 0) {
        KeSetEvent(&dev->W5.WakeEvent, 0, FALSE);
    }
    return rc;
}

static int wf_wait_busy_idle(PMTK_WIFI_DEVICE dev)
{
    uint32_t i;

    if (dev == NULL) return 1;
    /* Bounded wait for an in-flight control IOCTL (W4/W5 bring-up/cleanup)
     * before NDIS Halt/unload tears the core down concurrently. */
    for (i = 0u; i < 20000u && dev->Busy != 0; ++i) {
        KeStallExecutionProcessor(1000u);
    }
    if (dev->Busy != 0) {
        wf_logf("mtkwifi: core stop busy timeout (continuing)");
        return 0;
    }
    return 1;
}

void mtk_wifi_core_w5_stop(void)
{
    if (g_WifiDevPtr != NULL) {
        (void)wf_wait_busy_idle(g_WifiDevPtr);
        (void)wf_w5_disconnect_core(g_WifiDevPtr);
    }
}

void mtk_wifi_core_unload(void)
{
    PMTK_WIFI_DEVICE dev = g_WifiDevPtr;
    if (dev == NULL) return;
    dev->Unloading = 1;
    (void)wf_wait_busy_idle(dev);
    (void)wf_w5_disconnect_core(dev);
    mtk_wifi_core_w5b_stop();
    g_NdisHookCtx = NULL;
    g_NdisRxCb = NULL;
    g_NdisLinkCb = NULL;
    wf_logf("mtkwifi: core unload");
}

/* ------------------------------------------------------------------------- */
/* W1 run orchestration                                                       */
/* ------------------------------------------------------------------------- */
static NTSTATUS wf_run_w1(PMTK_WIFI_DEVICE dev)
{
    WIFI_RUN_CTX *c = &dev->Run;
    MTK_WIFI_W1_RESULT *r = &dev->LastResult;
    uint32_t i;
    int pass = 0;
    int cleanup_ok = 0;
    int cleanup_attempted = 0;

    wf_zero(r, sizeof(*r));
    r->version = MTK_WIFI_UAPI_VERSION;
    r->size = (uint32_t)sizeof(*r);
    for (i = 0; i < MTK_WIFI_LDO_FIELD_COUNT; ++i) {
        r->ldo_final[i] = 0xFFFFFFFFU;
    }

    wf_zero(c, sizeof(*c));
    c->res = r;
    for (i = 0; i < MTK_WIFI_LDO_FIELD_COUNT; ++i) {
        c->supplies[i] = g_supply_template[i];
    }

    wf_logf("mtkwifi: W1 start uapi=%u result_size=%u (PMIF SWINF3 only; never SWINF2)",
            r->version, r->size);

    if (!wf_map_all(c)) {
        goto finish;
    }

    if (!wf_pmif_probe(c)) {
        wf_logf("mtkwifi: W1 PMIF probe FAIL status=%u stage=%u",
                c->pbus.last_error_status, c->pbus.last_error_stage);
        goto finish;
    }

    if (!wf_power_on(c)) {
        wf_logf("mtkwifi: W1 power-on/ownership FAIL stage=%u detail=%08x",
                c->fail_stage, c->fail_detail);
        goto cleanup;
    }

    if (!wf_identify(c)) {
        wf_logf("mtkwifi: W1 identify FAIL stage=%u detail=%08x",
                c->fail_stage, c->fail_detail);
        goto cleanup;
    }

    if (!wf_d_die_cfg(c)) {
        wf_logf("mtkwifi: W1 D_DIE_CFG FAIL");
        goto cleanup;
    }
    if (!wf_conn_pos3(c)) {
        wf_logf("mtkwifi: W1 POS3 FAIL");
        goto cleanup;
    }
    if (!wf_wt_slp_adie_cfg(c)) {
        wf_logf("mtkwifi: W1 WT_SLP FAIL");
        goto cleanup;
    }
    if (!wf_adie_prep(c)) {
        wf_logf("mtkwifi: W1 ADIE prep FAIL stage=%u detail=%08x",
                c->fail_stage, c->fail_detail);
        goto cleanup;
    }
    pass = 1;

cleanup:
    if (c->pp.touched) {
        cleanup_attempted = 1;
        cleanup_ok = wf_power_cleanup(c);
        if (cleanup_ok) {
            wf_power_snapshot(c, "restored");
        } else {
            wf_power_snapshot(c, "retained");
            wf_logf("mtkwifi: W1 result=-1; cleanup uncertain, no force-off/retry; no CONN accesses");
            pass = 0;
        }
    } else {
        cleanup_ok = 1;
        r->cleanup_ok = 1;
        r->power_restore_ok = 1;
        r->protection_restored_ok = 1;
        r->ldo_restore_ok = 1;
    }

finish:
    wf_pmif_sync(c);
    if (!cleanup_attempted) {
        if (c->pp.touched) {
            /* Should not happen, but never report cleanup success if touched. */
            cleanup_ok = 0;
            r->cleanup_ok = 0;
        } else {
            r->cleanup_ok = 1;
        }
    } else {
        r->cleanup_ok = cleanup_ok ? 1U : 0U;
    }
    r->error_stage = c->fail_stage;
    r->error_detail = c->fail_detail;
    r->conn_powered_status = c->conn_powered_status;
    r->success = (pass && cleanup_ok && c->fail_stage == 0) ? 1U : 0U;

    wf_logf("mtkwifi: W1 done success=%u stage=%u detail=%08x cleanup=%u ldo_ok=%u ldo_restore=%u id=%08x efuse_valid=%u efuse=%08x/%08x/%08x/%08x conn_ip=%08x",
            r->success, r->error_stage, r->error_detail, r->cleanup_ok,
            r->ldo_ok, r->ldo_restore_ok, r->adie_id, r->efuse_valid,
            r->efuse[0], r->efuse[1], r->efuse[2], r->efuse[3],
            r->conn_ip);

    wf_unmap_all(c);
    dev->HasResult = 1;
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------------- */
/* WDM control device                                                         */
/* ------------------------------------------------------------------------- */
/* WDM control IOCTL core (shared by the NDIS control device front-end) */
int32_t mtk_wifi_core_control_ioctl(uint32_t code, void *buf,
                                    uint32_t input_len, uint32_t output_len,
                                    uint32_t *info_out)
{
    PMTK_WIFI_DEVICE dev = g_WifiDevPtr;
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG out_len = output_len;
    ULONG in_len = input_len;
    ULONG_PTR info = 0;
    if (info_out != NULL) *info_out = 0u;
    if (dev == NULL) return (int32_t)STATUS_INVALID_DEVICE_REQUEST;

    if (code == MTK_WIFI_IOCTL_RUN_W1) {
        if (buf == NULL || out_len < sizeof(MTK_WIFI_W1_RESULT)) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else if (__sync_val_compare_and_swap(&dev->Busy, 0, 1) != 0) {
            status = STATUS_DEVICE_DATA_ERROR;
        } else {
            if (dev->Unloading == 0) {
                status = wf_run_w1(dev);
            } else {
                status = STATUS_UNSUCCESSFUL;
            }
            if (NT_SUCCESS(status)) {
                wf_copy(buf, &dev->LastResult, sizeof(MTK_WIFI_W1_RESULT));
                info = sizeof(MTK_WIFI_W1_RESULT);
            }
            __sync_lock_release(&dev->Busy);
        }
    } else if (code == MTK_WIFI_IOCTL_GET_STATUS) {
        if (buf == NULL || out_len < sizeof(MTK_WIFI_W1_RESULT)) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else if (__sync_val_compare_and_swap(&dev->Busy, 0, 1) != 0) {
            status = STATUS_DEVICE_DATA_ERROR;
        } else {
            wf_copy(buf, &dev->LastResult, sizeof(MTK_WIFI_W1_RESULT));
            info = sizeof(MTK_WIFI_W1_RESULT);
            status = STATUS_SUCCESS;
            __sync_lock_release(&dev->Busy);
        }
    } else if (code == MTK_WIFI_IOCTL_RUN_W2) {
        if (buf == NULL || out_len < sizeof(MTK_WIFI_W2_RESULT)) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else if (__sync_val_compare_and_swap(&dev->Busy, 0, 1) != 0) {
            status = STATUS_DEVICE_DATA_ERROR;
        } else {
            if (dev->Unloading == 0) {
                status = wf_run_w2(dev);
            } else {
                status = STATUS_UNSUCCESSFUL;
            }
            if (NT_SUCCESS(status)) {
                wf_copy(buf, &dev->LastResultW2, sizeof(MTK_WIFI_W2_RESULT));
                info = sizeof(MTK_WIFI_W2_RESULT);
            }
            __sync_lock_release(&dev->Busy);
        }
    } else if (code == MTK_WIFI_IOCTL_GET_STATUS_W2) {
        if (buf == NULL || out_len < sizeof(MTK_WIFI_W2_RESULT)) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else if (__sync_val_compare_and_swap(&dev->Busy, 0, 1) != 0) {
            status = STATUS_DEVICE_DATA_ERROR;
        } else {
            wf_copy(buf, &dev->LastResultW2, sizeof(MTK_WIFI_W2_RESULT));
            info = sizeof(MTK_WIFI_W2_RESULT);
            status = STATUS_SUCCESS;
            __sync_lock_release(&dev->Busy);
        }
    } else if (code == MTK_WIFI_IOCTL_RUN_W3) {
        if (buf == NULL || out_len < sizeof(MTK_WIFI_W3_RESULT)) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else if (__sync_val_compare_and_swap(&dev->Busy, 0, 1) != 0) {
            status = STATUS_DEVICE_DATA_ERROR;
        } else {
            if (dev->Unloading == 0) {
                status = wf_run_w3(dev);
            } else {
                status = STATUS_UNSUCCESSFUL;
            }
            if (NT_SUCCESS(status)) {
                wf_copy(buf, &dev->LastResultW3, sizeof(MTK_WIFI_W3_RESULT));
                info = sizeof(MTK_WIFI_W3_RESULT);
            }
            __sync_lock_release(&dev->Busy);
        }
    } else if (code == MTK_WIFI_IOCTL_GET_STATUS_W3) {
        if (buf == NULL || out_len < sizeof(MTK_WIFI_W3_RESULT)) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else if (__sync_val_compare_and_swap(&dev->Busy, 0, 1) != 0) {
            status = STATUS_DEVICE_DATA_ERROR;
        } else {
            wf_copy(buf, &dev->LastResultW3, sizeof(MTK_WIFI_W3_RESULT));
            info = sizeof(MTK_WIFI_W3_RESULT);
            status = STATUS_SUCCESS;
            __sync_lock_release(&dev->Busy);
        }
    } else if (code == MTK_WIFI_IOCTL_RUN_W4) {
        if (buf == NULL || in_len < sizeof(MTK_WIFI_W4_REQUEST) ||
            out_len < sizeof(MTK_WIFI_W4_RESULT)) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else if (__sync_val_compare_and_swap(&dev->Busy, 0, 1) != 0) {
            status = STATUS_DEVICE_DATA_ERROR;
        } else {
            MTK_WIFI_W4_REQUEST req;
            wf_copy(&req, buf, sizeof(req));
            wf_w4_secure_zero(buf, in_len);
            if (req.version != MTK_WIFI_W4_UAPI_VERSION ||
                req.size != sizeof(MTK_WIFI_W4_REQUEST) ||
                req.flags != 0u || req.ssid_len == 0u ||
                req.ssid_len > MTK_WIFI_W4_SSID_MAX ||
                !(req.psk_len == 0u ||
                  (req.psk_len >= 8u && req.psk_len <= MTK_WIFI_W4_PSK_MAX)) ||
                req.channel > 177u) {
                status = STATUS_INVALID_PARAMETER;
                wf_logf("mtkwifi: W4 invalid request version=%u size=%u flags=%u ssid_len=%u psk_len=%u channel=%u",
                        req.version, req.size, req.flags, req.ssid_len,
                        req.psk_len, req.channel);
            } else if (dev->Unloading != 0) {
                status = STATUS_UNSUCCESSFUL;
            } else {
                status = wf_run_w4(dev, &req);
            }
            wf_w4_secure_zero(&req, sizeof(req));
            if (NT_SUCCESS(status)) {
                wf_copy(buf, &dev->LastResultW4,
                        sizeof(MTK_WIFI_W4_RESULT));
                info = sizeof(MTK_WIFI_W4_RESULT);
            }
            __sync_lock_release(&dev->Busy);
        }
    } else if (code == MTK_WIFI_IOCTL_GET_STATUS_W4) {
        if (buf == NULL || out_len < sizeof(MTK_WIFI_W4_RESULT)) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else if (__sync_val_compare_and_swap(&dev->Busy, 0, 1) != 0) {
            status = STATUS_DEVICE_DATA_ERROR;
        } else {
            wf_copy(buf, &dev->LastResultW4, sizeof(MTK_WIFI_W4_RESULT));
            info = sizeof(MTK_WIFI_W4_RESULT);
            status = STATUS_SUCCESS;
            __sync_lock_release(&dev->Busy);
        }
    } else if (code == MTK_WIFI_IOCTL_CONNECT_W5) {
        if (buf == NULL || in_len < sizeof(MTK_WIFI_W4_REQUEST) ||
            out_len < sizeof(MTK_WIFI_W5_RESULT)) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else if (__sync_val_compare_and_swap(&dev->Busy, 0, 1) != 0) {
            status = STATUS_DEVICE_DATA_ERROR;
        } else {
            MTK_WIFI_W4_REQUEST req;
            MTK_WIFI_W5_RESULT res;
            wf_copy(&req, buf, sizeof(req));
            wf_w4_secure_zero(buf, in_len);
            if (req.version != MTK_WIFI_W4_UAPI_VERSION ||
                req.size != sizeof(MTK_WIFI_W4_REQUEST) ||
                req.flags != 0u || req.ssid_len == 0u ||
                req.ssid_len > MTK_WIFI_W4_SSID_MAX ||
                !(req.psk_len == 0u ||
                  (req.psk_len >= 8u && req.psk_len <= MTK_WIFI_W4_PSK_MAX)) ||
                req.channel > 177u) {
                status = STATUS_INVALID_PARAMETER;
                wf_logf("mtkwifi: W5 invalid request version=%u size=%u flags=%u ssid_len=%u psk_len=%u channel=%u",
                        req.version, req.size, req.flags, req.ssid_len,
                        req.psk_len, req.channel);
            } else if (dev->Unloading != 0) {
                status = STATUS_UNSUCCESSFUL;
            } else {
                status = wf_w5_connect_core(dev, &req);
            }
            wf_w4_secure_zero(&req, sizeof(req));
            if (NT_SUCCESS(status)) {
                wf_w5_snapshot(dev, &res);
                wf_copy(buf, &res, sizeof(res));
                info = sizeof(res);
            }
            __sync_lock_release(&dev->Busy);
        }
    } else if (code == MTK_WIFI_IOCTL_DISCONNECT_W5) {
        if (buf != NULL && out_len != 0u && out_len < sizeof(MTK_WIFI_W5_RESULT)) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else if (__sync_val_compare_and_swap(&dev->Busy, 0, 1) != 0) {
            status = STATUS_DEVICE_DATA_ERROR;
        } else {
            MTK_WIFI_W5_RESULT res;
            status = wf_w5_disconnect_core(dev);
            if (NT_SUCCESS(status)) {
                wf_w5_snapshot(dev, &res);
                if (buf != NULL && out_len >= sizeof(res)) {
                    wf_copy(buf, &res, sizeof(res));
                    info = sizeof(res);
                } else {
                    info = 0u;
                }
            }
            __sync_lock_release(&dev->Busy);
        }
    } else if (code == MTK_WIFI_IOCTL_GET_STATUS_W5) {
        if (buf == NULL || out_len < sizeof(MTK_WIFI_W5_RESULT)) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else if (__sync_val_compare_and_swap(&dev->Busy, 0, 1) != 0) {
            status = STATUS_DEVICE_DATA_ERROR;
        } else {
            MTK_WIFI_W5_RESULT res;
            wf_w5_snapshot(dev, &res);
            wf_copy(buf, &res, sizeof(res));
            info = sizeof(res);
            status = STATUS_SUCCESS;
            __sync_lock_release(&dev->Busy);
        }
    } else if (code == MTK_WIFI_IOCTL_SET_W3_FEM) {
        if (buf == NULL || in_len < sizeof(uint32_t)) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else if (__sync_val_compare_and_swap(&dev->Busy, 0, 1) != 0) {
            status = STATUS_DEVICE_DATA_ERROR;
        } else {
            uint32_t profile = 0;
            wf_copy(&profile, buf, sizeof(profile));
            if (profile > MTK_WIFI_W3_FEM_MAX_PROFILE) {
                status = STATUS_INVALID_PARAMETER;
            } else {
                dev->W3FemProfile = profile;
                status = STATUS_SUCCESS;
            }
            __sync_lock_release(&dev->Busy);
        }
    } else if (code == MTK_WIFI_IOCTL_SET_NVRAM) {
        if (buf == NULL || in_len < sizeof(MTK_WIFI_NVRAM_BLOB)) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else if (__sync_val_compare_and_swap(&dev->Busy, 0, 1) != 0) {
            status = STATUS_DEVICE_DATA_ERROR;
        } else {
            MTK_WIFI_NVRAM_BLOB *blob = (MTK_WIFI_NVRAM_BLOB *)buf;
            if (blob->version != MTK_WIFI_W2_UAPI_VERSION) {
                status = STATUS_INVALID_PARAMETER;
            } else if (blob->size == 0u) {
                dev->NvBlobValid = 0;
                dev->NvBlobSize = 0;
                status = STATUS_SUCCESS;
            } else if (blob->size < WF_W2_NVRAM_MIN_SIZE ||
                       blob->size > MTK_WIFI_NVRAM_MAX) {
                status = STATUS_INVALID_PARAMETER;
            } else {
                wf_copy(dev->NvBlob, blob->data, blob->size);
                dev->NvBlobSize = blob->size;
                dev->NvBlobValid = 1;
                status = STATUS_SUCCESS;
            }
            __sync_lock_release(&dev->Busy);
        }
    }

    if (info_out != NULL) *info_out = (uint32_t)info;
    return (int32_t)status;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    PMTK_WIFI_DEVICE dev = g_WifiDevPtr;
    int32_t status;

    wf_zero(dev, sizeof(*dev));
    dev->W3FemProfile = MTK_WIFI_W3_FEM_DEFAULT;
    KeInitializeSpinLock(&dev->W5.TxLock);
    KeInitializeSpinLock(&dev->W5B.DataLock);
    KeInitializeEvent(&dev->W5.WakeEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&dev->W5.ExitEvent, NotificationEvent, FALSE);

    wf_logf("mtkwifi: DriverEntry core W5 device=\\Device\\MtkWifi0 uapi=%u w1_size=%u w2_size=%u w3_size=%u w4_size=%u w5_size=%u",
            MTK_WIFI_UAPI_VERSION, (uint32_t)sizeof(MTK_WIFI_W1_RESULT),
            (uint32_t)sizeof(MTK_WIFI_W2_RESULT),
            (uint32_t)sizeof(MTK_WIFI_W3_RESULT),
            (uint32_t)sizeof(MTK_WIFI_W4_RESULT),
            (uint32_t)sizeof(MTK_WIFI_W5_RESULT));

    status = mtk_wifi_ndis_driver_init(DriverObject, RegistryPath);
    if (status < 0) {
        wf_logf("mtkwifi: NDIS bridge init failed status=%08x", (uint32_t)status);
        return (NTSTATUS)status;
    }
    return STATUS_SUCCESS;
}
