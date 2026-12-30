// SPDX-License-Identifier: MIT
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <winternl.h>
#include <initguid.h>
#include <dxgi.h>
#include <d3d11.h>
#include <d3dkmthk.h>
#include <stdio.h>
#include <string.h>
#include "mali_wddm_diag.h"
#include "pixels_vs.h"
#include "pixels_solid.h"
#include "pixels_sampled.h"
#include "pixels_fetched.h"

#define SIDE 128u
static UINT32 source[SIDE * SIDE];
static unsigned samples, coloured;

static LRESULT CALLBACK pattern_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_PAINT) {
        PAINTSTRUCT paint;
        HDC dc = BeginPaint(hwnd, &paint);
        RECT r;
        GetClientRect(hwnd, &r);
        LONG width = r.right;
        r.right = width / 2;
        SetDCBrushColor(dc, RGB(255,128,0));
        FillRect(dc, &r, (HBRUSH)GetStockObject(DC_BRUSH));
        r.left = r.right;
        r.right = width;
        SetDCBrushColor(dc, RGB(0,128,255));
        FillRect(dc, &r, (HBRUSH)GetStockObject(DC_BRUSH));
        EndPaint(hwnd, &paint);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void snapshot(D3DKMT_HANDLE adapter, const char *tag)
{
    MALI_WDDM_DISP_DIAG_INFO d = {0};
    d.Magic = MALI_WDDM_DISP_SAMPLE_MAGIC;
    d.Version = MALI_WDDM_DISP_DIAG_VERSION;
    D3DKMT_ESCAPE esc = {0};
    esc.hAdapter = adapter;
    esc.Type = D3DKMT_ESCAPE_DRIVERPRIVATE;
    esc.pPrivateDriverData = &d;
    esc.PrivateDriverDataSize = sizeof(d);
    const NTSTATUS st = D3DKMTEscape(&esc);
    if (st < 0 || d.Magic != MALI_WDDM_DISP_SAMPLE_MAGIC) {
        printf("[SCAN] %s failed st=0x%08lx\n",tag,(ULONG)st);
    } else {
        printf("[SCAN] %s vsync=%u irq=%u vis=%u hide=%x phase=%u addr=%llx L1=%08x nonblack=%u/%u bright=%u orange=%u blue=%u\n",
               tag,d.VsyncNotifiedCount,d.DsiIrqCount,d.CommittedHasPath,d.HiddenLayerMask,d.PresentPhase,
               (unsigned long long)d.CurrentPrimaryAddr,d.OvlLayerAddr[1],d.DirectNonZeroSamples,d.DirectTotalSamples,
               d.DirectSamples[2],d.DirectSamples[0],d.DirectSamples[1]);
        if (tag[0]=='P' && d.DirectTotalSamples == 80) {
            samples++;
            if (d.DirectSamples[0]>=28 && d.DirectSamples[1]>=28) coloured++;
        }
    }
    fflush(stdout);
}

static void pattern(D3DKMT_HANDLE adapter)
{
    snapshot(adapter,"Before");
    const HINSTANCE app = GetModuleHandleW(NULL);
    WNDCLASSW wc = {0};
    wc.hInstance = app;
    wc.lpfnWndProc = pattern_proc;
    wc.lpszClassName = L"YunluoScanoutProbe";
    if (!RegisterClassW(&wc)) { printf("[GDI] register error=%lu\n", GetLastError()); return; }
    int w = GetSystemMetrics(SM_CXSCREEN), h = GetSystemMetrics(SM_CYSCREEN);
    HWND hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        wc.lpszClassName, L"Yunluo colour check", WS_POPUP,0,0,w,h,NULL,NULL,app,NULL);
    if (hwnd) {
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        UpdateWindow(hwnd);
        GdiFlush();
        printf("[GDI] split orange/blue %dx%d, 3 seconds\n",w,h); fflush(stdout);
        ULONGLONG start = GetTickCount64();
        unsigned next = 350;
        while (GetTickCount64()-start < 3000) {
            MSG msg;
            while (PeekMessageW(&msg,NULL,0,0,PM_REMOVE)) {
                TranslateMessage(&msg); DispatchMessageW(&msg);
            }
            if (GetTickCount64()-start >= next) {
                snapshot(adapter,"Pattern");
                next += 450;
            }
            Sleep(20);
        }
        DestroyWindow(hwnd);
        Sleep(350);
        snapshot(adapter,"After");
    } else printf("[GDI] window error=%lu\n", GetLastError());
    UnregisterClassW(wc.lpszClassName,app);
    printf("[SCAN] two-colour matches=%u valid=%u\n",coloured,samples); fflush(stdout);
}

static int readback(ID3D11DeviceContext *ctx, ID3D11Texture2D *rt, ID3D11Texture2D *staging,
                    const char *label, UINT32 expected)
{
    ID3D11DeviceContext_OMSetRenderTargets(ctx,0,NULL,NULL);
    ID3D11DeviceContext_CopyResource(ctx,(ID3D11Resource *)staging,(ID3D11Resource *)rt);
    ID3D11DeviceContext_Flush(ctx);
    D3D11_MAPPED_SUBRESOURCE map = {0};
    HRESULT hr=ID3D11DeviceContext_Map(ctx,(ID3D11Resource *)staging,0,D3D11_MAP_READ,0,&map);
    if (FAILED(hr)) { printf("[GPU] %s map=0x%08lx\n",label,(ULONG)hr);fflush(stdout);return 0; }
    UINT good=0, nz=0, first=0;
    if (map.pData && map.RowPitch>=SIDE*4) {
        first=*(const UINT32 *)map.pData;
        for (UINT y=0;y<SIDE;++y) {
            const UINT32 *row=(const UINT32 *)((const BYTE *)map.pData+(SIZE_T)y*map.RowPitch);
            for (UINT x=0;x<SIDE;++x) {
                UINT32 want=expected?expected:source[y*SIDE+x];
                good += row[x]==want;
                nz += !!(row[x]&0xffffffu);
            }
        }
    }
    ID3D11DeviceContext_Unmap(ctx,(ID3D11Resource *)staging,0);
    printf("[GPU] %s match=%u/%u nonblack=%u first=%08x expected=%08x\n",label,good,SIDE*SIDE,nz,first,expected?expected:source[0]);fflush(stdout);
    return good==SIDE*SIDE;
}

#define TRY(label,expr) do { HRESULT h_=(expr); if (FAILED(h_)) { printf("[GPU] %s failed hr=0x%08lx\n",label,(ULONG)h_); fflush(stdout); goto done; } } while(0)
static int render(IDXGIAdapter1 *ad, BOOL shared)
{
    ID3D11Device *dev=NULL;
    ID3D11DeviceContext *ctx=NULL;
    ID3D11Texture2D *rt=NULL,*staging=NULL,*tex=NULL;
    ID3D11ShaderResourceView *srv=NULL;
    ID3D11RenderTargetView *view=NULL;
    ID3D11VertexShader *vs=NULL;
    ID3D11PixelShader *ps[3]={NULL,NULL,NULL};
    ID3D11SamplerState *sampler=NULL;
    ID3D11RasterizerState *rs=NULL;
    D3D_FEATURE_LEVEL level, levels[]={D3D_FEATURE_LEVEL_10_1,D3D_FEATURE_LEVEL_10_0};
    D3D11_TEXTURE2D_DESC desc={0};
    D3D11_SAMPLER_DESC sd={0};
    D3D11_RASTERIZER_DESC rd={0};
    D3D11_SUBRESOURCE_DATA init={source,SIDE*4,0};
    D3D11_VIEWPORT vp={0,0,SIDE,SIDE,0,1};
    const float red[]={1,0,0,1},black[]={0,0,0,1};
    const char *labels[]={"draw-solid","draw-SAMPLE-t0-s1","draw-SAMPLE_I"};
    int result=0;
    printf("[GPU] target=%s\n",shared?"shared BGRA":"private BGRA");fflush(stdout);
    TRY("device",D3D11CreateDevice((IDXGIAdapter *)ad,D3D_DRIVER_TYPE_UNKNOWN,NULL,D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        levels,ARRAYSIZE(levels),D3D11_SDK_VERSION,&dev,&level,&ctx));
    if (!GetModuleHandleW(L"yunluo_mali_umd.dll")) {puts("[GPU] native UMD absent");goto done;}
    desc.Width=desc.Height=SIDE;desc.MipLevels=desc.ArraySize=desc.SampleDesc.Count=1;
    desc.Format=DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.BindFlags=D3D11_BIND_RENDER_TARGET|D3D11_BIND_SHADER_RESOURCE;
    desc.MiscFlags=shared?D3D11_RESOURCE_MISC_SHARED:0;
    TRY("RT",ID3D11Device_CreateTexture2D(dev,&desc,NULL,&rt));
    TRY("RTV",ID3D11Device_CreateRenderTargetView(dev,(ID3D11Resource *)rt,NULL,&view));
    desc.Usage=D3D11_USAGE_STAGING;desc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;desc.BindFlags=0;desc.MiscFlags=0;
    TRY("staging",ID3D11Device_CreateTexture2D(dev,&desc,NULL,&staging));
    ID3D11DeviceContext_ClearRenderTargetView(ctx,view,red);
    result+=readback(ctx,rt,staging,"clear-red",0xffff0000u);
    for (UINT y=0;y<SIDE;y++) for (UINT x=0;x<SIDE;x++)
        source[y*SIDE+x]=y<SIDE/2 ? (x<SIDE/2?0xff0080ffu:0xffff8000u) : (x<SIDE/2?0xff00ffffu:0xffff00ffu);
    desc.Usage=D3D11_USAGE_DEFAULT;desc.CPUAccessFlags=0;desc.BindFlags=D3D11_BIND_SHADER_RESOURCE;
    TRY("texture",ID3D11Device_CreateTexture2D(dev,&desc,&init,&tex));
    TRY("SRV",ID3D11Device_CreateShaderResourceView(dev,(ID3D11Resource *)tex,NULL,&srv));
    sd.Filter=D3D11_FILTER_MIN_MAG_MIP_POINT;sd.AddressU=sd.AddressV=sd.AddressW=D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.ComparisonFunc=D3D11_COMPARISON_NEVER;sd.MaxAnisotropy=1;sd.MaxLOD=D3D11_FLOAT32_MAX;
    TRY("sampler",ID3D11Device_CreateSamplerState(dev,&sd,&sampler));
    rd.FillMode=D3D11_FILL_SOLID;rd.CullMode=D3D11_CULL_NONE;rd.DepthClipEnable=TRUE;
    TRY("raster",ID3D11Device_CreateRasterizerState(dev,&rd,&rs));
    TRY("VS",ID3D11Device_CreateVertexShader(dev,pixel_vs,sizeof pixel_vs,NULL,&vs));
    TRY("solid",ID3D11Device_CreatePixelShader(dev,pixel_solid,sizeof pixel_solid,NULL,&ps[0]));
    TRY("sampled",ID3D11Device_CreatePixelShader(dev,pixel_sampled,sizeof pixel_sampled,NULL,&ps[1]));
    TRY("fetched",ID3D11Device_CreatePixelShader(dev,pixel_fetched,sizeof pixel_fetched,NULL,&ps[2]));
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx,D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_RSSetState(ctx,rs);
    ID3D11DeviceContext_RSSetViewports(ctx,1,&vp);
    ID3D11DeviceContext_VSSetShader(ctx,vs,NULL,0);
    ID3D11DeviceContext_PSSetShaderResources(ctx,0,1,&srv);
    ID3D11DeviceContext_PSSetSamplers(ctx,1,1,&sampler);
    for (UINT i=0;i<3;++i) {
        ID3D11DeviceContext_OMSetRenderTargets(ctx,1,&view,NULL);
        ID3D11DeviceContext_ClearRenderTargetView(ctx,view,black);
        ID3D11DeviceContext_PSSetShader(ctx,ps[i],NULL,0);
        ID3D11DeviceContext_Draw(ctx,3,0);
        result+=readback(ctx,rt,staging,labels[i],i==0?0xff00ff00u:0);
    }
done:
    if(ctx) ID3D11DeviceContext_ClearState(ctx);
    for(UINT i=0;i<3;++i) if(ps[i]) ID3D11PixelShader_Release(ps[i]);
    if(vs) ID3D11VertexShader_Release(vs);
    if(rs) ID3D11RasterizerState_Release(rs);
    if(sampler) ID3D11SamplerState_Release(sampler);
    if(srv) ID3D11ShaderResourceView_Release(srv);
    if(view) ID3D11RenderTargetView_Release(view);
    if(tex) ID3D11Texture2D_Release(tex);
    if(staging) ID3D11Texture2D_Release(staging);
    if(rt) ID3D11Texture2D_Release(rt);
    if(ctx) ID3D11DeviceContext_Release(ctx);
    if(dev) ID3D11Device_Release(dev);
    return result;
}

int main(void)
{
    SetProcessDPIAware();
    IDXGIFactory1 *factory=NULL;
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1,(void **)&factory))) return 2;
    int ret=3;
    for (UINT i=0;i<16;++i) {
        IDXGIAdapter1 *ad=NULL;
        if (FAILED(IDXGIFactory1_EnumAdapters1(factory,i,&ad))) break;
        DXGI_ADAPTER_DESC1 desc={0};
        if (FAILED(IDXGIAdapter1_GetDesc1(ad,&desc)) || (desc.Flags&DXGI_ADAPTER_FLAG_SOFTWARE) ||
            !wcsstr(desc.Description,L"yunluo Mali-G57 MC2")) {IDXGIAdapter1_Release(ad);continue;}
        D3DKMT_OPENADAPTERFROMLUID open={0};open.AdapterLuid=desc.AdapterLuid;
        printf("[GPU] native adapter %ls luid=%08lx:%08lx\n",desc.Description,(ULONG)desc.AdapterLuid.HighPart,desc.AdapterLuid.LowPart); fflush(stdout);
        if (D3DKMTOpenAdapterFromLuid(&open)>=0) {
            pattern(open.hAdapter);
            D3DKMT_CLOSEADAPTER close={open.hAdapter};D3DKMTCloseAdapter(&close);
        } else puts("[SCAN] adapter open failed");
        int priv=render(ad,FALSE), shared=render(ad,TRUE);
        printf("[RESULT] D3D11 private=%d/4 shared=%d/4 scan=%u/%u\n",priv,shared,coloured,samples);
        ret=priv!=4?4:shared!=4?5:!samples?6:!coloured?7:0;
        IDXGIAdapter1_Release(ad);break;
    }
    IDXGIFactory1_Release(factory);return ret;
}
