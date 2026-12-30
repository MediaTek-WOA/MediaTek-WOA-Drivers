// SPDX-License-Identifier: MIT
// Elevated observer. Does not install, enable or disable any device. Continues
// polling PnP and display paths if the visible desktop disappears mid-install.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cfgmgr32.h>
#include <initguid.h>
#include <devpkey.h>
#include <stdio.h>
#include <string.h>
#include "trace_contract.h"

static HANDLE observer=INVALID_HANDLE_VALUE;
static HANDLE append_log(const WCHAR *suffix)
{
    WCHAR path[MAX_PATH];
    UINT n=GetWindowsDirectoryW(path,MAX_PATH);
    if (!n || n>=MAX_PATH || wcscat_s(path,MAX_PATH,suffix)) return INVALID_HANDLE_VALUE;
    HANDLE f=CreateFileW(path,FILE_APPEND_DATA|FILE_READ_ATTRIBUTES|SYNCHRONIZE,FILE_SHARE_READ,
        NULL,OPEN_ALWAYS,FILE_ATTRIBUTE_NORMAL|FILE_FLAG_OPEN_REPARSE_POINT|FILE_FLAG_WRITE_THROUGH,NULL);
    if (f==INVALID_HANDLE_VALUE) return f;
    BY_HANDLE_FILE_INFORMATION i;
    if (!GetFileInformationByHandle(f,&i) || i.nNumberOfLinks!=1 || i.nFileSizeHigh ||
        i.nFileSizeLow>YM_TRACE_MAX_FILE-1024*1024 ||
        (i.dwFileAttributes&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT))) {
        CloseHandle(f); SetLastError(ERROR_INVALID_DATA); return INVALID_HANDLE_VALUE;
    }
    return f;
}
static BOOL logline(HANDLE f, const char *text)
{
    SYSTEMTIME t;
    GetSystemTime(&t);
    char s[640];
    int n=snprintf(s,sizeof(s),"%04u-%02u-%02uT%02u:%02u:%02u.%03uZ %s\r\n",
        t.wYear,t.wMonth,t.wDay,t.wHour,t.wMinute,t.wSecond,t.wMilliseconds,text);
    DWORD written=0;
    return n>0 && n<(int)sizeof(s) && WriteFile(f,s,(DWORD)n,&written,NULL) && written==(DWORD)n;
}
static CONFIGRET locate(const WCHAR *name,DEVINST *id)
{
    WCHAR tmp[MAX_DEVICE_ID_LEN];
    if (wcscpy_s(tmp,MAX_DEVICE_ID_LEN,name)) return CR_INVALID_DEVICE_ID;
    return CM_Locate_DevNodeW(id,tmp,CM_LOCATE_DEVNODE_NORMAL);
}
static ULONG node(const WCHAR *id, const char *label)
{
    DEVINST dev;
    ULONG flags=0,problem=0,type=0,size=sizeof(DWORD);
    DWORD status=0;
    DEVPROPTYPE prop=0;
    CONFIGRET cr=locate(id,&dev),ps=CR_FAILURE;
    WCHAR svc[96]={0};
    if (cr==CR_SUCCESS) {
        cr=CM_Get_DevNode_Status(&flags,&problem,dev,0);
        ps=CM_Get_DevNode_PropertyW(dev,&DEVPKEY_Device_ProblemStatus,&prop,(BYTE*)&status,&size,0);
        size=sizeof(svc);
        if (CM_Get_DevNode_Registry_PropertyW(dev,CM_DRP_SERVICE,&type,svc,&size,0)!=CR_SUCCESS || type!=REG_SZ) svc[0]=0;
        svc[95]=0;
    }
    char line[320];
    snprintf(line,sizeof(line),"%s cm=%lx flags=%08lx problem=%lu status=%08lx statusQuery=%lx service=%.95ls",
        label,cr,flags,problem,status,ps,svc);
    logline(observer,line);
    return cr==CR_SUCCESS ? flags : 0;
}
static void snapshot(void)
{
    node(L"ACPI\\ARMG0057\\0","Mali");
    node(L"ROOT\\BasicDisplay\\0000","BasicDisplay");
    DISPLAYCONFIG_PATH_INFO paths[16];
    DISPLAYCONFIG_MODE_INFO modes[64];
    UINT32 np=16,nm=64;
    LONG err=QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS,&np,paths,&nm,modes,NULL);
    char line[256];
    snprintf(line,sizeof(line),"Displays query=%ld paths=%u modes=%u monitors=%d desktop=%dx%d",
        err,err ? 0:np,err ? 0:nm,GetSystemMetrics(SM_CMONITORS),GetSystemMetrics(SM_CXSCREEN),GetSystemMetrics(SM_CYSCREEN));
    logline(observer,line);
    if (!err && np) {
        snprintf(line,sizeof(line),"PrimaryPath LUID=%08lx:%08lx source=%u target=%u active=%u flags=%08x",
            (ULONG)paths[0].sourceInfo.adapterId.HighPart,paths[0].sourceInfo.adapterId.LowPart,
            paths[0].sourceInfo.id,paths[0].targetInfo.id,!!paths[0].targetInfo.targetAvailable,paths[0].flags);
        logline(observer,line);
    }
}
static LONG arm(void)
{
    HKEY key;
    DWORD disp=0;
    LONG err=RegCreateKeyExW(HKEY_LOCAL_MACHINE,YM_TRACE_LEASE,0,NULL,REG_OPTION_VOLATILE,
        KEY_SET_VALUE|KEY_WOW64_64KEY,NULL,&key,&disp);
    if (err) return err;
    if (disp!=REG_CREATED_NEW_KEY) { RegCloseKey(key); return ERROR_ALREADY_EXISTS; }
    ULONGLONG tick=GetTickCount64();
    err=RegSetValueExW(key,L"ArmedTick",0,REG_QWORD,(const BYTE*)&tick,sizeof(tick));
    RegCloseKey(key);
    if (err) RegDeleteKeyW(HKEY_LOCAL_MACHINE,YM_TRACE_LEASE);
    return err;
}
int main(int argc,char **argv)
{
    if (argc!=2 || strcmp(argv[1],"--arm")) {
        puts("Use yunluo-watch.exe --arm in an elevated terminal before ONE manual 0.3.0.4 driver update."); return 1;
    }
    DEVINST id;
    if (locate(L"ACPI\\ARMG0057\\0",&id)!=CR_SUCCESS || locate(L"ACPI\\YUNB0001\\0",&id)!=CR_SUCCESS) {
        fputs("Missing yunluo GPU or PMIC provider. Not armed.\n",stderr);return 2;
    }
    observer=append_log(YM_OBSERVER_FILE);
    if (observer==INVALID_HANDLE_VALUE || !logline(observer,"Observer 0.3.0.4 preflight")) {
        fprintf(stderr,"Observer log unavailable: %lu. Not armed.\n",GetLastError());return 3;
    }
    if (!(node(L"ACPI\\YUNB0001\\0","YBTN")&DN_STARTED)) {
        fputs("YBTN not started. Not armed.\n",stderr);return 4;
    }
    snapshot();
    HANDLE f=append_log(YM_TRACE_FILE);
    if (f==INVALID_HANDLE_VALUE || !logline(f,"Observer: new attempt 0.3.0.4")) {
        fprintf(stderr,"Kernel log unavailable: %lu. Not armed.\n",GetLastError());return 5;
    }
    CloseHandle(f);
    LONG err=arm();
    if (err) {fprintf(stderr,"Cannot arm once: %ld. Reboot before retrying.\n",err);return 6;}
    logline(observer,"Armed volatile lease for 300s; no device changes by observer");
    puts("ARMED: manually update only the Mali driver now. Leave this window open for logging.");
    ULONGLONG start=GetTickCount64();
    while (GetTickCount64()-start<YM_TRACE_TTL_MS) {
        Sleep(250);
        snapshot();
    }
    // Expire by timestamp, not by deleting a possibly newer observer's key.
    logline(observer,"Observation period ended");CloseHandle(observer);return 0;
}
