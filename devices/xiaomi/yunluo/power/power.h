// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// All register indices are internal. No pass-through IOCTL, detection scan,
// DP/DM negotiation, CC role change, OTG, GPIO or PWRAP access here.
typedef struct {
    int mv, ma, has_current, online, charging, done, capacity;
} YP_SAMPLE;

typedef struct {
    int shot, have_car, car, remaining, seeded, write_failed;
} YP_STATE;

// Android yunluo /sys/class/power_supply/mtk-gauge/device/of_node/
// battery0_profile_t1 (25 C), decimated (0.1 mV, discharged 0.1 mAh).
// NOT MiCode's generic 3022 mAh table. Voltage-only fallback is approximate,
// especially under load. Mean dQ-weighted voltage of all 100 points: 3942 mV.
#define YP_MAH 8000
#define YP_MEAN_MV 3942
#define YP_MWH (YP_MAH*YP_MEAN_MV/1000)
static int yp_ocv(int mv)
{
    static const uint16_t voltage[]={44265,43719,43173,42562,41942,41343,40778,
        40260,39789,39160,38741,38455,38224,38040,37876,37646,37434,37116,
        36927,36912,36880,36789,36509,36027,35382,34490,32971,28525};
    static const int used[]={0,4002,8004,12006,16007,20009,24011,28013,32015,
        36017,40018,44020,48022,52024,56026,60028,64029,68031,72033,72833,
        73634,74434,75235,76035,76835,77636,78436,79236};
    int v=mv*10;
    if (v<=33500) return 0; // PMIC_MIN_VOL
    if (v>=voltage[0]) return 80000;
    for (unsigned i=1;i<sizeof(voltage)/sizeof(voltage[0]);++i) {
        if (v>=voltage[i]) {
            int q=used[i-1]+(voltage[i-1]-v)*(used[i]-used[i-1])/(voltage[i-1]-voltage[i]);
            return 80000-q;
        }
    }
    return 0;
}

// mt6358-gauge.c + mt6358_battery.ko, one's complement; yunluo R_FG=50
// (0.1 mOhm), CAR_TUNE_VALUE=100%, no per-unit Android calibration assumed.
static int yp_current(unsigned raw)
{
    int code=raw>32767 ? (int)raw-65535 : (int)raw;
    return (int)((int64_t)code*381470*2/1000000);
}

static int yp_coulomb(unsigned lo, unsigned hi)
{
    int code=(int)((lo>>11)|((hi&0x7fff)<<5));
    if (!code || code==0xfffff) return 0;
    if (hi&0x8000) code-=0xfffff;
    return (int)((int64_t)code*108507*2/100000); // 0.1 mAh, NOT absolute SOC
}

static int yp_estimate(YP_STATE *s, YP_SAMPLE *a, const YUNLUO_FG_SNAPSHOT *fg)
{
    int latch=(fg->Valid & YFG_LATCH)!=0;
    int car=yp_coulomb(fg->CarLo,fg->CarHi);
    int ocv=a->mv ? yp_ocv(a->mv) : -1;
    int boot=(fg->Valid & YFG_INFO) ? fg->Info>>9 : 0;
    a->has_current=latch;
    if (latch) a->ma=yp_current(fg->CurrentRaw);
    if (!s->seeded) {
        // CON0_SOC is a persisted hint, not a continuously updated gauge.
        if (ocv<0) return 0;
        int delta=boot*800-ocv;
        s->remaining=boot>0 && boot<=100 && delta>=-8000 && delta<=8000 ? boot*800 : ocv;
        s->seeded=1;
    } else if (latch && s->have_car) {
        int delta=car-s->car;
        // A reset or wrap cannot legitimately move 1% in one 3 s interval.
        if (delta>-800 && delta<800) s->remaining+=delta;
        else if (ocv>=0) s->remaining=ocv;
        else return 0;
    } else if (ocv>=0) {
        s->remaining=(7*s->remaining+ocv+4)/8;
    } else return 0;
    s->have_car=latch;
    s->car=car;
    if (a->done && a->mv>=4390) s->remaining=80000;
    if (s->remaining>80000) s->remaining=80000;
    if (s->remaining<0 || (a->mv && a->mv<=3350)) s->remaining=0;
    a->capacity=(s->remaining*YP_MEAN_MV+5000)/10000;
    return 1;
}

static int yp_source(YP_BUS *bus)
{
    uint8_t id,cc;
    // WUSB3801 STATUS describes the partner, not the local role. Do not
    // acknowledge its read-to-clear interrupt register or drive VBUS.
    if (!yp_xfer(bus,1,0,&id) || (id&7)!=6 || !yp_xfer(bus,4,0,&cc)) return 0;
    return (cc&0x9c)==0x88 && ((cc&3)==1 || (cc&3)==2);
}

static int yp_read(YP_BUS *b, unsigned reg, uint8_t *v) { return yp_xfer(b,reg,0,v); }

// Last-line write allowlist. Recheck the previous byte immediately before
// writing; fail closed on any change. Do not retry an ambiguous write.
static int yp_update(YP_BUS *b, unsigned reg, unsigned old, unsigned next)
{
    uint8_t before,after;
    unsigned pulse=0;
    switch (reg) {
    case 2: // one conversion only; never replay FORCE_DPDM
        if ((old&0xc2) || next!=(old|0x80)) return 0;
        // CONV_START must latch active before we trust the following sample.
        break;
    case 3: // kick only; preserve CHG_CONFIG and the system minimum voltage
        if ((old&0x70)!=0x10 || next!=(old|0x40)) return 0;
        pulse=0x40;
        break;
    case 4: // xiaomi-mt6789-common.dtsi usb_charger_current=512000 uA
        if ((old&0x80) || next!=512/64 || next>=old) return 0;
        break;
    case 6: // never exceed the device's actual 4416 mV CV, never raise CV
        if (next!=(((4416-3840)/16<<2)|(old&3)) || next>=old) return 0;
        break;
    default: return 0;
    }
    return yp_read(b,reg,&before) && before==old && yp_xfer(b,reg,next,0) &&
           yp_read(b,reg,&after) && (after&~pulse)==(next&~pulse);
}

// Cooperate with an already-enabled hardware charger. Refuse to start a
// disabled charger: no authenticated pack-temperature ADC/configuration yet.
// Never bypass NTC, thermal regulation, watchdog, termination, safety timer,
// upstream IINLIM or CE. Only reduce existing limits, never restore a higher
// setting. Autonomous chip protection remains active while Windows sleeps.
static int yp_charger(YP_BUS *b, YP_STATE *s, YP_SAMPLE *a, int source,
                      const YUNLUO_FG_SNAPSHOT *fg)
{
    uint8_t id,adc,power,status,fault,live,bat,vbus;
    if (!yp_read(b,0x14,&id) || (id&0xb8)!=0x18 || // PN=3, no REG_RST
        !yp_read(b,2,&adc) || !yp_read(b,3,&power) || !yp_read(b,11,&status) ||
        !yp_read(b,12,&fault) || !yp_read(b,12,&live) || !yp_read(b,14,&bat) ||
        !yp_read(b,17,&vbus)) return 0;
    int valid=(adc&0x40) || (s->shot && !(adc&0x80));
    if (valid) s->shot=0; // a completed conversion is consumable exactly once
    unsigned port=status>>5, phase=(status>>3)&3;
    a->online=(status&4) && port && port!=7 && !(power&0x20);
    a->charging=a->online && (phase==1 || phase==2) && (power&0x10) && !(live&0x38);
    a->done=a->online && phase==3 && !live;
    if (valid && (bat&127) && (bat&127)<127) a->mv=2304+20*(bat&127);
    if (s->write_failed || (power&0x60) || port==7 || (adc&2) ||
        ((fg->Valid&YFG_INFO) && (fg->Baton&2))) return 1;
    // No conversion sleeps on a WDF worker. Consume only the next completed
    // sample. Existing continuous conversion is left exactly as found.
    if (!(adc&0xc0)) {
        if (!yp_update(b,2,adc,adc|0x80)) goto uncertain;
        s->shot=1;
    }
    if (!a->online || !source || !a->mv || a->mv>4416 || !(power&0x10) ||
        fault || live || (bat&0x80) || !(vbus&0x80) || port>3 ||
        !(fg->Valid&YFG_INFO)) return 1;
    uint8_t input,current,term,cv,timer,other,check;
    if (!yp_read(b,0,&input) || !yp_read(b,4,&current) || !yp_read(b,5,&term) ||
        !yp_read(b,6,&cv) || !yp_read(b,7,&timer) || !yp_read(b,9,&other) ||
        !yp_read(b,11,&check)) return 0;
    if (check!=status || (input&0x80) || (other&0xa3) || !current || current>79 ||
        (term&15)>6 || (timer&0x88)!=0x88 || (cv>>2)>48) return 1;
    if ((cv>>2)>36 && !yp_update(b,6,cv,(36<<2)|(cv&3))) goto uncertain;
    if (current>8 && !yp_update(b,4,current,8)) goto uncertain;
    if ((timer&0x30) && !yp_update(b,3,power,power|0x40)) goto uncertain;
    return 1;
uncertain:
    s->write_failed=1; // inhibit further writes until the device is restarted
    return 0;
}
