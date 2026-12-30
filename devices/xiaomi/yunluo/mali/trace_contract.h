// SPDX-License-Identifier: MIT
#pragma once
// This key is created volatile, never by INF. A token is consumed *before*
// registering the miniport. An unattended reboot cannot re-arm the driver.
#define YM_TRACE_LEASE L"SYSTEM\\CurrentControlSet\\Control\\YunluoMali0272"
#define YM_TRACE_FILE L"\\System32\\LogFiles\\YunluoMali-0272.log"
#define YM_OBSERVER_FILE L"\\System32\\LogFiles\\YunluoDisplay-0272.log"
#define YM_TRACE_TTL_MS 300000ull
#define YM_TRACE_MAX_FILE (4u*1024u*1024u)
#define YM_TRACE_SLOTS 4096
#define YM_TRACE_HOT 768
static inline int ym_lease_valid(unsigned long long armed, unsigned long long now)
{
    // KeQueryInterruptTime and GetTickCount64 have different clock resolution.
    return armed && (armed > now ? armed-now <= 32 : now-armed <= YM_TRACE_TTL_MS);
}
static inline int ym_optional_missing(unsigned status, int present)
{
    // Only the optional legacy interface class. The hardware ownership event,
    // the class of the required PMIC provider and the actual open remain strict.
    return !present && (status==0xc0000034u || status==0xc000003au);
}
