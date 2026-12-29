// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native ARM64 PE status window. Polls CPU, memory, touch, UFS and PnP every 2s.
#define WIN32_LEAN_AND_MEAN
#define UNICODE
#include <windows.h>
#include <winsvc.h>
#include <cfgmgr32.h>

#define HW_TOUCH L"SYSTEM\\CurrentControlSet\\Enum\\ACPI\\ROTH0001"
#define HW_UFS   L"SYSTEM\\CurrentControlSet\\Enum\\ACPI\\MTKU0001"
#define KLOG_PATH L"X:\\RothkoDrv\\ufs-klog.txt"
#define NLINES 12
#define LOGBUF 256

typedef struct {
    int present, instances, located;
    DWORD flags, problem, config_flags;
    WCHAR instance[64];
    WCHAR full_path[64];
} DEV_INFO;

static WCHAR lines[NLINES][LOGBUF];
static WCHAR raw_ufs[512];
static HFONT font;
static int cell, width, collapsed;
static HANDLE logFile;
static unsigned samples;
static BYTE coreInfo[16384];

static DWORD number(HKEY k, const WCHAR *name, DWORD *out) {
    DWORD n = 0, cb = sizeof(n);
    if (k && RegGetValueW(k, NULL, name, RRF_RT_REG_DWORD, NULL, &n, &cb) == ERROR_SUCCESS) {
        if (out) *out = n;
        return 1;
    }
    if (out) *out = 0;
    return 0;
}

static unsigned physicalCores(void) {
    DWORD bytes = sizeof(coreInfo), offset = 0;
    unsigned count = 0;
    if (!GetLogicalProcessorInformationEx(RelationProcessorCore,
        (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)coreInfo, &bytes)) return 0;
    while (offset + 8 <= bytes) {
        PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX p = (void *)(coreInfo + offset);
        if (p->Size < 8 || p->Size > bytes - offset) return 0;
        if (p->Relationship == RelationProcessorCore) ++count;
        offset += p->Size;
    }
    return count;
}

static const WCHAR *serviceStateName(DWORD state) {
    switch (state) {
    case SERVICE_STOPPED: return L"STOPPED";
    case SERVICE_START_PENDING: return L"STARTING";
    case SERVICE_STOP_PENDING: return L"STOPPING";
    case SERVICE_RUNNING: return L"RUNNING";
    case SERVICE_CONTINUE_PENDING: return L"CONT_PEND";
    case SERVICE_PAUSE_PENDING: return L"PAUSE_PEND";
    case SERVICE_PAUSED: return L"PAUSED";
    case 0xFFFFFFFEu: return L"NOT_FOUND";
    case 0xFFFFFFFFu: return L"SCM_FAIL";
    default: return L"UNKNOWN";
    }
}

static DWORD serviceState(const WCHAR *name, DWORD *exit_code) {
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (!scm) return 0xFFFFFFFFu;
    SC_HANDLE svc = OpenServiceW(scm, name, SERVICE_QUERY_STATUS);
    if (!svc) { CloseServiceHandle(scm); return 0xFFFFFFFEu; }
    SERVICE_STATUS ss;
    BOOL ok = QueryServiceStatus(svc, &ss);
    DWORD st = ok ? ss.dwCurrentState : 0xFFFFFFFDu;
    if (exit_code) *exit_code = ok ? ss.dwWin32ExitCode : 0;
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return st;
}

static void probeDevice(const WCHAR *hwkey, const WCHAR *id, DEV_INFO *d) {
    HKEY root = NULL;
    DWORD subkeys = 0, maxsub = 64, i;
    WCHAR name[64], path[160];

    d->present = 0; d->instances = 0; d->located = 0;
    d->flags = 0; d->problem = 0; d->config_flags = 0;
    d->instance[0] = 0; d->full_path[0] = 0;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, hwkey, 0, KEY_READ, &root) != ERROR_SUCCESS) return;
    RegQueryInfoKeyW(root, NULL, NULL, NULL, &subkeys, &maxsub, NULL, NULL, NULL, NULL, NULL, NULL);
    for (i = 0; i < subkeys; ++i) {
        DWORD len = ARRAYSIZE(name);
        if (RegEnumKeyExW(root, i, name, &len, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) continue;
        if (name[0] < L'0' || name[0] > L'9') continue;
        if (!d->instances) {
            lstrcpynW(d->instance, name, ARRAYSIZE(d->instance));
            wsprintfW(d->full_path, L"ACPI\\%s\\%s", id, name);
        }
        ++d->instances;
    }
    if (d->instances) {
        DEVINST dev;
        DWORD cf = 0, len = sizeof(cf);
        d->present = 1;
        if (CM_Locate_DevNodeW(&dev, d->full_path, CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS &&
            CM_Get_DevNode_Status(&d->flags, &d->problem, dev, 0) == CR_SUCCESS) {
            d->located = 1;
        }
        wsprintfW(path, L"%s\\%s", d->instance, L"ConfigFlags");
        RegGetValueW(root, path, NULL, RRF_RT_REG_DWORD, NULL, &cf, &len);
        d->config_flags = cf;
    }
    RegCloseKey(root);
}

static const WCHAR *pnpName(const DEV_INFO *d) {
    if (!d->present) return L"NO_ACPI";
    if (!d->located) return L"WAIT_PNP";
    if (d->problem) return L"PROBLEM";
    if (!(d->flags & DN_STARTED)) return L"STOPPED";
    return L"STARTED";
}

static void openDeviceParams(const WCHAR *hwkey, const DEV_INFO *d, HKEY *out) {
    WCHAR path[200];
    *out = NULL;
    if (!d->present) return;
    wsprintfW(path, L"%s\\%s\\Device Parameters", hwkey, d->instance);
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, path, 0, KEY_READ, out) != ERROR_SUCCESS) *out = NULL;
}

static int aLen(const char *s) {
    int n = 0;
    while (s[n]) ++n;
    return n;
}

static int readLastAsciiLine(const WCHAR *path, char *out, int cap) {
    HANDLE h;
    LARGE_INTEGER size, pos;
    static char buf[4096];
    DWORD got = 0;
    int start = -1, end = -1, i, n;

    out[0] = 0;
    h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    if (!GetFileSizeEx(h, &size) || size.QuadPart <= 0) { CloseHandle(h); return 0; }
    pos.QuadPart = size.QuadPart > (LONGLONG)sizeof(buf) ? size.QuadPart - (LONGLONG)sizeof(buf) : 0;
    if (!SetFilePointerEx(h, pos, NULL, FILE_BEGIN) || !ReadFile(h, buf, sizeof(buf), &got, NULL)) {
        CloseHandle(h); return 0;
    }
    CloseHandle(h);
    if (!got) return 0;
    for (i = (int)got - 1; i >= 0 && (buf[i] == '\n' || buf[i] == '\r'); --i) {}
    end = i + 1;
    for (i = end - 1; i >= 0; --i) {
        if (buf[i] == '\n') { start = i + 1; break; }
    }
    if (start < 0) start = 0;
    if (end <= start) return 0;
    n = end - start;
    if (n >= cap) n = cap - 1;
    for (i = 0; i < n; ++i) out[i] = buf[start + i];
    out[n] = 0;
    return n;
}

static void asciiToWide(const char *s, WCHAR *dst, int cap) {
    int i = 0;
    while (s[i] && i < cap - 1) { dst[i] = (WCHAR)(unsigned char)s[i]; ++i; }
    dst[i] = 0;
}

static void klogToken(const char *line, const char *key, WCHAR *dst, int cap) {
    int klen = aLen(key);
    const char *p = line;
    while (*p) {
        int i = 0;
        while (key[i] && p[i] == key[i]) ++i;
        if (i == klen && (p == line || p[-1] == ' ')) {
            p += klen;
            i = 0;
            while (*p && *p != ' ' && *p != '\r' && *p != '\n' && i < cap - 1) {
                dst[i++] = (WCHAR)(unsigned char)*p++;
            }
            dst[i] = 0;
            if (i) return;
        }
        while (*p && *p != ' ' && *p != '\r' && *p != '\n') ++p;
        if (*p == ' ') ++p;
    }
    dst[0] = L'?'; dst[1] = 0;
}

static void snapshot(void) {
    DEV_INFO touch, ufs;
    HKEY touchKey = NULL;
    DWORD touchSvcState, ufsSvcState;
    DWORD tf = 0, ts = 0, tpin = 0, tpid = 0, tcfg = 0, tack = 0, tready = 0;
    DWORD tcerr = 0, tpts = 0, thid = 0, tperr = 0, tto = 0, trst = 0, tio = 0;
    DWORD g4c0 = 0, g4d0 = 0, g100 = 0;
    DWORD diskFree = 0, diskTotal = 0;
    ULARGE_INTEGER fr, tot;
    MEMORYSTATUSEX mem = { sizeof(mem) };
    SYSTEM_INFO si;
    DWORD_PTR pMask = 0, sMask = 0;
    static char kline[512];
    int haveTouchKey = 0, haveKlog = 0;
    const WCHAR *pTouch;
    unsigned uptime = (unsigned)(GetTickCount64() / 1000);
    DWORD active = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    DWORD groups = GetActiveProcessorGroupCount();
    DWORD g0 = GetActiveProcessorCount(0);
    static WCHAR tk_tick[24], tk_sc[24], tk_fin[24], tk_rd[24], tk_wr[24], tk_ok[24], tk_err[24], tk_iq[24];
    static WCHAR tk_hce[24], tk_hcs[24], tk_op[24], tk_tag[24], tk_lba[24], tk_len[24], tk_ocs[24];
    static WCHAR tk_resp[24], tk_scsi[24], tk_st[24], tk_guard[24], tk_rst[24], tk_cap[32], tk_blks[32];
    static WCHAR tk_sgln[24], tk_sglmax[24], tk_sglfail[24], tk_mapfail[24], tk_busy[24], tk_id[32];

    GlobalMemoryStatusEx(&mem);
    GetNativeSystemInfo(&si);
    GetProcessAffinityMask(GetCurrentProcess(), &pMask, &sMask);
    if (GetDiskFreeSpaceExW(L"X:\\", &fr, &tot, NULL)) {
        diskFree = (DWORD)(fr.QuadPart >> 20);
        diskTotal = (DWORD)(tot.QuadPart >> 20);
    }

    probeDevice(HW_TOUCH, L"ROTH0001", &touch);
    probeDevice(HW_UFS, L"MTKU0001", &ufs);
    openDeviceParams(HW_TOUCH, &touch, &touchKey);
    if (touchKey) {
        haveTouchKey = 1;
        number(touchKey, L"StartStatus", &ts);
        number(touchKey, L"PinsReady", &tpin);
        number(touchKey, L"ProductId", &tpid);
        number(touchKey, L"ConfigId", &tcfg);
        number(touchKey, L"LastAck", &tack);
        number(touchKey, L"CoreReady", &tready);
        number(touchKey, L"LastCoreError", &tcerr);
        number(touchKey, L"ValidFrames", &tf);
        number(touchKey, L"InputReports", &thid);
        number(touchKey, L"LastPointCount", &tpts);
        number(touchKey, L"PollErrors", &tperr);
        number(touchKey, L"Timeouts", &tto);
        number(touchKey, L"Restarts", &trst);
        number(touchKey, L"IoErrors", &tio);
        number(touchKey, L"Gpio4C0", &g4c0);
        number(touchKey, L"Gpio4D0", &g4d0);
        number(touchKey, L"Gpio100", &g100);
        RegCloseKey(touchKey);
    }

    touchSvcState = serviceState(L"RothkoTouch", NULL);
    ufsSvcState = serviceState(L"mtkufs", NULL);

    haveKlog = readLastAsciiLine(KLOG_PATH, kline, sizeof(kline));
    if (haveKlog) {
        klogToken(kline, "tick=", tk_tick, 24); klogToken(kline, "sc=", tk_sc, 24);
        klogToken(kline, "fin=", tk_fin, 24); klogToken(kline, "rd=", tk_rd, 24);
        klogToken(kline, "wr=", tk_wr, 24); klogToken(kline, "ok=", tk_ok, 24);
        klogToken(kline, "err=", tk_err, 24); klogToken(kline, "iq=", tk_iq, 24);
        klogToken(kline, "hce=", tk_hce, 24); klogToken(kline, "hcs=", tk_hcs, 24);
        klogToken(kline, "op=", tk_op, 24); klogToken(kline, "tag=", tk_tag, 24);
        klogToken(kline, "lba=", tk_lba, 24); klogToken(kline, "len=", tk_len, 24);
        klogToken(kline, "last_ocs=", tk_ocs, 24); klogToken(kline, "last_resp=", tk_resp, 24);
        klogToken(kline, "last_scsi=", tk_scsi, 24); klogToken(kline, "last_st=", tk_st, 24);
        klogToken(kline, "guard=", tk_guard, 24); klogToken(kline, "rst=", tk_rst, 24);
        klogToken(kline, "cap=", tk_cap, 32); klogToken(kline, "blks=", tk_blks, 32);
        klogToken(kline, "sgl_n=", tk_sgln, 24); klogToken(kline, "sgl_max=", tk_sglmax, 24);
        klogToken(kline, "sgl_fail=", tk_sglfail, 24); klogToken(kline, "map_fail=", tk_mapfail, 24);
        klogToken(kline, "busy=", tk_busy, 24); klogToken(kline, "id=", tk_id, 32);
        asciiToWide(kline, raw_ufs, 512);
    } else {
        wsprintfW(raw_ufs, L"(no UFS klog yet at %s)", KLOG_PATH);
        lstrcpyW(tk_tick, L"?"); lstrcpyW(tk_sc, L"?"); lstrcpyW(tk_fin, L"?");
        lstrcpyW(tk_rd, L"?"); lstrcpyW(tk_wr, L"?"); lstrcpyW(tk_ok, L"?");
        lstrcpyW(tk_err, L"?"); lstrcpyW(tk_iq, L"?"); lstrcpyW(tk_hce, L"?");
        lstrcpyW(tk_hcs, L"?"); lstrcpyW(tk_op, L"?"); lstrcpyW(tk_tag, L"?");
        lstrcpyW(tk_lba, L"?"); lstrcpyW(tk_len, L"?"); lstrcpyW(tk_ocs, L"?");
        lstrcpyW(tk_resp, L"?"); lstrcpyW(tk_scsi, L"?"); lstrcpyW(tk_st, L"?");
        lstrcpyW(tk_guard, L"?"); lstrcpyW(tk_rst, L"?"); lstrcpyW(tk_cap, L"?");
        lstrcpyW(tk_blks, L"?"); lstrcpyW(tk_sgln, L"?"); lstrcpyW(tk_sglmax, L"?");
        lstrcpyW(tk_sglfail, L"?"); lstrcpyW(tk_mapfail, L"?"); lstrcpyW(tk_busy, L"?");
        lstrcpyW(tk_id, L"?");
    }
    pTouch = touchKey ? L"READY" : L"WAIT";

    wsprintfW(lines[0], L"ROTHKO DIAG  sample=%u  t=%us  status.txt polling every 2s", samples + 1, uptime);
    wsprintfW(lines[1], L"CPU online=%u physCores=%u groups=%u g0=%u sysinfo=%u  uptime=%us",
        active, physicalCores(), groups, g0, (unsigned)si.dwNumberOfProcessors, uptime);
    wsprintfW(lines[2], L"RAM total=%uMiB free=%uMiB  X: free=%uMiB total=%uMiB  aff=%08X%08X/%08X%08X",
        (unsigned)(mem.ullTotalPhys >> 20), (unsigned)(mem.ullAvailPhys >> 20),
        diskFree, diskTotal, (DWORD)(pMask >> 32), (DWORD)pMask,
        (DWORD)(sMask >> 32), (DWORD)sMask);
    wsprintfW(lines[3], L"TOUCH ACPI\\ROTH0001 present=%d inst=%u pnp=%s flags=%08X prob=%u cfg=%08X",
        touch.present, touch.instances, pnpName(&touch), touch.flags, touch.problem, touch.config_flags);
    wsprintfW(lines[4], L"TOUCH svc=%s(%u) key=%s StartStatus=%08X Pins=%u ProductId=%u Config=%08X ACK=%02X CoreReady=%u CoreErr=%d",
        serviceStateName(touchSvcState), touchSvcState, pTouch, ts, tpin, tpid, tcfg, tack, tready, (int)tcerr);
    if (haveTouchKey) {
        wsprintfW(lines[5], L"TOUCH frames=%u HID=%u pts=%u pollErr=%u timeouts=%u restarts=%u ioErr=%u",
            tf, thid, tpts, tperr, tto, trst, tio);
        wsprintfW(lines[6], L"TOUCH GPIO 4C0=%08X 4D0=%08X 100=%08X mode=%u/%03X/out=%u",
            g4c0, g4d0, g100, (g4c0 >> 28) & 0xF, g4d0 & 0xFFF, g100 & 8);
    } else {
        lstrcpyW(lines[5], L"TOUCH waiting for Device Parameters (driver not started yet)");
        lstrcpyW(lines[6], L"TOUCH log: X:\\RothkoDiag\\touch.txt / touch_reg.txt / install.log");
    }
    wsprintfW(lines[7], L"UFS ACPI\\MTKU0001 present=%d inst=%u pnp=%s flags=%08X prob=%u cfg=%08X svc=%s(%u)",
        ufs.present, ufs.instances, pnpName(&ufs), ufs.flags, ufs.problem, ufs.config_flags,
        serviceStateName(ufsSvcState), ufsSvcState);
    wsprintfW(lines[8], L"UFS flow tick=%s sc=%s fin=%s rd=%s wr=%s ok=%s err=%s iq=%s hce=%s hcs=%s",
        tk_tick, tk_sc, tk_fin, tk_rd, tk_wr, tk_ok, tk_err, tk_iq, tk_hce, tk_hcs);
    wsprintfW(lines[9], L"UFS last op=%s tag=%s lba=%s len=%s ocs=%s resp=%s scsi=%s st=%s guard=%s rst=%s",
        tk_op, tk_tag, tk_lba, tk_len, tk_ocs, tk_resp, tk_scsi, tk_st, tk_guard, tk_rst);
    wsprintfW(lines[10], L"UFS cap=%s blks=%s sgl_n=%s sgl_max=%s sgl_fail=%s map_fail=%s busy=%s id=%s",
        tk_cap, tk_blks, tk_sgln, tk_sglmax, tk_sglfail, tk_mapfail, tk_busy, tk_id);
    lstrcpyW(lines[11], L"LOGS: X:\\RothkoDiag\\install.log touch.txt ufs.txt problems.txt services.txt ufs-klog.txt setupapi.dev.log");

    if (haveKlog) (void)CopyFileW(KLOG_PATH, L"X:\\RothkoDiag\\ufs-klog.txt", FALSE);

    if (logFile != INVALID_HANDLE_VALUE && samples < 900) {
        WCHAR hdr[96], crlf[2] = { 13, 10 };
        DWORD written;
        wsprintfW(hdr, L"--- sample %u t=%us ---", samples + 1, uptime);
        WriteFile(logFile, hdr, (DWORD)lstrlenW(hdr) * 2, &written, NULL);
        WriteFile(logFile, crlf, 4, &written, NULL);
        for (int i = 0; i < NLINES; ++i) {
            WriteFile(logFile, lines[i], (DWORD)lstrlenW(lines[i]) * 2, &written, NULL);
            WriteFile(logFile, crlf, 4, &written, NULL);
        }
        WriteFile(logFile, L"UFS_RAW ", 16, &written, NULL);
        WriteFile(logFile, raw_ufs, (DWORD)lstrlenW(raw_ufs) * 2, &written, NULL);
        WriteFile(logFile, crlf, 4, &written, NULL);
        FlushFileBuffers(logFile);
    }
    ++samples;
}

static LRESULT CALLBACK Window(HWND w, UINT msg, WPARAM a, LPARAM b) {
    switch (msg) {
    case WM_TIMER:
        snapshot();
        InvalidateRect(w, NULL, FALSE);
        return 0;
    case WM_LBUTTONUP:
        collapsed = !collapsed;
        SetWindowPos(w, HWND_TOPMOST, 0, 0, width, cell * (collapsed ? 1 : NLINES) + 12,
                     SWP_NOMOVE | SWP_NOACTIVATE);
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT paint;
        HDC dc = BeginPaint(w, &paint);
        FillRect(dc, &paint.rcPaint, (HBRUSH)GetStockObject(BLACK_BRUSH));
        HFONT previous = SelectObject(dc, font);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(255, 255, 255));
        for (int i = 0; i < (collapsed ? 1 : NLINES); ++i)
            TextOutW(dc, 10, 6 + i * cell, lines[i], lstrlenW(lines[i]));
        SelectObject(dc, previous);
        EndPaint(w, &paint);
        return 0;
    }
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(w, msg, a, b);
}

void Entry(void) {
    static WNDCLASSW wc;
    MSG msg;
    DWORD written;
    HANDLE singleton = CreateMutexW(NULL, FALSE, L"Local\\RothkoPeMonitor");
    if (!singleton || GetLastError() == ERROR_ALREADY_EXISTS) ExitProcess(0);
    CreateDirectoryW(L"X:\\RothkoDiag", NULL);
    logFile = CreateFileW(L"X:\\RothkoDiag\\status.txt", GENERIC_WRITE, FILE_SHARE_READ,
                          NULL, CREATE_ALWAYS, 0, NULL);
    if (logFile != INVALID_HANDLE_VALUE) WriteFile(logFile, L"\xFEFF", 2, &written, NULL);
    SetProcessDPIAware();
    width = GetSystemMetrics(SM_CXSCREEN);
    cell = width / 78;
    if (cell < 13) cell = 13;
    if (cell > 26) cell = 26;
    font = CreateFontW(-cell, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                       0, 0, CLEARTYPE_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas");
    wc.lpfnWndProc = Window;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"RothkoPeMonitor";
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    if (!RegisterClassW(&wc)) ExitProcess(2);
    snapshot();
    HWND w = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        wc.lpszClassName, L"Rothko diagnostics", WS_POPUP, 0,
        GetSystemMetrics(SM_CYSCREEN) - cell * NLINES - 20,
        width, cell * NLINES + 12, NULL, NULL, wc.hInstance, NULL);
    if (!w) ExitProcess(3);
    ShowWindow(w, SW_SHOWNOACTIVATE);
    SetTimer(w, 1, 2000, NULL);
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (logFile != INVALID_HANDLE_VALUE) CloseHandle(logFile);
    DeleteObject(font);
    ExitProcess(0);
}
