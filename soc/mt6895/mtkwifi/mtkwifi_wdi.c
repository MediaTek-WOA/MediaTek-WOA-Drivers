/*
 * MT6895 / MT6637 Wi-Fi W5B NDIS WDI miniport front-end (W5B-1).
 *
 * The driver registers as an NDIS WDI miniport so Windows' own WLAN stack
 * (WdiWiFi.sys + wlansvc) owns the adapter and the native Wi-Fi UI:
 *   - adapter lifecycle and capabilities
 *   - station port create/delete
 *   - software radio state
 *   - WDI_TASK_SCAN -> WDI_INDICATION_BSS_ENTRY_LIST + SCAN_COMPLETE
 *
 * The W5B-1 front-end is deliberately scan-only.  Connect/keys/data path are
 * reserved for W5B-2; the TAL handlers below accept/reject frames safely so
 * the WDI open/scan sequence works without enabling a link.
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

#define MTK_WDI_TAG          'D5WM'
#define MTK_WDI_REQ_RING     64u
#define MTK_WDI_BSS_BATCH    8u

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
} MTK_WDI_ADAPTER, *PMTK_WDI_ADAPTER;

static NDIS_HANDLE g_WdiDriverHandle;
static NDIS_HANDLE g_WdiDriverContext;
static PMTK_WDI_ADAPTER g_WdiAdapter;
static NDIS_HANDLE g_ControlDeviceHandle;
static PDEVICE_OBJECT g_ControlDeviceObject;

static VOID wdi_worker(PVOID context);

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
    a->PortCreated = FALSE;
    wdi_complete_oid(a, req, NDIS_STATUS_SUCCESS, sizeof(WDI_MESSAGE_HEADER));
    done_h.Status = NDIS_STATUS_SUCCESS;
    (void)wdi_indicate(a, WDI_INDICATION_DELETE_PORT_COMPLETE,
                       &done_h, NULL, 0);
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
    done_h.Status = NDIS_STATUS_SUCCESS;
    (void)wdi_indicate(a, WDI_INDICATION_DOT11_RESET_COMPLETE,
                       &done_h, NULL, 0);
}

static VOID wdi_task_disconnect(PMTK_WDI_ADAPTER a, PNDIS_OID_REQUEST req,
                                PWDI_MESSAGE_HEADER h, ULONG in_len)
{
    WDI_MESSAGE_HEADER done_h;
    UNREFERENCED_PARAMETER(in_len);
    done_h = *h;
    wdi_complete_oid(a, req, NDIS_STATUS_SUCCESS, sizeof(WDI_MESSAGE_HEADER));
    done_h.Status = NDIS_STATUS_SUCCESS;
    (void)wdi_indicate(a, WDI_INDICATION_DISCONNECT_COMPLETE,
                       &done_h, NULL, 0);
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
        mtk_wifi_core_logf("mtkwifi: WDI TASK_CONNECT not implemented in W5B-1");
        wdi_complete_oid(a, req, NDIS_STATUS_NOT_SUPPORTED, 0);
        break;
    case WDI_SET_ADD_CIPHER_KEYS:
        wdi_complete_oid(a, req, NDIS_STATUS_NOT_SUPPORTED, 0);
        break;
    case WDI_SET_ADAPTER_CONFIGURATION:
    case WDI_SET_PRIVACY_EXEMPTION_LIST:
    case WDI_SET_DELETE_CIPHER_KEYS:
    case WDI_SET_DEFAULT_KEY_ID:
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
/* WDI/TAL data path (W5B-1 safe stub; W5B-2 replaces with 802.3 TX/RX)       */
/* ------------------------------------------------------------------------- */
static VOID wdi_tx_abort(TAL_TXRX_HANDLE ctx, WDI_PORT_ID port,
                         WDI_PEER_ID peer, NDIS_STATUS *status)
{
    UNREFERENCED_PARAMETER(ctx);
    UNREFERENCED_PARAMETER(port);
    UNREFERENCED_PARAMETER(peer);
    *status = NDIS_STATUS_SUCCESS;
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
    *status = NDIS_STATUS_SUCCESS;
}

static VOID wdi_tx_desc_deinit(TAL_TXRX_HANDLE ctx, PNET_BUFFER_LIST nbl)
{
    UNREFERENCED_PARAMETER(ctx);
    UNREFERENCED_PARAMETER(nbl);
}

static VOID wdi_tx_drain_failed(PMTK_WDI_ADAPTER a)
{
    PNET_BUFFER_LIST chain = NULL;
    if (a == NULL || a->DataApi.TxDequeueIndication == NULL ||
        a->DataPathHandle == NULL) {
        return;
    }
    a->DataApi.TxDequeueIndication(a->DataPathHandle, WDI_QUANTUM_INVALID,
                                    MTK_WDI_BSS_BATCH,
                                    MTK_WDI_BSS_BATCH, &chain);
    if (chain != NULL && a->DataApi.TxTransferCompleteIndication != NULL) {
        a->DataApi.TxTransferCompleteIndication(
            a->DataPathHandle, WDI_TxFrameStatus_TransferFailed, chain);
    }
}

static VOID wdi_tx_data_send(TAL_TXRX_HANDLE ctx, WDI_PORT_ID port,
                             WDI_PEER_ID peer, WDI_EXTENDED_TID tid,
                             UINT16 queue_frames, UINT32 active_frames,
                             BOOLEAN robustness)
{
    PMTK_WDI_ADAPTER a = (PMTK_WDI_ADAPTER)ctx;
    UNREFERENCED_PARAMETER(port);
    UNREFERENCED_PARAMETER(peer);
    UNREFERENCED_PARAMETER(tid);
    UNREFERENCED_PARAMETER(queue_frames);
    UNREFERENCED_PARAMETER(active_frames);
    UNREFERENCED_PARAMETER(robustness);
    wdi_tx_drain_failed(a);
}

static VOID wdi_tx_tal_send(TAL_TXRX_HANDLE ctx, WDI_PORT_ID port,
                            WDI_PEER_ID peer, WDI_EXTENDED_TID tid,
                            UINT16 queue_frames, UINT32 active_frames,
                            BOOLEAN robustness)
{
    wdi_tx_data_send(ctx, port, peer, tid, queue_frames, active_frames,
                     robustness);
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

static VOID wdi_rx_stop(TAL_TXRX_HANDLE ctx, WDI_PORT_ID port,
                        NDIS_STATUS *status)
{
    UNREFERENCED_PARAMETER(ctx);
    UNREFERENCED_PARAMETER(port);
    *status = NDIS_STATUS_SUCCESS;
}

static VOID wdi_rx_flush(TAL_TXRX_HANDLE ctx, WDI_PORT_ID port)
{
    PMTK_WDI_ADAPTER a = (PMTK_WDI_ADAPTER)ctx;
    UNREFERENCED_PARAMETER(port);
    if (a != NULL && a->DataApi.RxFlushConfirm != NULL) {
        a->DataApi.RxFlushConfirm(a->DataPathHandle);
    }
}

static VOID wdi_rx_restart(TAL_TXRX_HANDLE ctx, WDI_PORT_ID port)
{
    UNREFERENCED_PARAMETER(ctx);
    UNREFERENCED_PARAMETER(port);
}

static VOID wdi_rx_get_mpdus(TAL_TXRX_HANDLE ctx, WDI_PEER_ID peer,
                             WDI_EXTENDED_TID tid, PNET_BUFFER_LIST *ppNBL)
{
    UNREFERENCED_PARAMETER(ctx);
    UNREFERENCED_PARAMETER(peer);
    UNREFERENCED_PARAMETER(tid);
    if (ppNBL != NULL) *ppNBL = NULL;
}

static VOID wdi_rx_return_frames(TAL_TXRX_HANDLE ctx, PNET_BUFFER_LIST nbl)
{
    UNREFERENCED_PARAMETER(ctx);
    UNREFERENCED_PARAMETER(nbl);
}

static VOID wdi_rx_resume(TAL_TXRX_HANDLE ctx)
{
    UNREFERENCED_PARAMETER(ctx);
}

static VOID wdi_rx_throttle(TAL_TXRX_HANDLE ctx, WDI_RX_THROTTLE_LEVEL level)
{
    UNREFERENCED_PARAMETER(ctx);
    UNREFERENCED_PARAMETER(level);
}

static VOID wdi_rx_ppdu_rssi(TAL_TXRX_HANDLE ctx, PNET_BUFFER_LIST nbl,
                             UINT8 *rssi)
{
    UNREFERENCED_PARAMETER(ctx);
    UNREFERENCED_PARAMETER(nbl);
    if (rssi != NULL) *rssi = 0;
}

static NDIS_STATUS wdi_tal_start(TAL_TXRX_HANDLE ctx,
                                 PWDI_TXRX_TARGET_CONFIGURATION config,
                                 PTAL_TXRX_PARAMETERS params)
{
    PMTK_WDI_ADAPTER a = (PMTK_WDI_ADAPTER)ctx;
    UNREFERENCED_PARAMETER(config);
    if (a == NULL || params == NULL) return NDIS_STATUS_INVALID_DATA;
    params->MaxOutstandingTransfers = 64;
    a->TalStarted = TRUE;
    return NDIS_STATUS_SUCCESS;
}

static VOID wdi_tal_stop(TAL_TXRX_HANDLE ctx)
{
    PMTK_WDI_ADAPTER a = (PMTK_WDI_ADAPTER)ctx;
    if (a != NULL) a->TalStarted = FALSE;
}

static VOID wdi_tal_add_port(TAL_TXRX_HANDLE ctx, WDI_PORT_ID port,
                             WDI_OPERATION_MODE mode)
{
    PMTK_WDI_ADAPTER a = (PMTK_WDI_ADAPTER)ctx;
    WDI_MAC_ADDRESS bcast;
    UNREFERENCED_PARAMETER(mode);
    if (a == NULL || a->GroupPeer) return;
    RtlFillMemory(bcast.Address, 6, 0xFF);
    a->TalPortId = port;
    a->GroupPeer = TRUE;
    if (a->DataApi.PeerCreateIndication != NULL &&
        a->DataPathHandle != NULL) {
        a->DataApi.PeerCreateIndication(a->DataPathHandle,
                                        port, 0, bcast);
    }
}

static VOID wdi_tal_delete_port(TAL_TXRX_HANDLE ctx, WDI_PORT_ID port)
{
    PMTK_WDI_ADAPTER a = (PMTK_WDI_ADAPTER)ctx;
    NDIS_STATUS st = NDIS_STATUS_SUCCESS;
    if (a == NULL || !a->GroupPeer || port != a->TalPortId) return;
    a->GroupPeer = FALSE;
    if (a->DataApi.PeerDeleteIndication != NULL &&
        a->DataPathHandle != NULL) {
        a->DataApi.PeerDeleteIndication(a->DataPathHandle,
                                        port, 0, &st);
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
    UNREFERENCED_PARAMETER(ctx);
    UNREFERENCED_PARAMETER(port);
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
    *pMiniportTalTxRxContext = (TAL_TXRX_HANDLE)a;
    *pMiniportWdiFrameMetadataExtraSpace = 0;
    mtk_wifi_core_logf("mtkwifi: WDI TAL init api_size=%u data_path=%08x",
                       (uint32_t)NdisWdiDataPathApi->Header.Size,
                       (uint32_t)(uintptr_t)NdisMiniportDataPathHandle);
    return NDIS_STATUS_SUCCESS;
}

static VOID wdi_tal_deinitialize(TAL_TXRX_HANDLE ctx)
{
    PMTK_WDI_ADAPTER a = (PMTK_WDI_ADAPTER)ctx;
    if (a == NULL) return;
    a->TalStarted = FALSE;
    a->GroupPeer = FALSE;
    RtlZeroMemory(&a->DataApi, sizeof(a->DataApi));
    a->DataPathHandle = NULL;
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
        PNDIS_OID_REQUEST req = wdi_queue_pop(a);
        if (req != NULL) {
            wdi_dispatch(a, req);
            continue;
        } else {
            LARGE_INTEGER timeout;
            timeout.QuadPart = -10000LL * 100;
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
    KeInitializeEvent(&a->WakeEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&a->ExitEvent, NotificationEvent, FALSE);
    a->MiniportAdapterHandle = NdisMiniportHandle;
    a->OpenComplete = NdisWdiInitParameters->OpenAdapterCompleteHandler;
    a->CloseComplete = NdisWdiInitParameters->CloseAdapterCompleteHandler;
    a->Tlv.AllocationContext = 0;
    a->Tlv.PeerVersion = NdisWdiInitParameters->WdiVersion;
    a->RadioOn = TRUE;
    a->Accepting = 1;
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
    mtk_wifi_core_w5b_stop();
    mtk_wifi_core_logf("mtkwifi: WDI CloseAdapter done");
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
