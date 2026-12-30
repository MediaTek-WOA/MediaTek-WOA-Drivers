/*
 * Xiaomi yuechu (Civi 3) OLED Brightness CLI (mtkbl.exe)
 *
 * Usage:
 *   mtkbl              Show current brightness and GCE/DSI status
 *   mtkbl <0..100>     Set brightness percentage (0..100%)
 *   mtkbl +<N> / -<N>  Adjust brightness relative to current percentage
 *   mtkbl raw <0..4095> Set exact 12-bit DCS 0x51 value
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include <stdint.h>
#include <stddef.h>
#include "mtkbl_uapi.h"

typedef void *HANDLE;
typedef uint32_t DWORD;
typedef int BOOL;
typedef uint16_t WCHAR;

#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)
#define GENERIC_READ         0x80000000u
#define GENERIC_WRITE        0x40000000u
#define OPEN_EXISTING        3u
#define STD_OUTPUT_HANDLE    ((DWORD)-11)

__declspec(dllimport) HANDLE CreateFileW(const WCHAR *, DWORD, DWORD, void *, DWORD, DWORD, HANDLE);
__declspec(dllimport) BOOL DeviceIoControl(HANDLE, DWORD, void *, DWORD, void *, DWORD, DWORD *, void *);
__declspec(dllimport) BOOL CloseHandle(HANDLE);
__declspec(dllimport) HANDLE GetStdHandle(DWORD);
__declspec(dllimport) BOOL WriteFile(HANDLE, const void *, DWORD, DWORD *, void *);
__declspec(dllimport) DWORD GetLastError(void);
__declspec(dllimport) const char *GetCommandLineA(void);
__declspec(dllimport) void ExitProcess(DWORD);

static HANDLE g_Out;

static void
put_str(const char *s)
{
    DWORD len = 0;
    while (s[len]) len++;
    DWORD written = 0;
    WriteFile(g_Out, s, len, &written, NULL);
}

static void
put_u32(uint32_t v)
{
    char buf[16];
    int i = 0;
    if (v == 0) {
        buf[i++] = '0';
    } else {
        while (v > 0) {
            buf[i++] = (char)('0' + (v % 10));
            v /= 10;
        }
    }
    char out[16];
    for (int j = 0; j < i; j++) out[j] = buf[i - 1 - j];
    out[i] = 0;
    put_str(out);
}

static void
put_hex32(uint32_t v)
{
    static const char hex[] = "0123456789ABCDEF";
    char out[11];
    out[0] = '0';
    out[1] = 'x';
    for (int i = 0; i < 8; i++) {
        out[2 + i] = hex[(v >> (28 - i * 4)) & 0xFu];
    }
    out[10] = 0;
    put_str(out);
}

static int
parse_u32(const char *s, uint32_t *out)
{
    if (!s || *s < '0' || *s > '9') return 0;
    uint32_t v = 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10u + (uint32_t)(*s - '0');
        s++;
    }
    if (*s != 0) return 0;
    *out = v;
    return 1;
}

static int
str_eq(const char *a, const char *b)
{
    while (*a && *b) {
        if (*a != *b) return 0;
        a++;
        b++;
    }
    return *a == 0 && *b == 0;
}

static int
split_args(const char *cmd, char *buf, size_t buf_sz, char *argv[], int max_args)
{
    int argc = 0;
    size_t pos = 0;
    const char *p = cmd;

    while (*p && argc < max_args) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;

        argv[argc++] = &buf[pos];
        int in_quote = 0;
        while (*p && (in_quote || (*p != ' ' && *p != '\t'))) {
            if (*p == '"') {
                in_quote = !in_quote;
                p++;
                continue;
            }
            if (pos + 1 < buf_sz) {
                buf[pos++] = *p;
            }
            p++;
        }
        if (pos < buf_sz) {
            buf[pos++] = 0;
        }
    }
    return argc;
}

static void
print_status(const MTKBL_STATUS *st)
{
    uint32_t pct = (st->current_raw * 100u + (MTKBL_MAX_RAW / 2u)) / MTKBL_MAX_RAW;
    put_str("mtkbl: brightness=");
    put_u32(pct);
    put_str("% (raw=");
    put_u32(st->current_raw);
    put_str("/");
    put_u32(st->max_raw);
    put_str(") sets=");
    put_u32(st->set_count);
    put_str("\r\n");

    put_str("mtkbl: GCE en=");
    put_u32(st->gce_thr_enable);
    put_str(" cnt=");
    put_u32(st->gce_thr_cnt);
    put_str(" wait=");
    put_hex32(st->gce_thr_wait);
    put_str(" DSI intsta=");
    put_hex32(st->dsi_intsta);
    put_str(" te=");
    put_u32(st->last_waited_te);
    put_str(" susp=");
    put_u32(st->last_suspend_ok);
    put_str(" dsi_ok=");
    put_u32(st->last_dsi_ok);
    put_str("\r\n");
}

void
mainCRTStartup(void)
{
    g_Out = GetStdHandle(STD_OUTPUT_HANDLE);

    char argbuf[512];
    char *argv[8];
    int argc = split_args(GetCommandLineA(), argbuf, sizeof(argbuf), argv, 8);

    HANDLE h = CreateFileW(MTKBL_DEVICE_PATH_W,
                           GENERIC_READ | GENERIC_WRITE,
                           0,
                           NULL,
                           OPEN_EXISTING,
                           0,
                           NULL);
    if (h == INVALID_HANDLE_VALUE) {
        put_str("mtkbl: failed to open \\\\.\\MtkBl0 (err=");
        put_u32(GetLastError());
        put_str(")\r\n");
        ExitProcess(1);
    }

    MTKBL_STATUS st;
    DWORD ret = 0;
    if (!DeviceIoControl(h, MTKBL_IOCTL_GET_STATUS, NULL, 0, &st, sizeof(st), &ret, NULL)) {
        put_str("mtkbl: GET_STATUS failed (err=");
        put_u32(GetLastError());
        put_str(")\r\n");
        CloseHandle(h);
        ExitProcess(2);
    }

    if (argc <= 1 || str_eq(argv[1], "get") || str_eq(argv[1], "status")) {
        print_status(&st);
        CloseHandle(h);
        ExitProcess(0);
    }

    uint32_t target_raw = st.current_raw;
    if (str_eq(argv[1], "raw") && argc >= 3) {
        uint32_t v = 0;
        if (!parse_u32(argv[2], &v) || v > MTKBL_MAX_RAW) {
            put_str("Usage: mtkbl [0..100 | +N | -N | raw 0..4095]\r\n");
            CloseHandle(h);
            ExitProcess(3);
        }
        target_raw = v;
    } else if (argv[1][0] == '+' || argv[1][0] == '-') {
        uint32_t delta = 0;
        if (!parse_u32(&argv[1][1], &delta)) {
            put_str("Usage: mtkbl [0..100 | +N | -N | raw 0..4095]\r\n");
            CloseHandle(h);
            ExitProcess(3);
        }
        uint32_t cur_pct = (st.current_raw * 100u + (MTKBL_MAX_RAW / 2u)) / MTKBL_MAX_RAW;
        int32_t new_pct = (argv[1][0] == '+') ? ((int32_t)cur_pct + (int32_t)delta)
                                              : ((int32_t)cur_pct - (int32_t)delta);
        if (new_pct < 1) new_pct = 1;
        if (new_pct > 100) new_pct = 100;
        target_raw = ((uint32_t)new_pct * MTKBL_MAX_RAW) / 100u;
    } else {
        uint32_t pct = 0;
        if (!parse_u32(argv[1], &pct) || pct > 100u) {
            put_str("Usage: mtkbl [0..100 | +N | -N | raw 0..4095]\r\n");
            CloseHandle(h);
            ExitProcess(3);
        }
        target_raw = (pct == 0) ? 0u : ((pct * MTKBL_MAX_RAW) / 100u);
    }

    MTKBL_SET_REQ req;
    req.raw = target_raw;
    if (!DeviceIoControl(h, MTKBL_IOCTL_SET_RAW, &req, sizeof(req), &st, sizeof(st), &ret, NULL)) {
        put_str("mtkbl: SET_RAW failed (err=");
        put_u32(GetLastError());
        put_str(")\r\n");
        CloseHandle(h);
        ExitProcess(4);
    }

    print_status(&st);
    CloseHandle(h);
    ExitProcess(0);
}
