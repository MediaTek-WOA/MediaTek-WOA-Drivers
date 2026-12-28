// SPDX-License-Identifier: BSD-2-Clause-Patent
// Source-derived InputProbe.cpp fwdl::run/runWithRetry + NvtYunluoCore parser.
#include "yt_firmware.h"
#include <string.h>

static int CoreRead(void *user, uint32_t address, uint8_t *data, size_t bytes) {
    return YtReadMemory(((YT_FW_CORE_ADAPTER *)user)->Core, address, data, bytes);
}
static int CoreWrite(void *user, uint32_t address, const uint8_t *data, size_t bytes) {
    YT_FW_CORE_ADAPTER *adapter = (YT_FW_CORE_ADAPTER *)user;
    return YtWriteMemory(adapter->Core, address, data, bytes, adapter->StartupPermission);
}
static int CoreRealign(void *user, int application, uint8_t version) {
    YT_FW_CORE_ADAPTER *adapter = (YT_FW_CORE_ADAPTER *)user;
    uint8_t signature[6];
    return application ? YtRealignApplication(adapter->Core, version) :
        YtCalibrateIdentity(adapter->Core,
            adapter->Core->RequestedKhz ? adapter->Core->RequestedKhz : 962u, signature);
}
static void CoreSleep(void *user, uint32_t ms) {
    YT_FW_CORE_ADAPTER *adapter = (YT_FW_CORE_ADAPTER *)user;
    adapter->SleepMs(adapter->SleepUser, ms);
}
static uint64_t CoreNow(void *user) {
    YT_CONTEXT *core = ((YT_FW_CORE_ADAPTER *)user)->Core;
    return core->Ops.NowNs(core->Ops.User) / 1000000u;
}
static int CoreCancelled(void *user) {
    YT_CONTEXT *core = ((YT_FW_CORE_ADAPTER *)user)->Core;
    return core->Ops.Cancelled ? core->Ops.Cancelled(core->Ops.User) : 0;
}
int YtFirmwareBusFromCore(YT_FW_BUS *bus, YT_FW_CORE_ADAPTER *adapter) {
    if (!bus || !adapter || !adapter->Core || !adapter->SleepMs ||
        !adapter->Core->Ops.NowNs) return YT_INVALID;
    bus->User = adapter; bus->Read = CoreRead; bus->Write = CoreWrite;
    bus->Realign = CoreRealign; bus->SleepMs = CoreSleep;
    bus->NowMs = CoreNow; bus->Cancelled = CoreCancelled;
    return YT_OK;
}

static uint32_t Le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

int YtParseFirmware(const uint8_t *fw, size_t bytes, YT_FW_STARTUP *s) {
    uint32_t end, infoEnd, dlmBin;
    unsigned infos, overlays, total, i, header = 0;
    if (!s) return YT_INVALID;
    memset(s, 0, sizeof(*s));
    if (!fw || bytes < 0x30) return YT_INVALID;
    end = Le32(fw); dlmBin = Le32(fw + 12);
    if (end < 0x30 || end > bytes || (end & 15u)) return YT_INVALID;
    s->Cascade = (fw[0x20] & 2u) != 0;
    infoEnd = s->Cascade ? end / 2u : end;
    if (infoEnd < 0x30 || (infoEnd & 15u)) return YT_INVALID;
    infos = (infoEnd - 0x30u) / 16u + s->Cascade;
    overlays = (fw[0x28] & 0x10u) ? fw[0x28] & 15u : 0u;
    total = 2u + infos + overlays;
    if (total > 64u) return YT_INVALID;
    for (i = 0; i < total; ++i) {
        YT_FW_PART p;
        if (i < 2u) {
            p.Bin = Le32(fw + i * 12u); p.Sram = Le32(fw + i * 12u + 4u);
            p.Size = Le32(fw + i * 12u + 8u); p.Crc = Le32(fw + 0x18u + i * 4u);
            if (!p.Size || p.Size > 0x1ffffu) return YT_INVALID;
        } else {
            uint64_t pos = i < 2u + infos ?
                (header && s->Cascade ? end - 16u : 0x30u + (i - 2u) * 16u) :
                (uint64_t)dlmBin + (i - 2u - infos) * 16u;
            if (pos + 16u > bytes) return YT_INVALID;
            p.Sram = Le32(fw + pos); p.Size = Le32(fw + pos + 4u);
            p.Bin = Le32(fw + pos + 8u); p.Crc = Le32(fw + pos + 12u);
            if (i < 2u + infos && p.Bin < end && p.Size) header = 1;
        }
        if (!p.Size) continue;
        if ((uint64_t)p.Bin + p.Size + 1u > bytes ||
            (uint64_t)p.Sram + p.Size + 1u > 0x1000000u || s->PartCount == YT_FW_PARTS)
            return YT_INVALID;
        s->Parts[s->PartCount++] = p;
    }
    return s->PartCount >= 2u ? YT_OK : YT_INVALID;
}

typedef struct FLOW {
    YT_FW_STARTUP *State;
    const YT_FW_BUS *Bus;
    const uint8_t *Firmware;
    uint64_t Deadline;
    uint8_t Version;
} FLOW;

static int Check(FLOW *f) {
    if (f->Bus->Cancelled(f->Bus->User)) return YT_CANCELLED;
    return f->Bus->NowMs(f->Bus->User) >= f->Deadline ? YT_TIMEOUT : YT_OK;
}
static int Read(FLOW *f, uint32_t address, uint8_t *data, size_t bytes) {
    int status = Check(f);
    return status == YT_OK ? f->Bus->Read(f->Bus->User, address, data, bytes) : status;
}
static int Write(FLOW *f, uint32_t address, const uint8_t *data, size_t bytes) {
    int status = Check(f);
    return status == YT_OK ? f->Bus->Write(f->Bus->User, address, data, bytes) : status;
}
static int Byte(FLOW *f, uint32_t address, uint8_t value) { return Write(f, address, &value, 1); }
static int Bank(FLOW *f, const YT_FW_PART *part, uint32_t dest, uint32_t len, uint32_t crc) {
    uint8_t data[4];
    int result;
    data[0] = (uint8_t)part->Sram; data[1] = (uint8_t)(part->Sram >> 8);
    data[2] = (uint8_t)(part->Sram >> 16);
    if ((result = Write(f, dest, data, 3)) != YT_OK) return result;
    data[0] = (uint8_t)part->Size; data[1] = (uint8_t)(part->Size >> 8);
    data[2] = (uint8_t)((part->Size >> 16) & 1u);
    if ((result = Write(f, len, data, 3)) != YT_OK) return result;
    data[0] = (uint8_t)part->Crc; data[1] = (uint8_t)(part->Crc >> 8);
    data[2] = (uint8_t)(part->Crc >> 16); data[3] = (uint8_t)(part->Crc >> 24);
    return Write(f, crc, data, 4);
}

#define TRY(call) do { int result_ = (call); if (result_ != YT_OK) return result_; } while (0)
static int Run(FLOW *f) {
    YT_FW_STARTUP *s = f->State;
    const YT_FW_BUS *bus = f->Bus;
    unsigned i, retry;
    uint8_t value = 0xff, crc[8], info[8];
    s->Written = s->Verified = 0; s->Stage = YT_FW_RESET;
    TRY(Byte(f, 0x7fff80u, 0x5a)); bus->SleepMs(bus->User, 10);
    TRY(Byte(f, 0x3f0feu, 0x69)); bus->SleepMs(bus->User, 5);
    TRY(Byte(f, 0x3f310u, 0));
    TRY(Check(f)); TRY(bus->Realign(bus->User, 0, f->Version));
    TRY(Byte(f, 0x2fe60u, 0));
    s->Stage = YT_FW_BANK;
    TRY(Bank(f, &s->Parts[0], 0x3f128u, 0x3f118u, 0x3f100u));
    TRY(Bank(f, &s->Parts[1], 0x3f12cu, 0x3f130u, 0x3f104u));
    if (s->Cascade) TRY(Byte(f, 0x3f7e8u, 0x69));
    s->Stage = YT_FW_WRITE;
    for (i = 0; i < s->PartCount; ++i) {
        YT_FW_PART *p = &s->Parts[i];
        uint32_t done = 0, size = p->Size + 1u;
        while (done < size) {
            uint32_t piece = size - done;
            if (piece > YT_SRAM_TRANSFER) piece = YT_SRAM_TRANSFER;
            TRY(Write(f, p->Sram + done, f->Firmware + p->Bin + done, piece));
            done += piece; s->Written += piece;
        }
    }
    s->Stage = YT_FW_DRAIN;
    if (s->Cascade) {
        for (i = 0; i < 200u; ++i) {
            TRY(Read(f, 0x3f7f1u, &value, 1));
            if (!value) break;
            bus->SleepMs(bus->User, 1);
        }
        if (i == 200u) return YT_TIMEOUT;
    }
    if (s->Attempt == 1u) {
        uint8_t buffer[30];
        s->Stage = YT_FW_VERIFY;
        for (i = 0; i < s->PartCount; ++i) {
            YT_FW_PART *p = &s->Parts[i];
            uint32_t done = 0, size = p->Size + 1u;
            while (done < size) {
                uint32_t piece = size - done;
                if (piece > sizeof(buffer)) piece = sizeof(buffer);
                TRY(Read(f, p->Sram + done, buffer, piece));
                if (memcmp(buffer, f->Firmware + p->Bin + done, piece)) return YT_BAD_INFO;
                done += piece; s->Verified += piece;
            }
        }
    }
    s->Stage = YT_FW_BOOT;
    TRY(Read(f, 0x3f30eu, &value, 1));
    TRY(Byte(f, 0x3f30eu, (uint8_t)(value | 0x80u)));
    TRY(Byte(f, 0x2fe60u, 0)); TRY(Byte(f, 0x2fe50u, 0xae));
    TRY(Byte(f, 0x3f10du, 1)); bus->SleepMs(bus->User, 5);
    // Application mode can change dummy-byte latency; never use the ROM alignment.
    TRY(Check(f)); TRY(bus->Realign(bus->User, 1, f->Version));
    for (retry = 0; retry < 2u; ++retry) {
        for (i = 0; i < 100u; ++i) {
            TRY(Read(f, 0x2fe60u, &s->ResetState, 1));
            if (s->ResetState >= 0xa0u && s->ResetState <= 0xafu) break;
            bus->SleepMs(bus->User, 10);
        }
        if (i != 100u) break;
        TRY(Check(f)); TRY(bus->Realign(bus->User, 1, f->Version));
    }
    if (retry == 2u) return YT_TIMEOUT;
    TRY(Read(f, 0x3f133u, &s->CrcFlags, 1));
    bus->SleepMs(bus->User, 150);
    TRY(Read(f, 0x3f120u, crc, sizeof(crc)));
    s->ComputedIlm = Le32(crc); s->ComputedDlm = Le32(crc + 4);
    // XNU records digests, but gates readiness on boot state + validated info.
    // Golden CRC bank values remain the exact image values, never patched.
    TRY(Read(f, 0x2fe78u, info, sizeof(info)));
    TRY(YtParseFirmwareInfo(info, sizeof(info), &s->Info));
    if (s->Info.Version != f->Version) return YT_BAD_INFO;
    s->Stage = YT_FW_READY;
    return YT_OK;
}
#undef TRY

int YtStartFirmware(YT_FW_STARTUP *s, const YT_FW_BUS *bus, const uint8_t *fw,
                    size_t bytes, uint8_t version, int allowed) {
    FLOW flow;
    int result;
    if (!s || !bus || !bus->Read || !bus->Write || !bus->Realign ||
        !bus->SleepMs || !bus->NowMs || !bus->Cancelled) return YT_INVALID;
    if (!allowed) return YT_DENIED;
    result = YtParseFirmware(fw, bytes, s);
    if (result != YT_OK) return result;
    flow.State = s; flow.Bus = bus; flow.Firmware = fw; flow.Version = version;
    flow.Deadline = bus->NowMs(bus->User) + 90000u;
    for (s->Attempt = 1; s->Attempt <= 3u; ++s->Attempt) {
        result = Run(&flow); s->LastError = result;
        if (result == YT_OK) return result;
        if (result == YT_CANCELLED || Check(&flow) != YT_OK) break;
    }
    if (s->Attempt > 3u) s->Attempt = 3u;
    s->Stage = YT_FW_FAILED;
    return result;
}
