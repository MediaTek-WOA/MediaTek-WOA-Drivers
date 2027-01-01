/*
 * MT6895 / MT6637 Wi-Fi W5B NDIS WDI miniport front-end (W5B-2).
 *
 * The driver registers as an NDIS WDI miniport so Windows' own WLAN stack
 * (WdiWiFi.sys + wlansvc) owns the adapter and the native Wi-Fi UI:
 *   - adapter lifecycle and capabilities
 *   - station port create/delete
 *   - software radio state
 *   - WDI_TASK_SCAN -> WDI_INDICATION_BSS_ENTRY_LIST + SCAN_COMPLETE
 *   - WDI_TASK_CONNECT / DISCONNECT, association/link/connect indications
 *   - WDI_SET_ADD/DELETE_CIPHER_KEYS + SET_DEFAULT_KEY_ID (host 4-way)
 *   - TAL 802.11 MSDU <-> 802.3 MSDU TX/RX data path for EAPOL and IP
 *
 * The persistent hardware runtime (W1-W3 boot + repeated W3 scans + raw
 * beacon/probe-response capture) lives in mtkwifi.c.  The existing
 * \\.\MtkWifi0 control device and W1-W5 IOCTLs remain available.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define NDIS_MINIPORT_DRIVER 1
#define NDIS650_MINIPORT 1

#include <ntddk.h>
#include <ndis.h>
#include <dot11wdi.h>
#include <wditypes.hpp>
#include <TlvGeneratorParser.hpp>
#include <stdint.h>
#include "mtkwifi_ndis_bridge.h"
#include "mtkwifi_w4.h"

#define MTK_WDI_TAG          'D5WM'
#define MTK_WDI_REQ_RING     64u
#define MTK_WDI_BSS_BATCH    8u
#define MTK_WDI_RX_BUFS      64u
#define MTK_WDI_RX_BUF_SIZE  2048u
#define MTK_WDI_TX_BATCH     16u
#define MTK_WDI_TX_ID_MAX    128u
#define MTK_WDI_AP_PEER_ID   1u
#define MTK_WDI_GROUP_PEER_ID 0u

typedef struct _MTK_WDI_RX_BUF {
    PNET_BUFFER_LIST Nbl;
    PMDL Mdl;
    PUCHAR Buf;
    struct _MTK_WDI_RX_BUF *Next;
} MTK_WDI_RX_BUF;

typedef struct _MTK_WDI_ADAPTER {
    NDIS_HANDLE MiniportAdapterHandle;
    NDIS_HANDLE DataPathHandle;
    NDIS_WDI_DATA_API DataApi;
    NDIS_WDI_OPEN_ADAPTER_COMPLETE_HANDLER OpenComplete;
    NDIS_WDI_CLOSE_ADAPTER_COMPLETE_HANDLER CloseComplete;
    TLV_CONTEXT Tlv;

    UCHAR PermanentAddress[6];
    UCHAR CurrentAddress[6];
    UCHAR Reserved[2];

    KSPIN_LOCK Lock;
    KSPIN_LOCK DataLock;
    KEVENT WakeEvent;
    KEVENT ExitEvent;
    PNDIS_OID_REQUEST Ring[MTK_WDI_REQ_RING];
    ULONG RingHead;
    ULONG RingCount;

    volatile LONG Accepting;
    volatile LONG StopWorker;
    volatile LONG WorkerRunning;
    volatile LONG WorkerCreated;
    volatile LONG Closing;

    BOOLEAN HwReady;
    BOOLEAN OpenStarted;
    BOOLEAN OpenCompleted;
    BOOLEAN BootFailed;
    BOOLEAN PortCreated;
    BOOLEAN RadioOn;
    BOOLEAN GroupPeer;
    BOOLEAN TalStarted;
    UINT16 PortId;
    UINT16 TalPortId;

    BOOLEAN ScanActive;
    UINT16 ScanPortId;
    UINT32 ScanTid;
    UINT32 ScanIhv;

    ULONG ScanTasks;
    ULONG BssIndicated;
    ULONG Unsupported;

    /* TAL data path */
    NDIS_HANDLE NblPool;
    MTK_WDI_RX_BUF RxBufs[MTK_WDI_RX_BUFS];
    MTK_WDI_RX_BUF *RxFree;
    PNET_BUFFER_LIST RxPendHead;
    PNET_BUFFER_LIST RxPendTail;
    BOOLEAN RxStopped;
    BOOLEAN RxPaused;
    BOOLEAN RxIndicating;
    BOOLEAN RxStopPending;
    BOOLEAN TalHaveApi;
    BOOLEAN TxPaused;
    ULONG RxResumes;
    WDI_PEER_ID GroupPeerId;
    WDI_PEER_ID ApPeerId;
    BOOLEAN ApPeer;
    UCHAR TxGather[MTK_WIFI_W5B_FRAME_MAX];
    UCHAR TxEth[MTK_WIFI_W5B_FRAME_MAX];
    ULONG RxIndicated;
    ULONG RxDropped;
    ULONG TxSends;
    ULONG TxCandidates;
    ULONG TxDropped;

    /* W5B-2 station link state */
    BOOLEAN Associated;
    BOOLEAN LinkIndicated;
    BOOLEAN PortAuthorized;
    UCHAR ConnBssid[6];
    UCHAR ConnReserved[2];
    UCHAR ConnSsid[32];
    UINT32 ConnSsidLen;
    UINT32 ConnChannel;
    UINT32 ConnBand;
    INT32 ConnRssi;
    UINT32 ConnAuthUpper;
    UINT32 ConnAuthAlgo;
    UINT32 ConnUnicastCipher;
    UINT32 ConnMulticastCipher;
    UINT32 ConnIhv;
    UINT16 ConnPortId;
    UINT16 ConnPad;
    ULONG ConnectTasks;
    ULONG ConnectFailures;
    ULONG KeyAdds;
    ULONG KeyDeletes;
    ULONG KeyErrors;
    ULONG LinkUpdates;
} MTK_WDI_ADAPTER, *PMTK_WDI_ADAPTER;

static NDIS_HANDLE g_WdiDriverHandle;
static NDIS_HANDLE g_WdiDriverContext;
static PMTK_WDI_ADAPTER g_WdiAdapter;
static NDIS_HANDLE g_ControlDeviceHandle;
static PDEVICE_OBJECT g_ControlDeviceObject;

static VOID wdi_worker(PVOID context);
static VOID wdi_drain_rx(PMTK_WDI_ADAPTER a);
static VOID wdi_handle_disconnect_event(PMTK_WDI_ADAPTER a);
static VOID wdi_rx_kick(PMTK_WDI_ADAPTER a);
static VOID wdi_rx_drop_pending(PMTK_WDI_ADAPTER a);
static VOID wdi_rx_pool_free(PMTK_WDI_ADAPTER a);
static BOOLEAN wdi_rx_pool_alloc(PMTK_WDI_ADAPTER a);
static VOID wdi_disconnect_link(PMTK_WDI_ADAPTER a, WDI_ASSOC_STATUS reason,
                                BOOLEAN indicate, uint32_t deauth_reason);
static VOID wdi_peer_ensure_group(PMTK_WDI_ADAPTER a);
static VOID wdi_peer_up(PMTK_WDI_ADAPTER a, const UCHAR *bssid);
static VOID wdi_peer_down(PMTK_WDI_ADAPTER a);
static VOID wdi_tx_force_restart(PMTK_WDI_ADAPTER a);
static VOID wdi_tx_restart_if_needed(PMTK_WDI_ADAPTER a);
static VOID wdi_drain_tx_before_key(PMTK_WDI_ADAPTER a);
static VOID wdi_service_worker(PMTK_WDI_ADAPTER a);

/* ------------------------------------------------------------------------- */
/* Logging / small helpers                                                    */
/* ------------------------------------------------------------------------- */
static BOOLEAN wdi_is_wdi_oid(NDIS_OID oid)
{
    return (oid & 0xFFFF0000u) == (WDI_OID_PREFIX & 0xFFFF0000u);
}

static VOID wdi_assign_blob(WDI_BYTE_BLOB *blob, UINT8 *data, UINT32 len)
{
    blob->ElementCount = len;
    blob->pElements = data;
    blob->MemoryInternallyAllocated = FALSE;
}

/* ------------------------------------------------------------------------- */
/* WDI request / indication plumbing                                          */
/* ------------------------------------------------------------------------- */
static VOID wdi_complete_oid(PMTK_WDI_ADAPTER a, PNDIS_OID_REQUEST req,
                             NDIS_STATUS status, ULONG bytes)
{
    PWDI_MESSAGE_HEADER h;
    ULONG out;

    if (a == NULL || req == NULL) return;
    h = (PWDI_MESSAGE_HEADER)req->DATA.METHOD_INFORMATION.InformationBuffer;
    out = req->DATA.METHOD_INFORMATION.OutputBufferLength;
    if (h != NULL && out >= sizeof(*h)) {
        h->Status = status;
        if (status == NDIS_STATUS_SUCCESS && bytes < sizeof(*h)) {
            bytes = sizeof(*h);
        }
    } else {
        bytes = 0;
    }
    req->DATA.METHOD_INFORMATION.BytesWritten =
        (bytes <= out) ? bytes : out;
    req->DATA.METHOD_INFORMATION.BytesRead =
        req->DATA.METHOD_INFORMATION.InputBufferLength;
    NdisMOidRequestComplete(a->MiniportAdapterHandle, req, status);
}

static VOID wdi_complete_oid_tlv(PMTK_WDI_ADAPTER a, PNDIS_OID_REQUEST req,
                                 PWDI_MESSAGE_HEADER h, const UINT8 *tlv,
                                 ULONG tlv_len)
{
    ULONG out = req->DATA.METHOD_INFORMATION.OutputBufferLength;
    ULONG need = (ULONG)(sizeof(*h) + tlv_len);

    if (h == NULL || out < need) {
        req->DATA.METHOD_INFORMATION.BytesNeeded = need;
        wdi_complete_oid(a, req, NDIS_STATUS_BUFFER_TOO_SHORT, 0);
        return;
    }
    if (tlv != NULL && tlv_len != 0u) {
        RtlCopyMemory((PUCHAR)h + sizeof(*h), tlv, tlv_len);
    }
    h->Status = NDIS_STATUS_SUCCESS;
    req->DATA.METHOD_INFORMATION.BytesWritten = need;
    req->DATA.METHOD_INFORMATION.BytesRead =
        req->DATA.METHOD_INFORMATION.InputBufferLength;
    NdisMOidRequestComplete(a->MiniportAdapterHandle, req,
                            NDIS_STATUS_SUCCESS);
}

static BOOLEAN wdi_indicate(PMTK_WDI_ADAPTER a, UINT16 message_id,
                            const WDI_MESSAGE_HEADER *header,
                            const UINT8 *tlv, ULONG tlv_len)
{
    PNDIS_STATUS_INDICATION ind;
    PWDI_MESSAGE_HEADER h;
    SIZE_T size = sizeof(*ind) + sizeof(*h) + tlv_len;

    if (a == NULL || a->MiniportAdapterHandle == NULL) return FALSE;
    ind = (PNDIS_STATUS_INDICATION)ExAllocatePoolWithTag(
        NonPagedPoolNx, size, MTK_WDI_TAG);
    if (ind == NULL) {
        mtk_wifi_core_logf("mtkwifi: WDI indication alloc failed id=%u len=%u",
                           (uint32_t)message_id, (uint32_t)tlv_len);
        return FALSE;
    }
    RtlZeroMemory(ind, size);
    h = (PWDI_MESSAGE_HEADER)(ind + 1);
    *h = *header;
    if (tlv != NULL && tlv_len != 0u) {
        RtlCopyMemory(h + 1, tlv, tlv_len);
    }
    ind->Header.Type = NDIS_OBJECT_TYPE_STATUS_INDICATION;
    ind->Header.Revision = NDIS_STATUS_INDICATION_REVISION_1;
    ind->Header.Size = NDIS_SIZEOF_STATUS_INDICATION_REVISION_1;
    ind->SourceHandle = a->MiniportAdapterHandle;
    ind->PortNumber = 0;
    ind->StatusCode = WDI_DEFINE_INDICATION(message_id);
    ind->StatusBuffer = h;
    ind->StatusBufferSize = (ULONG)(sizeof(*h) + tlv_len);
    NdisMIndicateStatusEx(a->MiniportAdapterHandle, ind);
    ExFreePoolWithTag(ind, MTK_WDI_TAG);
    return TRUE;
}

static VOID wdi_indicate_task(PMTK_WDI_ADAPTER a, UINT16 message_id,
                              UINT16 port_id, UINT32 tid, UINT32 ihv,
                              NDIS_STATUS status)
{
    WDI_MESSAGE_HEADER h;
    RtlZeroMemory(&h, sizeof(h));
    h.PortId = port_id;
    h.Status = status;
    h.TransactionId = tid;
    h.IhvSpecificId = ihv;
    (void)wdi_indicate(a, message_id, &h, NULL, 0);
}

static PNDIS_OID_REQUEST wdi_queue_pop(PMTK_WDI_ADAPTER a)
{
    PNDIS_OID_REQUEST req = NULL;
    KIRQL irql;
    KeAcquireSpinLock(&a->Lock, &irql);
    if (a->RingCount != 0u) {
        req = a->Ring[a->RingHead];
        a->Ring[a->RingHead] = NULL;
        a->RingHead = (a->RingHead + 1u) % MTK_WDI_REQ_RING;
        a->RingCount--;
    }
    KeReleaseSpinLock(&a->Lock, irql);
    return req;
}

/* ------------------------------------------------------------------------- */
/* Capabilities                                                               */
/* ------------------------------------------------------------------------- */
static VOID wdi_fill_rates(WDI_DATA_RATE_LIST *list, const UINT16 *rates,
                           ULONG count)
{
    ULONG i;
    for (i = 0; i < count; ++i) {
        list[i].DataRateFlag = (UINT8)(WDI_DATA_RATE_RX_RATE |
                                       WDI_DATA_RATE_TX_RATE);
        list[i].DataRateValue = rates[i];
    }
}

static NDIS_STATUS wdi_build_capabilities(PMTK_WDI_ADAPTER a,
                                          ULONG *out_len, UINT8 **out_tlv)
{
    static const UINT16 cck_rates[] = { 2, 4, 11, 22 };
    static const UINT16 erp_rates[] = { 2, 4, 11, 22, 12, 18, 24, 36,
                                        48, 72, 96, 108 };
    static const UINT16 ofdm_rates[] = { 12, 18, 24, 36, 48, 72, 96, 108 };
    static const UINT16 ht_rates[] = { 13, 26, 39, 52, 78, 104, 117, 130 };
    static const UINT8 ch5[] = { 36, 40, 44, 48, 149, 153, 157, 161, 165 };
    static const CHAR fw_version[] = "MT6637 W5B-1";

    WDI_ALGO_PAIRS unicast[2];
    WDI_ALGO_PAIRS multicast_data[2];
    WDI_ALGO_PAIRS multicast_mgmt[1];
    WDI_CHANNEL_MAPPING_ENTRY chans[13 + sizeof(ch5)];
    WDI_BAND_INFO_CONTAINER bands[2];
    WDI_PHY_INFO_CONTAINER phys[4];
    WDI_PHY_TYPE phy24[3];
    WDI_PHY_TYPE phy5[2];
    WDI_DATA_RATE_LIST cck[4], erp[12], ofdm[8], ht[8];
    UINT32 width20 = 20;
    UINT32 power = 100;
    WDI_GET_ADAPTER_CAPABILITIES_PARAMETERS caps;
    WDI_GET_ADAPTER_CAPABILITIES_PARAMETERS *p = &caps;
    ULONG i;

    if (a == NULL || out_len == NULL || out_tlv == NULL) {
        return NDIS_STATUS_INVALID_DATA;
    }
    *out_len = 0;
    *out_tlv = NULL;
    RtlZeroMemory(p, sizeof(*p));

    p->Optional.CommunicationAttributes_IsPresent = 1;
    p->CommunicationAttributes.Optional.CommunicationCapabilities_IsPresent = 1;
    p->CommunicationAttributes.CommunicationCapabilities.MaxCommandSize = 0x10000;

    p->InterfaceAttributes.InterfaceCapabilities.MTUSize = 1500;
    p->InterfaceAttributes.InterfaceCapabilities.MaxMultiCastListSize = 32;
    p->InterfaceAttributes.InterfaceCapabilities.BackFillSize = 0;
    RtlCopyMemory(p->InterfaceAttributes.InterfaceCapabilities.Address.Address,
                  a->CurrentAddress, 6);
    p->InterfaceAttributes.InterfaceCapabilities.MaxTxRate = 433300;
    p->InterfaceAttributes.InterfaceCapabilities.MaxRxRate = 433300;
    p->InterfaceAttributes.InterfaceCapabilities.HardwareRadioState = TRUE;
    p->InterfaceAttributes.InterfaceCapabilities.SoftwareRadioState =
        a->RadioOn ? TRUE : FALSE;
    p->InterfaceAttributes.InterfaceCapabilities.SupportPLR = FALSE;
    p->InterfaceAttributes.InterfaceCapabilities.SupportFLR = FALSE;
    p->InterfaceAttributes.InterfaceCapabilities.ActionFramesSupported = FALSE;
    p->InterfaceAttributes.InterfaceCapabilities.NumRxStreams = 1;
    p->InterfaceAttributes.InterfaceCapabilities.NumTxStreams = 1;
    p->InterfaceAttributes.InterfaceCapabilities.NumChannels = 1;
    p->InterfaceAttributes.InterfaceCapabilities.BluetoothCoexistenceSupport =
        WDI_BLUETOOTH_COEXISTENCE_PERFORMANCE_MAINTAINED;
    p->InterfaceAttributes.InterfaceCapabilities.SupportsNonWdiOidRequests = FALSE;
    p->InterfaceAttributes.FirmwareVersion.ElementCount =
        (UINT32)sizeof(fw_version);
    p->InterfaceAttributes.FirmwareVersion.pElements = (CHAR *)fw_version;
    p->InterfaceAttributes.FirmwareVersion.MemoryInternallyAllocated = FALSE;

    p->StationAttributes.StationCapabilities.ScanSSIDListSize = 1;
    p->StationAttributes.StationCapabilities.DesiredBSSIDListSize = 8;
    p->StationAttributes.StationCapabilities.DesiredSSIDListSize = 1;
    p->StationAttributes.StationCapabilities.PrivacyExemptionListSize = 8;
    p->StationAttributes.StationCapabilities.KeyMappingTableSize = 4;
    p->StationAttributes.StationCapabilities.DefaultKeyTableSize = 4;
    p->StationAttributes.StationCapabilities.WEPKeyValueMaxLength = 0;
    p->StationAttributes.StationCapabilities.MaxNumPerSTA = 4;
    p->StationAttributes.StationCapabilities.SupportedQOSFlags = 0;
    p->StationAttributes.StationCapabilities.HostFIPSModeImplemented = 0;
    p->StationAttributes.StationCapabilities.MFPCapable = 0;
    p->StationAttributes.StationCapabilities.AutoPowerSaveMode = FALSE;
    p->StationAttributes.StationCapabilities.BSSListCachemanagement = FALSE;
    p->StationAttributes.StationCapabilities.ConnectBSSSelectionOverride = FALSE;
    p->StationAttributes.StationCapabilities.uMaxNetworkOffloadListSize = 0;
    p->StationAttributes.StationCapabilities.HESSIDConnectionSupported = FALSE;
    p->StationAttributes.StationCapabilities.DisconnectedStandbySupported = FALSE;
    p->StationAttributes.StationCapabilities.FTMAsInitiatorSupport = FALSE;
    p->StationAttributes.StationCapabilities.FTMNumberOfSupportedTargets = 0;
    p->StationAttributes.StationCapabilities.HostWPA3FIPSModeEnabled = FALSE;

    RtlZeroMemory(unicast, sizeof(unicast));
    unicast[0].AuthAlgorithm = WDI_AUTH_ALGO_80211_OPEN;
    unicast[0].CipherAlgorithm = WDI_CIPHER_ALGO_NONE;
    unicast[1].AuthAlgorithm = WDI_AUTH_ALGO_RSNA_PSK;
    unicast[1].CipherAlgorithm = WDI_CIPHER_ALGO_CCMP;
    RtlZeroMemory(multicast_data, sizeof(multicast_data));
    multicast_data[0].AuthAlgorithm = WDI_AUTH_ALGO_80211_OPEN;
    multicast_data[0].CipherAlgorithm = WDI_CIPHER_ALGO_NONE;
    multicast_data[1].AuthAlgorithm = WDI_AUTH_ALGO_RSNA_PSK;
    multicast_data[1].CipherAlgorithm = WDI_CIPHER_ALGO_CCMP;
    RtlZeroMemory(multicast_mgmt, sizeof(multicast_mgmt));
    multicast_mgmt[0].AuthAlgorithm = WDI_AUTH_ALGO_80211_OPEN;
    multicast_mgmt[0].CipherAlgorithm = WDI_CIPHER_ALGO_NONE;

    p->StationAttributes.Optional.UnicastAlgorithms_IsPresent = 1;
    p->StationAttributes.UnicastAlgorithms.ElementCount = 2;
    p->StationAttributes.UnicastAlgorithms.pElements = unicast;
    p->StationAttributes.UnicastAlgorithms.MemoryInternallyAllocated = FALSE;
    p->StationAttributes.Optional.MulticastDataAlgorithms_IsPresent = 1;
    p->StationAttributes.MulticastDataAlgorithms.ElementCount = 2;
    p->StationAttributes.MulticastDataAlgorithms.pElements = multicast_data;
    p->StationAttributes.MulticastDataAlgorithms.MemoryInternallyAllocated = FALSE;
    p->StationAttributes.Optional.MulticastManagementAlgorithms_IsPresent = 1;
    p->StationAttributes.MulticastManagementAlgorithms.ElementCount = 1;
    p->StationAttributes.MulticastManagementAlgorithms.pElements = multicast_mgmt;
    p->StationAttributes.MulticastManagementAlgorithms.MemoryInternallyAllocated = FALSE;

    p->Optional.DatapathAttributes_IsPresent = 1;
    p->DatapathAttributes.Optional.DataPathCapabilities_IsPresent = 1;
    p->DatapathAttributes.DataPathCapabilities.InterconnectType =
        WDI_INTERCONNECT_MEMORY_MAPPED;
    p->DatapathAttributes.DataPathCapabilities.MaxNumPeers = 4;
    p->DatapathAttributes.DataPathCapabilities.TxTargetPriorityQueueing = TRUE;
    p->DatapathAttributes.DataPathCapabilities.TxMaxScatterGatherElementsPerFrame = 255;
    p->DatapathAttributes.DataPathCapabilities.TxExplicitSendCompleteFlagRequired = TRUE;
    p->DatapathAttributes.DataPathCapabilities.TxMinEffectiveFrameSize = 0;
    p->DatapathAttributes.DataPathCapabilities.TxFrameSizeGranularity = 1;
    p->DatapathAttributes.DataPathCapabilities.RxTxForwarding = FALSE;
    p->DatapathAttributes.DataPathCapabilities.RxMaxThroughput = 433;

    RtlZeroMemory(chans, sizeof(chans));
    for (i = 0; i < 13u; ++i) {
        chans[i].ChannelNumber = (UINT32)(i + 1u);
        chans[i].ChannelCenterFrequency = 2412u + 5u * (UINT32)i;
    }
    for (i = 0; i < (ULONG)sizeof(ch5); ++i) {
        chans[13u + i].ChannelNumber = ch5[i];
        chans[13u + i].ChannelCenterFrequency =
            5000u + 5u * (UINT32)ch5[i];
    }

    RtlZeroMemory(bands, sizeof(bands));
    bands[0].BandCapabilities.BandID = WDI_BAND_ID_2400;
    bands[0].BandCapabilities.BandState = TRUE;
    phy24[0] = WDI_PHY_TYPE_HRDSSS;
    phy24[1] = WDI_PHY_TYPE_ERP;
    phy24[2] = WDI_PHY_TYPE_HT;
    bands[0].ValidPhyTypes.ElementCount = 3;
    bands[0].ValidPhyTypes.pElements = phy24;
    bands[0].ValidPhyTypes.MemoryInternallyAllocated = FALSE;
    bands[0].ValidChannelTypes.ElementCount = 13;
    bands[0].ValidChannelTypes.pElements = &chans[0];
    bands[0].ValidChannelTypes.MemoryInternallyAllocated = FALSE;
    bands[0].ChannelWidthList.ElementCount = 1;
    bands[0].ChannelWidthList.pElements = &width20;
    bands[0].ChannelWidthList.MemoryInternallyAllocated = FALSE;

    bands[1].BandCapabilities.BandID = WDI_BAND_ID_5000;
    bands[1].BandCapabilities.BandState = TRUE;
    phy5[0] = WDI_PHY_TYPE_OFDM;
    phy5[1] = WDI_PHY_TYPE_HT;
    bands[1].ValidPhyTypes.ElementCount = 2;
    bands[1].ValidPhyTypes.pElements = phy5;
    bands[1].ValidPhyTypes.MemoryInternallyAllocated = FALSE;
    bands[1].ValidChannelTypes.ElementCount = (UINT32)sizeof(ch5);
    bands[1].ValidChannelTypes.pElements = &chans[13];
    bands[1].ValidChannelTypes.MemoryInternallyAllocated = FALSE;
    bands[1].ChannelWidthList.ElementCount = 1;
    bands[1].ChannelWidthList.pElements = &width20;
    bands[1].ChannelWidthList.MemoryInternallyAllocated = FALSE;
    p->Optional.BandInfo_IsPresent = 1;
    p->BandInfo.ElementCount = 2;
    p->BandInfo.pElements = bands;
    p->BandInfo.MemoryInternallyAllocated = FALSE;

    RtlZeroMemory(cck, sizeof(cck));
    RtlZeroMemory(erp, sizeof(erp));
    RtlZeroMemory(ofdm, sizeof(ofdm));
    RtlZeroMemory(ht, sizeof(ht));
    wdi_fill_rates(cck, cck_rates, 4);
    wdi_fill_rates(erp, erp_rates, 12);
    wdi_fill_rates(ofdm, ofdm_rates, 8);
    wdi_fill_rates(ht, ht_rates, 8);
    RtlZeroMemory(phys, sizeof(phys));
    phys[0].PhyCapabilities.PhyType = WDI_PHY_TYPE_HRDSSS;
    phys[0].PhyCapabilities.MPDUMaxLength = 2346;
    phys[0].TxPowerLevelList.ElementCount = 1;
    phys[0].TxPowerLevelList.pElements = &power;
    phys[0].TxPowerLevelList.MemoryInternallyAllocated = FALSE;
    phys[0].DataRateList.ElementCount = 4;
    phys[0].DataRateList.pElements = cck;
    phys[0].DataRateList.MemoryInternallyAllocated = FALSE;

    phys[1].PhyCapabilities.PhyType = WDI_PHY_TYPE_ERP;
    phys[1].PhyCapabilities.MPDUMaxLength = 2346;
    phys[1].TxPowerLevelList.ElementCount = 1;
    phys[1].TxPowerLevelList.pElements = &power;
    phys[1].TxPowerLevelList.MemoryInternallyAllocated = FALSE;
    phys[1].DataRateList.ElementCount = 12;
    phys[1].DataRateList.pElements = erp;
    phys[1].DataRateList.MemoryInternallyAllocated = FALSE;

    phys[2].PhyCapabilities.PhyType = WDI_PHY_TYPE_HT;
    phys[2].PhyCapabilities.MPDUMaxLength = 2346;
    phys[2].TxPowerLevelList.ElementCount = 1;
    phys[2].TxPowerLevelList.pElements = &power;
    phys[2].TxPowerLevelList.MemoryInternallyAllocated = FALSE;
    phys[2].DataRateList.ElementCount = 8;
    phys[2].DataRateList.pElements = ht;
    phys[2].DataRateList.MemoryInternallyAllocated = FALSE;

    phys[3].PhyCapabilities.PhyType = WDI_PHY_TYPE_OFDM;
    phys[3].PhyCapabilities.MPDUMaxLength = 2346;
    phys[3].TxPowerLevelList.ElementCount = 1;
    phys[3].TxPowerLevelList.pElements = &power;
    phys[3].TxPowerLevelList.MemoryInternallyAllocated = FALSE;
    phys[3].DataRateList.ElementCount = 8;
    phys[3].DataRateList.pElements = ofdm;
    phys[3].DataRateList.MemoryInternallyAllocated = FALSE;

    p->Optional.PhyInfo_IsPresent = 1;
    p->PhyInfo.ElementCount = 4;
    p->PhyInfo.pElements = phys;
    p->PhyInfo.MemoryInternallyAllocated = FALSE;

    p->Optional.PmCapabilities_IsPresent = 1;
    p->PmCapabilities.MinMagicPacketWakeUp = NdisDeviceStateUnspecified;
    p->PmCapabilities.MinPatternWakeUp = NdisDeviceStateUnspecified;
    p->PmCapabilities.MinLinkChangeWakeUp = NdisDeviceStateUnspecified;

    /*
     * Generate the TLV while all stack-resident backing arrays above
     * (bands, phys, chans, rate lists, algo pairs, firmware string) are
     * still live.  Returning only a pointer-filled caps struct to the
     * caller left these pointers dangling and made the generator read
     * reused stack memory (NDIS_STATUS_INVALID_DATA / overflow).
     */
    return GenerateWdiGetAdapterCapabilitiesFromIhv(p, 0, &a->Tlv,
                                                    out_len, out_tlv);
}

static VOID wdi_get_capabilities(PMTK_WDI_ADAPTER a, PNDIS_OID_REQUEST req,
                                 PWDI_MESSAGE_HEADER h)
{
    NDIS_STATUS ns;
    UINT8 *tlv = NULL;
    ULONG tlv_len = 0;

    ns = wdi_build_capabilities(a, &tlv_len, &tlv);
    if (ns != NDIS_STATUS_SUCCESS) {
        mtk_wifi_core_logf("mtkwifi: WDI capabilities TLV generation failed status=%08x len=%u peer=%08x",
                           (uint32_t)ns, (uint32_t)tlv_len,
                           (a != NULL) ? (uint32_t)a->Tlv.PeerVersion : 0u);
        if (tlv != NULL) FreeGenerated(tlv);
        wdi_complete_oid(a, req, NDIS_STATUS_FAILURE, 0);
        return;
    }
    mtk_wifi_core_logf("mtkwifi: WDI capabilities TLV ok len=%u peer=%08x",
                       (uint32_t)tlv_len,
                       (a != NULL) ? (uint32_t)a->Tlv.PeerVersion : 0u);
    wdi_complete_oid_tlv(a, req, h, tlv, tlv_len);
    if (tlv != NULL) FreeGenerated(tlv);
}

/* ------------------------------------------------------------------------- */
/* Scan indication                                                            */
/* ------------------------------------------------------------------------- */
static UINT32 wdi_link_quality(INT32 rssi)
{
    INT32 q = 2 * (rssi + 100);
    if (q < 0) q = 0;
    if (q > 100) q = 100;
    return (UINT32)q;
}

static VOID wdi_indicate_bss_list(PMTK_WDI_ADAPTER a)
{
    UINT32 count = mtk_wifi_core_w5b_bss_count();
    UINT8 *body_buf;
    UINT32 i;

    if (count == 0u) return;
    body_buf = (UINT8 *)ExAllocatePoolWithTag(
        NonPagedPoolNx,
        (SIZE_T)MTK_WDI_BSS_BATCH * MTK_WIFI_W5B_BODY_MAX,
        MTK_WDI_TAG);
    if (body_buf == NULL) {
        mtk_wifi_core_logf("mtkwifi: WDI BSS body buffer alloc failed count=%u",
                           count);
        return;
    }
    for (i = 0u; i < count; i += MTK_WDI_BSS_BATCH) {
        WDI_BSS_ENTRY_CONTAINER entries[MTK_WDI_BSS_BATCH];
        WDI_INDICATION_BSS_ENTRY_LIST_PARAMETERS params;
        WDI_MESSAGE_HEADER ih;
        NDIS_STATUS ns;
        UINT8 *tlv = NULL;
        ULONG tlv_len = 0;
        UINT32 actual = 0u;
        UINT32 j;

        RtlZeroMemory(entries, sizeof(entries));
        RtlZeroMemory(&params, sizeof(params));
        for (j = 0u; j < MTK_WDI_BSS_BATCH && i + j < count; ++j) {
            MTK_WIFI_W5B_BSS_INFO info;
            UINT32 blen = 0u;
            UINT8 *body = body_buf + (SIZE_T)actual * MTK_WIFI_W5B_BODY_MAX;
            WDI_BSS_ENTRY_CONTAINER *e;

            if (!mtk_wifi_core_w5b_get_bss(i + j, &info, body,
                                           MTK_WIFI_W5B_BODY_MAX, &blen)) {
                continue;
            }
            if (blen == 0u) continue;
            e = &entries[actual];
            RtlCopyMemory(e->BSSID.Address, info.bssid, 6);
            e->SignalInfo.RSSI = info.rssi;
            e->SignalInfo.LinkQuality = wdi_link_quality(info.rssi);
            e->ChannelInfo.ChannelNumber = info.channel;
            e->ChannelInfo.BandId = (info.band == 1u) ?
                WDI_BAND_ID_2400 : WDI_BAND_ID_5000;
            if (info.is_probe != 0u) {
                e->Optional.ProbeResponseFrame_IsPresent = 1;
                wdi_assign_blob(&e->ProbeResponseFrame, body, blen);
            } else {
                e->Optional.BeaconFrame_IsPresent = 1;
                wdi_assign_blob(&e->BeaconFrame, body, blen);
            }
            actual++;
        }
        if (actual == 0u) continue;

        params.Optional.DeviceDescriptor_IsPresent = 1;
        params.DeviceDescriptor.ElementCount = actual;
        params.DeviceDescriptor.pElements = entries;
        params.DeviceDescriptor.MemoryInternallyAllocated = FALSE;
        ns = GenerateWdiIndicationBssEntryListFromIhv(&params, 0, &a->Tlv,
                                                      &tlv_len, &tlv);
        if (ns != NDIS_STATUS_SUCCESS) {
            mtk_wifi_core_logf("mtkwifi: WDI BSS_ENTRY_LIST generation failed status=%08x entries=%u",
                               (uint32_t)ns, actual);
            if (tlv != NULL) FreeGenerated(tlv);
            continue;
        }
        RtlZeroMemory(&ih, sizeof(ih));
        ih.PortId = a->ScanPortId;
        ih.Status = NDIS_STATUS_SUCCESS;
        ih.TransactionId = WDI_TRANSACTION_ID_UNSOLICIT;
        ih.IhvSpecificId = a->ScanIhv;
        if (wdi_indicate(a, WDI_INDICATION_BSS_ENTRY_LIST, &ih, tlv, tlv_len)) {
            a->BssIndicated += actual;
        }
        FreeGenerated(tlv);
    }
    ExFreePoolWithTag(body_buf, MTK_WDI_TAG);
}


/* ------------------------------------------------------------------------- */
/* W5B-2 frame conversion, security matching, peers and indications           */
/* ------------------------------------------------------------------------- */
static BOOLEAN wdi_mem_eq(const UCHAR *a, const UCHAR *b, ULONG n)
{
    ULONG i;
    for (i = 0; i < n; ++i) {
        if (a[i] != b[i]) return FALSE;
    }
    return TRUE;
}

static ULONG wdi_eth_to_80211(const UCHAR *bssid, const UCHAR *eth,
                              ULONG eth_len, UCHAR *out, ULONG out_max)
{
    static const UCHAR rfc1042[6] = { 0xAA, 0xAA, 0x03, 0x00, 0x00, 0x00 };
    static const UCHAR bridge[6] = { 0xAA, 0xAA, 0x03, 0x00, 0x00, 0xF8 };
    UINT32 type;
    ULONG body, n;

    if (bssid == NULL || eth == NULL || out == NULL || eth_len < 14u) {
        return 0;
    }
    type = ((UINT32)eth[12] << 8) | (UINT32)eth[13];
    body = eth_len - 14u;
    if (type < 0x0600u && type < body) body = type;
    n = 24u + (type >= 0x0600u ? 8u : 0u) + body;
    if (n > out_max) return 0;
    RtlZeroMemory(out, 24);
    out[0] = 0x08;                  /* data */
    out[1] = 0x02;                  /* From DS */
    RtlCopyMemory(out + 4, eth, 6); /* A1: destination */
    RtlCopyMemory(out + 10, bssid, 6); /* A2: AP */
    RtlCopyMemory(out + 16, eth + 6, 6); /* A3: source */
    n = 24u;
    if (type >= 0x0600u) {
        RtlCopyMemory(out + n,
                      (type == 0x80F3u || type == 0x8137u) ? bridge : rfc1042,
                      6);
        out[n + 6] = eth[12];
        out[n + 7] = eth[13];
        n += 8u;
    }
    if (body != 0u) {
        RtlCopyMemory(out + n, eth + 14, body);
    }
    return n + body;
}

static ULONG wdi_80211_to_eth(const UCHAR *f, ULONG len, UCHAR *out,
                              ULONG out_max)
{
    static const UCHAR rfc1042[6] = { 0xAA, 0xAA, 0x03, 0x00, 0x00, 0x00 };
    static const UCHAR bridge[6] = { 0xAA, 0xAA, 0x03, 0x00, 0x00, 0xF8 };
    const UCHAR *da;
    const UCHAR *sa;
    const UCHAR *b;
    ULONG hdr = 24u;
    ULONG blen;

    if (f == NULL || out == NULL || len < 24u) return 0;
    if ((f[0] & 0x0Cu) != 0x08u || (f[0] & 0x40u) != 0u ||
        (f[1] & 0x40u) != 0u) {
        return 0;
    }
    switch (f[1] & 3u) {
    case 1u:
        da = f + 16;
        sa = f + 10;
        break;
    case 0u:
        da = f + 4;
        sa = f + 10;
        break;
    default:
        return 0;
    }
    if ((f[0] & 0x80u) != 0u) {
        hdr += 2u;
        if ((f[1] & 0x80u) != 0u) hdr += 4u;
    }
    if (len < hdr) return 0;
    b = f + hdr;
    blen = len - hdr;
    if (blen >= 8u &&
        (wdi_mem_eq(b, rfc1042, 6) || wdi_mem_eq(b, bridge, 6))) {
        ULONG total = 14u + blen - 8u;
        if (total > out_max || total > 1514u) return 0;
        RtlCopyMemory(out, da, 6);
        RtlCopyMemory(out + 6, sa, 6);
        out[12] = b[6];
        out[13] = b[7];
        RtlCopyMemory(out + 14, b + 8, blen - 8u);
        return total;
    }
    if (blen == 0u || blen >= 0x0600u) return 0;
    if (14u + blen > out_max || 14u + blen > 1514u) return 0;
    RtlCopyMemory(out, da, 6);
    RtlCopyMemory(out + 6, sa, 6);
    out[12] = (UCHAR)(blen >> 8);
    out[13] = (UCHAR)blen;
    RtlCopyMemory(out + 14, b, blen);
    return 14u + blen;
}

static const UINT8 *wdi_find_ie(const UINT8 *ies, ULONG len, UINT8 id)
{
    ULONG i = 0;
    while (i + 2u <= len) {
        ULONG l = (ULONG)ies[i + 1u];
        if (i + 2u + l > len) return NULL;
        if (ies[i] == id) return ies + i;
        i += 2u + l;
    }
    return NULL;
}

static BOOLEAN wdi_suite(const UINT8 *p, UINT8 type)
{
    return p[0] == 0x00 && p[1] == 0x0F && p[2] == 0xAC && p[3] == type;
}

/* -1 unsupported, 0 open, 1 WPA2-PSK/CCMP */
static int wdi_bss_security(const UINT8 *body, ULONG body_len)
{
    UINT16 capability;
    const UINT8 *rsn;
    const UINT8 *p;
    ULONG rlen, off, n, i;
    BOOLEAN ccmp_pair = FALSE;
    BOOLEAN psk = FALSE;

    if (body == NULL || body_len < 12u) return -1;
    capability = (UINT16)((UINT16)body[10] | ((UINT16)body[11] << 8));
    rsn = wdi_find_ie(body + 12, body_len - 12u, 48u);
    if (rsn == NULL) {
        return ((capability & 0x0010u) == 0u) ? 0 : -1;
    }
    rlen = rsn[1];
    if (rlen < 18u) return -1;
    p = rsn + 2;
    if ((ULONG)(p[0] | ((UINT16)p[1] << 8)) != 1u) return -1;
    if (!wdi_suite(p + 2, 4u)) return -1; /* group cipher: CCMP only */
    off = 6;
    n = (ULONG)p[off] | ((ULONG)p[off + 1] << 8);
    off += 2;
    if (off + n * 4u + 2u > rlen) return -1;
    for (i = 0; i < n; ++i, off += 4u) {
        if (wdi_suite(p + off, 4u)) ccmp_pair = TRUE;
    }
    n = (ULONG)p[off] | ((ULONG)p[off + 1] << 8);
    off += 2;
    if (off + n * 4u > rlen) return -1;
    for (i = 0; i < n; ++i, off += 4u) {
        if (wdi_suite(p + off, 2u)) psk = TRUE;
    }
    if (!ccmp_pair || !psk) return -1;
    if (off + 2u <= rlen) {
        UINT16 rc = (UINT16)((UINT16)p[off] | ((UINT16)p[off + 1] << 8));
        if ((rc & 0x0040u) != 0u) return -1; /* MFP required unsupported */
    }
    return 1;
}

static BOOLEAN wdi_bssid_listed(const WDI_ADDRESS_LIST_CONTAINER *list,
                                const UCHAR *bssid, BOOLEAN broadcast_any)
{
    static const UCHAR bcast[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    UINT32 i;

    if (list == NULL || list->pElements == NULL) return FALSE;
    for (i = 0; i < list->ElementCount; ++i) {
        if (wdi_mem_eq(list->pElements[i].Address, bssid, 6)) return TRUE;
        if (broadcast_any &&
            wdi_mem_eq(list->pElements[i].Address, bcast, 6)) {
            return TRUE;
        }
    }
    return FALSE;
}

static UINT8 wdi_link_quality_u8(INT32 rssi)
{
    INT32 q = 2 * (rssi + 100);
    if (q < 0) q = 0;
    if (q > 100) q = 100;
    return (UINT8)q;
}

static VOID wdi_peer_ensure_group(PMTK_WDI_ADAPTER a)
{
    WDI_MAC_ADDRESS bcast;

    if (a == NULL || a->GroupPeer) return;
    if (a->DataPathHandle == NULL || a->DataApi.PeerCreateIndication == NULL) {
        return;
    }
    if (a->TalPortId == 0u) {
        if (a->ConnPortId != 0u) a->TalPortId = a->ConnPortId;
        else if (a->PortId != 0u) a->TalPortId = a->PortId;
    }
    RtlFillMemory(bcast.Address, 6, 0xFF);
    a->GroupPeer = TRUE;
    a->DataApi.PeerCreateIndication(a->DataPathHandle,
                                    (WDI_PORT_ID)a->TalPortId,
                                    a->GroupPeerId, bcast);
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        mtk_wifi_core_logf("mtkwifi: WDI TAL group peer create port=%u peer=%u",
                           (uint32_t)a->TalPortId, (uint32_t)a->GroupPeerId);
    }
}

static VOID wdi_peer_up(PMTK_WDI_ADAPTER a, const UCHAR *bssid)
{
    WDI_MAC_ADDRESS mac;

    if (a == NULL || bssid == NULL) return;
    wdi_peer_ensure_group(a);
    if (a->ApPeer || !a->GroupPeer || a->DataPathHandle == NULL ||
        a->DataApi.PeerCreateIndication == NULL) {
        return;
    }
    RtlCopyMemory(mac.Address, bssid, 6);
    a->DataApi.PeerCreateIndication(a->DataPathHandle,
                                    (WDI_PORT_ID)a->TalPortId,
                                    a->ApPeerId, mac);
    a->ApPeer = TRUE;
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        mtk_wifi_core_logf("mtkwifi: WDI TAL AP peer create port=%u peer=%u bssid=%02x:%02x:%02x:%02x:%02x:%02x",
                           (uint32_t)a->TalPortId, (uint32_t)a->ApPeerId,
                           (uint32_t)bssid[0], (uint32_t)bssid[1],
                           (uint32_t)bssid[2], (uint32_t)bssid[3],
                           (uint32_t)bssid[4], (uint32_t)bssid[5]);
    }
}

static VOID wdi_peer_down(PMTK_WDI_ADAPTER a)
{
    NDIS_STATUS st = NDIS_STATUS_SUCCESS;

    if (a == NULL || !a->ApPeer) return;
    a->ApPeer = FALSE;
    if (a->DataPathHandle != NULL && a->DataApi.PeerDeleteIndication != NULL) {
        a->DataApi.PeerDeleteIndication(a->DataPathHandle,
                                        (WDI_PORT_ID)a->TalPortId,
                                        a->ApPeerId, &st);
        if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
            mtk_wifi_core_logf("mtkwifi: WDI TAL AP peer delete port=%u peer=%u status=%08x",
                               (uint32_t)a->TalPortId, (uint32_t)a->ApPeerId,
                               (uint32_t)st);
        }
    }
}

static VOID wdi_indicate_association_result(PMTK_WDI_ADAPTER a,
                                            const WDI_MESSAGE_HEADER *req_h,
                                            BOOLEAN success,
                                            MTK_WIFI_W5B_CONNECT_RESULT *res,
                                            const UCHAR *bssid,
                                            UINT32 auth_upper)
{
    WDI_INDICATION_ASSOCIATION_RESULT_LIST list;
    WDI_ASSOCIATION_RESULT_CONTAINER r;
    WDI_PHY_TYPE phy = WDI_PHY_TYPE_HT;
    WDI_MESSAGE_HEADER ih;
    UINT8 *tlv = NULL;
    ULONG tlv_len = 0;
    NDIS_STATUS ns;
    UINT32 code = (res != NULL) ? res->status_code : 0u;
    BOOLEAN rsn = (auth_upper != 0u);

    RtlZeroMemory(&list, sizeof(list));
    RtlZeroMemory(&r, sizeof(r));
    RtlZeroMemory(&ih, sizeof(ih));
    RtlCopyMemory(r.BSSID.Address, bssid, 6);
    r.AssociationResultParameters.AssociationStatus =
        success ? WDI_ASSOC_STATUS_SUCCESS :
        (code != 0u ? WDI_ASSOC_STATUS_ASSOC_FAILED_BY_PEER :
                      WDI_ASSOC_STATUS_FAILURE);
    r.AssociationResultParameters.StatusCode = code;
    r.AssociationResultParameters.ReAssociation = FALSE;
    r.AssociationResultParameters.AuthAlgorithm =
        rsn ? WDI_AUTH_ALGO_RSNA_PSK : WDI_AUTH_ALGO_80211_OPEN;
    r.AssociationResultParameters.UnicastCipherAlgorithm =
        rsn ? WDI_CIPHER_ALGO_CCMP : WDI_CIPHER_ALGO_NONE;
    r.AssociationResultParameters.MulticastDataCipherAlgorithm =
        rsn ? WDI_CIPHER_ALGO_CCMP : WDI_CIPHER_ALGO_NONE;
    r.AssociationResultParameters.MulticastMgmtCipherAlgorithm =
        WDI_CIPHER_ALGO_NONE;
    r.AssociationResultParameters.PortAuthorized =
        (success && res != NULL && res->authorized != 0u) ? TRUE : FALSE;
    r.AssociationResultParameters.WMMQoSEnabled = FALSE;
    r.AssociationResultParameters.DSInfo = WDI_DS_UNKNOWN;
    r.AssociationResultParameters.BandID =
        (res != NULL && res->band == 2u) ? WDI_BAND_ID_5000 :
                                           WDI_BAND_ID_2400;
    r.AssociationResultParameters.IHVAssociationStatus =
        success ? 0u : code;
    if (success && res != NULL) {
        if (res->assoc_req_len != 0u) {
            r.Optional.AssociationRequestFrame_IsPresent = 1;
            wdi_assign_blob(&r.AssociationRequestFrame, res->assoc_req,
                            res->assoc_req_len);
        }
        if (res->assoc_rsp_len != 0u) {
            r.Optional.AssociationResponseFrame_IsPresent = 1;
            wdi_assign_blob(&r.AssociationResponseFrame, res->assoc_rsp,
                            res->assoc_rsp_len);
        }
        if (res->beacon_body_len != 0u) {
            r.Optional.BeaconProbeResponse_IsPresent = 1;
            wdi_assign_blob(&r.BeaconProbeResponse, res->beacon_body,
                            res->beacon_body_len);
        }
    }
    r.ActivePhyTypeList.ElementCount = 1;
    r.ActivePhyTypeList.pElements = &phy;
    r.ActivePhyTypeList.MemoryInternallyAllocated = FALSE;
    list.AssociationResults.ElementCount = 1;
    list.AssociationResults.pElements = &r;
    list.AssociationResults.MemoryInternallyAllocated = FALSE;

    ns = GenerateWdiIndicationAssociationResultFromIhv(&list, 0, &a->Tlv,
                                                       &tlv_len, &tlv);
    if (ns != NDIS_STATUS_SUCCESS) {
        mtk_wifi_core_logf("mtkwifi: WDI ASSOC_RESULT TLV failed status=%08x ok=%u code=%u",
                           (uint32_t)ns, success ? 1u : 0u, code);
        if (tlv != NULL) FreeGenerated(tlv);
        return;
    }
    ih.PortId = (req_h != NULL) ? req_h->PortId : a->ConnPortId;
    ih.Status = NDIS_STATUS_SUCCESS;
    ih.TransactionId = WDI_TRANSACTION_ID_UNSOLICIT;
    ih.IhvSpecificId = (req_h != NULL) ? req_h->IhvSpecificId : a->ConnIhv;
    (void)wdi_indicate(a, WDI_INDICATION_ASSOCIATION_RESULT, &ih, tlv,
                       tlv_len);
    FreeGenerated(tlv);
    mtk_wifi_core_logf("mtkwifi: WDI ASSOC_RESULT sent ok=%u code=%u auth=%u bssid=%02x:%02x:%02x:%02x:%02x:%02x",
                       success ? 1u : 0u, code, auth_upper,
                       (uint32_t)bssid[0], (uint32_t)bssid[1],
                       (uint32_t)bssid[2], (uint32_t)bssid[3],
                       (uint32_t)bssid[4], (uint32_t)bssid[5]);
}

static VOID wdi_indicate_link_state(PMTK_WDI_ADAPTER a, UINT32 ihv,
                                    const UCHAR *bssid, INT32 rssi)
{
    WDI_INDICATION_LINK_STATE_CHANGE_PARAMETERS p;
    WDI_MESSAGE_HEADER ih;
    UINT8 *tlv = NULL;
    ULONG tlv_len = 0;
    NDIS_STATUS ns;

    RtlZeroMemory(&p, sizeof(p));
    RtlZeroMemory(&ih, sizeof(ih));
    RtlCopyMemory(p.LinkStateChangeParameters.PeerMACAddress.Address, bssid, 6);
    p.LinkStateChangeParameters.TxLinkSpeed = 54000;
    p.LinkStateChangeParameters.RxLinkSpeed = 54000;
    p.LinkStateChangeParameters.LinkQuality = wdi_link_quality_u8(rssi);
    ns = GenerateWdiIndicationLinkStateChangeFromIhv(&p, 0, &a->Tlv,
                                                      &tlv_len, &tlv);
    if (ns != NDIS_STATUS_SUCCESS) {
        mtk_wifi_core_logf("mtkwifi: WDI LINK_STATE TLV failed status=%08x",
                           (uint32_t)ns);
        if (tlv != NULL) FreeGenerated(tlv);
        return;
    }
    ih.PortId = a->ConnPortId;
    ih.Status = NDIS_STATUS_SUCCESS;
    ih.TransactionId = WDI_TRANSACTION_ID_UNSOLICIT;
    ih.IhvSpecificId = ihv;
    (void)wdi_indicate(a, WDI_INDICATION_LINK_STATE_CHANGE, &ih, tlv,
                       tlv_len);
    FreeGenerated(tlv);
    a->LinkUpdates++;
    mtk_wifi_core_logf("mtkwifi: WDI LINK_STATE sent bssid=%02x:%02x:%02x:%02x:%02x:%02x rssi=%d q=%u",
                       (uint32_t)bssid[0], (uint32_t)bssid[1],
                       (uint32_t)bssid[2], (uint32_t)bssid[3],
                       (uint32_t)bssid[4], (uint32_t)bssid[5],
                       rssi, (uint32_t)wdi_link_quality_u8(rssi));
}

static VOID wdi_indicate_disassociation(PMTK_WDI_ADAPTER a,
                                        WDI_ASSOC_STATUS reason,
                                        const UCHAR *bssid)
{
    WDI_INDICATION_DISASSOCIATION_PARAMETERS p;
    WDI_MESSAGE_HEADER ih;
    UINT8 *tlv = NULL;
    ULONG tlv_len = 0;
    NDIS_STATUS ns;

    RtlZeroMemory(&p, sizeof(p));
    RtlZeroMemory(&ih, sizeof(ih));
    RtlCopyMemory(p.DisconnectIndicationParameters.MacAddress.Address,
                  bssid, 6);
    p.DisconnectIndicationParameters.DisassociationWABIReason = reason;
    ns = GenerateWdiIndicationDisassociationFromIhv(&p, 0, &a->Tlv,
                                                     &tlv_len, &tlv);
    if (ns != NDIS_STATUS_SUCCESS) {
        mtk_wifi_core_logf("mtkwifi: WDI DISASSOCIATION TLV failed status=%08x",
                           (uint32_t)ns);
        if (tlv != NULL) FreeGenerated(tlv);
        return;
    }
    ih.PortId = a->ConnPortId;
    ih.Status = NDIS_STATUS_SUCCESS;
    ih.TransactionId = WDI_TRANSACTION_ID_UNSOLICIT;
    ih.IhvSpecificId = a->ConnIhv;
    (void)wdi_indicate(a, WDI_INDICATION_DISASSOCIATION, &ih, tlv, tlv_len);
    FreeGenerated(tlv);
    mtk_wifi_core_logf("mtkwifi: WDI DISASSOCIATION sent reason=%u bssid=%02x:%02x:%02x:%02x:%02x:%02x",
                       (uint32_t)reason,
                       (uint32_t)bssid[0], (uint32_t)bssid[1],
                       (uint32_t)bssid[2], (uint32_t)bssid[3],
                       (uint32_t)bssid[4], (uint32_t)bssid[5]);
}

static VOID wdi_disconnect_link(PMTK_WDI_ADAPTER a, WDI_ASSOC_STATUS reason,
                                BOOLEAN indicate, uint32_t deauth_reason)
{
    BOOLEAN was_associated;
    BOOLEAN was_linked;
    UCHAR bssid[6];

    if (a == NULL) return;
    was_associated = a->Associated ? TRUE : FALSE;
    was_linked = a->LinkIndicated ? TRUE : FALSE;
    RtlCopyMemory(bssid, a->ConnBssid, 6);
    wdi_rx_drop_pending(a);
    if (was_associated && mtk_wifi_core_w5b_link_phase() != 0) {
        (void)mtk_wifi_core_w5b_disconnect(deauth_reason != 0u ?
                                           deauth_reason : 3u);
    }
    a->Associated = FALSE;
    a->LinkIndicated = FALSE;
    a->PortAuthorized = FALSE;
    if (indicate && was_linked) {
        wdi_indicate_disassociation(a, reason, bssid);
    }
    wdi_peer_down(a);
    wdi_rx_drop_pending(a);
    wdi_tx_force_restart(a);
    if (was_associated || was_linked) {
        mtk_wifi_core_logf("mtkwifi: WDI link down associated=%u linked=%u reason=%u",
                           was_associated ? 1u : 0u,
                           was_linked ? 1u : 0u, (uint32_t)reason);
    }
}

/* ------------------------------------------------------------------------- */
/* WDI tasks                                                                  */
/* ------------------------------------------------------------------------- */
static VOID wdi_task_scan(PMTK_WDI_ADAPTER a, PNDIS_OID_REQUEST req,
                          PWDI_MESSAGE_HEADER h, ULONG in_len)
{
    WDI_SCAN_PARAMETERS parsed;
    NDIS_STATUS ps;
    WDI_MESSAGE_HEADER req_h;
    WDI_MESSAGE_HEADER done_h;
    NDIS_STATUS scan_status;
    int ok;
    int aborted;
    UINT32 bss_count;

    req_h = *h;
    RtlZeroMemory(&parsed, sizeof(parsed));
    ps = ParseWdiTaskScanToIhv(in_len - (ULONG)sizeof(*h),
                               (const UINT8 *)(h + 1), &a->Tlv, &parsed);
    if (ps != NDIS_STATUS_SUCCESS) {
        /* Scan parameters are optional for this wildcard 2.4G/5G scan. */
        mtk_wifi_core_logf("mtkwifi: WDI TASK_SCAN parse ignored status=%08x",
                           (uint32_t)ps);
    }
    CleanupParsedWdiTaskScanToIhv(&parsed);
    if (!a->HwReady || a->BootFailed) {
        mtk_wifi_core_logf("mtkwifi: WDI TASK_SCAN rejected: hw not ready");
        wdi_complete_oid(a, req, NDIS_STATUS_ADAPTER_NOT_READY, 0);
        return;
    }
    if (a->Associated || a->LinkIndicated) {
        mtk_wifi_core_logf("mtkwifi: WDI TASK_SCAN rejected: link active");
        wdi_complete_oid(a, req, NDIS_STATUS_MEDIA_BUSY, 0);
        return;
    }
    if (!a->RadioOn) {
        wdi_complete_oid(a, req, NDIS_STATUS_NOT_SUPPORTED, 0);
        return;
    }
    if (a->ScanActive) {
        wdi_complete_oid(a, req, NDIS_STATUS_MEDIA_BUSY, 0);
        return;
    }

    a->ScanTasks++;
    a->ScanActive = TRUE;
    a->ScanPortId = req_h.PortId;
    a->ScanTid = req_h.TransactionId;
    a->ScanIhv = req_h.IhvSpecificId;
    mtk_wifi_core_w5b_clear_scan_abort();
    mtk_wifi_core_logf("mtkwifi: WDI TASK_SCAN start port=%u tid=%u ihv=%u",
                       (uint32_t)req_h.PortId, (uint32_t)req_h.TransactionId,
                       (uint32_t)req_h.IhvSpecificId);
    /* M3: task accepted; M4 follows after the hardware scan completes. */
    wdi_complete_oid(a, req, NDIS_STATUS_SUCCESS, sizeof(WDI_MESSAGE_HEADER));

    ok = mtk_wifi_core_w5b_scan();
    aborted = mtk_wifi_core_w5b_scan_aborted();
    bss_count = mtk_wifi_core_w5b_bss_count();
    scan_status = ok ? NDIS_STATUS_SUCCESS :
                  (aborted ? NDIS_STATUS_REQUEST_ABORTED : NDIS_STATUS_FAILURE);
    mtk_wifi_core_logf("mtkwifi: WDI TASK_SCAN finish ok=%d aborted=%d bss=%u status=%08x",
                       ok, aborted, bss_count, (uint32_t)scan_status);
    wdi_indicate_bss_list(a);
    done_h = req_h;
    done_h.Status = scan_status;
    (void)wdi_indicate(a, WDI_INDICATION_SCAN_COMPLETE, &done_h, NULL, 0);
    a->ScanActive = FALSE;
}

static VOID wdi_task_create_port(PMTK_WDI_ADAPTER a, PNDIS_OID_REQUEST req,
                                 PWDI_MESSAGE_HEADER h, ULONG in_len)
{
    WDI_TASK_CREATE_PORT_PARAMETERS parsed;
    NDIS_STATUS ps;
    UINT16 op_mask = 0;
    UINT32 port_number = 0;
    WDI_INDICATION_CREATE_PORT_COMPLETE_PARAMETERS cp;
    WDI_MESSAGE_HEADER done_h;
    NDIS_STATUS ns;
    UINT8 *tlv = NULL;
    ULONG tlv_len = 0;
    WDI_MESSAGE_HEADER req_h;

    req_h = *h;
    RtlZeroMemory(&parsed, sizeof(parsed));
    ps = ParseWdiTaskCreatePortToIhv(in_len - (ULONG)sizeof(*h),
                                     (const UINT8 *)(h + 1),
                                     &a->Tlv, &parsed);
    if (ps == NDIS_STATUS_SUCCESS) {
        op_mask = parsed.CreatePortParameters.OpModeMask;
        port_number = parsed.CreatePortParameters.NdisPortNumber;
    }
    CleanupParsedWdiTaskCreatePortToIhv(&parsed);
    if (ps != NDIS_STATUS_SUCCESS) {
        mtk_wifi_core_logf("mtkwifi: WDI CREATE_PORT parse failed status=%08x",
                           (uint32_t)ps);
        wdi_complete_oid(a, req, NDIS_STATUS_INVALID_DATA, 0);
        return;
    }
    mtk_wifi_core_logf("mtkwifi: WDI CREATE_PORT mask=%04x port=%u hw_ready=%u",
                       (uint32_t)op_mask, port_number,
                       a->HwReady ? 1u : 0u);
    if ((op_mask & WDI_OPERATION_MODE_STA) == 0u) {
        wdi_complete_oid(a, req, NDIS_STATUS_NOT_SUPPORTED, 0);
        return;
    }
    if (!a->HwReady || a->BootFailed) {
        wdi_complete_oid(a, req, NDIS_STATUS_ADAPTER_NOT_READY, 0);
        return;
    }
    if (a->PortCreated) {
        wdi_complete_oid(a, req, NDIS_STATUS_INVALID_DEVICE_REQUEST, 0);
        return;
    }
    a->PortCreated = TRUE;
    a->PortId = (UINT16)port_number;
    a->Associated = FALSE;
    a->LinkIndicated = FALSE;
    a->PortAuthorized = FALSE;
    a->ConnSsidLen = 0;
    RtlZeroMemory(a->ConnBssid, 6);
    wdi_complete_oid(a, req, NDIS_STATUS_SUCCESS, sizeof(WDI_MESSAGE_HEADER));

    RtlZeroMemory(&cp, sizeof(cp));
    RtlCopyMemory(cp.PortAttributes.MacAddress.Address,
                  a->CurrentAddress, 6);
    cp.PortAttributes.PortNumber = (UINT16)port_number;
    ns = GenerateWdiIndicationCreatePortCompleteFromIhv(&cp, 0, &a->Tlv,
                                                        &tlv_len, &tlv);
    if (ns != NDIS_STATUS_SUCCESS) {
        mtk_wifi_core_logf("mtkwifi: WDI CREATE_PORT TLV failed status=%08x",
                           (uint32_t)ns);
        if (tlv != NULL) FreeGenerated(tlv);
        done_h = req_h;
        done_h.Status = NDIS_STATUS_FAILURE;
        (void)wdi_indicate(a, WDI_INDICATION_CREATE_PORT_COMPLETE,
                           &done_h, NULL, 0);
        return;
    }
    done_h = req_h;
    done_h.Status = NDIS_STATUS_SUCCESS;
    (void)wdi_indicate(a, WDI_INDICATION_CREATE_PORT_COMPLETE,
                       &done_h, tlv, tlv_len);
    if (tlv != NULL) FreeGenerated(tlv);
}

static VOID wdi_task_delete_port(PMTK_WDI_ADAPTER a, PNDIS_OID_REQUEST req,
                                 PWDI_MESSAGE_HEADER h, ULONG in_len)
{
    WDI_TASK_DELETE_PORT_PARAMETERS parsed;
    NDIS_STATUS ps;
    WDI_MESSAGE_HEADER done_h;

    done_h = *h;
    RtlZeroMemory(&parsed, sizeof(parsed));
    ps = ParseWdiTaskDeletePortToIhv(in_len - (ULONG)sizeof(*h),
                                     (const UINT8 *)(h + 1),
                                     &a->Tlv, &parsed);
    if (ps != NDIS_STATUS_SUCCESS) {
        mtk_wifi_core_logf("mtkwifi: WDI DELETE_PORT parse ignored status=%08x",
                           (uint32_t)ps);
    }
    CleanupParsedWdiTaskDeletePortToIhv(&parsed);
    wdi_complete_oid(a, req, NDIS_STATUS_SUCCESS, sizeof(WDI_MESSAGE_HEADER));
    if (a->Associated || a->LinkIndicated) {
        wdi_disconnect_link(a, WDI_ASSOC_STATUS_DISASSOCIATED_BY_HOST, TRUE,
                            3u);
    } else {
        wdi_rx_drop_pending(a);
        wdi_peer_down(a);
    }
    a->PortCreated = FALSE;
    done_h.Status = NDIS_STATUS_SUCCESS;
    (void)wdi_indicate(a, WDI_INDICATION_DELETE_PORT_COMPLETE,
                       &done_h, NULL, 0);
    mtk_wifi_core_logf("mtkwifi: WDI DELETE_PORT done port=%u", (uint32_t)a->PortId);
}

static VOID wdi_task_set_radio(PMTK_WDI_ADAPTER a, PNDIS_OID_REQUEST req,
                               PWDI_MESSAGE_HEADER h, ULONG in_len)
{
    WDI_SET_RADIO_STATE_PARAMETERS parsed;
    NDIS_STATUS ps;
    BOOLEAN on;
    BOOLEAN changed;
    WDI_MESSAGE_HEADER done_h;
    WDI_MESSAGE_HEADER ind_h;
    WDI_INDICATION_RADIO_STATUS_PARAMETERS rp;
    NDIS_STATUS ns;
    UINT8 *tlv = NULL;
    ULONG tlv_len = 0;
    WDI_MESSAGE_HEADER req_h;

    req_h = *h;
    RtlZeroMemory(&parsed, sizeof(parsed));
    ps = ParseWdiTaskSetRadioStateToIhv(in_len - (ULONG)sizeof(*h),
                                        (const UINT8 *)(h + 1),
                                        &a->Tlv, &parsed);
    on = (ps == NDIS_STATUS_SUCCESS && parsed.SoftwareRadioState != 0u) ?
         TRUE : FALSE;
    CleanupParsedWdiTaskSetRadioStateToIhv(&parsed);
    if (ps != NDIS_STATUS_SUCCESS) {
        wdi_complete_oid(a, req, NDIS_STATUS_INVALID_DATA, 0);
        return;
    }
    wdi_complete_oid(a, req, NDIS_STATUS_SUCCESS, sizeof(WDI_MESSAGE_HEADER));
    changed = (on != a->RadioOn);
    a->RadioOn = on;
    if (!on) {
        mtk_wifi_core_w5b_abort_scan();
        if (a->Associated || a->LinkIndicated) {
            wdi_disconnect_link(a, WDI_ASSOC_STATUS_RADIO_OFF, TRUE, 3u);
        } else {
            wdi_rx_drop_pending(a);
        }
    }
    if (changed) {
        RtlZeroMemory(&rp, sizeof(rp));
        rp.RadioState.HardwareState = TRUE;
        rp.RadioState.SoftwareState = on ? TRUE : FALSE;
        ns = GenerateWdiIndicationRadioStatusFromIhv(&rp, 0, &a->Tlv,
                                                     &tlv_len, &tlv);
        if (ns == NDIS_STATUS_SUCCESS) {
            RtlZeroMemory(&ind_h, sizeof(ind_h));
            ind_h.PortId = req_h.PortId;
            ind_h.Status = NDIS_STATUS_SUCCESS;
            ind_h.TransactionId = WDI_TRANSACTION_ID_UNSOLICIT;
            ind_h.IhvSpecificId = req_h.IhvSpecificId;
            (void)wdi_indicate(a, WDI_INDICATION_RADIO_STATUS, &ind_h,
                               tlv, tlv_len);
            FreeGenerated(tlv);
        } else {
            mtk_wifi_core_logf("mtkwifi: WDI RADIO_STATUS TLV failed status=%08x",
                               (uint32_t)ns);
            if (tlv != NULL) FreeGenerated(tlv);
        }
    }
    done_h = req_h;
    done_h.Status = NDIS_STATUS_SUCCESS;
    (void)wdi_indicate(a, WDI_INDICATION_SET_RADIO_STATE_COMPLETE,
                       &done_h, NULL, 0);
}

static VOID wdi_task_dot11_reset(PMTK_WDI_ADAPTER a, PNDIS_OID_REQUEST req,
                                 PWDI_MESSAGE_HEADER h, ULONG in_len)
{
    WDI_TASK_DOT11_RESET_PARAMETERS parsed;
    NDIS_STATUS ps;
    WDI_MESSAGE_HEADER done_h;

    done_h = *h;
    RtlZeroMemory(&parsed, sizeof(parsed));
    ps = ParseWdiTaskDot11ResetToIhv(in_len - (ULONG)sizeof(*h),
                                     (const UINT8 *)(h + 1),
                                     &a->Tlv, &parsed);
    if (ps != NDIS_STATUS_SUCCESS) {
        mtk_wifi_core_logf("mtkwifi: WDI DOT11_RESET parse ignored status=%08x",
                           (uint32_t)ps);
    }
    CleanupParsedWdiTaskDot11ResetToIhv(&parsed);
    wdi_complete_oid(a, req, NDIS_STATUS_SUCCESS, sizeof(WDI_MESSAGE_HEADER));
    if (a->Associated || a->LinkIndicated) {
        wdi_disconnect_link(a,
                            WDI_ASSOC_STATUS_DISASSOCIATE_BY_DEVICE_RESET,
                            TRUE, 3u);
    } else {
        wdi_rx_drop_pending(a);
        wdi_peer_down(a);
    }
    done_h.Status = NDIS_STATUS_SUCCESS;
    (void)wdi_indicate(a, WDI_INDICATION_DOT11_RESET_COMPLETE,
                       &done_h, NULL, 0);
}

static VOID wdi_task_connect(PMTK_WDI_ADAPTER a, PNDIS_OID_REQUEST req,
                             PWDI_MESSAGE_HEADER h, ULONG in_len)
{
    WDI_TASK_CONNECT_PARAMETERS params;
    WDI_MESSAGE_HEADER req_h = *h;
    NDIS_STATUS ps;
    const WDI_CONNECT_PARAMETERS_CONTAINER *cp;
    BOOLEAN allow_open = FALSE;
    BOOLEAN allow_psk = FALSE;
    BOOLEAN has_none = FALSE;
    BOOLEAN has_ccmp = FALSE;
    BOOLEAN mcast_none = FALSE;
    BOOLEAN mcast_ccmp = FALSE;
    BOOLEAN open_ok, psk_ok, found = FALSE;
    UINT32 first_auth = 0;
    UINT8 ssid[32];
    UINT32 ssid_len = 0;
    UINT32 chosen_auth = 0;
    UCHAR chosen_bssid[6];
    MTK_WIFI_W5B_CONNECT_REQUEST creq;
    MTK_WIFI_W5B_CONNECT_RESULT *cres = NULL;
    UINT8 *body_copy = NULL;
    ULONG i;
    int ok;

    RtlZeroMemory(&params, sizeof(params));
    ps = ParseWdiTaskConnectToIhv(in_len - (ULONG)sizeof(*h),
                                  (const UINT8 *)(h + 1), &a->Tlv, &params);
    if (ps != NDIS_STATUS_SUCCESS) {
        mtk_wifi_core_logf("mtkwifi: WDI TASK_CONNECT parse failed status=%08x",
                           (uint32_t)ps);
        CleanupParsedWdiTaskConnectToIhv(&params);
        wdi_complete_oid(a, req, NDIS_STATUS_INVALID_DATA, 0);
        return;
    }
    cp = &params.ConnectParameters;
    if (cp->AuthenticationAlgorithms.pElements != NULL) {
        for (i = 0; i < cp->AuthenticationAlgorithms.ElementCount; ++i) {
            WDI_AUTH_ALGORITHM al =
                cp->AuthenticationAlgorithms.pElements[i];
            if (i == 0u) first_auth = (UINT32)al;
            if (al == WDI_AUTH_ALGO_80211_OPEN) allow_open = TRUE;
            if (al == WDI_AUTH_ALGO_RSNA_PSK) allow_psk = TRUE;
        }
    }
    if (cp->UnicastCipherAlgorithms.pElements != NULL) {
        for (i = 0; i < cp->UnicastCipherAlgorithms.ElementCount; ++i) {
            WDI_CIPHER_ALGORITHM c =
                cp->UnicastCipherAlgorithms.pElements[i];
            if (c == WDI_CIPHER_ALGO_NONE) has_none = TRUE;
            if (c == WDI_CIPHER_ALGO_CCMP) has_ccmp = TRUE;
        }
    }
    if (cp->MulticastCipherAlgorithms.pElements != NULL) {
        for (i = 0; i < cp->MulticastCipherAlgorithms.ElementCount; ++i) {
            WDI_CIPHER_ALGORITHM c =
                cp->MulticastCipherAlgorithms.pElements[i];
            if (c == WDI_CIPHER_ALGO_NONE) mcast_none = TRUE;
            if (c == WDI_CIPHER_ALGO_CCMP) mcast_ccmp = TRUE;
        }
    }
    open_ok = allow_open && has_none &&
              (mcast_none || cp->MulticastCipherAlgorithms.ElementCount == 0u);
    psk_ok = allow_psk && has_ccmp &&
             (mcast_ccmp || cp->MulticastCipherAlgorithms.ElementCount == 0u);
    if (cp->SSIDList.ElementCount != 0u && cp->SSIDList.pElements != NULL) {
        WDI_SSID *s0 = &cp->SSIDList.pElements[0];
        if (s0->ElementCount != 0u && s0->ElementCount <= 32u &&
            s0->pElements != NULL) {
            ssid_len = s0->ElementCount;
            RtlCopyMemory(ssid, s0->pElements, ssid_len);
        }
    }
    mtk_wifi_core_logf("mtkwifi: WDI TASK_CONNECT port=%u tid=%u ihv=%u auth=%u/%u ucast=%u mcast=%u ssid_len=%u open_ok=%u psk_ok=%u bss_list=%u",
                       (uint32_t)req_h.PortId, (uint32_t)req_h.TransactionId,
                       (uint32_t)req_h.IhvSpecificId,
                       (uint32_t)cp->AuthenticationAlgorithms.ElementCount,
                       first_auth,
                       (uint32_t)cp->UnicastCipherAlgorithms.ElementCount,
                       (uint32_t)cp->MulticastCipherAlgorithms.ElementCount,
                       ssid_len, open_ok ? 1u : 0u, psk_ok ? 1u : 0u,
                       (uint32_t)params.PreferredBSSEntryList.ElementCount);
    if (!a->HwReady || a->BootFailed) {
        CleanupParsedWdiTaskConnectToIhv(&params);
        wdi_complete_oid(a, req, NDIS_STATUS_ADAPTER_NOT_READY, 0);
        return;
    }
    if (!a->RadioOn) {
        CleanupParsedWdiTaskConnectToIhv(&params);
        wdi_complete_oid(a, req, NDIS_STATUS_ADAPTER_NOT_READY, 0);
        return;
    }
    if (a->ScanActive) {
        CleanupParsedWdiTaskConnectToIhv(&params);
        wdi_complete_oid(a, req, NDIS_STATUS_MEDIA_BUSY, 0);
        return;
    }
    if (!open_ok && !psk_ok) {
        mtk_wifi_core_logf("mtkwifi: WDI TASK_CONNECT rejected: unsupported security");
        CleanupParsedWdiTaskConnectToIhv(&params);
        wdi_complete_oid(a, req, NDIS_STATUS_NOT_SUPPORTED, 0);
        return;
    }
    body_copy = (UINT8 *)ExAllocatePoolWithTag(NonPagedPoolNx,
                                               MTK_WIFI_W5B_BODY_MAX,
                                               MTK_WDI_TAG);
    cres = (MTK_WIFI_W5B_CONNECT_RESULT *)ExAllocatePoolWithTag(
        NonPagedPoolNx, sizeof(*cres), MTK_WDI_TAG);
    if (body_copy == NULL || cres == NULL) {
        if (body_copy != NULL) ExFreePoolWithTag(body_copy, MTK_WDI_TAG);
        if (cres != NULL) ExFreePoolWithTag(cres, MTK_WDI_TAG);
        CleanupParsedWdiTaskConnectToIhv(&params);
        wdi_complete_oid(a, req, NDIS_STATUS_RESOURCES, 0);
        return;
    }
    RtlZeroMemory(&creq, sizeof(creq));
    RtlZeroMemory(chosen_bssid, sizeof(chosen_bssid));
    if (params.PreferredBSSEntryList.pElements != NULL) {
        for (i = 0; !found && i < params.PreferredBSSEntryList.ElementCount;
             ++i) {
            const WDI_CONNECT_BSS_ENTRY_CONTAINER *b =
                &params.PreferredBSSEntryList.pElements[i];
            const UINT8 *body = NULL;
            UINT32 body_len = 0;
            UINT32 channel, band;
            int sec;

            if (b->Optional.ProbeResponseFrame_IsPresent &&
                b->ProbeResponseFrame.ElementCount != 0u &&
                b->ProbeResponseFrame.pElements != NULL) {
                body = b->ProbeResponseFrame.pElements;
                body_len = b->ProbeResponseFrame.ElementCount;
            } else if (b->Optional.BeaconFrame_IsPresent &&
                       b->BeaconFrame.ElementCount != 0u &&
                       b->BeaconFrame.pElements != NULL) {
                body = b->BeaconFrame.pElements;
                body_len = b->BeaconFrame.ElementCount;
            }
            if (body == NULL || body_len < 14u ||
                body_len > MTK_WIFI_W5B_BODY_MAX) {
                continue;
            }
            channel = b->ChannelInfo.ChannelNumber;
            if (b->ChannelInfo.BandId == WDI_BAND_ID_2400) {
                band = 1u;
            } else if (b->ChannelInfo.BandId == WDI_BAND_ID_5000) {
                band = 2u;
            } else {
                continue;
            }
            if (channel == 0u || channel > 196u) continue;
            if (cp->Optional.AllowedBSSIDs_IsPresent &&
                cp->AllowedBSSIDs.ElementCount != 0u &&
                !wdi_bssid_listed(&cp->AllowedBSSIDs, b->BSSID.Address,
                                  TRUE)) {
                continue;
            }
            if (cp->Optional.DisallowedBSSIDs_IsPresent &&
                wdi_bssid_listed(&cp->DisallowedBSSIDs, b->BSSID.Address,
                                 FALSE)) {
                continue;
            }
            sec = wdi_bss_security(body, body_len);
            if (sec == 0 && open_ok) {
                chosen_auth = 0u;
                creq.unicast_cipher = 0u;
                creq.multicast_cipher = 0u;
            } else if (sec == 1 && psk_ok) {
                chosen_auth = 8u;
                creq.unicast_cipher = 1u;
                creq.multicast_cipher = 1u;
            } else {
                continue;
            }
            if (ssid_len == 0u) {
                const UINT8 *sie = wdi_find_ie(body + 12, body_len - 12u, 0);
                if (sie != NULL && sie[1] > 0u && sie[1] <= 32u) {
                    ssid_len = sie[1];
                    RtlCopyMemory(ssid, sie + 2, ssid_len);
                }
            }
            if (ssid_len == 0u || ssid_len > 32u) continue;
            RtlCopyMemory(creq.ssid, ssid, ssid_len);
            creq.ssid_len = ssid_len;
            RtlCopyMemory(creq.bssid, b->BSSID.Address, 6);
            creq.channel = channel;
            creq.band = band;
            creq.rssi = b->SignalInfo.RSSI;
            creq.auth_upper = chosen_auth;
            creq.body = body_copy;
            creq.body_len = body_len;
            RtlCopyMemory(body_copy, body, body_len);
            RtlCopyMemory(chosen_bssid, b->BSSID.Address, 6);
            found = TRUE;
        }
    }
    CleanupParsedWdiTaskConnectToIhv(&params);
    if (!found) {
        ExFreePoolWithTag(body_copy, MTK_WDI_TAG);
        ExFreePoolWithTag(cres, MTK_WDI_TAG);
        mtk_wifi_core_logf("mtkwifi: WDI TASK_CONNECT rejected: no supported BSS");
        wdi_complete_oid(a, req, NDIS_STATUS_NOT_SUPPORTED, 0);
        return;
    }

    /* M3: accepted.  The worker performs association and returns M4 below. */
    wdi_complete_oid(a, req, NDIS_STATUS_SUCCESS, sizeof(WDI_MESSAGE_HEADER));
    a->ConnectTasks++;
    if (a->Associated || a->LinkIndicated) {
        wdi_disconnect_link(a, WDI_ASSOC_STATUS_DISASSOCIATED_BY_HOST, TRUE,
                            3u);
    } else {
        wdi_rx_drop_pending(a);
        wdi_peer_down(a);
    }
    wdi_tx_force_restart(a);
    a->ConnIhv = req_h.IhvSpecificId;
    a->ConnPortId = req_h.PortId;
    a->ConnAuthUpper = creq.auth_upper;
    a->ConnAuthAlgo = chosen_auth ? WDI_AUTH_ALGO_RSNA_PSK :
                                    WDI_AUTH_ALGO_80211_OPEN;
    a->ConnUnicastCipher = chosen_auth ? WDI_CIPHER_ALGO_CCMP :
                                         WDI_CIPHER_ALGO_NONE;
    a->ConnMulticastCipher = a->ConnUnicastCipher;
    a->ConnSsidLen = ssid_len;
    RtlCopyMemory(a->ConnSsid, ssid, ssid_len);
    RtlCopyMemory(a->ConnBssid, chosen_bssid, 6);
    RtlZeroMemory(cres, sizeof(*cres));
    mtk_wifi_core_logf("mtkwifi: WDI connect start ssid_len=%u auth=%u ucast=%u mcast=%u ch=%u band=%u rssi=%d bssid=%02x:%02x:%02x:%02x:%02x:%02x body=%u",
                       ssid_len, chosen_auth, creq.unicast_cipher,
                       creq.multicast_cipher, creq.channel, creq.band,
                       creq.rssi,
                       (uint32_t)chosen_bssid[0], (uint32_t)chosen_bssid[1],
                       (uint32_t)chosen_bssid[2], (uint32_t)chosen_bssid[3],
                       (uint32_t)chosen_bssid[4], (uint32_t)chosen_bssid[5],
                       creq.body_len);
    ok = mtk_wifi_core_w5b_connect(&creq, cres);
    if (ok && cres->success != 0u) {
        RtlCopyMemory(a->ConnBssid, chosen_bssid, 6);
        a->ConnChannel = cres->channel;
        a->ConnBand = cres->band;
        a->ConnRssi = cres->rssi;
        a->PortAuthorized = cres->authorized != 0u ? TRUE : FALSE;
        a->Associated = TRUE;
        a->LinkIndicated = FALSE;
        wdi_peer_up(a, chosen_bssid);
        wdi_indicate_association_result(a, &req_h, TRUE, cres, chosen_bssid,
                                        creq.auth_upper);
        wdi_indicate_link_state(a, req_h.IhvSpecificId, chosen_bssid,
                                cres->rssi);
        a->LinkIndicated = TRUE;
        wdi_indicate_task(a, WDI_INDICATION_CONNECT_COMPLETE,
                          req_h.PortId, req_h.TransactionId,
                          req_h.IhvSpecificId, NDIS_STATUS_SUCCESS);
        mtk_wifi_core_logf("mtkwifi: WDI CONNECT_COMPLETE ok phase=%u auth=%u ch=%u band=%u rssi=%d bssid=%02x:%02x:%02x:%02x:%02x:%02x assoc_req=%u assoc_rsp=%u code=%u",
                           cres->phase, cres->authorized, cres->channel,
                           cres->band, cres->rssi,
                           (uint32_t)chosen_bssid[0],
                           (uint32_t)chosen_bssid[1],
                           (uint32_t)chosen_bssid[2],
                           (uint32_t)chosen_bssid[3],
                           (uint32_t)chosen_bssid[4],
                           (uint32_t)chosen_bssid[5],
                           cres->assoc_req_len, cres->assoc_rsp_len,
                           cres->status_code);
    } else {
        a->ConnectFailures++;
        a->Associated = FALSE;
        a->LinkIndicated = FALSE;
        a->PortAuthorized = FALSE;
        wdi_rx_drop_pending(a);
        wdi_peer_down(a);
        mtk_wifi_core_logf("mtkwifi: WDI connect core failed ok=%d success=%u phase=%u code=%u",
                           ok, cres->success, cres->phase,
                           cres->status_code);
        wdi_indicate_association_result(a, &req_h, FALSE, cres, chosen_bssid,
                                        creq.auth_upper);
        wdi_indicate_task(a, WDI_INDICATION_CONNECT_COMPLETE,
                          req_h.PortId, req_h.TransactionId,
                          req_h.IhvSpecificId, NDIS_STATUS_FAILURE);
    }
    ExFreePoolWithTag(body_copy, MTK_WDI_TAG);
    ExFreePoolWithTag(cres, MTK_WDI_TAG);
}

static VOID wdi_task_disconnect(PMTK_WDI_ADAPTER a, PNDIS_OID_REQUEST req,
                                PWDI_MESSAGE_HEADER h, ULONG in_len)
{
    WDI_TASK_DISCONNECT_PARAMETERS params;
    WDI_MESSAGE_HEADER req_h = *h;
    NDIS_STATUS ps;
    uint32_t reason = 3u;

    RtlZeroMemory(&params, sizeof(params));
    if (in_len > (ULONG)sizeof(*h)) {
        ps = ParseWdiTaskDisconnectToIhv(in_len - (ULONG)sizeof(*h),
                                         (const UINT8 *)(h + 1),
                                         &a->Tlv, &params);
        if (ps == NDIS_STATUS_SUCCESS) {
            reason = params.DisconnectParameters.Disassociation80211Reason;
        } else {
            mtk_wifi_core_logf("mtkwifi: WDI DISCONNECT parse ignored status=%08x",
                               (uint32_t)ps);
        }
        CleanupParsedWdiTaskDisconnectToIhv(&params);
    }
    if (reason == 0u) reason = 3u;
    mtk_wifi_core_logf("mtkwifi: WDI TASK_DISCONNECT port=%u tid=%u reason=%u associated=%u linked=%u",
                       (uint32_t)req_h.PortId, (uint32_t)req_h.TransactionId,
                       reason, a->Associated ? 1u : 0u,
                       a->LinkIndicated ? 1u : 0u);
    wdi_complete_oid(a, req, NDIS_STATUS_SUCCESS, sizeof(WDI_MESSAGE_HEADER));
    if (a->Associated || a->LinkIndicated) {
        wdi_disconnect_link(a, WDI_ASSOC_STATUS_DISASSOCIATED_BY_HOST, TRUE,
                            reason);
    } else {
        wdi_rx_drop_pending(a);
        wdi_peer_down(a);
        wdi_tx_force_restart(a);
    }
    wdi_indicate_task(a, WDI_INDICATION_DISCONNECT_COMPLETE,
                      req_h.PortId, req_h.TransactionId,
                      req_h.IhvSpecificId, NDIS_STATUS_SUCCESS);
}

static VOID wdi_set_add_cipher_keys(PMTK_WDI_ADAPTER a,
                                    PNDIS_OID_REQUEST req,
                                    PWDI_MESSAGE_HEADER h, ULONG in_len)
{
    WDI_SET_ADD_CIPHER_KEYS_PARAMETERS params;
    NDIS_STATUS ps;
    NDIS_STATUS status = NDIS_STATUS_SUCCESS;
    UINT32 i;

    RtlZeroMemory(&params, sizeof(params));
    ps = ParseWdiSetAddCipherKeysToIhv(in_len - (ULONG)sizeof(*h),
                                       (const UINT8 *)(h + 1),
                                       &a->Tlv, &params);
    if (ps != NDIS_STATUS_SUCCESS) {
        mtk_wifi_core_logf("mtkwifi: WDI ADD_CIPHER_KEYS parse failed status=%08x",
                           (uint32_t)ps);
        CleanupParsedWdiSetAddCipherKeysToIhv(&params);
        wdi_complete_oid(a, req, NDIS_STATUS_INVALID_DATA, 0);
        return;
    }
    for (i = 0; i < params.SetCipherKey.ElementCount; ++i) {
        const WDI_SET_ADD_CIPHER_KEYS_CONTAINER *k;
        BOOLEAN pairwise, group;
        UINT32 id;
        UINT8 rsc[8];
        int rc;

        if (params.SetCipherKey.pElements == NULL) {
            status = NDIS_STATUS_INVALID_DATA;
            break;
        }
        k = &params.SetCipherKey.pElements[i];
        pairwise = (k->CipherKeyTypeInfo.KeyType ==
                    WDI_CIPHER_KEY_TYPE_PAIRWISE_KEY) ? TRUE : FALSE;
        group = (k->CipherKeyTypeInfo.KeyType ==
                 WDI_CIPHER_KEY_TYPE_GROUP_KEY) ? TRUE : FALSE;
        if (!pairwise && !group) {
            mtk_wifi_core_logf("mtkwifi: WDI ADD_CIPHER_KEYS unsupported type=%u",
                               (uint32_t)k->CipherKeyTypeInfo.KeyType);
            status = NDIS_STATUS_NOT_SUPPORTED;
            break;
        }
        if (k->CipherKeyTypeInfo.CipherAlgorithm != WDI_CIPHER_ALGO_CCMP ||
            !k->Optional.CCMPKey_IsPresent || k->CCMPKey.pElements == NULL ||
            k->CCMPKey.ElementCount != 16u) {
            mtk_wifi_core_logf("mtkwifi: WDI ADD_CIPHER_KEYS unsupported alg=%u present=%u len=%u",
                               (uint32_t)k->CipherKeyTypeInfo.CipherAlgorithm,
                               k->Optional.CCMPKey_IsPresent ? 1u : 0u,
                               (uint32_t)k->CCMPKey.ElementCount);
            status = NDIS_STATUS_NOT_SUPPORTED;
            break;
        }
        id = k->Optional.CipherKeyID_IsPresent ?
             (k->CipherKeyID.CipherKeyID & 3u) : 0u;
        RtlZeroMemory(rsc, sizeof(rsc));
        if (k->Optional.ReceiveSequenceCount_IsPresent) {
            RtlCopyMemory(rsc, k->ReceiveSequenceCount.ReceiveSequenceCount,
                          6);
        }
        if (pairwise) {
            wdi_drain_tx_before_key(a);
        }
        rc = mtk_wifi_core_w5b_install_key(pairwise ? 1 : 0, id,
                                           k->CCMPKey.pElements, rsc);
        if (rc != 0) {
            a->KeyErrors++;
            status = NDIS_STATUS_FAILURE;
            mtk_wifi_core_logf("mtkwifi: WDI ADD_CIPHER_KEYS core failed %s id=%u rc=%d phase=%d",
                               pairwise ? "pairwise" : "group", id, rc,
                               mtk_wifi_core_w5b_link_phase());
            break;
        }
        a->KeyAdds++;
        mtk_wifi_core_logf("mtkwifi: WDI ADD_CIPHER_KEYS staged %s id=%u rsc0=%02x phase=%d",
                           pairwise ? "pairwise" : "group", id,
                           (uint32_t)rsc[0],
                           mtk_wifi_core_w5b_link_phase());
    }
    if (status == NDIS_STATUS_SUCCESS &&
        mtk_wifi_core_w5b_link_phase() == 2) {
        a->PortAuthorized = TRUE;
        mtk_wifi_core_logf("mtkwifi: WDI port authorized after keys");
    }
    CleanupParsedWdiSetAddCipherKeysToIhv(&params);
    mtk_wifi_core_logf("mtkwifi: WDI ADD_CIPHER_KEYS done status=%08x adds=%u errs=%u phase=%d",
                       (uint32_t)status, a->KeyAdds, a->KeyErrors,
                       mtk_wifi_core_w5b_link_phase());
    wdi_complete_oid(a, req, status,
                     status == NDIS_STATUS_SUCCESS ?
                     sizeof(WDI_MESSAGE_HEADER) : 0);
}

static VOID wdi_set_delete_cipher_keys(PMTK_WDI_ADAPTER a,
                                       PNDIS_OID_REQUEST req,
                                       PWDI_MESSAGE_HEADER h, ULONG in_len)
{
    WDI_SET_DELETE_CIPHER_KEYS_PARAMETERS params;
    NDIS_STATUS ps;
    NDIS_STATUS status = NDIS_STATUS_SUCCESS;
    UINT32 i;

    RtlZeroMemory(&params, sizeof(params));
    ps = ParseWdiSetDeleteCipherKeysToIhv(in_len - (ULONG)sizeof(*h),
                                          (const UINT8 *)(h + 1),
                                          &a->Tlv, &params);
    if (ps != NDIS_STATUS_SUCCESS) {
        mtk_wifi_core_logf("mtkwifi: WDI DELETE_CIPHER_KEYS parse failed status=%08x",
                           (uint32_t)ps);
        CleanupParsedWdiSetDeleteCipherKeysToIhv(&params);
        wdi_complete_oid(a, req, NDIS_STATUS_INVALID_DATA, 0);
        return;
    }
    for (i = 0; i < params.CipherKeyInfo.ElementCount; ++i) {
        const WDI_SET_DELETE_CIPHER_KEYS_CONTAINER *k;
        BOOLEAN pairwise, group;
        UINT32 id;
        int rc;

        if (params.CipherKeyInfo.pElements == NULL) {
            status = NDIS_STATUS_INVALID_DATA;
            break;
        }
        k = &params.CipherKeyInfo.pElements[i];
        pairwise = (k->CipherKeyTypeInfo.KeyType ==
                    WDI_CIPHER_KEY_TYPE_PAIRWISE_KEY) ? TRUE : FALSE;
        group = (k->CipherKeyTypeInfo.KeyType ==
                 WDI_CIPHER_KEY_TYPE_GROUP_KEY) ? TRUE : FALSE;
        if (!pairwise && !group) {
            status = NDIS_STATUS_NOT_SUPPORTED;
            break;
        }
        id = k->Optional.CipherKeyID_IsPresent ?
             (k->CipherKeyID.CipherKeyID & 3u) : 0u;
        rc = mtk_wifi_core_w5b_delete_key(pairwise ? 1 : 0, id);
        if (rc != 0) {
            mtk_wifi_core_logf("mtkwifi: WDI DELETE_CIPHER_KEYS core rc=%d %s id=%u associated=%u",
                               rc, pairwise ? "pairwise" : "group", id,
                               a->Associated ? 1u : 0u);
            if (a->Associated &&
                mtk_wifi_core_w5b_link_phase() != 0) {
                a->KeyErrors++;
                status = NDIS_STATUS_FAILURE;
                break;
            }
        } else {
            a->KeyDeletes++;
        }
        mtk_wifi_core_logf("mtkwifi: WDI DELETE_CIPHER_KEYS %s id=%u rc=%d",
                           pairwise ? "pairwise" : "group", id, rc);
    }
    CleanupParsedWdiSetDeleteCipherKeysToIhv(&params);
    wdi_complete_oid(a, req, status,
                     status == NDIS_STATUS_SUCCESS ?
                     sizeof(WDI_MESSAGE_HEADER) : 0);
}

static VOID wdi_set_default_key_id(PMTK_WDI_ADAPTER a,
                                   PNDIS_OID_REQUEST req,
                                   PWDI_MESSAGE_HEADER h, ULONG in_len)
{
    WDI_SET_DEFAULT_KEY_ID_PARAMETERS params;
    NDIS_STATUS ps;
    NDIS_STATUS status = NDIS_STATUS_SUCCESS;
    UINT32 id;
    int rc;

    RtlZeroMemory(&params, sizeof(params));
    ps = ParseWdiSetDefaultKeyIdToIhv(in_len - (ULONG)sizeof(*h),
                                      (const UINT8 *)(h + 1),
                                      &a->Tlv, &params);
    if (ps != NDIS_STATUS_SUCCESS) {
        mtk_wifi_core_logf("mtkwifi: WDI DEFAULT_KEY_ID parse failed status=%08x",
                           (uint32_t)ps);
        CleanupParsedWdiSetDefaultKeyIdToIhv(&params);
        wdi_complete_oid(a, req, NDIS_STATUS_INVALID_DATA, 0);
        return;
    }
    id = params.DefaultKeyIdParameters.KeyID;
    if (id > 3u) {
        status = NDIS_STATUS_INVALID_DATA;
    } else {
        rc = mtk_wifi_core_w5b_set_default_key(id);
        if (rc != 0) {
            mtk_wifi_core_logf("mtkwifi: WDI DEFAULT_KEY_ID core rc=%d id=%u associated=%u",
                               rc, id, a->Associated ? 1u : 0u);
            if (a->Associated &&
                mtk_wifi_core_w5b_link_phase() != 0) {
                a->KeyErrors++;
                status = NDIS_STATUS_FAILURE;
            }
        }
    }
    CleanupParsedWdiSetDefaultKeyIdToIhv(&params);
    mtk_wifi_core_logf("mtkwifi: WDI DEFAULT_KEY_ID id=%u status=%08x",
                       id, (uint32_t)status);
    wdi_complete_oid(a, req, status,
                     status == NDIS_STATUS_SUCCESS ?
                     sizeof(WDI_MESSAGE_HEADER) : 0);
}

static VOID wdi_abort_task(PMTK_WDI_ADAPTER a, PNDIS_OID_REQUEST req,
                           PWDI_MESSAGE_HEADER h, ULONG in_len)
{
    WDI_TASK_ABORT_PARAMETERS parsed;
    NDIS_STATUS ps;
    UINT32 tid;
    NDIS_OID oid;

    RtlZeroMemory(&parsed, sizeof(parsed));
    ps = ParseWdiAbortTaskToIhv(in_len - (ULONG)sizeof(*h),
                                (const UINT8 *)(h + 1),
                                &a->Tlv, &parsed);
    if (ps == NDIS_STATUS_SUCCESS) {
        tid = parsed.CancelParameters.OriginalTransactionId;
        oid = parsed.CancelParameters.OriginalTaskOID;
    } else {
        tid = 0;
        oid = 0;
    }
    CleanupParsedWdiAbortTaskToIhv(&parsed);
    mtk_wifi_core_logf("mtkwifi: WDI ABORT_TASK parse=%08x oid=%08x tid=%u",
                       (uint32_t)ps, (uint32_t)oid, tid);
    wdi_complete_oid(a, req, NDIS_STATUS_SUCCESS, sizeof(WDI_MESSAGE_HEADER));
}

static VOID wdi_dispatch(PMTK_WDI_ADAPTER a, PNDIS_OID_REQUEST req)
{
    PWDI_MESSAGE_HEADER h;
    ULONG in_len;
    UINT16 id;

    if (req == NULL) return;
    if (a == NULL) {
        /* Should not happen; finish with a failure if possible. */
        return;
    }
    h = (PWDI_MESSAGE_HEADER)req->DATA.METHOD_INFORMATION.InformationBuffer;
    in_len = req->DATA.METHOD_INFORMATION.InputBufferLength;
    id = (UINT16)(req->DATA.METHOD_INFORMATION.Oid & 0xFFFFu);
    if (h == NULL || in_len < sizeof(*h)) {
        wdi_complete_oid(a, req, NDIS_STATUS_INVALID_DATA, 0);
        return;
    }

    switch (id) {
    case WDI_GET_ADAPTER_CAPABILITIES:
        wdi_get_capabilities(a, req, h);
        break;
    case WDI_TASK_SCAN:
        wdi_task_scan(a, req, h, in_len);
        break;
    case WDI_TASK_CREATE_PORT:
        wdi_task_create_port(a, req, h, in_len);
        break;
    case WDI_TASK_DELETE_PORT:
        wdi_task_delete_port(a, req, h, in_len);
        break;
    case WDI_TASK_SET_RADIO_STATE:
        wdi_task_set_radio(a, req, h, in_len);
        break;
    case WDI_TASK_DOT11_RESET:
        wdi_task_dot11_reset(a, req, h, in_len);
        break;
    case WDI_TASK_DISCONNECT:
        wdi_task_disconnect(a, req, h, in_len);
        break;
    case WDI_ABORT_TASK:
        wdi_abort_task(a, req, h, in_len);
        break;
    case WDI_TASK_OPEN:
    case WDI_TASK_CLOSE: {
        WDI_MESSAGE_HEADER req_h = *h;
        wdi_complete_oid(a, req, NDIS_STATUS_SUCCESS, sizeof(WDI_MESSAGE_HEADER));
        wdi_indicate_task(a,
            id == WDI_TASK_OPEN ? WDI_INDICATION_OPEN_COMPLETE :
                                  WDI_INDICATION_CLOSE_COMPLETE,
            req_h.PortId, req_h.TransactionId, req_h.IhvSpecificId,
            NDIS_STATUS_SUCCESS);
        break;
    }
    case WDI_TASK_CONNECT:
        wdi_task_connect(a, req, h, in_len);
        break;
    case WDI_SET_ADD_CIPHER_KEYS:
        wdi_set_add_cipher_keys(a, req, h, in_len);
        break;
    case WDI_SET_DELETE_CIPHER_KEYS:
        wdi_set_delete_cipher_keys(a, req, h, in_len);
        break;
    case WDI_SET_DEFAULT_KEY_ID:
        wdi_set_default_key_id(a, req, h, in_len);
        break;
    case WDI_SET_ADAPTER_CONFIGURATION:
    case WDI_SET_PRIVACY_EXEMPTION_LIST:
    case WDI_SET_CONNECTION_QUALITY:
    case WDI_SET_RECEIVE_PACKET_FILTER:
    case WDI_SET_MULTICAST_LIST:
    case WDI_SET_FLUSH_BSS_ENTRY:
    case WDI_SET_POWER_STATE:
    case WDI_SET_AUTO_POWER_SAVE:
    case WDI_SET_RECEIVE_COALESCING:
    case WDI_SET_CLEAR_RECEIVE_COALESCING:
    case WDI_SET_NETWORK_LIST_OFFLOAD:
    case WDI_SET_END_DWELL_TIME:
        wdi_complete_oid(a, req, NDIS_STATUS_SUCCESS, sizeof(WDI_MESSAGE_HEADER));
        break;
    default:
        a->Unsupported++;
        mtk_wifi_core_logf("mtkwifi: WDI unsupported message id=%u oid=%08x in=%u",
                           (uint32_t)id,
                           (uint32_t)req->DATA.METHOD_INFORMATION.Oid,
                           in_len);
        wdi_complete_oid(a, req, NDIS_STATUS_NOT_SUPPORTED, 0);
        break;
    }
}

/* ------------------------------------------------------------------------- */
/* WDI/TAL data path: 802.11 MSDU <-> 802.3 MSDU TX/RX                        */
/* ------------------------------------------------------------------------- */
static VOID wdi_tx_abort(TAL_TXRX_HANDLE ctx, WDI_PORT_ID port,
                         WDI_PEER_ID peer, NDIS_STATUS *status)
{
    UNREFERENCED_PARAMETER(ctx);
    UNREFERENCED_PARAMETER(port);
    UNREFERENCED_PARAMETER(peer);
    if (status != NULL) *status = NDIS_STATUS_SUCCESS;
}

static VOID wdi_tx_desc_init(TAL_TXRX_HANDLE ctx, PNET_BUFFER_LIST nbl,
                             NDIS_STATUS *status)
{
    PWDI_FRAME_METADATA m;
    UNREFERENCED_PARAMETER(ctx);
    m = (nbl != NULL) ? (PWDI_FRAME_METADATA)nbl->MiniportReserved[0] : NULL;
    if (m != NULL) {
        m->u.txMetaData.TxCost = 1;
    }
    if (status != NULL) *status = NDIS_STATUS_SUCCESS;
}

static VOID wdi_tx_desc_deinit(TAL_TXRX_HANDLE ctx, PNET_BUFFER_LIST nbl)
{
    UNREFERENCED_PARAMETER(ctx);
    UNREFERENCED_PARAMETER(nbl);
}

/* ---------------------------------------------------------------- RX pool */
static VOID wdi_rx_push_buffer(PMTK_WDI_ADAPTER a, MTK_WDI_RX_BUF *b)
{
    KIRQL irql;
    if (a == NULL || b == NULL) return;
    b->Next = NULL;
    KeAcquireSpinLock(&a->DataLock, &irql);
    b->Next = a->RxFree;
    a->RxFree = b;
    KeReleaseSpinLock(&a->DataLock, irql);
}

static VOID wdi_rx_recycle(PMTK_WDI_ADAPTER a, PNET_BUFFER_LIST nbl)
{
    PWDI_FRAME_METADATA m;
    MTK_WDI_RX_BUF *b;

    if (a == NULL || nbl == NULL) return;
    m = (PWDI_FRAME_METADATA)nbl->MiniportReserved[0];
    b = (MTK_WDI_RX_BUF *)nbl->MiniportReserved[1];
    nbl->MiniportReserved[0] = NULL;
    NET_BUFFER_LIST_NEXT_NBL(nbl) = NULL;
    if (m != NULL && a->DataApi.FreeWiFiFrameMetaData != NULL &&
        a->DataPathHandle != NULL) {
        a->DataApi.FreeWiFiFrameMetaData(a->DataPathHandle, m);
    }
    if (b != NULL) {
        wdi_rx_push_buffer(a, b);
    }
}

static VOID wdi_rx_drop_pending(PMTK_WDI_ADAPTER a)
{
    PNET_BUFFER_LIST list, next;
    KIRQL irql;

    if (a == NULL) return;
    KeAcquireSpinLock(&a->DataLock, &irql);
    list = a->RxPendHead;
    a->RxPendHead = NULL;
    a->RxPendTail = NULL;
    KeReleaseSpinLock(&a->DataLock, irql);
    for (; list != NULL; list = next) {
        next = NET_BUFFER_LIST_NEXT_NBL(list);
        wdi_rx_recycle(a, list);
        a->RxDropped++;
    }
}

static VOID wdi_rx_pool_free(PMTK_WDI_ADAPTER a)
{
    ULONG i;

    if (a == NULL) return;
    for (i = 0; i < MTK_WDI_RX_BUFS; ++i) {
        MTK_WDI_RX_BUF *b = &a->RxBufs[i];
        b->Next = NULL;
        if (b->Nbl != NULL) {
            NdisFreeNetBufferList(b->Nbl);
            b->Nbl = NULL;
        }
        if (b->Mdl != NULL) {
            NdisFreeMdl(b->Mdl);
            b->Mdl = NULL;
        }
        if (b->Buf != NULL) {
            ExFreePoolWithTag(b->Buf, MTK_WDI_TAG);
            b->Buf = NULL;
        }
    }
    if (a->NblPool != NULL) {
        NdisFreeNetBufferListPool(a->NblPool);
        a->NblPool = NULL;
    }
    a->RxFree = NULL;
    a->RxPendHead = NULL;
    a->RxPendTail = NULL;
}

static BOOLEAN wdi_rx_pool_alloc(PMTK_WDI_ADAPTER a)
{
    NET_BUFFER_LIST_POOL_PARAMETERS p;
    ULONG i;

    if (a == NULL) return FALSE;
    if (a->NblPool != NULL && a->RxFree != NULL) return TRUE;
    RtlZeroMemory(&p, sizeof(p));
    p.Header.Type = NDIS_OBJECT_TYPE_DEFAULT;
    p.Header.Revision = NET_BUFFER_LIST_POOL_PARAMETERS_REVISION_1;
    p.Header.Size = NDIS_SIZEOF_NET_BUFFER_LIST_POOL_PARAMETERS_REVISION_1;
    p.ProtocolId = NDIS_PROTOCOL_ID_DEFAULT;
    p.fAllocateNetBuffer = TRUE;
    p.PoolTag = MTK_WDI_TAG;
    a->NblPool = NdisAllocateNetBufferListPool(a->MiniportAdapterHandle,
                                                &p);
    if (a->NblPool == NULL) {
        if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
            mtk_wifi_core_logf("mtkwifi: WDI RX NBL pool alloc failed");
        }
        return FALSE;
    }
    a->RxFree = NULL;
    for (i = 0; i < MTK_WDI_RX_BUFS; ++i) {
        MTK_WDI_RX_BUF *b = &a->RxBufs[i];
        b->Nbl = NULL;
        b->Mdl = NULL;
        b->Buf = NULL;
        b->Next = NULL;
        b->Buf = (PUCHAR)ExAllocatePoolWithTag(NonPagedPoolNx,
                                               MTK_WDI_RX_BUF_SIZE,
                                               MTK_WDI_TAG);
        if (b->Buf == NULL) goto fail;
        b->Mdl = NdisAllocateMdl(a->MiniportAdapterHandle, b->Buf,
                                 MTK_WDI_RX_BUF_SIZE);
        if (b->Mdl == NULL) goto fail;
        b->Nbl = NdisAllocateNetBufferAndNetBufferList(a->NblPool, 0, 0,
                                                       b->Mdl, 0, 0);
        if (b->Nbl == NULL) goto fail;
        b->Next = a->RxFree;
        a->RxFree = b;
    }
    return TRUE;
fail:
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        mtk_wifi_core_logf("mtkwifi: WDI RX pool alloc failed at %u", i);
    }
    wdi_rx_pool_free(a);
    return FALSE;
}

static VOID wdi_rx_kick(PMTK_WDI_ADAPTER a)
{
    NDIS_STATUS st = NDIS_STATUS_SUCCESS;
    BOOLEAN go = FALSE;
    BOOLEAN confirm = FALSE;
    ULONG resumes = 0;
    KIRQL irql;

    if (a == NULL || a->DataPathHandle == NULL ||
        a->DataApi.RxInorderDataIndication == NULL) {
        return;
    }
    KeAcquireSpinLock(&a->DataLock, &irql);
    go = a->TalHaveApi && a->TalStarted && a->Associated &&
         a->RxPendHead != NULL && !a->RxStopped && !a->RxPaused &&
         !a->RxIndicating;
    resumes = a->RxResumes;
    if (go) a->RxIndicating = TRUE;
    KeReleaseSpinLock(&a->DataLock, irql);
    if (!go) return;
    a->DataApi.RxInorderDataIndication(a->DataPathHandle,
                                       WDI_RX_INDICATION_PASSIVE,
                                       a->ApPeer ? a->ApPeerId :
                                                   a->GroupPeerId,
                                       WDI_EXT_TID_UNKNOWN, NULL, &st);
    KeAcquireSpinLock(&a->DataLock, &irql);
    a->RxIndicating = FALSE;
    if (st == NDIS_STATUS_PAUSED) {
        a->RxPaused = (a->RxResumes == resumes) ? TRUE : FALSE;
    }
    if (a->RxStopPending) {
        a->RxStopPending = FALSE;
        a->RxStopped = TRUE;
        confirm = TRUE;
    }
    KeReleaseSpinLock(&a->DataLock, irql);
    if (confirm && a->DataApi.RxStopConfirm != NULL) {
        a->DataApi.RxStopConfirm(a->DataPathHandle);
    }
}

static VOID wdi_rx_deliver_eth(PMTK_WDI_ADAPTER a, const UCHAR *eth,
                               ULONG len)
{
    MTK_WDI_RX_BUF *b = NULL;
    PWDI_FRAME_METADATA m = NULL;
    PNET_BUFFER nb;
    ULONG n;
    KIRQL irql;

    if (a == NULL || eth == NULL || len < 14u || len > 1514u) {
        if (a != NULL) a->RxDropped++;
        return;
    }
    KeAcquireSpinLock(&a->DataLock, &irql);
    if (a->TalStarted && !a->RxStopped && !a->RxPaused &&
        a->RxFree != NULL) {
        b = a->RxFree;
        a->RxFree = b->Next;
        b->Next = NULL;
    }
    KeReleaseSpinLock(&a->DataLock, irql);
    if (b == NULL) {
        a->RxDropped++;
        return;
    }
    n = wdi_eth_to_80211(a->ConnBssid, eth, len, b->Buf,
                         MTK_WDI_RX_BUF_SIZE);
    if (n == 0u) {
        wdi_rx_push_buffer(a, b);
        a->RxDropped++;
        return;
    }
    if (a->DataApi.AllocateWiFiFrameMetaData == NULL ||
        a->DataPathHandle == NULL) {
        wdi_rx_push_buffer(a, b);
        a->RxDropped++;
        return;
    }
    m = a->DataApi.AllocateWiFiFrameMetaData(a->DataPathHandle);
    if (m == NULL) {
        wdi_rx_push_buffer(a, b);
        a->RxDropped++;
        return;
    }
    m->pNBL = b->Nbl;
    m->u.rxMetaData.PayloadType = WDI_FRAME_MSDU;
    b->Nbl->MiniportReserved[0] = m;
    b->Nbl->MiniportReserved[1] = b;
    nb = NET_BUFFER_LIST_FIRST_NB(b->Nbl);
    NET_BUFFER_FIRST_MDL(nb) = b->Mdl;
    NET_BUFFER_CURRENT_MDL(nb) = b->Mdl;
    NET_BUFFER_CURRENT_MDL_OFFSET(nb) = 0;
    NET_BUFFER_DATA_OFFSET(nb) = 0;
    NET_BUFFER_DATA_LENGTH(nb) = n;
    NET_BUFFER_LIST_NEXT_NBL(b->Nbl) = NULL;
    NET_BUFFER_LIST_STATUS(b->Nbl) = NDIS_STATUS_SUCCESS;
    KeAcquireSpinLock(&a->DataLock, &irql);
    if (a->RxPendTail != NULL) {
        NET_BUFFER_LIST_NEXT_NBL(a->RxPendTail) = b->Nbl;
    } else {
        a->RxPendHead = b->Nbl;
    }
    a->RxPendTail = b->Nbl;
    a->RxIndicated++;
    KeReleaseSpinLock(&a->DataLock, irql);
    if (a->RxIndicated <= 16u && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        mtk_wifi_core_logf("mtkwifi: WDI TAL RX #%u eth=%u wlan=%u et=%02x%02x",
                           a->RxIndicated, len, n,
                           eth[12], eth[13]);
    }
}

static VOID wdi_drain_rx(PMTK_WDI_ADAPTER a)
{
    UCHAR eth[MTK_WIFI_W5B_FRAME_MAX];
    KIRQL irql;
    BOOLEAN can;
    ULONG i;

    if (a == NULL) return;
    KeAcquireSpinLock(&a->DataLock, &irql);
    can = a->TalHaveApi && a->TalStarted && a->Associated &&
          !a->RxStopped && !a->RxPaused && !a->RxIndicating;
    KeReleaseSpinLock(&a->DataLock, irql);
    if (!can) return;
    for (i = 0; i < 32u; ++i) {
        uint32_t len = 0u;
        if (!mtk_wifi_core_w5b_rx_pop(eth, (uint32_t)sizeof(eth), &len)) {
            break;
        }
        wdi_rx_deliver_eth(a, eth, (ULONG)len);
    }
    wdi_rx_kick(a);
}

static VOID wdi_rx_stop(TAL_TXRX_HANDLE ctx, WDI_PORT_ID port,
                        NDIS_STATUS *status)
{
    PMTK_WDI_ADAPTER a = (PMTK_WDI_ADAPTER)ctx;
    KIRQL irql;

    UNREFERENCED_PARAMETER(port);
    if (a == NULL || status == NULL) {
        if (status != NULL) *status = NDIS_STATUS_INVALID_DATA;
        return;
    }
    KeAcquireSpinLock(&a->DataLock, &irql);
    if (a->RxIndicating) {
        a->RxStopPending = TRUE;
        *status = NDIS_STATUS_PENDING;
    } else {
        a->RxStopped = TRUE;
        *status = NDIS_STATUS_SUCCESS;
    }
    KeReleaseSpinLock(&a->DataLock, irql);
}

static VOID wdi_rx_flush(TAL_TXRX_HANDLE ctx, WDI_PORT_ID port)
{
    PMTK_WDI_ADAPTER a = (PMTK_WDI_ADAPTER)ctx;
    UNREFERENCED_PARAMETER(port);
    if (a == NULL) return;
    wdi_rx_drop_pending(a);
    if (a->DataApi.RxFlushConfirm != NULL && a->DataPathHandle != NULL) {
        a->DataApi.RxFlushConfirm(a->DataPathHandle);
    }
}

static VOID wdi_rx_restart(TAL_TXRX_HANDLE ctx, WDI_PORT_ID port)
{
    PMTK_WDI_ADAPTER a = (PMTK_WDI_ADAPTER)ctx;
    KIRQL irql;
    UNREFERENCED_PARAMETER(port);
    if (a == NULL) return;
    KeAcquireSpinLock(&a->DataLock, &irql);
    a->RxStopped = FALSE;
    a->RxStopPending = FALSE;
    KeReleaseSpinLock(&a->DataLock, irql);
    KeSetEvent(&a->WakeEvent, IO_NO_INCREMENT, FALSE);
}

static VOID wdi_rx_get_mpdus(TAL_TXRX_HANDLE ctx, WDI_PEER_ID peer,
                             WDI_EXTENDED_TID tid, PNET_BUFFER_LIST *ppNBL)
{
    PMTK_WDI_ADAPTER a = (PMTK_WDI_ADAPTER)ctx;
    KIRQL irql;

    UNREFERENCED_PARAMETER(peer);
    UNREFERENCED_PARAMETER(tid);
    if (ppNBL == NULL) return;
    *ppNBL = NULL;
    if (a == NULL) return;
    KeAcquireSpinLock(&a->DataLock, &irql);
    *ppNBL = a->RxPendHead;
    a->RxPendHead = NULL;
    a->RxPendTail = NULL;
    KeReleaseSpinLock(&a->DataLock, irql);
}

static VOID wdi_rx_return_frames(TAL_TXRX_HANDLE ctx, PNET_BUFFER_LIST nbl)
{
    PMTK_WDI_ADAPTER a = (PMTK_WDI_ADAPTER)ctx;
    PNET_BUFFER_LIST next;

    if (a == NULL) return;
    for (; nbl != NULL; nbl = next) {
        next = NET_BUFFER_LIST_NEXT_NBL(nbl);
        wdi_rx_recycle(a, nbl);
    }
}

static VOID wdi_rx_resume(TAL_TXRX_HANDLE ctx)
{
    PMTK_WDI_ADAPTER a = (PMTK_WDI_ADAPTER)ctx;
    KIRQL irql;
    if (a == NULL) return;
    KeAcquireSpinLock(&a->DataLock, &irql);
    a->RxPaused = FALSE;
    a->RxResumes++;
    KeReleaseSpinLock(&a->DataLock, irql);
    KeSetEvent(&a->WakeEvent, IO_NO_INCREMENT, FALSE);
}

static VOID wdi_rx_throttle(TAL_TXRX_HANDLE ctx,
                            WDI_RX_THROTTLE_LEVEL level)
{
    UNREFERENCED_PARAMETER(ctx);
    UNREFERENCED_PARAMETER(level);
}

static VOID wdi_rx_ppdu_rssi(TAL_TXRX_HANDLE ctx, PNET_BUFFER_LIST nbl,
                             UINT8 *rssi)
{
    PMTK_WDI_ADAPTER a = (PMTK_WDI_ADAPTER)ctx;
    UNREFERENCED_PARAMETER(nbl);
    if (rssi == NULL) return;
    *rssi = (a != NULL) ? (UINT8)(INT8)a->ConnRssi : 0;
}

/* ---------------------------------------------------------------- TX path */
static VOID wdi_tx_pause_credit(PMTK_WDI_ADAPTER a)
{
    KIRQL irql;
    BOOLEAN already = FALSE;

    if (a == NULL || a->DataPathHandle == NULL ||
        a->DataApi.TxSendPauseIndication == NULL) {
        return;
    }
    KeAcquireSpinLock(&a->DataLock, &irql);
    already = a->TxPaused;
    KeReleaseSpinLock(&a->DataLock, irql);
    if (already) return;
    a->DataApi.TxSendPauseIndication(a->DataPathHandle, WDI_PORT_ANY,
                                     WDI_PEER_ANY, WDI_EXT_TID_UNKNOWN,
                                     WDI_TX_PAUSE_REASON_CREDIT);
    KeAcquireSpinLock(&a->DataLock, &irql);
    a->TxPaused = TRUE;
    KeReleaseSpinLock(&a->DataLock, irql);
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        mtk_wifi_core_logf("mtkwifi: WDI TAL TX pause credit");
    }
}

static VOID wdi_tx_force_restart(PMTK_WDI_ADAPTER a)
{
    KIRQL irql;
    BOOLEAN restart = FALSE;

    if (a == NULL) return;
    KeAcquireSpinLock(&a->DataLock, &irql);
    if (a->TxPaused) {
        a->TxPaused = FALSE;
        restart = TRUE;
    }
    KeReleaseSpinLock(&a->DataLock, irql);
    if (restart && a->DataPathHandle != NULL &&
        a->DataApi.TxSendRestartIndication != NULL) {
        a->DataApi.TxSendRestartIndication(a->DataPathHandle, WDI_PORT_ANY,
                                           WDI_PEER_ANY,
                                           WDI_EXT_TID_UNKNOWN,
                                           WDI_TX_PAUSE_REASON_CREDIT);
    }
}

static VOID wdi_tx_restart_if_needed(PMTK_WDI_ADAPTER a)
{
    uint32_t room;
    KIRQL irql;
    BOOLEAN restart = FALSE;

    if (a == NULL) return;
    room = mtk_wifi_core_w5b_tx_room();
    KeAcquireSpinLock(&a->DataLock, &irql);
    if (a->TxPaused &&
        (!a->Associated || room >= (MTK_WIFI_W5B_TX_SLOTS / 2u))) {
        a->TxPaused = FALSE;
        restart = TRUE;
    }
    KeReleaseSpinLock(&a->DataLock, irql);
    if (restart && a->DataPathHandle != NULL &&
        a->DataApi.TxSendRestartIndication != NULL) {
        a->DataApi.TxSendRestartIndication(a->DataPathHandle, WDI_PORT_ANY,
                                           WDI_PEER_ANY,
                                           WDI_EXT_TID_UNKNOWN,
                                           WDI_TX_PAUSE_REASON_CREDIT);
        if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
            mtk_wifi_core_logf("mtkwifi: WDI TAL TX restart credit");
        }
    }
}

static VOID wdi_drain_tx_before_key(PMTK_WDI_ADAPTER a)
{
    ULONG i;
    uint32_t room;

    if (a == NULL || !a->Associated ||
        mtk_wifi_core_w5b_link_phase() == 0) {
        return;
    }
    room = mtk_wifi_core_w5b_tx_room();
    if (room >= MTK_WIFI_W5B_TX_SLOTS) return;
    mtk_wifi_core_logf("mtkwifi: WDI key drain begin tx_room=%u",
                       room);
    for (i = 0; i < 200u; ++i) {
        (void)mtk_wifi_core_w5b_service();
        room = mtk_wifi_core_w5b_tx_room();
        if (room >= MTK_WIFI_W5B_TX_SLOTS) break;
        KeStallExecutionProcessor(1000u);
    }
    mtk_wifi_core_logf("mtkwifi: WDI key drain done loops=%u tx_room=%u",
                       i, room);
}

static VOID wdi_tx_data_send(TAL_TXRX_HANDLE ctx, WDI_PORT_ID port,
                             WDI_PEER_ID peer, WDI_EXTENDED_TID tid,
                             UINT16 queue_frames, UINT32 active_frames,
                             BOOLEAN robustness)
{
    PMTK_WDI_ADAPTER a = (PMTK_WDI_ADAPTER)ctx;
    PNET_BUFFER_LIST chain = NULL;
    PNET_BUFFER_LIST nbl;
    WDI_FRAME_ID id_list[MTK_WDI_TX_ID_MAX];
    ULONG ids = 0;
    ULONG sent_now = 0;
    ULONG first_eth_len = 0;
    ULONG first_fc = 0;
    uint32_t room, credit;
    BOOLEAN link_open;
    KIRQL irql;

    UNREFERENCED_PARAMETER(port);
    UNREFERENCED_PARAMETER(peer);
    UNREFERENCED_PARAMETER(tid);
    UNREFERENCED_PARAMETER(queue_frames);
    UNREFERENCED_PARAMETER(active_frames);
    UNREFERENCED_PARAMETER(robustness);
    if (a == NULL || a->DataPathHandle == NULL ||
        a->DataApi.TxDequeueIndication == NULL) {
        return;
    }
    link_open = (a->Associated) ? TRUE : FALSE;
    if (!link_open) {
        a->DataApi.TxDequeueIndication(a->DataPathHandle,
                                       WDI_QUANTUM_INVALID,
                                       MTK_WDI_TX_BATCH, MTK_WDI_TX_BATCH,
                                       &chain);
        if (chain != NULL &&
            a->DataApi.TxTransferCompleteIndication != NULL) {
            a->DataApi.TxTransferCompleteIndication(
                a->DataPathHandle, WDI_TxFrameStatus_TransferFailed, chain);
            a->TxDropped++;
        }
        return;
    }
    room = mtk_wifi_core_w5b_tx_room();
    credit = (room < MTK_WDI_TX_BATCH) ? room : MTK_WDI_TX_BATCH;
    if (credit == 0u) {
        wdi_tx_pause_credit(a);
        return;
    }
    a->DataApi.TxDequeueIndication(a->DataPathHandle, WDI_QUANTUM_INVALID,
                                   (UINT8)credit, (UINT16)credit, &chain);
    if (chain == NULL) return;

    KeAcquireSpinLock(&a->DataLock, &irql);
    for (nbl = chain; nbl != NULL; nbl = NET_BUFFER_LIST_NEXT_NBL(nbl)) {
        PWDI_FRAME_METADATA m =
            (PWDI_FRAME_METADATA)nbl->MiniportReserved[0];
        PNET_BUFFER nb;
        for (nb = NET_BUFFER_LIST_FIRST_NB(nbl); nb != NULL;
             nb = NET_BUFFER_NEXT_NB(nb)) {
            ULONG len = NET_BUFFER_DATA_LENGTH(nb);
            const UCHAR *f;
            ULONG eth_len;

            if (len == 0u || len > (ULONG)sizeof(a->TxGather)) {
                a->TxDropped++;
                continue;
            }
            f = (const UCHAR *)NdisGetDataBuffer(nb, len, a->TxGather,
                                                 1, 0);
            if (f == NULL) {
                a->TxDropped++;
                continue;
            }
            if (sent_now == 0u) {
                first_fc = (len >= 2u) ?
                    ((ULONG)f[0] | ((ULONG)f[1] << 8)) : 0u;
            }
            eth_len = wdi_80211_to_eth(f, len, a->TxEth,
                                       (ULONG)sizeof(a->TxEth));
            if (eth_len < 14u || eth_len > 1514u) {
                a->TxDropped++;
                continue;
            }
            if (mtk_wifi_core_w5b_tx_enqueue(a->TxEth,
                                             (uint32_t)eth_len) != 0) {
                a->TxDropped++;
            } else {
                a->TxSends++;
                sent_now++;
                if (first_eth_len == 0u) first_eth_len = eth_len;
            }
        }
        NET_BUFFER_LIST_STATUS(nbl) = NDIS_STATUS_SUCCESS;
        if (m != NULL && m->u.txMetaData.bTxCompleteRequired &&
            ids < MTK_WDI_TX_ID_MAX) {
            id_list[ids++] = m->FrameID;
        }
    }
    KeReleaseSpinLock(&a->DataLock, irql);

    if (a->DataApi.TxTransferCompleteIndication != NULL) {
        a->DataApi.TxTransferCompleteIndication(a->DataPathHandle,
                                                WDI_TxFrameStatus_Ok, chain);
    }
    if (ids != 0u && a->DataApi.TxSendCompleteIndication != NULL) {
        a->DataApi.TxSendCompleteIndication(a->DataPathHandle,
                                            WDI_TxFrameStatus_Ok,
                                            (UINT16)ids, id_list, NULL);
    }
    if (sent_now != 0u && a->TxSends <= 16u &&
        KeGetCurrentIrql() == PASSIVE_LEVEL) {
        mtk_wifi_core_logf("mtkwifi: WDI TAL TX sends=%u batch=%u first_eth=%u first_fc=%04x",
                           a->TxSends, (ULONG)sent_now,
                           first_eth_len, first_fc);
    }
    if (mtk_wifi_core_w5b_tx_room() == 0u) {
        wdi_tx_pause_credit(a);
    }
    KeSetEvent(&a->WakeEvent, IO_NO_INCREMENT, FALSE);
}

static VOID wdi_tx_tal_send(TAL_TXRX_HANDLE ctx, WDI_PORT_ID port,
                            WDI_PEER_ID peer, WDI_EXTENDED_TID tid,
                            UINT16 queue_frames, UINT32 active_frames,
                            BOOLEAN robustness)
{
    PMTK_WDI_ADAPTER a = (PMTK_WDI_ADAPTER)ctx;
    PNET_BUFFER_LIST chain = NULL;

    UNREFERENCED_PARAMETER(port);
    UNREFERENCED_PARAMETER(peer);
    UNREFERENCED_PARAMETER(tid);
    UNREFERENCED_PARAMETER(queue_frames);
    UNREFERENCED_PARAMETER(active_frames);
    UNREFERENCED_PARAMETER(robustness);
    if (a == NULL || a->DataPathHandle == NULL ||
        a->DataApi.TxDequeueIndication == NULL) {
        return;
    }
    a->DataApi.TxDequeueIndication(a->DataPathHandle, WDI_QUANTUM_INVALID,
                                   MTK_WDI_TX_BATCH, MTK_WDI_TX_BATCH,
                                   &chain);
    if (chain != NULL && a->DataApi.TxTransferCompleteIndication != NULL) {
        a->DataApi.TxTransferCompleteIndication(
            a->DataPathHandle, WDI_TxFrameStatus_TransferFailed, chain);
    }
}

static VOID wdi_tx_tal_send_complete(TAL_TXRX_HANDLE ctx, PNET_BUFFER_LIST nbl,
                                     WDI_TX_FRAME_STATUS status)
{
    UNREFERENCED_PARAMETER(ctx);
    UNREFERENCED_PARAMETER(nbl);
    UNREFERENCED_PARAMETER(status);
}

static VOID wdi_tx_tal_queue_in_order(TAL_TXRX_HANDLE ctx, WDI_PEER_ID peer,
                                      UINT32 tid_bitmask)
{
    UNREFERENCED_PARAMETER(ctx);
    UNREFERENCED_PARAMETER(peer);
    UNREFERENCED_PARAMETER(tid_bitmask);
}

static VOID wdi_tx_peer_backlog(TAL_TXRX_HANDLE ctx, WDI_PORT_ID port,
                                WDI_PEER_ID peer, BOOLEAN backlogged)
{
    UNREFERENCED_PARAMETER(ctx);
    UNREFERENCED_PARAMETER(port);
    UNREFERENCED_PARAMETER(peer);
    UNREFERENCED_PARAMETER(backlogged);
}

static NDIS_STATUS wdi_tal_start(TAL_TXRX_HANDLE ctx,
                                 PWDI_TXRX_TARGET_CONFIGURATION config,
                                 PTAL_TXRX_PARAMETERS params)
{
    PMTK_WDI_ADAPTER a = (PMTK_WDI_ADAPTER)ctx;
    KIRQL irql;

    UNREFERENCED_PARAMETER(config);
    if (a == NULL || params == NULL) return NDIS_STATUS_INVALID_DATA;
    params->MaxOutstandingTransfers = MTK_WIFI_W5B_TX_SLOTS;
    KeAcquireSpinLock(&a->DataLock, &irql);
    a->TalStarted = TRUE;
    a->RxStopped = FALSE;
    a->RxPaused = FALSE;
    a->RxStopPending = FALSE;
    a->TxPaused = FALSE;
    KeReleaseSpinLock(&a->DataLock, irql);
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        mtk_wifi_core_logf("mtkwifi: WDI TAL start max_outstanding=%u",
                           (uint32_t)params->MaxOutstandingTransfers);
    }
    return NDIS_STATUS_SUCCESS;
}

static VOID wdi_tal_stop(TAL_TXRX_HANDLE ctx)
{
    PMTK_WDI_ADAPTER a = (PMTK_WDI_ADAPTER)ctx;
    KIRQL irql;

    if (a == NULL) return;
    KeAcquireSpinLock(&a->DataLock, &irql);
    a->TalStarted = FALSE;
    a->TxPaused = FALSE;
    KeReleaseSpinLock(&a->DataLock, irql);
    wdi_rx_drop_pending(a);
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        mtk_wifi_core_logf("mtkwifi: WDI TAL stop tx_sends=%u tx_drop=%u rx_ind=%u rx_drop=%u",
                           a->TxSends, a->TxDropped, a->RxIndicated,
                           a->RxDropped);
    }
}

static VOID wdi_tal_add_port(TAL_TXRX_HANDLE ctx, WDI_PORT_ID port,
                             WDI_OPERATION_MODE mode)
{
    PMTK_WDI_ADAPTER a = (PMTK_WDI_ADAPTER)ctx;
    UNREFERENCED_PARAMETER(mode);
    if (a == NULL || a->GroupPeer) return;
    a->TalPortId = port;
    wdi_peer_ensure_group(a);
}

static VOID wdi_tal_delete_port(TAL_TXRX_HANDLE ctx, WDI_PORT_ID port)
{
    PMTK_WDI_ADAPTER a = (PMTK_WDI_ADAPTER)ctx;
    NDIS_STATUS st = NDIS_STATUS_SUCCESS;

    if (a == NULL || !a->GroupPeer || port != a->TalPortId) return;
    wdi_rx_drop_pending(a);
    if (a->ApPeer) {
        wdi_peer_down(a);
    }
    a->GroupPeer = FALSE;
    if (a->DataApi.PeerDeleteIndication != NULL &&
        a->DataPathHandle != NULL) {
        a->DataApi.PeerDeleteIndication(a->DataPathHandle,
                                        port, a->GroupPeerId, &st);
        if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
            mtk_wifi_core_logf("mtkwifi: WDI TAL group peer delete port=%u peer=%u status=%08x",
                               (uint32_t)port, (uint32_t)a->GroupPeerId,
                               (uint32_t)st);
        }
    }
}

static VOID wdi_tal_set_port_opmode(TAL_TXRX_HANDLE ctx, WDI_PORT_ID port,
                                    WDI_OPERATION_MODE mode)
{
    UNREFERENCED_PARAMETER(ctx);
    UNREFERENCED_PARAMETER(port);
    UNREFERENCED_PARAMETER(mode);
}

static VOID wdi_tal_reset_port(TAL_TXRX_HANDLE ctx, WDI_PORT_ID port)
{
    PMTK_WDI_ADAPTER a = (PMTK_WDI_ADAPTER)ctx;
    UNREFERENCED_PARAMETER(port);
    wdi_rx_drop_pending(a);
}

static VOID wdi_tal_peer_config(TAL_TXRX_HANDLE ctx, WDI_PORT_ID port,
                                WDI_PEER_ID peer,
                                PWDI_TXRX_PEER_CFG peer_cfg)
{
    UNREFERENCED_PARAMETER(ctx);
    UNREFERENCED_PARAMETER(port);
    UNREFERENCED_PARAMETER(peer);
    UNREFERENCED_PARAMETER(peer_cfg);
}

static VOID wdi_tal_peer_delete_confirm(TAL_TXRX_HANDLE ctx,
                                        WDI_PORT_ID port, WDI_PEER_ID peer)
{
    UNREFERENCED_PARAMETER(ctx);
    UNREFERENCED_PARAMETER(port);
    UNREFERENCED_PARAMETER(peer);
}

static NDIS_STATUS wdi_tal_initialize(
    NDIS_HANDLE MiniportAdapterContext,
    NDIS_HANDLE NdisMiniportDataPathHandle,
    PNDIS_WDI_DATA_API NdisWdiDataPathApi,
    PTAL_TXRX_HANDLE pMiniportTalTxRxContext,
    PNDIS_MINIPORT_WDI_DATA_HANDLERS pMiniportDataHandlers,
    UINT32 *pMiniportWdiFrameMetadataExtraSpace)
{
    PMTK_WDI_ADAPTER a = (PMTK_WDI_ADAPTER)MiniportAdapterContext;
    NDIS_MINIPORT_WDI_DATA_HANDLERS h;
    SIZE_T copy_len;
    KIRQL irql;

    if (a == NULL || NdisWdiDataPathApi == NULL ||
        pMiniportTalTxRxContext == NULL ||
        pMiniportDataHandlers == NULL ||
        pMiniportWdiFrameMetadataExtraSpace == NULL) {
        return NDIS_STATUS_INVALID_DATA;
    }
    a->DataPathHandle = NdisMiniportDataPathHandle;
    RtlZeroMemory(&a->DataApi, sizeof(a->DataApi));
    copy_len = NdisWdiDataPathApi->Header.Size;
    if (copy_len > sizeof(a->DataApi)) copy_len = sizeof(a->DataApi);
    if (copy_len == 0u) copy_len = sizeof(a->DataApi);
    RtlCopyMemory(&a->DataApi, NdisWdiDataPathApi, copy_len);

    KeAcquireSpinLock(&a->DataLock, &irql);
    a->TalStarted = FALSE;
    a->TalHaveApi = FALSE;
    a->RxStopped = FALSE;
    a->RxPaused = FALSE;
    a->RxIndicating = FALSE;
    a->RxStopPending = FALSE;
    a->RxResumes = 0;
    a->TxPaused = FALSE;
    a->GroupPeer = FALSE;
    a->ApPeer = FALSE;
    a->RxPendHead = NULL;
    a->RxPendTail = NULL;
    KeReleaseSpinLock(&a->DataLock, irql);

    if (!wdi_rx_pool_alloc(a)) {
        if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
            mtk_wifi_core_logf("mtkwifi: WDI TAL RX pool alloc failed");
        }
        RtlZeroMemory(&a->DataApi, sizeof(a->DataApi));
        a->DataPathHandle = NULL;
        return NDIS_STATUS_RESOURCES;
    }

    RtlZeroMemory(&h, sizeof(h));
    h.Header.Type = NDIS_OBJECT_TYPE_MINIPORT_WDI_DATA_HANDLERS;
    h.Header.Revision = NDIS_OBJECT_TYPE_MINIPORT_WDI_DATA_HANDLERS_REVISION_1;
    h.Header.Size = NDIS_SIZEOF_MINIPORT_WDI_DATA_HANDLERS_REVISION_1;
    h.TxAbortHandler = wdi_tx_abort;
    h.TxTargetDescInitHandler = wdi_tx_desc_init;
    h.TxTargetDescDeInitHandler = wdi_tx_desc_deinit;
    h.TxDataSendHandler = wdi_tx_data_send;
    h.TxTalSendHandler = wdi_tx_tal_send;
    h.TxTalSendCompleteHandler = wdi_tx_tal_send_complete;
    h.TxTalQueueInOrderHandler = wdi_tx_tal_queue_in_order;
    h.TxPeerBacklogHandler = wdi_tx_peer_backlog;
    h.RxStopHandler = wdi_rx_stop;
    h.RxFlushHandler = wdi_rx_flush;
    h.RxRestartHandler = wdi_rx_restart;
    h.RxGetMpdusHandler = wdi_rx_get_mpdus;
    h.RxReturnFramesHandler = wdi_rx_return_frames;
    h.RxResumeHandler = wdi_rx_resume;
    h.RxThrottleHandler = wdi_rx_throttle;
    h.RxPpduRssiHandler = wdi_rx_ppdu_rssi;
    h.TalTxRxStartHandler = wdi_tal_start;
    h.TalTxRxStopHandler = wdi_tal_stop;
    h.TalTxRxAddPortHandler = wdi_tal_add_port;
    h.TalTxRxDeletePortHandler = wdi_tal_delete_port;
    h.TalTxRxSetPortOpModeHandler = wdi_tal_set_port_opmode;
    h.TalTxRxResetPortHandler = wdi_tal_reset_port;
    h.TalTxRxPeerConfigHandler = wdi_tal_peer_config;
    h.TalTxRxPeerDeleteConfirmHandler = wdi_tal_peer_delete_confirm;
    RtlCopyMemory(pMiniportDataHandlers, &h,
                  NDIS_SIZEOF_MINIPORT_WDI_DATA_HANDLERS_REVISION_1);
    a->TalHaveApi = TRUE;
    *pMiniportTalTxRxContext = (TAL_TXRX_HANDLE)a;
    *pMiniportWdiFrameMetadataExtraSpace = 0;
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        mtk_wifi_core_logf("mtkwifi: WDI TAL init api_size=%u data_path=%08x rx_pool=%u",
                           (uint32_t)NdisWdiDataPathApi->Header.Size,
                           (uint32_t)(uintptr_t)NdisMiniportDataPathHandle,
                           MTK_WDI_RX_BUFS);
    }
    return NDIS_STATUS_SUCCESS;
}

static VOID wdi_tal_deinitialize(TAL_TXRX_HANDLE ctx)
{
    PMTK_WDI_ADAPTER a = (PMTK_WDI_ADAPTER)ctx;
    KIRQL irql;

    if (a == NULL) return;
    wdi_rx_drop_pending(a);
    KeAcquireSpinLock(&a->DataLock, &irql);
    a->TalStarted = FALSE;
    a->TalHaveApi = FALSE;
    a->TxPaused = FALSE;
    a->RxPaused = FALSE;
    a->RxStopped = FALSE;
    a->RxStopPending = FALSE;
    a->RxIndicating = FALSE;
    a->RxResumes = 0;
    a->GroupPeer = FALSE;
    a->ApPeer = FALSE;
    KeReleaseSpinLock(&a->DataLock, irql);
    wdi_rx_pool_free(a);
    RtlZeroMemory(&a->DataApi, sizeof(a->DataApi));
    a->DataPathHandle = NULL;
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        mtk_wifi_core_logf("mtkwifi: WDI TAL deinit");
    }
}

static VOID wdi_handle_disconnect_event(PMTK_WDI_ADAPTER a)
{
    MTK_WIFI_W5B_DISCONNECT_EVENT ev;
    WDI_ASSOC_STATUS reason;

    if (a == NULL) return;
    if (!mtk_wifi_core_w5b_take_disconnect(&ev)) return;
    if (!a->Associated && !a->LinkIndicated) return;
    if (ev.is_deauth) {
        reason = WDI_ASSOC_STATUS_PEER_DEAUTHENTICATED;
    } else if (ev.by_peer) {
        reason = WDI_ASSOC_STATUS_PEER_DISASSOCIATED;
    } else {
        reason = WDI_ASSOC_STATUS_DISASSOCIATE_UNABLE_TO_MAINTAIN;
    }
    mtk_wifi_core_logf("mtkwifi: WDI link-loss event by_peer=%u deauth=%u reason=%u code=%u",
                       (uint32_t)ev.by_peer, (uint32_t)ev.is_deauth,
                       ev.reason, ev.status_code);
    wdi_disconnect_link(a, reason, TRUE, 3u);
}

static VOID wdi_service_worker(PMTK_WDI_ADAPTER a)
{
    if (a == NULL) return;
    if (!a->HwReady || a->BootFailed) return;
    (void)mtk_wifi_core_w5b_service();
    wdi_handle_disconnect_event(a);
    if (a->Associated) {
        if (a->TalStarted) wdi_peer_ensure_group(a);
        wdi_drain_rx(a);
    }
    wdi_tx_restart_if_needed(a);
}

/* ------------------------------------------------------------------------- */
/* Worker / adapter lifecycle                                                 */
/* ------------------------------------------------------------------------- */
static VOID wdi_worker(PVOID context)
{
    PMTK_WDI_ADAPTER a = (PMTK_WDI_ADAPTER)context;
    NDIS_STATUS open_status = NDIS_STATUS_FAILURE;
    int boot_ok;

    a->WorkerRunning = 1;
    boot_ok = mtk_wifi_core_w5b_start();
    if (boot_ok) {
        a->BootFailed = FALSE;
        a->HwReady = TRUE;
        open_status = NDIS_STATUS_SUCCESS;
        mtk_wifi_core_logf("mtkwifi: WDI open ready boot=1");
    } else {
        a->BootFailed = TRUE;
        a->HwReady = FALSE;
        open_status = NDIS_STATUS_ADAPTER_NOT_READY;
        mtk_wifi_core_logf("mtkwifi: WDI open failed boot=0");
    }
    if (!a->OpenCompleted) {
        a->OpenCompleted = TRUE;
        if (a->OpenComplete != NULL) {
            a->OpenComplete(a->MiniportAdapterHandle, open_status);
        }
    }

    while (a->StopWorker == 0) {
        PNDIS_OID_REQUEST req;
        wdi_service_worker(a);
        req = wdi_queue_pop(a);
        if (req != NULL) {
            wdi_dispatch(a, req);
            continue;
        }
        {
            LARGE_INTEGER timeout;
            timeout.QuadPart = -10000LL; /* 1 ms bounded wait */
            (void)KeWaitForSingleObject(&a->WakeEvent, Executive,
                                        KernelMode, FALSE, &timeout);
            (void)KeResetEvent(&a->WakeEvent);
        }
    }

    while (1) {
        PNDIS_OID_REQUEST req = wdi_queue_pop(a);
        if (req == NULL) break;
        wdi_complete_oid(a, req, NDIS_STATUS_REQUEST_ABORTED, 0);
    }
    a->WorkerRunning = 0;
    KeSetEvent(&a->ExitEvent, 0, FALSE);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static NDIS_STATUS wdi_allocate_adapter(
    NDIS_HANDLE NdisMiniportHandle,
    NDIS_HANDLE MiniportDriverContext,
    PNDIS_MINIPORT_INIT_PARAMETERS MiniportInitParameters,
    PNDIS_WDI_INIT_PARAMETERS NdisWdiInitParameters,
    PNDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES RegistrationAttributes)
{
    PMTK_WDI_ADAPTER a;
    uint8_t mac[6];

    UNREFERENCED_PARAMETER(MiniportDriverContext);
    UNREFERENCED_PARAMETER(MiniportInitParameters);
    if (NdisWdiInitParameters == NULL || RegistrationAttributes == NULL) {
        return NDIS_STATUS_INVALID_DATA;
    }
    a = (PMTK_WDI_ADAPTER)ExAllocatePoolWithTag(
        NonPagedPoolNx, sizeof(*a), MTK_WDI_TAG);
    if (a == NULL) return NDIS_STATUS_RESOURCES;
    RtlZeroMemory(a, sizeof(*a));
    KeInitializeSpinLock(&a->Lock);
    KeInitializeSpinLock(&a->DataLock);
    KeInitializeEvent(&a->WakeEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&a->ExitEvent, NotificationEvent, FALSE);
    a->MiniportAdapterHandle = NdisMiniportHandle;
    a->OpenComplete = NdisWdiInitParameters->OpenAdapterCompleteHandler;
    a->CloseComplete = NdisWdiInitParameters->CloseAdapterCompleteHandler;
    a->Tlv.AllocationContext = 0;
    a->Tlv.PeerVersion = NdisWdiInitParameters->WdiVersion;
    a->RadioOn = TRUE;
    a->Accepting = 1;
    a->GroupPeerId = MTK_WDI_GROUP_PEER_ID;
    a->ApPeerId = MTK_WDI_AP_PEER_ID;
    if (!mtk_wifi_core_get_mac(mac)) {
        mac[0] = 0x02;
        mac[1] = 0x66;
        mac[2] = 0x37;
        mac[3] = 0x00;
        mac[4] = 0x00;
        mac[5] = 0x01;
    }
    RtlCopyMemory(a->PermanentAddress, mac, 6);
    RtlCopyMemory(a->CurrentAddress, mac, 6);
    g_WdiAdapter = a;

    RtlZeroMemory(RegistrationAttributes, sizeof(*RegistrationAttributes));
    RegistrationAttributes->Header.Type =
        NDIS_OBJECT_TYPE_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES;
    RegistrationAttributes->Header.Revision =
        NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES_REVISION_2;
    RegistrationAttributes->Header.Size =
        NDIS_SIZEOF_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES_REVISION_2;
    RegistrationAttributes->MiniportAdapterContext = a;
    RegistrationAttributes->AttributeFlags =
        NDIS_MINIPORT_ATTRIBUTES_SURPRISE_REMOVE_OK |
        NDIS_MINIPORT_ATTRIBUTES_NDIS_WDM |
        NDIS_MINIPORT_ATTRIBUTES_NO_PAUSE_ON_SUSPEND;
    RegistrationAttributes->CheckForHangTimeInSeconds = 30;
    RegistrationAttributes->InterfaceType = NdisInterfaceInternal;

    mtk_wifi_core_logf("mtkwifi: WDI AllocateAdapter handle=%08x ctx=%08x wdi_version=%08x peer=%08x mac=%02x:%02x:%02x:%02x:%02x:%02x",
                       (uint32_t)(uintptr_t)NdisMiniportHandle,
                       (uint32_t)(uintptr_t)a,
                       (uint32_t)NdisWdiInitParameters->WdiVersion,
                       (uint32_t)a->Tlv.PeerVersion,
                       mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return NDIS_STATUS_SUCCESS;
}

static VOID wdi_free_adapter(NDIS_HANDLE MiniportAdapterContext)
{
    PMTK_WDI_ADAPTER a = (PMTK_WDI_ADAPTER)MiniportAdapterContext;
    if (a == NULL) return;
    a->Accepting = 0;
    a->StopWorker = 1;
    mtk_wifi_core_w5b_abort_scan();
    KeSetEvent(&a->WakeEvent, 0, FALSE);
    if (a->WorkerCreated != 0) {
        LARGE_INTEGER timeout;
        timeout.QuadPart = -200000000LL; /* 20 s bounded */
        (void)KeWaitForSingleObject(&a->ExitEvent, Executive,
                                    KernelMode, FALSE, &timeout);
        a->WorkerCreated = 0;
    }
    mtk_wifi_core_w5b_stop();
    a->Associated = FALSE;
    a->LinkIndicated = FALSE;
    a->PortAuthorized = FALSE;
    a->TxPaused = FALSE;
    wdi_rx_drop_pending(a);
    wdi_rx_pool_free(a);
    if (g_WdiAdapter == a) g_WdiAdapter = NULL;
    ExFreePoolWithTag(a, MTK_WDI_TAG);
}

static NDIS_STATUS wdi_open_adapter(
    NDIS_HANDLE MiniportAdapterContext,
    PNDIS_MINIPORT_INIT_PARAMETERS MiniportInitParameters)
{
    PMTK_WDI_ADAPTER a = (PMTK_WDI_ADAPTER)MiniportAdapterContext;
    PVOID thread_handle = NULL;
    NTSTATUS st;

    UNREFERENCED_PARAMETER(MiniportInitParameters);
    if (a == NULL || a->OpenStarted) return NDIS_STATUS_FAILURE;
    a->OpenStarted = TRUE;
    a->StopWorker = 0;
    a->OpenCompleted = FALSE;
    a->BootFailed = FALSE;
    a->HwReady = FALSE;
    a->Associated = FALSE;
    a->LinkIndicated = FALSE;
    a->PortAuthorized = FALSE;
    a->ConnSsidLen = 0;
    a->TxPaused = FALSE;
    KeResetEvent(&a->WakeEvent);
    KeResetEvent(&a->ExitEvent);
    st = PsCreateSystemThread(&thread_handle, 0x001F03FFu, NULL, NULL, NULL,
                              wdi_worker, a);
    if (!NT_SUCCESS(st)) {
        a->OpenStarted = FALSE;
        mtk_wifi_core_logf("mtkwifi: WDI worker create failed status=%08x",
                           (uint32_t)st);
        return NDIS_STATUS_RESOURCES;
    }
    a->WorkerCreated = 1;
    (void)ZwClose(thread_handle);
    mtk_wifi_core_logf("mtkwifi: WDI OpenAdapter async start handle=%08x",
                       (uint32_t)(uintptr_t)a->MiniportAdapterHandle);
    return NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS wdi_close_adapter(NDIS_HANDLE MiniportAdapterContext)
{
    PMTK_WDI_ADAPTER a = (PMTK_WDI_ADAPTER)MiniportAdapterContext;
    LARGE_INTEGER timeout;

    if (a == NULL) return NDIS_STATUS_FAILURE;
    a->Closing = 1;
    a->Accepting = 0;
    mtk_wifi_core_w5b_abort_scan();
    a->StopWorker = 1;
    KeSetEvent(&a->WakeEvent, 0, FALSE);
    if (a->WorkerCreated != 0) {
        timeout.QuadPart = -200000000LL; /* 20 s bounded wait */
        (void)KeWaitForSingleObject(&a->ExitEvent, Executive,
                                    KernelMode, FALSE, &timeout);
        a->WorkerCreated = 0;
    }
    a->HwReady = FALSE;
    a->PortCreated = FALSE;
    a->ScanActive = FALSE;
    a->PortId = 0;
    a->Associated = FALSE;
    a->LinkIndicated = FALSE;
    a->PortAuthorized = FALSE;
    a->TxPaused = FALSE;
    wdi_rx_drop_pending(a);
    mtk_wifi_core_w5b_stop();
    mtk_wifi_core_logf("mtkwifi: WDI CloseAdapter done connects=%u fail=%u keys_add=%u del=%u err=%u tx=%u txdrop=%u rx=%u rxdrop=%u link_updates=%u",
                       a->ConnectTasks, a->ConnectFailures,
                       a->KeyAdds, a->KeyDeletes, a->KeyErrors,
                       a->TxSends, a->TxDropped, a->RxIndicated,
                       a->RxDropped, a->LinkUpdates);
    if (a->CloseComplete != NULL) {
        a->CloseComplete(a->MiniportAdapterHandle, NDIS_STATUS_SUCCESS);
    }
    return NDIS_STATUS_SUCCESS;
}

static NDIS_STATUS wdi_hang_diagnose(
    NDIS_HANDLE MiniportDriverContext,
    eDiagnoseLevel DiagnoseLevel,
    UINT32 BufferSize,
    UINT8 *FirmwareBlob,
    UINT32 *pOutputSize)
{
    UNREFERENCED_PARAMETER(MiniportDriverContext);
    UNREFERENCED_PARAMETER(DiagnoseLevel);
    UNREFERENCED_PARAMETER(BufferSize);
    UNREFERENCED_PARAMETER(FirmwareBlob);
    if (pOutputSize != NULL) *pOutputSize = 0;
    return NDIS_STATUS_NOT_SUPPORTED;
}

/* ------------------------------------------------------------------------- */
/* NDIS callbacks / control device                                            */
/* ------------------------------------------------------------------------- */
static NDIS_STATUS wdi_oid_request(NDIS_HANDLE MiniportAdapterContext,
                                   PNDIS_OID_REQUEST OidRequest)
{
    PMTK_WDI_ADAPTER a = (PMTK_WDI_ADAPTER)MiniportAdapterContext;
    NDIS_OID oid;

    if (a == NULL || OidRequest == NULL) return NDIS_STATUS_FAILURE;
    if (OidRequest->RequestType != NdisRequestMethod) {
        return NDIS_STATUS_NOT_SUPPORTED;
    }
    oid = OidRequest->DATA.METHOD_INFORMATION.Oid;
    if (!wdi_is_wdi_oid(oid)) {
        return NDIS_STATUS_NOT_SUPPORTED;
    }
    if (oid == OID_WDI_ABORT_TASK) {
        mtk_wifi_core_w5b_abort_scan();
    }
    if (a->Accepting == 0) {
        return NDIS_STATUS_ADAPTER_NOT_READY;
    }
    {
        KIRQL irql;
        BOOLEAN queued = FALSE;
        KeAcquireSpinLock(&a->Lock, &irql);
        if (a->Accepting != 0 && a->RingCount < MTK_WDI_REQ_RING) {
            a->Ring[(a->RingHead + a->RingCount) % MTK_WDI_REQ_RING] =
                OidRequest;
            a->RingCount++;
            queued = TRUE;
        }
        KeReleaseSpinLock(&a->Lock, irql);
        if (!queued) return NDIS_STATUS_RESOURCES;
    }
    KeSetEvent(&a->WakeEvent, IO_NO_INCREMENT, FALSE);
    return NDIS_STATUS_PENDING;
}

static VOID wdi_pnp_event(NDIS_HANDLE MiniportAdapterContext,
                          PNET_DEVICE_PNP_EVENT NetDevicePnPEvent)
{
    UNREFERENCED_PARAMETER(MiniportAdapterContext);
    UNREFERENCED_PARAMETER(NetDevicePnPEvent);
}

static VOID wdi_shutdown(NDIS_HANDLE MiniportAdapterContext,
                         NDIS_SHUTDOWN_ACTION ShutdownAction)
{
    UNREFERENCED_PARAMETER(MiniportAdapterContext);
    UNREFERENCED_PARAMETER(ShutdownAction);
}

static NTSTATUS wdi_ctrl_create_close(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS wdi_ctrl_ioctl(PDEVICE_OBJECT DeviceObject, PIRP Irp)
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

static PDRIVER_DISPATCH g_WdiCtrlDispatch[IRP_MJ_MAXIMUM_FUNCTION + 1];

static NTSTATUS wdi_register_control_device(void)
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
    RtlZeroMemory(g_WdiCtrlDispatch, sizeof(g_WdiCtrlDispatch));
    g_WdiCtrlDispatch[IRP_MJ_CREATE] = wdi_ctrl_create_close;
    g_WdiCtrlDispatch[IRP_MJ_CLOSE] = wdi_ctrl_create_close;
    g_WdiCtrlDispatch[IRP_MJ_CLEANUP] = wdi_ctrl_create_close;
    g_WdiCtrlDispatch[IRP_MJ_DEVICE_CONTROL] = wdi_ctrl_ioctl;
    RtlZeroMemory(&attrs, sizeof(attrs));
    attrs.Header.Type = NDIS_OBJECT_TYPE_DEVICE_OBJECT_ATTRIBUTES;
    attrs.Header.Revision = NDIS_DEVICE_OBJECT_ATTRIBUTES_REVISION_1;
    attrs.Header.Size = NDIS_SIZEOF_DEVICE_OBJECT_ATTRIBUTES_REVISION_1;
    attrs.DeviceName = &dev_name;
    attrs.SymbolicName = &sym_link;
    attrs.MajorFunctions = g_WdiCtrlDispatch;
    attrs.ExtensionSize = 0;
    attrs.DefaultSDDLString = &sddl;
    attrs.DeviceClassGuid = NULL;
    st = NdisRegisterDeviceEx(g_WdiDriverHandle, &attrs,
                              &g_ControlDeviceObject,
                              &g_ControlDeviceHandle);
    if (st != NDIS_STATUS_SUCCESS) {
        mtk_wifi_core_logf("mtkwifi: WDI control device register failed status=%08x",
                           (uint32_t)st);
        return (NTSTATUS)st;
    }
    mtk_wifi_core_logf("mtkwifi: WDI control device ready object=%08x handle=%08x",
                       (uint32_t)(uintptr_t)g_ControlDeviceObject,
                       (uint32_t)(uintptr_t)g_ControlDeviceHandle);
    return STATUS_SUCCESS;
}

static VOID wdi_driver_unload(PDRIVER_OBJECT DriverObject)
{
    UNREFERENCED_PARAMETER(DriverObject);
    mtk_wifi_core_logf("mtkwifi: WDI unload driver_handle=%08x",
                       (uint32_t)(uintptr_t)g_WdiDriverHandle);
    if (g_ControlDeviceHandle != NULL) {
        NdisDeregisterDeviceEx(g_ControlDeviceHandle);
        g_ControlDeviceHandle = NULL;
        g_ControlDeviceObject = NULL;
    }
    mtk_wifi_core_unload();
    if (g_WdiDriverHandle != NULL) {
        NdisMDeregisterWdiMiniportDriver(g_WdiDriverHandle);
        g_WdiDriverHandle = NULL;
    }
}

int32_t mtk_wifi_ndis_driver_init(void *driver_object, void *registry_path)
{
    NDIS_MINIPORT_DRIVER_CHARACTERISTICS mc;
    NDIS_MINIPORT_DRIVER_WDI_CHARACTERISTICS wc;
    NDIS_STATUS st;
    NTSTATUS nst;

    RtlZeroMemory(&mc, sizeof(mc));
    mc.Header.Type = NDIS_OBJECT_TYPE_MINIPORT_DRIVER_CHARACTERISTICS;
    mc.Header.Revision = NDIS_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_2;
    mc.Header.Size = NDIS_SIZEOF_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_2;
    mc.MajorNdisVersion = 6;
    mc.MinorNdisVersion = 50;
    mc.MajorDriverVersion = 1;
    mc.MinorDriverVersion = 0;
    mc.UnloadHandler = wdi_driver_unload;
    mc.OidRequestHandler = wdi_oid_request;
    mc.DevicePnPEventNotifyHandler = wdi_pnp_event;
    mc.ShutdownHandlerEx = wdi_shutdown;

    RtlZeroMemory(&wc, sizeof(wc));
    wc.Header.Type = NDIS_OBJECT_TYPE_MINIPORT_WDI_CHARACTERISTICS;
    wc.Header.Revision = NDIS_MINIPORT_DRIVER_WDI_CHARACTERISTICS_REVISION_1;
    wc.Header.Size = NDIS_SIZEOF_MINIPORT_WDI_CHARACTERISTICS_REVISION_1;
    wc.WdiVersion = WDI_VERSION_LATEST;
    wc.AllocateAdapterHandler = wdi_allocate_adapter;
    wc.FreeAdapterHandler = wdi_free_adapter;
    wc.OpenAdapterHandler = wdi_open_adapter;
    wc.CloseAdapterHandler = wdi_close_adapter;
    wc.HangDiagnoseHandler = wdi_hang_diagnose;
    wc.TalTxRxInitializeHandler = wdi_tal_initialize;
    wc.TalTxRxDeinitializeHandler = wdi_tal_deinitialize;

    mtk_wifi_core_logf("mtkwifi: WDI register begin driver=%08x reg=%08x ndis=%u.%u wdi_version=%08x irql=%u",
                       (uint32_t)(uintptr_t)driver_object,
                       (uint32_t)(uintptr_t)registry_path,
                       (uint32_t)mc.MajorNdisVersion,
                       (uint32_t)mc.MinorNdisVersion,
                       (uint32_t)wc.WdiVersion,
                       (uint32_t)KeGetCurrentIrql());
    st = NdisMRegisterWdiMiniportDriver((PDRIVER_OBJECT)driver_object,
                                        (PCUNICODE_STRING)registry_path,
                                        &g_WdiDriverContext, &mc, &wc,
                                        &g_WdiDriverHandle);
    if (st != NDIS_STATUS_SUCCESS) {
        mtk_wifi_core_logf("mtkwifi: WDI NdisMRegisterWdiMiniportDriver failed status=%08x ndis=%u.%u mc_type=%02x mc_rev=%u mc_size=%u wdi_ver=%08x wc_type=%02x wc_rev=%u wc_size=%u",
                           (uint32_t)st,
                           (uint32_t)mc.MajorNdisVersion,
                           (uint32_t)mc.MinorNdisVersion,
                           (uint32_t)mc.Header.Type,
                           (uint32_t)mc.Header.Revision,
                           (uint32_t)mc.Header.Size,
                           (uint32_t)wc.WdiVersion,
                           (uint32_t)wc.Header.Type,
                           (uint32_t)wc.Header.Revision,
                           (uint32_t)wc.Header.Size);
        return (int32_t)st;
    }
    mtk_wifi_core_logf("mtkwifi: WDI NdisMRegisterWdiMiniportDriver success handle=%08x",
                       (uint32_t)(uintptr_t)g_WdiDriverHandle);
    nst = wdi_register_control_device();
    if (!NT_SUCCESS(nst)) {
        mtk_wifi_core_logf("mtkwifi: WDI control device register failed status=%08x; deregistering",
                           (uint32_t)nst);
        NdisMDeregisterWdiMiniportDriver(g_WdiDriverHandle);
        g_WdiDriverHandle = NULL;
        return (int32_t)nst;
    }
    mtk_wifi_core_logf("mtkwifi: WDI miniport registered");
    return (int32_t)STATUS_SUCCESS;
}
