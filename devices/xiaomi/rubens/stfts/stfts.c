/*
 * STMicroelectronics FingerTip S (SALIXP / FTM5) SPI2 WDM HID Multi-Touch Miniport (stfts.sys)
 * Matches ACPI\STFT0001 on Redmi K50 (rubens / MediaTek MT6895).
 *
 * Hardware resources from DSDT TCH0:
 *   BAR 0: SPI2       @ 0x11012000 (mediatek,mt6983-spi / IPM, Mode 0, 4-wire)
 *   BAR 1: PIO        @ 0x10005000 (SPI2=GPIO109..112, DVDD=GPIO118, RST=GPIO3, IRQ=GPIO135 active-low)
 *   BAR 2: PERICFG_AO @ 0x11036000 (SPI2 clock gate = +0x3C bit 19)
 *   AVDD:  MT6368_VTP (3.3V regulator-boot-on)
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include "win_wdm.h"

/* ---- HIDClass ABI definitions ---- */

#define HID_REVISION 1

typedef struct _HID_MINIDRIVER_REGISTRATION {
    ULONG           Revision;
    PDRIVER_OBJECT  DriverObject;
    PUNICODE_STRING RegistryPath;
    ULONG           DeviceExtensionSize;
    BOOLEAN         DevicesArePolled;
    UCHAR           Reserved[3];
} HID_MINIDRIVER_REGISTRATION, *PHID_MINIDRIVER_REGISTRATION;

typedef struct _HID_DEVICE_EXTENSION {
    PDEVICE_OBJECT  PhysicalDeviceObject;
    PDEVICE_OBJECT  NextDeviceObject;
    PVOID           MiniDeviceExtension;
} HID_DEVICE_EXTENSION, *PHID_DEVICE_EXTENSION;

typedef struct _HID_DEVICE_ATTRIBUTES {
    ULONG   Size;
    USHORT  VendorID;
    USHORT  ProductID;
    USHORT  VersionNumber;
    USHORT  Reserved[11];
} HID_DEVICE_ATTRIBUTES, *PHID_DEVICE_ATTRIBUTES;

#pragma pack(push, 1)
typedef struct _HID_DESCRIPTOR {
    UCHAR   bLength;
    UCHAR   bDescriptorType;
    USHORT  bcdHID;
    UCHAR   bCountry;
    UCHAR   bNumDescriptors;
    struct {
        UCHAR   bReportType;
        USHORT  wReportLength;
    } DescriptorList[1];
} HID_DESCRIPTOR, *PHID_DESCRIPTOR;

typedef struct _HID_XFER_PACKET {
    PUCHAR  reportBuffer;
    ULONG   reportBufferLen;
    UCHAR   reportId;
} HID_XFER_PACKET, *PHID_XFER_PACKET;
#pragma pack(pop)

#define HID_HID_DESCRIPTOR_TYPE         0x21
#define HID_REPORT_DESCRIPTOR_TYPE      0x22

#define IOCTL_HID_GET_DEVICE_DESCRIPTOR 0x000B0003u
#define IOCTL_HID_GET_REPORT_DESCRIPTOR 0x000B0007u
#define IOCTL_HID_READ_REPORT           0x000B000Bu
#define IOCTL_HID_WRITE_REPORT          0x000B000Fu
#define IOCTL_HID_GET_STRING            0x000B0013u
#define IOCTL_HID_ACTIVATE_DEVICE       0x000B001Fu
#define IOCTL_HID_DEACTIVATE_DEVICE     0x000B0023u
#define IOCTL_HID_GET_DEVICE_ATTRIBUTES 0x000B0027u
#define IOCTL_HID_GET_FEATURE           0x000B0192u
#define IOCTL_HID_SET_FEATURE           0x000B0191u

DECLSPEC_IMPORT NTSTATUS HidRegisterMinidriver(PHID_MINIDRIVER_REGISTRATION Registration);

/* ---- MT6895 SPI2 (mt6983-spi / IPM) & PIO Registers ---- */

#define SPI_CFG0_REG            0x0000
#define SPI_CFG1_REG            0x0004
#define SPI_TX_DATA_REG         0x0010
#define SPI_RX_DATA_REG         0x0014
#define SPI_CMD_REG             0x0018
#define SPI_STATUS0_REG         0x001C
#define SPI_PAD_SEL_REG         0x0024
#define SPI_CFG2_REG            0x0028
#define SPI_CFG3_IPM_REG        0x0040

#define SPI_CMD_ACT             (1u << 0)
#define SPI_CMD_RESUME          (1u << 1)
#define SPI_CMD_RST             (1u << 2)
#define SPI_CMD_PAUSE_EN        (1u << 4)
#define SPI_CMD_SAMPLE_SEL      (1u << 6)
#define SPI_CMD_CPHA            (1u << 8)
#define SPI_CMD_CPOL            (1u << 9)
#define SPI_CMD_TXMSBF          (1u << 12)
#define SPI_CMD_RXMSBF          (1u << 13)
#define SPI_CMD_IPM_NONIDLE     (1u << 19)

#define SPI_MAX_FIFO            32u

#define PIO_DIR_SET(p)          (0x0004u + ((p) / 32u) * 0x10u)
#define PIO_DIR_CLR(p)          (0x0008u + ((p) / 32u) * 0x10u)
#define PIO_DOUT_SET(p)         (0x0104u + ((p) / 32u) * 0x10u)
#define PIO_DOUT_CLR(p)         (0x0108u + ((p) / 32u) * 0x10u)
#define PIO_DIN(p)              (0x0200u + ((p) / 32u) * 0x10u)
#define PIO_MODE(p)             (0x0300u + ((p) / 8u)  * 0x10u)
#define PIO_MODE_SHIFT(p)       (((p) % 8u) * 4u)

/* Redmi K50 (rubens) touch GPIOs from xiaomi_rubens_mt6895_touch.dtsi */
#define FTS_IRQ_GPIO            135u
#define FTS_RST_GPIO            3u
#define FTS_DVDD_GPIO           118u

#define PERICFG_AO_SPI_GATE     0x003Cu
#define PERICFG_SPI2_BIT        (1u << 19)

/* ---- ST FingerTip S (SALIXP) SPI Protocol ---- */

#define FTS_DCHIP_ID_0          0x36u
#define FTS_DCHIP_ID_1          0x40u

#define FTS_CMD_HW_REG_W        0xFAu
#define FTS_CMD_HW_REG_R        0xFBu
#define FTS_CMD_SCAN_MODE       0xA0u
#define FTS_CMD_SYSTEM          0xA4u
#define FTS_FIFO_CMD_READALL    0x87u

#define FTS_ADDR_DCHIP_ID       0x20000000u
#define FTS_ADDR_IER            0x20000029u
#define FTS_ADDR_ICR            0x2000002Du
#define FTS_ADDR_GPIO_DIR       0x20000032u
#define FTS_ADDR_GPIO_PULLUP    0x20000034u
#define FTS_ADDR_GPIO_CFG0      0x2000003Du
#define FTS_ADDR_GPIO_CFG3      0x2000003Eu /* SALIXP uses REG3 (0x3E), not REG2 (0x3F) */

#define FTS_EVT_NOEVENT         0x00u
#define FTS_EVT_CTRL_READY      0x03u
#define FTS_EVT_ENTER_POINT     0x13u
#define FTS_EVT_MOTION_POINT    0x23u
#define FTS_EVT_LEAVE_POINT     0x33u

#define FTS_MAX_SLOTS           10u
#define FTS_X_MAX               14399u  /* 0x383F (super-res 14400) */
#define FTS_Y_MAX               31999u  /* 0x7CFF (super-res 32000) */

/* ---- Windows Multi-Touch HID Report Descriptor (5 contacts, 14400x32000) ---- */

#define MAX_CONTACTS            5
#define REPORT_ID_TOUCH         1
#define REPORT_ID_MAX_CONTACTS  2

#define FINGER_COLLECTION \
    0x09, 0x22,       /* Usage (Finger) */ \
    0xA1, 0x02,       /* Collection (Logical) */ \
    0x09, 0x42,       /*   Usage (Tip Switch) */ \
    0x09, 0x32,       /*   Usage (In Range) */ \
    0x15, 0x00,       /*   Logical Minimum (0) */ \
    0x25, 0x01,       /*   Logical Maximum (1) */ \
    0x75, 0x01,       /*   Report Size (1) */ \
    0x95, 0x02,       /*   Report Count (2) */ \
    0x81, 0x02,       /*   Input (Data, Var, Abs) */ \
    0x75, 0x06,       /*   Report Size (6) - padding */ \
    0x95, 0x01,       /*   Report Count (1) */ \
    0x81, 0x03,       /*   Input (Const, Var, Abs) */ \
    0x75, 0x08,       /*   Report Size (8) */ \
    0x09, 0x51,       /*   Usage (Contact Identifier) */ \
    0x25, 0x7F,       /*   Logical Maximum (127) */ \
    0x95, 0x01,       /*   Report Count (1) */ \
    0x81, 0x02,       /*   Input (Data, Var, Abs) */ \
    0x05, 0x01,       /*   Usage Page (Generic Desktop) */ \
    0x26, 0x3F, 0x38, /*   Logical Maximum (14399) */ \
    0x75, 0x10,       /*   Report Size (16) */ \
    0x09, 0x30,       /*   Usage (X) */ \
    0x81, 0x02,       /*   Input (Data, Var, Abs) */ \
    0x26, 0xFF, 0x7C, /*   Logical Maximum (31999) */ \
    0x09, 0x31,       /*   Usage (Y) */ \
    0x81, 0x02,       /*   Input (Data, Var, Abs) */ \
    0x05, 0x0D,       /*   Usage Page (Digitizer) */ \
    0xC0              /* End Collection */

static const UCHAR g_HidReportDescriptor[] = {
    0x05, 0x0D,       /* Usage Page (Digitizer) */
    0x09, 0x04,       /* Usage (Touch Screen) */
    0xA1, 0x01,       /* Collection (Application) */
    0x85, REPORT_ID_TOUCH,
    FINGER_COLLECTION,
    FINGER_COLLECTION,
    FINGER_COLLECTION,
    FINGER_COLLECTION,
    FINGER_COLLECTION,
    0x05, 0x0D,       /* Usage Page (Digitizer) */
    0x09, 0x54,       /* Usage (Contact Count) */
    0x15, 0x00,       /* Logical Minimum (0) */
    0x25, MAX_CONTACTS,
    0x75, 0x08,       /* Report Size (8) */
    0x95, 0x01,       /* Report Count (1) */
    0x81, 0x02,       /* Input (Data, Var, Abs) */
    0x85, REPORT_ID_MAX_CONTACTS,
    0x09, 0x55,       /* Usage (Contact Count Maximum) */
    0x25, MAX_CONTACTS,
    0xB1, 0x02,       /* Feature (Data, Var, Abs) */
    0xC0              /* End Collection */
};

#pragma pack(push, 1)
typedef struct _TOUCH_CONTACT_HID {
    UCHAR  Flags;     /* bit0 = TipSwitch, bit1 = InRange */
    UCHAR  ContactId;
    USHORT X;
    USHORT Y;
} TOUCH_CONTACT_HID;

typedef struct _TOUCH_INPUT_REPORT {
    UCHAR             ReportId;
    TOUCH_CONTACT_HID Contacts[MAX_CONTACTS];
    UCHAR             ContactCount;
} TOUCH_INPUT_REPORT; /* 1 + 5*6 + 1 = 32 bytes */
#pragma pack(pop)

typedef struct _FTS_SLOT {
    BOOLEAN Active;
    USHORT  X;
    USHORT  Y;
} FTS_SLOT;

typedef struct _STFTS_DEV_EXT {
    volatile void     *SpiBase;
    volatile void     *PioBase;
    volatile void     *PeriBase;
    SIZE_T             SpiLen;
    SIZE_T             PioLen;
    SIZE_T             PeriLen;
    KSPIN_LOCK         Lock;
    PIRP               PendingReadIrp;
    KEVENT             StopEvent;
    PVOID              WorkerThread;
    BOOLEAN            Started;
    BOOLEAN            PrevTouched;
    BOOLEAN            SuperRes;
    uint32_t           SpiCmdFlags;
    FTS_SLOT           Slots[FTS_MAX_SLOTS];
    TOUCH_INPUT_REPORT LastReport;
    BOOLEAN            HasBufferedReport;
} STFTS_DEV_EXT;

static void zero_mem(void *dst, size_t n) {
    uint8_t *p = (uint8_t *)dst;
    while (n--) *p++ = 0;
}

static void copy_mem(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
}

static void sleep_ms(ULONG ms) {
    LARGE_INTEGER interval;
    interval.QuadPart = -(LONGLONG)ms * 10000LL;
    KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

/* ---- MT6895 SPI2 Polled FIFO Transfer ---- */

static void MtkGpioSetMode(volatile void *pio, uint32_t pin, uint32_t mode)
{
    uint32_t reg = PIO_MODE(pin);
    uint32_t shift = PIO_MODE_SHIFT(pin);
    uint32_t val = mmio_read32(pio, reg);
    val = (val & ~(0xFu << shift)) | ((mode & 0xFu) << shift);
    mmio_write32(pio, reg, val);
}

static void MtkSpiInit(STFTS_DEV_EXT *ext)
{
    volatile void *base = ext->SpiBase;

    if (ext->PioBase) {
        /* SPI2_A pins: GPIO109=MI, GPIO110=CSB, GPIO111=MO, GPIO112=CLK -> FUNC 1 */
        MtkGpioSetMode(ext->PioBase, 109, 1);
        MtkGpioSetMode(ext->PioBase, 110, 1);
        MtkGpioSetMode(ext->PioBase, 111, 1);
        MtkGpioSetMode(ext->PioBase, 112, 1);

        /* Enable 1.8V DVDD via GPIO118 output-high */
        MtkGpioSetMode(ext->PioBase, FTS_DVDD_GPIO, 0);
        mmio_write32(ext->PioBase, PIO_DIR_SET(FTS_DVDD_GPIO), 1u << (FTS_DVDD_GPIO % 32u));
        mmio_write32(ext->PioBase, PIO_DOUT_SET(FTS_DVDD_GPIO), 1u << (FTS_DVDD_GPIO % 32u));

        /* RST (GPIO3) output, IRQ (GPIO135) input */
        MtkGpioSetMode(ext->PioBase, FTS_RST_GPIO, 0);
        mmio_write32(ext->PioBase, PIO_DIR_SET(FTS_RST_GPIO), 1u << (FTS_RST_GPIO % 32u));
        MtkGpioSetMode(ext->PioBase, FTS_IRQ_GPIO, 0);
        mmio_write32(ext->PioBase, PIO_DIR_CLR(FTS_IRQ_GPIO), 1u << (FTS_IRQ_GPIO % 32u));
    }

    /* Ungate SPI2 clock in PERICFG_AO (0 = enabled) */
    if (ext->PeriBase) {
        uint32_t gate = mmio_read32(ext->PeriBase, PERICFG_AO_SPI_GATE);
        mmio_write32(ext->PeriBase, PERICFG_AO_SPI_GATE, gate & ~PERICFG_SPI2_BIT);
    }

    /* Reset SPI2 controller */
    mmio_write32(base, SPI_CMD_REG, SPI_CMD_RST);
    KeStallExecutionProcessor(10);
    mmio_write32(base, SPI_CMD_REG, 0);

    mmio_write32(base, SPI_PAD_SEL_REG, 0);
    mmio_write32(base, SPI_CFG3_IPM_REG, 0);

    /* MT6895 SPI2 parent clock is UNIVPLL_D6_D2 (208 MHz).
     * div=208 -> sck_high=103, sck_low=103 gives 1.0 MHz (matches Android dmesg
     * max_speed=1000000), or 125 kHz if running on 26 MHz fallback. */
    mmio_write32(base, SPI_CFG2_REG, (103u << 16) | 103u);
    /* Match Android st_spi_ctrdata: (cs_setuptime-1)<<16 | (cs_holdtime-1) */
    mmio_write32(base, SPI_CFG0_REG, (299u << 16) | 29u);
}

static void MtkSpiCsReset(STFTS_DEV_EXT *ext)
{
    mmio_write32(ext->SpiBase, SPI_CMD_REG, SPI_CMD_RST | ext->SpiCmdFlags);
    KeStallExecutionProcessor(5);
    mmio_write32(ext->SpiBase, SPI_CMD_REG, ext->SpiCmdFlags);
}

static BOOLEAN MtkSpiXfer(STFTS_DEV_EXT *ext, const uint8_t *tx, uint8_t *rx, uint32_t len)
{
    volatile void *base = ext->SpiBase;
    if (len == 0) return TRUE;

    uint32_t offset = 0;
    BOOLEAN first = TRUE;

    while (offset < len) {
        uint32_t chunk = len - offset;
        if (chunk > SPI_MAX_FIFO) chunk = SPI_MAX_FIFO;
        BOOLEAN last = (offset + chunk >= len);

        uint32_t cfg1 = ((chunk - 1u) << 16) | (0u << 8) | 0x20u;
        mmio_write32(base, SPI_CFG1_REG, cfg1);

        uint32_t words = (chunk + 3u) / 4u;
        for (uint32_t w = 0; w < words; w++) {
            uint32_t val = 0xFFFFFFFFu;
            if (tx) {
                val = 0;
                for (uint32_t b = 0; b < 4; b++) {
                    uint32_t idx = offset + w * 4 + b;
                    if (idx < offset + chunk) {
                        val |= ((uint32_t)tx[idx]) << (b * 8);
                    }
                }
            }
            mmio_write32(base, SPI_TX_DATA_REG, val);
        }

        uint32_t cmd = SPI_CMD_TXMSBF | SPI_CMD_RXMSBF | SPI_CMD_IPM_NONIDLE | ext->SpiCmdFlags;
        if (!last) cmd |= SPI_CMD_PAUSE_EN;
        cmd |= first ? SPI_CMD_ACT : SPI_CMD_RESUME;
        mmio_write32(base, SPI_CMD_REG, cmd);

        uint32_t timeout = 5000;
        uint32_t st = 0;
        while (timeout--) {
            st = mmio_read32(base, SPI_STATUS0_REG);
            if (st & 0x3u) break;
            KeStallExecutionProcessor(2);
        }
        if ((st & 0x3u) == 0) {
            MtkSpiCsReset(ext);
            return FALSE;
        }

        for (uint32_t w = 0; w < words; w++) {
            uint32_t val = mmio_read32(base, SPI_RX_DATA_REG);
            if (rx) {
                for (uint32_t b = 0; b < 4; b++) {
                    uint32_t idx = offset + w * 4 + b;
                    if (idx < offset + chunk) {
                        rx[idx] = (uint8_t)(val >> (b * 8));
                    }
                }
            }
        }

        offset += chunk;
        first = FALSE;
    }

    MtkSpiCsReset(ext);
    KeStallExecutionProcessor(15);
    return TRUE;
}

/* ---- ST FingerTip S Helpers ---- */

static BOOLEAN FtsIrqAsserted(STFTS_DEV_EXT *ext)
{
    uint32_t din = mmio_read32(ext->PioBase, PIO_DIN(FTS_IRQ_GPIO));
    return ((din & (1u << (FTS_IRQ_GPIO % 32u))) == 0);
}

static void FtsHwReset(STFTS_DEV_EXT *ext)
{
    if (!ext->PioBase) return;
    mmio_write32(ext->PioBase, PIO_DOUT_CLR(FTS_RST_GPIO), 1u << (FTS_RST_GPIO % 32u));
    sleep_ms(15);
    mmio_write32(ext->PioBase, PIO_DOUT_SET(FTS_RST_GPIO), 1u << (FTS_RST_GPIO % 32u));
    sleep_ms(80);
}

static BOOLEAN FtsWriteHwReg(STFTS_DEV_EXT *ext, uint32_t addr, uint8_t val)
{
    uint8_t tx[6];
    tx[0] = FTS_CMD_HW_REG_W;
    tx[1] = (uint8_t)((addr >> 24) & 0xFFu);
    tx[2] = (uint8_t)((addr >> 16) & 0xFFu);
    tx[3] = (uint8_t)((addr >> 8)  & 0xFFu);
    tx[4] = (uint8_t)(addr & 0xFFu);
    tx[5] = val;
    return MtkSpiXfer(ext, tx, NULL, 6);
}

static BOOLEAN FtsReadHwReg(STFTS_DEV_EXT *ext, uint32_t addr, uint8_t *out, uint32_t len)
{
    uint8_t tx[24], rx[24];
    if (len + 6u > sizeof(tx)) return FALSE;
    for (uint32_t i = 0; i < len + 6u; i++) tx[i] = 0xFFu;
    tx[0] = FTS_CMD_HW_REG_R;
    tx[1] = (uint8_t)((addr >> 24) & 0xFFu);
    tx[2] = (uint8_t)((addr >> 16) & 0xFFu);
    tx[3] = (uint8_t)((addr >> 8)  & 0xFFu);
    tx[4] = (uint8_t)(addr & 0xFFu);
    /* tx[5] = dummy byte */
    if (!MtkSpiXfer(ext, tx, rx, len + 6u)) return FALSE;
    copy_mem(out, &rx[6], len);
    return TRUE;
}

static BOOLEAN FtsReadFifoOne(STFTS_DEV_EXT *ext, uint8_t evt[8])
{
    uint8_t tx[10], rx[10];
    tx[0] = FTS_FIFO_CMD_READALL;
    for (int i = 1; i < 10; i++) tx[i] = 0xFFu;
    if (!MtkSpiXfer(ext, tx, rx, 10)) return FALSE;
    copy_mem(evt, &rx[2], 8);
    return TRUE;
}

static BOOLEAN FtsSendScanMode(STFTS_DEV_EXT *ext, uint8_t mode, uint8_t settings)
{
    uint8_t tx[3] = { FTS_CMD_SCAN_MODE, mode, settings };
    return MtkSpiXfer(ext, tx, NULL, 3);
}

static void FtsEnableSpi4(STFTS_DEV_EXT *ext)
{
    /* Exact SALIXP 4-wire switch sequence from fts_spi4_mode_set() */
    FtsWriteHwReg(ext, FTS_ADDR_GPIO_DIR, 0x10u);
    FtsWriteHwReg(ext, FTS_ADDR_GPIO_PULLUP, 0x02u);
    FtsWriteHwReg(ext, FTS_ADDR_GPIO_CFG3, 0x07u);
    FtsWriteHwReg(ext, FTS_ADDR_GPIO_CFG0, 0x30u);
    FtsWriteHwReg(ext, FTS_ADDR_ICR, 0x02u);
    sleep_ms(10);
}

static void FtsDeliverReport(STFTS_DEV_EXT *ext, const TOUCH_INPUT_REPORT *rep)
{
    KIRQL irql;
    PIRP irp = NULL;

    KeAcquireSpinLock(&ext->Lock, &irql);
    if (ext->PendingReadIrp != NULL) {
        irp = ext->PendingReadIrp;
        ext->PendingReadIrp = NULL;
    } else {
        ext->LastReport = *rep;
        ext->HasBufferedReport = TRUE;
    }
    KeReleaseSpinLock(&ext->Lock, irql);

    if (irp) {
        PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
        ULONG outLen = sp->Parameters.DeviceIoControl.OutputBufferLength;
        if (outLen >= sizeof(TOUCH_INPUT_REPORT) && irp->UserBuffer) {
            copy_mem(irp->UserBuffer, rep, sizeof(TOUCH_INPUT_REPORT));
            irp->IoStatus.Status = STATUS_SUCCESS;
            irp->IoStatus.Information = sizeof(TOUCH_INPUT_REPORT);
        } else {
            irp->IoStatus.Status = STATUS_BUFFER_TOO_SMALL;
            irp->IoStatus.Information = 0;
        }
        IoCompleteRequest(irp, IO_NO_INCREMENT);
    }
}

static void FtsEmitCurrentSlots(STFTS_DEV_EXT *ext)
{
    TOUCH_INPUT_REPORT rep;
    zero_mem(&rep, sizeof(rep));
    rep.ReportId = REPORT_ID_TOUCH;

    UCHAR active = 0;
    for (uint32_t i = 0; i < FTS_MAX_SLOTS && active < MAX_CONTACTS; i++) {
        if (!ext->Slots[i].Active) continue;
        rep.Contacts[active].Flags = 0x03u; /* TipSwitch | InRange */
        rep.Contacts[active].ContactId = (UCHAR)i;
        rep.Contacts[active].X = ext->Slots[i].X;
        rep.Contacts[active].Y = ext->Slots[i].Y;
        active++;
    }

    rep.ContactCount = active;
    if (active > 0 || ext->PrevTouched) {
        ext->PrevTouched = (active > 0);
        FtsDeliverReport(ext, &rep);
    }
}

static void FtsInitChip(STFTS_DEV_EXT *ext)
{
    ext->SuperRes = TRUE;
    ext->SpiCmdFlags = 0; /* SPI_MODE_0 */

    MtkSpiInit(ext);
    sleep_ms(10);
    FtsHwReset(ext);

    uint8_t id[2] = { 0, 0 };
    uint32_t modes[3] = { 0u, SPI_CMD_SAMPLE_SEL, SPI_CMD_CPHA };
    BOOLEAN id_ok = FALSE;

    for (int m = 0; m < 3 && !id_ok; m++) {
        ext->SpiCmdFlags = modes[m];
        MtkSpiCsReset(ext);
        /* First try reading directly (flash firmware enables SPI4 on boot);
         * if that does not return 0x3640, send the manual SALIXP SPI4 switch sequence. */
        for (int pass = 0; pass < 2 && !id_ok; pass++) {
            if (pass == 1) {
                FtsEnableSpi4(ext);
            }
            for (int r = 0; r < 3; r++) {
                sleep_ms(10);
                if (FtsReadHwReg(ext, FTS_ADDR_DCHIP_ID, id, 2)) {
                    if (id[0] == FTS_DCHIP_ID_0 && id[1] == FTS_DCHIP_ID_1) {
                        id_ok = TRUE;
                        break;
                    }
                }
            }
        }
    }

    /* Drain boot events looking for EVT_ID_CONTROLLER_READY (0x03) */
    uint8_t evt[8];
    uint8_t ready_seen = 0;
    for (int i = 0; i < 32; i++) {
        zero_mem(evt, sizeof(evt));
        if (!FtsReadFifoOne(ext, evt)) break;
        if (evt[0] == FTS_EVT_CTRL_READY) {
            ready_seen = 1;
            break;
        }
        if (evt[0] == FTS_EVT_NOEVENT || evt[0] == 0xFFu) {
            sleep_ms(5);
        }
    }

    /* Enable Active Multi-Touch scanning and IC interrupt output */
    FtsSendScanMode(ext, 0x00u, 0x00u); /* Sense Off */
    sleep_ms(20);
    FtsSendScanMode(ext, 0x00u, 0x01u); /* Active Multi-Touch On */
    sleep_ms(20);
    FtsWriteHwReg(ext, FTS_ADDR_IER, 0x41u); /* IER_ENABLE */

    DbgPrint("stfts: id=0x%02x%02x ok=%u cmd=0x%x rdy=%u irq=%u\n",
             id[0], id[1], id_ok ? 1u : 0u, ext->SpiCmdFlags, ready_seen,
             FtsIrqAsserted(ext) ? 1u : 0u);
}

static VOID FtsWorkerThread(PVOID Context)
{
    STFTS_DEV_EXT *ext = (STFTS_DEV_EXT *)Context;
    FtsInitChip(ext);

    LARGE_INTEGER pollWait;
    pollWait.QuadPart = -40000LL; /* 4 ms (~250 Hz polling) */

    while (KeWaitForSingleObject(&ext->StopEvent, Executive, KernelMode, FALSE, &pollWait) == 0x102) {
        if (!FtsIrqAsserted(ext)) continue;

        BOOLEAN changed = FALSE;
        uint8_t evt[8];
        uint32_t remain = 1;

        for (uint32_t iter = 0; iter < 32u && remain > 0u; iter++) {
            zero_mem(evt, sizeof(evt));
            if (!FtsReadFifoOne(ext, evt)) break;

            uint8_t eid = evt[0];
            if (eid == FTS_EVT_NOEVENT || eid == 0xFFu) break;

            if (iter == 0) {
                uint32_t left = evt[7] & 0x1Fu;
                if (left > 31u) left = 31u;
                remain = left + 1u;
            }
            remain--;

            uint8_t eid_masked = eid & 0xF3u;
            if (eid_masked == FTS_EVT_ENTER_POINT || eid_masked == FTS_EVT_MOTION_POINT) {
                uint8_t ttype = evt[1] & 0x0Fu;
                uint8_t tid = (evt[1] >> 4) & 0x0Fu;
                if (tid < FTS_MAX_SLOTS && (ttype == 1u || ttype == 2u || ttype == 4u)) {
                    uint32_t x, y;
                    if (ext->SuperRes) {
                        x = ((uint32_t)evt[3] << 8) | (uint32_t)evt[2];
                        y = ((uint32_t)evt[5] << 8) | (uint32_t)evt[4];
                    } else {
                        x = (((uint32_t)evt[3] & 0x0Fu) << 8) | (uint32_t)evt[2];
                        y = ((uint32_t)evt[4] << 4) | (((uint32_t)evt[3] & 0xF0u) >> 4);
                        x *= 10u;
                        y *= 10u;
                    }
                    if (x > FTS_X_MAX) x = FTS_X_MAX;
                    if (y > FTS_Y_MAX) y = FTS_Y_MAX;

                    ext->Slots[tid].Active = TRUE;
                    ext->Slots[tid].X = (USHORT)x;
                    ext->Slots[tid].Y = (USHORT)y;
                    changed = TRUE;
                }
            } else if (eid_masked == FTS_EVT_LEAVE_POINT) {
                uint8_t tid = (evt[1] >> 4) & 0x0Fu;
                if (tid < FTS_MAX_SLOTS) {
                    ext->Slots[tid].Active = FALSE;
                    changed = TRUE;
                }
            } else if (eid == FTS_EVT_CTRL_READY) {
                /* IC reset itself; re-enable active multi-touch scanning */
                zero_mem(ext->Slots, sizeof(ext->Slots));
                FtsSendScanMode(ext, 0x00u, 0x01u);
                changed = TRUE;
            }
        }

        if (changed) {
            FtsEmitCurrentSlots(ext);
        }
    }

    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* ---- WDM / HIDClass Dispatch Routines ---- */

static STFTS_DEV_EXT *GetExt(PDEVICE_OBJECT DevObj) {
    PHID_DEVICE_EXTENSION hde = (PHID_DEVICE_EXTENSION)DevObj->DeviceExtension;
    return (STFTS_DEV_EXT *)hde->MiniDeviceExtension;
}

static PDEVICE_OBJECT GetLowerDev(PDEVICE_OBJECT DevObj) {
    PHID_DEVICE_EXTENSION hde = (PHID_DEVICE_EXTENSION)DevObj->DeviceExtension;
    return hde->NextDeviceObject;
}

static NTSTATUS SyncCompletion(PDEVICE_OBJECT DevObj, PIRP Irp, PVOID Ctx) {
    KeSetEvent((PKEVENT)Ctx, IO_NO_INCREMENT, FALSE);
    return (NTSTATUS)0xC0000016L;
}

static NTSTATUS ForwardSync(PDEVICE_OBJECT DevObj, PIRP Irp) {
    KEVENT ev;
    KeInitializeEvent(&ev, NotificationEvent, FALSE);
    IoCopyCurrentIrpStackLocationToNext(Irp);
    IoSetCompletionRoutine(Irp, SyncCompletion, &ev, TRUE, TRUE, TRUE);
    NTSTATUS st = IoCallDriver(GetLowerDev(DevObj), Irp);
    if (st == STATUS_PENDING) {
        KeWaitForSingleObject(&ev, Executive, KernelMode, FALSE, NULL);
        st = Irp->IoStatus.Status;
    }
    return st;
}

static NTSTATUS StFtsAddDevice(PDRIVER_OBJECT DriverObject, PDEVICE_OBJECT FunctionalDeviceObject)
{
    STFTS_DEV_EXT *ext = GetExt(FunctionalDeviceObject);
    zero_mem(ext, sizeof(*ext));
    KeInitializeSpinLock(&ext->Lock);
    KeInitializeEvent(&ext->StopEvent, NotificationEvent, FALSE);
    FunctionalDeviceObject->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

static NTSTATUS StFtsStartDevice(PDEVICE_OBJECT DevObj, PIRP Irp)
{
    STFTS_DEV_EXT *ext = GetExt(DevObj);
    NTSTATUS st = ForwardSync(DevObj, Irp);
    if (!NT_SUCCESS(st)) {
        Irp->IoStatus.Status = st;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return st;
    }

    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    PCM_RESOURCE_LIST res = sp->Parameters.StartDevice.AllocatedResourcesTranslated;
    int memIdx = 0;

    if (res && res->Count > 0) {
        PCM_PARTIAL_RESOURCE_LIST list = &res->List[0].PartialResourceList;
        for (ULONG i = 0; i < list->Count; i++) {
            PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &list->PartialDescriptors[i];
            if (d->Type == CmResourceTypeMemory) {
                PVOID va = MmMapIoSpace(d->u.Memory.Start, d->u.Memory.Length, MmNonCached);
                if (memIdx == 0)      { ext->SpiBase  = va; ext->SpiLen  = d->u.Memory.Length; }
                else if (memIdx == 1) { ext->PioBase  = va; ext->PioLen  = d->u.Memory.Length; }
                else if (memIdx == 2) { ext->PeriBase = va; ext->PeriLen = d->u.Memory.Length; }
                memIdx++;
            }
        }
    }

    if (!ext->SpiBase || !ext->PioBase) {
        DbgPrint("stfts: missing MMIO resources (memIdx=%d)\n", memIdx);
        Irp->IoStatus.Status = STATUS_INSUFFICIENT_RESOURCES;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    PVOID th = NULL;
    st = PsCreateSystemThread(&th, 0x001F03FFu, NULL, NULL, NULL, FtsWorkerThread, ext);
    if (NT_SUCCESS(st)) {
        ObReferenceObjectByHandle(th, 0x001F03FFu, NULL, KernelMode, &ext->WorkerThread, NULL);
        ZwClose(th);
        ext->Started = TRUE;
    }

    Irp->IoStatus.Status = st;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return st;
}

static void StFtsStopResources(STFTS_DEV_EXT *ext)
{
    if (ext->Started) {
        KeSetEvent(&ext->StopEvent, IO_NO_INCREMENT, FALSE);
        if (ext->WorkerThread) {
            KeWaitForSingleObject(ext->WorkerThread, Executive, KernelMode, FALSE, NULL);
            ObfDereferenceObject(ext->WorkerThread);
            ext->WorkerThread = NULL;
        }
        ext->Started = FALSE;
    }
    if (ext->SpiBase)  { MmUnmapIoSpace((PVOID)ext->SpiBase,  ext->SpiLen);  ext->SpiBase  = NULL; }
    if (ext->PioBase)  { MmUnmapIoSpace((PVOID)ext->PioBase,  ext->PioLen);  ext->PioBase  = NULL; }
    if (ext->PeriBase) { MmUnmapIoSpace((PVOID)ext->PeriBase, ext->PeriLen); ext->PeriBase = NULL; }
}

static NTSTATUS StFtsPnp(PDEVICE_OBJECT DevObj, PIRP Irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    STFTS_DEV_EXT *ext = GetExt(DevObj);

    switch (sp->MinorFunction) {
    case IRP_MN_START_DEVICE:
        return StFtsStartDevice(DevObj, Irp);
    case IRP_MN_REMOVE_DEVICE:
    case IRP_MN_SURPRISE_REMOVAL:
    case IRP_MN_STOP_DEVICE:
        StFtsStopResources(ext);
        break;
    default:
        break;
    }

    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(GetLowerDev(DevObj), Irp);
}

static NTSTATUS StFtsPower(PDEVICE_OBJECT DevObj, PIRP Irp)
{
    PoStartNextPowerIrp(Irp);
    IoSkipCurrentIrpStackLocation(Irp);
    return PoCallDriver(GetLowerDev(DevObj), Irp);
}

static NTSTATUS StFtsInternalIoctl(PDEVICE_OBJECT DevObj, PIRP Irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    STFTS_DEV_EXT *ext = GetExt(DevObj);
    ULONG code = sp->Parameters.DeviceIoControl.IoControlCode;
    ULONG outLen = sp->Parameters.DeviceIoControl.OutputBufferLength;
    NTSTATUS st = STATUS_SUCCESS;
    ULONG_PTR info = 0;

    switch (code) {
    case IOCTL_HID_GET_DEVICE_DESCRIPTOR:
        if (outLen < sizeof(HID_DESCRIPTOR)) {
            st = STATUS_BUFFER_TOO_SMALL;
        } else {
            PHID_DESCRIPTOR desc = (PHID_DESCRIPTOR)Irp->UserBuffer;
            desc->bLength = sizeof(HID_DESCRIPTOR);
            desc->bDescriptorType = HID_HID_DESCRIPTOR_TYPE;
            desc->bcdHID = 0x0100;
            desc->bCountry = 0;
            desc->bNumDescriptors = 1;
            desc->DescriptorList[0].bReportType = HID_REPORT_DESCRIPTOR_TYPE;
            desc->DescriptorList[0].wReportLength = (USHORT)sizeof(g_HidReportDescriptor);
            info = sizeof(HID_DESCRIPTOR);
        }
        break;

    case IOCTL_HID_GET_REPORT_DESCRIPTOR:
        if (outLen < sizeof(g_HidReportDescriptor)) {
            st = STATUS_BUFFER_TOO_SMALL;
        } else {
            copy_mem(Irp->UserBuffer, g_HidReportDescriptor, sizeof(g_HidReportDescriptor));
            info = sizeof(g_HidReportDescriptor);
        }
        break;

    case IOCTL_HID_GET_DEVICE_ATTRIBUTES:
        if (outLen < sizeof(HID_DEVICE_ATTRIBUTES)) {
            st = STATUS_BUFFER_TOO_SMALL;
        } else {
            PHID_DEVICE_ATTRIBUTES attr = (PHID_DEVICE_ATTRIBUTES)Irp->UserBuffer;
            zero_mem(attr, sizeof(*attr));
            attr->Size = sizeof(HID_DEVICE_ATTRIBUTES);
            attr->VendorID = 0x0483; /* STMicroelectronics */
            attr->ProductID = 0x3640; /* SALIXP */
            attr->VersionNumber = 0x0100;
            info = sizeof(HID_DEVICE_ATTRIBUTES);
        }
        break;

    case IOCTL_HID_GET_FEATURE: {
        PHID_XFER_PACKET pkt = (PHID_XFER_PACKET)Irp->UserBuffer;
        if (pkt && pkt->reportId == REPORT_ID_MAX_CONTACTS && pkt->reportBuffer && pkt->reportBufferLen >= 2) {
            pkt->reportBuffer[0] = REPORT_ID_MAX_CONTACTS;
            pkt->reportBuffer[1] = MAX_CONTACTS;
            info = 2;
        } else {
            st = STATUS_INVALID_DEVICE_REQUEST;
        }
        break;
    }

    case IOCTL_HID_READ_REPORT: {
        KIRQL irql;
        BOOLEAN immediate = FALSE;
        TOUCH_INPUT_REPORT rep;

        KeAcquireSpinLock(&ext->Lock, &irql);
        if (ext->HasBufferedReport) {
            rep = ext->LastReport;
            ext->HasBufferedReport = FALSE;
            immediate = TRUE;
        } else {
            IoMarkIrpPending(Irp);
            ext->PendingReadIrp = Irp;
        }
        KeReleaseSpinLock(&ext->Lock, irql);

        if (!immediate) {
            return STATUS_PENDING;
        }
        if (outLen >= sizeof(TOUCH_INPUT_REPORT) && Irp->UserBuffer) {
            copy_mem(Irp->UserBuffer, &rep, sizeof(TOUCH_INPUT_REPORT));
            info = sizeof(TOUCH_INPUT_REPORT);
        } else {
            st = STATUS_BUFFER_TOO_SMALL;
        }
        break;
    }

    case IOCTL_HID_ACTIVATE_DEVICE:
    case IOCTL_HID_DEACTIVATE_DEVICE:
        st = STATUS_SUCCESS;
        break;

    default:
        st = STATUS_NOT_SUPPORTED;
        break;
    }

    Irp->IoStatus.Status = st;
    Irp->IoStatus.Information = info;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return st;
}

static NTSTATUS StFtsPassThrough(PDEVICE_OBJECT DevObj, PIRP Irp)
{
    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(GetLowerDev(DevObj), Irp);
}

static VOID StFtsUnload(PDRIVER_OBJECT DriverObject) { (void)DriverObject; }

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    HID_MINIDRIVER_REGISTRATION reg;
    zero_mem(&reg, sizeof(reg));

    DriverObject->MajorFunction[IRP_MJ_INTERNAL_DEVICE_CONTROL] = StFtsInternalIoctl;
    DriverObject->MajorFunction[IRP_MJ_PNP]                     = StFtsPnp;
    DriverObject->MajorFunction[IRP_MJ_POWER]                   = StFtsPower;
    DriverObject->MajorFunction[IRP_MJ_SYSTEM_CONTROL]          = StFtsPassThrough;
    DriverObject->DriverExtension->AddDevice                    = StFtsAddDevice;
    DriverObject->DriverUnload                                  = StFtsUnload;

    reg.Revision            = HID_REVISION;
    reg.DriverObject        = DriverObject;
    reg.RegistryPath        = RegistryPath;
    reg.DeviceExtensionSize = sizeof(STFTS_DEV_EXT);
    reg.DevicesArePolled    = FALSE;

    NTSTATUS st = HidRegisterMinidriver(&reg);
    DbgPrint("stfts: DriverEntry HidRegisterMinidriver -> 0x%x\n", st);
    return st;
}

__declspec(dllexport) const void * const g_MtkRelocAnchor = (const void *)&DriverEntry;
