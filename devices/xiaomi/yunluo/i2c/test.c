// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host MMIO model; run from the driver repo with make -f devices/xiaomi/yunluo/i2c/Makefile test
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static unsigned yi_rd16(uint8_t *p);
static void yi_wr16(uint8_t *p, unsigned v);
static unsigned yi_rd32(uint8_t *p);
static void yi_wr32(uint8_t *p, unsigned v);
static uint8_t yi_rd8(uint8_t *p);
static void yi_wr8(uint8_t *p, uint8_t v);
static void yi_stall(unsigned us);
static void yi_sleep(void);
static uint64_t yi_now_us(void);
static int yi_cancelled(void *request);
#include "controller.h"

static struct {
    uint8_t ctl[YI_CTL_SIZE], gate[YI_GATE_SIZE];
    unsigned regs[YI_CTL_SIZE / 2], cg, sets, clears, accesses, writes;
    int gated, reject_gate, wedged, drop;
    unsigned starts, resets, command, pending, event, next, sleeps;
    uint8_t tx[YI_FIFO];
    unsigned sent, received;
    uint64_t now, cancel_at;
} sim;
#define CSR(off) sim.regs[(off) / 2]

static YI_BUS model(int bus7)
{
    memset(&sim, 0, sizeof(sim));
    sim.cg = 0x80u | bus7;
    sim.gated = bus7;
    sim.drop = -1;
    sim.event = 1;
    sim.cancel_at = UINT64_MAX;
    YI_BUS bus = {.ctl = sim.ctl, .gate = bus7 ? sim.gate : NULL};
    return bus;
}

static unsigned yi_rd32(uint8_t *p)
{
    assert(sim.gated && p == sim.gate);
    return sim.cg;
}

static void yi_wr32(uint8_t *p, unsigned v)
{
    assert(sim.gated && v == 1); // never clobber any other gate
    if (p == sim.gate + 4) {
        ++sim.clears;
        if (!sim.reject_gate) sim.cg &= ~1u;
    } else {
        assert(p == sim.gate + 8 && !(CSR(0x24) & 1));
        ++sim.sets;
        sim.cg |= 1;
    }
}

static int offset(uint8_t *p)
{
    assert(!(sim.cg & 1));
    ++sim.accesses;
    ptrdiff_t off = p - sim.ctl;
    assert(off >= 0 && off < YI_CTL_SIZE && !(off & 3));
    return (int)off;
}

static unsigned yi_rd16(uint8_t *p)
{
    int off = offset(p);
    assert(off && off <= 0xec);
    if (off == 0x0c && sim.pending) {
        CSR(off) |= sim.event;
        if ((sim.event & 1) && !sim.wedged) {
            CSR(0x24) &= ~1u;
            sim.pending = 0;
        }
        sim.event = sim.next;
        sim.next = 0;
    }
    return CSR(off);
}

static void yi_wr16(uint8_t *p, unsigned v)
{
    int off = offset(p);
    ++sim.writes;
    assert(v <= 0xffff);
    if (sim.drop == off) return;
    switch (off) {
    case 0x08: assert(!v); break;
    case 0x0c: CSR(off) &= ~v; return;
    case 0x10: assert(v == 0x28 || v == 0x3a); break;
    case 0x14: case 0x18: case 0x1c: case 0x20: case 0x28: case 0x2c:
    case 0x30: case 0x34: case 0x3c: case 0x44: case 0x48: case 0x90: case 0x94:
        break;
    case 0x24:
        if (v) {
            assert(!sim.pending && !CSR(0x08) && !CSR(0x0c));
            ++sim.starts;
            sim.command = v;
            sim.pending = 1;
        } else if (sim.wedged) return;
        break;
    case 0x38:
        assert(v == 1);
        sim.sent = sim.received = 0;
        break;
    case 0x50:
        assert(v <= 1);
        if (v) {
            ++sim.resets;
            if (!sim.wedged) {
                sim.pending = 0;
                memset(sim.regs, 0, sizeof(sim.regs));
            }
        }
        break;
    default: assert(0 && "unexpected register write");
    }
    CSR(off) = v;
}

static void yi_wr8(uint8_t *p, uint8_t v)
{
    assert(!offset(p) && sim.sent < 16 && !sim.pending);
    sim.tx[sim.sent++] = v;
}

static uint8_t yi_rd8(uint8_t *p)
{
    assert(!offset(p) && sim.received < 16 && !sim.pending);
    return (uint8_t)(0xa0 + sim.received++);
}

static uint64_t yi_now_us(void) { return sim.now; }
static void yi_stall(unsigned us) { assert(us && us <= 10); sim.now += us; }
static void yi_sleep(void) { ++sim.sleeps; sim.now += 100; }
static int yi_cancelled(void *request) { assert(request == &sim); return sim.now >= sim.cancel_at; }

static void resources(void)
{
    assert(yi_layout(3, 0x11015000, 4096, 0, 0));
    assert(yi_layout(7, 0x11f00000, 4096, 0x11f01e00, 12));
    assert(!yi_layout(3, 0x11015000, 4096, 0x1101b000, 4096));
    assert(!yi_layout(7, 0x11f00000, 4096, 0, 0));
    assert(!yi_layout(7, 0x11f00000, 4096, 0x11f01e00, 16));
    assert(!yi_layout(7, 0x11f00000, 4095, 0x11f01e00, 12));
    assert(!yi_layout(7, 0x11f00000, 4096, 0x10001080, 12));
    assert(!yi_layout(3, 0x11f00000, 4096, 0x11f01e00, 12));
    assert(!yi_layout(3, 0x111015000ull, 4096, 0, 0));
    assert(!yi_layout(3, 0x11017000, 4096, 0, 0));
    assert(!yi_layout(0, 0x11e00000, 4096, 0, 0));
}

static void connections(void)
{
    // I2cSerialBusV2 (0x50, ControllerInitiated, 400000, AddressingMode7Bit,
    //                 "\\_SB.I2C7", 0, ResourceConsumer, , Exclusive)
    uint8_t acpi[] = {0x8e,25,0,2,0,1,2,0,0,1,6,0,0x80,0x1a,6,0,0x50,0,
                      '\\','_','S','B','.','I','2','C','7',0};
    YI_TARGET t;
    assert(yi_target(acpi, sizeof(acpi), &t) && t.speed == 400000 && t.address == 0x50);
    for (unsigned n = 0; n < sizeof(acpi); ++n) assert(!yi_target(acpi, n, &t));
    acpi[3] = 1;
    acpi[12] = 0xa0; acpi[13] = 0x86; acpi[14] = 1;
    assert(yi_target(acpi, sizeof(acpi), &t) && t.speed == 100000);
    const uint8_t bad[][2] = {{0,0x8c},{1,14},{3,3},{5,2},{6,3},{6,6},{7,1},{9,2},
                              {10,5},{10,30},{12,0},{16,0},{16,7},{16,0x78},{17,1}};
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        uint8_t *p = acpi + bad[i][0], saved = *p;
        *p = bad[i][1];
        assert(!yi_target(acpi, sizeof(acpi), &t));
        *p = saved;
    }
    assert(yi_segment(1,0,1,16,0) && yi_segment(1,0,0,1,0));
    assert(yi_segment(2,0,0,16,0) && yi_segment(2,1,1,16,0));
    assert(!yi_segment(2,0,1,1,0) && !yi_segment(2,1,0,1,0));
    assert(!yi_segment(0,0,0,1,0) && !yi_segment(3,0,0,1,0));
    assert(!yi_segment(1,0,1,0,0) && !yi_segment(1,0,1,17,0));
    assert(!yi_segment(2,1,1,1,5) && !yi_segment(1,0,0,SIZE_MAX,0));
}

static void clocks(void)
{
    YI_TIMING t;
    assert(!yi_timing(0,100000,&t) && !yi_timing(190000001,100000,&t));
    assert(!yi_timing(26000000,0,&t) && !yi_timing(26000000,1000000,&t));
    for (unsigned hz = 26000000; hz <= 190000000; hz += 125000) {
        for (unsigned speed = 100000; speed <= 400000; speed *= 4) {
            assert(yi_timing(hz, speed, &t));
            unsigned div = (t.div & 0xff) + 1, sample = (t.high >> 8) + 1;
            unsigned hi = (t.high & 63) + 1, lo = (t.low & 63) + 1;
            assert(t.div >> 8 == div - 1 && sample <= 8 && t.low >> 6 == sample - 1);
            unsigned period = div * sample * (hi + lo);
            assert((uint64_t)period * speed >= hz && hz / period > speed * 9 / 10);
            uint64_t ns = 1000000000ull * div;
            assert(ns * sample * lo / hz >= (speed == 100000 ? 5200 : 1450));
            assert(ns * sample * hi / hz >= (speed == 100000 ? 4000 : 600));
            assert(t.ext <= 0xffff && ns * (t.ext >> 8) / hz >= (speed == 100000 ? 5200 : 750));
            assert(ns * sample * (t.sda & 0xfff) / hz <= (speed == 100000 ? 2950 : 750));
        }
    }
}

static void power(void)
{
    YI_BUS b = model(1);
    assert(yi_power_up(&b, 0) == YiOffline && !sim.accesses && !sim.clears);
    sim.reject_gate = 1;
    assert(yi_power_up(&b, 26000000) == YiHardware && !sim.accesses && sim.now == 50);
    b = model(1);
    assert(yi_power_up(&b, 26000000) == YiOk && b.online && !sim.starts && sim.cg == 0x80);
    assert(sim.clears == 1 && CSR(0x34) == 3 && !CSR(0x08));
    yi_power_down(&b);
    assert(!b.online && sim.sets == 1 && sim.cg == 0x81);
    sim.cg = 0x80;
    assert(yi_power_up(&b, 124800000) == YiOk);
    yi_power_down(&b);
    assert(sim.sets == 1 && sim.clears == 1 && sim.cg == 0x80);
    b = model(0);
    CSR(0x24) = 1;
    assert(yi_power_up(&b, 26000000) == YiBusy && !sim.writes);
    CSR(0x24) = 0; CSR(0xec) = 0x8000;
    assert(yi_power_up(&b, 26000000) == YiBusy && !sim.writes);
    b = model(1);
    sim.drop = 0x20;
    assert(yi_power_up(&b, 26000000) == YiHardware && !b.online && sim.sets == 1);
}

static const YI_TARGET fast = {0x50, 400000}, slow = {0x1c, 100000};

static void transfers(void)
{
    YI_BUS b = model(0);
    YI_TRANSFER x = {0};
    uint8_t addr[2] = {0x12, 0x34}, data[16] = {0};
    assert(!yi_append(&x, 0, NULL, 2) && !yi_append(&x, 0, addr, 0));
    assert(yi_append(&x, 0, addr, 1) && yi_append(&x, 0, addr + 1, 1));
    assert(yi_transfer(&b, &slow, &x, &sim) == YiOffline && !sim.accesses);
    assert(yi_power_up(&b, 26000000) == YiOk);
    YI_TARGET disconnected = {0};
    assert(yi_transfer(&b, &disconnected, &x, &sim) == YiInvalid && !sim.starts);
    x.tx_count = 17;
    assert(yi_transfer(&b, &slow, &x, &sim) == YiInvalid && !sim.starts);
    x.tx_count = 2;
    CSR(0x0c) = 0x1f;
    assert(yi_transfer(&b, &slow, &x, &sim) == YiOk);
    assert(sim.sent == 2 && !memcmp(sim.tx,addr,2) && !sim.received && sim.command == 0x4001);
    assert(CSR(0x94) == 0x38 && CSR(0x10) == 0x28 && CSR(0x14) == 2 && CSR(0x18) == 1);
    assert(!CSR(0x44) && CSR(0x20) == b.standard.high);
    assert(yi_append(&x, 1, data, 3) && yi_append(&x, 1, data + 3, 13));
    assert(!yi_append(&x, 1, data, 1));
    sim.event = 0x10; sim.next = 1;
    assert(yi_transfer(&b, &fast, &x, &sim) == YiOk);
    assert(sim.starts == 2 && sim.command == 1 && CSR(0x94) == 0xa0 && CSR(0x10) == 0x3a);
    assert(CSR(0x14) == 2 && CSR(0x44) == 16 && CSR(0x18) == 2 && CSR(0x20) == b.fast.high);
    assert(sim.sent == 2 && !memcmp(sim.tx,addr,2) && sim.received == 16);
    for (unsigned i = 0; i < 16; ++i) assert(data[i] == 0xa0 + i);
    x.tx_count = 0;
    sim.event = 1;
    assert(yi_transfer(&b, &fast, &x, &sim) == YiOk);
    assert(!sim.sent && sim.received == 16 && sim.command == 0x4001 && CSR(0x94) == 0xa1);
    assert(CSR(0x14) == 16 && !CSR(0x44) && CSR(0x18) == 1 && CSR(0x10) == 0x28);
    assert(yi_append(&x, 0, data, 16) && !yi_append(&x, 0, data, 1));
    sim.event = 1;
    assert(yi_transfer(&b, &fast, &x, &sim) == YiOk);
    assert(sim.starts == 4 && sim.sent == 16 && sim.received == 16 && !sim.resets);
    yi_power_down(&b);
    assert(!sim.sets && !sim.clears);
}

static void recovery(void)
{
    YI_BUS b = model(1);
    YI_TRANSFER x = {.tx_count = 1, .tx = {0x0f}};
    uint8_t byte = 0xcc;
    assert(yi_append(&x, 1, &byte, 1) && yi_power_up(&b, 26000000) == YiOk);
    sim.cancel_at = 0;
    assert(yi_transfer(&b, &fast, &x, &sim) == YiCancelled && !sim.starts && !sim.resets);
    sim.cancel_at = UINT64_MAX;
    CSR(0x24) = 1;
    assert(yi_transfer(&b, &fast, &x, &sim) == YiBusy && !sim.starts && !sim.resets);
    CSR(0x24) = 0;
    sim.event = 2; sim.next = 1;
    assert(yi_transfer(&b, &fast, &x, &sim) == YiNack && byte == 0xcc && b.online);
    sim.event = 5;
    assert(yi_transfer(&b, &fast, &x, &sim) == YiNack && sim.starts == 2 && sim.resets == 2);
    sim.event = 9;
    assert(yi_transfer(&b, &fast, &x, &sim) == YiArbitration && sim.starts == 3);
    assert(byte == 0xcc && b.online && !CSR(0x0c) && CSR(0x20) == b.standard.high);
    sim.event = 0;
    uint64_t start = sim.now;
    assert(yi_transfer(&b, &fast, &x, &sim) == YiTimeout && sim.sleeps && byte == 0xcc);
    assert(sim.now - start >= 20000 && sim.now - start < 20200 && sim.starts == 4 && b.online);
    sim.cancel_at = sim.now + 40;
    assert(yi_transfer(&b, &fast, &x, &sim) == YiCancelled && byte == 0xcc && sim.resets == 5);
    sim.cancel_at = UINT64_MAX;
    sim.event = 1;
    assert(yi_transfer(&b, &fast, &x, &sim) == YiOk && byte == 0xa0 && sim.starts == 6);
    sim.wedged = 1;
    sim.event = 1; // even DONE cannot hide a stuck START bit
    assert(yi_transfer(&b, &fast, &x, &sim) == YiTimeout && !b.online && sim.starts == 7);
    assert(yi_transfer(&b, &fast, &x, &sim) == YiOffline && sim.starts == 7);
    yi_power_down(&b);
    assert(!sim.sets);
    b = model(0);
    assert(yi_power_up(&b, 26000000) == YiOk);
    sim.drop = 0x94;
    assert(yi_transfer(&b, &fast, &x, &sim) == YiHardware && !sim.starts && !b.online);
}

int main(void)
{
    resources(); connections(); clocks(); power(); transfers(); recovery();
    puts("PASS: resources, ACPI targets, 2626 clock cases, D0/gates, PIO/WRRD, faults/recovery");
    return 0;
}
