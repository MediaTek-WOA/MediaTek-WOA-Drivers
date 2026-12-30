// SPDX-License-Identifier: MIT
#pragma once
#include "trace_contract.h"
NTSTATUS YmTraceStart(PDRIVER_OBJECT driver);
VOID YmTraceEnd(VOID);
VOID YmTrace(PCSTR label, NTSTATUS status, ULONG a, ULONG b, ULONG c, BOOLEAN hot);
// Labels must be static strings. No kernel pointers, user data or MMIO dumps.
#define YLOG(name,status,a,b,c) YmTrace(name,(NTSTATUS)(status),(ULONG)(a),(ULONG)(b),(ULONG)(c),FALSE)
#define YHOT(name,status,a,b,c) YmTrace(name,(NTSTATUS)(status),(ULONG)(a),(ULONG)(b),(ULONG)(c),TRUE)
