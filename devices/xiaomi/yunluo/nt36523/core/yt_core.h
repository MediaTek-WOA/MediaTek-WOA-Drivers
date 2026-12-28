// SPDX-License-Identifier: BSD-2-Clause-Patent
// MT6789/NT36523 bring-up core. Hardware behavior derives from the local XNU
// InputProbe.cpp snapshot (663b84aad7835bbad609cfa2cfd815a00ced1ab2813690fcda1596b7735c15e4).
#ifndef YUNLUO_TOUCH_CORE_H
#define YUNLUO_TOUCH_CORE_H
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    YT_OK = 0, YT_INVALID = -1, YT_IO = -2, YT_TIMEOUT = -3,
    YT_CANCELLED = -4, YT_DENIED = -5, YT_ID_MISMATCH = -6,
    YT_UNCALIBRATED = -7, YT_BAD_INFO = -8, YT_BAD_FRAME = -9
};
enum { YT_GPIO_BYTES = 0x1000, YT_MAX_ALIGN = 16, YT_MAX_PACKET = 48,
       YT_MAX_READ = 256, YT_FRAME_BYTES = 65, YT_MAX_CONTACTS = 10,
       YT_SRAM_TRANSFER = 31 * 1024 };

typedef struct YT_OPS {
    void *User;
    int (*Read32)(void *, uint32_t offset, uint32_t *value);
    int (*Write32)(void *, uint32_t offset, uint32_t value);
    uint64_t (*NowNs)(void *);
    void (*DelayNs)(void *, uint32_t nanoseconds);
    int (*Cancelled)(void *);
} YT_OPS;

typedef struct YT_CONTACT { uint8_t Id; uint16_t X, Y; } YT_CONTACT;
typedef struct YT_FW_INFO { uint8_t Version, XCells, YCells; uint16_t MaxX, MaxY; } YT_FW_INFO;
typedef struct YT_PIN_SAVED { uint32_t Mode, Direction, Output; } YT_PIN_SAVED;

typedef struct YT_CONTEXT {
    YT_OPS Ops;
    uint32_t PacketTimeoutUs;
    uint32_t DelayNs;
    uint32_t RequestedKhz, MeasuredKhz;
    uint32_t Packets, Bytes, Timeouts, CleanupErrors;
    uint8_t Alignment, Calibrated, PinsChanged, SnapshotValid;
    YT_PIN_SAVED Saved[4];
} YT_CONTEXT;

uint32_t YtModeOffset(unsigned pin);
uint32_t YtModeShift(unsigned pin);
uint32_t YtBitOffset(uint32_t base, unsigned pin);
uint32_t YtBitMask(unsigned pin);
int YtInitialize(YT_CONTEXT *ctx, const YT_OPS *ops, uint32_t packetTimeoutUs);
// The caller must own and serialize the whole mapped GPIO resource before this call.
int YtPreparePins(YT_CONTEXT *ctx, int explicitPinWritePermission);
int YtRestorePins(YT_CONTEXT *ctx);
// One CS assertion per packet, including cancellation/error cleanup. High-level
// probe functions send only page/read commands; this transport is not a user IOCTL.
int YtPacket(YT_CONTEXT *ctx, const uint8_t *tx, uint8_t *rx, size_t bytes);
int YtCalibrateIdentity(YT_CONTEXT *ctx, uint32_t requestedKhz, uint8_t signature[6]);
int YtReadMemory(YT_CONTEXT *ctx, uint32_t address, uint8_t *out, size_t bytes);
// Startup-only internal API, not a user-facing write IOCTL. Caller owns the bus.
int YtWriteMemory(YT_CONTEXT *ctx, uint32_t address, const uint8_t *data,
                  size_t bytes, int explicitStartupPermission);
int YtRealignApplication(YT_CONTEXT *ctx, uint8_t expectedVersion);
int YtReadFirmwareInfo(YT_CONTEXT *ctx, YT_FW_INFO *info);
int YtReadFrame(YT_CONTEXT *ctx, uint8_t frame[YT_FRAME_BYTES],
                YT_CONTACT contacts[YT_MAX_CONTACTS], size_t *count);
int YtParseFirmwareInfo(const uint8_t *data, size_t bytes, YT_FW_INFO *info);
int YtDecodeFrame(const uint8_t *frame, size_t bytes, YT_CONTACT *contacts,
                  size_t capacity, size_t *count);

#ifdef __cplusplus
}
#endif
#endif
