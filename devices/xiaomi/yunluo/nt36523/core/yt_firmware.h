// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef YUNLUO_TOUCH_FIRMWARE_H
#define YUNLUO_TOUCH_FIRMWARE_H
#include "yt_core.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct YT_FW_PART { uint32_t Sram, Bin, Size, Crc; } YT_FW_PART;
enum { YT_FW_PARTS = 32, YT_FW_NEW = 0, YT_FW_RESET, YT_FW_BANK,
       YT_FW_WRITE, YT_FW_DRAIN, YT_FW_VERIFY, YT_FW_BOOT, YT_FW_READY, YT_FW_FAILED };
typedef struct YT_FW_BUS {
    void *User;
    int (*Read)(void *, uint32_t, uint8_t *, size_t);
    int (*Write)(void *, uint32_t, const uint8_t *, size_t);
    int (*Realign)(void *, int application, uint8_t version);
    void (*SleepMs)(void *, uint32_t);
    uint64_t (*NowMs)(void *);
    int (*Cancelled)(void *);
} YT_FW_BUS;
typedef struct YT_FW_STARTUP {
    YT_FW_PART Parts[YT_FW_PARTS];
    unsigned PartCount, Cascade, Stage, Attempt;
    uint32_t Written, Verified, ComputedIlm, ComputedDlm;
    uint8_t ResetState, CrcFlags;
    YT_FW_INFO Info;
    int LastError;
} YT_FW_STARTUP;
typedef struct YT_FW_CORE_ADAPTER {
    YT_CONTEXT *Core;
    void *SleepUser;
    void (*SleepMs)(void *, uint32_t);
    int StartupPermission;
} YT_FW_CORE_ADAPTER;
int YtFirmwareBusFromCore(YT_FW_BUS *, YT_FW_CORE_ADAPTER *);
int YtParseFirmware(const uint8_t *, size_t, YT_FW_STARTUP *);
// Volatile target SRAM boot only. The caller must verify the target blob/hash
// and resource ownership; this API performs no persistent flash update.
int YtStartFirmware(YT_FW_STARTUP *, const YT_FW_BUS *, const uint8_t *, size_t,
                    uint8_t expectedVersion, int explicitStartupPermission);
#ifdef __cplusplus
}
#endif
#endif
