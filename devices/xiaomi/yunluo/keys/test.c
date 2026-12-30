// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include "buttons.h"
typedef unsigned short USHORT;
typedef uint32_t ULONG;
typedef struct { uint32_t d1; uint16_t d2, d3; uint8_t d4[8]; } GUID;
#include "yunluo_fg.h"
#include "gauge.h"
#include "rails.h"

typedef struct {
    unsigned state, data, wdata, top, control, suppress, fail, mode, writes, ticks;
    unsigned values[16], addr[16], ignore, stuck, badFeedback;
    unsigned short regs[0x2000];
} MODEL;
static MODEL m;
static unsigned yk_read(void *base, unsigned offset)
{
    assert(base == &m);
    if (offset == YK_STATUS) return m.state << 1;
    assert(offset == YK_DATA && m.state == 6);
    return m.data;
}
static void yk_write(void *base, unsigned offset, unsigned value)
{
    assert(base == &m);
    if (offset == YK_VLDCLR) { assert(value == 1 && m.state == 6); m.state = 0; return; }
    assert(m.state == 0);
    if (offset == YFG_DATA) { m.wdata = value; return; }
    assert(offset == YK_CMD);
    if (value == (0x20000000 | YFG_CTRL)) {
        assert(m.writes < 16);
        m.values[m.writes++] = m.wdata;
        assert(m.wdata == 0 || m.wdata == 1 || m.wdata == 8);
        m.control = m.wdata;
        if (m.wdata == 1 && !m.mode) m.control |= 0x8000;
        return;
    }
    if (value & (1u << 29)) {
        unsigned reg = value ^ (1u << 29);
        assert(reg == 0x1508 || reg == 0x1bc8 || reg == 0x1526 || reg == 0x1bf4);
        assert(m.writes < 16);
        m.addr[m.writes] = reg;
        m.values[m.writes++] = m.wdata;
        if (reg == m.ignore) return;
        m.regs[reg] = m.wdata;
        if (reg != m.stuck && reg == 0x1508) m.regs[0x1520] = m.wdata & 1;
        if (reg != m.stuck && reg == 0x1bc8) m.regs[0x1be4] = m.wdata & 1;
        if (!m.badFeedback && reg == 0x1bf4) m.regs[0x1be2] = (m.wdata & 127) << 8;
        return;
    }
    if (m.suppress || value == m.fail) return;
    m.state = 6;
    switch (value) {
    case 0x1526: case 0x1508: case 0x1520: case 0x1bf4:
    case 0x1bc8: case 0x1be4: case 0x1be2: m.data = m.regs[value]; break;
    case YK_TOPSTATUS: m.data = m.top; break;
    case 0xe0a: m.data = 0x40; break;
    case 0xd9a: m.data = 98u << 9; break;
    case 0xd0a: m.data = m.control; break;
    case 0xd8a: m.data = 0x1234; break;
    case 0xd14: m.data = 0xabcd; break;
    case 0xd16: m.data = 0x9876; break;
    default: assert(0);
    }
}
static void yk_delay_us(void) { ++m.ticks; }
static YK_SAMPLES s;
static unsigned char sent[3];
static void sample(unsigned n, unsigned top, unsigned mem)
{
    m.top = top;
    while (n--) yk_sample(&s, &m, 1, mem);
}
static void expect(unsigned id, unsigned bits)
{
    YK_REPORT r = yk_next(&s, sent);
    assert(r.id == id && r.bits == bits);
    sent[r.id] = r.bits;
}
static void test_rails(void)
{
    YK_RAILS r = {0};
    unsigned char pending = 0;
    m = (MODEL){0};
    m.regs[0x1526] = 0x800c; m.regs[0x1bf4] = 0x4022;
    m.regs[0x1508] = 0x80;
    assert(rails_on(&m, &pending, &r));
    assert(m.values[0] == 0x8014 && m.values[1] == 0x4028);
    assert(m.addr[2] == 0x1508 && m.values[2] == 0x81 && m.addr[3] == 0x1bc8);
    assert(!rails_on(&m, &pending, &r) && m.writes == 4);
    m.stuck = 0x1bc8;
    assert(!rails_off(&m, &pending, &r) && r.enabled == 3 && m.regs[0x1508] == 0x81);
    m.stuck = 0;
    assert(rails_off(&m, &pending, &r) && !r.enabled && !r.modified);
    assert(m.addr[5] == 0x1bc8 && m.addr[6] == 0x1508 && m.values[6] == 0x80);
    assert(m.regs[0x1526] == 0x800c && m.regs[0x1bf4] == 0x4022);
    for (unsigned i = 0; i < 2; ++i) {
        m = (MODEL){0}; m.ignore = yk_sel[i];
        assert(!rails_on(&m, &pending, &r) && !r.enabled && !r.modified);
        m = (MODEL){0}; m.stuck = yk_en[i];
        assert(!rails_on(&m, &pending, &r) && !r.enabled && !r.modified);
        assert(!m.regs[0x1508] && !m.regs[0x1bc8]);
    }
    m = (MODEL){.badFeedback=1};
    assert(!rails_on(&m, &pending, &r) && !r.enabled && !r.modified);
    m = (MODEL){.state=6};
    assert(!rails_on(&m, &pending, &r) && m.state == 6 && !m.writes);
    m.state = 0; m.regs[0x1508] = m.regs[0x1520] = 1;
    assert(!rails_on(&m, &pending, &r) && !m.writes);
    m.regs[0x1bc8] = m.regs[0x1be4] = 1;
    m.regs[0x1526] = 19; m.regs[0x1bf4] = 40; m.regs[0x1be2] = 40 << 8;
    assert(!rails_on(&m, &pending, &r));
    m.regs[0x1526] = 20;
    assert(rails_on(&m, &pending, &r) && rails_off(&m, &pending, &r) && !m.writes);
    puts("PASS: VGPU/VSRAM selectors, order, ACK timeouts, rollback and firmware ownership");
}
int main(void)
{
    (void)GUID_YUNLUO_FG;
    test_rails();
    m = (MODEL){0};
    sample(4, 1, 0xfdfe); expect(0, 0); // boot with all buttons held
    sample(2, 0xb, 0xffff);
    sample(1, 3, 0xffff); sample(1, 0xb, 0xffff); expect(0, 0);
    sample(2, 3, 0xffff); expect(1, 1);
    sample(2, 3, 0xfdfe); expect(1, 3);
    sample(2, 9, 0xfdfe); expect(2, 1); expect(1, 2); expect(0, 0);
    m.suppress = 1;
    sample(1, 0, 0xffff); expect(0, 0);
    sample(4, 0, 0xffff); expect(2, 0); expect(1, 0);
    assert(m.ticks == 200);
    m.suppress = 0; m.state = 6; sample(1, 9, 0xffff);
    assert(!m.state); // late reply drained
    sample(2, 9, 0xffff); expect(0, 0);
    sample(2, 0xb, 0xffff); sample(2, 9, 0xffff); expect(2, 1);
    sample(2, 0xb, 0xffff); expect(2, 0);
    m.state = 6; sample(2, 0xb, 0xffff); assert(m.state == 6); // foreign reply untouched
    m.state = 0;
    YUNLUO_FG_SNAPSHOT out;
    unsigned char cleanup = 0;
    yfg_snapshot(&m, &s.pending, &cleanup, &out);
    assert(out.Valid == 3 && out.Baton == 0x40 && (out.Info >> 9) == 98 && out.CurrentRaw == 0x1234);
    assert(out.CarLo == 0xabcd && out.CarHi == 0x9876 && !cleanup);
    assert(m.writes == 3 && m.values[0] == 1 && m.values[1] == 8 && !m.values[2]);
    m.control = 0x20;
    yfg_snapshot(&m, &s.pending, &cleanup, &out);
    assert(out.Valid == YFG_INFO && m.writes == 3);
    m.control = 0; m.mode = 1;
    yfg_snapshot(&m, &s.pending, &cleanup, &out);
    assert(out.Valid == YFG_INFO && m.writes == 6 && !cleanup && !m.control);
    m.mode = 0; m.fail = 0xd14;
    yfg_snapshot(&m, &s.pending, &cleanup, &out);
    assert(out.Valid == YFG_INFO && m.writes == 9 && !cleanup && !m.control);
    m.fail = 0xe0a;
    yfg_snapshot(&m, &s.pending, &cleanup, &out);
    assert(!out.Valid && m.writes == 9);
    puts("PASS: yunluo button mapping, debounce, timeout, PMIC ownership and FG latch cleanup");
}
