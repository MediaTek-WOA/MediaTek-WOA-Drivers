/*
 * MT6895 / MT6637 Wi-Fi W5 NDIS 6.30 Ethernet miniport front-end.
 *
 * This unit is compiled against the WDK ndis.h headers (NDIS 6.30) and
 * linked into mtkwifi.sys together with the hardware/WDM core in mtkwifi.c.
 * It:
 *   - registers an NDIS 6.30 deserialized miniport (root-enumerated virtual
 *     Ethernet adapter, IF_TYPE_ETHERNET_CSMACD);
 *   - exposes the \\.\MtkWifi0 control device through NdisRegisterDeviceEx
 *     and forwards every IOCTL to mtk_wifi_core_control_ioctl();
 *   - forwards NDIS sends to the persistent W4 station runtime and indicates
 *     decrypted 802.3 frames as NBLs;
 *   - reports link up/down via NDIS_STATUS_LINK_STATE so Windows DHCP binds
 *     automatically after W5 connect.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define NDIS_MINIPORT_DRIVER 1
#define NDIS630_MINIPORT 1

#include <ntddk.h>
#include <ndis.h>
#include <stdint.h>
#include "mtkwifi_ndis_bridge.h"

#define MTK_NDIS_TAG        'WKM5'
#define MTK_NDIS_FRAME_MAX  1514u
#define MTK_NDIS_RX_SLOTS   32u

typedef struct _MTK_NDIS_RX_SLOT {
    LIST_ENTRY Link;
    PMDL Mdl;
    PUCHAR Buffer;
    PNET_BUFFER_LIST Nbl;
    ULONG Size;
} MTK_NDIS_RX_SLOT;

typedef struct _MTK_NDIS_ADAPTER {
    NDIS_HANDLE MiniportAdapterHandle;
    NDIS_HANDLE NblPool;
    NDIS_HANDLE SendPool; /* unused placeholder for symmetry */
    BOOLEAN Initialized;
    BOOLEAN Halted;
    BOOLEAN Paused;
    volatile LONG LinkUp;
    UCHAR PermanentAddress[6];
    UCHAR CurrentAddress[6];
    UCHAR Multicast[32 * 6];
    ULONG MulticastCount;
    ULONG PacketFilter;
    ULONG Lookahead;
    LIST_ENTRY RxFreeList;
    NDIS_SPIN_LOCK RxLock;
    MTK_NDIS_RX_SLOT RxSlots[MTK_NDIS_RX_SLOTS];
    ULONG RxSlotCount;
    /* Statistics */
    ULONG64 TxFrames, TxBytes, TxErrors, TxDrops;
    ULONG64 RxFrames, RxBytes, RxErrors, RxDrops;
    ULONG64 TxUcast, TxMulti, TxBroad;
    ULONG64 RxUcast, RxMulti, RxBroad;
    ULONG64 TxUcastBytes, TxMultiBytes, TxBroadBytes;
    ULONG64 RxUcastBytes, RxMultiBytes, RxBroadBytes;
    NDIS_SPIN_LOCK StatLock;
} MTK_NDIS_ADAPTER, *PMTK_NDIS_ADAPTER;

static NDIS_HANDLE g_NdisDriverHandle;
static NDIS_HANDLE g_NdisDriverContext;
static NDIS_HANDLE g_ControlDeviceHandle;
static PDEVICE_OBJECT g_ControlDeviceObject;
static PMTK_NDIS_ADAPTER g_Adapter;

static NDIS_OID g_SupportedOids[] = {
    OID_GEN_SUPPORTED_LIST,
    OID_GEN_HARDWARE_STATUS,
    OID_GEN_MEDIA_SUPPORTED,
    OID_GEN_MEDIA_IN_USE,
    OID_GEN_MAXIMUM_FRAME_SIZE,
    OID_GEN_MAXIMUM_TOTAL_SIZE,
    OID_GEN_TRANSMIT_BLOCK_SIZE,
    OID_GEN_RECEIVE_BLOCK_SIZE,
    OID_GEN_TRANSMIT_BUFFER_SPACE,
    OID_GEN_RECEIVE_BUFFER_SPACE,
    OID_GEN_VENDOR_ID,
    OID_GEN_VENDOR_DESCRIPTION,
    OID_GEN_VENDOR_DRIVER_VERSION,
    OID_GEN_DRIVER_VERSION,
    OID_GEN_MAXIMUM_SEND_PACKETS,
    OID_GEN_XMIT_OK,
    OID_GEN_RCV_OK,
    OID_GEN_XMIT_ERROR,
    OID_GEN_RCV_ERROR,
    OID_GEN_RCV_DISCARDS,
    OID_GEN_RCV_NO_BUFFER,
    OID_GEN_STATISTICS,
    OID_GEN_TRANSMIT_QUEUE_LENGTH,
    OID_GEN_LINK_SPEED,
    OID_GEN_LINK_STATE,
    OID_GEN_LINK_PARAMETERS,
    OID_GEN_MEDIA_CONNECT_STATUS,
    OID_GEN_PHYSICAL_MEDIUM,
    OID_GEN_CURRENT_PACKET_FILTER,
    OID_GEN_CURRENT_LOOKAHEAD,
    OID_GEN_INTERRUPT_MODERATION,
    OID_802_3_PERMANENT_ADDRESS,
    OID_802_3_CURRENT_ADDRESS,
    OID_802_3_MULTICAST_LIST,
    OID_802_3_MAXIMUM_LIST_SIZE,
    OID_802_3_RCV_ERROR_ALIGNMENT,
    OID_802_3_XMIT_ONE_COLLISION,
    OID_802_3_XMIT_MORE_COLLISIONS,
    OID_802_3_XMIT_DEFERRED,
    OID_802_3_XMIT_MAX_COLLISIONS,
    OID_802_3_RCV_OVERRUN,
    OID_802_3_XMIT_UNDERRUN,
    OID_802_3_XMIT_HEARTBEAT_FAILURE,
    OID_802_3_XMIT_TIMES_CRS_LOST,
    OID_802_3_XMIT_LATE_COLLISIONS,
};

#define MTK_SUPPORTED_STATISTICS ( \
    NDIS_STATISTICS_FLAGS_VALID_DIRECTED_FRAMES_RCV | \
    NDIS_STATISTICS_FLAGS_VALID_MULTICAST_FRAMES_RCV | \
    NDIS_STATISTICS_FLAGS_VALID_BROADCAST_FRAMES_RCV | \
    NDIS_STATISTICS_FLAGS_VALID_BYTES_RCV | \
    NDIS_STATISTICS_FLAGS_VALID_RCV_DISCARDS | \
    NDIS_STATISTICS_FLAGS_VALID_RCV_ERROR | \
    NDIS_STATISTICS_FLAGS_VALID_DIRECTED_FRAMES_XMIT | \
    NDIS_STATISTICS_FLAGS_VALID_MULTICAST_FRAMES_XMIT | \
    NDIS_STATISTICS_FLAGS_VALID_BROADCAST_FRAMES_XMIT | \
    NDIS_STATISTICS_FLAGS_VALID_BYTES_XMIT | \
    NDIS_STATISTICS_FLAGS_VALID_XMIT_ERROR | \
    NDIS_STATISTICS_FLAGS_VALID_XMIT_DISCARDS | \
    NDIS_STATISTICS_FLAGS_VALID_DIRECTED_BYTES_RCV | \
    NDIS_STATISTICS_FLAGS_VALID_MULTICAST_BYTES_RCV | \
    NDIS_STATISTICS_FLAGS_VALID_BROADCAST_BYTES_RCV | \
    NDIS_STATISTICS_FLAGS_VALID_DIRECTED_BYTES_XMIT | \
    NDIS_STATISTICS_FLAGS_VALID_MULTICAST_BYTES_XMIT | \
    NDIS_STATISTICS_FLAGS_VALID_BROADCAST_BYTES_XMIT)

static void ndis_stat_add(PMTK_NDIS_ADAPTER a, int kind, ULONG len)
{
    if (a == NULL) return;
    NdisAcquireSpinLock(&a->StatLock);
    switch (kind) {
    case 1: a->TxFrames++; a->TxBytes += len; break;
    case 2: a->TxErrors++; break;
    case 3: a->TxDrops++; break;
    case 4: a->RxFrames++; a->RxBytes += len; break;
    case 5: a->RxErrors++; break;
    case 6: a->RxDrops++; break;
    default: break;
    }
    NdisReleaseSpinLock(&a->StatLock);
}

static void ndis_indicate_link(PMTK_NDIS_ADAPTER a, BOOLEAN up)
{
    NDIS_LINK_STATE ls;
    NDIS_STATUS_INDICATION ind;

    if (a == NULL || !a->Initialized || a->Halted) return;
    InterlockedExchange(&a->LinkUp, up ? 1 : 0);
    NdisZeroMemory(&ls, sizeof(ls));
    ls.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
    ls.Header.Revision = NDIS_LINK_STATE_REVISION_1;
    ls.Header.Size = NDIS_SIZEOF_LINK_STATE_REVISION_1;
    ls.MediaConnectState = up ? MediaConnectStateConnected :
                               MediaConnectStateDisconnected;
    ls.MediaDuplexState = MediaDuplexStateFull;
    ls.XmitLinkSpeed = 100000000ULL;
    ls.RcvLinkSpeed = 100000000ULL;
    ls.PauseFunctions = NdisPauseFunctionsUnsupported;
    ls.AutoNegotiationFlags = NDIS_LINK_STATE_DUPLEX_AUTO_NEGOTIATED;
    NdisZeroMemory(&ind, sizeof(ind));
    ind.Header.Type = NDIS_OBJECT_TYPE_STATUS_INDICATION;
    ind.Header.Revision = NDIS_STATUS_INDICATION_REVISION_1;
    ind.Header.Size = NDIS_SIZEOF_STATUS_INDICATION_REVISION_1;
    ind.SourceHandle = a->MiniportAdapterHandle;
    ind.StatusCode = NDIS_STATUS_LINK_STATE;
    ind.StatusBuffer = &ls;
    ind.StatusBufferSize = sizeof(ls);
    NdisMIndicateStatusEx(a->MiniportAdapterHandle, &ind);
    DbgPrint("mtkwifi_ndis: link %s\n", up ? "UP" : "DOWN");
}

static void ndis_rx_cb(void *context, const uint8_t *frame, uint32_t length)
{
    PMTK_NDIS_ADAPTER a = (PMTK_NDIS_ADAPTER)context;
    PLIST_ENTRY entry;
    MTK_NDIS_RX_SLOT *slot;
    PNET_BUFFER nb;

    if (a == NULL || !a->Initialized || a->Halted || frame == NULL ||
        length < 14u || length > MTK_NDIS_FRAME_MAX) {
        if (a != NULL) ndis_stat_add(a, 6, 0);
        return;
    }
    entry = NdisInterlockedRemoveHeadList(&a->RxFreeList, &a->RxLock);
    if (entry == NULL) {
        ndis_stat_add(a, 6, 0);
        return;
    }
    slot = CONTAINING_RECORD(entry, MTK_NDIS_RX_SLOT, Link);
    NdisMoveMemory(slot->Buffer, frame, length);
    slot->Size = length;
    nb = NET_BUFFER_LIST_FIRST_NB(slot->Nbl);
    NET_BUFFER_FIRST_MDL(nb) = slot->Mdl;
    NET_BUFFER_CURRENT_MDL(nb) = slot->Mdl;
    NET_BUFFER_CURRENT_MDL_OFFSET(nb) = 0;
    NET_BUFFER_DATA_OFFSET(nb) = 0;
    NET_BUFFER_DATA_LENGTH(nb) = length;
    NET_BUFFER_LIST_STATUS(slot->Nbl) = NDIS_STATUS_SUCCESS;
    slot->Nbl->SourceHandle = a->MiniportAdapterHandle;
    slot->Nbl->MiniportReserved[0] = slot;
    slot->Nbl->Next = NULL;
    ndis_stat_add(a, 4, length);
    NdisMIndicateReceiveNetBufferLists(a->MiniportAdapterHandle, slot->Nbl,
                                       0, 1, 0);
}

static void ndis_link_cb(void *context, int up)
{
    PMTK_NDIS_ADAPTER a = (PMTK_NDIS_ADAPTER)context;
    if (a == NULL) return;
    ndis_indicate_link(a, up ? TRUE : FALSE);
}

static void ndis_free_rx(PMTK_NDIS_ADAPTER a);

static NDIS_STATUS ndis_alloc_rx(PMTK_NDIS_ADAPTER a)
{
    NET_BUFFER_LIST_POOL_PARAMETERS params;
    ULONG i;
    NdisAllocateSpinLock(&a->StatLock);
    NdisAllocateSpinLock(&a->RxLock);
    NdisInitializeListHead(&a->RxFreeList);
    NdisZeroMemory(&params, sizeof(params));
    params.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
    params.Header.Size = NDIS_SIZEOF_NET_BUFFER_LIST_POOL_PARAMETERS_REVISION_1;
    params.Header.Revision = NET_BUFFER_LIST_POOL_PARAMETERS_REVISION_1;
    params.ProtocolId = NDIS_PROTOCOL_ID_DEFAULT;
    params.fAllocateNetBuffer = TRUE;
    params.ContextSize = 0;
    params.PoolTag = MTK_NDIS_TAG;
    params.DataSize = 0;
    a->NblPool = NdisAllocateNetBufferListPool(g_NdisDriverHandle, &params);
    if (a->NblPool == NULL) return NDIS_STATUS_RESOURCES;
    for (i = 0; i < MTK_NDIS_RX_SLOTS; i++) {
        MTK_NDIS_RX_SLOT *s = &a->RxSlots[i];
        s->Buffer = (PUCHAR)NdisAllocateMemoryWithTagPriority(
            g_NdisDriverHandle, 2048, MTK_NDIS_TAG, NormalPoolPriority);
        if (s->Buffer == NULL) break;
        s->Size = 2048;
        s->Mdl = NdisAllocateMdl(g_NdisDriverHandle, s->Buffer, 2048);
        if (s->Mdl == NULL) break;
        s->Nbl = NdisAllocateNetBufferAndNetBufferList(
            a->NblPool, 0, 0, s->Mdl, 0, 0);
        if (s->Nbl == NULL) break;
        NdisInterlockedInsertTailList(&a->RxFreeList, &s->Link, &a->RxLock);
        a->RxSlotCount++;
    }
    if (a->RxSlotCount == 0u) {
        ndis_free_rx(a);
        return NDIS_STATUS_RESOURCES;
    }
    return NDIS_STATUS_SUCCESS;
}

static void ndis_free_rx(PMTK_NDIS_ADAPTER a)
{
    ULONG i;
    if (a == NULL) return;
    for (i = 0; i < MTK_NDIS_RX_SLOTS; i++) {
        MTK_NDIS_RX_SLOT *s = &a->RxSlots[i];
        if (s->Nbl != NULL) {
            NdisFreeNetBufferList(s->Nbl);
            s->Nbl = NULL;
        }
        if (s->Mdl != NULL) {
            NdisFreeMdl(s->Mdl);
            s->Mdl = NULL;
        }
        if (s->Buffer != NULL) {
            NdisFreeMemory(s->Buffer, s->Size, 0);
            s->Buffer = NULL;
        }
    }
    if (a->NblPool != NULL) {
        NdisFreeNetBufferListPool(a->NblPool);
        a->NblPool = NULL;
    }
    NdisFreeSpinLock(&a->RxLock);
    NdisFreeSpinLock(&a->StatLock);
}

static NDIS_STATUS MPInitializeEx(NDIS_HANDLE MiniportAdapterHandle,
                                  NDIS_HANDLE MiniportDriverContext,
                                  PNDIS_MINIPORT_INIT_PARAMETERS InitParameters)
{
    PMTK_NDIS_ADAPTER a;
    NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES reg;
    NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES gen;
    NDIS_PM_CAPABILITIES pm;
    NDIS_STATUS st;
    uint8_t mac[6];
    BOOLEAN linkup;

    UNREFERENCED_PARAMETER(MiniportDriverContext);
    UNREFERENCED_PARAMETER(InitParameters);
    mtk_wifi_core_logf("mtkwifi: NDIS InitializeEx enter adapter_handle=%08x driver_ctx=%08x",
                       (uint32_t)(uintptr_t)MiniportAdapterHandle,
                       (uint32_t)(uintptr_t)MiniportDriverContext);
    if (g_Adapter != NULL) {
        mtk_wifi_core_logf("mtkwifi: NDIS InitializeEx failed stage=already-initialized status=%08x",
                           (uint32_t)NDIS_STATUS_FAILURE);
        return NDIS_STATUS_FAILURE;
    }
    a = (PMTK_NDIS_ADAPTER)NdisAllocateMemoryWithTagPriority(
        g_NdisDriverHandle, sizeof(MTK_NDIS_ADAPTER), MTK_NDIS_TAG,
        NormalPoolPriority);
    if (a == NULL) {
        mtk_wifi_core_logf("mtkwifi: NDIS InitializeEx failed stage=alloc_adapter status=%08x size=%u",
                           (uint32_t)NDIS_STATUS_RESOURCES,
                           (uint32_t)sizeof(MTK_NDIS_ADAPTER));
        return NDIS_STATUS_RESOURCES;
    }
    NdisZeroMemory(a, sizeof(*a));
    a->MiniportAdapterHandle = MiniportAdapterHandle;
    a->PacketFilter = NDIS_PACKET_TYPE_BROADCAST | NDIS_PACKET_TYPE_DIRECTED |
                      NDIS_PACKET_TYPE_MULTICAST;
    a->Lookahead = 1500;
    if (!mtk_wifi_core_get_mac(mac)) {
        mac[0] = 0x02; mac[1] = 0x66; mac[2] = 0x37;
        mac[3] = 0x00; mac[4] = 0x00; mac[5] = 0x01;
    }
    NdisMoveMemory(a->PermanentAddress, mac, 6);
    NdisMoveMemory(a->CurrentAddress, mac, 6);

    NdisZeroMemory(&reg, sizeof(reg));
    reg.Header.Type = NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES;
    reg.Header.Revision = NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES_REVISION_2;
    reg.Header.Size = NDIS_SIZEOF_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES_REVISION_2;
    reg.MiniportAdapterContext = a;
    reg.AttributeFlags = NDIS_MINIPORT_ATTRIBUTES_SURPRISE_REMOVE_OK |
                         NDIS_MINIPORT_ATTRIBUTES_NDIS_WDM |
                         NDIS_MINIPORT_ATTRIBUTES_NO_PAUSE_ON_SUSPEND;
    reg.CheckForHangTimeInSeconds = 2;
    reg.InterfaceType = NdisInterfaceInternal;
    st = NdisMSetMiniportAttributes(MiniportAdapterHandle,
        (PNDIS_MINIPORT_ADAPTER_ATTRIBUTES)&reg);
    if (st != NDIS_STATUS_SUCCESS) {
        mtk_wifi_core_logf("mtkwifi: NDIS InitializeEx failed stage=set_reg_attrs status=%08x hdr_type=%02x rev=%u size=%u",
                           (uint32_t)st, (uint32_t)reg.Header.Type,
                           (uint32_t)reg.Header.Revision,
                           (uint32_t)reg.Header.Size);
        NdisFreeMemory(a, sizeof(*a), 0);
        return st;
    }
    st = ndis_alloc_rx(a);
    if (st != NDIS_STATUS_SUCCESS) {
        mtk_wifi_core_logf("mtkwifi: NDIS InitializeEx failed stage=alloc_rx status=%08x",
                           (uint32_t)st);
        NdisFreeMemory(a, sizeof(*a), 0);
        return st;
    }

    NdisZeroMemory(&gen, sizeof(gen));
    gen.Header.Type = NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES;
    gen.Header.Revision = NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES_REVISION_2;
    gen.Header.Size = NDIS_SIZEOF_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES_REVISION_2;
    gen.MediaType = NdisMedium802_3;
    gen.PhysicalMediumType = NdisPhysicalMedium802_3;
    gen.MtuSize = 1500;
    gen.MaxXmitLinkSpeed = 100000000ULL;
    gen.XmitLinkSpeed = 100000000ULL;
    gen.MaxRcvLinkSpeed = 100000000ULL;
    gen.RcvLinkSpeed = 100000000ULL;
    gen.MediaConnectState = mtk_wifi_core_w5_link_up() ?
                             MediaConnectStateConnected :
                             MediaConnectStateDisconnected;
    gen.MediaDuplexState = MediaDuplexStateFull;
    gen.LookaheadSize = 1500;
    gen.MacOptions = NDIS_MAC_OPTION_COPY_LOOKAHEAD_DATA |
                     NDIS_MAC_OPTION_TRANSFERS_NOT_PEND |
                     NDIS_MAC_OPTION_NO_LOOPBACK |
                     NDIS_MAC_OPTION_8021P_PRIORITY |
                     NDIS_MAC_OPTION_8021Q_VLAN;
    gen.SupportedPacketFilters = NDIS_PACKET_TYPE_DIRECTED |
                                 NDIS_PACKET_TYPE_MULTICAST |
                                 NDIS_PACKET_TYPE_BROADCAST |
                                 NDIS_PACKET_TYPE_PROMISCUOUS |
                                 NDIS_PACKET_TYPE_ALL_MULTICAST;
    gen.MaxMulticastListSize = 32;
    gen.MacAddressLength = 6;
    NdisMoveMemory(gen.PermanentMacAddress, a->PermanentAddress, 6);
    NdisMoveMemory(gen.CurrentMacAddress, a->CurrentAddress, 6);
    gen.RecvScaleCapabilities = NULL;
    gen.AccessType = NET_IF_ACCESS_BROADCAST;
    gen.DirectionType = NET_IF_DIRECTION_SENDRECEIVE;
    gen.ConnectionType = NET_IF_CONNECTION_DEDICATED;
    gen.IfType = IF_TYPE_ETHERNET_CSMACD;
    gen.IfConnectorPresent = FALSE;
    gen.SupportedStatistics = MTK_SUPPORTED_STATISTICS;
    gen.SupportedPauseFunctions = NdisPauseFunctionsUnsupported;
    gen.DataBackFillSize = 0;
    gen.ContextBackFillSize = 0;
    gen.SupportedOidList = g_SupportedOids;
    gen.SupportedOidListLength = sizeof(g_SupportedOids);
    gen.AutoNegotiationFlags = NDIS_LINK_STATE_DUPLEX_AUTO_NEGOTIATED;
    NdisZeroMemory(&pm, sizeof(pm));
    pm.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
    pm.Header.Revision = NDIS_PM_CAPABILITIES_REVISION_2;
    pm.Header.Size = NDIS_SIZEOF_NDIS_PM_CAPABILITIES_REVISION_2;
    pm.MinMagicPacketWakeUp = NdisDeviceStateUnspecified;
    pm.MinPatternWakeUp = NdisDeviceStateUnspecified;
    pm.MinLinkChangeWakeUp = NdisDeviceStateUnspecified;
    gen.PowerManagementCapabilitiesEx = &pm;
    st = NdisMSetMiniportAttributes(MiniportAdapterHandle,
        (PNDIS_MINIPORT_ADAPTER_ATTRIBUTES)&gen);
    if (st != NDIS_STATUS_SUCCESS) {
        mtk_wifi_core_logf("mtkwifi: NDIS InitializeEx failed stage=set_gen_attrs status=%08x hdr_type=%02x rev=%u size=%u media=%u phys=%u iftype=%u",
                           (uint32_t)st, (uint32_t)gen.Header.Type,
                           (uint32_t)gen.Header.Revision,
                           (uint32_t)gen.Header.Size,
                           (uint32_t)gen.MediaType,
                           (uint32_t)gen.PhysicalMediumType,
                           (uint32_t)gen.IfType);
        ndis_free_rx(a);
        NdisFreeMemory(a, sizeof(*a), 0);
        return st;
    }

    g_Adapter = a;
    a->Initialized = TRUE;
    linkup = mtk_wifi_core_w5_link_up() ? TRUE : FALSE;
    if (linkup) a->LinkUp = 1;
    mtk_wifi_core_set_ndis_hooks(a, ndis_rx_cb, ndis_link_cb);
    /* MediaConnectState was already set in the general attributes, so no
     * status indication is required during Initialize. */
    (void)linkup;
    mtk_wifi_core_logf("mtkwifi: NDIS InitializeEx success mac=%02x:%02x:%02x:%02x:%02x:%02x linkup=%u",
                       (uint32_t)mac[0], (uint32_t)mac[1], (uint32_t)mac[2],
                       (uint32_t)mac[3], (uint32_t)mac[4], (uint32_t)mac[5],
                       linkup ? 1U : 0U);
    DbgPrint("mtkwifi_ndis: adapter initialized MAC %02x:%02x:%02x:%02x:%02x:%02x\n",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return NDIS_STATUS_SUCCESS;
}

static VOID MPHaltEx(NDIS_HANDLE MiniportAdapterContext,
                     NDIS_HALT_ACTION HaltAction)
{
    UNREFERENCED_PARAMETER(HaltAction);
    PMTK_NDIS_ADAPTER a = (PMTK_NDIS_ADAPTER)MiniportAdapterContext;
    if (a == NULL) return;
    a->Halted = TRUE;
    mtk_wifi_core_set_ndis_hooks(NULL, NULL, NULL);
    mtk_wifi_core_w5_stop();
    if (g_Adapter == a) g_Adapter = NULL;
    ndis_free_rx(a);
    a->Initialized = FALSE;
    NdisFreeMemory(a, sizeof(*a), 0);
}

static NDIS_STATUS MPPause(NDIS_HANDLE MiniportAdapterContext,
                           PNDIS_MINIPORT_PAUSE_PARAMETERS PauseParameters)
{
    PMTK_NDIS_ADAPTER a = (PMTK_NDIS_ADAPTER)MiniportAdapterContext;
    UNREFERENCED_PARAMETER(PauseParameters);
    if (a == NULL) return NDIS_STATUS_FAILURE;
    a->Paused = TRUE;
    return NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS MPRestart(NDIS_HANDLE MiniportAdapterContext,
                             PNDIS_MINIPORT_RESTART_PARAMETERS RestartParameters)
{
    PMTK_NDIS_ADAPTER a = (PMTK_NDIS_ADAPTER)MiniportAdapterContext;
    UNREFERENCED_PARAMETER(RestartParameters);
    if (a == NULL) return NDIS_STATUS_FAILURE;
    a->Paused = FALSE;
    return NDIS_STATUS_SUCCESS;
}

static VOID MPSendNetBufferLists(NDIS_HANDLE MiniportAdapterContext,
                                 PNET_BUFFER_LIST NetBufferLists,
                                 NDIS_PORT_NUMBER PortNumber,
                                 ULONG SendFlags)
{
    PMTK_NDIS_ADAPTER a = (PMTK_NDIS_ADAPTER)MiniportAdapterContext;
    PNET_BUFFER_LIST nbl;
    BOOLEAN at_dispatch = (SendFlags & NDIS_SEND_FLAGS_DISPATCH_LEVEL) ?
                          TRUE : FALSE;
    ULONG complete_flags = at_dispatch ?
                           NDIS_SEND_COMPLETE_FLAGS_DISPATCH_LEVEL : 0;
    UNREFERENCED_PARAMETER(PortNumber);

    if (a == NULL) return;
    for (nbl = NetBufferLists; nbl != NULL; nbl = nbl->Next) {
        PNET_BUFFER nb;
        NDIS_STATUS nbl_status = NDIS_STATUS_SUCCESS;
        for (nb = NET_BUFFER_LIST_FIRST_NB(nbl); nb != NULL;
             nb = NET_BUFFER_NEXT_NB(nb)) {
            ULONG len = NET_BUFFER_DATA_LENGTH(nb);
            UCHAR stack_frame[1600];
            PVOID data;
            if (len < 14u || len > MTK_NDIS_FRAME_MAX || a->Paused ||
                a->LinkUp == 0 || mtk_wifi_core_w5_link_up() == 0) {
                nbl_status = (a->Paused || a->LinkUp == 0) ?
                             NDIS_STATUS_FAILURE : NDIS_STATUS_INVALID_DATA;
                ndis_stat_add(a, a->LinkUp == 0 ? 3 : 2, 0);
                break;
            }
            data = NdisGetDataBuffer(nb, len, stack_frame, 1, 0);
            if (data == NULL) {
                nbl_status = NDIS_STATUS_RESOURCES;
                ndis_stat_add(a, 2, 0);
                break;
            }
            if (mtk_wifi_core_send_frame((const uint8_t *)data, len) != 0) {
                nbl_status = NDIS_STATUS_RESOURCES;
                ndis_stat_add(a, 3, 0);
                break;
            }
            ndis_stat_add(a, 1, len);
        }
        NET_BUFFER_LIST_STATUS(nbl) = nbl_status;
    }
    NdisMSendNetBufferListsComplete(a->MiniportAdapterHandle, NetBufferLists,
                                    complete_flags);
}

static VOID MPReturnNetBufferLists(NDIS_HANDLE MiniportAdapterContext,
                                   PNET_BUFFER_LIST NetBufferLists,
                                   ULONG ReturnFlags)
{
    PMTK_NDIS_ADAPTER a = (PMTK_NDIS_ADAPTER)MiniportAdapterContext;
    PNET_BUFFER_LIST nbl;
    UNREFERENCED_PARAMETER(ReturnFlags);
    if (a == NULL) return;
    for (nbl = NetBufferLists; nbl != NULL; nbl = nbl->Next) {
        MTK_NDIS_RX_SLOT *slot = (MTK_NDIS_RX_SLOT *)nbl->MiniportReserved[0];
        if (slot != NULL) {
            nbl->MiniportReserved[0] = NULL;
            if (!a->Halted) {
                NdisInterlockedInsertTailList(&a->RxFreeList, &slot->Link,
                                              &a->RxLock);
            }
        }
    }
}

static NDIS_STATUS MPOidRequest(NDIS_HANDLE MiniportAdapterContext,
                                PNDIS_OID_REQUEST Request)
{
    PMTK_NDIS_ADAPTER a = (PMTK_NDIS_ADAPTER)MiniportAdapterContext;
    ULONG oid, in_len, out_len;
    PVOID in_buf, out_buf;
    NDIS_STATUS st = NDIS_STATUS_SUCCESS;

    if (a == NULL || Request == NULL || a->Halted) return NDIS_STATUS_FAILURE;
    if (Request->RequestType == NdisRequestQueryInformation ||
        Request->RequestType == NdisRequestQueryStatistics) {
        oid = Request->DATA.QUERY_INFORMATION.Oid;
        out_len = Request->DATA.QUERY_INFORMATION.InformationBufferLength;
        out_buf = Request->DATA.QUERY_INFORMATION.InformationBuffer;
        Request->DATA.QUERY_INFORMATION.BytesWritten = 0;
        Request->DATA.QUERY_INFORMATION.BytesNeeded = 0;
        #define QCOPY(val, len) do { \
            if (out_len < (len)) { \
                Request->DATA.QUERY_INFORMATION.BytesNeeded = (len); \
                st = NDIS_STATUS_BUFFER_TOO_SHORT; \
            } else { \
                NdisMoveMemory(out_buf, &(val), (len)); \
                Request->DATA.QUERY_INFORMATION.BytesWritten = (len); \
            } \
        } while (0)
        switch (oid) {
        case OID_GEN_SUPPORTED_LIST: {
            ULONG len = sizeof(g_SupportedOids);
            if (out_len < len) {
                Request->DATA.QUERY_INFORMATION.BytesNeeded = len;
                st = NDIS_STATUS_BUFFER_TOO_SHORT;
            } else {
                NdisMoveMemory(out_buf, g_SupportedOids, len);
                Request->DATA.QUERY_INFORMATION.BytesWritten = len;
            }
            break;
        }
        case OID_GEN_HARDWARE_STATUS: {
            NDIS_HARDWARE_STATUS hs = NdisHardwareStatusReady;
            QCOPY(hs, sizeof(hs));
            break;
        }
        case OID_GEN_MEDIA_SUPPORTED:
        case OID_GEN_MEDIA_IN_USE: {
            NDIS_MEDIUM m = NdisMedium802_3;
            QCOPY(m, sizeof(m));
            break;
        }
        case OID_GEN_PHYSICAL_MEDIUM: {
            NDIS_PHYSICAL_MEDIUM pm = NdisPhysicalMedium802_3;
            QCOPY(pm, sizeof(pm));
            break;
        }
        case OID_GEN_MAXIMUM_FRAME_SIZE: {
            ULONG v = 1500;
            QCOPY(v, sizeof(v));
            break;
        }
        case OID_GEN_MAXIMUM_TOTAL_SIZE:
        case OID_GEN_TRANSMIT_BLOCK_SIZE:
        case OID_GEN_RECEIVE_BLOCK_SIZE: {
            ULONG v = 1514;
            QCOPY(v, sizeof(v));
            break;
        }
        case OID_GEN_TRANSMIT_BUFFER_SPACE:
        case OID_GEN_RECEIVE_BUFFER_SPACE: {
            ULONG v = 1514u * 256u;
            QCOPY(v, sizeof(v));
            break;
        }
        case OID_GEN_VENDOR_ID: {
            ULONG v = 0x000C43u;
            QCOPY(v, sizeof(v));
            break;
        }
        case OID_GEN_VENDOR_DESCRIPTION: {
            static const char desc[] =
                "MediaTek MT6637 Connsys Wireless LAN Adapter";
            ULONG len = (ULONG)sizeof(desc);
            if (out_len < len) {
                Request->DATA.QUERY_INFORMATION.BytesNeeded = len;
                st = NDIS_STATUS_BUFFER_TOO_SHORT;
            } else {
                NdisMoveMemory(out_buf, desc, len);
                Request->DATA.QUERY_INFORMATION.BytesWritten = len;
            }
            break;
        }
        case OID_GEN_VENDOR_DRIVER_VERSION: {
            ULONG v = 0x00010000u;
            QCOPY(v, sizeof(v));
            break;
        }
        case OID_GEN_DRIVER_VERSION: {
            USHORT v = 0x061Eu;
            QCOPY(v, sizeof(v));
            break;
        }
        case OID_GEN_MAXIMUM_SEND_PACKETS: {
            ULONG v = 64;
            QCOPY(v, sizeof(v));
            break;
        }
        case OID_GEN_XMIT_OK: {
            ULONG64 v;
            NdisAcquireSpinLock(&a->StatLock);
            v = a->TxFrames;
            NdisReleaseSpinLock(&a->StatLock);
            if (out_len >= sizeof(ULONG64)) {
                NdisMoveMemory(out_buf, &v, sizeof(v));
                Request->DATA.QUERY_INFORMATION.BytesWritten = sizeof(v);
            } else {
                ULONG v32 = (ULONG)v;
                QCOPY(v32, sizeof(v32));
            }
            Request->DATA.QUERY_INFORMATION.BytesNeeded = sizeof(ULONG64);
            break;
        }
        case OID_GEN_RCV_OK: {
            ULONG64 v;
            NdisAcquireSpinLock(&a->StatLock);
            v = a->RxFrames;
            NdisReleaseSpinLock(&a->StatLock);
            if (out_len >= sizeof(ULONG64)) {
                NdisMoveMemory(out_buf, &v, sizeof(v));
                Request->DATA.QUERY_INFORMATION.BytesWritten = sizeof(v);
            } else {
                ULONG v32 = (ULONG)v;
                QCOPY(v32, sizeof(v32));
            }
            Request->DATA.QUERY_INFORMATION.BytesNeeded = sizeof(ULONG64);
            break;
        }
        case OID_GEN_XMIT_ERROR: {
            ULONG v = (ULONG)a->TxErrors;
            QCOPY(v, sizeof(v));
            break;
        }
        case OID_GEN_RCV_ERROR: {
            ULONG v = (ULONG)a->RxErrors;
            QCOPY(v, sizeof(v));
            break;
        }
        case OID_GEN_RCV_DISCARDS:
        case OID_GEN_RCV_NO_BUFFER: {
            ULONG v = (ULONG)a->RxDrops;
            QCOPY(v, sizeof(v));
            break;
        }
        case OID_GEN_STATISTICS: {
            NDIS_STATISTICS_INFO si;
            if (out_len < sizeof(si)) {
                Request->DATA.QUERY_INFORMATION.BytesNeeded = sizeof(si);
                st = NDIS_STATUS_BUFFER_TOO_SHORT;
                break;
            }
            NdisZeroMemory(&si, sizeof(si));
            si.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
            si.Header.Revision = NDIS_STATISTICS_INFO_REVISION_1;
            si.Header.Size = NDIS_SIZEOF_STATISTICS_INFO_REVISION_1;
            si.SupportedStatistics = MTK_SUPPORTED_STATISTICS;
            si.ifHCInOctets = a->RxBytes;
            si.ifHCInUcastOctets = a->RxBytes;
            si.ifHCInUcastPkts = a->RxFrames;
            si.ifHCOutOctets = a->TxBytes;
            si.ifHCOutUcastOctets = a->TxBytes;
            si.ifHCOutUcastPkts = a->TxFrames;
            si.ifInDiscards = a->RxDrops;
            si.ifOutDiscards = a->TxDrops;
            si.ifOutErrors = a->TxErrors;
            NdisMoveMemory(out_buf, &si, sizeof(si));
            Request->DATA.QUERY_INFORMATION.BytesWritten = sizeof(si);
            break;
        }
        case OID_GEN_TRANSMIT_QUEUE_LENGTH: {
            ULONG v = 0;
            QCOPY(v, sizeof(v));
            break;
        }
        case OID_GEN_LINK_SPEED: {
            ULONG v = 1000000; /* 100 Mbps in 100 bps units */
            QCOPY(v, sizeof(v));
            break;
        }
        case OID_GEN_LINK_STATE: {
            NDIS_LINK_STATE ls;
            BOOLEAN up = (a->LinkUp != 0) || mtk_wifi_core_w5_link_up();
            NdisZeroMemory(&ls, sizeof(ls));
            ls.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
            ls.Header.Revision = NDIS_LINK_STATE_REVISION_1;
            ls.Header.Size = NDIS_SIZEOF_LINK_STATE_REVISION_1;
            ls.MediaConnectState = up ? MediaConnectStateConnected :
                                        MediaConnectStateDisconnected;
            ls.MediaDuplexState = MediaDuplexStateFull;
            ls.XmitLinkSpeed = 100000000ULL;
            ls.RcvLinkSpeed = 100000000ULL;
            ls.PauseFunctions = NdisPauseFunctionsUnsupported;
            ls.AutoNegotiationFlags = NDIS_LINK_STATE_DUPLEX_AUTO_NEGOTIATED;
            QCOPY(ls, sizeof(ls));
            break;
        }
        case OID_GEN_MEDIA_CONNECT_STATUS: {
            NDIS_MEDIA_CONNECT_STATE ms =
                ((a->LinkUp != 0) || mtk_wifi_core_w5_link_up()) ?
                MediaConnectStateConnected : MediaConnectStateDisconnected;
            QCOPY(ms, sizeof(ms));
            break;
        }
        case OID_GEN_CURRENT_PACKET_FILTER: {
            ULONG v = a->PacketFilter;
            QCOPY(v, sizeof(v));
            break;
        }
        case OID_GEN_CURRENT_LOOKAHEAD: {
            ULONG v = a->Lookahead;
            QCOPY(v, sizeof(v));
            break;
        }
        case OID_GEN_INTERRUPT_MODERATION: {
            NDIS_INTERRUPT_MODERATION_PARAMETERS im;
            NdisZeroMemory(&im, sizeof(im));
            im.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
            im.Header.Revision = NDIS_INTERRUPT_MODERATION_PARAMETERS_REVISION_1;
            im.Header.Size = NDIS_SIZEOF_INTERRUPT_MODERATION_PARAMETERS_REVISION_1;
            im.Flags = 0;
            im.InterruptModeration = NdisInterruptModerationNotSupported;
            QCOPY(im, sizeof(im));
            break;
        }
        case OID_802_3_PERMANENT_ADDRESS:
        case OID_802_3_CURRENT_ADDRESS: {
            if (out_len < 6u) {
                Request->DATA.QUERY_INFORMATION.BytesNeeded = 6u;
                st = NDIS_STATUS_BUFFER_TOO_SHORT;
            } else {
                NdisMoveMemory(out_buf,
                    oid == OID_802_3_PERMANENT_ADDRESS ?
                    a->PermanentAddress : a->CurrentAddress, 6u);
                Request->DATA.QUERY_INFORMATION.BytesWritten = 6u;
            }
            break;
        }
        case OID_802_3_MULTICAST_LIST: {
            ULONG len = a->MulticastCount * 6u;
            if (out_len < len) {
                Request->DATA.QUERY_INFORMATION.BytesNeeded = len;
                st = NDIS_STATUS_BUFFER_TOO_SHORT;
            } else {
                if (len != 0u) NdisMoveMemory(out_buf, a->Multicast, len);
                Request->DATA.QUERY_INFORMATION.BytesWritten = len;
            }
            break;
        }
        case OID_802_3_MAXIMUM_LIST_SIZE: {
            ULONG v = 32;
            QCOPY(v, sizeof(v));
            break;
        }
        case OID_802_3_RCV_ERROR_ALIGNMENT:
        case OID_802_3_XMIT_ONE_COLLISION:
        case OID_802_3_XMIT_MORE_COLLISIONS:
        case OID_802_3_XMIT_DEFERRED:
        case OID_802_3_XMIT_MAX_COLLISIONS:
        case OID_802_3_RCV_OVERRUN:
        case OID_802_3_XMIT_UNDERRUN:
        case OID_802_3_XMIT_HEARTBEAT_FAILURE:
        case OID_802_3_XMIT_TIMES_CRS_LOST:
        case OID_802_3_XMIT_LATE_COLLISIONS: {
            ULONG v = 0;
            QCOPY(v, sizeof(v));
            break;
        }
        case OID_PNP_QUERY_POWER:
            break;
        default:
            st = NDIS_STATUS_NOT_SUPPORTED;
            break;
        }
        #undef QCOPY
        return st;
    }
    if (Request->RequestType == NdisRequestSetInformation) {
        oid = Request->DATA.SET_INFORMATION.Oid;
        in_len = Request->DATA.SET_INFORMATION.InformationBufferLength;
        in_buf = Request->DATA.SET_INFORMATION.InformationBuffer;
        Request->DATA.SET_INFORMATION.BytesRead = 0;
        Request->DATA.SET_INFORMATION.BytesNeeded = 0;
        switch (oid) {
        case OID_GEN_CURRENT_PACKET_FILTER:
            if (in_len != sizeof(ULONG)) {
                Request->DATA.SET_INFORMATION.BytesNeeded = sizeof(ULONG);
                return NDIS_STATUS_INVALID_LENGTH;
            }
            NdisMoveMemory(&a->PacketFilter, in_buf, sizeof(ULONG));
            Request->DATA.SET_INFORMATION.BytesRead = sizeof(ULONG);
            return NDIS_STATUS_SUCCESS;
        case OID_GEN_CURRENT_LOOKAHEAD:
            if (in_len != sizeof(ULONG)) {
                Request->DATA.SET_INFORMATION.BytesNeeded = sizeof(ULONG);
                return NDIS_STATUS_INVALID_LENGTH;
            }
            NdisMoveMemory(&a->Lookahead, in_buf, sizeof(ULONG));
            Request->DATA.SET_INFORMATION.BytesRead = sizeof(ULONG);
            return NDIS_STATUS_SUCCESS;
        case OID_802_3_MULTICAST_LIST:
            if ((in_len % 6u) != 0u || in_len > sizeof(a->Multicast)) {
                return NDIS_STATUS_MULTICAST_FULL;
            }
            if (in_len != 0u) NdisMoveMemory(a->Multicast, in_buf, in_len);
            a->MulticastCount = in_len / 6u;
            Request->DATA.SET_INFORMATION.BytesRead = in_len;
            return NDIS_STATUS_SUCCESS;
        case OID_GEN_LINK_PARAMETERS:
            if (in_len < sizeof(NDIS_LINK_PARAMETERS)) {
                Request->DATA.SET_INFORMATION.BytesNeeded =
                    sizeof(NDIS_LINK_PARAMETERS);
                return NDIS_STATUS_INVALID_LENGTH;
            }
            Request->DATA.SET_INFORMATION.BytesRead = sizeof(NDIS_LINK_PARAMETERS);
            return NDIS_STATUS_SUCCESS;
        case OID_PNP_SET_POWER:
            Request->DATA.SET_INFORMATION.BytesRead = in_len;
            return NDIS_STATUS_SUCCESS;
        default:
            return NDIS_STATUS_NOT_SUPPORTED;
        }
    }
    if (Request->RequestType == NdisRequestMethod) {
        return NDIS_STATUS_NOT_SUPPORTED;
    }
    return NDIS_STATUS_NOT_SUPPORTED;
}

static VOID MPCancelSend(NDIS_HANDLE MiniportAdapterContext,
                         PVOID CancelId)
{
    UNREFERENCED_PARAMETER(MiniportAdapterContext);
    UNREFERENCED_PARAMETER(CancelId);
}

static VOID MPCancelOidRequest(NDIS_HANDLE MiniportAdapterContext,
                               PVOID RequestId)
{
    UNREFERENCED_PARAMETER(MiniportAdapterContext);
    UNREFERENCED_PARAMETER(RequestId);
}

static BOOLEAN MPCheckForHangEx(NDIS_HANDLE MiniportAdapterContext)
{
    UNREFERENCED_PARAMETER(MiniportAdapterContext);
    return FALSE;
}

static NDIS_STATUS MPResetEx(NDIS_HANDLE MiniportAdapterContext,
                             PBOOLEAN AddressingReset)
{
    PMTK_NDIS_ADAPTER a = (PMTK_NDIS_ADAPTER)MiniportAdapterContext;
    UNREFERENCED_PARAMETER(AddressingReset);
    if (a == NULL) return NDIS_STATUS_FAILURE;
    return NDIS_STATUS_SUCCESS;
}

static VOID MPDevicePnPEventNotify(NDIS_HANDLE MiniportAdapterContext,
                                   PNET_DEVICE_PNP_EVENT NetDevicePnPEvent)
{
    UNREFERENCED_PARAMETER(MiniportAdapterContext);
    UNREFERENCED_PARAMETER(NetDevicePnPEvent);
}

static VOID MPShutdownEx(NDIS_HANDLE MiniportAdapterContext,
                         NDIS_SHUTDOWN_ACTION ShutdownAction)
{
    UNREFERENCED_PARAMETER(MiniportAdapterContext);
    UNREFERENCED_PARAMETER(ShutdownAction);
}

/* ------------------------------------------------------------------------- */
/* NDIS control device (\\.\MtkWifi0) via NdisRegisterDeviceEx                */
/* ------------------------------------------------------------------------- */
static NTSTATUS ctrl_create_close(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS ctrl_ioctl(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    ULONG code = sp->Parameters.DeviceIoControl.IoControlCode;
    ULONG in_len = sp->Parameters.DeviceIoControl.InputBufferLength;
    ULONG out_len = sp->Parameters.DeviceIoControl.OutputBufferLength;
    PVOID buf = Irp->AssociatedIrp.SystemBuffer;
    uint32_t info = 0;
    int32_t status;
    UNREFERENCED_PARAMETER(DeviceObject);
    status = mtk_wifi_core_control_ioctl(code, buf, in_len, out_len, &info);
    Irp->IoStatus.Status = (NTSTATUS)status;
    Irp->IoStatus.Information = info;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return (NTSTATUS)status;
}

static PDRIVER_DISPATCH g_CtrlDispatch[IRP_MJ_MAXIMUM_FUNCTION + 1];

static NTSTATUS ctrl_register_device(void)
{
    NDIS_DEVICE_OBJECT_ATTRIBUTES attrs;
    UNICODE_STRING dev_name;
    UNICODE_STRING sym_link;
    UNICODE_STRING sddl;
    NDIS_STATUS st;
    static const WCHAR dev_str[] = L"\\Device\\MtkWifi0";
    static const WCHAR sym_str[] = L"\\DosDevices\\MtkWifi0";
    static const WCHAR sddl_str[] = L"D:P(A;;GA;;;SY)(A;;GA;;;BA)";

    RtlInitUnicodeString(&dev_name, dev_str);
    RtlInitUnicodeString(&sym_link, sym_str);
    RtlInitUnicodeString(&sddl, sddl_str);
    NdisZeroMemory(g_CtrlDispatch, sizeof(g_CtrlDispatch));
    g_CtrlDispatch[IRP_MJ_CREATE] = ctrl_create_close;
    g_CtrlDispatch[IRP_MJ_CLOSE] = ctrl_create_close;
    g_CtrlDispatch[IRP_MJ_CLEANUP] = ctrl_create_close;
    g_CtrlDispatch[IRP_MJ_DEVICE_CONTROL] = ctrl_ioctl;
    NdisZeroMemory(&attrs, sizeof(attrs));
    attrs.Header.Type = NDIS_OBJECT_TYPE_DEVICE_OBJECT_ATTRIBUTES;
    attrs.Header.Revision = NDIS_DEVICE_OBJECT_ATTRIBUTES_REVISION_1;
    attrs.Header.Size = NDIS_SIZEOF_DEVICE_OBJECT_ATTRIBUTES_REVISION_1;
    attrs.DeviceName = &dev_name;
    attrs.SymbolicName = &sym_link;
    attrs.MajorFunctions = g_CtrlDispatch;
    attrs.ExtensionSize = 0;
    attrs.DefaultSDDLString = &sddl;
    attrs.DeviceClassGuid = NULL;
    mtk_wifi_core_logf("mtkwifi: NDIS NdisRegisterDeviceEx enter driver_handle=%08x dev=%s hdr_type=%02x rev=%u size=%u",
                       (uint32_t)(uintptr_t)g_NdisDriverHandle,
                       "\\Device\\MtkWifi0",
                       (uint32_t)attrs.Header.Type,
                       (uint32_t)attrs.Header.Revision,
                       (uint32_t)attrs.Header.Size);
    st = NdisRegisterDeviceEx(g_NdisDriverHandle, &attrs,
                              &g_ControlDeviceObject,
                              &g_ControlDeviceHandle);
    if (st != NDIS_STATUS_SUCCESS) {
        mtk_wifi_core_logf("mtkwifi: NDIS NdisRegisterDeviceEx failed status=%08x",
                           (uint32_t)st);
        DbgPrint("mtkwifi_ndis: NdisRegisterDeviceEx failed 0x%08x\n", st);
        return (NTSTATUS)st;
    }
    mtk_wifi_core_logf("mtkwifi: NDIS control device ready object=%08x handle=%08x",
                       (uint32_t)(uintptr_t)g_ControlDeviceObject,
                       (uint32_t)(uintptr_t)g_ControlDeviceHandle);
    DbgPrint("mtkwifi_ndis: control device \\Device\\MtkWifi0 ready\n");
    return STATUS_SUCCESS;
}

static VOID ndis_driver_unload(PDRIVER_OBJECT DriverObject)
{
    UNREFERENCED_PARAMETER(DriverObject);
    mtk_wifi_core_logf("mtkwifi: NDIS driver unload driver_handle=%08x",
                       (uint32_t)(uintptr_t)g_NdisDriverHandle);
    if (g_ControlDeviceHandle != NULL) {
        NdisDeregisterDeviceEx(g_ControlDeviceHandle);
        g_ControlDeviceHandle = NULL;
        g_ControlDeviceObject = NULL;
    }
    mtk_wifi_core_unload();
    if (g_NdisDriverHandle != NULL) {
        NdisMDeregisterMiniportDriver(g_NdisDriverHandle);
        g_NdisDriverHandle = NULL;
    }
}

int32_t mtk_wifi_ndis_driver_init(void *driver_object, void *registry_path)
{
    NDIS_MINIPORT_DRIVER_CHARACTERISTICS ch;
    NDIS_STATUS st;
    NTSTATUS nst;

    NdisZeroMemory(&ch, sizeof(ch));
    ch.Header.Type = NDIS_OBJECT_TYPE_MINIPORT_DRIVER_CHARACTERISTICS;
    ch.Header.Revision = NDIS_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_2;
    ch.Header.Size = NDIS_SIZEOF_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_2;
    ch.MajorNdisVersion = 6;
    ch.MinorNdisVersion = 30;
    ch.MajorDriverVersion = 1;
    ch.MinorDriverVersion = 0;
    ch.Flags = 0;
    ch.SetOptionsHandler = NULL;
    ch.InitializeHandlerEx = MPInitializeEx;
    ch.HaltHandlerEx = MPHaltEx;
    ch.UnloadHandler = ndis_driver_unload;
    ch.PauseHandler = MPPause;
    ch.RestartHandler = MPRestart;
    ch.OidRequestHandler = MPOidRequest;
    ch.SendNetBufferListsHandler = MPSendNetBufferLists;
    ch.ReturnNetBufferListsHandler = MPReturnNetBufferLists;
    ch.CancelSendHandler = MPCancelSend;
    ch.CheckForHangHandlerEx = MPCheckForHangEx;
    ch.ResetHandlerEx = MPResetEx;
    ch.DevicePnPEventNotifyHandler = MPDevicePnPEventNotify;
    ch.ShutdownHandlerEx = MPShutdownEx;
    ch.CancelOidRequestHandler = MPCancelOidRequest;
    ch.DirectOidRequestHandler = NULL;
    ch.CancelDirectOidRequestHandler = NULL;

    mtk_wifi_core_logf("mtkwifi: NDIS register begin driver=%08x reg=%08x ctx=%08x ch=%08x hdr_type=%02x rev=%u size=%u ndis=%u.%u drv=%u.%u flags=%08x irql=%u",
                       (uint32_t)(uintptr_t)driver_object,
                       (uint32_t)(uintptr_t)registry_path,
                       (uint32_t)(uintptr_t)&g_NdisDriverContext,
                       (uint32_t)(uintptr_t)&ch,
                       (uint32_t)ch.Header.Type,
                       (uint32_t)ch.Header.Revision,
                       (uint32_t)ch.Header.Size,
                       (uint32_t)ch.MajorNdisVersion,
                       (uint32_t)ch.MinorNdisVersion,
                       (uint32_t)ch.MajorDriverVersion,
                       (uint32_t)ch.MinorDriverVersion,
                       (uint32_t)ch.Flags,
                       (uint32_t)KeGetCurrentIrql());
    mtk_wifi_core_logf("mtkwifi: NDIS callbacks init=%u halt=%u unload=%u pause=%u restart=%u oid=%u send=%u ret=%u cancel_send=%u checkhang=%u reset=%u pnp=%u shutdown=%u cancel_oid=%u direct_oid=%u cancel_direct=%u",
                       ch.InitializeHandlerEx != NULL,
                       ch.HaltHandlerEx != NULL,
                       ch.UnloadHandler != NULL,
                       ch.PauseHandler != NULL,
                       ch.RestartHandler != NULL,
                       ch.OidRequestHandler != NULL,
                       ch.SendNetBufferListsHandler != NULL,
                       ch.ReturnNetBufferListsHandler != NULL,
                       ch.CancelSendHandler != NULL,
                       ch.CheckForHangHandlerEx != NULL,
                       ch.ResetHandlerEx != NULL,
                       ch.DevicePnPEventNotifyHandler != NULL,
                       ch.ShutdownHandlerEx != NULL,
                       ch.CancelOidRequestHandler != NULL,
                       ch.DirectOidRequestHandler != NULL,
                       ch.CancelDirectOidRequestHandler != NULL);

    st = NdisMRegisterMiniportDriver((PDRIVER_OBJECT)driver_object,
                                     (PUNICODE_STRING)registry_path,
                                     &g_NdisDriverContext, &ch,
                                     &g_NdisDriverHandle);
    if (st != NDIS_STATUS_SUCCESS) {
        mtk_wifi_core_logf("mtkwifi: NDIS NdisMRegisterMiniportDriver failed status=%08x ndis=%u.%u hdr_type=%02x rev=%u size=%u flags=%08x cancel_send=%u cancel_oid=%u",
                           (uint32_t)st,
                           (uint32_t)ch.MajorNdisVersion,
                           (uint32_t)ch.MinorNdisVersion,
                           (uint32_t)ch.Header.Type,
                           (uint32_t)ch.Header.Revision,
                           (uint32_t)ch.Header.Size,
                           (uint32_t)ch.Flags,
                           ch.CancelSendHandler != NULL,
                           ch.CancelOidRequestHandler != NULL);
        DbgPrint("mtkwifi_ndis: NdisMRegisterMiniportDriver failed 0x%08x\n",
                 st);
        return (int32_t)st;
    }
    mtk_wifi_core_logf("mtkwifi: NDIS NdisMRegisterMiniportDriver success handle=%08x ctx=%08x",
                       (uint32_t)(uintptr_t)g_NdisDriverHandle,
                       (uint32_t)(uintptr_t)&g_NdisDriverContext);
    nst = ctrl_register_device();
    if (!NT_SUCCESS(nst)) {
        mtk_wifi_core_logf("mtkwifi: NDIS control device register failed status=%08x; deregistering miniport",
                           (uint32_t)nst);
        NdisMDeregisterMiniportDriver(g_NdisDriverHandle);
        g_NdisDriverHandle = NULL;
        return (int32_t)nst;
    }
    mtk_wifi_core_logf("mtkwifi: NDIS 6.30 miniport registered");
    DbgPrint("mtkwifi_ndis: NDIS 6.30 miniport registered\n");
    return (int32_t)STATUS_SUCCESS;
}
