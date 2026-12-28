// SPDX-License-Identifier: BSD-2-Clause-Patent
// Source-derived protocol/bit-bang adapter; see SOURCE_PROVENANCE.md.
#include "yt_core.h"

static const unsigned Pins[4] = {30, 31, 32, 33};
static const uint32_t EventBuffer = 0x2fe00u, ChipTrim = 0x3f004u;

uint32_t YtModeOffset(unsigned pin) { return 0x300u + (pin / 8u) * 0x10u; }
uint32_t YtModeShift(unsigned pin) { return (pin % 8u) * 4u; }
uint32_t YtBitOffset(uint32_t base, unsigned pin) { return base + (pin / 32u) * 0x10u; }
uint32_t YtBitMask(unsigned pin) { return 1u << (pin % 32u); }

static void Zero(void *p, size_t bytes) {
    uint8_t *b = (uint8_t *)p;
    size_t i;
    for (i = 0; i < bytes; ++i) b[i] = 0;
}
static int Read(YT_CONTEXT *c, uint32_t off, uint32_t *v) {
    if (off > YT_GPIO_BYTES - 4u || (off & 3u)) return YT_INVALID;
    return c->Ops.Read32(c->Ops.User, off, v) == 0 ? YT_OK : YT_IO;
}
static int Write(YT_CONTEXT *c, uint32_t off, uint32_t v) {
    if (off > YT_GPIO_BYTES - 4u || (off & 3u)) return YT_INVALID;
    return c->Ops.Write32(c->Ops.User, off, v) == 0 ? YT_OK : YT_IO;
}
static int SetBit(YT_CONTEXT *c, uint32_t base, unsigned pin, int high) {
    uint32_t v, bit = YtBitMask(pin), off = YtBitOffset(base, pin);
    int s = Read(c, off, &v);
    if (s != YT_OK) return s;
    return Write(c, off, high ? v | bit : v & ~bit);
}
static int SetMode(YT_CONTEXT *c, unsigned pin, uint32_t mode) {
    uint32_t setValue, resetValue, off = YtModeOffset(pin), shift = YtModeShift(pin);
    uint32_t bits = (mode & 7u) << shift;
    int s;
    // Preserve the XNU MWR + firmware SET/RESET sequence, not the obsolete pin*16 formula.
    s = Write(c, off + 0xcu, (8u | (mode & 7u)) << shift);
    if (s != YT_OK) return s;
    if ((s = Read(c, off + 4u, &setValue)) != YT_OK) return s;
    if ((s = Read(c, off + 8u, &resetValue)) != YT_OK) return s;
    if ((s = Write(c, off + 4u, setValue | bits)) != YT_OK) return s;
    return Write(c, off + 8u, resetValue | ((~bits) & (7u << shift)));
}
static int Stop(YT_CONTEXT *c, uint64_t start) {
    if (c->Ops.Cancelled && c->Ops.Cancelled(c->Ops.User)) return YT_CANCELLED;
    if (c->Ops.NowNs(c->Ops.User) - start >= (uint64_t)c->PacketTimeoutUs * 1000u) {
        ++c->Timeouts;
        return YT_TIMEOUT;
    }
    return YT_OK;
}

int YtInitialize(YT_CONTEXT *c, const YT_OPS *ops, uint32_t timeoutUs) {
    YT_OPS saved;
    if (!c || !ops || !ops->Read32 || !ops->Write32 || !ops->NowNs || !ops->DelayNs ||
        timeoutUs < 100u || timeoutUs > 1000000u) return YT_INVALID;
    saved = *ops;
    Zero(c, sizeof(*c));
    c->Ops = saved;
    c->PacketTimeoutUs = timeoutUs;
    c->DelayNs = 1000u;
    return YT_OK;
}

int YtPreparePins(YT_CONTEXT *c, int allowed) {
    unsigned i;
    int s;
    if (!c || !c->Ops.Read32 || !c->Ops.Write32) return YT_INVALID;
    if (!allowed) return YT_DENIED;
    if (c->PinsChanged) return YT_INVALID;
    c->SnapshotValid = 0;
    for (i = 0; i < 4; ++i) {
        uint32_t mode, dir, out;
        unsigned pin = Pins[i];
        if ((s = Read(c, YtModeOffset(pin), &mode)) != YT_OK) return s;
        if ((s = Read(c, YtBitOffset(0, pin), &dir)) != YT_OK) return s;
        if ((s = Read(c, YtBitOffset(0x100u, pin), &out)) != YT_OK) return s;
        c->Saved[i].Mode = (mode >> YtModeShift(pin)) & 7u;
        c->Saved[i].Direction = (dir & YtBitMask(pin)) != 0;
        c->Saved[i].Output = (out & YtBitMask(pin)) != 0;
    }
    c->SnapshotValid = 1;
    // Mark before the first write so a partial failure is still restored on release.
    c->PinsChanged = 1;
    for (i = 0; i < 4; ++i) {
        if ((s = SetMode(c, Pins[i], 0)) != YT_OK) return s;
        if ((s = SetBit(c, 0, Pins[i], i != 3)) != YT_OK) return s;
    }
    if ((s = SetBit(c, 0x100u, 31, 1)) != YT_OK) return s;
    if ((s = SetBit(c, 0x100u, 30, 0)) != YT_OK) return s;
    return SetBit(c, 0x100u, 32, 0);
}

int YtRestorePins(YT_CONTEXT *c) {
    unsigned i;
    int s, first = YT_OK;
    if (!c) return YT_INVALID;
    if (!c->PinsChanged) return YT_OK;
    if (!c->SnapshotValid) return YT_INVALID;
    // Cleanup deliberately ignores cancellation; mapped resources remain valid until it finishes.
    s = SetBit(c, 0x100u, 31, 1); if (s != YT_OK) first = s;
    s = SetBit(c, 0x100u, 30, 0); if (s != YT_OK && first == YT_OK) first = s;
    for (i = 0; i < 4; ++i) {
        s = SetBit(c, 0x100u, Pins[i], c->Saved[i].Output != 0);
        if (s != YT_OK && first == YT_OK) first = s;
        s = SetBit(c, 0, Pins[i], c->Saved[i].Direction != 0);
        if (s != YT_OK && first == YT_OK) first = s;
        s = SetMode(c, Pins[i], c->Saved[i].Mode);
        if (s != YT_OK && first == YT_OK) first = s;
    }
    if (first == YT_OK) {
        c->PinsChanged = 0; c->SnapshotValid = 0; c->Calibrated = 0;
    } else ++c->CleanupErrors;
    return first;
}

static int Packet(YT_CONTEXT *c, const uint8_t *tx, uint8_t *rx, size_t bytes, int prefix) {
    uint64_t start;
    size_t i;
    int s, cleanup, bit;
    uint32_t input;
    if (!c || !bytes || bytes > YT_SRAM_TRANSFER + 1u || !tx) return YT_INVALID;
    if (!c->PinsChanged) return YT_DENIED;
    if (rx) Zero(rx, bytes);
    start = c->Ops.NowNs(c->Ops.User);
    s = Stop(c, start);
    if (s != YT_OK) return s;
    s = SetBit(c, 0x100u, 31, 0);
    for (i = 0; s == YT_OK && i < bytes; ++i) {
        uint8_t byte = 0;
        uint8_t transmit = prefix < 0 ? tx[i] : (i == 0 ? (uint8_t)prefix : tx[i - 1]);
        for (bit = 7; s == YT_OK && bit >= 0; --bit) {
            if ((s = Stop(c, start)) != YT_OK) break;
            if ((s = SetBit(c, 0x100u, 32, (transmit >> bit) & 1u)) != YT_OK) break;
            c->Ops.DelayNs(c->Ops.User, c->DelayNs);
            if ((s = SetBit(c, 0x100u, 30, 1)) != YT_OK) break;
            c->Ops.DelayNs(c->Ops.User, c->DelayNs);
            if ((s = Read(c, YtBitOffset(0x200u, 33), &input)) != YT_OK) break;
            byte = (uint8_t)((byte << 1) | ((input & YtBitMask(33)) != 0));
            if ((s = SetBit(c, 0x100u, 30, 0)) != YT_OK) break;
            c->Ops.DelayNs(c->Ops.User, c->DelayNs);
        }
        if (s == YT_OK && rx) rx[i] = byte;
    }
    cleanup = SetBit(c, 0x100u, 30, 0);
    if (cleanup != YT_OK) ++c->CleanupErrors;
    if (s == YT_OK) s = cleanup;
    cleanup = SetBit(c, 0x100u, 31, 1);
    if (cleanup != YT_OK) ++c->CleanupErrors;
    if (s == YT_OK) s = cleanup;
    if (s == YT_OK) s = Stop(c, start);
    ++c->Packets;
    if (s == YT_OK) c->Bytes += (uint32_t)bytes;
    else if (rx) Zero(rx, bytes);
    return s;
}

int YtPacket(YT_CONTEXT *c, const uint8_t *tx, uint8_t *rx, size_t bytes) {
    uint8_t transmit[YT_MAX_PACKET];
    size_t i;
    if (!tx || !bytes || bytes > YT_MAX_PACKET) return YT_INVALID;
    for (i = 0; i < bytes; ++i) transmit[i] = tx[i];
    return Packet(c, transmit, rx, bytes, -1);
}

static int SetPage(YT_CONTEXT *c, uint32_t addr) {
    uint8_t tx[3] = {0xff, (uint8_t)(addr >> 15), (uint8_t)(addr >> 7)};
    return YtPacket(c, tx, 0, sizeof(tx));
}
static int ReadPiece(YT_CONTEXT *c, uint32_t addr, uint8_t *out, size_t bytes, unsigned align) {
    uint8_t tx[YT_MAX_PACKET], rx[YT_MAX_PACKET];
    size_t i;
    int s;
    if (!bytes || bytes > 30u || align > YT_MAX_ALIGN || bytes + align > YT_MAX_PACKET)
        return YT_INVALID;
    if ((s = SetPage(c, addr)) != YT_OK) return s;
    Zero(tx, sizeof(tx)); // Match current XNU zero-filled dummy bytes, not its old 0xff experiment.
    tx[0] = (uint8_t)(addr & 0x7fu);
    if ((s = YtPacket(c, tx, rx, bytes + align)) != YT_OK) return s;
    for (i = 0; i < bytes; ++i) out[i] = rx[align + i];
    return YT_OK;
}

int YtCalibrateIdentity(YT_CONTEXT *c, uint32_t khz, uint8_t signature[6]) {
    unsigned step, a, pass;
    int s = YT_ID_MISMATCH;
    uint8_t raw[30], first[6];
    if (!c || !signature || khz < 8u || khz > 1000u || !c->PinsChanged) return YT_INVALID;
    Zero(signature, 6); c->Calibrated = 0; c->Alignment = 0;
    for (step = 0; step < 4; ++step) {
        uint32_t wanted = khz >> step;
        c->RequestedKhz = wanted;
        c->DelayNs = 1000000u / (3u * wanted);
        if (!c->DelayNs) c->DelayNs = 1;
        for (pass = 0; pass < 2; ++pass) {
            uint64_t t0 = c->Ops.NowNs(c->Ops.User), elapsed;
            unsigned found = YT_MAX_ALIGN + 1u;
            s = ReadPiece(c, ChipTrim, raw, sizeof(raw), 0);
            elapsed = c->Ops.NowNs(c->Ops.User) - t0;
            if (s == YT_CANCELLED || s == YT_IO || s == YT_TIMEOUT) return s;
            if (s != YT_OK) break;
            if (!elapsed) return YT_UNCALIBRATED;
            c->MeasuredKhz = elapsed ? (uint32_t)(33u * 8u * 1000000ull / elapsed) : 0;
            for (a = 0; a <= YT_MAX_ALIGN && a + 6u <= sizeof(raw); ++a) {
                if (raw[a] == 0x20 && raw[a+3] == 0x23 && raw[a+4] == 0x65 && raw[a+5] == 3) {
                    found = a; break;
                }
            }
            if (found > YT_MAX_ALIGN) { s = YT_ID_MISMATCH; break; }
            if (pass == 0) {
                for (a = 0; a < 6; ++a) first[a] = raw[found+a];
                c->Alignment = (uint8_t)found;
            } else {
                if (found != c->Alignment) { s = YT_ID_MISMATCH; break; }
                for (a = 0; a < 6; ++a) if (raw[found+a] != first[a]) break;
                if (a != 6) { s = YT_ID_MISMATCH; break; }
                for (a = 0; a < 6; ++a) signature[a] = first[a];
                c->Calibrated = 1;
                return YT_OK;
            }
        }
    }
    return s == YT_OK ? YT_ID_MISMATCH : s;
}

int YtReadMemory(YT_CONTEXT *c, uint32_t addr, uint8_t *out, size_t bytes) {
    size_t done = 0;
    int s;
    if (!c || !out || !bytes || bytes > YT_MAX_READ || addr > 0xffffffu ||
        bytes > 0x1000000u - addr) return YT_INVALID;
    Zero(out, bytes);
    if (!c->Calibrated) return YT_UNCALIBRATED;
    while (done < bytes) {
        size_t piece = bytes - done, room = 128u - (addr & 0x7fu);
        if (piece > 30u) piece = 30u;
        if (piece > room) piece = room;
        s = ReadPiece(c, addr, out + done, piece, c->Alignment);
        if (s != YT_OK) { Zero(out, bytes); return s; }
        addr += (uint32_t)piece; done += piece;
    }
    return YT_OK;
}

int YtWriteMemory(YT_CONTEXT *c, uint32_t addr, const uint8_t *data, size_t bytes, int allowed) {
    uint32_t timeout;
    int result = YT_OK;
    if (!c || !data || !bytes || addr > 0xffffffu || bytes > 0x1000000u - addr)
        return YT_INVALID;
    if (!allowed || !c->PinsChanged) return YT_DENIED;
    timeout = c->PacketTimeoutUs;
    while (bytes) {
        size_t piece = bytes > YT_SRAM_TRANSFER ? YT_SRAM_TRANSFER : bytes;
        result = SetPage(c, addr);
        if (result != YT_OK) break;
        // SRAM transfers need one uninterrupted CS, as in XNU/vendor writeBytes.
        {
            uint64_t budget = c->MeasuredKhz ?
                ((uint64_t)(piece + 1u) * 8000u * 4u / c->MeasuredKhz) : 1000000u;
            if (budget < 1000000u) budget = 1000000u;
            if (budget > 10000000u) budget = 10000000u;
            c->PacketTimeoutUs = (uint32_t)budget;
        }
        result = Packet(c, data, 0, piece + 1u, (int)((addr & 0x7fu) | 0x80u));
        c->PacketTimeoutUs = timeout;
        if (result != YT_OK) break;
        addr += (uint32_t)piece; data += piece; bytes -= piece;
    }
    c->PacketTimeoutUs = timeout;
    return result;
}

int YtRealignApplication(YT_CONTEXT *c, uint8_t version) {
    uint8_t raw[30];
    unsigned alignment;
    int result;
    YT_FW_INFO info;
    if (!c) return YT_INVALID;
    c->Calibrated = 0;
    result = ReadPiece(c, EventBuffer + 0x78u, raw, sizeof(raw), 0);
    if (result != YT_OK) return result;
    for (alignment = 0; alignment <= YT_MAX_ALIGN && alignment + 8u <= sizeof(raw); ++alignment) {
        if (raw[alignment] == version &&
            YtParseFirmwareInfo(raw + alignment, sizeof(raw) - alignment, &info) == YT_OK) {
            c->Alignment = (uint8_t)alignment; c->Calibrated = 1;
            return YT_OK;
        }
    }
    return YT_BAD_INFO;
}
int YtParseFirmwareInfo(const uint8_t *d, size_t bytes, YT_FW_INFO *info) {
    YT_FW_INFO result;
    if (!info) return YT_INVALID;
    Zero(info, sizeof(*info));
    if (!d || bytes < 8) return YT_INVALID;
    if ((unsigned)d[0] + d[1] != 255u) return YT_BAD_INFO;
    result.Version = d[0]; result.XCells = d[2]; result.YCells = d[3];
    result.MaxX = (uint16_t)(((unsigned)d[4] << 8) | d[5]);
    result.MaxY = (uint16_t)(((unsigned)d[6] << 8) | d[7]);
    if (!result.XCells || !result.YCells || result.MaxX < 100 || result.MaxX > 4095 ||
        result.MaxY < 100 || result.MaxY > 4095) return YT_BAD_INFO;
    *info = result;
    return YT_OK;
}
int YtReadFirmwareInfo(YT_CONTEXT *c, YT_FW_INFO *info) {
    uint8_t data[8]; int s;
    if (!info) return YT_INVALID;
    Zero(info, sizeof(*info));
    s = YtReadMemory(c, EventBuffer + 0x78u, data, sizeof(data));
    return s == YT_OK ? YtParseFirmwareInfo(data, sizeof(data), info) : s;
}

int YtDecodeFrame(const uint8_t *f, size_t bytes, YT_CONTACT *out, size_t cap, size_t *count) {
    unsigned i, sum = 0, seen = 0;
    if (!count) return YT_INVALID;
    *count = 0;
    if (!f || bytes != YT_FRAME_BYTES || !out || !cap || cap > YT_MAX_CONTACTS) return YT_INVALID;
    Zero(out, cap * sizeof(*out));
    for (i = 0; i < 64; ++i) sum += f[i];
    if ((uint8_t)(0u - sum) != f[64]) return YT_BAD_FRAME;
    // Preserve the XNU record/coordinate formula, adding bounds/duplicate rejection at the API boundary.
    for (i = 0; i < YT_MAX_CONTACTS; ++i) {
        const uint8_t *p = f + i * 6u;
        unsigned id = p[0] >> 3, state = p[0] & 7u;
        if (!id || id > YT_MAX_CONTACTS || (state != 1u && state != 2u)) continue;
        if ((seen & (1u << id)) || *count == cap) {
            Zero(out, cap * sizeof(*out)); *count = 0; return YT_BAD_FRAME;
        }
        seen |= 1u << id;
        out[*count].Id = (uint8_t)id;
        out[*count].X = (uint16_t)(((unsigned)p[1] << 4) | (p[3] >> 4));
        out[*count].Y = (uint16_t)(((unsigned)p[2] << 4) | (p[3] & 15u));
        ++*count;
    }
    return YT_OK;
}
int YtReadFrame(YT_CONTEXT *c, uint8_t frame[YT_FRAME_BYTES],
               YT_CONTACT contacts[YT_MAX_CONTACTS], size_t *count) {
    int s;
    if (!frame || !contacts || !count) return YT_INVALID;
    *count = 0; Zero(contacts, YT_MAX_CONTACTS * sizeof(*contacts));
    s = YtReadMemory(c, EventBuffer, frame, YT_FRAME_BYTES);
    return s == YT_OK ? YtDecodeFrame(frame, YT_FRAME_BYTES, contacts, YT_MAX_CONTACTS, count) : s;
}
