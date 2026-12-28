// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native ARM64 PE status window. No PowerShell, WMI, keyboard or UFS required.
#define WIN32_LEAN_AND_MEAN
#define UNICODE
#include <windows.h>
#include <cfgmgr32.h>

#define HWKEY L"SYSTEM\\CurrentControlSet\\Enum\\ACPI\\ROTH0001"
static WCHAR lines[5][192];
static HFONT font;
static int cell, width, collapsed;
static HANDLE logFile;
static unsigned samples;
static BYTE coreInfo[16384];

static DWORD number(HKEY k, const WCHAR *name) {
    DWORD n = 0, cb = sizeof(n);
    if (k && RegGetValueW(k, NULL, name, RRF_RT_REG_DWORD, NULL, &n, &cb) == ERROR_SUCCESS) return n;
    return 0;
}

static unsigned onlineCores(void) {
    DWORD bytes = sizeof(coreInfo), offset = 0;
    unsigned count = 0;
    if (!GetLogicalProcessorInformationEx(RelationProcessorCore,
        (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)coreInfo, &bytes)) return 0;
    while (offset + 8 <= bytes) {
        PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX p = (void *)(coreInfo + offset);
        if (p->Size < 8 || p->Size > bytes-offset) return 0;
        if (p->Relationship == RelationProcessorCore) ++count;
        offset += p->Size;
    }
    return count;
}

static void snapshot(void) {
    HKEY root = NULL, key = NULL;
    WCHAR instance[64], path[140];
    DWORD length = ARRAYSIZE(instance), flags = 0, problem = 0, written;
    DEVINST dev;
    int present = 0, located = 0;
    MEMORYSTATUSEX mem = {sizeof(mem)};
    GlobalMemoryStatusEx(&mem);
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, HWKEY, 0, KEY_READ, &root) == ERROR_SUCCESS) {
        if (RegEnumKeyExW(root, 0, instance, &length, NULL, NULL, NULL, NULL) == ERROR_SUCCESS) {
            present = 1;
            wsprintfW(path, L"ACPI\\ROTH0001\\%s", instance);
            located = CM_Locate_DevNodeW(&dev, path, CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS &&
                      CM_Get_DevNode_Status(&flags, &problem, dev, 0) == CR_SUCCESS;
            wsprintfW(path, L"%s\\Device Parameters", instance);
            RegOpenKeyExW(root, path, 0, KEY_READ, &key);
        }
        RegCloseKey(root);
    }
    const WCHAR *state = !present ? L"NO ACPI" : !located ? L"WAIT PNP" :
        problem ? L"PNP ERROR" : !(flags & DN_STARTED) ? L"STOPPED" :
        number(key,L"CoreReady") ? L"READY" : L"STARTING";
    wsprintfW(lines[0], L"ROTHKO    CPU online: %u    Cores: %u    GT9916: %s",
        GetActiveProcessorCount(ALL_PROCESSOR_GROUPS), onlineCores(), state);
    wsprintfW(lines[1], L"RAM: %u MiB    Uptime: %us    PnP problem: %u",
        (unsigned)(mem.ullTotalPhys >> 20), (unsigned)(GetTickCount64()/1000), problem);
    if (key && RegQueryValueExW(key,L"StartStatus",NULL,NULL,NULL,NULL)==ERROR_SUCCESS) {
        wsprintfW(lines[2], L"Start: %08X    Pins: %u    Core error: %d    ACK: %02X",
            number(key,L"StartStatus"), number(key,L"PinsReady"), (int)number(key,L"LastCoreError"), number(key,L"LastAck"));
        wsprintfW(lines[3], L"Frames: %u    HID: %u    Contacts: %u    Errors: %u",
            number(key,L"ValidFrames"), number(key,L"InputReports"), number(key,L"LastPointCount"), number(key,L"PollErrors"));
        wsprintfW(lines[4], L"Config: %08X    SPI errors: %u    Restarts: %u",
            number(key,L"ConfigId"), number(key,L"IoErrors"), number(key,L"Restarts"));
    } else {
        lstrcpyW(lines[2], L"Waiting for driver diagnostics.  Tap to collapse.");
        lstrcpyW(lines[3], L"X:\\RothkoDiag\\install.log");
        lines[4][0] = 0;
    }
    if (key) RegCloseKey(key);
    if (logFile != INVALID_HANDLE_VALUE && samples++ < 300) {
        for (int i = 0; i < 5; ++i) {
            WriteFile(logFile,lines[i],(DWORD)lstrlenW(lines[i])*2,&written,NULL);
            WriteFile(logFile,L"\r\n",4,&written,NULL);
        }
        FlushFileBuffers(logFile);
    }
}

static LRESULT CALLBACK Window(HWND w, UINT msg, WPARAM a, LPARAM b) {
    switch (msg) {
    case WM_TIMER:
        snapshot(); InvalidateRect(w,NULL,FALSE); return 0;
    case WM_LBUTTONUP:
        collapsed = !collapsed;
        SetWindowPos(w, HWND_TOPMOST,0,0,width,cell*(collapsed ? 1 : 5)+12,SWP_NOMOVE|SWP_NOACTIVATE);
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT paint;
        HDC dc = BeginPaint(w,&paint);
        FillRect(dc,&paint.rcPaint,(HBRUSH)GetStockObject(BLACK_BRUSH));
        HFONT previous = SelectObject(dc,font);
        SetBkMode(dc,TRANSPARENT);
        SetTextColor(dc,RGB(255,255,255));
        for (int i = 0; i < (collapsed ? 1 : 5); ++i)
            TextOutW(dc,12,6+i*cell,lines[i],lstrlenW(lines[i]));
        SelectObject(dc,previous);
        EndPaint(w,&paint); return 0;
    }
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(w,msg,a,b);
}

void Entry(void) {
    static WNDCLASSW wc;
    MSG msg;
    DWORD written;
    HANDLE singleton = CreateMutexW(NULL,FALSE,L"Local\\RothkoPeMonitor");
    if (!singleton || GetLastError()==ERROR_ALREADY_EXISTS) ExitProcess(0);
    CreateDirectoryW(L"X:\\RothkoDiag",NULL);
    logFile = CreateFileW(L"X:\\RothkoDiag\\status.txt",GENERIC_WRITE,FILE_SHARE_READ,NULL,CREATE_ALWAYS,0,NULL);
    if (logFile != INVALID_HANDLE_VALUE) WriteFile(logFile,L"\xFEFF",2,&written,NULL);
    SetProcessDPIAware();
    width = GetSystemMetrics(SM_CXSCREEN);
    cell = width/25;
    if (cell < 18) cell = 18;
    if (cell > 50) cell = 50;
    font = CreateFontW(-cell*3/4,0,0,0,FW_NORMAL,FALSE,FALSE,FALSE,DEFAULT_CHARSET,
                       0,0,CLEARTYPE_QUALITY,DEFAULT_PITCH,L"Segoe UI");
    wc.lpfnWndProc = Window; wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"RothkoPeMonitor"; wc.hCursor = LoadCursorW(NULL,IDC_ARROW);
    if (!RegisterClassW(&wc)) ExitProcess(2);
    snapshot();
    HWND w = CreateWindowExW(WS_EX_TOPMOST|WS_EX_TOOLWINDOW|WS_EX_NOACTIVATE,wc.lpszClassName,
        L"Rothko diagnostics",WS_POPUP,0,GetSystemMetrics(SM_CYSCREEN)-cell*7-12,
        width,cell*5+12,NULL,NULL,wc.hInstance,NULL);
    if (!w) ExitProcess(3);
    ShowWindow(w,SW_SHOWNOACTIVATE);
    SetTimer(w,1,2000,NULL);
    while (GetMessageW(&msg,NULL,0,0)>0) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    if (logFile!=INVALID_HANDLE_VALUE) CloseHandle(logFile);
    DeleteObject(font);
    ExitProcess(0);
}
