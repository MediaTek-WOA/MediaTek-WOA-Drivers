/*
 * WDI TLV library allocation shim.
 *
 * TLVGeneratorParser.lib is compiled as C++ and allocates parsed/generated
 * containers through placement new and the unsized delete operators.  Keep
 * this tiny unit C++ so the rest of the WDI miniport can stay C.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <ntddk.h>
#include <stddef.h>

#define MTK_WDI_TLV_TAG 'VLTW'

void * __cdecl operator new(size_t size, ULONG_PTR allocation_context) noexcept
{
    UNREFERENCED_PARAMETER(allocation_context);
    return ExAllocatePoolWithTag(NonPagedPoolNx, size != 0 ? size : 1,
                                 MTK_WDI_TLV_TAG);
}

void * __cdecl operator new[](size_t size, ULONG_PTR allocation_context) noexcept
{
    UNREFERENCED_PARAMETER(allocation_context);
    return ExAllocatePoolWithTag(NonPagedPoolNx, size != 0 ? size : 1,
                                 MTK_WDI_TLV_TAG);
}

void __cdecl operator delete(void *p) noexcept
{
    if (p != NULL) ExFreePoolWithTag(p, MTK_WDI_TLV_TAG);
}

void __cdecl operator delete[](void *p) noexcept
{
    if (p != NULL) ExFreePoolWithTag(p, MTK_WDI_TLV_TAG);
}

void __cdecl operator delete(void *p, size_t size) noexcept
{
    UNREFERENCED_PARAMETER(size);
    if (p != NULL) ExFreePoolWithTag(p, MTK_WDI_TLV_TAG);
}

void __cdecl operator delete[](void *p, size_t size) noexcept
{
    UNREFERENCED_PARAMETER(size);
    if (p != NULL) ExFreePoolWithTag(p, MTK_WDI_TLV_TAG);
}
