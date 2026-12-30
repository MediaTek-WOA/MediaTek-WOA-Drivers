// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef YUNLUO_BT_KMDF_H
#define YUNLUO_BT_KMDF_H

#include <ntddk.h>
#include <wdf.h>
#include "btif.h"

typedef struct YUN_BT YUN_BT;

/* For a real platform-owned KMDF endpoint, not a root-enumerated radio.
 * The owner serializes these PASSIVE_LEVEL calls (not from a queue callback)
 * and owns the BTIF WDFINTERRUPT, its enable/masking and D0 power reference.
 * Use a dedicated worker/tick during the entire handoff, including startup
 * and shutdown; call Pump promptly after IRQ and at least once per ms for
 * polled TX/deadlines. Start returns STATUS_PENDING, NOT a ready radio.
 * Only Pump == STATUS_SUCCESS AND phase == YbOnline admit the upper stack.
 * On errors quiesce IRQ, detach and recover the whole epoch externally. */
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS YunBtCreate(WDFDEVICE device, YUN_BT **out);
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS YunBtStart(YUN_BT *bt, WDFCMRESLIST translated, WDFINTERRUPT interrupt,
                    const YB_GRANT *grant);
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS YunBtPump(YUN_BT *bt, YB_PHASE *phase);
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS YunBtBeginStop(YUN_BT *bt);
/* Required on every successful mapping, after both ISR and worker rundown,
 * before losing power or changing owners. Detach does not imply BT OFF. */
_IRQL_requires_(PASSIVE_LEVEL)
void YunBtDetach(YUN_BT *bt);

/* Call inside the same interrupt's ISR. On YbIrqFault the parent must
 * mask/quiesce the source and schedule failure handling, not retry forever. */
YB_IRQ YunBtInterrupt(YUN_BT *bt);

#endif
