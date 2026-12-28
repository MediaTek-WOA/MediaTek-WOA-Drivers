/* MT6789 AH8 ownership helper for the r7 Windows miniport.
 * Include after YU_ADAPTER, read_reg() and write_reg(). Caller owns serialized
 * PASSIVE initialization, maps 0x11270000/0x2300, and has stopped empty queues.
 * No registry persistence is performed here. Retain this record in the RAM
 * journal and flush after the final NOP/device-init outcome.
 *
 * Source: selected yunluo stock kernel d92da041e3ad824c273877abeeeb07c145c37d02,
 * ufs-mediatek.c344-426,2242-2258; ufs-mediatek.h25-32,72-97.
 * Only writes AHIT and the vendor debug-observation selector. No HCE, clocks,
 * PHY, refclk, SMC, DME/HIBER, PA, gear or reset writes.
 */
typedef enum YU_MTK_PAUSE_RESULT {
    YuMtkPauseUp = 0,        /* Still requires DP/list readiness/NOP/fDeviceInit. */
    YuMtkPauseNeedsLink,     /* DISABLED/DOWN/CFG without observed H8 transition. */
    YuMtkPauseLost,
    YuMtkPauseFatal,
    YuMtkPauseHceOff,
    YuMtkPauseAhitNotPaused,
    YuMtkPauseIdleTimeout,
    YuMtkPauseExitTimeout,
    YuMtkPauseUnknown
} YU_MTK_PAUSE_RESULT;

typedef struct YU_MTK_PAUSE_RECORD {
    ULONG ahitBefore, ahitAfter, hwVersion, selectorBefore, selectorAfter;
    ULONG probeBefore, probeAfter, hce, hcs, interruptStatus;
    ULONG initialHce, initialHcs, initialInterruptStatus;
    ULONG idleDelayUs, exitDelayUs, sawH8;
} YU_MTK_PAUSE_RECORD;

static BOOLEAN yu_mtk_h8_transition(ULONG probe)
{
    ULONG hostState = probe & 0x1fu;
    return hostState >= 8u && hostState <= 13u;
}

static void yu_mtk_sample(YU_ADAPTER *a, YU_MTK_PAUSE_RECORD *record)
{
    record->probeAfter = read_reg(a, 0x22c8u);
    record->hce = read_reg(a, R_HCE);
    record->hcs = read_reg(a, R_HCS);
    record->interruptStatus = read_reg(a, R_IS);
}

static YU_MTK_PAUSE_RESULT yu_mtk_pause_state(YU_MTK_PAUSE_RECORD *record)
{
    /* Stock INT_FATAL_ERRORS also includes UIC_LINK_LOST (IS bit7). */
    if ((record->initialInterruptStatus | record->interruptStatus) &
        ((1u << 11) | (1u << 16) | (1u << 17) | (1u << 18)))
        return YuMtkPauseFatal;
    if (((record->initialInterruptStatus | record->interruptStatus) & 0x80u) ||
        (record->probeBefore >> 28) == 4u || (record->probeAfter >> 28) == 4u)
        return YuMtkPauseLost;
    if (!(record->hce & 1u)) return YuMtkPauseHceOff;
    return YuMtkPauseUp; /* No error; this internal result is not disk-online. */
}

static YU_MTK_PAUSE_RESULT yu_mtk_pause_ah8(
    YU_ADAPTER *a, YU_MTK_PAUSE_RECORD *record)
{
    YU_MTK_PAUSE_RECORD empty = {0};
    YU_MTK_PAUSE_RESULT status;
    ULONG linkState;
    BOOLEAN sawTransition;
    *record = empty;
    record->ahitBefore = read_reg(a, 0x18u);
    record->hwVersion = read_reg(a, 0x2240u); /* Not HCI_VERSION at0x08. */
    record->selectorBefore = read_reg(a, 0x22c0u);
    if (((record->hwVersion >> 16) & 0xffu) >= 0x36u) {
        write_reg(a, 0x22c0u, 0x820820u);
        write_reg(a, 0x22d0u, 0u);
        write_reg(a, 0x22d4u, 0x55555555u);
        write_reg(a, 0x22d8u, 0xaaaaaaaau);
        write_reg(a, 0x22dcu, 0xffffffffu);
    } else {
        write_reg(a, 0x22c0u, 0x20u);
    }
    record->selectorAfter = read_reg(a, 0x22c0u);
    yu_mtk_sample(a, record);
    record->probeBefore = record->probeAfter;
    record->initialHce = record->hce;
    record->initialHcs = record->hcs;
    record->initialInterruptStatus = record->interruptStatus;

    /* Stock2249 disables automatic idle entry. Hardware exits AH8; stock
     * then waits for idle/UP without issuing DME_HIBER_EXIT or touching PHY. */
    write_reg(a, 0x18u, 0u);
    record->ahitAfter = read_reg(a, 0x18u);
    yu_mtk_sample(a, record);
    status = yu_mtk_pause_state(record);
    if (status != YuMtkPauseUp) return status;
    if (record->ahitAfter != 0u) return YuMtkPauseAhitNotPaused;
    record->sawH8 = ((record->probeBefore >> 28) == 3u ||
                     (record->probeAfter >> 28) == 3u ||
                     yu_mtk_h8_transition(record->probeBefore) ||
                     yu_mtk_h8_transition(record->probeAfter));
    if (record->sawH8) {
        /* Stock idle helper:10us first, then50us while H8 host transitions;
         * once a transition is seen require host BASE1, budget5ms.
         * No software clock-gating state is inferred from HCS. */
        sawTransition = yu_mtk_h8_transition(record->probeBefore) ||
                        yu_mtk_h8_transition(record->probeAfter);
        StorPortStallExecution(10);
        record->idleDelayUs = 10u;
        for (;;) {
            yu_mtk_sample(a, record);
            status = yu_mtk_pause_state(record);
            if (status != YuMtkPauseUp) return status;
            if (yu_mtk_h8_transition(record->probeAfter)) sawTransition = TRUE;
            if (!sawTransition || (record->probeAfter & 0x1fu) == 1u) break;
            if (record->idleDelayUs >= 5000u) return YuMtkPauseIdleTimeout;
            StorPortStallExecution(50);
            record->idleDelayUs += 50u;
        }
        /* Stock link wait: UP2,100ms, polling100..200us. Fixed100us stall
         * replaces Linux usleep_range; RAM journal only within this sequence. */
        for (;;) {
            yu_mtk_sample(a, record);
            status = yu_mtk_pause_state(record);
            if (status != YuMtkPauseUp) return status;
            if ((record->probeAfter >> 28) == 2u) break;
            if (record->exitDelayUs >= 100000u) return YuMtkPauseExitTimeout;
            StorPortStallExecution(100);
            record->exitDelayUs += 100u;
        }
    }
    linkState = record->probeAfter >> 28;
    if (linkState == 2u) return YuMtkPauseUp;
    if (linkState == 0u || linkState == 1u || linkState == 5u)
        return YuMtkPauseNeedsLink;
    return YuMtkPauseUnknown;
}
