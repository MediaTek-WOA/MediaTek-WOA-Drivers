// SPDX-License-Identifier: BSD-2-Clause-Patent
/* Single IR test translation unit, no system/Windows linker. Only the test
 * knows about scripted registers. TX is captured, NEVER fed back to RX. */
#include <stdio.h>
#include <stdlib.h>
#include "transport.c"
#include "btif.c"

#define CHECK(expr) do { if (!(expr)) { \
    printf("FAIL line %d: %s\n", __LINE__, #expr); exit(1); } } while (0)

/* Fixed independent wire vectors, not packets emitted by the DUT. The
 * example version fields are test values, not a claim about the tablet. */
static const uint8_t on[] = { 0x80,0x40,6,0, 1,6,2,0,0,1, 0,0 };
static const uint8_t off[] = { 0x80,0x40,6,0, 1,6,2,0,0,0, 0,0 };
static const uint8_t ack[] = { 0x80,0x40,5,0, 2,6,1,0,0, 0,0 };
static const uint8_t probeTx[] = { 0x80,0,4,0, 1,1,0x10,0, 0,0 };
static const uint8_t version[] = {
    0x80,0,15,0, 4,0x0e,12,1,1,0x10,0, 9,0x34,0x12,9,0x46,0,0x78,0x56, 0,0
};
static const uint8_t reset[] = { 3,0,0,0,1, 3,0x0c,0 };
static const uint8_t resetTx[] = { 0x80,0,4,0, 1,3,0x0c,0, 0,0 };
static const uint8_t complete[] = { 0x80,0,7,0, 4,0x0e,4,1,3,0x0c,0, 0,0 };
static const uint8_t eventOut[] = { 6,0,0,0,4, 0x0e,4,1,3,0x0c,0 };

static YB_LINK link;
static YB_PIO pio;
static struct {
    uint8_t rx[8192], tx[8192];
    unsigned read, end, written, accesses, blockAt;
    uint32_t dma, fifoCtl, ier, rxCause, lsr;
} hw;

static uint32_t readReg(void *base, unsigned offset)
{
    CHECK(base == &hw);
    ++hw.accesses;
    switch (offset) {
    case 0x04: return hw.ier;
    case 0x08: return hw.read < hw.end ? hw.rxCause : 1;
    case 0x14: return hw.lsr | (hw.read < hw.end);
    case 0x4c: return hw.dma;
    case 0x60: return hw.fifoCtl;
    default: CHECK(0); return 0;
    }
}

static uint8_t readFifo(void *base)
{
    CHECK(base == &hw && hw.read < hw.end);
    return hw.rx[hw.read++];
}

static void writeFifo(void *base, uint8_t byte)
{
    CHECK(base == &hw && hw.written < sizeof(hw.tx) && (hw.lsr & 0x60));
    hw.tx[hw.written++] = byte;
    if (hw.written == hw.blockAt)
        hw.lsr = 0;
}

static const YB_PORT port = { &hw, readReg, readFifo, writeFifo };
static const YB_GRANT grant = { YB_REQUIRED, 0x6631, YB_STP_MAX, 0 };

static void fresh(void)
{
    memset(&link, 0, sizeof(link));
    memset(&pio, 0, sizeof(pio));
    memset(&hw, 0, sizeof(hw));
    hw.ier = 1;
    hw.lsr = 0x40;
    hw.rxCause = 4;
}

static void inject(const uint8_t *p, unsigned n)
{
    if (hw.read == hw.end)
        hw.read = hw.end = 0;
    CHECK(n <= sizeof(hw.rx) - hw.end);
    memcpy(hw.rx + hw.end, p, n);
    hw.end += n;
}

static void expectTx(const uint8_t *p, unsigned n)
{
    CHECK(hw.written == n && !memcmp(hw.tx, p, n));
    hw.written = 0;
}

static YB_RESULT tick(uint64_t now)
{
    return YbService(&link, now, YbPioExchange, &pio);
}

static void start(void)
{
    fresh();
    CHECK(YbBegin(&link, &grant, 0) == YbOk);
    CHECK(YbPioAttach(&pio, &port, &link) == YbOk);
    CHECK(!hw.written && link.phase == YbOnTx);
    CHECK(tick(0) == YbOk && link.phase == YbOnReply);
    expectTx(on, sizeof(on));
}

static void probing(void)
{
    start();
    inject(ack, sizeof(ack));
    CHECK(tick(1) == YbOk && link.phase == YbProbeReply);
    expectTx(probeTx, sizeof(probeTx));
}

static void online(void)
{
    probing();
    inject(version, sizeof(version));
    CHECK(tick(2) == YbOk && link.phase == YbOnline);
    CHECK(link.version == 9 && link.revision == 0x1234 && link.manufacturer == 0x46);
    CHECK(link.subversion == 0x5678 && !link.events.count && !hw.written);
}

static void gates(void)
{
    fresh();
    CHECK(YbPioCapture(&pio) == YbIrqNone && tick(0) == YbNotReady);
    CHECK(YbPioAttach(&pio, &port, &link) == YbNotReady);
    for (unsigned bit = 1; bit <= YB_BT_OFF; bit <<= 1) {
        YB_GRANT g = grant;
        g.conditions &= ~bit;
        CHECK(YbBegin(&link, &g, 0) == YbNotReady);
    }
    YB_GRANT g = grant;
    g.adie = 0;
    CHECK(YbBegin(&link, &g, 0) == YbNotReady);
    g.adie = 0x6631;
    g.txState = 8;
    CHECK(YbBegin(&link, &g, 0) == YbInvalid);
    g.txState = 0;
    g.mtu = 2000;
    CHECK(YbBegin(&link, &g, 0) == YbInvalid);
    g.mtu = 5;
    CHECK(YbBegin(&link, &g, 0) == YbInvalid);
    CHECK(!hw.accesses && !hw.written);

    for (unsigned i = 0; i < 8; ++i) {
        fresh();
        CHECK(YbBegin(&link, &grant, 0) == YbOk);
        switch (i) {
        case 0: hw.dma = 1; break;
        case 1: hw.dma = 2; break;
        case 2: hw.fifoCtl = 0x80; break;
        case 3: hw.ier = 0; break;
        case 4: hw.ier = 3; break;
        case 5: hw.lsr = 0x20; break;
        case 6: hw.lsr = UINT32_MAX; break;
        case 7: inject(ack, sizeof(ack)); break;
        }
        CHECK(YbPioAttach(&pio, &port, &link) == YbHardware);
        CHECK(!hw.written && !hw.read && !pio.active);
    }
    fresh();
    CHECK(YbBegin(&link, &grant, 0) == YbOk);
    CHECK(YbPioAttach(&pio, &port, &link) == YbOk);
    hw.rxCause = 1;
    inject(ack, sizeof(ack)); /* stale RX in LSR but no IIR cause yet */
    CHECK(tick(1) == YbOk && !hw.written && !hw.read);
    hw.rxCause = 4;
    CHECK(tick(2) == YbProtocol && !hw.written);
    for (unsigned state = 0; state < 8; ++state) {
        fresh();
        g = grant;
        g.txState = (uint8_t)state;
        CHECK(YbBegin(&link, &g, 0) == YbOk);
        CHECK(YbPioAttach(&pio, &port, &link) == YbOk && tick(0) == YbOk);
        CHECK(hw.written == sizeof(on) && hw.tx[0] == 0x80 + 8 * state);
        CHECK(!memcmp(hw.tx + 1, on + 1, sizeof(on) - 1));
    }
    puts("PASS grant/PIO/loopback/stale FIFO gates, 8 mandatory TX states");
}

static void handshakes(void)
{
    start();
    CHECK(YbWrite(&link, reset, sizeof(reset), 0) == YbNotReady);
    CHECK(YbBegin(&link, &grant, 0) == YbNotReady);
    for (unsigned i = 0; i < sizeof(ack); ++i) {
        CHECK(link.phase == YbOnReply && !hw.written);
        inject(ack + i, 1);
        CHECK(YbPioCapture(&pio) == YbIrqRx && tick(1) == YbOk);
    }
    CHECK(link.phase == YbProbeReply);
    expectTx(probeTx, sizeof(probeTx));
    CHECK(YbWrite(&link, reset, sizeof(reset), 1) == YbNotReady);
    for (unsigned i = 0; i < sizeof(version); ++i) {
        CHECK(link.phase == YbProbeReply);
        inject(version + i, 1);
        CHECK(tick(2) == YbOk);
    }
    CHECK(link.phase == YbOnline && !link.events.count);
    CHECK(YbShutdown(&link, 3) == YbOk && tick(3) == YbOk);
    expectTx(off, sizeof(off));
    CHECK(link.phase == YbOffReply && YbWrite(&link, reset, sizeof(reset), 3) == YbNotReady);
    inject(ack, sizeof(ack));
    CHECK(tick(4) == YbOk && link.phase == YbClosed);
    CHECK(tick(5) == YbNotReady && YbBegin(&link, &grant, 6) == YbNotReady);

    start();
    CHECK(tick(YB_TIMEOUT_MS - 1) == YbOk && link.phase == YbOnReply);
    CHECK(tick(YB_TIMEOUT_MS) == YbTimeout && !hw.written);
    inject(ack, sizeof(ack));
    unsigned before = hw.accesses;
    CHECK(tick(3000) == YbTimeout && hw.accesses == before && link.phase == YbFault);
    probing();
    CHECK(tick(1 + YB_TIMEOUT_MS) == YbTimeout);
    online();
    CHECK(YbShutdown(&link, 3) == YbOk && tick(3) == YbOk);
    CHECK(tick(3 + YB_TIMEOUT_MS) == YbTimeout);

    for (unsigned i = 0; i < sizeof(ack); ++i) {
        start();
        inject(ack, sizeof(ack));
        hw.rx[i] ^= 1;
        YB_RESULT r = tick(1);
        if (r == YbOk) /* a changed length may describe an incomplete frame */
            r = tick(YB_TIMEOUT_MS);
        CHECK(r != YbOk && link.phase == YbFault && !hw.written);
        if (i == 8)
            CHECK(r == YbRejected);
    }
    for (unsigned i = 4; i <= 10; ++i) {
        probing();
        inject(version, sizeof(version));
        hw.rx[i] ^= 1;
        YB_RESULT r = tick(2);
        if (r == YbOk)
            r = tick(YB_TIMEOUT_MS + 2);
        CHECK(r != YbOk && link.phase == YbFault);
        if (i == 10)
            CHECK(r == YbRejected);
    }
    start();
    inject(ack, sizeof(ack));
    inject(version, sizeof(version)); /* stale completion before probe TX */
    CHECK(tick(1) == YbProtocol && !hw.written);
    puts("PASS WMT on/probe/off, byte cuts, negative/stale replies and deadlines");
}

static void bthx(void)
{
    uint8_t out[64];
    size_t n;
    online();
    hw.lsr = 0;
    CHECK(YbWrite(&link, reset, sizeof(reset), 3) == YbOk);
    CHECK(tick(3) == YbOk && !hw.written && link.tx.size);
    CHECK(YbDiscardUnsent(&link) == YbOk && !link.tx.size);
    CHECK(tick(3) == YbOk && !hw.written);
    CHECK(YbWrite(&link, reset, sizeof(reset), 3) == YbOk);
    CHECK(YbShutdown(&link, 3) == YbBusy);
    hw.lsr = 0x20;
    hw.blockAt = 8;
    CHECK(tick(4) == YbOk && hw.written == 8 && link.tx.size);
    CHECK(YbWrite(&link, reset, sizeof(reset), 4) == YbBusy);
    hw.lsr = 0x20;
    CHECK(tick(5) == YbOk && link.tx.size);
    expectTx(resetTx, sizeof(resetTx));
    hw.lsr = 0x40;
    CHECK(tick(6) == YbOk && !link.tx.size);
    CHECK(YbRead(&link, 4, out, sizeof(out), &n) == YbEmpty && !n);
    CHECK(YbRead(&link, 2, out, sizeof(out), &n) == YbEmpty && !n);
    CHECK(YbRead(&link, 1, out, sizeof(out), &n) == YbInvalid);

    for (unsigned cut = 0; cut <= sizeof(complete); ++cut) {
        inject(complete, cut);
        CHECK(tick(7) == YbOk);
        if (cut < sizeof(complete))
            CHECK(YbRead(&link, 4, out, sizeof(out), &n) == YbEmpty && !n);
        inject(complete + cut, sizeof(complete) - cut);
        CHECK(tick(8) == YbOk);
        CHECK(YbRead(&link, 4, out, sizeof(eventOut)-1, &n) == YbSmall && !n);
        CHECK(YbRead(&link, 4, out, sizeof(out), &n) == YbOk);
        CHECK(n == sizeof(eventOut) && !memcmp(out, eventOut, n));
    }
    for (size_t i = 0; i < sizeof(reset); ++i)
        CHECK(YbWrite(&link, reset, i, 8) == YbInvalid);
    for (unsigned i = 0; i < 5; ++i) {
        uint8_t bad[sizeof(reset)];
        memcpy(bad, reset, sizeof(bad));
        bad[i] ^= 5;
        CHECK(YbWrite(&link, bad, sizeof(bad), 8) == YbInvalid);
    }
    const uint8_t badAcl[] = {4,0,0,0,2, 1,0,0xff,0xff};
    const uint8_t badCmd[] = {3,0,0,0,1, 1,0x10,1};
    CHECK(YbWrite(&link, badAcl, sizeof(badAcl), 8) == YbInvalid);
    CHECK(YbWrite(&link, badCmd, sizeof(badCmd), 8) == YbInvalid);
    CHECK(!link.tx.size && !hw.written);
    CHECK(YbWrite(&link, reset, sizeof(reset), 9) == YbOk);
    hw.lsr = 0x20; /* accepted but never drained */
    CHECK(tick(9) == YbOk && link.tx.size);
    CHECK(tick(9 + YB_TIMEOUT_MS) == YbTimeout && link.tx.size);
    puts("PASS packed BTHX lengths/directions, 8-byte FIFO, busy/drain and every event split");
}

static void fragments(void)
{
    /* First ACL header split, end with a second ACL and a partial event. */
    static const uint8_t wire[] = {
        0x80,0,4,0, 2,0x41,0x20,4, 0,0,
        0x80,0,12,0, 0,0xaa,0x80,0,0xff, 2,0x42,0x20,0,0, 4,0x0e, 0,0,
        0x80,0,5,0, 4,1,3,0x0c,0, 0,0
    };
    static const uint8_t acl0[] = {8,0,0,0,2, 0x41,0x20,4,0,0xaa,0x80,0,0xff};
    static const uint8_t acl1[] = {4,0,0,0,2, 0x42,0x20,0,0};
    uint8_t out[2052];
    size_t n;
    online();
    hw.rxCause = 0x40;
    for (unsigned cut = 1; cut <= sizeof(wire); ++cut) {
        for (unsigned at = 0; at < sizeof(wire); at += cut) {
            unsigned left = sizeof(wire) - at;
            inject(wire + at, cut < left ? cut : left);
            CHECK(tick(3) == YbOk);
        }
        CHECK(YbRead(&link, 4, out, sizeof(out), &n) == YbOk);
        CHECK(n == sizeof(eventOut) && !memcmp(out, eventOut, n));
        CHECK(YbRead(&link, 2, out, sizeof(out), &n) == YbOk);
        CHECK(n == sizeof(acl0) && !memcmp(out, acl0, n));
        CHECK(YbRead(&link, 2, out, sizeof(out), &n) == YbOk);
        CHECK(n == sizeof(acl1) && !memcmp(out, acl1, n));
    }
    /* A full-size H4 input across a 1999-byte STP frame and a 49-byte one. */
    uint8_t large[2060] = {0x80,7,0xcf,0, 2,0x34,0x20,0xfb,7};
    for (unsigned i = 0; i < 1994; ++i)
        large[9+i] = (uint8_t)(i + 17);
    large[2005] = 0x80;
    large[2007] = 49;
    for (unsigned i = 0; i < 49; ++i)
        large[2009+i] = (uint8_t)(1994 + i + 17);
    inject(large, sizeof(large));
    CHECK(YbPioCapture(&pio) == YbIrqRx && pio.count == 64);
    for (unsigned i = 0; i < 4; ++i)
        CHECK(tick(4) == YbOk);
    CHECK(YbRead(&link, 2, out, sizeof(out), &n) == YbOk && n == sizeof(out));
    CHECK(out[0] == 0xff && out[1] == 7 && out[4] == 2 && out[5] == 0x34);
    for (unsigned i = 0; i < 2043; ++i)
        CHECK(out[9+i] == (uint8_t)(i + 17));
    puts("PASS ACL/event interleave, queue wrap, split H4 headers, 1999-byte RX and 2048-byte H4");
}

static void txSizes(void)
{
    static const unsigned mtus[] = {6, 255, 256, 511, 1024, 1999};
    uint8_t record[2052] = {0xff,7,0,0,2, 0x55,0x20,0xfb,7};
    for (unsigned j = 9; j < sizeof(record); ++j)
        record[j] = (uint8_t)(j * 7 + 11);
    for (unsigned i = 0; i < sizeof(mtus)/sizeof(mtus[0]); ++i) {
        YB_GRANT g = grant;
        g.mtu = (uint16_t)mtus[i];
        fresh();
        CHECK(YbBegin(&link, &g, 0) == YbOk);
        CHECK(YbPioAttach(&pio, &port, &link) == YbOk && tick(0) == YbOk);
        expectTx(on, sizeof(on));
        inject(ack, sizeof(ack));
        CHECK(tick(1) == YbOk);
        expectTx(probeTx, sizeof(probeTx));
        inject(version, sizeof(version));
        CHECK(tick(2) == YbOk && link.phase == YbOnline);
        CHECK(YbWrite(&link, record, sizeof(record), 3) == YbOk);
        /* Deassert space at a burst boundary; the smallest frame is 12 bytes. */
        hw.blockAt = mtus[i] + 6 < 16 ? mtus[i] + 6 : 16;
        CHECK(tick(3) == YbOk && hw.written == hw.blockAt && link.tx.size);
        CHECK(YbDiscardUnsent(&link) == YbBusy); /* even between frames */
        hw.lsr = 0x40;
        for (unsigned j = 0; j < 64 && link.tx.size; ++j)
            CHECK(tick(4+j) == YbOk);
        CHECK(!link.tx.size);
        unsigned at = 0, done = 0;
        while (done < 2048) {
            unsigned count = 2048 - done;
            if (count > mtus[i])
                count = mtus[i];
            CHECK(at + count + 6 <= hw.written);
            CHECK(hw.tx[at] == 0x80 && hw.tx[at+1] == count / 256);
            CHECK(hw.tx[at+2] == count % 256 && !hw.tx[at+3]);
            CHECK(!memcmp(hw.tx + at + 4, record + 4 + done, count));
            CHECK(!hw.tx[at+4+count] && !hw.tx[at+5+count]);
            at += count + 6;
            done += count;
        }
        CHECK(at == hw.written && !link.events.count && !link.acls.count);
    }
    puts("PASS max ACL TX over six MTUs, 12-bit lengths, partial FIFO writes, H4 type once");
}

static void failures(void)
{
    for (unsigned n = 0; n <= 4095; ++n) {
        uint8_t h[] = { 0x80, (uint8_t)(n >> 8), (uint8_t)n, 0 };
        online();
        inject(h, sizeof(h));
        CHECK(tick(3) == (n && n < 2000 ? YbOk : YbProtocol));
    }
    static const uint8_t broken[][12] = {
        {0x88,0,3,0, 4,1,0, 0,0},       /* full-set sync, not mandatory RX */
        {0x80,0,3,1, 4,1,0, 0,0},       /* reserved byte */
        {0x80,0,3,0, 4,1,0, 1,0},       /* first trailer */
        {0x80,0,3,0, 4,1,0, 0,1},       /* second trailer */
        {0x80,0,5,0, 2,1,0,0xff,0xff, 0,0},
        {0x80,0,3,0, 1,1,0, 0,0},       /* outbound command on RX */
        {0x80,0,3,0, 3,1,0, 0,0},       /* unsupported SCO */
        {0x80,0x50,3,0, 4,1,0, 0,0},    /* not our channel */
        {0x80,0x80,3,0, 4,1,0, 0,0},
        {0x80,0x40,5,0, 2,6,1,0,0, 0,0} /* no WMT operation outstanding */
    };
    for (unsigned i = 0; i < sizeof(broken)/sizeof(broken[0]); ++i) {
        online();
        inject(broken[i], sizeof(broken[i]));
        CHECK(tick(3) == YbProtocol && link.phase == YbFault && !link.events.count);
    }
    online();
    const uint8_t partial[] = { 0x80,0,1,0, 4, 0,0 };
    inject(partial, sizeof(partial));
    CHECK(tick(3) == YbOk && YbShutdown(&link, 3) == YbBusy);
    const uint8_t progress[] = { 0x80,0,3,0, 0x13,0,4, 0,0 };
    for (unsigned i = 1; i <= 4; ++i) {
        inject(progress, sizeof(progress));
        CHECK(tick(3 + i * 1000) == YbOk && link.events.count == i);
    }
    CHECK(tick(4003 + YB_TIMEOUT_MS) == YbTimeout);
    online();
    for (unsigned i = 0; i <= YB_EVENTS; ++i)
        inject(complete, sizeof(complete));
    CHECK(tick(3) == YbOverflow);
    online();
    hw.read = 0;
    hw.end = YB_RING + 1;
    for (unsigned i = 0; i < YB_RING / 64; ++i)
        CHECK(YbPioCapture(&pio) == YbIrqRx);
    CHECK(YbPioCapture(&pio) == YbIrqFault && tick(3) == YbOverflow);
    CHECK(hw.read == YB_RING && !hw.written);
    online();
    CHECK(YbWrite(&link, reset, sizeof(reset), 3) == YbOk);
    hw.dma = 2;
    CHECK(tick(3) == YbHardware && !hw.written);
    online();
    hw.rxCause = UINT32_MAX;
    inject(complete, sizeof(complete));
    CHECK(tick(3) == YbHardware && !hw.read);
    puts("PASS all 4096 STP lengths, corrupt streams, H4 timeout, overflow and mode loss");
}

int main(void)
{
    gates();
    handshakes();
    bthx();
    fragments();
    txSizes();
    failures();
    puts("PASS transport and PIO vectors (no device or Windows runtime)");
    return 0;
}
