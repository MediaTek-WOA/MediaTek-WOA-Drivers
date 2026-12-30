/*
 * MtkDispPanel.c  -  Per-board panel descriptor table.
 *
 * Sources for every value below (all measured, nothing guessed):
 *
 *   * LK boot log of the stock device (firmware workspace evidence
 *     hardware-stock-r4/pl_lk.log):
 *       lcm.driver.name = m100t_ft8205_jt130wuf001a01_pen_wuxga
 *       mt_disp_init ... found:1, lcm:"m100t_ft8205_jt130wuf001a01_pen_wuxga"
 *       physical_screen.width=1200  physical_screen.height=1920
 *       mt_disp_get_lcd_time, fps=6006        -> 60.06 Hz
 *     The same installed LK selects the panel table at file offset 0xa4710.
 *     Its get_params callback (0x4b624) writes the dimensions and porches.
 *     The ro.vendor.lcm override code (0x4173c onward) names those fields.
 *
 *   * Stock device tree (firmware workspace evidence stock-contract,
 *     read with windrv\display\tools\dtb_read.py):
 *       /lcds/<panel>/cust,dsi-lane-number     = 4
 *       /lcds/<panel>/cust,dsi-color-format    = "rgb888"
 *       /lcds/<panel>/cust,mipi_dsi_mode_lpm   = 1
 *
 *   * Vendor panel module cust_panel.ko (kernel module of the stock device):
 *       the panel's DCS init sequence lives in cm_init_cmd and the descriptor
 *       flags in common_desc. Both are still to be captured; the flags below
 *       say so instead of pretending.
 *
 * SPDX-License-Identifier: MIT
 */
#include "mtk_disp_panel.h"

static const MTK_DISP_PANEL_DESC g_Panels[] = {
    {
        /* Upstream reference panel kept for host unit test compatibility. */
        .Name              = "m100t_ft8205_jt130wuf001a01_pen_wuxga",
        .IcName            = "FT8205",
        .PanelCode         = "JT130WUF001A01",
        .Lanes             = 4,
        .ColorFormat       = MTK_DISP_COLOR_RGB888,
        .LpmEnable         = 1,
        .RefreshMilliHz    = 60060,
        .AltRefreshMilliHz = 0,
        .AltVFrontPorch    = 0,
        .Flags             = MTK_DISP_PANEL_FLAG_TIMING_FROM_LK |
                             MTK_DISP_PANEL_FLAG_PHY_RATE_PENDING,
        .Timing = {
            .Width          = 1200,
            .Height         = 1920,
            .HBackPorch     = 15,
            .HFrontPorch    = 15,
            .HSyncLen       = 8,
            .VBackPorch     = 32,
            .VFrontPorch    = 224,
            .VSyncLen       = 6,
            .PixelClockHz   = 0,
        },
        .PowerOnSequence     = NULL,
        .PowerOnSequenceLen  = 0,
        .PowerOffSequence    = NULL,
        .PowerOffSequenceLen = 0,
        .InitialCommand      = NULL,
        .InitialCommandLen   = 0,
    },
    {
        /* Xiaomi Redmi Pad (yunluo) NT36523 C-PHY 3-trio panel, vendor 0x36.
         * Exact timings from panel-xiaomi-l83-nt36523.c (90 Hz primary, 60 Hz
         * via extended DSI_VFP only; identical PHY/PLL clock). */
        .Name              = "yunluo_nt36523_36",
        .IcName            = "NT36523",
        .PanelCode         = "L83_36",
        .Lanes             = 3,
        .ColorFormat       = MTK_DISP_COLOR_RGB888,
        .LpmEnable         = 1,
        .RefreshMilliHz    = 90360,
        .AltRefreshMilliHz = 60260,
        .AltVFrontPorch    = 1042,
        .Flags             = MTK_DISP_PANEL_FLAG_TIMING_FROM_LK,
        .Timing = {
            .Width          = 1200,
            .Height         = 2000,
            .HBackPorch     = 40,
            .HFrontPorch    = 60,
            .HSyncLen       = 10,
            .VBackPorch     = 4,
            .VFrontPorch    = 26,
            .VSyncLen       = 4,
            .PixelClockHz   = 240768000,
        },
        .PowerOnSequence     = NULL,
        .PowerOnSequenceLen  = 0,
        .PowerOffSequence    = NULL,
        .PowerOffSequenceLen = 0,
        .InitialCommand      = NULL,
        .InitialCommandLen   = 0,
    },
    {
        /* Xiaomi Redmi Pad (yunluo) NT36523 C-PHY 3-trio panels, vendor 0x44b/c.
         * Both 0x44b and 0x44c share identical video timings (90 Hz / 60 Hz). */
        .Name              = "yunluo_nt36523_44",
        .IcName            = "NT36523",
        .PanelCode         = "L83_44",
        .Lanes             = 3,
        .ColorFormat       = MTK_DISP_COLOR_RGB888,
        .LpmEnable         = 1,
        .RefreshMilliHz    = 90000,
        .AltRefreshMilliHz = 59983,
        .AltVFrontPorch    = 1448,
        .Flags             = MTK_DISP_PANEL_FLAG_TIMING_FROM_LK,
        .Timing = {
            .Width          = 1200,
            .Height         = 2000,
            .HBackPorch     = 32,
            .HFrontPorch    = 32,
            .HSyncLen       = 10,
            .VBackPorch     = 10,
            .VFrontPorch    = 294,
            .VSyncLen       = 2,
            .PixelClockHz   = 264405000,
        },
        .PowerOnSequence     = NULL,
        .PowerOnSequenceLen  = 0,
        .PowerOffSequence    = NULL,
        .PowerOffSequenceLen = 0,
        .InitialCommand      = NULL,
        .InitialCommandLen   = 0,
    },
};

static const MTK_DISP_PANEL_DESC *const g_PanelList[] = {
    &g_Panels[0],
    &g_Panels[1],
    &g_Panels[2],
};

const MTK_DISP_PANEL_DESC *MtkDispGetPanelByName(_In_ PCSTR Name)
{
    if (!Name) {
        return NULL;
    }
    for (UINT32 i = 0; i < (UINT32)(sizeof(g_PanelList) / sizeof(g_PanelList[0])); ++i) {
        const MTK_DISP_PANEL_DESC *p = g_PanelList[i];
        PCSTR a = p->Name;
        PCSTR b = Name;
        while (*a && *a == *b) { ++a; ++b; }
        if (*a == 0 && *b == 0) {
            return p;
        }
    }
    return NULL;
}

const MTK_DISP_PANEL_DESC *MtkDispMatchInheritedPanel(
    UINT32 Width, UINT32 Height, UINT32 VSyncLen, UINT32 VBackPorch, UINT32 VFrontPorch,
    UINT32 *MatchedRefreshMilliHz)
{
    for (UINT32 i = 0; i < (UINT32)(sizeof(g_PanelList) / sizeof(g_PanelList[0])); ++i) {
        const MTK_DISP_PANEL_DESC *p = g_PanelList[i];
        if (p->Timing.Width != Width || p->Timing.Height != Height ||
            p->Timing.VSyncLen != VSyncLen || p->Timing.VBackPorch != VBackPorch)
            continue;
        if (p->Timing.VFrontPorch == VFrontPorch) {
            if (MatchedRefreshMilliHz)
                *MatchedRefreshMilliHz = p->RefreshMilliHz;
            return p;
        }
        if (p->AltRefreshMilliHz && p->AltVFrontPorch == VFrontPorch) {
            if (MatchedRefreshMilliHz)
                *MatchedRefreshMilliHz = p->AltRefreshMilliHz;
            return p;
        }
    }
    return NULL;
}

BOOLEAN MtkDispDescribePanelSignalForMode(
    const MTK_DISP_PANEL_DESC *Panel,
    UINT32 RefreshMilliHz,
    UINT32 VFrontPorch,
    MTK_DISP_PANEL_SIGNAL *Signal)
{
    if (!Panel || !Signal || !RefreshMilliHz || (Panel->Flags & MTK_DISP_PANEL_FLAG_PORCHES_PENDING))
        return FALSE;

    const MTK_DISP_PANEL_TIMING *timing = &Panel->Timing;
    if (!timing->Width || !timing->Height || !timing->HSyncLen || !timing->VSyncLen)
        return FALSE;

    const UINT64 totalWidth = (UINT64)timing->Width + timing->HSyncLen + timing->HBackPorch + timing->HFrontPorch;
    const UINT64 totalHeight = (UINT64)timing->Height + timing->VSyncLen + timing->VBackPorch + VFrontPorch;
    if (totalWidth > 0xffffffffu || totalHeight > 0xffffffffu / RefreshMilliHz)
        return FALSE;

    const UINT64 horizontalMilliHz = totalHeight * RefreshMilliHz;
    Signal->TotalWidth = (UINT32)totalWidth;
    Signal->TotalHeight = (UINT32)totalHeight;
    Signal->HorizontalFrequencyMilliHz = (UINT32)horizontalMilliHz;
    Signal->NominalPixelClockHz = timing->PixelClockHz ?
        (UINT64)timing->PixelClockHz :
        (totalWidth * horizontalMilliHz + 500u) / 1000u;
    return TRUE;
}

BOOLEAN MtkDispDescribePanelSignal(const MTK_DISP_PANEL_DESC *Panel, MTK_DISP_PANEL_SIGNAL *Signal)
{
    if (!Panel)
        return FALSE;
    return MtkDispDescribePanelSignalForMode(
        Panel, Panel->RefreshMilliHz, Panel->Timing.VFrontPorch, Signal);
}
