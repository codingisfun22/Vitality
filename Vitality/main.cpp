// Vitality 1.0 by slep (made with Claude) - GPU vibrance + display color + color matrix controller (Windows x64)
// MIT License. https://github.com/codingisfun22/Vitality
//
// Rendering: Direct2D + DirectWrite (GPU), presented in sync with the monitor refresh.
// Hardware:  applied on a background thread (latest value wins), so the UI never waits on the driver.
//
// External-only design: no injection, no hooks, never opens the game process.
//   1) GPU vibrance per monitor: NVIDIA Digital Vibrance (NVAPI) or AMD Radeon Saturation (ADL)
//   2) Display gamma table, 11 controls, per selected monitor (any GPU, works in exclusive fullscreen)
//   3) Color matrix layer, 13 controls (Windows Magnification; covers all screens; borderless/windowed)

#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <dbghelp.h>
#include <tlhelp32.h>
#include <d3d11.h>
#include <dxgi1_3.h>
#include <d2d1.h>
#include <d2d1helper.h>
#include <d2d1_1.h>
#include <d2d1_1helper.h>
#include <commdlg.h>
#include <winhttp.h>
#include <dcomp.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wincodec.h>
#include <dwrite.h>
#include <dwrite_1.h>
#include <algorithm>
#include <string>
#include <vector>
#include <map>
#include <unordered_map>
#include <functional>
#include <climits>
#include <exception>
#include <cstring>
#include <cstdlib>
#include <cwchar>
#include <cwctype>
#include <cmath>
#include <ctime>
#include <cstdarg>
#include <cstdio>

#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

#ifndef WM_DPICHANGED
#define WM_DPICHANGED 0x02E0
#endif

template<class T> static void SafeRelease(T*& p) { if (p) { p->Release(); p = nullptr; } }
static float Clamp01(float v) { return v < 0.f ? 0.f : (v > 1.f ? 1.f : v); }

// ================================================================== Monitors
struct Mon { std::wstring dev, name, path; int num; RECT rc; bool primary, internal, ok; int hz; WORD orig[3][256]; };
static std::vector<Mon> MON;

static int DevNum(const std::wstring& d) {
    size_t i = d.size(); while (i > 0 && iswdigit(d[i - 1])) i--;
    return i < d.size() ? _wtoi(d.c_str() + i) : 0;
}
static BOOL CALLBACK MonEnum(HMONITOR hm, HDC, LPRECT, LPARAM) {
    MONITORINFOEXW mi; memset(&mi, 0, sizeof mi); mi.cbSize = sizeof mi;
    if (!GetMonitorInfoW(hm, &mi)) return TRUE;
    Mon m; m.dev = mi.szDevice; m.num = DevNum(m.dev); m.rc = mi.rcMonitor;
    m.primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0; m.internal = false;
    DEVMODEW dm; memset(&dm, 0, sizeof dm); dm.dmSize = sizeof dm;
    m.hz = EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) ? (int)dm.dmDisplayFrequency : 0;
    memset(m.orig, 0, sizeof m.orig);
    HDC dc = CreateDCW(mi.szDevice, nullptr, nullptr, nullptr);
    m.ok = dc && GetDeviceGammaRamp(dc, m.orig);
    if (dc) DeleteDC(dc);
    MON.push_back(m);
    return TRUE;
}
static void InitMonitors() {
    EnumDisplayMonitors(nullptr, nullptr, MonEnum, 0);
    UINT32 np = 0, nm = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) == ERROR_SUCCESS && np) {
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(np); std::vector<DISPLAYCONFIG_MODE_INFO> modes(nm ? nm : 1);
        if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths.data(), &nm, modes.data(), nullptr) == ERROR_SUCCESS) {
            for (UINT32 i = 0; i < np; i++) {
                DISPLAYCONFIG_SOURCE_DEVICE_NAME sn; memset(&sn, 0, sizeof sn);
                sn.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME; sn.header.size = sizeof sn;
                sn.header.adapterId = paths[i].sourceInfo.adapterId; sn.header.id = paths[i].sourceInfo.id;
                if (DisplayConfigGetDeviceInfo(&sn.header) != ERROR_SUCCESS) continue;
                DISPLAYCONFIG_TARGET_DEVICE_NAME tn; memset(&tn, 0, sizeof tn);
                tn.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME; tn.header.size = sizeof tn;
                tn.header.adapterId = paths[i].targetInfo.adapterId; tn.header.id = paths[i].targetInfo.id;
                if (DisplayConfigGetDeviceInfo(&tn.header) != ERROR_SUCCESS) continue;
                for (auto& m : MON) if (!_wcsicmp(m.dev.c_str(), sn.viewGdiDeviceName)) {
                    m.internal = tn.outputTechnology == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL ||
                                 tn.outputTechnology == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EMBEDDED ||
                                 tn.outputTechnology == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_UDI_EMBEDDED;
                    if (tn.monitorFriendlyDeviceName[0]) m.name = tn.monitorFriendlyDeviceName;
                    m.path = tn.monitorDevicePath;
                }
            }
        }
    }
    for (auto& m : MON) if (m.name.empty()) m.name = m.internal ? L"Built-in display" : L"Display " + std::to_wstring(m.num);
    std::sort(MON.begin(), MON.end(), [](const Mon& a, const Mon& b) { return a.num < b.num; });
}
static int MonIndexByDev(const std::wstring& d) {
    for (int i = 0; i < (int)MON.size(); i++) if (!_wcsicmp(MON[i].dev.c_str(), d.c_str())) return i;
    return -1;
}
static BOOL CALLBACK MonRefreshEnum(HMONITOR hm, HDC, LPRECT, LPARAM) {
    MONITORINFOEXW mi; memset(&mi, 0, sizeof mi); mi.cbSize = sizeof mi;
    if (!GetMonitorInfoW(hm, &mi)) return TRUE;
    int i = MonIndexByDev(mi.szDevice);
    if (i < 0) return TRUE;
    MON[i].rc = mi.rcMonitor; MON[i].primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
    DEVMODEW dm; memset(&dm, 0, sizeof dm); dm.dmSize = sizeof dm;
    if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)) MON[i].hz = (int)dm.dmDisplayFrequency;
    return TRUE;
}
static void RefreshMons() { EnumDisplayMonitors(nullptr, nullptr, MonRefreshEnum, 0); }

// ================================================================== HDR (Windows advanced color)
struct VAdvGet  { DISPLAYCONFIG_DEVICE_INFO_HEADER header; UINT32 value; UINT32 colorEncoding; UINT32 bitsPerColorChannel; };
struct VAdvGet2 { DISPLAYCONFIG_DEVICE_INFO_HEADER header; UINT32 value; UINT32 colorEncoding; UINT32 bitsPerColorChannel; UINT32 activeColorMode; };
struct VAdvSet  { DISPLAYCONFIG_DEVICE_INFO_HEADER header; UINT32 value; };
static volatile LONG gHdrMask = 0, gHdrSupMask = 0;            // bit per screen index: HDR on / HDR capable
static LUID gHdrAdp[32]; static UINT32 gHdrTid[32]; static bool gHdrNewApi[32];
static bool ScanHdr() {                                          // returns true when anything changed
    LONG on = 0, sup = 0;
    UINT32 np = 0, nm = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) == ERROR_SUCCESS && np) {
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(np); std::vector<DISPLAYCONFIG_MODE_INFO> modes(nm ? nm : 1);
        if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths.data(), &nm, modes.data(), nullptr) == ERROR_SUCCESS) {
            for (UINT32 i = 0; i < np; i++) {
                DISPLAYCONFIG_SOURCE_DEVICE_NAME sn; memset(&sn, 0, sizeof sn);
                sn.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME; sn.header.size = sizeof sn;
                sn.header.adapterId = paths[i].sourceInfo.adapterId; sn.header.id = paths[i].sourceInfo.id;
                if (DisplayConfigGetDeviceInfo(&sn.header) != ERROR_SUCCESS) continue;
                int mi = MonIndexByDev(sn.viewGdiDeviceName);
                if (mi < 0 || mi >= 32) continue;
                gHdrAdp[mi] = paths[i].targetInfo.adapterId; gHdrTid[mi] = paths[i].targetInfo.id;
                bool s2 = false, e2 = false, ok2 = false;
                {   // Windows 11 24H2+: tells HDR apart from auto color management
                    VAdvGet2 a; memset(&a, 0, sizeof a);
                    a.header.type = (DISPLAYCONFIG_DEVICE_INFO_TYPE)15; a.header.size = sizeof a;
                    a.header.adapterId = paths[i].targetInfo.adapterId; a.header.id = paths[i].targetInfo.id;
                    if (DisplayConfigGetDeviceInfo(&a.header) == ERROR_SUCCESS) { ok2 = true; s2 = (a.value >> 4) & 1; e2 = a.activeColorMode == 2; }
                }
                if (!ok2) {
                    VAdvGet a; memset(&a, 0, sizeof a);
                    a.header.type = (DISPLAYCONFIG_DEVICE_INFO_TYPE)9; a.header.size = sizeof a;
                    a.header.adapterId = paths[i].targetInfo.adapterId; a.header.id = paths[i].targetInfo.id;
                    if (DisplayConfigGetDeviceInfo(&a.header) != ERROR_SUCCESS) continue;
                    bool wide = (a.value >> 2) & 1;                  // wide color on an SDR screen, not HDR
                    s2 = (a.value & 1) && !wide && !((a.value >> 3) & 1);
                    e2 = ((a.value >> 1) & 1) && !wide;
                }
                gHdrNewApi[mi] = ok2;
                if (s2 || e2) sup |= 1L << mi;
                if (e2) on |= 1L << mi;
            }
        }
    }
    bool ch = on != gHdrMask || sup != gHdrSupMask;
    InterlockedExchange(&gHdrMask, on); InterlockedExchange(&gHdrSupMask, sup);
    return ch;
}
static bool HdrOn(int i)  { return i >= 0 && i < 32 && ((gHdrMask >> i) & 1); }
static bool HdrSup(int i) { return i >= 0 && i < 32 && ((gHdrSupMask >> i) & 1); }
static bool SetHdr(int i, bool on) {
    if (i < 0 || i >= 32) return false;
    VAdvSet s; memset(&s, 0, sizeof s);
    s.header.type = (DISPLAYCONFIG_DEVICE_INFO_TYPE)(gHdrNewApi[i] ? 16 : 10); s.header.size = sizeof s;
    s.header.adapterId = gHdrAdp[i]; s.header.id = gHdrTid[i]; s.value = on ? 1u : 0u;
    if (DisplayConfigSetDeviceInfo(&s.header) == ERROR_SUCCESS) return true;
    s.header.type = (DISPLAYCONFIG_DEVICE_INFO_TYPE)10;
    return DisplayConfigSetDeviceInfo(&s.header) == ERROR_SUCCESS;
}
static std::wstring HdrList(bool selectedOnly);

// ================================================================== GPU displays (NVIDIA + AMD)
struct GpuDisp { int vendor; void* h; int ai, di; int orig, mn, mx, neutral; int mon; std::wstring name; };   // vendor 0 NVIDIA, 1 AMD
static std::vector<GpuDisp> NV;

static std::wstring GpuLabel(int mon, int fallbackIdx) {
    if (mon >= 0) return L"Display " + std::to_wstring(MON[mon].num) + L"  \u00B7  " + MON[mon].name;
    return L"Display " + std::to_wstring(fallbackIdx + 1);
}

struct NV_DVC_INFO { unsigned ver; int cur, mn, mx; };
typedef void* (*PFN_QI)(unsigned);
typedef int (*PFN_Init)();
typedef int (*PFN_Enum)(unsigned, void**);
typedef int (*PFN_GetDVC)(void*, unsigned, NV_DVC_INFO*);
typedef int (*PFN_SetDVC)(void*, unsigned, int);
typedef int (*PFN_GetName)(void*, char*);
static PFN_SetDVC nvSetDVC = nullptr;

static void InitNvapi() {
    HMODULE m = LoadLibraryW(L"nvapi64.dll");
    if (!m) return;
    PFN_QI qi = (PFN_QI)GetProcAddress(m, "nvapi_QueryInterface");
    if (!qi) return;
    PFN_Init    init   = (PFN_Init)qi(0x0150E828);
    PFN_Enum    nvEnum = (PFN_Enum)qi(0x9ABDD40D);
    PFN_GetDVC  nvGet  = (PFN_GetDVC)qi(0x4085DE45);
    PFN_GetName nvName = (PFN_GetName)qi(0x22A78B05);
    nvSetDVC           = (PFN_SetDVC)qi(0x172409B4);
    if (!init || !nvEnum || !nvGet || !nvSetDVC || init() != 0) { nvSetDVC = nullptr; return; }
    for (unsigned i = 0; i < 4 && NV.size() < 4; i++) {
        void* h = nullptr;
        if (nvEnum(i, &h) != 0) break;
        NV_DVC_INFO info; memset(&info, 0, sizeof info);
        info.ver = sizeof(NV_DVC_INFO) | (1u << 16);
        if (nvGet(h, 0, &info) != 0) continue;
        GpuDisp d; d.vendor = 0; d.h = h; d.ai = d.di = 0;
        d.orig = info.cur; d.mn = info.mn; d.mx = info.mx; d.neutral = info.mn; d.mon = -1;
        char nm[64] = {};
        if (nvName && nvName(h, nm) == 0) { wchar_t w[64] = {}; MultiByteToWideChar(CP_ACP, 0, nm, -1, w, 64); d.mon = MonIndexByDev(w); }
        d.name = GpuLabel(d.mon, (int)NV.size());
        NV.push_back(d);
    }
}

struct ADLAdapterInfo { int iSize, iAdapterIndex; char strUDID[256]; int iBusNumber, iDeviceNumber, iFunctionNumber, iVendorID;
    char strAdapterName[256], strDisplayName[256]; int iPresent, iExist; char strDriverPath[256], strDriverPathExt[256], strPNPString[256]; int iOSDisplayIndex; };
struct ADLDisplayID { int iDisplayLogicalIndex, iDisplayPhysicalIndex, iDisplayLogicalAdapterIndex, iDisplayPhysicalAdapterIndex; };
struct ADLDisplayInfo { ADLDisplayID displayID; int iDisplayControllerIndex; char strDisplayName[256], strDisplayManufacturerName[256];
    int iDisplayType, iDisplayOutputType, iDisplayConnector, iDisplayInfoMask, iDisplayInfoValue; };
typedef void* (__stdcall *ADL_MALLOC)(int);
typedef int (*PFN_ADL_Create)(ADL_MALLOC, int, void**);
typedef int (*PFN_ADL_NumAdp)(void*, int*);
typedef int (*PFN_ADL_AdpInfo)(void*, ADLAdapterInfo*, int);
typedef int (*PFN_ADL_DispInfo)(void*, int, int*, ADLDisplayInfo**, int);
typedef int (*PFN_ADL_ColGet)(void*, int, int, int, int*, int*, int*, int*, int*);
typedef int (*PFN_ADL_ColSet)(void*, int, int, int, int);
static void* __stdcall AdlAlloc(int n) { return malloc((size_t)n); }
static void* adlCtx = nullptr;
static PFN_ADL_ColSet adlColSet = nullptr;
static const int ADL_COLOR_SATURATION = 4;

static void InitAdl() {
    HMODULE m = LoadLibraryW(L"atiadlxx.dll");
    if (!m) m = LoadLibraryW(L"atiadlxy.dll");
    if (!m) return;
    PFN_ADL_Create   create   = (PFN_ADL_Create)GetProcAddress(m, "ADL2_Main_Control_Create");
    PFN_ADL_NumAdp   numAdp   = (PFN_ADL_NumAdp)GetProcAddress(m, "ADL2_Adapter_NumberOfAdapters_Get");
    PFN_ADL_AdpInfo  adpInfo  = (PFN_ADL_AdpInfo)GetProcAddress(m, "ADL2_Adapter_AdapterInfo_Get");
    PFN_ADL_DispInfo dispInfo = (PFN_ADL_DispInfo)GetProcAddress(m, "ADL2_Display_DisplayInfo_Get");
    PFN_ADL_ColGet   colGet   = (PFN_ADL_ColGet)GetProcAddress(m, "ADL2_Display_Color_Get");
    adlColSet                 = (PFN_ADL_ColSet)GetProcAddress(m, "ADL2_Display_Color_Set");
    if (!create || !numAdp || !adpInfo || !dispInfo || !colGet || !adlColSet) { adlColSet = nullptr; return; }
    if (create(AdlAlloc, 1, &adlCtx) != 0) { adlCtx = nullptr; adlColSet = nullptr; return; }
    int n = 0;
    if (numAdp(adlCtx, &n) != 0 || n <= 0) return;
    std::vector<ADLAdapterInfo> ai((size_t)n);
    memset(ai.data(), 0, sizeof(ADLAdapterInfo) * (size_t)n);
    for (auto& a : ai) a.iSize = sizeof(ADLAdapterInfo);
    if (adpInfo(adlCtx, ai.data(), (int)(sizeof(ADLAdapterInfo) * (size_t)n)) != 0) return;
    std::vector<long long> seen;
    for (int i = 0; i < n && NV.size() < 4; i++) {
        int ad = ai[i].iAdapterIndex, nd = 0;
        ADLDisplayInfo* di = nullptr;
        if (dispInfo(adlCtx, ad, &nd, &di, 0) != 0 || !di) continue;
        for (int k = 0; k < nd && NV.size() < 4; k++) {
            const ADLDisplayInfo& d = di[k];
            if ((d.iDisplayInfoValue & 0x3) != 0x3) continue;
            if (d.displayID.iDisplayLogicalAdapterIndex != ad) continue;
            long long key = (long long)ad * 100000 + d.displayID.iDisplayLogicalIndex;
            if (std::find(seen.begin(), seen.end(), key) != seen.end()) continue;
            int cv = 0, dv = 0, mn = 0, mx = 0, st = 0;
            if (colGet(adlCtx, ad, d.displayID.iDisplayLogicalIndex, ADL_COLOR_SATURATION, &cv, &dv, &mn, &mx, &st) != 0 || mx <= mn) continue;
            seen.push_back(key);
            GpuDisp v; v.vendor = 1; v.h = nullptr; v.ai = ad; v.di = d.displayID.iDisplayLogicalIndex;
            v.orig = cv; v.mn = mn; v.mx = mx; v.neutral = std::max(mn, std::min(mx, dv));
            wchar_t w[256] = {}; MultiByteToWideChar(CP_ACP, 0, ai[i].strDisplayName, -1, w, 256);
            v.mon = MonIndexByDev(w);
            v.name = GpuLabel(v.mon, (int)NV.size());
            NV.push_back(v);
        }
        free(di);
    }
}
static void SetVib(const GpuDisp& d, int lv) {
    if (d.vendor == 0) { if (nvSetDVC) nvSetDVC(d.h, 0, lv); }
    else if (adlColSet && adlCtx) adlColSet(adlCtx, d.ai, d.di, ADL_COLOR_SATURATION, lv);
}

// ================================================================== Magnification (dynamic)
struct MAGFX { float t[5][5]; };
typedef BOOL (WINAPI *PFN_MagInit)();
typedef BOOL (WINAPI *PFN_MagUninit)();
typedef BOOL (WINAPI *PFN_MagSet)(const MAGFX*);
static PFN_MagInit magInitP; static PFN_MagUninit magUninitP; static PFN_MagSet magSetP;
struct MAGXF { float v[3][3]; };
typedef BOOL (WINAPI *PFN_MagSrc)(HWND, RECT);
typedef BOOL (WINAPI *PFN_MagXf)(HWND, MAGXF*);
typedef BOOL (WINAPI *PFN_MagFilter)(HWND, DWORD, int, HWND*);
static PFN_MagSrc magSrcP; static PFN_MagXf magXfP; static PFN_MagFilter magFilterP;
static volatile bool gMagOk = false;
static void LoadMag() {
    HMODULE m = LoadLibraryW(L"Magnification.dll");
    if (!m) return;
    magInitP   = (PFN_MagInit)GetProcAddress(m, "MagInitialize");
    magUninitP = (PFN_MagUninit)GetProcAddress(m, "MagUninitialize");
    magSetP    = (PFN_MagSet)GetProcAddress(m, "MagSetFullscreenColorEffect");
    magSrcP    = (PFN_MagSrc)GetProcAddress(m, "MagSetWindowSource");
    magXfP     = (PFN_MagXf)GetProcAddress(m, "MagSetWindowTransform");
    magFilterP = (PFN_MagFilter)GetProcAddress(m, "MagSetWindowFilterList");
}

// ================================================================== Profile data
static const int NG = 11;
static const wchar_t* GN[NG]  = { L"Brightness", L"Contrast", L"Gamma", L"Shadows", L"Highlights", L"Red gain", L"Green gain", L"Blue gain", L"Red gamma", L"Green gamma", L"Blue gamma" };
static const int GMIN[NG] = { -25,  80,  70, -20, -20,  85,  85,  85,  80,  80,  80 };
static const int GMAX[NG] = {  25, 120, 150,  20,  20, 115, 115, 115, 120, 120, 120 };
static const int GDEF[NG] = {   0, 100, 100,   0,   0, 100, 100, 100, 100, 100, 100 };
static const int NM = 13;
static const wchar_t* MNm[NM] = { L"Saturation", L"Hue shift", L"Temperature", L"Tint", L"Exposure", L"Contrast", L"Brightness", L"Red gain", L"Green gain", L"Blue gain", L"Red offset", L"Green offset", L"Blue offset" };
static const int MMIN[NM] = {   0, -180, -100, -100,  50,  50, -50,  50,  50,  50, -30, -30, -30 };
static const int MMAX[NM] = { 300,  180,  100,  100, 150, 150,  50, 150, 150, 150,  30,  30,  30 };
static const int MDEF[NM] = { 100,    0,    0,    0, 100, 100,   0, 100, 100, 100,   0,   0,   0 };

static const int GXMIN[NG] = { -100,   0,  20, -100, -100,   0,   0,   0,  20,  20,  20 };   // "Max ranges"
static const int GXMAX[NG] = {  100, 300, 400,  100,  100, 200, 200, 200, 400, 400, 400 };
static const int MXMIN[NM] = {    0, -180, -300, -300,   0,   0, -100,   0,   0,   0, -100, -100, -100 };
static const int MXMAX[NM] = { 1000,  180,  300,  300, 400, 400,  100, 400, 400, 400,  100,  100,  100 };
static bool gExt = false, gRebuild = false;
static bool gZoomOn = false, gZoomHold = true, gZoomSmooth = false, gZoomCircle = true, gZoomFollow = false;
// crosshair overlay
enum { XK_LN, XK_LNLEN, XK_LNTHK, XK_LNGAP, XK_LNARMS, XK_LNROT, XK_LNCAP, XK_LNCOL,
       XK_OL, XK_OLLEN, XK_OLTHK, XK_OLGAP, XK_OLCOL,
       XK_DT, XK_DTSZ, XK_DTSH, XK_DTCOL,
       XK_RG, XK_RGRAD, XK_RGTHK, XK_RGSEG, XK_RGGAP, XK_RGCOL,
       XK_SH, XK_SHSZ, XK_SHTHK, XK_SHCOL,
       XK_OT, XK_OTTHK, XK_OTCOL,
       XK_ALPHA, XK_GLOW, XK_GLOWCOL, XK_SCALE, XK_ANIM, XK_ASPD, XK_OFFX, XK_OFFY,
       XK_GLOWSZ, XK_SPREAD, XK_FIRE, XK_FIRECOL, XK_GRAD, XK_TIPCOL, XK_LNVLEN, NXK };
struct XFld { int mn, mx, def; bool color; };
static const XFld XFL[NXK] = {
    { 0, 1, 1, false }, { 0, 80, 6, false }, { 1, 24, 2, false }, { -20, 80, 3, false }, { 0, 15, 15, false }, { 0, 90, 0, false }, { 0, 1, 0, false }, { 0, 0, (int)0xFF00FF00u, true },
    { 0, 1, 0, false }, { 0, 80, 4, false }, { 1, 24, 2, false }, { 0, 120, 12, false }, { 0, 0, (int)0xFF00FF00u, true },
    { 0, 1, 0, false }, { 1, 30, 2, false }, { 0, 2, 0, false }, { 0, 0, (int)0xFF00FF00u, true },
    { 0, 1, 0, false }, { 2, 120, 10, false }, { 1, 16, 2, false }, { 0, 12, 0, false }, { 2, 90, 20, false }, { 0, 0, (int)0xFF00FF00u, true },
    { 0, 7, 0, false }, { 2, 80, 10, false }, { 1, 16, 2, false }, { 0, 0, (int)0xFF00FF00u, true },
    { 0, 1, 1, false }, { 1, 6, 1, false }, { 0, 0, (int)0xA0000000u, true },
    { 10, 100, 100, false }, { 0, 100, 0, false }, { 0, 0, (int)0xFF00FF00u, true }, { 25, 500, 100, false }, { 0, 15, 0, false }, { 1, 100, 40, false },
    { -600, 600, 0, false }, { -600, 600, 0, false },
    { 1, 24, 6, false }, { 0, 40, 0, false }, { 0, 1, 0, false }, { 0, 0, (int)0xFFFF3B47u, true }, { 0, 1, 0, false }, { 0, 0, (int)0xFFFFFFFFu, true }, { -20, 40, 0, false } };
struct Xh { std::wstring name; int cat = 0; int v[NXK] = {}; };
static Xh gX; static std::vector<Xh> gXPre, gXMine;
static bool gXOn = false, gXAds = false, gXRec = false, gXHideFocus = false, gXGameWin = false, gXCrisp = true, gXDirty = true;
static int  gXCat = 0, gXTab = 0, gXColEl = 0, gXBg = 0, gXZoom = 2, gXSelMine = -1, gXSelPre = 0;
static float gXGPos = 0.f, gXGTgt = 0.f, gXGVel = 0.f, gXGy0 = 0.f, gXGp0 = 0.f, gXGMoved = 0.f, gXPop = 0.f;
static bool gXGDrag = false; static int gXGItem = -1; static LARGE_INTEGER gXGT; static std::vector<unsigned> gCPRecent;
static bool gXCursor = false, gXCurApplied = false; static unsigned long long gXCurHash = 0;
static bool gXTest = false; static float gXTestT = 0.f, gXFireT = 0.f; static int gXCDrag = -1, gXCZone = 0;

static int  gZoomKey = VK_XBUTTON2, gZoomLvl = 25, gZoomW = 420, gZoomH = 300, gZoomBorder = 60, gZoomOffY = 0;
struct Profile { std::wstring name, title; int g[NG]; int m[NM]; int nv[4]; int magOn; };
static std::vector<Profile> P;
static int cur = 0;
static bool gEnabled = true, gAuto = false, gKeep = true;
static bool gCloseTray = true, gStartHidden = false, gAnim = true, gSmooth = true, gHoverPrev = true, gAmbient = true, gSpot = true;
static bool gToasts = true, gHideFS = true, gParallax = true, gCompact = false, gWantCompact = false;
static int  gGlow = 70, gReapplyS = 2, gTransSpeed = 55, gIntensity = 100;
static unsigned gMonMask = 0xFFFFFFFFu;
static std::wstring gIni;

static bool MaskOn(unsigned mask, int monIdx) {
    if (monIdx < 0 || monIdx >= (int)MON.size()) return true;
    return ((mask >> (MON[monIdx].num & 31)) & 1u) != 0;
}
static int SelectedCount() { int c = 0; for (int i = 0; i < (int)MON.size(); i++) if (MaskOn(gMonMask, i)) c++; return c; }

static Profile NewProfile(const std::wstring& n) {
    Profile p; p.name = n;
    for (int i = 0; i < NG; i++) p.g[i] = GDEF[i];
    for (int i = 0; i < NM; i++) p.m[i] = MDEF[i];
    for (int i = 0; i < 4; i++) p.nv[i] = -1;
    p.magOn = 0;
    return p;
}

#define GI(i, v) { (i) + 1, (v) }
struct Look { const wchar_t* name; const wchar_t* desc; float nv; int gs[8][2]; int ms[8][2]; };
static const Look LOOKS[] = {
    { L"Vivid",       L"Rich, punchy all-round color",            0.60f, { GI(1,105) },                                { GI(0,150) } },
    { L"Realistic",   L"True-to-life color with natural depth",   0.25f, { GI(1,103), GI(2,98) },                      { GI(0,112), GI(5,102) } },
    { L"Competitive", L"Lifted shadows, clear target pickup",     0.80f, { GI(0,3), GI(1,106), GI(2,110), GI(3,6) },   { GI(0,165) } },
    { L"Shadow Lift", L"See into dark corners and interiors",     0.45f, { GI(2,118), GI(3,12), GI(4,-4) },            { GI(0,125) } },
    { L"OLED Deep",   L"Inky blacks and rich contrast",           0.50f, { GI(1,110), GI(2,96), GI(3,-8) },            { GI(0,128), GI(5,104) } },
    { L"OLED Vivid",  L"Saturated color, protected highlights",   0.75f, { GI(1,104), GI(3,-4), GI(4,-6) },            { GI(0,150), GI(5,103) } },
    { L"Cinematic",   L"Soft highlights, warm film tone",         0.35f, { GI(0,-2), GI(1,110), GI(2,95), GI(4,-6) },  { GI(0,115), GI(2,8) } },
    { L"Max Pop",     L"Maximum color, loud and bold",            1.00f, { GI(1,104) },                                { GI(0,220), GI(5,104) } },
    { L"Warm",        L"Golden, saturated warmth",                0.55f, { GI(1,104) },                                { GI(0,140), GI(2,30), GI(3,6), GI(1,-4) } },
    { L"Cool",        L"Crisp, blue-leaning clarity",             0.55f, { GI(1,104) },                                { GI(0,135), GI(2,-35), GI(1,4) } },
    { L"Noir",        L"Deep contrast, restrained color",         0.00f, { GI(1,112), GI(2,95) },                      { GI(0,70), GI(5,125) } },
};
static const int NLOOKS = (int)(sizeof(LOOKS) / sizeof(LOOKS[0]));

static void ApplyLookBase(Profile& p, const Look& L) {
    for (int i = 0; i < NG; i++) p.g[i] = GDEF[i];
    for (int i = 0; i < NM; i++) p.m[i] = MDEF[i];
    for (int k = 0; k < 8 && L.gs[k][0]; k++) p.g[L.gs[k][0] - 1] = L.gs[k][1];
    for (int k = 0; k < 8 && L.ms[k][0]; k++) p.m[L.ms[k][0] - 1] = L.ms[k][1];
}
static void ApplyWindowSize();
static void ApplyLookTo(Profile& p, const Look& L) {
    ApplyLookBase(p, L);
    p.magOn = gMagOk ? 1 : 0;
    for (size_t d = 0; d < NV.size() && d < 4; d++)
        p.nv[d] = NV[d].neutral + (int)((NV[d].mx - NV[d].neutral) * L.nv + 0.5f);
}

// ================================================================== color math (float; apply + preview)
static float CurveF(const float* g, int ch, float x) {
    float ga = g[2] / 100.f, cg = g[8 + ch] / 100.f, br = g[0] / 100.f, co = g[1] / 100.f;
    float gain = g[5 + ch] / 100.f, sh = g[3] / 100.f, hl = g[4] / 100.f;
    x = Clamp01(x);
    x = powf(x, 1.f / std::max(0.05f, ga));
    x = powf(x, 1.f / std::max(0.05f, cg));
    x += sh * 2.f * x * (1.f - x) * (1.f - x);
    x += hl * 2.f * x * x * (1.f - x);
    x = (x - 0.5f) * co + 0.5f + br;
    return Clamp01(x * gain);
}
static void BuildMatF(const float* m, MAGFX& e) {
    memset(&e, 0, sizeof e);
    const float w[3] = { 0.2126f, 0.7152f, 0.0722f };
    float s = m[0] / 100.f, temp = m[2] / 100.f, tint = m[3] / 100.f;
    float expo = m[4] / 100.f, c = m[5] / 100.f, b = m[6] / 100.f;
    float g[3] = { expo * m[7] / 100.f, expo * m[8] / 100.f, expo * m[9] / 100.f };
    g[0] *= (1.f + 0.2f * temp) * (1.f + 0.07f * tint);
    g[2] *= (1.f - 0.2f * temp) * (1.f + 0.07f * tint);
    g[1] *= (1.f - 0.15f * tint);
    float a = m[1] * 3.14159265f / 180.f, ca = cosf(a), sa = sinf(a);
    float H[3][3] = {
        { 0.213f + ca*0.787f - sa*0.213f, 0.715f - ca*0.715f - sa*0.715f, 0.072f - ca*0.072f + sa*0.928f },
        { 0.213f - ca*0.213f + sa*0.143f, 0.715f + ca*0.285f + sa*0.140f, 0.072f - ca*0.072f - sa*0.283f },
        { 0.213f - ca*0.213f - sa*0.787f, 0.715f - ca*0.715f + sa*0.715f, 0.072f + ca*0.928f + sa*0.072f } };
    for (int o = 0; o < 3; o++) for (int i = 0; i < 3; i++) {
        float T = 0.f;
        for (int k = 0; k < 3; k++) T += (w[k] * (1.f - s) + (o == k ? s : 0.f)) * H[k][i];
        e.t[i][o] = T * c * g[o];                          // row-vector API: stored transposed
    }
    for (int o = 0; o < 3; o++) e.t[4][o] = 0.5f * (1.f - c) * g[o] + b + m[10 + o] / 100.f;
    e.t[3][3] = 1.f; e.t[4][4] = 1.f;
}
static void PreviewRGBF(const float* g, bool useMag, const MAGFX& fx, int r, int gg, int b, int out[3]) {
    float c[3] = { r / 255.f, gg / 255.f, b / 255.f }, o[3];
    if (useMag) for (int j = 0; j < 3; j++) o[j] = c[0] * fx.t[0][j] + c[1] * fx.t[1][j] + c[2] * fx.t[2][j] + fx.t[4][j];
    else { o[0] = c[0]; o[1] = c[1]; o[2] = c[2]; }
    for (int j = 0; j < 3; j++) out[j] = (int)(CurveF(g, j, o[j]) * 255.f + 0.5f);
}
static void ProfileF(const Profile& p, float* g, float* m) {
    for (int i = 0; i < NG; i++) g[i] = (float)p.g[i];
    for (int i = 0; i < NM; i++) m[i] = (float)p.m[i];
}

// ================================================================== per-screen matching (calibration)
static const int MAXMON = 8, NCAL = 5;                          // warmth, tint, white level, gamma, black level
static const wchar_t* CALN[NCAL] = { L"Warmth", L"Tint", L"White level", L"Gamma", L"Black level" };
static const int CMIN[NCAL] = { -100, -100,  60,  70, -10 };
static const int CMAX[NCAL] = {  100,  100, 100, 130,  15 };
static const int CDEF[NCAL] = {    0,    0, 100, 100,   0 };
static const int CXMIN[NCAL] = { -300, -300,  20,  30, -50 };
static const int CXMAX[NCAL] = {  300,  300, 100, 300,  50 };
static int gCal[MAXMON][NCAL]; static bool gCalOn = true;
static void CalResetAll() { for (int i = 0; i < MAXMON; i++) for (int k = 0; k < NCAL; k++) gCal[i][k] = CDEF[k]; }
static bool CalDefault(const float* c) { for (int k = 0; k < NCAL; k++) if (fabsf(c[k] - CDEF[k]) > 0.01f) return false; return true; }
static float CalF(const float* c, int ch, float x) {
    float t = c[0] / 100.f, ti = c[1] / 100.f;
    float g[3] = { 1.f + 0.22f * t + 0.05f * ti, 1.f - 0.16f * ti, 1.f - 0.22f * t + 0.05f * ti };
    float mx = std::max(g[0], std::max(g[1], g[2]));
    float gain = g[ch] / mx * (c[2] / 100.f);
    x = Clamp01(x);
    x = powf(x, 100.f / std::max(10.f, c[3]));
    float bl = c[4] / 100.f;
    x = bl >= 0.f ? bl + (1.f - bl) * x : std::max(0.f, (x + bl) / (1.f + bl));
    return Clamp01(x * gain);
}

// ================================================================== best colors: per-screen tuning
// Sits under every profile. Grays, gamma, blacks and whites are per screen (gamma table).
// Hue, richness and wide-gamut taming use the color layer, which Windows applies to every screen at once.
enum { TU_BLK = 0, TU_BLKALL = 3, TU_WHT = 4, TU_WHTALL = 7, TU_GAM = 8, TU_GAMALL = 11, TU_WB = 12, TU_GS = 14, TU_COL = 24,
       TU_SAT = 42, TU_GAMUT = 43, TU_SHADOW = 44, TU_HIGH = 45, NTU = 46 };
static int TUMIN[NTU], TUMAX[NTU], TUDEF[NTU];
static int gTune[MAXMON][NTU]; static bool gTuneOn = true;
static void TuneRanges() {
    for (int k = 0; k < NTU; k++) { TUMIN[k] = -100; TUMAX[k] = 100; TUDEF[k] = 0; }
    for (int c = 0; c < 4; c++) { TUMIN[TU_BLK + c] = -50; TUMAX[TU_BLK + c] = 50; }
    for (int c = 0; c < 4; c++) { TUMIN[TU_WHT + c] = 50; TUMAX[TU_WHT + c] = 100; TUDEF[TU_WHT + c] = 100; }
    for (int c = 0; c < 4; c++) { TUMIN[TU_GAM + c] = 60; TUMAX[TU_GAM + c] = 150; TUDEF[TU_GAM + c] = 100; }
    TUMIN[TU_SAT] = 40; TUMAX[TU_SAT] = 160; TUDEF[TU_SAT] = 100;
    TUMIN[TU_GAMUT] = 0; TUMAX[TU_GAMUT] = 100;
    TUMIN[TU_SHADOW] = -50; TUMAX[TU_SHADOW] = 50;
    TUMIN[TU_HIGH] = 0; TUMAX[TU_HIGH] = 100;
    static bool once = false;                                          // never start from all-zero (that would be a black screen)
    if (!once) { once = true; for (int i = 0; i < MAXMON; i++) for (int k = 0; k < NTU; k++) gTune[i][k] = TUDEF[k]; }
}
static void TuneReset(int i) { if (i >= 0 && i < MAXMON) for (int k = 0; k < NTU; k++) gTune[i][k] = TUDEF[k]; }
static bool TuneGrayDefault(const float* t) {
    for (int k = 0; k < TU_COL; k++) if (fabsf(t[k] - TUDEF[k]) > 0.01f) return false;
    return fabsf(t[TU_SHADOW]) < 0.01f && fabsf(t[TU_HIGH]) < 0.01f;
}
// A tint direction: u warm(+)/cool(-), v magenta(+)/green(-) -> per-channel push
static void TunUV(float u, float v, float d[3]) { d[0] = 0.5f * u + 0.25f * v; d[1] = -0.5f * v; d[2] = -0.5f * u + 0.25f * v; }
static float TuneF(const float* t, int ch, float x) {
    x = Clamp01(x);
    {   // five-point gray balance
        static const float pos[7] = { 0.f, 0.1f, 0.3f, 0.5f, 0.7f, 0.9f, 1.f };
        float off[7] = { 0, 0, 0, 0, 0, 0, 0 };
        for (int l = 0; l < 5; l++) { float d[3]; TunUV(t[TU_GS + l * 2] / 100.f, t[TU_GS + l * 2 + 1] / 100.f, d); off[l + 1] = d[ch] * 0.05f; }
        int s = 0; while (s < 5 && x > pos[s + 1]) s++;
        float f = (x - pos[s]) / (pos[s + 1] - pos[s]);
        x = Clamp01(x + off[s] + (off[s + 1] - off[s]) * f);
    }
    float gm = t[TU_GAMALL] / 100.f * t[TU_GAM + ch] / 100.f;
    x = powf(x, 1.f / std::max(0.3f, gm));
    float sd = t[TU_SHADOW] / 100.f;                                   // shadow detail: lifts the low end, black stays black
    x = Clamp01(x + sd * 2.4f * x * (1.f - x) * (1.f - x) * (1.f - x));
    float hr = t[TU_HIGH] / 100.f;                                     // highlight roll-off: brings back near-white steps a monitor clips
    if (hr > 0.f && x > 0.72f) { float u = (x - 0.72f) / 0.28f, k = hr * 0.14f; x = 0.72f + 0.28f * (u - k * u * u); }
    float bl = (t[TU_BLKALL] + t[TU_BLK + ch]) / 1000.f;
    x = bl >= 0.f ? bl + (1.f - bl) * x : std::max(0.f, (x + bl) / (1.f + bl));
    float d[3]; TunUV(t[TU_WB] / 100.f, t[TU_WB + 1] / 100.f, d);
    float g[3] = { 1.f + 0.2f * d[0], 1.f + 0.2f * d[1], 1.f + 0.2f * d[2] }, mx = std::max(g[0], std::max(g[1], g[2]));
    x *= g[ch] / mx * t[TU_WHTALL] / 100.f * t[TU_WHT + ch] / 100.f;
    return Clamp01(x);
}
// ---- what the monitor reports about itself (EDID)
struct EdidI { bool ok, gamOk; float p[8]; float gamma, area; };          // primaries rx ry gx gy bx by, white wx wy
static EdidI gEdid[MAXMON]; static bool gEdidRead[MAXMON];
static float TriArea(const float* p) { return 0.5f * fabsf(p[0] * (p[3] - p[5]) + p[2] * (p[5] - p[1]) + p[4] * (p[1] - p[3])); }
static const float SRGBP[8] = { 0.64f, 0.33f, 0.30f, 0.60f, 0.15f, 0.06f, 0.3127f, 0.3290f };
static const EdidI& MonEdid(int i) {
    static EdidI none = {};
    if (i < 0 || i >= MAXMON || i >= (int)MON.size()) return none;
    if (gEdidRead[i]) return gEdid[i];
    gEdidRead[i] = true; EdidI& e = gEdid[i]; memset(&e, 0, sizeof e);
    std::wstring p = MON[i].path;                                      // \\?\DISPLAY#GSM5B09#5&abc&0&UID4352#{...}
    if (p.size() > 4 && p.compare(0, 4, L"\\\\?\\") == 0) p = p.substr(4);
    std::vector<std::wstring> part; size_t a = 0;
    for (;;) { size_t b = p.find(L'#', a); part.push_back(p.substr(a, b == std::wstring::npos ? std::wstring::npos : b - a)); if (b == std::wstring::npos) break; a = b + 1; }
    if (part.size() < 3) return e;
    std::wstring key = L"SYSTEM\\CurrentControlSet\\Enum\\" + part[0] + L"\\" + part[1] + L"\\" + part[2] + L"\\Device Parameters";
    HKEY hk; BYTE ed[256] = {}; DWORD n = sizeof ed, ty = 0;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, key.c_str(), 0, KEY_READ, &hk) != ERROR_SUCCESS) return e;
    LONG r = RegQueryValueExW(hk, L"EDID", nullptr, &ty, ed, &n);
    RegCloseKey(hk);
    if (r != ERROR_SUCCESS || n < 128 || ed[0] != 0 || ed[1] != 0xFF) return e;
    auto co = [&](int hi, int lo, int sh) { return ((ed[hi] << 2) | ((ed[lo] >> sh) & 3)) / 1024.f; };
    e.p[0] = co(27, 25, 6); e.p[1] = co(28, 25, 4); e.p[2] = co(29, 25, 2); e.p[3] = co(30, 25, 0);
    e.p[4] = co(31, 26, 6); e.p[5] = co(32, 26, 4); e.p[6] = co(33, 26, 2); e.p[7] = co(34, 26, 0);
    e.ok = e.p[0] > 0.5f && e.p[0] < 0.75f && e.p[3] > 0.45f && e.p[3] < 0.85f && e.p[5] < 0.2f && e.p[6] > 0.25f && e.p[6] < 0.4f && e.p[7] > 0.25f && e.p[7] < 0.45f;
    e.area = e.ok ? TriArea(e.p) / TriArea(SRGBP) : 0.f;
    e.gamOk = ed[23] != 0xFF; e.gamma = e.gamOk ? (ed[23] + 100) / 100.f : 2.2f;
    if (e.gamma < 1.6f || e.gamma > 3.0f) { e.gamOk = false; e.gamma = 2.2f; }
    return e;
}
// ---- colour layer part: six colours, richness, wide-gamut taming (row vectors: out = in * M)
static bool Inv3(const float m[3][3], float o[3][3]) {
    float d = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) + m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
    if (fabsf(d) < 1e-9f) return false;
    float id = 1.f / d;
    o[0][0] = (m[1][1] * m[2][2] - m[1][2] * m[2][1]) * id; o[0][1] = (m[0][2] * m[2][1] - m[0][1] * m[2][2]) * id; o[0][2] = (m[0][1] * m[1][2] - m[0][2] * m[1][1]) * id;
    o[1][0] = (m[1][2] * m[2][0] - m[1][0] * m[2][2]) * id; o[1][1] = (m[0][0] * m[2][2] - m[0][2] * m[2][0]) * id; o[1][2] = (m[0][2] * m[1][0] - m[0][0] * m[1][2]) * id;
    o[2][0] = (m[1][0] * m[2][1] - m[1][1] * m[2][0]) * id; o[2][1] = (m[0][1] * m[2][0] - m[0][0] * m[2][1]) * id; o[2][2] = (m[0][0] * m[1][1] - m[0][1] * m[1][0]) * id;
    return true;
}
static void Mul3(const float a[3][3], const float b[3][3], float o[3][3]) {
    float t[3][3];
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) t[i][j] = a[i][0] * b[0][j] + a[i][1] * b[1][j] + a[i][2] * b[2][j];
    memcpy(o, t, sizeof t);
}
static void PrimToXYZ(const float* p, float M[3][3]) {                   // column form: XYZ = M * rgb
    float S[3][3];
    for (int c = 0; c < 3; c++) { float x = p[c * 2], y = std::max(1e-4f, p[c * 2 + 1]); S[0][c] = x / y; S[1][c] = 1.f; S[2][c] = (1.f - x - y) / y; }
    float W[3] = { p[6] / p[7], 1.f, (1.f - p[6] - p[7]) / p[7] }, Si[3][3];
    if (!Inv3(S, Si)) { memset(M, 0, sizeof(float) * 9); M[0][0] = M[1][1] = M[2][2] = 1.f; return; }
    float s[3]; for (int r = 0; r < 3; r++) s[r] = Si[r][0] * W[0] + Si[r][1] * W[1] + Si[r][2] * W[2];
    for (int r = 0; r < 3; r++) for (int c = 0; c < 3; c++) M[r][c] = S[r][c] * s[c];
}
static void TunAdjust(const float* c, float hueDeg, float sat, float lum, float o[3]) {
    float m = (c[0] + c[1] + c[2]) / 3.f, v[3] = { c[0] - m, c[1] - m, c[2] - m };
    float a = hueDeg * 3.14159265f / 180.f, ca = cosf(a), sa = sinf(a), k = 0.57735027f;
    float cr[3] = { k * (v[2] - v[1]), k * (v[0] - v[2]), k * (v[1] - v[0]) };   // axis (1,1,1)/sqrt3 cross v
    for (int i = 0; i < 3; i++) o[i] = (m + sat * (v[i] * ca + cr[i] * sa)) * lum;
}
static bool TuneMat(const float* t, int mon, float M[3][3]) {
    bool any = fabsf(t[TU_SAT] - 100.f) > 0.01f || t[TU_GAMUT] > 0.01f;
    for (int k = TU_COL; k < TU_COL + 18; k++) if (fabsf(t[k]) > 0.01f) any = true;
    memset(M, 0, sizeof(float) * 9); M[0][0] = M[1][1] = M[2][2] = 1.f;
    if (!any) return false;
    // six colours: least-squares fit of one matrix that moves each colour where you asked, keeping grays neutral
    static const float base[6][3] = { { 1, 0, 0 }, { 1, 1, 0 }, { 0, 1, 0 }, { 0, 1, 1 }, { 0, 0, 1 }, { 1, 0, 1 } };
    float A[3][3] = {}, Bm[3][3] = {};
    auto add = [&](const float* c, const float* tg, float w) {
        for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) { A[i][j] += w * c[i] * c[j]; Bm[i][j] += w * c[i] * tg[j]; }
    };
    for (int k = 0; k < 6; k++) {
        float h = t[TU_COL + k * 3] / 100.f * 30.f, s = 1.f + 0.5f * t[TU_COL + k * 3 + 1] / 100.f, l = 1.f + 0.3f * t[TU_COL + k * 3 + 2] / 100.f, o[3];
        TunAdjust(base[k], h, s, l, o); add(base[k], o, 1.f);
        float half[3] = { base[k][0] * 0.5f + 0.25f, base[k][1] * 0.5f + 0.25f, base[k][2] * 0.5f + 0.25f };
        TunAdjust(half, h, s, 1.f + (l - 1.f) * 0.5f, o); add(half, o, 0.6f);
    }
    const float wht[3] = { 1, 1, 1 }, gry[3] = { 0.5f, 0.5f, 0.5f };
    add(wht, wht, 10.f); add(gry, gry, 10.f);
    float Ai[3][3], Mc[3][3];
    if (Inv3(A, Ai)) Mul3(Ai, Bm, Mc); else { memset(Mc, 0, sizeof Mc); Mc[0][0] = Mc[1][1] = Mc[2][2] = 1.f; }
    float s = t[TU_SAT] / 100.f, lw[3] = { 0.2126f, 0.7152f, 0.0722f }, Ms[3][3];
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) Ms[i][j] = lw[i] * (1.f - s) + (i == j ? s : 0.f);
    Mul3(Mc, Ms, M);
    const EdidI& e = MonEdid(mon);
    if (t[TU_GAMUT] > 0.01f && e.ok) {                                  // wide-gamut screens: map standard colours onto the panel's own
        float Ms2[3][3], Mp[3][3], Mpi[3][3], Cc2[3][3], G[3][3];
        PrimToXYZ(SRGBP, Ms2); PrimToXYZ(e.p, Mp);
        if (Inv3(Mp, Mpi)) {
            Mul3(Mpi, Ms2, Cc2);                                       // column form: panel = Cc2 * srgb
            float k = t[TU_GAMUT] / 100.f;
            for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) G[i][j] = (i == j ? 1.f - k : 0.f) + k * Cc2[j][i];   // transposed for row vectors
            Mul3(M, G, M);
        }
    }
    return true;
}

// ================================================================== hardware worker thread
struct AState { float g[NG]; float m[NM]; int magOn; int nv[4]; unsigned mask; float cal[MAXMON][NCAL]; int calOn; float tune[MAXMON][NTU]; int tuneOn; float tm[9]; int tmOn; };
static CRITICAL_SECTION gCS;
static volatile LONG gGammaPct = 100;                          // share of the requested gamma Windows accepted (lowest screen)
static HANDLE gEvt = nullptr, gWorkerReady = nullptr, gWorker = nullptr;
static AState gPending; static bool gPendingForce = false, gQuit = false;
static AState gLastPosted; static bool gPostedOnce = false;

static void CrashThreadInit();
static DWORD WINAPI Worker(LPVOID) {
    CrashThreadInit();
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    bool magReady = magInitP && magUninitP && magSetP && magInitP();
    gMagOk = magReady;
    SetEvent(gWorkerReady);
    std::vector<std::vector<WORD>> last(MON.size());
    int lastNV[4] = { INT_MIN, INT_MIN, INT_MIN, INT_MIN };
    MAGFX lastMat; bool matKnown = false, magActive = false;
    std::vector<HDC> dcs(MON.size(), nullptr);
    std::vector<int> pct(MON.size(), 100);
    DWORD lastApply = 0;
    for (;;) {
        WaitForSingleObject(gEvt, INFINITE);
        { DWORD el = GetTickCount() - lastApply; if (el < 14) Sleep(14 - el); }      // cap driver calls (~70/s), latest value wins
        lastApply = GetTickCount();
        EnterCriticalSection(&gCS);
        AState s = gPending; bool force = gPendingForce, quit = gQuit; gPendingForce = false;
        LeaveCriticalSection(&gCS);
        bool en = !quit;
        if (quit) force = true;
        // gamma ramps (per selected monitor)
        bool gDefault = true;
        for (int i = 0; i < NG; i++) if (fabsf(s.g[i] - GDEF[i]) > 0.01f) gDefault = false;
        for (int i = 0; i < (int)MON.size(); i++) {
            if (i < 32 && ((gHdrMask >> i) & 1)) { pct[i] = 100; last[i].clear(); continue; }   // Windows ignores gamma tables in HDR
            bool on = en && MaskOn(s.mask, i) && !gDefault;
            WORD r[3][256];
            if (!on && MON[i].ok) memcpy(r, MON[i].orig, sizeof r);
            else {
                float g[NG]; for (int k = 0; k < NG; k++) g[k] = on ? s.g[k] : (float)GDEF[k];
                for (int c = 0; c < 3; c++) for (int v = 0; v < 256; v++) r[c][v] = (WORD)(CurveF(g, c, v / 255.f) * 65535.f + 0.5f);
            }
            if (en && s.calOn && i < MAXMON && !CalDefault(s.cal[i]))      // screen matching sits under every profile
                for (int c = 0; c < 3; c++) for (int v = 0; v < 256; v++) r[c][v] = (WORD)(CalF(s.cal[i], c, r[c][v] / 65535.f) * 65535.f + 0.5f);
            if (en && s.tuneOn && i < MAXMON && !TuneGrayDefault(s.tune[i]))   // best colors sits under everything too
                for (int c = 0; c < 3; c++) for (int v = 0; v < 256; v++) r[c][v] = (WORD)(TuneF(s.tune[i], c, r[c][v] / 65535.f) * 65535.f + 0.5f);
            if (!force && last[i].size() == 768 && !memcmp(last[i].data(), r, sizeof r)) continue;
            if (!dcs[i]) dcs[i] = CreateDCW(MON[i].dev.c_str(), nullptr, nullptr, nullptr);
            bool ok = dcs[i] && SetDeviceGammaRamp(dcs[i], r);
            if (!ok) { if (dcs[i]) DeleteDC(dcs[i]); dcs[i] = CreateDCW(MON[i].dev.c_str(), nullptr, nullptr, nullptr); ok = dcs[i] && SetDeviceGammaRamp(dcs[i], r); }
            float applied = 1.f;
            if (!ok && dcs[i]) {
                // Windows rejected it (gamma limit): find the strongest blend toward a plain ramp it accepts
                float lo = 0.f, hi = 1.f; WORD tr[3][256];
                for (int it = 0; it < 7; it++) {
                    float mid = (lo + hi) * 0.5f;
                    for (int c = 0; c < 3; c++) for (int v = 0; v < 256; v++) {
                        float base = v * 257.f; tr[c][v] = (WORD)std::max(0.f, std::min(65535.f, base + (r[c][v] - base) * mid + 0.5f));
                    }
                    if (SetDeviceGammaRamp(dcs[i], tr)) lo = mid; else hi = mid;
                }
                for (int c = 0; c < 3; c++) for (int v = 0; v < 256; v++) {
                    float base = v * 257.f; tr[c][v] = (WORD)std::max(0.f, std::min(65535.f, base + (r[c][v] - base) * lo + 0.5f));
                }
                SetDeviceGammaRamp(dcs[i], tr);
                applied = lo;
            }
            pct[i] = (int)lroundf(applied * 100.f);
            last[i].assign(&r[0][0], &r[0][0] + 768);
        }
        { int mn = 100; for (int i = 0; i < (int)MON.size(); i++) mn = std::min(mn, pct[i]); InterlockedExchange(&gGammaPct, mn); }
        // GPU vibrance (per selected monitor)
        for (size_t d = 0; d < NV.size() && d < 4; d++) {
            int lv = NV[d].orig;
            if (en && s.nv[d] >= 0 && MaskOn(s.mask, NV[d].mon)) lv = s.nv[d];
            lv = std::max(NV[d].mn, std::min(NV[d].mx, lv));
            if (force || lastNV[d] != lv) { SetVib(NV[d], lv); lastNV[d] = lv; }
        }
        // color matrix (Windows applies it to every screen)
        if (magReady) {
            bool on = en && (s.magOn || s.tmOn);
            MAGFX e;
            if (on && s.magOn) BuildMatF(s.m, e);
            else { memset(&e, 0, sizeof e); for (int i = 0; i < 5; i++) e.t[i][i] = 1.f; }
            if (on && s.tmOn) {                                         // best colors: profile first, then the screen's colour fix
                MAGFX o = e;
                for (int r = 0; r < 5; r++) for (int j = 0; j < 3; j++) o.t[r][j] = e.t[r][0] * s.tm[0 * 3 + j] + e.t[r][1] * s.tm[1 * 3 + j] + e.t[r][2] * s.tm[2 * 3 + j];
                e = o;
            }
            if (on || magActive || force) {
                if (force || !matKnown || memcmp(&e, &lastMat, sizeof e)) { magSetP(&e); lastMat = e; matKnown = true; }
                magActive = on;
            }
        }
        if (quit) break;
    }
    for (HDC dc : dcs) if (dc) DeleteDC(dc);
    if (magReady) magUninitP();
    return 0;
}
static void PostState(const AState& s, bool force) {
    if (!force && gPostedOnce && !memcmp(&s, &gLastPosted, sizeof s)) return;
    EnterCriticalSection(&gCS);
    gPending = s; if (force) gPendingForce = true;
    LeaveCriticalSection(&gCS);
    gLastPosted = s; gPostedOnce = true;
    SetEvent(gEvt);
}

// ================================================================== safe exit watchdog
// A tiny copy of Vitality waits in the background. If Vitality ends without a clean exit
// (crash, Task Manager), it puts every screen's gamma and GPU vibrance back to how they were.
// The color layer needs nothing: Windows removes it when the process ends.
struct GuardShm {
    LONG clean, nMon, nGpu, crashed;
    wchar_t dev[MAXMON][32]; WORD ramp[MAXMON][3][256]; BYTE rampOk[MAXMON];
    int gpuVendor[4], gpuOrig[4]; wchar_t gpuName[4][96];
    DWORD modeW[MAXMON], modeH[MAXMON], modeHz[MAXMON], modeFix[MAXMON]; BYTE modeOk[MAXMON];
};
struct StartMode; static void GuardModes(GuardShm* g);
static HANDLE gGuardMap = nullptr, gGuardProc = nullptr; static GuardShm* gGuardShm = nullptr; static bool gGuardOn = true; static GuardShm* gGuardShmCrash = nullptr;
static void CopyW(wchar_t* dst, size_t cap, const std::wstring& s) {
    size_t n = std::min(cap - 1, s.size()); memcpy(dst, s.c_str(), n * sizeof(wchar_t)); dst[n] = 0;
}
static std::wstring GuardName(DWORD pid) { return L"Local\\VitalityGuard" + std::to_wstring(pid); }
static void GuardArm() {
    if (!gGuardShm) {
        gGuardMap = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(GuardShm), GuardName(GetCurrentProcessId()).c_str());
        if (!gGuardMap) return;
        gGuardShm = (GuardShm*)MapViewOfFile(gGuardMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(GuardShm));
        if (!gGuardShm) return;
        memset(gGuardShm, 0, sizeof(GuardShm));
        gGuardShmCrash = gGuardShm;
        int n = std::min((int)MON.size(), MAXMON);
        for (int i = 0; i < n; i++) {
            CopyW(gGuardShm->dev[i], 32, MON[i].dev);
            memcpy(gGuardShm->ramp[i], MON[i].orig, sizeof MON[i].orig);
            gGuardShm->rampOk[i] = MON[i].ok ? 1 : 0;
        }
        gGuardShm->nMon = n;
        int g = std::min((int)NV.size(), 4);
        for (int d = 0; d < g; d++) { gGuardShm->gpuVendor[d] = NV[d].vendor; gGuardShm->gpuOrig[d] = NV[d].orig; CopyW(gGuardShm->gpuName[d], 96, NV[d].name); }
        gGuardShm->nGpu = g;
    }
    GuardModes(gGuardShm);
    InterlockedExchange(&gGuardShm->clean, 0);
    if (gGuardProc && WaitForSingleObject(gGuardProc, 0) == WAIT_TIMEOUT) return;
    if (gGuardProc) { CloseHandle(gGuardProc); gGuardProc = nullptr; }
    wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring cl = L"\"" + std::wstring(exe) + L"\" --guard " + std::to_wstring(GetCurrentProcessId());
    std::vector<wchar_t> buf(cl.begin(), cl.end()); buf.push_back(0);
    STARTUPINFOW si; memset(&si, 0, sizeof si); si.cb = sizeof si;
    PROCESS_INFORMATION pi; memset(&pi, 0, sizeof pi);
    if (CreateProcessW(exe, buf.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread); gGuardProc = pi.hProcess;
    }
}
static void GuardDisarm() { if (gGuardShm) InterlockedExchange(&gGuardShm->clean, 1); }

// ================================================================== crash reports
// If Vitality ever crashes, a short report (what went wrong and where) and a minidump are written to
// %LOCALAPPDATA%\Vitality\crashes. The watchdog then puts the screens back and offers a restart.
// Everything the crash path needs is prepared at startup, so it never has to load or allocate much.
typedef BOOL (WINAPI *PFN_MDWD)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE, PMINIDUMP_EXCEPTION_INFORMATION, PMINIDUMP_USER_STREAM_INFORMATION, PMINIDUMP_CALLBACK_INFORMATION);
typedef BOOL (WINAPI *PFN_SW64)(DWORD, HANDLE, HANDLE, LPSTACKFRAME64, PVOID, PREAD_PROCESS_MEMORY_ROUTINE64, PFUNCTION_TABLE_ACCESS_ROUTINE64, PGET_MODULE_BASE_ROUTINE64, PTRANSLATE_ADDRESS_ROUTINE64);
typedef BOOL (WINAPI *PFN_SYMINIT)(HANDLE, PCSTR, BOOL);
typedef DWORD (WINAPI *PFN_SYMOPT)(DWORD);
typedef BOOL (WINAPI *PFN_SYMFROM)(HANDLE, DWORD64, PDWORD64, PSYMBOL_INFO);
static PFN_MDWD pMiniDump = nullptr; static PFN_SW64 pStackWalk = nullptr; static PFN_SYMINIT pSymInit = nullptr; static PFN_SYMOPT pSymOpt = nullptr;
static PFN_SYMFROM pSymFrom = nullptr; static PFUNCTION_TABLE_ACCESS_ROUTINE64 pSymFta = nullptr; static PGET_MODULE_BASE_ROUTINE64 pSymMb = nullptr;
static wchar_t gCrashDir[MAX_PATH] = {}; static char gCrashOs[96] = "Windows";
static DWORD gMainTid = 0, gWorkerTid = 0; static volatile LONG gVidTid = 0;
static void CrashState(char* out, size_t cap);                         // what Vitality was showing (defined near the end)
static bool CrashDirInit() {                                            // %LOCALAPPDATA%\Vitality\crashes
    wchar_t b[MAX_PATH];
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA | CSIDL_FLAG_CREATE, nullptr, 0, b))) return false;
    std::wstring d = std::wstring(b) + L"\\Vitality"; CreateDirectoryW(d.c_str(), nullptr);
    d += L"\\crashes"; CreateDirectoryW(d.c_str(), nullptr);
    if (d.size() >= MAX_PATH - 40) return false;
    wcscpy(gCrashDir, d.c_str());
    return true;
}
static void CrashPrune() {                                              // keep the newest 5 reports (and only 2 of the big dumps)
    auto prune = [](const wchar_t* pat, size_t keep, bool skipFull) {
        std::vector<std::wstring> names; WIN32_FIND_DATAW fd;
        HANDLE f = FindFirstFileW((std::wstring(gCrashDir) + L"\\" + pat).c_str(), &fd);
        if (f == INVALID_HANDLE_VALUE) return;
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            std::wstring nm = fd.cFileName;
            if (skipFull && nm.find(L"-full.") != std::wstring::npos) continue;
            names.push_back(nm);
        } while (FindNextFileW(f, &fd));
        FindClose(f);
        std::sort(names.begin(), names.end());                          // names carry the date, oldest first
        for (size_t i = 0; i + keep < names.size(); i++) DeleteFileW((std::wstring(gCrashDir) + L"\\" + names[i]).c_str());
    };
    prune(L"crash-*.txt", 5, false); prune(L"crash-*.dmp", 5, true); prune(L"crash-*-full.dmp", 2, false); prune(L"watch-*.txt", 5, false);
}
static void CrashPut(char* buf, size_t cap, size_t& n, const char* fmt, ...) {
    if (n + 1 >= cap) return;
    va_list a; va_start(a, fmt); int k = vsnprintf(buf + n, cap - n, fmt, a); va_end(a);
    if (k > 0) n = std::min(cap - 1, n + (size_t)k);
}
static const char* CrashName(DWORD c) {
    switch (c) {
    case EXCEPTION_ACCESS_VIOLATION: return "access violation (used memory that isn't there)";
    case EXCEPTION_STACK_OVERFLOW: return "stack overflow";
    case EXCEPTION_INT_DIVIDE_BY_ZERO: return "divide by zero";
    case EXCEPTION_ILLEGAL_INSTRUCTION: return "illegal instruction";
    case EXCEPTION_IN_PAGE_ERROR: return "in-page error (file or disk)";
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED: return "array bounds";
    case EXCEPTION_DATATYPE_MISALIGNMENT: return "misaligned data";
    case EXCEPTION_PRIV_INSTRUCTION: return "privileged instruction";
    case 0xC0000409: return "stack buffer overrun / fast fail";
    case 0xC0000374: return "heap corruption";
    case 0xE06D7363: return "unhandled C++ exception";
    case 0xE0000BAD: return "std::terminate (uncaught exception)";
    }
    return "unknown";
}
static void CrashWhere(DWORD64 a, char* out, size_t cap) {
    HMODULE m = nullptr; char mod[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)(ULONG_PTR)a, &m) && m) {
        char full[MAX_PATH] = {};
        if (GetModuleFileNameA(m, full, MAX_PATH)) { const char* b = strrchr(full, '\\'); strncpy(mod, b ? b + 1 : full, MAX_PATH - 1); mod[MAX_PATH - 1] = 0; }
    }
    char sym[300] = "";
    if (pSymFrom) {
        static DWORD64 sbuf[(sizeof(SYMBOL_INFO) + 256 + 7) / 8];
        SYMBOL_INFO* si = (SYMBOL_INFO*)sbuf; memset(sbuf, 0, sizeof sbuf); si->SizeOfStruct = sizeof(SYMBOL_INFO); si->MaxNameLen = 255;
        DWORD64 disp = 0;
        if (pSymFrom(GetCurrentProcess(), a, &disp, si)) snprintf(sym, sizeof sym, "   %s +0x%llx", si->Name, (unsigned long long)disp);
    }
    snprintf(out, cap, "%s+0x%llx%s", mod, (unsigned long long)(a - (DWORD64)(ULONG_PTR)m), sym);
}
static void CrashDump(const wchar_t* path, EXCEPTION_POINTERS* ep, MINIDUMP_TYPE type) {
    if (!pMiniDump) return;
    HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    MINIDUMP_EXCEPTION_INFORMATION mi; mi.ThreadId = GetCurrentThreadId(); mi.ExceptionPointers = ep; mi.ClientPointers = FALSE;
    pMiniDump(GetCurrentProcess(), GetCurrentProcessId(), f, type, &mi, nullptr, nullptr);
    CloseHandle(f);
}
static volatile LONG gCrashDone = 0;
static LONG WINAPI CrashFilter(EXCEPTION_POINTERS* ep) {
    static volatile LONG once = 0;
    if (InterlockedExchange(&once, 1)) {                                // another thread is already writing the report: let it finish
        for (int i = 0; i < 6000 && !gCrashDone; i++) Sleep(100);       // (the big dump can take a while; never cut it off)
        return EXCEPTION_EXECUTE_HANDLER;
    }
    if (gGuardShmCrash) InterlockedExchange(&gGuardShmCrash->crashed, 1);
    if (!gCrashDir[0] || !ep || !ep->ExceptionRecord) { gCrashDone = 1; return EXCEPTION_EXECUTE_HANDLER; }
    SYSTEMTIME st; GetLocalTime(&st);
    static wchar_t base[MAX_PATH + 64], path[MAX_PATH + 80];
    swprintf(base, MAX_PATH + 64, L"%ls\\crash-%04u%02u%02u-%02u%02u%02u", gCrashDir, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    // 1) the short text report (fast)
    static char txt[24576]; size_t n = 0; const size_t cap = sizeof txt;
    static char where[512];
    const EXCEPTION_RECORD* er = ep->ExceptionRecord;
    DWORD tid = GetCurrentThreadId();
    const char* th = tid == gMainTid ? "main (window)" : tid == gWorkerTid ? "worker (screen color)" : tid == (DWORD)gVidTid ? "video backdrop" : "other";
    CrashPut(txt, cap, n, "Vitality crash report\r\n%04u-%02u-%02u %02u:%02u:%02u   %s\r\n\r\n", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, gCrashOs);
    CrashPut(txt, cap, n, "What:   0x%08lX  %s\r\n", (unsigned long)er->ExceptionCode, CrashName(er->ExceptionCode));
    CrashWhere((DWORD64)(ULONG_PTR)er->ExceptionAddress, where, sizeof where);
    CrashPut(txt, cap, n, "Where:  %s\r\n", where);
    if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2)
        CrashPut(txt, cap, n, "        tried to %s address 0x%llx\r\n", er->ExceptionInformation[0] == 1 ? "write" : er->ExceptionInformation[0] == 8 ? "run" : "read", (unsigned long long)er->ExceptionInformation[1]);
    CrashPut(txt, cap, n, "Thread: %s (id %lu)\r\n", th, (unsigned long)tid);
    {   // memory in use: a leak shows up here as a big number
        struct PMC { DWORD cb, faults; SIZE_T peakWs, ws, qpp, qp, qnpp, qnp, pagefile, peakPagefile, priv; } pm; memset(&pm, 0, sizeof pm); pm.cb = sizeof pm;
        typedef BOOL (WINAPI *PFN_GPMI)(HANDLE, void*, DWORD);
        PFN_GPMI gpmi = (PFN_GPMI)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "K32GetProcessMemoryInfo");
        if (gpmi && gpmi(GetCurrentProcess(), &pm, sizeof pm))
            CrashPut(txt, cap, n, "Memory: %llu MB private, %llu MB working set, %lu handles, %lu GDI objects\r\n", (unsigned long long)(pm.priv >> 20), (unsigned long long)(pm.ws >> 20),
                     (unsigned long)[]() { DWORD c = 0; GetProcessHandleCount(GetCurrentProcess(), &c); return c; }(), (unsigned long)GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS));
    }
    { static char state[1024]; state[0] = 0; CrashState(state, sizeof state); CrashPut(txt, cap, n, "State:  %s\r\n", state); }
    CrashPut(txt, cap, n, "\r\nCall stack:\r\n");
    if (pStackWalk && pSymFta && pSymMb && ep->ContextRecord) {
        if (pSymOpt) pSymOpt(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_NO_PROMPTS);
        if (pSymInit) pSymInit(GetCurrentProcess(), nullptr, TRUE);
        static CONTEXT ctx; ctx = *ep->ContextRecord;
        STACKFRAME64 sf; memset(&sf, 0, sizeof sf); DWORD mach;
#if defined(_M_X64) || defined(__x86_64__)
        mach = IMAGE_FILE_MACHINE_AMD64; sf.AddrPC.Offset = ctx.Rip; sf.AddrFrame.Offset = ctx.Rbp; sf.AddrStack.Offset = ctx.Rsp;
#elif defined(_M_ARM64) || defined(__aarch64__)
        mach = IMAGE_FILE_MACHINE_ARM64; sf.AddrPC.Offset = ctx.Pc; sf.AddrFrame.Offset = ctx.Fp; sf.AddrStack.Offset = ctx.Sp;
#else
        mach = IMAGE_FILE_MACHINE_I386; sf.AddrPC.Offset = ctx.Eip; sf.AddrFrame.Offset = ctx.Ebp; sf.AddrStack.Offset = ctx.Esp;
#endif
        sf.AddrPC.Mode = sf.AddrFrame.Mode = sf.AddrStack.Mode = AddrModeFlat;
        for (int i = 0; i < 48; i++) {
            if (!pStackWalk(mach, GetCurrentProcess(), GetCurrentThread(), &sf, &ctx, nullptr, pSymFta, pSymMb, nullptr) || !sf.AddrPC.Offset) break;
            CrashWhere(sf.AddrPC.Offset, where, sizeof where);
            CrashPut(txt, cap, n, "  %2d  %s\r\n", i, where);
        }
    } else CrashPut(txt, cap, n, "  (dbghelp.dll not available)\r\n");
    CrashPut(txt, cap, n, "\r\nIf you report this, send this file and the .dmp next to it (the -full.dmp too if it isn't too big).\r\n");
    swprintf(path, MAX_PATH + 80, L"%ls.txt", base);
    HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) { DWORD wr = 0; WriteFile(f, txt, (DWORD)n, &wr, nullptr); CloseHandle(f); }
    // 2) a small dump: every thread's stack and the modules (a few MB, written in about a second)
    swprintf(path, MAX_PATH + 80, L"%ls.dmp", base);
    CrashDump(path, ep, (MINIDUMP_TYPE)(MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules | MiniDumpWithIndirectlyReferencedMemory | MiniDumpWithFullMemoryInfo | MiniDumpWithHandleData | MiniDumpIgnoreInaccessibleMemory));
    // 3) the big one with the heap, for hunting memory damage
    swprintf(path, MAX_PATH + 80, L"%ls-full.dmp", base);
    CrashDump(path, ep, (MINIDUMP_TYPE)(MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules | MiniDumpWithIndirectlyReferencedMemory | MiniDumpWithPrivateReadWriteMemory | MiniDumpWithDataSegs | MiniDumpWithFullMemoryInfo | MiniDumpWithHandleData | MiniDumpIgnoreInaccessibleMemory));
    gCrashDone = 1;
    return EXCEPTION_EXECUTE_HANDLER;
}

// ================================================================== memory watch (diagnostics)
// Three crash dumps showed the same damage: one value inside Windows' DirectWrite factory (the pointer
// to its second method table) was off by exactly one, and the next text draw crashed. A hardware data
// breakpoint on that value names whoever writes it (call stack in the crashes folder), and the value is
// put back right away so Vitality keeps running. A per-frame check catches writes the breakpoint can't see.
static volatile ULONG_PTR gWatchAddr = 0; static ULONG_PTR gWatchVal = 0; static volatile LONG gWatchHits = 0;
static volatile ULONG_PTR gWatchAddr2 = 0; static ULONG_PTR gWatchVal2 = 0;   // a second spot: Windows' shared DirectWrite factory (Direct2D uses it)
static std::vector<DWORD> gWatchTids; static DWORD gWatchScan = 0;
static ULONG_PTR gWatchWas = 0;                                         // the value the report compares against (either watched spot)
static void WatchReport(CONTEXT* ctxIn, const char* how, ULONG_PTR seen) {
    if (!gCrashDir[0]) return;
    SYSTEMTIME st; GetLocalTime(&st);
    wchar_t path[MAX_PATH + 80];
    swprintf(path, MAX_PATH + 80, L"%ls\\watch-%04u%02u%02u-%02u%02u%02u.txt", gCrashDir, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    static char txt[16384]; static char where[512]; size_t n = 0; const size_t cap = sizeof txt;
    CrashPut(txt, cap, n, "Vitality memory watch\r\n%04u-%02u-%02u %02u:%02u:%02u   %s\r\n\r\n", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, gCrashOs);
    CrashPut(txt, cap, n, "The watched DirectWrite value changed: 0x%llx -> 0x%llx (%s). It was put back.\r\n", (unsigned long long)gWatchWas, (unsigned long long)seen, how);
    DWORD tid = GetCurrentThreadId();
    CrashPut(txt, cap, n, "Thread: %s (id %lu)\r\n", tid == gMainTid ? "main (window)" : tid == gWorkerTid ? "worker (screen color)" : tid == (DWORD)gVidTid ? "video backdrop" : "other", (unsigned long)tid);
    { static char state[1024]; state[0] = 0; CrashState(state, sizeof state); CrashPut(txt, cap, n, "State:  %s\r\n", state); }
    if (ctxIn && pStackWalk && pSymFta && pSymMb) {
        if (pSymOpt) pSymOpt(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_NO_PROMPTS);
        static bool symOn = false; if (!symOn && pSymInit) { pSymInit(GetCurrentProcess(), nullptr, TRUE); symOn = true; }
        static CONTEXT ctx; ctx = *ctxIn;
        STACKFRAME64 sf; memset(&sf, 0, sizeof sf); DWORD mach;
#if defined(_M_X64) || defined(__x86_64__)
        mach = IMAGE_FILE_MACHINE_AMD64; sf.AddrPC.Offset = ctx.Rip; sf.AddrFrame.Offset = ctx.Rbp; sf.AddrStack.Offset = ctx.Rsp;
#elif defined(_M_ARM64) || defined(__aarch64__)
        mach = IMAGE_FILE_MACHINE_ARM64; sf.AddrPC.Offset = ctx.Pc; sf.AddrFrame.Offset = ctx.Fp; sf.AddrStack.Offset = ctx.Sp;
#else
        mach = IMAGE_FILE_MACHINE_I386; sf.AddrPC.Offset = ctx.Eip; sf.AddrFrame.Offset = ctx.Ebp; sf.AddrStack.Offset = ctx.Esp;
#endif
        sf.AddrPC.Mode = sf.AddrFrame.Mode = sf.AddrStack.Mode = AddrModeFlat;
        CrashPut(txt, cap, n, "\r\nWho wrote it (the instruction just before the first line):\r\n");
        for (int i = 0; i < 40; i++) {
            if (!pStackWalk(mach, GetCurrentProcess(), GetCurrentThread(), &sf, &ctx, nullptr, pSymFta, pSymMb, nullptr) || !sf.AddrPC.Offset) break;
            CrashWhere(sf.AddrPC.Offset, where, sizeof where);
            CrashPut(txt, cap, n, "  %2d  %s\r\n", i, where);
        }
    } else CrashPut(txt, cap, n, "\r\nNo call stack: the change happened outside any watched thread (or by the GPU driver).\r\n");
    HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) { DWORD wr = 0; WriteFile(f, txt, (DWORD)n, &wr, nullptr); CloseHandle(f); }
}
static LONG CALLBACK WatchVeh(EXCEPTION_POINTERS* ep) {
    DWORD64 d6 = ep->ContextRecord->Dr6;
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP || !gWatchAddr || !(d6 & 3)) return EXCEPTION_CONTINUE_SEARCH;
    ep->ContextRecord->Dr6 = 0;
    volatile ULONG_PTR* spot[2] = { (volatile ULONG_PTR*)gWatchAddr, (volatile ULONG_PTR*)gWatchAddr2 };
    ULONG_PTR good[2] = { gWatchVal, gWatchVal2 };
    for (int q = 0; q < 2; q++) {
        if (!spot[q] || !(d6 & (1ull << q))) continue;
        ULONG_PTR now = *spot[q];
        if (now == good[q]) continue;
        LONG hit = InterlockedIncrement(&gWatchHits);
        gWatchWas = good[q];
        if (hit <= 3) WatchReport(ep->ContextRecord, q ? "caught by the data breakpoint (Windows' shared DirectWrite factory)" : "caught by the data breakpoint", now);
        if (hit == 1 && gCrashDir[0]) {                                 // the exact moment, for a closer look: a small dump and the two DLLs involved
            SYSTEMTIME st; GetLocalTime(&st); wchar_t pth[MAX_PATH + 80];
            swprintf(pth, MAX_PATH + 80, L"%ls\\watch-%04u%02u%02u-%02u%02u%02u.dmp", gCrashDir, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
            CrashDump(pth, ep, (MINIDUMP_TYPE)(MiniDumpWithThreadInfo | MiniDumpWithIndirectlyReferencedMemory | MiniDumpWithUnloadedModules | MiniDumpIgnoreInaccessibleMemory));
            const wchar_t* dl[2] = { L"DWrite.dll", L"d2d1.dll" };
            for (auto nm : dl) {
                HMODULE m = GetModuleHandleW(nm); wchar_t src[MAX_PATH] = {};
                if (m && GetModuleFileNameW(m, src, MAX_PATH)) { swprintf(pth, MAX_PATH + 80, L"%ls\\%ls", gCrashDir, nm); CopyFileW(src, pth, TRUE); }
            }
        }
        // Running under Visual Studio: stop RIGHT HERE. The call stack under this frame is whoever just damaged the value
        // (with Microsoft's symbols on, the Windows functions show by name). Press Continue afterwards: it gets repaired.
        if (IsDebuggerPresent()) __debugbreak();
        *spot[q] = good[q];                                             // repair (this write trips the breakpoint again, harmlessly)
    }
    return EXCEPTION_CONTINUE_EXECUTION;
}
static bool WatchSetThread(HANDLE th) {
    CONTEXT c; memset(&c, 0, sizeof c); c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    if (!GetThreadContext(th, &c)) return false;
    c.Dr0 = gWatchAddr;                                                 // break on any 8-byte write to either address
    c.Dr7 = (c.Dr7 & ~((DWORD64)0x3 | ((DWORD64)0xF << 16))) | 1 | ((DWORD64)1 << 16) | ((DWORD64)2 << 18);
    if (gWatchAddr2) { c.Dr1 = gWatchAddr2; c.Dr7 = (c.Dr7 & ~((DWORD64)0xC | ((DWORD64)0xF << 20))) | 4 | ((DWORD64)1 << 20) | ((DWORD64)2 << 22); }
    c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    return SetThreadContext(th, &c) != 0;
}
static void WatchScanThreads() {                                        // arm every thread of ours that isn't armed yet (new threads too)
    if (!gWatchAddr) return;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    THREADENTRY32 te; te.dwSize = sizeof te; DWORD me = GetCurrentProcessId(), self = GetCurrentThreadId();
    if (Thread32First(snap, &te)) do {
        if (te.th32OwnerProcessID != me || te.th32ThreadID == self) continue;
        if (std::find(gWatchTids.begin(), gWatchTids.end(), te.th32ThreadID) != gWatchTids.end()) continue;
        HANDLE th = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID);
        if (!th) continue;
        if (SuspendThread(th) != (DWORD)-1) { if (WatchSetThread(th)) gWatchTids.push_back(te.th32ThreadID); ResumeThread(th); }
        CloseHandle(th);
    } while (Thread32Next(snap, &te));
    CloseHandle(snap);
    if (gWatchTids.size() > 4000) gWatchTids.erase(gWatchTids.begin(), gWatchTids.begin() + 2000);
}
static DWORD WINAPI WatchArmMain(LPVOID p) {                           // a thread can't set its own debug registers: a helper does it for the window thread
    HANDLE th = (HANDLE)p;
    if (SuspendThread(th) != (DWORD)-1) { WatchSetThread(th); ResumeThread(th); }
    return 0;
}
static void WatchArm(void* obj, void* obj2 = nullptr) {               // (also under Visual Studio: it only uses these registers for data breakpoints you set)
    if (!obj) return;
    gWatchAddr = (ULONG_PTR)obj + 8; gWatchVal = *(ULONG_PTR*)gWatchAddr;
    if (obj2 && obj2 != obj) { gWatchAddr2 = (ULONG_PTR)obj2 + 8; gWatchVal2 = *(ULONG_PTR*)gWatchAddr2; }
    AddVectoredExceptionHandler(1, WatchVeh);
    HANDLE me = nullptr;
    if (DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &me, THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, 0)) {
        HANDLE h = CreateThread(nullptr, 0, WatchArmMain, me, 0, nullptr);
        if (h) { WaitForSingleObject(h, 2000); CloseHandle(h); }
        CloseHandle(me);
    }
    gWatchTids.push_back(GetCurrentThreadId());
    WatchScanThreads();
}
static void WatchTick() {                                               // once a frame: check (and repair) the value; arm new threads now and then
    if (!gWatchAddr) return;
    ULONG_PTR now = *(volatile ULONG_PTR*)gWatchAddr;
    if (now != gWatchVal) {
        gWatchWas = gWatchVal;
        if (InterlockedIncrement(&gWatchHits) <= 3) WatchReport(nullptr, "found by the per-frame check", now);
        *(volatile ULONG_PTR*)gWatchAddr = gWatchVal;
    }
    if (gWatchAddr2) {
        ULONG_PTR n2 = *(volatile ULONG_PTR*)gWatchAddr2;
        if (n2 != gWatchVal2) {
            gWatchWas = gWatchVal2;
            if (InterlockedIncrement(&gWatchHits) <= 3) WatchReport(nullptr, "found by the per-frame check (Windows' shared DirectWrite factory)", n2);
            *(volatile ULONG_PTR*)gWatchAddr2 = gWatchVal2;
        }
    }
    DWORD t = GetTickCount();
    if (t - gWatchScan > 3000) { gWatchScan = t; WatchScanThreads(); }
}
static void CrashTerminate() { RaiseException(0xE0000BAD, EXCEPTION_NONCONTINUABLE, 0, nullptr); }
static void CrashThreadInit() {                                         // per thread: room to report a stack overflow, and catch std::terminate
    ULONG g = 64 * 1024; SetThreadStackGuarantee(&g);
    std::set_terminate(CrashTerminate);
}
static void CrashInit() {
    gMainTid = GetCurrentThreadId();
    if (!CrashDirInit()) return;
    HMODULE dh = LoadLibraryW(L"dbghelp.dll");
    if (dh) {
        pMiniDump = (PFN_MDWD)GetProcAddress(dh, "MiniDumpWriteDump"); pStackWalk = (PFN_SW64)GetProcAddress(dh, "StackWalk64");
        pSymInit = (PFN_SYMINIT)GetProcAddress(dh, "SymInitialize"); pSymOpt = (PFN_SYMOPT)GetProcAddress(dh, "SymSetOptions");
        pSymFrom = (PFN_SYMFROM)GetProcAddress(dh, "SymFromAddr");
        pSymFta = (PFUNCTION_TABLE_ACCESS_ROUTINE64)GetProcAddress(dh, "SymFunctionTableAccess64"); pSymMb = (PGET_MODULE_BASE_ROUTINE64)GetProcAddress(dh, "SymGetModuleBase64");
    }
    {   // the real Windows version (GetVersionEx lies to apps without a manifest)
        typedef LONG (WINAPI *PFN_RGV)(OSVERSIONINFOW*);
        PFN_RGV rgv = (PFN_RGV)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
        OSVERSIONINFOW v; memset(&v, 0, sizeof v); v.dwOSVersionInfoSize = sizeof v;
        if (rgv && rgv(&v) == 0) snprintf(gCrashOs, sizeof gCrashOs, "Windows %lu.%lu build %lu", (unsigned long)v.dwMajorVersion, (unsigned long)v.dwMinorVersion, (unsigned long)v.dwBuildNumber);
    }
    SetUnhandledExceptionFilter(CrashFilter);
    CrashThreadInit();
    CrashPrune();
}
static void InitNvapi(); static void InitAdl(); static void InitMonitors();
static int GuardMain(DWORD pid) {
    HANDLE pr = OpenProcess(SYNCHRONIZE, FALSE, pid);
    HANDLE mp = OpenFileMappingW(FILE_MAP_READ, FALSE, GuardName(pid).c_str());
    const GuardShm* g = mp ? (const GuardShm*)MapViewOfFile(mp, FILE_MAP_READ, 0, 0, sizeof(GuardShm)) : nullptr;
    if (!pr || !g) return 0;
    WaitForSingleObject(pr, INFINITE);
    if (g->clean) return 0;
    SystemParametersInfoW(SPI_SETCURSORS, 0, nullptr, 0);         // normal mouse cursor back
    for (int i = 0; i < g->nMon && i < MAXMON; i++) {
        WORD r[3][256];
        if (g->rampOk[i]) memcpy(r, g->ramp[i], sizeof r);
        else for (int c = 0; c < 3; c++) for (int v = 0; v < 256; v++) r[c][v] = (WORD)(v * 257);
        HDC dc = CreateDCW(g->dev[i], nullptr, nullptr, nullptr);
        if (dc) { SetDeviceGammaRamp(dc, r); DeleteDC(dc); }
    }
    for (int i = 0; i < g->nMon && i < MAXMON; i++) {                  // display modes back to how they were
        if (!g->modeOk[i]) continue;
        DEVMODEW c; memset(&c, 0, sizeof c); c.dmSize = sizeof c;
        if (!EnumDisplaySettingsW(g->dev[i], ENUM_CURRENT_SETTINGS, &c)) continue;
        if (c.dmPelsWidth == g->modeW[i] && c.dmPelsHeight == g->modeH[i] && c.dmDisplayFrequency == g->modeHz[i] && c.dmDisplayFixedOutput == g->modeFix[i]) continue;
        DEVMODEW o; memset(&o, 0, sizeof o); o.dmSize = sizeof o;
        o.dmPelsWidth = g->modeW[i]; o.dmPelsHeight = g->modeH[i]; o.dmDisplayFrequency = g->modeHz[i]; o.dmDisplayFixedOutput = g->modeFix[i];
        o.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_DISPLAYFIXEDOUTPUT;
        if (ChangeDisplaySettingsExW(g->dev[i], &o, nullptr, CDS_UPDATEREGISTRY, nullptr) != DISP_CHANGE_SUCCESSFUL) {
            o.dmFields &= ~(DWORD)DM_DISPLAYFIXEDOUTPUT; ChangeDisplaySettingsExW(g->dev[i], &o, nullptr, CDS_UPDATEREGISTRY, nullptr);
        }
    }
    if (g->nGpu > 0) {
        InitMonitors(); InitNvapi(); InitAdl();
        for (size_t d = 0; d < NV.size(); d++) {
            int k = -1;
            for (int j = 0; j < g->nGpu && j < 4; j++) if (g->gpuVendor[j] == NV[d].vendor && NV[d].name == g->gpuName[j]) { k = j; break; }
            if (k < 0 && (int)d < g->nGpu && g->gpuVendor[d] == NV[d].vendor) k = (int)d;
            if (k >= 0) SetVib(NV[d], std::max(NV[d].mn, std::min(NV[d].mx, g->gpuOrig[k])));
        }
    }
    if (g->crashed) {                                                   // a real crash (not Task Manager): say so and offer a restart
        std::wstring msg = L"Vitality closed unexpectedly.\n\nYour screens, colors and mouse cursor have been put back.";
        if (CrashDirInit()) msg += L"\n\nA crash report was saved in:\n" + std::wstring(gCrashDir);
        msg += L"\n\nStart Vitality again?";
        if (MessageBoxW(nullptr, msg.c_str(), L"Vitality", MB_YESNO | MB_ICONWARNING | MB_SETFOREGROUND | MB_TOPMOST) == IDYES) {
            wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
            ShellExecuteW(nullptr, L"open", exe, nullptr, nullptr, SW_SHOWNORMAL);
        }
    }
    return 0;
}

// ================================================================== key binds
struct Bind { UINT mod, vk; const wchar_t* label; bool failed; };
static const int NB = 11;
static Bind BINDS[NB] = {
    { MOD_CONTROL | MOD_ALT, 'H',      L"Show / hide window",  false },
    { MOD_CONTROL | MOD_ALT, 'V',      L"Toggle effects",      false },
    { MOD_CONTROL | MOD_ALT, VK_UP,    L"Vibrance up",         false },
    { MOD_CONTROL | MOD_ALT, VK_DOWN,  L"Vibrance down",       false },
    { MOD_CONTROL | MOD_ALT, VK_PRIOR, L"Saturation up",       false },
    { MOD_CONTROL | MOD_ALT, VK_NEXT,  L"Saturation down",     false },
    { MOD_CONTROL | MOD_ALT, VK_RIGHT, L"Next profile",        false },
    { MOD_CONTROL | MOD_ALT, VK_LEFT,  L"Previous profile",    false },
    { MOD_CONTROL | MOD_ALT, 'M',      L"Compact mode",        false },
    { MOD_CONTROL | MOD_ALT, 'C',      L"Compare A/B",         false },
    { MOD_CONTROL | MOD_ALT, 'X',      L"Crosshair on / off",  false },
};
static UINT DEF_MOD[NB], DEF_VK[NB];
static HWND hWnd;
static void UnregAll() { for (int i = 0; i < NB; i++) UnregisterHotKey(hWnd, i + 1); }
static void RegAll() {
    UnregAll();
    for (int i = 0; i < NB; i++) BINDS[i].failed = BINDS[i].vk && !RegisterHotKey(hWnd, i + 1, BINDS[i].mod, BINDS[i].vk);
}
static std::wstring KeyName(UINT vk) {
    UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    bool ext = vk == VK_UP || vk == VK_DOWN || vk == VK_LEFT || vk == VK_RIGHT || vk == VK_PRIOR || vk == VK_NEXT ||
               vk == VK_HOME || vk == VK_END || vk == VK_INSERT || vk == VK_DELETE;
    LONG lp = (LONG)(sc << 16) | (ext ? (1 << 24) : 0);
    wchar_t b[64] = {};
    if (!GetKeyNameTextW(lp, b, 64)) swprintf(b, 64, L"0x%X", vk);
    std::wstring s = b; for (auto& c : s) c = (wchar_t)towupper(c);
    return s;
}
static std::wstring BindText(const Bind& b) {
    std::wstring s;
    if (b.mod & MOD_CONTROL) s += L"CTRL + ";
    if (b.mod & MOD_ALT)     s += L"ALT + ";
    if (b.mod & MOD_SHIFT)   s += L"SHIFT + ";
    if (b.mod & MOD_WIN)     s += L"WIN + ";
    return s + KeyName(b.vk);
}

// ================================================================== INI + startup
static const wchar_t* APP_VER = L"1.2.0";
// Where this copy came from. Steam and the Microsoft Store update the app themselves, so the
// GitHub update check is off there; the Store build also can't use the Run key or HKLM.
enum { CH_DIRECT, CH_STEAM, CH_STORE };
static int gChannel = CH_DIRECT;
static void DetectChannel() {
    typedef LONG (WINAPI *PFN_GCPFN)(UINT32*, PWSTR);
    PFN_GCPFN gcp = (PFN_GCPFN)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetCurrentPackageFullName");
    UINT32 len = 0;
    if (gcp && gcp(&len, nullptr) == ERROR_INSUFFICIENT_BUFFER) { gChannel = CH_STORE; return; }   // running from an MSIX package
    wchar_t exe[MAX_PATH] = {}; GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring e = exe; for (auto& ch : e) ch = (wchar_t)towlower(ch);
    std::wstring dir = e.substr(0, e.find_last_of(L"\\/") + 1);
    if (e.find(L"\\steamapps\\") != std::wstring::npos || GetEnvironmentVariableW(L"SteamAppId", nullptr, 0) > 0 ||
        GetFileAttributesW((dir + L"steam_appid.txt").c_str()) != INVALID_FILE_ATTRIBUTES) gChannel = CH_STEAM;
}
static bool SelfUpdates() { return gChannel == CH_DIRECT; }          // only the GitHub download checks GitHub
// Settings live in %APPDATA%\Vitality (never next to the exe: Program Files, Steam and the Store
// install folders are read-only). A file named "portable" next to the exe keeps the old behaviour.
static std::wstring PickIniPath() {
    wchar_t exe[MAX_PATH] = {}; GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring dir = exe; dir = dir.substr(0, dir.find_last_of(L"\\/") + 1);
    std::wstring old = dir + L"vitality.ini";
    if (gChannel == CH_DIRECT && (GetFileAttributesW((dir + L"portable").c_str()) != INVALID_FILE_ATTRIBUTES ||
                                  GetFileAttributesW((dir + L"portable.txt").c_str()) != INVALID_FILE_ATTRIBUTES)) return old;
    wchar_t b[MAX_PATH];
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_APPDATA | CSIDL_FLAG_CREATE, nullptr, 0, b))) return old;
    std::wstring d = std::wstring(b) + L"\\Vitality"; CreateDirectoryW(d.c_str(), nullptr);
    std::wstring ini = d + L"\\vitality.ini";
    if (GetFileAttributesW(ini.c_str()) == INVALID_FILE_ATTRIBUTES && GetFileAttributesW(old.c_str()) != INVALID_FILE_ATTRIBUTES)
        CopyFileW(old.c_str(), ini.c_str(), TRUE);                      // bring settings over from older versions
    return ini;
}
static void OpenCrashFolder() { if (gCrashDir[0] || CrashDirInit()) ShellExecuteW(nullptr, L"open", gCrashDir, nullptr, nullptr, SW_SHOWNORMAL); }
static int  gUpdState = 0;                     // 0 not checked, 1 up to date, 2 update available, 3 failed, 4 checking
static std::wstring gUpdTag, gUpdSeen, gHzSeen; static bool gUpdAuto = true; static int gUpdLast = 0; static HANDLE gUpdThread = nullptr;
static std::wstring gUpdUrl, gUpdSkip;                // the new version's Vitality.exe download, and a version the user chose to skip
static bool gUpdAsk = false; static volatile LONG gUpdDl = 0; static volatile float gUpdProg = 0.f; static std::wstring gUpdErr;   // gUpdDl: 0 idle, 1 downloading, 2 done, 3 failed
static std::wstring gFontPick; static int gTextPct = 100;   // chosen font ("" = automatic) and text size in percent
static bool gResStretch = false, gResRaw = false;
static bool gComp = false, gCompActive = false, gGlass = true, gGlassEdge = true;
static int gGlassLook = 1, gGlassRefr = 100, gCtlRefr = 100; static bool gBgAnim = true;
static int gGlassAmt = 60, gGlassBlur = 3, gGlassFrost = 25, gGlassGrain = 20, gGlassPanel = 45, gGlassTint = (int)0x40202030u;   // blur: 0 off, 2 acrylic, 3 liquid
static bool gLensOn = true, gLensDown = false; static int gLensSize = 120, gLensBlur = 100, gLensRefr = 100;
static int gBgSel = 1; static std::wstring gBgFile, gBgSelName; static bool gBgNeedLoad;
static std::vector<std::wstring> gBgFiles; static const int BG_CUSTOM = 10000;   // your own backdrops (gallery ids BG_CUSTOM + i)
static std::wstring BgFilesJoin() { std::wstring o; for (auto& f : gBgFiles) { if (!o.empty()) o += L'|'; o += f; } return o; }
static void BgFilesSplit(const std::wstring& v) {
    gBgFiles.clear(); size_t a = 0;
    while (a <= v.size()) { size_t b = v.find(L'|', a); if (b == std::wstring::npos) b = v.size(); if (b > a) gBgFiles.push_back(v.substr(a, b - a)); a = b + 1; }
}
static void BgListAdd(const std::wstring& p) {                          // newest first, no repeats, at most 48
    for (size_t i = 0; i < gBgFiles.size(); i++) if (_wcsicmp(gBgFiles[i].c_str(), p.c_str()) == 0) { gBgFiles.erase(gBgFiles.begin() + i); break; }
    gBgFiles.insert(gBgFiles.begin(), p);
    if (gBgFiles.size() > 48) gBgFiles.resize(48);
}
static int gBgCat = 0, gBgHover = -1; static float gBgScr = 0.f, gBgScrT = 0.f;
static std::wstring BgName(int id); static int BgFind(const std::wstring& n); static int NBg();
enum { BC_ALL, BC_GRADIENT, BC_SCENERY, BC_SPACE, BC_ABSTRACT, BC_NEON, BC_MOTION, NBC, BC_PATTERN = BC_ABSTRACT };
static const wchar_t* BCN[NBC] = { L"ALL", L"GRADIENTS", L"SCENERY", L"SPACE", L"ABSTRACT", L"NEON", L"MOTION" };
struct DMode { int w, h, hz; };
static std::vector<DMode> gCustom;                  // your own resolutions (hz 0 = best available)
static std::wstring gCustW, gCustH, gCustHz;
static std::wstring gIniBuf, gIniSec;
static void WS(const wchar_t* sec, const wchar_t* key, const std::wstring& v) {
    if (gIniSec != sec) { gIniSec = sec; gIniBuf += L"["; gIniBuf += sec; gIniBuf += L"]\r\n"; }
    gIniBuf += key; gIniBuf += L"="; gIniBuf += v; gIniBuf += L"\r\n";
}
static void WI(const wchar_t* sec, const wchar_t* key, int v) { WS(sec, key, std::to_wstring(v)); }
static void XhInitPresets(); static std::wstring XhCode(const Xh& x); static bool XhDecode(const std::wstring& text, Xh& x);
static int  RI(const wchar_t* sec, const wchar_t* key, int def) {
    wchar_t b[64] = {}; GetPrivateProfileStringW(sec, key, L"", b, 64, gIni.c_str());
    if (!b[0]) return def;
    return (int)wcstol(b, nullptr, 10);
}
static std::wstring RS(const wchar_t* sec, const wchar_t* key) { wchar_t b[1024] = {}; GetPrivateProfileStringW(sec, key, L"", b, 1024, gIni.c_str()); return b; }
static std::wstring K(const wchar_t* p, int i) { return std::wstring(p) + std::to_wstring(i); }

static void WriteIniNow() {
    gIniBuf.clear(); gIniSec.clear();
    WI(L"App", L"Count", (int)P.size()); WI(L"App", L"Current", cur);
    WI(L"App", L"Auto", gAuto); WI(L"App", L"Keep", gKeep); WI(L"App", L"Enabled", gEnabled);
    WI(L"App", L"CloseTray", gCloseTray); WI(L"App", L"StartHidden", gStartHidden); WI(L"App", L"Anim", gAnim);
    WI(L"App", L"Smooth", gSmooth); WI(L"App", L"HoverPrev", gHoverPrev); WI(L"App", L"Ambient", gAmbient); WI(L"App", L"Spot", gSpot);
    WI(L"App", L"Glow", gGlow); WI(L"App", L"ReapplyS", gReapplyS); WI(L"App", L"TransSpeed", gTransSpeed); WI(L"App", L"Intensity", gIntensity);
    WI(L"App", L"Toasts", gToasts); WI(L"App", L"HideFS", gHideFS); WI(L"App", L"Parallax", gParallax); WI(L"App", L"Compact", gWantCompact);
    WI(L"App", L"MonMask", (int)gMonMask); WI(L"App", L"CalOn", gCalOn); WI(L"App", L"MaxRanges", gExt);
    WI(L"App", L"ZoomOn", gZoomOn); WI(L"App", L"ZoomHold", gZoomHold); WI(L"App", L"ZoomSmooth", gZoomSmooth); WI(L"App", L"ZoomCircle", gZoomCircle);
    WI(L"App", L"ZoomKey", gZoomKey); WI(L"App", L"ZoomLvl", gZoomLvl); WI(L"App", L"ZoomW", gZoomW); WI(L"App", L"ZoomH", gZoomH);
    WI(L"App", L"ZoomBorder", gZoomBorder); WI(L"App", L"ZoomOffY", gZoomOffY); WI(L"App", L"ZoomFollow", gZoomFollow);
    WI(L"App", L"UpdAuto", gUpdAuto); WI(L"App", L"UpdLast", gUpdLast); WS(L"App", L"UpdSeen", gUpdSeen); WS(L"App", L"UpdSkip", gUpdSkip); WS(L"App", L"Font", gFontPick); WI(L"App", L"TextSize", gTextPct); WS(L"App", L"HzSeen", gHzSeen);
    WI(L"App", L"ResStretch", gResStretch); WI(L"App", L"Guard", gGuardOn); WI(L"App", L"ResRaw", gResRaw);
    WI(L"App", L"Glass", gGlass); WI(L"App", L"GlassAmt", gGlassAmt); WI(L"App", L"GlassBlurMode", gGlassBlur); WI(L"App", L"GlassFrost", gGlassFrost);
    WI(L"App", L"GlassGrain", gGlassGrain); WI(L"App", L"GlassPanel", gGlassPanel); WI(L"App", L"GlassTint", gGlassTint); WI(L"App", L"GlassEdge", gGlassEdge); WI(L"App", L"GlassLook", gGlassLook); WI(L"App", L"GlassRefr", gGlassRefr); WI(L"App", L"ControlRefr", gCtlRefr); WI(L"App", L"BackdropAnim", gBgAnim); WS(L"App", L"Backdrop", BgName(gBgSel)); WS(L"App", L"BackdropFile", gBgFile); WS(L"App", L"BackdropFiles", BgFilesJoin());
    WI(L"Crosshair", L"On", gXOn); WI(L"Crosshair", L"Cursor", gXCursor); WI(L"Crosshair", L"Ads", gXAds); WI(L"Crosshair", L"Rec", gXRec); WI(L"Crosshair", L"Focus", gXHideFocus);
    WI(L"Crosshair", L"GameWin", gXGameWin); WI(L"Crosshair", L"Crisp", gXCrisp); WI(L"Crosshair", L"Cat", gXCat); WI(L"Crosshair", L"Tab", gXTab);
    WI(L"Crosshair", L"Bg", gXBg); WI(L"Crosshair", L"Zoom", gXZoom); WI(L"Crosshair", L"SelMine", gXSelMine); WI(L"Crosshair", L"SelPre", gXSelPre);
    WS(L"Crosshair", L"Cur", XhCode(gX)); WI(L"Crosshair", L"Mine", (int)gXMine.size());
    { std::wstring rc; wchar_t b[12]; for (unsigned c : gCPRecent) { swprintf(b, 12, L"%08X,", c); rc += b; } WS(L"Crosshair", L"Recent", rc); }
    for (int i = 0; i < (int)gXMine.size(); i++) WS(L"Crosshair", K(L"M", i).c_str(), XhCode(gXMine[i]));
    { std::wstring cs; for (auto& c : gCustom) cs += std::to_wstring(c.w) + L"x" + std::to_wstring(c.h) + L"@" + std::to_wstring(c.hz) + L";"; WS(L"App", L"Custom", cs); }
    for (int i = 0; i < NB; i++) { WI(L"Keys", K(L"M", i).c_str(), (int)BINDS[i].mod); WI(L"Keys", K(L"V", i).c_str(), (int)BINDS[i].vk); }
    for (int i = 0; i < (int)MON.size() && i < MAXMON; i++)
        for (int k = 0; k < NCAL; k++) WI(L"Cal", (std::wstring(L"D") + std::to_wstring(MON[i].num) + L"_" + std::to_wstring(k)).c_str(), gCal[i][k]);
    for (int i = 0; i < (int)MON.size() && i < MAXMON; i++)
        for (int k = 0; k < NTU; k++) WI(L"Tune", (std::wstring(L"D") + std::to_wstring(MON[i].num) + L"_" + std::to_wstring(k)).c_str(), gTune[i][k]);
    WI(L"App", L"TuneOn", gTuneOn); WI(L"App", L"Lens", gLensOn); WI(L"App", L"LensSize", gLensSize); WI(L"App", L"LensBlur", gLensBlur); WI(L"App", L"LensRefr", gLensRefr);
    for (size_t i = 0; i < P.size(); i++) {
        std::wstring sec = L"Prof" + std::to_wstring(i);
        WS(sec.c_str(), L"Name", P[i].name);
        WS(sec.c_str(), L"Title", P[i].title);
        for (int k = 0; k < NG; k++) WI(sec.c_str(), K(L"G", k).c_str(), P[i].g[k]);
        for (int k = 0; k < NM; k++) WI(sec.c_str(), K(L"M", k).c_str(), P[i].m[k]);
        for (int k = 0; k < 4; k++)  WI(sec.c_str(), K(L"N", k).c_str(), P[i].nv[k]);
        WI(sec.c_str(), L"MagOn", P[i].magOn);
    }
    gIniBuf.insert(0, 1, (wchar_t)0xFEFF);
    std::wstring tmp = gIni + L".tmp";
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD wr = 0; WriteFile(f, gIniBuf.data(), (DWORD)(gIniBuf.size() * sizeof(wchar_t)), &wr, nullptr);
    CloseHandle(f);
    MoveFileExW(tmp.c_str(), gIni.c_str(), MOVEFILE_REPLACE_EXISTING);
}
static DWORD gSaveDue = 0;
static void SaveIni() { gSaveDue = GetTickCount() + 600; if (!gSaveDue) gSaveDue = 1; }
static void LoadIni() {
    TuneRanges();
    int n = std::max(0, std::min(200, RI(L"App", L"Count", 0)));
    for (int i = 0; i < n; i++) {
        std::wstring sec = L"Prof" + std::to_wstring(i);
        Profile p = NewProfile(RS(sec.c_str(), L"Name"));
        if (p.name.empty()) p.name = L"Profile " + std::to_wstring(i + 1);
        p.title = RS(sec.c_str(), L"Title");
        for (int k = 0; k < NG; k++) p.g[k] = std::max(GXMIN[k], std::min(GXMAX[k], RI(sec.c_str(), K(L"G", k).c_str(), GDEF[k])));
        for (int k = 0; k < NM; k++) p.m[k] = std::max(MXMIN[k], std::min(MXMAX[k], RI(sec.c_str(), K(L"M", k).c_str(), MDEF[k])));
        for (int k = 0; k < 4; k++)  p.nv[k] = RI(sec.c_str(), K(L"N", k).c_str(), -1);
        p.magOn = RI(sec.c_str(), L"MagOn", 0);
        P.push_back(p);
    }
    if (P.empty()) {
        P.push_back(NewProfile(L"Default"));
        Profile gm = NewProfile(L"Gaming");
        ApplyLookTo(gm, LOOKS[0]);
        P.push_back(gm);
    }
    cur = std::max(0, std::min((int)P.size() - 1, RI(L"App", L"Current", 0)));
    gAuto = RI(L"App", L"Auto", 0) != 0;   gKeep = RI(L"App", L"Keep", 1) != 0;   gEnabled = RI(L"App", L"Enabled", 1) != 0;
    gCloseTray = RI(L"App", L"CloseTray", 1) != 0; gStartHidden = RI(L"App", L"StartHidden", 0) != 0; gAnim = RI(L"App", L"Anim", 1) != 0;
    gSmooth = RI(L"App", L"Smooth", 1) != 0; gHoverPrev = RI(L"App", L"HoverPrev", 1) != 0; gAmbient = RI(L"App", L"Ambient", 1) != 0; gSpot = RI(L"App", L"Spot", 1) != 0;
    gGlow = std::max(0, std::min(100, RI(L"App", L"Glow", 70)));
    gReapplyS = std::max(1, std::min(10, RI(L"App", L"ReapplyS", 2)));
    gTransSpeed = std::max(1, std::min(100, RI(L"App", L"TransSpeed", 55)));
    gIntensity = std::max(0, std::min(100, RI(L"App", L"Intensity", 100)));
    gToasts = RI(L"App", L"Toasts", 1) != 0; gHideFS = RI(L"App", L"HideFS", 1) != 0; gParallax = RI(L"App", L"Parallax", 1) != 0; gCompact = gWantCompact = RI(L"App", L"Compact", 0) != 0;
    gMonMask = (unsigned)RI(L"App", L"MonMask", -1);
    gCalOn = RI(L"App", L"CalOn", 1) != 0;
    gExt = RI(L"App", L"MaxRanges", 0) != 0;
    gZoomOn = RI(L"App", L"ZoomOn", 0) != 0; gZoomHold = RI(L"App", L"ZoomHold", 1) != 0; gZoomSmooth = RI(L"App", L"ZoomSmooth", 0) != 0; gZoomCircle = RI(L"App", L"ZoomCircle", 1) != 0; gZoomFollow = RI(L"App", L"ZoomFollow", 0) != 0;
    gZoomKey = std::max(2, std::min(254, RI(L"App", L"ZoomKey", VK_XBUTTON2)));
    gZoomLvl = std::max(12, std::min(80, RI(L"App", L"ZoomLvl", 25)));
    gZoomW = std::max(40, std::min(1200, RI(L"App", L"ZoomW", 420))); gZoomH = std::max(40, std::min(900, RI(L"App", L"ZoomH", 300)));
    gZoomBorder = std::max(0, std::min(100, RI(L"App", L"ZoomBorder", 60))); gZoomOffY = std::max(-400, std::min(400, RI(L"App", L"ZoomOffY", 0)));
    gUpdAuto = RI(L"App", L"UpdAuto", 1) != 0; gUpdLast = RI(L"App", L"UpdLast", 0); gUpdSeen = RS(L"App", L"UpdSeen"); gUpdSkip = RS(L"App", L"UpdSkip"); gFontPick = RS(L"App", L"Font"); gTextPct = std::max(80, std::min(135, RI(L"App", L"TextSize", 100))); gHzSeen = RS(L"App", L"HzSeen");
    gResStretch = RI(L"App", L"ResStretch", 0) != 0; gGuardOn = RI(L"App", L"Guard", 1) != 0; gResRaw = RI(L"App", L"ResRaw", 0) != 0;
    {
        XhInitPresets();
        gGlass = true;                                                  // glass is the only look; the window behind it can still be see-through
        { int bm = RI(L"App", L"GlassBlurMode", 3); gGlassBlur = bm == 0 ? 0 : (bm == 2 ? 2 : 3); }
        gGlassAmt = std::max(0, std::min(100, RI(L"App", L"GlassAmt", 60)));
        gBgSelName = RS(L"App", L"Backdrop"); gBgFile = RS(L"App", L"BackdropFile");
        if (gBgFile.empty()) gBgFile = RS(L"App", L"LiqFile");
        BgFilesSplit(RS(L"App", L"BackdropFiles"));
        if (gBgFiles.empty() && !gBgFile.empty()) gBgFiles.push_back(gBgFile);
        gBgSel = gBgSelName.empty() ? 1 : BgFind(gBgSelName);
        gBgNeedLoad = !gBgFile.empty();
        gGlassFrost = std::max(0, std::min(100, RI(L"App", L"GlassFrost", 25))); gGlassGrain = std::max(0, std::min(100, RI(L"App", L"GlassGrain", 20)));
        gGlassPanel = std::max(0, std::min(100, RI(L"App", L"GlassPanel", 45))); gGlassTint = RI(L"App", L"GlassTint", (int)0x40202030u); gGlassEdge = RI(L"App", L"GlassEdge", 1) != 0;
        gGlassLook = std::max(0, std::min(3, RI(L"App", L"GlassLook", 1))); gGlassRefr = std::max(0, std::min(500, RI(L"App", L"GlassRefr", 100))); gCtlRefr = std::max(0, std::min(500, RI(L"App", L"ControlRefr", 100))); gBgAnim = RI(L"App", L"BackdropAnim", 1) != 0;
        gXOn = RI(L"Crosshair", L"On", 0) != 0; gXCursor = RI(L"Crosshair", L"Cursor", 0) != 0; gXAds = RI(L"Crosshair", L"Ads", 0) != 0; gXRec = RI(L"Crosshair", L"Rec", 0) != 0;
        gXHideFocus = RI(L"Crosshair", L"Focus", 0) != 0; gXGameWin = RI(L"Crosshair", L"GameWin", 0) != 0; gXCrisp = RI(L"Crosshair", L"Crisp", 1) != 0;
        gXCat = std::max(0, std::min(8, RI(L"Crosshair", L"Cat", 0))); gXTab = std::max(0, std::min(10, RI(L"Crosshair", L"Tab", 0)));
        gXBg = std::max(0, std::min(5, RI(L"Crosshair", L"Bg", 0))); gXZoom = RI(L"Crosshair", L"Zoom", 2); if (gXZoom != 1 && gXZoom != 2 && gXZoom != 4) gXZoom = 2;
        Xh x; if (XhDecode(RS(L"Crosshair", L"Cur"), x)) gX = x;
        {
            std::wstring rc = RS(L"Crosshair", L"Recent"); gCPRecent.clear();
            const wchar_t* q = rc.c_str();
            while (*q && gCPRecent.size() < 12) { wchar_t* e = nullptr; unsigned long v = wcstoul(q, &e, 16); if (e == q) break; gCPRecent.push_back((unsigned)v); q = *e == L',' ? e + 1 : e; }
        }
        gXMine.clear();
        int n = std::max(0, std::min(60, RI(L"Crosshair", L"Mine", 0)));
        for (int i = 0; i < n; i++) { Xh m; if (XhDecode(RS(L"Crosshair", K(L"M", i).c_str()), m)) { m.cat = 8; gXMine.push_back(m); } }
        gXSelMine = RI(L"Crosshair", L"SelMine", -1); if (gXSelMine >= (int)gXMine.size()) gXSelMine = -1;
        gXSelPre = RI(L"Crosshair", L"SelPre", 0); if (gXSelPre >= (int)gXPre.size() || gXSelMine >= 0) gXSelPre = -1;
        gXDirty = true;
    }
    {
        std::wstring cs = RS(L"App", L"Custom"); gCustom.clear();
        size_t p = 0;
        while (p < cs.size() && gCustom.size() < 24) {
            size_t e = cs.find(L';', p); if (e == std::wstring::npos) e = cs.size();
            int w = 0, h = 0, hz = 0;
            {   // "WIDTHxHEIGHT@HZ"
                std::wstring item = cs.substr(p, e - p);
                const wchar_t* q = item.c_str(); wchar_t* end = nullptr;
                w = (int)wcstol(q, &end, 10);
                if (end && *end == L'x') { h = (int)wcstol(end + 1, &end, 10); if (end && *end == L'@') hz = (int)wcstol(end + 1, &end, 10); }
            }
            if (w >= 320 && h >= 240 && w <= 15360 && h <= 8640) gCustom.push_back({ w, h, std::max(0, hz) });
            p = e + 1;
        }
    }
    CalResetAll();
    for (int i = 0; i < (int)MON.size() && i < MAXMON; i++)
        for (int k = 0; k < NCAL; k++)
            gCal[i][k] = std::max(CXMIN[k], std::min(CXMAX[k], RI(L"Cal", (std::wstring(L"D") + std::to_wstring(MON[i].num) + L"_" + std::to_wstring(k)).c_str(), CDEF[k])));
    TuneRanges();
    for (int i = 0; i < MAXMON; i++) TuneReset(i);
    for (int i = 0; i < (int)MON.size() && i < MAXMON; i++)
        for (int k = 0; k < NTU; k++)
            gTune[i][k] = std::max(TUMIN[k], std::min(TUMAX[k], RI(L"Tune", (std::wstring(L"D") + std::to_wstring(MON[i].num) + L"_" + std::to_wstring(k)).c_str(), TUDEF[k])));
    gTuneOn = RI(L"App", L"TuneOn", 1) != 0;
    gLensOn = RI(L"App", L"Lens", 1) != 0; gLensSize = std::max(50, std::min(320, RI(L"App", L"LensSize2", RI(L"App", L"LensSize", 120) < 50 ? 120 : RI(L"App", L"LensSize", 120)))); gLensBlur = std::max(0, std::min(250, RI(L"App", L"LensBlur", 100))); gLensRefr = std::max(0, std::min(500, RI(L"App", L"LensRefr", 100)));
    for (int i = 0; i < NB; i++) {
        BINDS[i].mod = (UINT)RI(L"Keys", K(L"M", i).c_str(), (int)DEF_MOD[i]);
        BINDS[i].vk  = (UINT)RI(L"Keys", K(L"V", i).c_str(), (int)DEF_VK[i]);
    }
    if (!gMagOk) for (auto& p : P) p.magOn = 0;
}
static const wchar_t* RUNKEY = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static bool GetStartup() {
    HKEY k; if (RegOpenKeyExW(HKEY_CURRENT_USER, RUNKEY, 0, KEY_READ, &k) != ERROR_SUCCESS) return false;
    bool r = RegQueryValueExW(k, L"Vitality", nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
    RegCloseKey(k); return r;
}
static void SetStartup(bool on) {
    HKEY k; if (RegOpenKeyExW(HKEY_CURRENT_USER, RUNKEY, 0, KEY_SET_VALUE, &k) != ERROR_SUCCESS) return;
    if (on) {
        wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring v = L"\"" + std::wstring(exe) + L"\" /min";
        RegSetValueExW(k, L"Vitality", 0, REG_SZ, (const BYTE*)v.c_str(), (DWORD)((v.size() + 1) * sizeof(wchar_t)));
    } else RegDeleteValueW(k, L"Vitality");
    RegCloseKey(k);
}
static bool gStartup = false;

// ================================================================== UI constants & state
static const float W = 1120.f, H = 700.f, HDR = 64.f, SBW = 210.f, PRV = 72.f;
static const float SPX = 130, SPY = 120, SPW = 860, SPH = 460;      // settings panel
static float gS = 1.f;
static NOTIFYICONDATAW nid;
static HICON gIcon = nullptr, gIconSm = nullptr;
static bool gDirty = true, gBusy = true, gWDirty = true;
static float gTime = 0.f, gMX = -999.f, gMY = -999.f;

struct Spring {
    float x = 0, v = 0;
    bool Step(float t, float dt, float k, float c) {
        if (!gAnim) { bool ch = x != t || v != 0; x = t; v = 0; return ch; }
        int n = std::max(1, (int)ceilf(dt / 0.004f)); float h = dt / n;
        for (int i = 0; i < n; i++) { float a = k * (t - x) - c * v; v += a * h; x += v * h; }
        if (fabsf(t - x) < 0.0015f && fabsf(v) < 0.02f) { x = t; v = 0; return false; }
        return true;
    }
};

static int   gPage = 0;         static float gPageT = 0.f, gPageClock = 0.f;
static Spring gNavSp, gSetSp, gTabSp, gShareSp, gWizSp, gWizProg, gCTabSp, gCPillSp, gTunSp;
static bool  gWiz = false, gWizBackupOn = true, gPatchDirty = true; static int gWizStep = 0, gWizRef = 0, gWizTgt = -1;
static int   gWizBackup[MAXMON][NCAL]; static float gWizStepT = 10.f, gPatchT = 0.f;
static const float WZX = 150, WZY = 96, WZW = 820, WZH = 508;     // match-screens wizard panel
static const int STAB_SLOT[6] = { 4, 0, 1, 5, 2, 3 };   // tab -> place: General, Appearance, Glass, Backdrop, Keybinds, About
static bool  gSettings = false; static float gSetT = 0.f, gGear = 0.f; static int gSetTab = 1; static float gTabClock = 10.f;
static float gShowT = 0.f, gIntroT = 0.f; static int gShowTarget = 1;
static int   gCap = -1, gHot = -1, gDown = -1, gDrag = -1;
static float gRipX = 0, gRipY = 0, gRipW = 0, gRipH = 0, gRipPX = 0, gRipPY = 0, gRipT = 1.f;
static int   gPreviewLook = -1, gLookHoverIdx = -1; static DWORD gLookHoverTick = 0;
static bool  gCompare = false, gCompareHold = false; static float gCmpT = 0.f;
static int   wDrag = -1;
static bool  gZoomCap = false; static bool gZCapDown[256]; static bool gZoomTest = false; static DWORD gZoomTestUntil = 0;
static int   gNumIdx = -1; static std::wstring gNumBuf; static bool gNumSel = true; static float gNumT = 0.f;
static int   gFocus = -1, gCaret = 0; static float gCaretT = 0.f; static bool gSelAll = false;
static bool  gShare = false; static std::wstring gShareCode;
static std::wstring gNoteTitle, gNoteValue; static float gNoteT = 0.f; static int gNoteTarget = 0; static DWORD gNoteUntil = 0;
static const float CW = 380.f, CH = 716.f;                     // compact window
static float gModeT = 1.f, gParOX = 0.f, gParOY = 0.f;
static std::vector<float> gCardHov;
static float LWd() { return gCompact ? CW : W; }
static float LHt() { return gCompact ? CH : H; }
struct Particle { float x, y, vy, r, a, ph, f; };
static Particle PT[60];
static float Rnd() { return (float)rand() / (float)RAND_MAX; }

// live (displayed + applied) state, eased toward the target
static float LG[NG], LM[NM], LNV[4]; static float LMag = 0.f; static bool gLiveInit = false, gLiveMagOn = false;

// ================================================================== Direct2D / DirectWrite
static ID2D1PathGeometry* gTri = nullptr;
// Cached Direct2D resources remember which render target made them. A pointer alone is not enough:
// when a target is released and a new one is made, Windows often hands back the same address, and the
// old resources would then be used on a target that doesn't own them (a random crash inside Direct2D).
// Every release bumps this generation, so the remembered token never matches a new target.
static unsigned gRtGen = 1;
static void* RtTok(const void* rt) { return rt ? (void*)((uintptr_t)rt ^ ((uintptr_t)(gRtGen & 0x7FFF) << 48)) : nullptr; }
static ID2D1Factory* gD2D = nullptr; static IDWriteFactory* gDW = nullptr; static ID2D1StrokeStyle* gRound = nullptr;
struct Ctx { ID2D1RenderTarget* rt = nullptr; ID2D1SolidColorBrush* br = nullptr; ID2D1RadialGradientBrush* rad = nullptr; ID2D1LinearGradientBrush* lin = nullptr; };
static Ctx* C = nullptr; static Ctx gMainCtx; static ID2D1HwndRenderTarget* gHwndRT = nullptr;
static ID2D1Factory1* gD2D1 = nullptr; static ID3D11Device* gD3D = nullptr; static IDXGISwapChain1* gSwap = nullptr; static HANDLE gSwapWait = nullptr;
// glass mode: the window is drawn through DirectComposition with real per-pixel transparency
static IDCompositionDevice* gDcDev = nullptr; static IDCompositionTarget* gDcTgt = nullptr; static IDCompositionVisual* gDcVis = nullptr;
static bool GlassOn() { return gGlass && gCompActive; }
static float GBg() { return GlassOn() ? 1.f - gGlassAmt / 100.f * 0.9f : 1.f; }       // background opacity
static float GCard() { return GlassOn() ? 0.86f * (1.f - gGlassPanel / 100.f * 0.88f) : 0.86f; }
static bool BdActive(); static bool BdDraw(); static void BdFree(); static bool BdBusy(); static void BgCacheTrim(); static void BgThumbFreeFwd(); static void BgThumbPrep(); static void LensMapsTrim(); static void XBmTrim();
static ID2D1Image* LensBegin(); static void LensEnd(ID2D1Image* back); static bool LensUpdate(float dt); static void LensFree();
static void LensHoleBuild(); static bool LensHolePush(); static void LensHolePop(bool pushed); static bool gGlFrame = false; static void PostFreeFwd();
static bool GlassPanel(float x, float y, float w, float h, float r, bool shadow, int refr = -1); static void GlFree(); static bool GlassFx();
static bool PostLensOK(bool settingsItem); static void PostLensAdd(float x, float y, float w, float h, float r, D2D1_COLOR_F tint, int refr); static void DrawTooltip();
static void GlassShine(float x, float y, float w, float h, float r, float t);
struct Item; static void DrawTunPad(const Item& it, float hv); static void BgGalDraw(const Item& it); static void FontGalDraw(const Item& it); static void BgPickFile(); static void BgClearFile(); static void BgCustomRemove(int i);
static bool BgSetFile(const std::wstring& p, bool quiet); static bool BgIsMedia(const std::wstring& p); static int gBgKind = 0;   // 0 none, 1 picture, 2 video
static ID2D1Device* gD2DDev = nullptr; static ID2D1DeviceContext* gDC = nullptr; static ID2D1Bitmap1* gTarget = nullptr; static bool gUseSwap = false;
static float gA = 1.f;
static std::wstring gFam = L"Segoe UI", gFamAuto = L"Segoe UI";
static bool gTextReset = false;                       // font or size changed: rebuild every text object between frames
static std::vector<std::wstring> gFonts;              // fonts you can pick: the good-looking ones first, then everything else installed
static float gFontScr = 0.f, gFontScrT = 0.f; static int gFontHover = -1;
static int gFontDrag = -1; static float gFontDragY0 = 0.f, gFontDragS0 = 0.f, gFontDragX0 = 0.f, gFontMoved = 0.f; static bool gFontRail = false;
static std::map<int, IDWriteTextFormat*> gFmt;
static std::map<IDWriteTextFormat*, IDWriteInlineObject*> gEll;
static std::unordered_map<std::wstring, IDWriteTextLayout*> gLay, gLayOld;

static void CreateCtxRes(Ctx& c) {
    c.rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &c.br);
    D2D1_GRADIENT_STOP st[3] = { { 0.f, D2D1::ColorF(1, 1, 1, 1) }, { 0.38f, D2D1::ColorF(1, 1, 1, 0.33f) }, { 1.f, D2D1::ColorF(1, 1, 1, 0) } };
    ID2D1GradientStopCollection* sc = nullptr;
    if (SUCCEEDED(c.rt->CreateGradientStopCollection(st, 3, &sc))) {
        c.rt->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(0, 0), 10, 10), sc, &c.rad);
        sc->Release();
    }
    D2D1_GRADIENT_STOP ls[3] = { { 0.f, D2D1::ColorF(1, 1, 1, 0) }, { 0.5f, D2D1::ColorF(1, 1, 1, 1) }, { 1.f, D2D1::ColorF(1, 1, 1, 0) } };
    if (SUCCEEDED(c.rt->CreateGradientStopCollection(ls, 3, &sc))) {
        c.rt->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(1, 0)), sc, &c.lin);
        sc->Release();
    }
}
static void ReleaseCtx(Ctx& c) { SafeRelease(c.br); SafeRelease(c.rad); SafeRelease(c.lin); c.rt = nullptr; }

static D2D1_COLOR_F Cc(int r, int g, int b, float a = 1.f) { return D2D1::ColorF(r / 255.f, g / 255.f, b / 255.f, Clamp01(a * gA)); }
static D2D1_COLOR_F Mix(int a, int b, float t) { float v = (a + (b - a) * t) / 255.f; return D2D1::ColorF(v, v, v, Clamp01(gA)); }
static D2D1_COLOR_F Wa(float a) { return D2D1::ColorF(1, 1, 1, Clamp01(a)); }
static ID2D1Brush* B(const D2D1_COLOR_F& c) { C->br->SetColor(c); return C->br; }
static D2D1_RECT_F Rc(float x, float y, float w, float h) { return D2D1::RectF(x, y, x + w, y + h); }

struct XF {
    D2D1::Matrix3x2F o;
    explicit XF(const D2D1::Matrix3x2F& l) { C->rt->GetTransform(&o); C->rt->SetTransform(l * o); }
    ~XF() { C->rt->SetTransform(o); }
};
static void FillRR(float x, float y, float w, float h, float r, const D2D1_COLOR_F& c) {
    if (w <= 0 || h <= 0 || c.a <= 0.002f) return;
    if (r <= 0.01f) C->rt->FillRectangle(Rc(x, y, w, h), B(c));
    else C->rt->FillRoundedRectangle(D2D1::RoundedRect(Rc(x, y, w, h), r, r), B(c));
}
static void StrokeRR(float x, float y, float w, float h, float r, const D2D1_COLOR_F& c, float pw = 1.f) {
    if (c.a <= 0.002f) return;
    C->rt->DrawRoundedRectangle(D2D1::RoundedRect(Rc(x + 0.5f, y + 0.5f, w - 1.f, h - 1.f), r, r), B(c), pw);
}
static void GlowRR(float x, float y, float w, float h, float r, float k) {
    float gl = gGlow / 100.f * k * gA; if (gl < 0.01f) return;
    for (int i = 5; i >= 1; --i)
        C->rt->DrawRoundedRectangle(D2D1::RoundedRect(Rc(x, y, w, h), r, r), B(Wa(gl * 0.06f)), i * 2.4f);
}
static void Radial(float cx, float cy, float R, float op) {
    if (op < 0.002f || !C->rad) return;
    C->rad->SetCenter(D2D1::Point2F(cx, cy)); C->rad->SetGradientOriginOffset(D2D1::Point2F(0, 0));
    C->rad->SetRadiusX(R); C->rad->SetRadiusY(R); C->rad->SetOpacity(Clamp01(op));
    C->rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), R, R), C->rad);
}
static void GlowCircle(float cx, float cy, float r, float k) {
    float gl = gGlow / 100.f * k * gA; if (gl < 0.01f) return;
    Radial(cx, cy, r * 3.0f + 6.f, gl * 0.6f);
}
static void Circle(float cx, float cy, float r, const D2D1_COLOR_F& c) { C->rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), B(c)); }
static void Line(float x0, float y0, float x1, float y1, const D2D1_COLOR_F& c, float w) {
    C->rt->DrawLine(D2D1::Point2F(x0, y0), D2D1::Point2F(x1, y1), B(c), w, gRound);
}

// ---- brand mark: ring + heartbeat pulse
static const float MK_X[6] = { 0.15f, 0.34f, 0.43f, 0.55f, 0.64f, 0.85f };
static const float MK_Y[6] = { 0.53f, 0.53f, 0.27f, 0.77f, 0.53f, 0.53f };
static void MarkIcon(float x, float y, float s, bool anim, bool ring = true) {
    float cx = x + s / 2, cy = y + s / 2;
    GlowCircle(cx, cy, s * 0.3f, 0.35f);
    if (ring) C->rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), s * 0.43f, s * 0.43f), B(Cc(255, 255, 255, 0.85f)), std::max(1.1f, s * 0.055f));
    float lw = std::max(1.3f, s * (ring ? 0.075f : 0.11f));
    for (int i = 0; i < 5; i++) Line(x + MK_X[i] * s, y + MK_Y[i] * s, x + MK_X[i + 1] * s, y + MK_Y[i + 1] * s, Cc(255, 255, 255), lw);
    if (anim && gAmbient && gAnim) {
        float ph = fmodf(gTime, 2.8f) / 1.1f;
        if (ph < 1.f) {
            float tx = MK_X[0] + (MK_X[5] - MK_X[0]) * ph, ty = MK_Y[0];
            for (int i = 0; i < 5; i++) if (tx >= MK_X[i] && tx <= MK_X[i + 1]) { float k = (tx - MK_X[i]) / std::max(0.001f, MK_X[i + 1] - MK_X[i]); ty = MK_Y[i] + (MK_Y[i + 1] - MK_Y[i]) * k; }
            Radial(x + tx * s, y + ty * s, s * 0.32f, 0.9f * gA * sinf(ph * 3.14159f));
        }
    }
}

// ---- text
static IDWriteTextFormat* Fmt(float px, int style) {     // 0 regular, 1 semibold, 2 light, 3 bold
    int key = (int)(px * 10) * 8 + style;
    auto it = gFmt.find(key); if (it != gFmt.end()) return it->second;
    DWRITE_FONT_WEIGHT w = style == 1 ? DWRITE_FONT_WEIGHT_SEMI_BOLD : style == 2 ? DWRITE_FONT_WEIGHT_LIGHT : style == 3 ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL;
    IDWriteTextFormat* f = nullptr;
    gDW->CreateTextFormat(gFam.c_str(), nullptr, w, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, px * gTextPct / 100.f, L"en-us", &f);
    gFmt[key] = f;
    IDWriteInlineObject* e = nullptr; if (f) gDW->CreateEllipsisTrimmingSign(f, &e); gEll[f] = e;
    return f;
}
// Old text layouts are let go only between frames, never in the middle of one, so nothing Direct2D is
// still holding from this frame's text can disappear under it.
static bool gFontPrevFull = false; static void FontPrevTrim();
static void LayTrim() {
    FontPrevTrim();
    if (gTextReset) {                                                   // new font or size: drop every text object and start over
        gTextReset = false;
        for (auto& kv : gLay) SafeRelease(kv.second); gLay.clear();
        for (auto& kv : gLayOld) SafeRelease(kv.second); gLayOld.clear();
        for (auto& kv : gEll) SafeRelease(kv.second); gEll.clear();
        for (auto& kv : gFmt) SafeRelease(kv.second); gFmt.clear();
        return;
    }
    if (gLay.size() > 1500) { for (auto& kv : gLayOld) SafeRelease(kv.second); gLayOld.clear(); gLayOld.swap(gLay); }
}
static void FontApply() {                                               // use the picked font (if it's installed) or the automatic one
    gFam = gFamAuto;
    if (!gFontPick.empty()) for (auto& f : gFonts) if (f == gFontPick) { gFam = f; break; }
    gTextReset = true; gRebuild = true;
}
static void FontsInit() {
    static const wchar_t* nice[] = { L"Segoe UI Variable Display", L"Segoe UI", L"Bahnschrift", L"Inter", L"Roboto", L"Montserrat", L"Poppins", L"Open Sans",
        L"Calibri", L"Corbel", L"Candara", L"Trebuchet MS", L"Verdana", L"Tahoma", L"Arial", L"Franklin Gothic Medium", L"Gill Sans MT", L"Century Gothic",
        L"Leelawadee UI", L"Nirmala UI", L"Gadugi", L"Ebrima", L"Yu Gothic UI", L"Microsoft YaHei UI", L"Malgun Gothic", L"Cascadia Code", L"Cascadia Mono",
        L"Consolas", L"Lucida Console", L"Courier New", L"Georgia", L"Cambria", L"Constantia", L"Palatino Linotype", L"Sitka Text", L"Times New Roman",
        L"Ink Free", L"Segoe Print", L"Segoe Script", L"Comic Sans MS", L"Gabriola", L"Impact", L"Arial Black" };
    static const wchar_t* skip[] = { L"Symbol", L"Webdings", L"Wingdings", L"Marlett", L"MT Extra", L"Segoe MDL2 Assets", L"Segoe Fluent Icons", L"HoloLens MDL2 Assets",
        L"Segoe UI Emoji", L"Segoe UI Symbol", L"Segoe UI Historic", L"Bookshelf Symbol 7", L"MS Reference Specialty", L"Wingdings 2", L"Wingdings 3" };
    std::vector<std::wstring> all;
    IDWriteFontCollection* sys = nullptr;
    if (gDW && SUCCEEDED(gDW->GetSystemFontCollection(&sys, FALSE)) && sys) {
        UINT32 n = sys->GetFontFamilyCount();
        for (UINT32 i = 0; i < n && all.size() < 2000; i++) {
            IDWriteFontFamily* fam = nullptr; IDWriteLocalizedStrings* nm = nullptr;
            if (SUCCEEDED(sys->GetFontFamily(i, &fam)) && fam && SUCCEEDED(fam->GetFamilyNames(&nm)) && nm) {
                UINT32 idx = 0; BOOL ex = FALSE; nm->FindLocaleName(L"en-us", &idx, &ex); if (!ex) idx = 0;
                UINT32 len = 0;
                if (SUCCEEDED(nm->GetStringLength(idx, &len)) && len > 0 && len < 120) {
                    std::wstring t(len + 1, L'\0');
                    if (SUCCEEDED(nm->GetString(idx, &t[0], len + 1))) { t.resize(len); if (t[0] != L'@') all.push_back(t); }
                }
            }
            SafeRelease(nm); SafeRelease(fam);
        }
        sys->Release();
    }
    auto has = [&](const std::wstring& f) { for (auto& a : all) if (_wcsicmp(a.c_str(), f.c_str()) == 0) return true; return false; };
    auto skipped = [&](const std::wstring& f) { for (auto* k : skip) if (_wcsicmp(k, f.c_str()) == 0) return true; return false; };
    gFonts.clear();
    for (auto* f : nice) if (has(f)) gFonts.push_back(f);
    std::sort(all.begin(), all.end(), [](const std::wstring& a, const std::wstring& b) { return _wcsicmp(a.c_str(), b.c_str()) < 0; });
    for (auto& f : all) {
        if (skipped(f)) continue;
        bool dup = false; for (auto& g : gFonts) if (_wcsicmp(g.c_str(), f.c_str()) == 0) { dup = true; break; }
        if (!dup && gFonts.size() < 600) gFonts.push_back(f);
    }
    gFamAuto = has(L"Segoe UI Variable Display") ? L"Segoe UI Variable Display" : L"Segoe UI";
    gFam = gFamAuto;
    if (!gFontPick.empty()) for (auto& f : gFonts) if (f == gFontPick) { gFam = f; break; }
}
static IDWriteTextLayout* Lay(const std::wstring& t, float px, int style, float w, float h, int align, int mode, float sp) {
    wchar_t kb[96]; swprintf(kb, 96, L"\x01%d|%d|%d|%d|%d|%d|%d", (int)(px * 10), style, (int)w, (int)h, align, mode, (int)(sp * 10));
    std::wstring key = t + kb;
    auto it = gLay.find(key); if (it != gLay.end()) return it->second;
    auto io = gLayOld.find(key);
    if (io != gLayOld.end()) { IDWriteTextLayout* l = io->second; gLayOld.erase(io); gLay[key] = l; return l; }
    IDWriteTextFormat* f = Fmt(px, style);
    IDWriteTextLayout* l = nullptr;
    if (!f || FAILED(gDW->CreateTextLayout(t.c_str(), (UINT32)t.size(), f, std::max(1.f, w), std::max(1.f, h), &l))) return nullptr;
    l->SetTextAlignment(align == 0 ? DWRITE_TEXT_ALIGNMENT_LEADING : align == 1 ? DWRITE_TEXT_ALIGNMENT_CENTER : DWRITE_TEXT_ALIGNMENT_TRAILING);
    l->SetParagraphAlignment(mode == 1 ? DWRITE_PARAGRAPH_ALIGNMENT_NEAR : DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    l->SetWordWrapping(mode == 1 ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
    if (mode == 0) { DWRITE_TRIMMING tr = { DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 }; l->SetTrimming(&tr, gEll[f]); }
    if (sp != 0.f) {
        IDWriteTextLayout1* l1 = nullptr;
        if (SUCCEEDED(l->QueryInterface(__uuidof(IDWriteTextLayout1), (void**)&l1)) && l1) {
            DWRITE_TEXT_RANGE r = { 0, (UINT32)t.size() }; l1->SetCharacterSpacing(0.f, sp, 0.f, r); l1->Release();
        }
    }
    if (w < 1500.f) {                                                   // fit: text too big for its space shrinks (to 70%) instead of spilling or cutting off
        DWRITE_TEXT_RANGE all = { 0, (UINT32)t.size() };                // (any font, any text size; widths of 1600 are measurements and stay exact)
        float fs = f->GetFontSize(), minFs = fs * 0.70f;
        for (int pass = 0; pass < 4; pass++) {
            DWRITE_TEXT_METRICS m; if (FAILED(l->GetMetrics(&m))) break;
            float over = mode == 1 ? m.height / std::max(1.f, h) : std::max(m.widthIncludingTrailingWhitespace / std::max(1.f, w), m.height / std::max(1.f, h * 1.3f));
            if (over <= 1.01f || fs <= minFs + 0.01f) break;
            fs = std::max(minFs, fs * (mode == 1 ? std::max(0.85f, 1.f / sqrtf(over)) : std::min(0.97f, 1.f / over)));
            l->SetFontSize(fs, all);
        }
    }
    gLay[key] = l;
    return l;
}
// On glass, dim gray text was hard to read over a bright backdrop. Gray text is lifted toward white (keeping a
// little hierarchy), faint text gets more opaque, and light text gets a soft dark shadow so it stands out.
// Dark text (on white buttons) and colored text are left alone.
static bool GlassOn();
static void TxtL(IDWriteTextLayout* l, float x, float y, const D2D1_COLOR_F& c0) {
    if (!l || c0.a <= 0.002f) return;
    D2D1_COLOR_F c = c0;
    if (GlassOn() && C && C->rt == (ID2D1RenderTarget*)gDC) {
        float mx = std::max(c.r, std::max(c.g, c.b)), mn = std::min(c.r, std::min(c.g, c.b));
        if (mx >= 0.25f && mx - mn < 0.06f) {                           // a light gray or white
            float v = mx < 0.95f ? 0.74f + 0.26f * Clamp01((mx - 0.25f) / 0.70f) : mx;
            float k = v / std::max(0.001f, mx); c.r = std::min(1.f, c.r * k); c.g = std::min(1.f, c.g * k); c.b = std::min(1.f, c.b * k);
            float ga = std::max(0.001f, Clamp01(gA)), ai = Clamp01(c.a / ga);
            if (ai < 0.9f) c.a = (0.6f + 0.4f * ai) * ga;               // faint text: much less faint
            D2D1_COLOR_F sh = D2D1::ColorF(0, 0, 0, Clamp01(c.a * 0.55f));
            C->rt->DrawTextLayout(D2D1::Point2F(x, y + 1.f), l, B(sh), D2D1_DRAW_TEXT_OPTIONS_NONE);
        }
    }
    C->rt->DrawTextLayout(D2D1::Point2F(x, y), l, B(c), D2D1_DRAW_TEXT_OPTIONS_NONE);
}
static void Txt(const std::wstring& t, float x, float y, float w, float h, float px, int style, const D2D1_COLOR_F& c, int align = 0) {
    if (t.empty() || w <= 1) return; TxtL(Lay(t, px, style, w, h, align, 0, 0), x, y, c);
}
static void TxtWrap(const std::wstring& t, float x, float y, float w, float h, float px, const D2D1_COLOR_F& c) {
    if (t.empty()) return; TxtL(Lay(t, px, 0, w, h, 0, 1, 0), x, y, c);
}
static float TextW(const std::wstring& t, float px, int style, float sp) {
    IDWriteTextLayout* l = Lay(t, px, style, 1600, px * 1.4f, 0, 0, sp); if (!l) return 0;
    DWRITE_TEXT_METRICS m; l->GetMetrics(&m); return m.widthIncludingTrailingWhitespace;
}
static void Tracked(const std::wstring& t, float x, float y, float px, int style, const D2D1_COLOR_F& c, float sp) {
    if (t.empty()) return; TxtL(Lay(t, px, style, 1600, px * 1.4f, 0, 0, sp), x, y, c);
}
static void TrackedC(const std::wstring& t, float x, float y, float w, float h, float px, int style, const D2D1_COLOR_F& c, float sp) {
    float tw = TextW(t, px, style, sp) - sp;
    if (tw > w - 2.f && tw > 1.f) {                                     // fit: shrink (to 70%) instead of spilling out of its space
        float k = std::max(0.7f, (w - 2.f) / tw); px *= k; sp *= k; tw = TextW(t, px, style, sp) - sp;
    }
    Tracked(t, x + (w - tw) / 2.f, y + (h - px * 1.4f) / 2.f, px, style, c, sp);
}
static void TrackedGlow(const std::wstring& t, float x, float y, float px, int style, float k, float sp) {
    float gl = gGlow / 100.f * k * gA; if (gl < 0.01f) return;
    for (int i = 0; i < 8; i++) { float a = i * 0.785398f; Tracked(t, x + cosf(a) * 1.5f, y + sinf(a) * 1.5f, px, style, Wa(gl * 0.075f), sp); }
}
static float Ease(float t) { return 1.f - powf(1.f - Clamp01(t), 3.f); }
static float EaseBack(float t) { t = Clamp01(t); float c1 = 1.70158f, c3 = c1 + 1.f; return 1.f + c3 * powf(t - 1.f, 3.f) + c1 * powf(t - 1.f, 2.f); }

// ================================================================== UI model
enum IType { T_SLIDER, T_TOGGLE, T_BUTTON, T_NAV, T_KEY, T_LOOK, T_PROF, T_ICON, T_LABEL, T_MON, T_TAB, T_HOLD, T_MONCHIP, T_LOOKCHIP, T_FIELD, T_WIZMON, T_ZKEY, T_WHEEL, T_XGAL, T_XSW, T_XPART, T_XCOLOR, T_XPREV, T_XSWR, T_CPICK, T_CTAB, T_BGGAL, T_TUNPAD, T_FONTGAL };
struct RF { float x, y, w, h; };
struct Item {
    IType t; int page; RF r; std::wstring text;
    int mn, mx, def, arg; bool prof;
    std::function<int()> get; std::function<void(int)> set;
    std::function<std::wstring(int)> fmt; std::function<void()> click; std::function<std::wstring()> dyn;
    std::function<bool()> active;
    std::function<int(int)> toDisp, fromDisp; int amn, amx;
    std::function<bool()> shown; std::wstring tip;
    float hov, prs, vis, flash; Spring sp; bool init; int card; int smask;
    float kv = 0.f, kp = -1.f;                                          // slider knob speed (for the liquid stretch)
};
struct CardDef { int page; RF r; std::wstring title; };
static std::vector<Item> IT;
static std::vector<CardDef> CARDS;
static RF gEditName, gEditTitle;
static const int NPAGES = 8;
static const int PG_S0 = 8, PG_S1 = 9, PG_S2 = 10, PG_S3 = 11, PG_S4 = 12, PG_SC = 13, PG_GLOBAL = 14, PG_COMPACT = 15, PG_SHARE = 16, PG_WIZ = 17, PG_RESC = 18;
static const float NAVY = 100.f, NAVS = 38.f;
static const float RCX = 340, RCY = 220, RCW = 440, RCH = 240;     // display-mode confirm panel
static const float SHX = 210, SHY = 150, SHW = 700, SHH = 400;     // share panel
static const int PG_XPOP = 19, PG_XPOPC = 20, PG_CPOP = 21, PG_CPOPC = 22, PG_S5 = 23, PG_TUN = 24, PG_UPD = 25;
static int SetPg(int t) { return t < 5 ? PG_S0 + t : PG_S5; }   // floating editors (full / compact)
static const int NAV_ORDER[8] = { 0, 1, 2, 3, 6, 7, 5, 4 };   // sidebar place -> page
static const int NAV_SLOT[8] = { 0, 1, 2, 3, 7, 6, 4, 5 };    // page -> sidebar place
static const int CSLOT[9] = { 0, 1, 2, 3, 4, 8, 7, 5, 6 };    // compact tab -> place (home, screens, display, color, looks, res, crosshair, zoom, profiles)
static const float CTOP = 108.f, CTW = (380.f - 28.f) / 9.f;              // compact: content top, tab width
static bool gPartPop = false, gColPop = false; static float gPartT = 0.f, gColT = 0.f;
static int gXPopPart = 0, gCPKey = XK_LNCOL, gCPItem = -1; static bool gCPDrag = false; static int gCPZone = 0;
static float gCP_h = 120.f, gCP_s = 1.f, gCP_v = 1.f, gCP_a = 1.f; static unsigned gCPStart = 0;
static RF gPopR[2][12];
static int gCTab = 0; static float gCScr[9] = {}, gCScrT[9] = {}, gCMax[9] = {}; static float gParBX = 0.f, gParBY = 0.f;

static void Kick() { gDirty = true; }
static std::wstring F(const wchar_t* f, int v) { wchar_t b[64]; swprintf(b, 64, f, v); return b; }
static std::wstring SignedF(int v) { return F(L"%+d", v); }
static std::wstring VibText(int d, int v) {
    if (NV[d].vendor == 0) { int span = std::max(1, NV[d].mx - NV[d].mn); return F(L"%d%%", 50 + (v - NV[d].mn) * 50 / span); }
    return F(L"%d", v);
}
static int VibLevel(int d) { return P[cur].nv[d] >= 0 ? P[cur].nv[d] : NV[d].orig; }

// ---- forward declarations
static void UnlockGamma();
static void SetTimerZoom();
static void ShowToast(const std::wstring& t, const std::wstring& v, float frac);
static void Identify();
static void ToggleCompact();
static void ApplyBackdrop();
static void XCursorUpdate();
static void XCursorRestore();
static void XCursorReset();
static int FirstActiveGpu();
static int WVibGet();
static void WVibSet(int b);

// ---- undo / redo
struct Snap { int idx; Profile p; };
static std::vector<Snap> gUndo, gRedo; static DWORD gLastPush = 0;
static void PushUndo(bool coalesce) {
    DWORD t = GetTickCount();
    if (coalesce && t - gLastPush < 700 && !gUndo.empty() && gUndo.back().idx == cur) { gLastPush = t; return; }
    gUndo.push_back({ cur, P[cur] }); if (gUndo.size() > 150) gUndo.erase(gUndo.begin());
    gRedo.clear(); gLastPush = t;
}

static void LoadEdits() { gSelAll = false; }
static void PullTexts() { if (P[cur].name.empty()) P[cur].name = L"Profile " + std::to_wstring(cur + 1); }
static std::wstring* FieldStr(int f) { return f == 0 ? &P[cur].name : f == 1 ? &P[cur].title : f == 2 ? &gCustW : f == 3 ? &gCustH : f == 4 ? &gCustHz : &gX.name; }
static void Unfocus() { if (gFocus >= 0) { gFocus = -1; PullTexts(); SaveIni(); Kick(); } }
static void SelectProfile(int i) {
    int n = (int)P.size(); PullTexts();
    cur = ((i % n) + n) % n; LoadEdits(); Kick();
}
static void DoUndoRedo(bool redo) {
    auto& from = redo ? gRedo : gUndo; auto& to = redo ? gUndo : gRedo;
    if (from.empty()) return;
    Snap s = from.back(); from.pop_back();
    if (s.idx >= (int)P.size()) return;
    to.push_back({ s.idx, P[s.idx] });
    P[s.idx] = s.p;
    if (s.idx != cur) SelectProfile(s.idx); else LoadEdits();
    ShowToast(redo ? L"REDO" : L"UNDO", P[cur].name, -1.f);
    Kick();
}
static void DoSave() { PullTexts(); SaveIni(); ShowToast(L"SAVED", P[cur].name, -1.f); Kick(); }
static void DoNew() {
    PullTexts();
    Profile p = P[cur]; p.name = L"Profile " + std::to_wstring(P.size() + 1); p.title.clear();
    P.push_back(p); cur = (int)P.size() - 1; LoadEdits(); SaveIni(); Kick();
}
static void DoDelete() {
    if (P.size() > 1 && cur > 0) { PullTexts(); P.erase(P.begin() + cur); cur = 0; gUndo.clear(); gRedo.clear(); LoadEdits(); SaveIni(); Kick(); }
}
static void DoReset() {
    PushUndo(false);
    for (int i = 0; i < NG; i++) P[cur].g[i] = GDEF[i];
    for (int i = 0; i < NM; i++) P[cur].m[i] = MDEF[i];
    for (int i = 0; i < 4; i++) P[cur].nv[i] = -1;
    P[cur].magOn = 0; Kick();
}
static void NumCancel() { if (gNumIdx >= 0) { gNumIdx = -1; Kick(); } }
static void NumOpen(int i) {
    Item& it = IT[i];
    gNumIdx = i; gNumSel = true; gCaretT = 0.f;
    int v = it.get(); gNumBuf = std::to_wstring(it.toDisp ? it.toDisp(v) : v);
    Kick();
}
static void NumApply(bool close) {
    if (gNumIdx < 0 || gNumIdx >= (int)IT.size()) { gNumIdx = -1; return; }
    Item& it = IT[gNumIdx];
    if (!gNumBuf.empty() && gNumBuf != L"-") {
        long v = wcstol(gNumBuf.c_str(), nullptr, 10);
        int raw = it.fromDisp ? it.fromDisp((int)v) : (int)v;
        raw = std::max(it.amn, std::min(it.amx, raw));
        if (raw != it.get()) { if (it.prof) PushUndo(true); it.set(raw); }
    }
    if (close) gNumIdx = -1;
    Kick();
}
static void UnlockGamma() {
    HKEY k; DWORD v = 0, sz = sizeof v;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\ICM", 0, KEY_READ | KEY_WOW64_64KEY, &k) == ERROR_SUCCESS) {
        RegQueryValueExW(k, L"GdiIcmGammaRange", nullptr, nullptr, (BYTE*)&v, &sz); RegCloseKey(k);
    }
    if (v >= 256) { ShowToast(L"GAMMA", L"Already unlocked", -1.f); return; }
    HINSTANCE r = ShellExecuteW(hWnd, L"runas", L"reg.exe",
        L"add \"HKLM\\SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\ICM\" /v GdiIcmGammaRange /t REG_DWORD /d 256 /f", nullptr, SW_HIDE);
    ShowToast(L"GAMMA", (INT_PTR)r > 32 ? L"Unlocked - sign out or restart to apply" : L"Cancelled", -1.f);
}
static void GoPage(int p) {
    gPartPop = false; gColPop = false; NumCancel(); Unfocus(); if (p != gPage) { gPage = p; gPageT = 0.f; gPageClock = 0.f; } Kick(); }
static void ShowMain() {
    if (!IsWindowVisible(hWnd) || gShowTarget == 0) { gShowT = 0.f; gPageClock = 0.f; gIntroT = 0.f; }
    gShowTarget = 1;
    ShowWindow(hWnd, IsIconic(hWnd) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(hWnd); Kick();
}
static void ToggleWindow() {
    if (IsWindowVisible(hWnd) && !IsIconic(hWnd) && gShowTarget == 1) { gShowTarget = 0; Kick(); }
    else ShowMain();
}
static void Quit() { DestroyWindow(hWnd); }
static void CloseSettings() { gSettings = false; if (gCap >= 0) { gCap = -1; RegAll(); } SaveIni(); Kick(); }

// ---- share codes + files
static const char* B64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
static std::wstring B64Enc(const std::vector<unsigned char>& b) {
    std::wstring s;
    for (size_t i = 0; i < b.size(); i += 3) {
        unsigned v = b[i] << 16 | (i + 1 < b.size() ? b[i + 1] << 8 : 0) | (i + 2 < b.size() ? b[i + 2] : 0);
        s += (wchar_t)B64[(v >> 18) & 63]; s += (wchar_t)B64[(v >> 12) & 63];
        if (i + 1 < b.size()) s += (wchar_t)B64[(v >> 6) & 63];
        if (i + 2 < b.size()) s += (wchar_t)B64[v & 63];
    }
    return s;
}
static bool B64Dec(const std::wstring& s, size_t from, std::vector<unsigned char>& b) {
    unsigned acc = 0; int bits = 0;
    for (size_t i = from; i < s.size(); i++) {
        wchar_t c = s[i]; if (c > 127) break;
        const char* f = strchr(B64, (char)c); if (!f || !*f) break;
        acc = (acc << 6) | (unsigned)(f - B64); bits += 6;
        if (bits >= 8) { bits -= 8; b.push_back((unsigned char)((acc >> bits) & 0xFF)); }
    }
    return !b.empty();
}
static std::wstring ProfileCode(const Profile& p) {
    std::vector<unsigned char> b; b.push_back(2);
    std::wstring nm = p.name.substr(0, 24);
    char u8[128] = {}; int n = WideCharToMultiByte(CP_UTF8, 0, nm.c_str(), (int)nm.size(), u8, 100, nullptr, nullptr);
    n = std::max(0, std::min(n, 100));
    b.push_back((unsigned char)n); for (int i = 0; i < n; i++) b.push_back((unsigned char)u8[i]);
    auto put = [&](int v) { short s = (short)v; b.push_back((unsigned char)(s & 0xFF)); b.push_back((unsigned char)((s >> 8) & 0xFF)); };
    for (int i = 0; i < NG; i++) put(p.g[i]);
    for (int i = 0; i < NM; i++) put(p.m[i]);
    put(p.magOn);
    int boost = -1;
    if (!NV.empty() && p.nv[0] >= 0) boost = (int)lroundf((p.nv[0] - NV[0].neutral) * 100.f / std::max(1, NV[0].mx - NV[0].neutral));
    put(boost);
    return L"VITALITY-" + B64Enc(b);
}
static bool ImportCode(const std::wstring& text, Profile& p) {
    std::vector<unsigned char> b; int ver = 0;
    size_t k = text.find(L"VITALITY-");
    if (k != std::wstring::npos) { if (!B64Dec(text, k + 9, b)) return false; ver = 2; }
    else if ((k = text.find(L"VP1.")) != std::wstring::npos) { if (!B64Dec(text, k + 4, b)) return false; ver = 1; }
    else return false;
    size_t o = 1;
    p = NewProfile(L"Imported preset");
    if (ver == 2) {
        if (b.size() < 2 || b[0] != 2) return false;
        size_t n = b[1]; o = 2;
        if (b.size() < o + n) return false;
        if (n) { wchar_t w[128] = {}; int m = MultiByteToWideChar(CP_UTF8, 0, (const char*)&b[o], (int)n, w, 120); if (m > 0) p.name.assign(w, (size_t)m); }
        o += n;
    } else if (b.empty() || b[0] != 1) return false;
    if (b.size() < o + 2 * (NG + NM + 2)) return false;
    auto get = [&]() { short s = (short)(b[o] | (b[o + 1] << 8)); o += 2; return (int)s; };
    for (int i = 0; i < NG; i++) p.g[i] = std::max(GXMIN[i], std::min(GXMAX[i], get()));
    for (int i = 0; i < NM; i++) p.m[i] = std::max(MXMIN[i], std::min(MXMAX[i], get()));
    p.magOn = get() && gMagOk ? 1 : 0;
    int boost = get();
    for (size_t d = 0; d < NV.size() && d < 4; d++)
        p.nv[d] = boost < 0 ? -1 : NV[d].neutral + (int)lroundf((NV[d].mx - NV[d].neutral) * std::min(100, boost) / 100.f);
    return true;
}
static bool AddImported(Profile p) {
    std::wstring base = p.name.empty() ? std::wstring(L"Imported preset") : p.name, nm = base;
    for (int k = 2; ; k++) {
        bool clash = false; for (auto& q : P) if (q.name == nm) clash = true;
        if (!clash) break;
        nm = base + L" " + std::to_wstring(k);
    }
    p.name = nm; p.title.clear();
    PullTexts();
    P.push_back(p); cur = (int)P.size() - 1; LoadEdits(); SaveIni(); Kick();
    ShowToast(L"PRESET IMPORTED", p.name, -1.f);
    return true;
}
static void SetClip(const std::wstring& s) {
    if (!OpenClipboard(hWnd)) return;
    EmptyClipboard();
    HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, (s.size() + 1) * sizeof(wchar_t));
    if (hg) { memcpy(GlobalLock(hg), s.c_str(), (s.size() + 1) * sizeof(wchar_t)); GlobalUnlock(hg); SetClipboardData(CF_UNICODETEXT, hg); }
    CloseClipboard();
}
static std::wstring GetClip() {
    std::wstring s;
    if (OpenClipboard(hWnd)) {
        HANDLE hd = GetClipboardData(CF_UNICODETEXT);
        if (hd) { const wchar_t* p = (const wchar_t*)GlobalLock(hd); if (p) s = p; GlobalUnlock(hd); }
        CloseClipboard();
    }
    return s;
}
static void CopyCode() { PullTexts(); SetClip(ProfileCode(P[cur])); ShowToast(L"CODE COPIED", P[cur].name, -1.f); }
static void PasteCode() {
    Profile p;
    if (!ImportCode(GetClip(), p)) { ShowToast(L"NO PRESET CODE", L"Copy a VITALITY- code first", -1.f); return; }
    AddImported(p);
}
static bool XImportText(const std::wstring& t);
static bool ImportFile(const std::wstring& path) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    char buf[65536]; DWORD rd = 0; ReadFile(f, buf, sizeof buf - 1, &rd, nullptr); CloseHandle(f);
    std::wstring w;
    if (rd >= 2 && (unsigned char)buf[0] == 0xFF && (unsigned char)buf[1] == 0xFE) w.assign((const wchar_t*)(buf + 2), (rd - 2) / 2);
    else { std::vector<wchar_t> t(rd + 1); int n = MultiByteToWideChar(CP_UTF8, 0, buf, (int)rd, t.data(), (int)rd + 1); if (n > 0) w.assign(t.data(), (size_t)n); }
    if (w.find(L"VXH-") != std::wstring::npos && XImportText(w)) return true;     // a shared crosshair
    Profile p;
    if (!ImportCode(w, p)) { ShowToast(L"NOT A PRESET", L"That file has no Vitality code", -1.f); return false; }
    return AddImported(p);
}
static void SaveFileDlg() {
    PullTexts();
    std::wstring nm = P[cur].name;
    for (auto& c : nm) if (wcschr(L"\\/:*?\"<>|", c)) c = L'_';
    wchar_t file[MAX_PATH] = {}; wcsncpy_s(file, (nm + L".vitality").c_str(), _TRUNCATE);
    OPENFILENAMEW of; memset(&of, 0, sizeof of); of.lStructSize = sizeof of; of.hwndOwner = hWnd;
    of.lpstrFilter = L"Vitality preset (*.vitality)\0*.vitality\0All files\0*.*\0"; of.lpstrFile = file; of.nMaxFile = MAX_PATH;
    of.lpstrDefExt = L"vitality"; of.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
    if (!GetSaveFileNameW(&of)) return;
    std::wstring txt = L"Vitality preset\r\nName: " + P[cur].name + L"\r\nImport: open Vitality > Profiles > Import, or drop this file on the window.\r\n\r\n" + ProfileCode(P[cur]) + L"\r\n";
    int n = WideCharToMultiByte(CP_UTF8, 0, txt.c_str(), (int)txt.size(), nullptr, 0, nullptr, nullptr);
    std::vector<char> u(n > 0 ? n : 1); WideCharToMultiByte(CP_UTF8, 0, txt.c_str(), (int)txt.size(), u.data(), n, nullptr, nullptr);
    HANDLE f = CreateFileW(file, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) { ShowToast(L"SAVE FAILED", L"Could not write the file", -1.f); return; }
    DWORD wr = 0; WriteFile(f, u.data(), (DWORD)std::max(0, n), &wr, nullptr); CloseHandle(f);
    ShowToast(L"PRESET FILE SAVED", P[cur].name, -1.f);
}
static void OpenFileDlg() {
    wchar_t file[MAX_PATH] = {};
    OPENFILENAMEW of; memset(&of, 0, sizeof of); of.lStructSize = sizeof of; of.hwndOwner = hWnd;
    of.lpstrFilter = L"Vitality preset (*.vitality)\0*.vitality\0Text files\0*.txt\0All files\0*.*\0"; of.lpstrFile = file; of.nMaxFile = MAX_PATH;
    of.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (GetOpenFileNameW(&of)) ImportFile(file);
}
static void OpenShare() { PullTexts(); gFocus = -1; gShareCode = ProfileCode(P[cur]); gShare = true; Kick(); }
static void CloseShare() { gShare = false; Kick(); }
static void WizPickTarget() {
    if (gWizTgt >= 0 && gWizTgt < (int)MON.size() && gWizTgt != gWizRef) return;
    gWizTgt = gWizRef;
    for (int i = 0; i < (int)MON.size() && i < MAXMON; i++) if (i != gWizRef) { gWizTgt = i; break; }
}
static void OpenWizard() {
    if (MON.empty()) return;
    gShare = false; if (gSettings) CloseSettings(); Unfocus();
    memcpy(gWizBackup, gCal, sizeof gCal); gWizBackupOn = gCalOn; gCalOn = true;
    gWizRef = 0; for (int i = 0; i < (int)MON.size() && i < MAXMON; i++) if (MON[i].primary) gWizRef = i;
    gWizTgt = -1; WizPickTarget();
    gWizStep = 0; gWizStepT = 0.f; gWiz = true; gPatchDirty = true; Kick();
}
static void CloseWizard(bool keep) {
    if (!keep) { memcpy(gCal, gWizBackup, sizeof gCal); gCalOn = gWizBackupOn; }
    gWiz = false; SaveIni(); Kick();
    if (keep) ShowToast(L"SCREENS MATCHED", gCalOn ? L"Matching on" : L"Matching off", -1.f);
}
static void WizGo(int d) { gWizStep = std::max(0, std::min(4, gWizStep + d)); gWizStepT = 0.f; gPatchDirty = true; Kick(); }
// ---- best colors tuner state
static bool gTun = false, gTunBefore = false, gTunAdv = false; static int gTunStep = 0, gTunMon = 0, gTunLvl = 0, gTunCol = 0, gTunPadDrag = -1;
static int gTunBackup[MAXMON][NTU]; static bool gTunBackupOn = true; static float gTunStepT = 10.f;
static int gAbDim = 0, gAbRound = 0, gAbShow = -1, gAbCenter = 0, gAbStep = 0; static bool gAbDone = false;
static const int TUN_STEPS = 8;   // start, blacks, whites, gamma, grays, colors, taste, done
static const float TUX = 24, TUY = 92, TUW = 700, TUH = 584, TCX = 744, TCY = 92, TCW = 352, TCH = 584, TIX = TCX + 20, TIW = TCW - 40;
static int TunM() { return std::max(0, std::min(std::min((int)MON.size(), MAXMON) - 1, gTunMon)); }
static int& TunV(int k) { return gTune[TunM()][k]; }
static int TunWinMon() {
    RECT r; if (!hWnd || !GetWindowRect(hWnd, &r)) return 0;
    POINT c = { (r.left + r.right) / 2, (r.top + r.bottom) / 2 };
    for (int i = 0; i < (int)MON.size() && i < MAXMON; i++) if (PtInRect(&MON[i].rc, c)) return i;
    return 0;
}
static void AbBegin(int dim) {
    gAbDim = dim; gAbRound = 0; gAbShow = -1;
    gAbCenter = dim == 0 ? TunV(TU_SAT) : (dim == 1 ? TunV(TU_WB) : TunV(TU_GAMALL));
    gAbStep = dim == 0 ? 18 : (dim == 1 ? 36 : 12);
}
static void AbApply(int v) {
    if (gAbDim == 0) TunV(TU_SAT) = std::max(TUMIN[TU_SAT], std::min(TUMAX[TU_SAT], v));
    else if (gAbDim == 1) TunV(TU_WB) = std::max(-100, std::min(100, v));
    else TunV(TU_GAMALL) = std::max(TUMIN[TU_GAMALL], std::min(TUMAX[TU_GAMALL], v));
}
static void AbShow(int w) { gAbShow = w; AbApply(gAbCenter + (w == 0 ? -gAbStep : gAbStep)); Kick(); }
static void AbKeep() {
    if (gAbShow < 0) return;
    gAbCenter += gAbShow == 0 ? -gAbStep : gAbStep;
    AbApply(gAbCenter);
    gAbStep = std::max(2, gAbStep / 2); gAbShow = -1;
    if (++gAbRound >= 3) { if (gAbDim < 2) AbBegin(gAbDim + 1); else gAbDone = true; }
    Kick();
}
static int TunMainMon() { int mm = 0; for (int i = 0; i < (int)MON.size() && i < MAXMON; i++) if (MON[i].primary) mm = i; return mm; }
// One click for every screen: each screen gets its own fix from what it reports, and a "Best Colors" profile
// (visible on the Display and Color pages) adds the polish, tuned for the main screen.
static void TunAutoAll() {
    int nm = std::min((int)MON.size(), MAXMON);
    for (int m = 0; m < nm; m++) {
        TuneReset(m);
        const EdidI& e = MonEdid(m);
        bool hdr = ((gHdrMask >> m) & 1) != 0;
        if (e.ok && e.area > 1.12f) gTune[m][TU_GAMUT] = std::min(85, 55 + (int)lroundf((e.area - 1.12f) * 120.f));   // wide-color panel: stop the cartoon look
        if (e.ok && e.area < 0.88f) { gTune[m][TU_SHADOW] = 8; gTune[m][TU_HIGH] = 15; }     // budget panel: open shadows, keep highlights
        if (!hdr && e.gamOk && fabsf(e.gamma - 2.2f) > 0.04f)                        // panel gamma off target: correct it
            gTune[m][TU_GAMALL] = std::max(TUMIN[TU_GAMALL], std::min(TUMAX[TU_GAMALL], (int)lroundf(100.f * e.gamma / 2.2f)));
        if (e.ok) {
            float dx = e.p[6] - 0.3127f, dy = e.p[7] - 0.3290f;                     // white point off D65: bluish (low x) gets warmed, yellowish cooled
            if (fabsf(dx) > 0.004f || fabsf(dy) > 0.004f) {
                gTune[m][TU_WB] = std::max(-60, std::min(60, (int)lroundf(-dx * 4000.f)));
                gTune[m][TU_WB + 1] = std::max(-60, std::min(60, (int)lroundf(dy * 3000.f)));
            }
            if (e.area < 1.05f) {                                                    // weak primaries get a little extra richness
                if (e.p[0] < 0.62f) gTune[m][TU_COL + 0 * 3 + 1] = std::min(40, (int)lroundf((0.64f - e.p[0]) * 600.f));
                if (e.p[3] < 0.57f) gTune[m][TU_COL + 2 * 3 + 1] = std::min(40, (int)lroundf((0.60f - e.p[3]) * 500.f));
                if (e.p[5] > 0.08f) gTune[m][TU_COL + 4 * 3 + 1] = std::min(30, (int)lroundf((e.p[5] - 0.06f) * 600.f));
            }
        } else if (MON[m].internal) { gTune[m][TU_SHADOW] = 6; gTune[m][TU_WB] = 10; }  // laptop screen with no data: usually cool and flat
    }
    const EdidI& e = MonEdid(TunMainMon());
    int kind = !e.ok ? 1 : (e.area > 1.12f ? 0 : (e.area < 0.88f ? 2 : 1));        // 0 wide, 1 standard or unknown, 2 limited
    Look L; memset(&L, 0, sizeof L); L.name = L"Best Colors"; L.desc = L"";
    static const float nvk[3] = { 0.10f, 0.40f, 0.60f };
    static const int gc[3][4] = { { 104, 100, 4, -3 }, { 105, 102, 5, -4 }, { 106, 103, 6, -4 } };   // contrast, gamma, shadows, highlights
    static const int mc[3][2] = { { 104, 102 }, { 128, 103 }, { 145, 104 } };                     // saturation, contrast
    L.nv = nvk[kind];
    L.gs[0][0] = 2; L.gs[0][1] = gc[kind][0]; L.gs[1][0] = 3; L.gs[1][1] = gc[kind][1];
    L.gs[2][0] = 4; L.gs[2][1] = gc[kind][2]; L.gs[3][0] = 5; L.gs[3][1] = gc[kind][3];
    L.ms[0][0] = 1; L.ms[0][1] = mc[kind][0]; L.ms[1][0] = 6; L.ms[1][1] = mc[kind][1];
    PullTexts();
    int idx = -1; for (int i = 0; i < (int)P.size(); i++) if (P[i].name == L"Best Colors") idx = i;
    if (idx < 0) { P.push_back(NewProfile(L"Best Colors")); idx = (int)P.size() - 1; }
    ApplyLookTo(P[idx], L);
    cur = idx; LoadEdits();
    gTuneOn = true;
    static const wchar_t* kn[3] = { L"wide color", L"standard color", L"limited color" };
    ShowToast(L"AUTO TUNED", std::to_wstring(nm) + (nm == 1 ? L" screen" : L" screens") + L"  \u00B7  " + kn[kind], -1.f);
    SaveIni(); Kick();
}
static void OpenTuner() {
    if (MON.empty()) return;
    if (gCompact) ToggleCompact();
    gShare = false; if (gSettings) CloseSettings(); Unfocus();
    memcpy(gTunBackup, gTune, sizeof gTune); gTunBackupOn = gTuneOn; gTuneOn = true; gTunBefore = false;
    gTunMon = TunWinMon(); gTunStep = 0; gTunStepT = 0.f; gTunLvl = 0; gTunCol = 0; gAbDone = false; AbBegin(0);
    gTun = true; Kick();
}
static void CloseTuner(bool keep) {
    if (!keep) {
        memcpy(gTune, gTunBackup, sizeof gTune); gTuneOn = gTunBackupOn;
    }
    gTun = false; gTunBefore = false; gTunPadDrag = -1; SaveIni(); Kick();
    if (keep) ShowToast(L"BEST COLORS", gTuneOn ? L"Saved for this screen" : L"Off", -1.f);
}
static void TunGo(int d) {
    if (gTunStep == 6 && gAbShow >= 0) { AbApply(gAbCenter); gAbShow = -1; }   // leaving mid-round: keep the last pick
    gTunStep = std::max(0, std::min(TUN_STEPS - 1, gTunStep + d)); gTunStepT = 0.f;
    if (gTunStep == 6 && (gAbDone || gAbShow >= 0)) { gAbDone = false; AbBegin(0); }
    Kick();
}
static void TunResetStep() {
    int m = TunM();
    auto rs = [&](int a, int b) { for (int k = a; k < b; k++) gTune[m][k] = TUDEF[k]; };
    switch (gTunStep) {
    case 1: rs(TU_BLK, TU_BLK + 4); gTune[m][TU_SHADOW] = 0; break;
    case 2: rs(TU_WHT, TU_WHT + 4); gTune[m][TU_HIGH] = 0; break;
    case 3: rs(TU_GAM, TU_GAM + 4); break;
    case 4: if (gTunLvl == 0) rs(TU_WB, TU_WB + 2); else rs(TU_GS + (gTunLvl - 1) * 2, TU_GS + gTunLvl * 2); break;
    case 5: rs(TU_COL + gTunCol * 3, TU_COL + gTunCol * 3 + 3); break;
    case 6: gTune[m][TU_SAT] = 100; gTune[m][TU_WB] = 0; gTune[m][TU_GAMALL] = 100; gAbDone = false; AbBegin(0); break;
    case 7: TuneReset(m); break;
    }
    Kick();
}
static bool TunItemOn(const Item& it) { return it.smask == 0 || ((it.smask >> gTunStep) & 1); }
static int TunPadIdx() { return gTunLvl == 0 ? TU_WB : TU_GS + (gTunLvl - 1) * 2; }
static void TunPadPick(const Item& it, float x, float y) {
    float u = (x - (it.r.x + it.r.w / 2)) / (it.r.w / 2), v = -(y - (it.r.y + it.r.h / 2)) / (it.r.h / 2);
    float l = sqrtf(u * u + v * v); if (l > 1.f) { u /= l; v /= l; }
    int k = TunPadIdx();
    TunV(k) = (int)lroundf(u * 100.f); TunV(k + 1) = (int)lroundf(v * 100.f);
    Kick();
}

// ---- icons: one consistent line set, drawn as vectors
enum { IC_SCREENS, IC_DISPLAY, IC_COLOR, IC_LOOKS, IC_PROFILES, IC_ZOOM, IC_RES, IC_XHAIR, IC_HOME,
       IC_LINES, IC_OUTER, IC_DOT, IC_RING, IC_SHAPE, IC_OUTLINE, IC_GLOW, IC_FX, IC_FIRE, IC_MOVE, IC_GEAR, IC_DICE, IC_SHARE };
static void DrawIcon(int id, float cx, float cy, float s, D2D1_COLOR_F c, float sw = 1.6f) {
    float h = s / 2;
    ID2D1RenderTarget* rt = C->rt;
    auto P = [&](float x, float y) { return D2D1::Point2F(cx + x * h, cy + y * h); };
    auto L = [&](float x0, float y0, float x1, float y1) { rt->DrawLine(P(x0, y0), P(x1, y1), B(c), sw, gRound); };
    auto O = [&](float x, float y, float r) { rt->DrawEllipse(D2D1::Ellipse(P(x, y), r * h, r * h), B(c), sw); };
    auto Dd = [&](float x, float y, float r) { rt->FillEllipse(D2D1::Ellipse(P(x, y), r * h, r * h), B(c)); };
    auto RR = [&](float x0, float y0, float x1, float y1, float r) {
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx + x0 * h, cy + y0 * h, cx + x1 * h, cy + y1 * h), r * h, r * h), B(c), sw); };
    auto path = [&](std::function<void(ID2D1GeometrySink*)> f, bool fill) {
        ID2D1PathGeometry* pg = nullptr; ID2D1GeometrySink* sk = nullptr;
        if (SUCCEEDED(gD2D->CreatePathGeometry(&pg)) && SUCCEEDED(pg->Open(&sk))) {
            f(sk); sk->Close();
            if (fill) rt->FillGeometry(pg, B(c)); else rt->DrawGeometry(pg, B(c), sw, gRound);
        }
        SafeRelease(sk); SafeRelease(pg);
    };
    auto poly = [&](std::initializer_list<D2D1_POINT_2F> pts, bool closed) {
        path([&](ID2D1GeometrySink* sk) {
            auto it = pts.begin(); sk->BeginFigure(P(it->x, it->y), D2D1_FIGURE_BEGIN_HOLLOW);
            for (++it; it != pts.end(); ++it) sk->AddLine(P(it->x, it->y));
            sk->EndFigure(closed ? D2D1_FIGURE_END_CLOSED : D2D1_FIGURE_END_OPEN); }, false);
    };
    switch (id) {
    case IC_SCREENS: RR(-0.9f, -0.72f, 0.9f, 0.42f, 0.14f); L(0, 0.42f, 0, 0.7f); L(-0.42f, 0.78f, 0.42f, 0.78f); break;
    case IC_DISPLAY: O(0, 0, 0.36f); for (int i = 0; i < 8; i++) { float a = i * 0.7854f; L(cosf(a) * 0.62f, sinf(a) * 0.62f, cosf(a) * 0.88f, sinf(a) * 0.88f); } break;
    case IC_COLOR:
        path([&](ID2D1GeometrySink* sk) {
            sk->BeginFigure(P(0, -0.92f), D2D1_FIGURE_BEGIN_HOLLOW); sk->AddLine(P(0.5f, 0.f));
            sk->AddArc(D2D1::ArcSegment(P(-0.5f, 0.f), D2D1::SizeF(0.583f * h, 0.583f * h), 0.f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_LARGE));
            sk->EndFigure(D2D1_FIGURE_END_CLOSED); }, false);
        break;
    case IC_LOOKS: poly({ { 0, -0.92f }, { 0.22f, -0.22f }, { 0.92f, 0 }, { 0.22f, 0.22f }, { 0, 0.92f }, { -0.22f, 0.22f }, { -0.92f, 0 }, { -0.22f, -0.22f } }, true); break;
    case IC_PROFILES:
        O(0, -0.42f, 0.32f);
        path([&](ID2D1GeometrySink* sk) {
            sk->BeginFigure(P(-0.74f, 0.86f), D2D1_FIGURE_BEGIN_HOLLOW);
            sk->AddBezier(D2D1::BezierSegment(P(-0.74f, 0.08f), P(0.74f, 0.08f), P(0.74f, 0.86f)));
            sk->EndFigure(D2D1_FIGURE_END_OPEN); }, false);
        break;
    case IC_ZOOM: O(-0.14f, -0.14f, 0.54f); { float o = sw; sw = o * 1.35f; L(0.27f, 0.27f, 0.82f, 0.82f); sw = o; } L(-0.38f, -0.14f, 0.1f, -0.14f); L(-0.14f, -0.38f, -0.14f, 0.1f); break;
    case IC_RES: RR(-0.9f, -0.64f, 0.9f, 0.64f, 0.14f); L(-0.42f, 0.24f, 0.42f, -0.24f);
        L(0.42f, -0.24f, 0.12f, -0.27f); L(0.42f, -0.24f, 0.3f, 0.04f); L(-0.42f, 0.24f, -0.12f, 0.27f); L(-0.42f, 0.24f, -0.3f, -0.04f); break;
    case IC_XHAIR: O(0, 0, 0.52f); L(0, -0.94f, 0, -0.24f); L(0, 0.24f, 0, 0.94f); L(-0.94f, 0, -0.24f, 0); L(0.24f, 0, 0.94f, 0); Dd(0, 0, 0.1f); break;
    case IC_HOME: poly({ { -0.86f, 0.04f }, { 0, -0.78f }, { 0.86f, 0.04f } }, false); poly({ { -0.58f, -0.22f }, { -0.58f, 0.84f }, { 0.58f, 0.84f }, { 0.58f, -0.22f } }, false);
        poly({ { -0.18f, 0.84f }, { -0.18f, 0.36f }, { 0.18f, 0.36f }, { 0.18f, 0.84f } }, false); break;
    case IC_LINES: L(0, -0.9f, 0, -0.3f); L(0, 0.3f, 0, 0.9f); L(-0.9f, 0, -0.3f, 0); L(0.3f, 0, 0.9f, 0); break;
    case IC_OUTER: L(0, -0.5f, 0, -0.18f); L(0, 0.18f, 0, 0.5f); L(-0.5f, 0, -0.18f, 0); L(0.18f, 0, 0.5f, 0);
        L(0, -0.96f, 0, -0.72f); L(0, 0.72f, 0, 0.96f); L(-0.96f, 0, -0.72f, 0); L(0.72f, 0, 0.96f, 0); break;
    case IC_DOT: Dd(0, 0, 0.34f); break;
    case IC_RING: O(0, 0, 0.66f); break;
    case IC_SHAPE: poly({ { 0, -0.8f }, { 0.82f, 0.62f }, { -0.82f, 0.62f } }, true); break;
    case IC_OUTLINE: RR(-0.78f, -0.78f, 0.78f, 0.78f, 0.22f); RR(-0.4f, -0.4f, 0.4f, 0.4f, 0.1f); break;
    case IC_GLOW: { Dd(0, 0, 0.3f); D2D1_COLOR_F o = c; c.a = o.a * 0.6f; O(0, 0, 0.56f); c.a = o.a * 0.3f; O(0, 0, 0.84f); c = o; } break;
    case IC_FX: L(-0.82f, 0.82f, 0.22f, -0.22f); L(0.58f, -0.92f, 0.58f, -0.24f); L(0.24f, -0.58f, 0.92f, -0.58f); Dd(-0.1f, -0.75f, 0.08f); Dd(0.75f, 0.1f, 0.08f); break;
    case IC_FIRE: for (int i = 0; i < 8; i++) { float a = i * 0.7854f, r1 = (i & 1) ? 0.62f : 0.94f; L(cosf(a) * 0.28f, sinf(a) * 0.28f, cosf(a) * r1, sinf(a) * r1); } break;
    case IC_MOVE: L(0, -0.9f, 0, 0.9f); L(-0.9f, 0, 0.9f, 0);
        L(0, -0.9f, -0.24f, -0.64f); L(0, -0.9f, 0.24f, -0.64f); L(0, 0.9f, -0.24f, 0.64f); L(0, 0.9f, 0.24f, 0.64f);
        L(-0.9f, 0, -0.64f, -0.24f); L(-0.9f, 0, -0.64f, 0.24f); L(0.9f, 0, 0.64f, -0.24f); L(0.9f, 0, 0.64f, 0.24f); break;
    case IC_GEAR: O(0, 0, 0.3f); O(0, 0, 0.6f); { float o = sw; sw = o * 1.7f; for (int i = 0; i < 8; i++) { float a = i * 0.7854f; L(cosf(a) * 0.66f, sinf(a) * 0.66f, cosf(a) * 0.88f, sinf(a) * 0.88f); } sw = o; } break;
    case IC_DICE: RR(-0.8f, -0.8f, 0.8f, 0.8f, 0.26f); Dd(-0.38f, -0.38f, 0.13f); Dd(0, 0, 0.13f); Dd(0.38f, 0.38f, 0.13f); break;
    case IC_SHARE: Dd(0.55f, -0.62f, 0.18f); Dd(-0.55f, 0, 0.18f); Dd(0.55f, 0.62f, 0.18f); L(-0.55f, 0, 0.55f, -0.62f); L(-0.55f, 0, 0.55f, 0.62f); break;
    }
}

// ---- crosshair: presets, codes, drawing
static constexpr int XC(unsigned c) { return (int)c; }
static const int X_GRN = XC(0xFF00FF00), X_CYN = XC(0xFF00FFFF), X_WHT = XC(0xFFFFFFFF), X_RED = XC(0xFFFF2B2B), X_YEL = XC(0xFFFFE600),
                 X_MAG = XC(0xFFFF2BD6), X_ORG = XC(0xFFFF8C1A), X_PNK = XC(0xFFFF6EC7), X_BLU = XC(0xFF3B8CFF), X_PUR = XC(0xFFA35CFF),
                 X_LIM = XC(0xFFB8FF1F), X_BLK = XC(0xFF000000);
static const int XPAL[12] = { X_WHT, X_BLK, X_RED, X_ORG, X_YEL, X_LIM, X_GRN, X_CYN, X_BLU, X_PUR, X_MAG, X_PNK };
static const int XCE[7] = { XK_LNCOL, XK_OLCOL, XK_DTCOL, XK_RGCOL, XK_SHCOL, XK_OTCOL, XK_GLOWCOL };
static const wchar_t* XCAT[9] = { L"ALL", L"CLASSIC", L"DOTS", L"CIRCLES", L"T-SHAPE", L"PRO", L"SHAPES", L"NEON", L"MINE" };
static const wchar_t* XSHAPE[8] = { L"NONE", L"CHEVRON", L"TRIANGLE", L"SQUARE", L"DIAMOND", L"BRACKETS", L"CORNERS", L"CIRCLE" };
static const wchar_t* XANIM[5] = { L"NONE", L"RGB CYCLE", L"PULSE", L"SPIN", L"BREATHE" };
static const wchar_t* XDOT[3] = { L"CIRCLE", L"SQUARE", L"DIAMOND" };
static Xh XhDefault() { Xh x; for (int k = 0; k < NXK; k++) x.v[k] = XFL[k].def; x.name = L"Custom"; return x; }
static void XP(const wchar_t* name, int cat, int col, std::initializer_list<int> kv) {
    Xh x = XhDefault(); x.name = name; x.cat = cat;
    for (int k : { XK_LNCOL, XK_OLCOL, XK_DTCOL, XK_RGCOL, XK_SHCOL, XK_GLOWCOL }) x.v[k] = col;
    for (auto it = kv.begin(); it != kv.end();) { int k = *it++; if (it == kv.end()) break; int v = *it++; if (k >= 0 && k < NXK) x.v[k] = v; }
    if (x.v[XK_ANIM] >= 1 && x.v[XK_ANIM] <= 4) x.v[XK_ANIM] = 1 << (x.v[XK_ANIM] - 1);   // one effect -> its bit
    gXPre.push_back(x);
}
static void XhInitPresets() {
    if (!gXPre.empty()) return;
    // classic
    XP(L"Classic", 1, XC(0xFF3DFF5A), {  });
    XP(L"Classic Cyan", 1, XC(0xFF00E5FF), {  });
    XP(L"Classic White", 1, XC(0xFFFFFFFF), {  });
    XP(L"Compact", 1, XC(0xFF5CFFB0), { XK_LNLEN, 4, XK_LNGAP, 2 });
    XP(L"Fine", 1, XC(0xFFFFFFFF), { XK_LNLEN, 5, XK_LNTHK, 1 });
    XP(L"Fine Dot", 1, XC(0xFF00E5FF), { XK_LNLEN, 5, XK_LNTHK, 1, XK_DT, 1, XK_DTSZ, 1 });
    XP(L"Wide Gap", 1, XC(0xFFFFF04D), { XK_LNLEN, 5, XK_LNGAP, 6 });
    XP(L"Long", 1, XC(0xFF3DFF5A), { XK_LNLEN, 10, XK_LNGAP, 4 });
    XP(L"Solid", 1, XC(0xFFFF4FA3), { XK_LNGAP, 0 });
    XP(L"Plus Dot", 1, XC(0xFFFFFFFF), { XK_DTCOL, XC(0xFFFF3B47), XK_LNLEN, 5, XK_LNGAP, 4, XK_DT, 1 });
    XP(L"Diagonal", 1, XC(0xFFFF8A3D), { XK_LNLEN, 5, XK_LNROT, 45 });
    XP(L"Diagonal Dot", 1, XC(0xFFFFFFFF), { XK_LNLEN, 4, XK_LNGAP, 4, XK_LNROT, 45, XK_DT, 1 });
    XP(L"Soft Rounded", 1, XC(0xFFD9C2FF), { XK_LNTHK, 3, XK_LNGAP, 4, XK_LNCAP, 1 });
    XP(L"Tall", 1, XC(0xFF2EF2C8), { XK_LNLEN, 4, XK_LNVLEN, 4 });
    XP(L"Fade", 1, XC(0xFF00E5FF), { XK_LNLEN, 8, XK_GRAD, 1, XK_TIPCOL, XC(0x00FFFFFF) });
    XP(L"Gold Fade", 1, XC(0xFFFFC83D), { XK_LNLEN, 7, XK_GRAD, 1, XK_TIPCOL, XC(0x00FFC83D), XK_DT, 1 });
    // dots
    XP(L"Dot", 2, XC(0xFF3DFF5A), { XK_LN, 0, XK_DT, 1, XK_DTSZ, 3 });
    XP(L"Dot Cyan", 2, XC(0xFF00E5FF), { XK_LN, 0, XK_DT, 1, XK_DTSZ, 3 });
    XP(L"Dot White", 2, XC(0xFFFFFFFF), { XK_LN, 0, XK_DT, 1, XK_DTSZ, 3 });
    XP(L"Micro", 2, XC(0xFFFFFFFF), { XK_LN, 0, XK_DT, 1 });
    XP(L"Big Dot", 2, XC(0xFFFF3B47), { XK_LN, 0, XK_DT, 1, XK_DTSZ, 6 });
    XP(L"Pixel", 2, XC(0xFFFFF04D), { XK_LN, 0, XK_DT, 1, XK_DTSH, 1 });
    XP(L"Square", 2, XC(0xFF5CFFB0), { XK_LN, 0, XK_DT, 1, XK_DTSZ, 4, XK_DTSH, 1 });
    XP(L"Diamond", 2, XC(0xFFFF4DF0), { XK_LN, 0, XK_DT, 1, XK_DTSZ, 6, XK_DTSH, 2 });
    XP(L"Red Dot Sight", 2, XC(0xFFFF3B47), { XK_OT, 0, XK_LN, 0, XK_DT, 1, XK_DTSZ, 4, XK_GLOW, 55, XK_GLOWSZ, 4 });
    XP(L"Green Dot Sight", 2, XC(0xFF3DFF5A), { XK_OT, 0, XK_LN, 0, XK_DT, 1, XK_DTSZ, 4, XK_GLOW, 55, XK_GLOWSZ, 4 });
    XP(L"Halo", 2, XC(0xFFFFFFFF), { XK_LN, 0, XK_DT, 1, XK_RG, 1, XK_RGRAD, 6, XK_RGTHK, 1 });
    XP(L"Dot Ring", 2, XC(0xFF00E5FF), { XK_RGCOL, XC(0x99FFFFFF), XK_LN, 0, XK_DT, 1, XK_DTSZ, 3, XK_RG, 1, XK_RGRAD, 9, XK_RGTHK, 1 });
    // circles
    XP(L"Ring", 3, XC(0xFF3DFF5A), { XK_LN, 0, XK_RG, 1, XK_RGRAD, 8 });
    XP(L"Ring Dot", 3, XC(0xFF00E5FF), { XK_LN, 0, XK_RG, 1, XK_RGRAD, 8, XK_RGTHK, 1, XK_DT, 1 });
    XP(L"Thin Ring", 3, XC(0xFFFFFFFF), { XK_LN, 0, XK_RG, 1, XK_RGTHK, 1, XK_DT, 1, XK_DTSZ, 1 });
    XP(L"Ring Cross", 3, XC(0xFFFFFFFF), { XK_LNLEN, 4, XK_LNTHK, 1, XK_LNGAP, 0, XK_RG, 1, XK_RGTHK, 1 });
    XP(L"Ring Plus", 3, XC(0xFF5CFFB0), { XK_LNLEN, 3, XK_LNGAP, 11, XK_RG, 1, XK_RGRAD, 8, XK_RGTHK, 1, XK_DT, 1 });
    XP(L"Quarters", 3, XC(0xFFFFF04D), { XK_LN, 0, XK_RG, 1, XK_RGRAD, 9, XK_RGSEG, 4, XK_RGGAP, 40, XK_DT, 1 });
    XP(L"Tri Arc", 3, XC(0xFFFF3B47), { XK_LN, 0, XK_RG, 1, XK_RGRAD, 9, XK_RGSEG, 3, XK_RGGAP, 50, XK_DT, 1 });
    XP(L"Split", 3, XC(0xFFC6FF3D), { XK_LN, 0, XK_RG, 1, XK_RGRAD, 9, XK_RGSEG, 2, XK_RGGAP, 70, XK_DT, 1 });
    XP(L"Gear", 3, XC(0xFFFF8A3D), { XK_LN, 0, XK_RG, 1, XK_RGRAD, 9, XK_RGSEG, 8, XK_DT, 1 });
    XP(L"Double Ring", 3, XC(0xFF00E5FF), { XK_LN, 0, XK_RG, 1, XK_RGRAD, 5, XK_RGTHK, 1, XK_SH, 7, XK_SHTHK, 1 });
    XP(L"Bullseye", 3, XC(0xFFFF3B47), { XK_DTCOL, XC(0xFFFFFFFF), XK_SHCOL, XC(0xFFFFFFFF), XK_LN, 0, XK_RG, 1, XK_SH, 7, XK_SHSZ, 5, XK_SHTHK, 1, XK_DT, 1 });
    XP(L"Reticle", 3, XC(0xFFFFFFFF), { XK_LNTHK, 1, XK_LNGAP, 7, XK_RG, 1, XK_RGRAD, 12, XK_RGTHK, 1, XK_DT, 1, XK_DTSZ, 1 });
    XP(L"Holo", 3, XC(0xFFFF3B47), { XK_OT, 0, XK_LN, 0, XK_RG, 1, XK_RGRAD, 12, XK_RGTHK, 1, XK_RGSEG, 4, XK_RGGAP, 60, XK_DT, 1, XK_GLOW, 45, XK_GLOWSZ, 3 });
    // T-shape
    XP(L"T", 4, XC(0xFF3DFF5A), { XK_LNARMS, 14 });
    XP(L"T Cyan", 4, XC(0xFF00E5FF), { XK_LNARMS, 14 });
    XP(L"T Dot", 4, XC(0xFFFFFFFF), { XK_LNARMS, 14, XK_LNLEN, 5, XK_LNGAP, 4, XK_DT, 1 });
    XP(L"T Fine", 4, XC(0xFF5CFFB0), { XK_LNARMS, 14, XK_LNTHK, 1 });
    XP(L"T Long Base", 4, XC(0xFFFFF04D), { XK_LNARMS, 14, XK_LNLEN, 5, XK_LNVLEN, 5 });
    XP(L"Sides", 4, XC(0xFF00E5FF), { XK_LNARMS, 10, XK_LNLEN, 8, XK_LNGAP, 5, XK_DT, 1 });
    XP(L"Pillar", 4, XC(0xFFFFFFFF), { XK_LNARMS, 4, XK_LNLEN, 8, XK_LNGAP, 4, XK_DT, 1 });
    XP(L"Rails", 4, XC(0xFFC6FF3D), { XK_LNARMS, 5, XK_LNGAP, 5, XK_DT, 1 });
    XP(L"Upside T", 4, XC(0xFFFF4FA3), { XK_LNARMS, 11 });
    XP(L"T Stack", 4, XC(0xFFFF8A3D), { XK_LNARMS, 14, XK_LNLEN, 4, XK_OL, 1, XK_OLLEN, 3, XK_OLGAP, 10, XK_DT, 1 });
    // pro
    XP(L"Tac", 5, XC(0xFF00E5FF), { XK_OLCOL, XC(0xFFFFFFFF), XK_LNLEN, 4, XK_LNGAP, 2, XK_OL, 1, XK_OLLEN, 2, XK_OLGAP, 9 });
    XP(L"Precision", 5, XC(0xFF3DFF5A), { XK_LNLEN, 3, XK_LNTHK, 1, XK_LNGAP, 2, XK_DT, 1, XK_DTSZ, 1 });
    XP(L"Pro Small", 5, XC(0xFF00E5FF), { XK_LNLEN, 2, XK_LNGAP, 2 });
    XP(L"Pro Small Green", 5, XC(0xFF3DFF5A), { XK_LNLEN, 3, XK_LNGAP, 1 });
    XP(L"Entry", 5, XC(0xFFFFFFFF), { XK_LNLEN, 4, XK_LNGAP, 4 });
    XP(L"Duo", 5, XC(0xFFFFF04D), { XK_LNLEN, 3, XK_OL, 1, XK_OLLEN, 3, XK_OLTHK, 1, XK_OLGAP, 10 });
    XP(L"Bloom", 5, XC(0xFF5CFFB0), { XK_OLCOL, XC(0x80FFFFFF), XK_LNLEN, 3, XK_LNGAP, 5, XK_OL, 1, XK_OLLEN, 3 });
    XP(L"Minimal", 5, XC(0xFFFFFFFF), { XK_OT, 0, XK_LNLEN, 2, XK_LNTHK, 1 });
    XP(L"Sniper", 5, XC(0xFFFF3B47), { XK_LNLEN, 14, XK_LNTHK, 1, XK_LNGAP, 8, XK_DT, 1, XK_DTSZ, 1 });
    XP(L"Sharp", 5, XC(0xFFA8EEFF), { XK_OTCOL, XC(0xE0000000), XK_LNLEN, 5, XK_LNTHK, 1, XK_LNGAP, 2 });
    XP(L"Clean Dot", 5, XC(0xFFFF4FA3), { XK_DTCOL, XC(0xFFFFFFFF), XK_LNLEN, 3, XK_LNGAP, 4, XK_DT, 1 });
    XP(L"Spray", 5, XC(0xFFC6FF3D), { XK_LNLEN, 2, XK_LNGAP, 6, XK_DT, 1, XK_SPREAD, 6 });
    XP(L"Kick", 5, XC(0xFFFFFFFF), { XK_LNLEN, 4, XK_SPREAD, 8, XK_FIRE, 1, XK_FIRECOL, XC(0xFFFF3B47) });
    XP(L"Stack", 5, XC(0xFF2EF2C8), { XK_LNARMS, 14, XK_LNLEN, 3, XK_OL, 1, XK_OLLEN, 3, XK_OLGAP, 9, XK_DT, 1 });
    // shapes
    XP(L"Chevron", 6, XC(0xFF3DFF5A), { XK_LN, 0, XK_SH, 1, XK_SHSZ, 6 });
    XP(L"Chevron Dot", 6, XC(0xFF00E5FF), { XK_LN, 0, XK_SH, 1, XK_SHSZ, 7, XK_DT, 1 });
    XP(L"Chevron Fine", 6, XC(0xFFFFFFFF), { XK_LN, 0, XK_SH, 1, XK_SHSZ, 8, XK_SHTHK, 1 });
    XP(L"Triangle", 6, XC(0xFFFFF04D), { XK_LN, 0, XK_SH, 2, XK_SHSZ, 7, XK_SHTHK, 1, XK_DT, 1 });
    XP(L"Box", 6, XC(0xFFFFFFFF), { XK_LN, 0, XK_SH, 3, XK_SHSZ, 5, XK_SHTHK, 1, XK_DT, 1 });
    XP(L"Box Mint", 6, XC(0xFF5CFFB0), { XK_LN, 0, XK_SH, 3, XK_SHSZ, 4 });
    XP(L"Diamond Frame", 6, XC(0xFFFF4DF0), { XK_LN, 0, XK_SH, 4, XK_SHSZ, 7, XK_SHTHK, 1, XK_DT, 1 });
    XP(L"Brackets", 6, XC(0xFFFFFFFF), { XK_LN, 0, XK_SH, 5, XK_SHSZ, 8, XK_SHTHK, 1, XK_DT, 1 });
    XP(L"Brackets Cross", 6, XC(0xFFFF8A3D), { XK_SH, 5, XK_SHSZ, 9, XK_SHTHK, 1, XK_LNLEN, 3, XK_LNTHK, 1, XK_LNGAP, 2 });
    XP(L"Corners", 6, XC(0xFF3DFF5A), { XK_LN, 0, XK_SH, 6, XK_SHSZ, 8, XK_SHTHK, 1, XK_DT, 1 });
    XP(L"Framed Cross", 6, XC(0xFF00E5FF), { XK_SH, 6, XK_SHTHK, 1, XK_LNLEN, 4, XK_LNTHK, 1, XK_LNGAP, 2 });
    XP(L"Circle Plus", 6, XC(0xFFFF4FA3), { XK_SH, 7, XK_SHSZ, 9, XK_SHTHK, 1, XK_LNLEN, 3, XK_LNTHK, 1, XK_LNGAP, 0 });
    XP(L"Arrow", 6, XC(0xFFFF3B47), { XK_LNARMS, 4, XK_LNLEN, 7, XK_LNTHK, 1, XK_LNGAP, 1, XK_SH, 1, XK_SHSZ, 5, XK_SHTHK, 1 });
    // neon
    XP(L"Neon Cross", 7, XC(0xFFFF4FA3), { XK_OT, 0, XK_GLOW, 70, XK_GLOWSZ, 5 });
    XP(L"Neon Cyan", 7, XC(0xFF00E5FF), { XK_OT, 0, XK_GLOW, 70, XK_GLOWSZ, 5 });
    XP(L"Neon Ring", 7, XC(0xFF00E5FF), { XK_OT, 0, XK_LN, 0, XK_RG, 1, XK_RGRAD, 8, XK_DT, 1, XK_GLOW, 75 });
    XP(L"Neon T", 7, XC(0xFFC6FF3D), { XK_OT, 0, XK_LNARMS, 14, XK_DT, 1, XK_GLOW, 65, XK_GLOWSZ, 5 });
    XP(L"Laser", 7, XC(0xFFFF3B47), { XK_OT, 0, XK_LNLEN, 12, XK_LNTHK, 1, XK_LNGAP, 5, XK_DT, 1, XK_GLOW, 80, XK_GLOWSZ, 5 });
    XP(L"Plasma", 7, XC(0xFFFF4DF0), { XK_OT, 0, XK_LN, 0, XK_RG, 1, XK_RGRAD, 7, XK_DT, 1, XK_DTSZ, 3, XK_ANIM, 4, XK_GLOW, 85, XK_GLOWSZ, 7 });
    XP(L"Toxic", 7, XC(0xFFC6FF3D), { XK_OT, 0, XK_LN, 0, XK_SH, 1, XK_SHSZ, 7, XK_DT, 1, XK_GLOW, 70, XK_GLOWSZ, 5 });
    XP(L"Ice", 7, XC(0xFFA8EEFF), { XK_OT, 0, XK_LN, 0, XK_SH, 4, XK_SHSZ, 7, XK_SHTHK, 1, XK_DT, 1, XK_GLOW, 70 });
    XP(L"Ember", 7, XC(0xFFFF8A3D), { XK_OT, 0, XK_LN, 0, XK_SH, 2, XK_SHSZ, 7, XK_ANIM, 2, XK_GLOW, 70 });
    XP(L"Sunset", 7, XC(0xFFFF8A3D), { XK_OT, 0, XK_DTCOL, XC(0xFFFFF04D), XK_LNLEN, 7, XK_GRAD, 1, XK_TIPCOL, XC(0xFFFF4FA3), XK_DT, 1, XK_GLOW, 55, XK_GLOWSZ, 5 });
    XP(L"Synthwave", 7, XC(0xFFFF4DF0), { XK_OT, 0, XK_OLCOL, XC(0xFF00E5FF), XK_DTCOL, XC(0xFFFFF04D), XK_LNARMS, 14, XK_LNLEN, 5, XK_OL, 1, XK_OLLEN, 3, XK_OLGAP, 10, XK_DT, 1, XK_GLOW, 55, XK_GLOWSZ, 5 });
    XP(L"RGB Cross", 7, XC(0xFFFF3B47), { XK_OT, 0, XK_ANIM, 1, XK_GLOW, 55, XK_GLOWSZ, 5 });
    XP(L"RGB Ring", 7, XC(0xFFFF3B47), { XK_OT, 0, XK_LN, 0, XK_RG, 1, XK_RGRAD, 8, XK_RGSEG, 4, XK_RGGAP, 35, XK_DT, 1, XK_ANIM, 1, XK_GLOW, 55, XK_GLOWSZ, 5 });
    XP(L"Pulse", 7, XC(0xFFFF3B47), { XK_OT, 0, XK_LN, 0, XK_DT, 1, XK_DTSZ, 4, XK_ANIM, 2, XK_GLOW, 70, XK_GLOWSZ, 5 });
    XP(L"Spinner", 7, XC(0xFFFFFFFF), { XK_OT, 0, XK_LN, 0, XK_RG, 1, XK_RGRAD, 9, XK_RGSEG, 3, XK_RGGAP, 60, XK_DT, 1, XK_ANIM, 3, XK_GLOW, 45, XK_GLOWSZ, 5 });
    XP(L"Galaxy", 7, XC(0xFFB47CFF), { XK_OT, 0, XK_DTCOL, XC(0xFFFFFFFF), XK_LN, 0, XK_RG, 1, XK_RGRAD, 9, XK_RGSEG, 6, XK_RGGAP, 30, XK_DT, 1, XK_ANIM, 3, XK_GLOW, 65 });
    XP(L"Vortex", 7, XC(0xFF2EF2C8), { XK_OT, 0, XK_LN, 0, XK_RG, 1, XK_RGRAD, 6, XK_RGSEG, 2, XK_RGGAP, 80, XK_SH, 7, XK_SHSZ, 11, XK_SHTHK, 1, XK_ANIM, 3, XK_GLOW, 55, XK_GLOWSZ, 5 });
    XP(L"Heartbeat", 7, XC(0xFFFF3B47), { XK_OT, 0, XK_LNLEN, 5, XK_LNGAP, 4, XK_DT, 1, XK_ANIM, 4, XK_GLOW, 55, XK_GLOWSZ, 5 });
    XP(L"Aurora", 7, XC(0xFF2EF2C8), { XK_OT, 0, XK_LNLEN, 7, XK_GRAD, 1, XK_TIPCOL, XC(0xFFB47CFF), XK_ANIM, 1, XK_GLOW, 50, XK_GLOWSZ, 5 });
    if (gX.name.empty()) gX = gXPre[0];
}
// share codes: VXH-<base64 of name + every setting>
static void XPutV(std::vector<unsigned char>& b, long long v) {
    unsigned long long z = ((unsigned long long)v << 1) ^ (unsigned long long)(v >> 63);
    while (z >= 0x80) { b.push_back((unsigned char)((z & 0x7F) | 0x80)); z >>= 7; }
    b.push_back((unsigned char)z);
}
static bool XGetV(const std::vector<unsigned char>& b, size_t& i, long long& v) {
    unsigned long long z = 0; int sh = 0;
    while (i < b.size() && sh < 64) { unsigned char c = b[i++]; z |= (unsigned long long)(c & 0x7F) << sh; sh += 7; if (!(c & 0x80)) { v = (long long)(z >> 1) ^ -(long long)(z & 1); return true; } }
    return false;
}
static std::wstring XhCode(const Xh& x) {
    std::vector<unsigned char> b = { 'X', 2, (unsigned char)NXK };
    char nm[96] = {}; int n = WideCharToMultiByte(CP_UTF8, 0, x.name.c_str(), (int)std::min<size_t>(x.name.size(), 40), nm, 95, nullptr, nullptr);
    n = std::max(0, std::min(n, 95)); b.push_back((unsigned char)n); for (int i = 0; i < n; i++) b.push_back((unsigned char)nm[i]);
    for (int k = 0; k < NXK; k++) XPutV(b, XFL[k].color ? (long long)(unsigned)x.v[k] : (long long)x.v[k]);
    return L"VXH-" + B64Enc(b);
}
static bool XhDecode(const std::wstring& text, Xh& x) {
    size_t k = text.find(L"VXH-");
    if (k == std::wstring::npos) return false;
    std::vector<unsigned char> b;
    if (!B64Dec(text, k + 4, b) || b.size() < 4 || b[0] != 'X' || b[1] < 1) return false;
    int cnt = b[2]; size_t i = 3; int n = b[i++];
    if (i + n > b.size()) return false;
    x = XhDefault();
    if (n > 0) { wchar_t w[96] = {}; int m = MultiByteToWideChar(CP_UTF8, 0, (const char*)&b[i], n, w, 95); if (m > 0) x.name.assign(w, (size_t)m); }
    i += n;
    for (int f = 0; f < cnt; f++) {
        long long v = 0; if (!XGetV(b, i, v)) return f > 0;
        if (f >= NXK) continue;
        x.v[f] = XFL[f].color ? (int)(unsigned)v : std::max(XFL[f].mn, std::min(XFL[f].mx, (int)v));
    }
    if (x.name.empty()) x.name = L"Shared crosshair";
    if (b[1] == 1 && x.v[XK_ANIM] >= 1 && x.v[XK_ANIM] <= 4) x.v[XK_ANIM] = 1 << (x.v[XK_ANIM] - 1);   // codes from 1.1/1.2 had one effect
    return true;
}
static D2D1_COLOR_F XCol(int c, float a) {
    unsigned u = (unsigned)c;
    return D2D1::ColorF(((u >> 16) & 255) / 255.f, ((u >> 8) & 255) / 255.f, (u & 255) / 255.f, ((u >> 24) & 255) / 255.f * a);
}
static unsigned HsvToRgb(float h, float s, float v) {
    h = fmodf(h, 360.f); if (h < 0) h += 360.f;
    float c = v * s, x = c * (1.f - fabsf(fmodf(h / 60.f, 2.f) - 1.f)), m = v - c, r = 0, g = 0, b = 0;
    int i = (int)(h / 60.f) % 6;
    if (i == 0) { r = c; g = x; } else if (i == 1) { r = x; g = c; } else if (i == 2) { g = c; b = x; }
    else if (i == 3) { g = x; b = c; } else if (i == 4) { r = x; b = c; } else { r = c; b = x; }
    auto q = [](float f) { return (unsigned)std::max(0, std::min(255, (int)lroundf(f * 255.f))); };
    return (q(r + m) << 16) | (q(g + m) << 8) | q(b + m);
}
static void RgbToHsv(unsigned c, float& h, float& s, float& v) {
    float r = ((c >> 16) & 255) / 255.f, g = ((c >> 8) & 255) / 255.f, b = (c & 255) / 255.f;
    float mx = std::max(r, std::max(g, b)), mn = std::min(r, std::min(g, b)), d = mx - mn;
    v = mx; s = mx > 0 ? d / mx : 0.f; h = 0.f;
    if (d > 1e-5f) { if (mx == r) h = 60.f * fmodf((g - b) / d, 6.f); else if (mx == g) h = 60.f * ((b - r) / d + 2.f); else h = 60.f * ((r - g) / d + 4.f); }
    if (h < 0) h += 360.f;
}
static float XhExtent(const Xh& x) {
    const int* v = x.v; float e = 2.f;
    if (v[XK_LN]) e = std::max(e, (float)abs(v[XK_LNGAP]) + v[XK_LNLEN] + std::max(0, v[XK_LNVLEN]) + v[XK_LNTHK]);
    if (v[XK_OL]) e = std::max(e, (float)v[XK_OLGAP] + v[XK_OLLEN] + v[XK_OLTHK]);
    if (v[XK_DT]) e = std::max(e, (float)v[XK_DTSZ]);
    if (v[XK_RG]) e = std::max(e, (float)v[XK_RGRAD] + v[XK_RGTHK]);
    if (v[XK_SH]) e = std::max(e, v[XK_SHSZ] * 1.42f + v[XK_SHTHK]);
    return e + (v[XK_OT] ? v[XK_OTTHK] : 0) + 2.f;
}
static ID2D1StrokeStyle* gXSS[3] = { nullptr, nullptr, nullptr };
static ID2D1StrokeStyle* XStroke(int kind) {          // 0 flat, 1 round, 2 square caps
    if (!gXSS[kind] && gD2D) {
        D2D1_CAP_STYLE cap = kind == 1 ? D2D1_CAP_STYLE_ROUND : (kind == 2 ? D2D1_CAP_STYLE_SQUARE : D2D1_CAP_STYLE_FLAT);
        gD2D->CreateStrokeStyle(D2D1::StrokeStyleProperties(cap, cap, cap, kind == 1 ? D2D1_LINE_JOIN_ROUND : D2D1_LINE_JOIN_MITER, 10.f), nullptr, 0, &gXSS[kind]);
    }
    return gXSS[kind];
}
// Effect timing. When building a looping animated cursor, gXLoopP is the loop length and t is the phase 0..1:
// every effect is snapped to a whole number of cycles so the loop is seamless.
static float gXLoopP = 0.f;
static float XEffT(float t, float period) {
    if (gXLoopP <= 0.f) return t;
    float cyc = std::max(1.f, roundf(gXLoopP / std::max(0.01f, period)));
    return t * cyc * period;
}
// Effect colors: firing color and RGB cycle.
static int XAnimCol(const Xh& x, int key, float t, bool fire) {
    const int* v = x.v; int c = v[key];
    if (fire && v[XK_FIRE] && (key == XK_LNCOL || key == XK_OLCOL || key == XK_DTCOL || key == XK_TIPCOL || key == XK_GLOWCOL))
        c = (int)(((unsigned)v[XK_FIRECOL] & 0xFFFFFFu) | ((unsigned)c & 0xFF000000u));
    if (gAnim && (v[XK_ANIM] & 1) && key != XK_OTCOL) {
        float off = key == XK_OLCOL ? 40.f : key == XK_DTCOL ? 80.f : key == XK_RGCOL ? 120.f : key == XK_SHCOL ? 160.f : key == XK_TIPCOL ? 60.f : 0.f;
        float sp = v[XK_ASPD] / 40.f;
        unsigned u = HsvToRgb(XEffT(t, 360.f / (70.f * sp)) * 70.f * sp + off, 1.f, 1.f);
        c = (int)((u & 0xFFFFFFu) | ((unsigned)c & 0xFF000000u));
    }
    return c;
}
// Draws one pass of a crosshair centred on (cx, cy). mode 0 = outline, 1 = fill, 2 = white silhouette for the glow.
static void XhDrawParts(float cx, float cy, const Xh& x, float k, bool crisp, float t, int mode, float spread, bool fire) {
    const int* v = x.v;
    ID2D1RenderTarget* rt = C->rt;
    float spd = v[XK_ASPD] / 40.f; int anim = gAnim ? v[XK_ANIM] : 0;
    float spin = 0.f, pulse = 1.f, breath = 1.f;
    if (anim & 2) pulse = 0.55f + 0.45f * sinf(XEffT(t, 6.2832f / (4.f * spd)) * 4.f * spd);
    if (anim & 4) spin = fmodf(XEffT(t, 360.f / (90.f * spd)) * 90.f * spd, 360.f);
    if (anim & 8) breath = 1.f + 0.12f * sinf(XEffT(t, 6.2832f / (3.f * spd)) * 3.f * spd);
    k *= breath;
    float lrot = (float)v[XK_LNROT] + spin, alpha = v[XK_ALPHA] / 100.f * pulse;
    bool cr = crisp && breath == 1.f;
    auto S = [&](int val) { float f = val * k; return cr ? std::max(1.f, roundf(f)) : std::max(0.6f, f); };
    auto Ln = [&](int val) { float f = val * k; return cr ? roundf(f) : f; };
    float ot = v[XK_OT] ? S(v[XK_OTTHK]) : 0.f;
    if (mode == 0 && ot <= 0.f) return;
    float inf = mode == 1 ? 0.f : ot + (mode == 2 ? 0.5f * std::max(1.f, k) : 0.f);
    auto pc = [&](int key) -> D2D1_COLOR_F {
        if (mode == 2) return D2D1::ColorF(1.f, 1.f, 1.f, 1.f);
        if (mode == 0) return XCol(v[XK_OTCOL], alpha);
        return XCol(XAnimCol(x, key, t, fire), alpha);
    };
    auto point = [&](float a, float r) { float rad = a * 3.14159265f / 180.f; return D2D1::Point2F(cx + cosf(rad) * r, cy + sinf(rad) * r); };
    bool sharp = cr && fmodf(lrot, 90.f) == 0.f;
    rt->SetAntialiasMode(sharp ? D2D1_ANTIALIAS_MODE_ALIASED : D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    auto arms = [&](int on, int len, int thk, int gap, int ckey, int vlen) {
        if (!on) return;
        float T = S(thk), G = Ln(gap) + spread;
        float off = sharp && ((int)T % 2 == 0) ? 0.5f : 0.f;
        XF r1(D2D1::Matrix3x2F::Rotation(lrot, D2D1::Point2F(0, 0)) * D2D1::Matrix3x2F::Translation(cx + off, cy + off));
        D2D1_COLOR_F c = pc(ckey);
        bool grad = v[XK_GRAD] && ckey == XK_LNCOL && mode != 2;
        for (int a = 0; a < 4; a++) {
            if (!(v[XK_LNARMS] & (1 << a))) continue;
            float L = Ln(len + ((a == 0 || a == 2) ? vlen : 0));
            if (L <= 0.f) continue;
            D2D1_RECT_F rc = a == 0 ? D2D1::RectF(-T / 2, -(G + L), T / 2, -G) : a == 1 ? D2D1::RectF(G, -T / 2, G + L, T / 2)
                           : a == 2 ? D2D1::RectF(-T / 2, G, T / 2, G + L) : D2D1::RectF(-(G + L), -T / 2, -G, T / 2);
            rc.left -= inf; rc.top -= inf; rc.right += inf; rc.bottom += inf;
            ID2D1Brush* br = B(c); ID2D1GradientStopCollection* gs = nullptr; ID2D1LinearGradientBrush* gb = nullptr;
            if (grad) {                                              // tips fade to a second color
                D2D1_COLOR_F c1 = c;
                if (mode == 1) c1 = XCol(XAnimCol(x, XK_TIPCOL, t, fire), alpha);
                else { float la = ((unsigned)v[XK_LNCOL] >> 24) / 255.f, ta = ((unsigned)v[XK_TIPCOL] >> 24) / 255.f; c1.a = c.a * (la > 0.f ? std::min(1.f, ta / la) : 0.f); }
                D2D1_GRADIENT_STOP st[2] = { { 0.f, c }, { 1.f, c1 } };
                D2D1_POINT_2F p0 = a == 0 ? D2D1::Point2F(0, -G) : a == 1 ? D2D1::Point2F(G, 0) : a == 2 ? D2D1::Point2F(0, G) : D2D1::Point2F(-G, 0);
                D2D1_POINT_2F p1 = a == 0 ? D2D1::Point2F(0, -(G + L)) : a == 1 ? D2D1::Point2F(G + L, 0) : a == 2 ? D2D1::Point2F(0, G + L) : D2D1::Point2F(-(G + L), 0);
                if (SUCCEEDED(rt->CreateGradientStopCollection(st, 2, &gs)) && SUCCEEDED(rt->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(p0, p1), gs, &gb))) br = gb;
            }
            if (v[XK_LNCAP]) { float rr = std::min(rc.right - rc.left, rc.bottom - rc.top) / 2; rt->FillRoundedRectangle(D2D1::RoundedRect(rc, rr, rr), br); }
            else rt->FillRectangle(rc, br);
            SafeRelease(gb); SafeRelease(gs);
        }
    };
    arms(v[XK_OL], v[XK_OLLEN], v[XK_OLTHK], v[XK_OLGAP], XK_OLCOL, 0);
    arms(v[XK_LN], v[XK_LNLEN], v[XK_LNTHK], v[XK_LNGAP], XK_LNCOL, v[XK_LNVLEN]);
    rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    int capKind = v[XK_LNCAP] ? 1 : (mode == 1 ? 0 : 2);
    if (v[XK_RG]) {
        float R = Ln(v[XK_RGRAD]) + spread * 0.6f, T = S(v[XK_RGTHK]) + 2 * inf; int seg = v[XK_RGSEG];
        D2D1_COLOR_F c = pc(XK_RGCOL);
        if (seg < 2) rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), R, R), B(c), T);
        else {
            ID2D1PathGeometry* pg = nullptr; ID2D1GeometrySink* sk = nullptr;
            if (SUCCEEDED(gD2D->CreatePathGeometry(&pg)) && SUCCEEDED(pg->Open(&sk))) {
                float span = std::max(3.f, 360.f / seg - v[XK_RGGAP]);
                for (int q = 0; q < seg; q++) {
                    float a0 = spin - 90.f + q * 360.f / seg + v[XK_RGGAP] / 2.f, a1 = a0 + span;
                    sk->BeginFigure(point(a0, R), D2D1_FIGURE_BEGIN_HOLLOW);
                    sk->AddArc(D2D1::ArcSegment(point(a1, R), D2D1::SizeF(R, R), 0.f, D2D1_SWEEP_DIRECTION_CLOCKWISE, span > 180.f ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL));
                    sk->EndFigure(D2D1_FIGURE_END_OPEN);
                }
                sk->Close(); rt->DrawGeometry(pg, B(c), T, XStroke(capKind));
            }
            SafeRelease(sk); SafeRelease(pg);
        }
    }
    if (v[XK_SH]) {
        float sz = Ln(v[XK_SHSZ]) + spread * 0.6f, T = S(v[XK_SHTHK]) + 2 * inf; int type = v[XK_SH];
        D2D1_COLOR_F c = pc(XK_SHCOL);
        XF r2(D2D1::Matrix3x2F::Rotation(spin, D2D1::Point2F(cx, cy)));
        if (type == 7) rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), sz, sz), B(c), T);
        else {
            ID2D1PathGeometry* pg = nullptr; ID2D1GeometrySink* sk = nullptr;
            if (SUCCEEDED(gD2D->CreatePathGeometry(&pg)) && SUCCEEDED(pg->Open(&sk))) {
                auto fig = [&](std::initializer_list<D2D1_POINT_2F> pts, bool closed) {
                    auto it = pts.begin(); sk->BeginFigure(D2D1::Point2F(cx + it->x, cy + it->y), D2D1_FIGURE_BEGIN_HOLLOW);
                    for (++it; it != pts.end(); ++it) sk->AddLine(D2D1::Point2F(cx + it->x, cy + it->y));
                    sk->EndFigure(closed ? D2D1_FIGURE_END_CLOSED : D2D1_FIGURE_END_OPEN);
                };
                float b2 = sz * 0.45f;
                if (type == 1) fig({ { -sz, sz * 0.8f }, { 0, 0 }, { sz, sz * 0.8f } }, false);
                if (type == 2) fig({ { 0, -sz }, { sz * 0.866f, sz * 0.5f }, { -sz * 0.866f, sz * 0.5f } }, true);
                if (type == 3) fig({ { -sz, -sz }, { sz, -sz }, { sz, sz }, { -sz, sz } }, true);
                if (type == 4) fig({ { 0, -sz }, { sz, 0 }, { 0, sz }, { -sz, 0 } }, true);
                if (type == 5) { fig({ { -b2, -sz }, { -sz, -sz }, { -sz, sz }, { -b2, sz } }, false); fig({ { b2, -sz }, { sz, -sz }, { sz, sz }, { b2, sz } }, false); }
                if (type == 6) {
                    fig({ { -sz, -b2 }, { -sz, -sz }, { -b2, -sz } }, false); fig({ { b2, -sz }, { sz, -sz }, { sz, -b2 } }, false);
                    fig({ { sz, b2 }, { sz, sz }, { b2, sz } }, false); fig({ { -b2, sz }, { -sz, sz }, { -sz, b2 } }, false);
                }
                sk->Close();
                rt->DrawGeometry(pg, B(c), T, XStroke(capKind));
            }
            SafeRelease(sk); SafeRelease(pg);
        }
    }
    if (v[XK_DT]) {
        float D = S(v[XK_DTSZ]), r = D / 2 + inf; D2D1_COLOR_F c = pc(XK_DTCOL);
        int sh = v[XK_DTSH];
        if (sh == 0 && !(cr && D <= 2.f)) rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), B(c));
        else if (sh == 2) { XF r3(D2D1::Matrix3x2F::Rotation(45.f, D2D1::Point2F(cx, cy))); rt->FillRectangle(D2D1::RectF(cx - r * 0.8f, cy - r * 0.8f, cx + r * 0.8f, cy + r * 0.8f), B(c)); }
        else {
            float off = cr && ((int)D % 2 == 0) ? 0.5f : 0.f;
            if (cr) rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
            rt->FillRectangle(D2D1::RectF(cx + off - r, cy + off - r, cx + off + r, cy + off + r), B(c));
            rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        }
    }
    rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
}
// Offscreen software canvas. Everything (thumbnails, preview, the on-screen crosshair) comes from here,
// so what you see in the app is exactly what you get over the game.
struct XCanvas {
    int cap = 0; HDC mem = nullptr; HBITMAP bmp = nullptr, old = nullptr; ID2D1DCRenderTarget* rt = nullptr; Ctx ctx; UINT32* bits = nullptr;
    void Free() {
        ReleaseCtx(ctx); if (rt) gRtGen++; SafeRelease(rt);
        if (mem) { SelectObject(mem, old); if (bmp) DeleteObject(bmp); DeleteDC(mem); }
        mem = nullptr; bmp = nullptr; bits = nullptr; cap = 0;
    }
    bool Begin(int n) {
        if (!rt || n > cap) {
            Free(); cap = std::max(64, (n + 63) / 64 * 64);
            HDC sdc = GetDC(nullptr); mem = CreateCompatibleDC(sdc);
            BITMAPINFO bi; memset(&bi, 0, sizeof bi);
            bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER); bi.bmiHeader.biWidth = cap; bi.bmiHeader.biHeight = -cap;
            bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
            void* p = nullptr; bmp = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, &p, nullptr, 0); ReleaseDC(nullptr, sdc);
            if (!bmp || !mem) { Free(); return false; }
            bits = (UINT32*)p; old = (HBITMAP)SelectObject(mem, bmp);
            D2D1_RENDER_TARGET_PROPERTIES pr = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.f, 96.f);
            if (FAILED(gD2D->CreateDCRenderTarget(&pr, &rt))) { rt = nullptr; Free(); return false; }
            ctx.rt = rt; CreateCtxRes(ctx);
        }
        RECT rc = { 0, 0, n, n };
        if (FAILED(rt->BindDC(mem, &rc))) return false;
        C = &ctx; gA = 1.f;
        rt->BeginDraw(); rt->SetTransform(D2D1::Matrix3x2F::Identity()); rt->Clear(D2D1::ColorF(0, 0, 0, 0));
        return true;
    }
    bool End() { HRESULT hr = rt->EndDraw(); GdiFlush(); if (hr == D2DERR_RECREATE_TARGET) { Free(); return false; } return SUCCEEDED(hr); }
};
static XCanvas gXCv[2];
static std::vector<UINT32> gXBuf; static std::vector<float> gXF1, gXF2;
static void XBlur(std::vector<float>& a, int n, int r) {           // three box blurs ~ a gaussian
    gXF2.resize(a.size()); float w = 2.f * r + 1.f;
    for (int pass = 0; pass < 3; pass++) {
        for (int y = 0; y < n; y++) {
            const float* s0 = &a[(size_t)y * n]; float* d = &gXF2[(size_t)y * n]; float acc = 0.f;
            for (int i = 0; i <= r && i < n; i++) acc += s0[i];
            for (int x = 0; x < n; x++) { d[x] = acc / w; int ad = x + r + 1, sb = x - r; if (ad < n) acc += s0[ad]; if (sb >= 0) acc -= s0[sb]; }
        }
        for (int x = 0; x < n; x++) {
            float acc = 0.f;
            for (int i = 0; i <= r && i < n; i++) acc += gXF2[(size_t)i * n + x];
            for (int y = 0; y < n; y++) { a[(size_t)y * n + x] = acc / w; int ad = y + r + 1, sb = y - r; if (ad < n) acc += gXF2[(size_t)ad * n + x]; if (sb >= 0) acc -= gXF2[(size_t)sb * n + x]; }
        }
    }
}
// Renders a crosshair into gXBuf (premultiplied BGRA, n x n, centred). Returns n, or 0 on failure.
static int XhRender(const Xh& x, float k, bool crisp, float t, float spread, bool fire, float padSpread) {
    const int* v = x.v;
    float glowR = v[XK_GLOW] > 0 ? v[XK_GLOWSZ] * std::max(1.f, k) : 0.f;
    float br = (gAnim && (v[XK_ANIM] & 8)) ? 1.15f : 1.f;
    int half = std::min(380, (int)ceilf(XhExtent(x) * k * br + std::max(spread, padSpread) + glowR * 2.2f) + 3);
    int n = 2 * half + 1;
    Ctx* sv = C; float sA = gA;
    float c0 = half + 0.5f;
    bool ok = gXCv[0].Begin(n);
    if (ok) {
        XhDrawParts(c0, c0, x, k, crisp, t, 0, spread, fire);
        XhDrawParts(c0, c0, x, k, crisp, t, 1, spread, fire);
        ok = gXCv[0].End();
    }
    if (!ok) { C = sv; gA = sA; return 0; }
    gXBuf.resize((size_t)n * n);
    for (int y = 0; y < n; y++) memcpy(&gXBuf[(size_t)y * n], gXCv[0].bits + (size_t)y * gXCv[0].cap, (size_t)n * 4);
    if (glowR > 0.f && gXCv[1].Begin(n)) {                       // real soft glow: blurred silhouette under the crosshair
        XhDrawParts(c0, c0, x, k, false, t, 2, spread, fire);
        if (gXCv[1].End()) {
            gXF1.resize((size_t)n * n);
            for (int y = 0; y < n; y++) for (int q = 0; q < n; q++) gXF1[(size_t)y * n + q] = (gXCv[1].bits[(size_t)y * gXCv[1].cap + q] >> 24) / 255.f;
            XBlur(gXF1, n, std::max(1, (int)lroundf(glowR / 1.7f)));
            float sp = v[XK_ASPD] / 40.f;
            float pulse = (gAnim && (v[XK_ANIM] & 2)) ? 0.55f + 0.45f * sinf(XEffT(t, 6.2832f / (4.f * sp)) * 4.f * sp) : 1.f;
            unsigned gc = (unsigned)XAnimCol(x, XK_GLOWCOL, t, fire);
            float st = v[XK_GLOW] / 100.f * 1.6f, ga = ((gc >> 24) & 255) / 255.f * v[XK_ALPHA] / 100.f * pulse;
            float gr = (float)((gc >> 16) & 255), gg = (float)((gc >> 8) & 255), gb = (float)(gc & 255);
            auto q8 = [](float f) { return (UINT32)std::max(0, std::min(255, (int)lroundf(f))); };
            for (size_t i = 0; i < gXBuf.size(); i++) {
                float a = std::min(1.f, gXF1[i] * st) * ga;
                if (a <= 0.002f) continue;
                UINT32 m = gXBuf[i]; float inv = 1.f - (m >> 24) / 255.f, w = a * inv;
                gXBuf[i] = (q8((m >> 24) + 255.f * w) << 24) | (q8(((m >> 16) & 255) + gr * w) << 16) | (q8(((m >> 8) & 255) + gg * w) << 8) | q8((m & 255) + gb * w);
            }
        }
    }
    C = sv; gA = sA;
    return n;
}
// Cached GPU bitmaps of rendered crosshairs for the interface.
struct XBm { ID2D1Bitmap* bmp = nullptr; void* rt = nullptr; unsigned long long hash = 0; int n = 0; };
static std::map<int, XBm> gXBm;
static unsigned long long XHash(const Xh& x, float k, bool crisp, float spread, bool fire) {
    unsigned long long h = 1469598103934665603ull;
    auto mix = [&](unsigned long long q) { h ^= q; h *= 1099511628211ull; };
    for (int i = 0; i < NXK; i++) mix((unsigned)x.v[i]);
    mix((unsigned long long)lroundf(k * 1000.f)); mix(crisp); mix((unsigned long long)lroundf(spread * 100.f)); mix(fire); mix(gAnim);
    if (gAnim && x.v[XK_ANIM]) mix((unsigned long long)(gTime * 120.f));
    return h;
}
static void XBmTrim() { if (gXBm.size() > 400) { for (auto& e : gXBm) SafeRelease(e.second.bmp); gXBm.clear(); } }
static void XBlit(int key, const Xh& x, float k, bool crisp, float spread, bool fire, float cx, float cy, float zoom, bool nearest) {
    ID2D1RenderTarget* rt = C->rt;
    XBm& b = gXBm[key];                                                // (a full cache is emptied between frames: XBmTrim)
    if (b.rt != RtTok(rt)) { SafeRelease(b.bmp); b.rt = RtTok(rt); b.hash = 0; }
    unsigned long long h = XHash(x, k, crisp, spread, fire);
    if (!b.bmp || b.hash != h) {
        int n = XhRender(x, k, crisp, gTime, spread, fire, (float)x.v[XK_SPREAD] * k);
        if (!n) return;
        if (!b.bmp || b.n != n) {
            SafeRelease(b.bmp);
            rt->CreateBitmap(D2D1::SizeU(n, n), gXBuf.data(), (UINT32)n * 4,
                D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.f, 96.f), &b.bmp);
        } else b.bmp->CopyFromMemory(nullptr, gXBuf.data(), (UINT32)n * 4);
        b.n = n; b.hash = h;
    }
    if (!b.bmp) return;
    float sz = b.n * zoom / gS;
    rt->DrawBitmap(b.bmp, D2D1::RectF(cx - sz / 2, cy - sz / 2, cx + sz / 2, cy + sz / 2), gA,
                   nearest ? D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR : D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
}
// The live crosshair preview box (used by the page, compact mode and the floating editor spotlight).
static void DrawXPreview(float bx, float by, float bw, float bh) {
    C->rt->PushAxisAlignedClip(Rc(bx, by, bw, bh), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    auto bands = [&](std::initializer_list<int> rgb) {
        int n = (int)rgb.size() / 3; auto it2 = rgb.begin();
        for (int i = 0; i < n; i++) { int r0 = *it2++, g0 = *it2++, b0 = *it2++; FillRR(bx, by + bh * i / n, bw, bh / n + 1, 0, Cc(r0, g0, b0)); }
    };
    switch (gXBg % 6) {
    case 0: bands({ 14, 14, 16, 18, 18, 20, 22, 22, 24, 16, 16, 18 }); break;
    case 1: bands({ 232, 232, 232, 214, 214, 214, 198, 198, 198, 222, 222, 222 }); break;
    case 2: bands({ 96, 150, 220, 128, 176, 232, 170, 205, 240, 70, 90, 70 }); break;
    case 3: bands({ 40, 70, 40, 34, 90, 46, 52, 110, 52, 30, 60, 30 }); break;
    case 4: bands({ 236, 196, 140, 218, 172, 118, 196, 150, 98, 170, 126, 84 }); break;
    default:
        FillRR(bx, by, bw, bh, 0, Cc(10, 10, 12));
        for (float gx = bx; gx < bx + bw; gx += 16) Line(gx, by, gx, by + bh, Cc(255, 255, 255, 0.06f), 1.f);
        for (float gy = by; gy < by + bh; gy += 16) Line(bx, gy, bx + bw, gy, Cc(255, 255, 255, 0.06f), 1.f);
    }
    bool light = gXBg == 1 || gXBg == 4;
    { XF pp(D2D1::Matrix3x2F::Scale(D2D1::SizeF(1.f + 0.06f * gXPop, 1.f + 0.06f * gXPop), D2D1::Point2F(bx + bw / 2, by + bh / 2)));
      XBlit(-1, gX, gX.v[XK_SCALE] / 100.f * gS, gXCrisp, gX.v[XK_SPREAD] * gXTestT * gX.v[XK_SCALE] / 100.f * gS, gXTestT > 0.35f, bx + bw / 2, by + bh / 2, (float)gXZoom, true); }
    if (gX.v[XK_SPREAD] > 0 || gX.v[XK_FIRE]) Txt(L"HOLD TO TEST FIRING", bx + 12, by + 10, 160, 14, 8.5f, 1, light ? Cc(60, 60, 60) : Cc(150, 150, 150));
    C->rt->PopAxisAlignedClip();
    StrokeRR(bx, by, bw, bh, 10, Cc(70, 70, 70));
    if (gXOn) {
        float pulse = gAnim ? 0.5f + 0.5f * sinf(gTime * 3.f) : 1.f;
        FillRR(bx + bw - 96, by + 10, 86, 20, 10, Cc(0, 0, 0, 0.6f));
        GlowCircle(bx + bw - 83, by + 20, 3.f, 0.5f + 0.5f * pulse); Circle(bx + bw - 83, by + 20, 3.f, Cc(255, 255, 255));
        Txt(L"ON SCREEN", bx + bw - 75, by + 10, 66, 20, 9, 1, Cc(255, 255, 255));
    }
    Txt(gX.name, bx + 12, by + bh - 26, bw - 24, 18, 11, 1, light ? Cc(30, 30, 30) : Cc(225, 225, 225));
    Txt(std::to_wstring(gXZoom) + L"x", bx + bw - 40, by + bh - 26, 28, 18, 10, 1, light ? Cc(60, 60, 60) : Cc(140, 140, 140), 2);
}
static int& CPRef(int key) { return key == 1000 ? gGlassTint : gX.v[key]; }
static RF PartPopRect() { return gPopR[gCompact ? 1 : 0][std::max(0, std::min(10, gXPopPart))]; }
static RF ColPopRect() { return gCompact ? RF{ 40, 176, 300, 372 } : RF{ 690, 316, 300, 372 }; }
static void CPOpen(int key) {
    gCPKey = key; unsigned c = (unsigned)CPRef(key);
    float h, s2, v2; RgbToHsv(c, h, s2, v2);
    if (s2 > 0.01f && v2 > 0.01f) gCP_h = h;
    gCP_s = s2; gCP_v = v2; gCP_a = ((c >> 24) & 255) / 255.f; gCPStart = c;
    gColPop = true; Kick();
}
static void CPWrite() {
    unsigned a = (unsigned)lroundf(std::max(0.f, std::min(1.f, gCP_a)) * 255.f);
    CPRef(gCPKey) = (int)((a << 24) | (HsvToRgb(gCP_h, gCP_s, gCP_v) & 0xFFFFFFu));
    if (gCPKey != 1000) gXDirty = true;
    SaveIni(); Kick();
}
static void CPSet(unsigned c, bool keepAlpha) {
    float h, s2, v2; RgbToHsv(c, h, s2, v2);
    if (s2 > 0.01f && v2 > 0.01f) gCP_h = h;
    gCP_s = s2; gCP_v = v2;
    if (!keepAlpha) gCP_a = ((c >> 24) & 255) / 255.f;
    CPWrite();
}
static void CPClose() {
    unsigned c = (unsigned)CPRef(gCPKey);
    if (c != gCPStart) {
        gCPRecent.erase(std::remove(gCPRecent.begin(), gCPRecent.end(), c), gCPRecent.end());
        gCPRecent.insert(gCPRecent.begin(), c);
        if (gCPRecent.size() > 12) gCPRecent.resize(12);
        SaveIni();
    }
    gColPop = false; gCPDrag = false; Kick();
}
// The picker: saturation/brightness square, hue bar, opacity bar, palette, recent colors.
static void CPPick(const Item& it, float x, float y, bool start) {
    float lx = x - it.r.x, ly = y - it.r.y;
    if (start) {
        gCPZone = 0;
        if (ly >= 0 && ly <= 150) gCPZone = lx < 226 ? 1 : (lx >= 232 ? 2 : 0);
        else if (ly >= 156 && ly <= 182) gCPZone = 3;
        else if (ly > 182 && ly <= 206) gCPZone = 4;
        else if (ly >= 226 && ly <= 252) gCPZone = 5;
    }
    auto cl = [](float f) { return std::max(0.f, std::min(1.f, f)); };
    switch (gCPZone) {
    case 1: gCP_s = cl(lx / 222.f); gCP_v = 1.f - cl(ly / 150.f); CPWrite(); break;
    case 2: gCP_h = cl(ly / 150.f) * 359.f; if (gCP_s < 0.05f) gCP_s = 1.f; if (gCP_v < 0.05f) gCP_v = 1.f; CPWrite(); break;
    case 3: gCP_a = cl(lx / 260.f); CPWrite(); break;
    case 4: if (start) { int k = (int)(lx / (260.f / 12.f)); if (k >= 0 && k < 12) CPSet((unsigned)XPAL[k], true); } break;
    case 5: if (start) { int k = (int)(lx / (260.f / 12.f)); if (k >= 0 && k < (int)gCPRecent.size()) CPSet(gCPRecent[k], false); } break;
    }
}
static const wchar_t* XPARTS[12] = { L"Lines", L"Outer", L"Dot", L"Ring", L"Shape", L"Outline", L"Glow", L"Effects", L"Firing", L"Position", L"Options", L"Surprise" };
static const int XPARTIC[12] = { IC_LINES, IC_OUTER, IC_DOT, IC_RING, IC_SHAPE, IC_OUTLINE, IC_GLOW, IC_FX, IC_FIRE, IC_MOVE, IC_GEAR, IC_DICE };
// Thumbnail scale: whole pixels when possible so small crosshairs stay razor sharp.
static float XThumbK(const Xh& x, float box, bool& crisp) {
    float kp = std::min(3.f, box / std::max(4.f, XhExtent(x))) * gS;
    if (kp >= 1.f) { crisp = true; return floorf(kp); }
    crisp = false; return kp;
}
static void XList(std::vector<std::pair<bool, int>>& out) {
    out.clear();
    if (gXCat == 8) { for (int i = 0; i < (int)gXMine.size(); i++) out.push_back({ true, i }); return; }
    for (int i = 0; i < (int)gXPre.size(); i++) if (gXCat == 0 || gXPre[i].cat == gXCat) out.push_back({ false, i });
}
static const float XGW = 392.f, XGH = 316.f, XCELL = 104.f;
static float XGalMax() {
    std::vector<std::pair<bool, int>> l; XList(l);
    int rows = ((int)l.size() + 3) / 4;
    return std::max(0.f, rows * XCELL - XGH + 8.f);
}
static void XLoad(bool mine, int idx) {
    if (mine) { if (idx < 0 || idx >= (int)gXMine.size()) return; gX = gXMine[idx]; gXSelMine = idx; gXSelPre = -1; }
    else { if (idx < 0 || idx >= (int)gXPre.size()) return; gX = gXPre[idx]; gXSelPre = idx; gXSelMine = -1; }
    gXDirty = true; gXPop = 1.f; SaveIni(); Kick();
}
static void XSaveMine() {
    Xh x = gX; x.cat = 8;
    if (x.name.empty()) x.name = L"My crosshair " + std::to_wstring(gXMine.size() + 1);
    int at = -1;
    for (int i = 0; i < (int)gXMine.size(); i++) if (gXMine[i].name == x.name) at = i;
    if (at >= 0) gXMine[at] = x;
    else { if (gXMine.size() >= 60) { ShowToast(L"CROSSHAIR", L"Library full (60)", -1.f); return; } gXMine.push_back(x); at = (int)gXMine.size() - 1; }
    gX.name = x.name; gXSelMine = at; gXSelPre = -1; gXCat = 8;
    gXGTgt = std::min(XGalMax(), std::max(0.f, (at / 4) * XCELL - XGH / 2 + XCELL / 2));
    SaveIni(); ShowToast(L"SAVED", x.name, -1.f); Kick();
}
static void XDelMine() {
    if (gXSelMine < 0 || gXSelMine >= (int)gXMine.size()) { ShowToast(L"CROSSHAIR", L"Pick one of yours", -1.f); return; }
    std::wstring n = gXMine[gXSelMine].name;
    gXMine.erase(gXMine.begin() + gXSelMine); gXSelMine = -1;
    SaveIni(); ShowToast(L"DELETED", n, -1.f); Kick();
}
static bool XImportText(const std::wstring& t) {
    Xh x;
    if (!XhDecode(t, x)) return false;
    gX = x; gXDirty = true; gXPop = 1.f;
    XSaveMine();
    ShowToast(L"IMPORTED", x.name, -1.f);
    return true;
}
static void XStep(int dir) {                                     // previous / next crosshair in the library
    std::vector<std::pair<bool, int>> L; XList(L);
    if (L.empty()) return;
    int at = -1;
    for (int i = 0; i < (int)L.size(); i++) if ((L[i].first && gXSelMine == L[i].second) || (!L[i].first && gXSelMine < 0 && gXSelPre == L[i].second)) at = i;
    int n = (int)L.size(), nx = at < 0 ? 0 : ((at + dir) % n + n) % n;
    XLoad(L[nx].first, L[nx].second);
}
static void XCopyCode() { SetClip(XhCode(gX)); ShowToast(L"CROSSHAIR", L"Code copied", -1.f); }
static void XPasteCode() { if (!XImportText(GetClip())) ShowToast(L"NO CODE", L"Copy a VXH- code first", -1.f); }
static unsigned XElCol() { return (unsigned)gX.v[XCE[std::max(0, std::min(6, gXColEl))]]; }
static const wchar_t* XPARTN[11] = { L"Lines", L"Outer lines", L"Dot", L"Ring", L"Shape", L"Outline", L"Glow", L"Effects", L"Firing", L"Position", L"Options" };
static int XPartColKey(int p) { static const int k[11] = { XK_LNCOL, XK_OLCOL, XK_DTCOL, XK_RGCOL, XK_SHCOL, XK_OTCOL, XK_GLOWCOL, -1, XK_FIRECOL, -1, -1 }; return p >= 0 && p < 11 ? k[p] : -1; }
static int XPartOn(int p) {                       // -1 = no switch
    const int* v = gX.v;
    switch (p) {
    case 0: return v[XK_LN]; case 1: return v[XK_OL]; case 2: return v[XK_DT]; case 3: return v[XK_RG];
    case 4: return v[XK_SH] ? 1 : 0; case 5: return v[XK_OT]; case 6: return v[XK_GLOW] > 0 ? 1 : 0;
    case 7: return v[XK_ANIM] ? 1 : 0; case 8: return (v[XK_SPREAD] > 0 || v[XK_FIRE]) ? 1 : 0;
    }
    return -1;
}
static void XPartToggle(int p) {
    static int memSh = 1, memGlow = 60, memAnim = 1, memSpread = 6;
    int* v = gX.v;
    switch (p) {
    case 0: v[XK_LN] ^= 1; break; case 1: v[XK_OL] ^= 1; break; case 2: v[XK_DT] ^= 1; break; case 3: v[XK_RG] ^= 1; break;
    case 4: if (v[XK_SH]) { memSh = v[XK_SH]; v[XK_SH] = 0; } else v[XK_SH] = memSh; break;
    case 5: v[XK_OT] ^= 1; break;
    case 6: if (v[XK_GLOW]) { memGlow = v[XK_GLOW]; v[XK_GLOW] = 0; } else v[XK_GLOW] = memGlow; break;
    case 7: if (v[XK_ANIM]) { memAnim = v[XK_ANIM]; v[XK_ANIM] = 0; } else v[XK_ANIM] = memAnim ? memAnim : 1; break;
    case 8: if (v[XK_SPREAD] > 0 || v[XK_FIRE]) { if (v[XK_SPREAD] > 0) memSpread = v[XK_SPREAD]; v[XK_SPREAD] = 0; v[XK_FIRE] = 0; } else v[XK_SPREAD] = memSpread; break;
    default: return;
    }
    gXTab = p; gXDirty = true; SetTimerZoom(); SaveIni(); Kick();
}
static void XSurprise() {                         // a random crosshair that still looks good
    static unsigned seed = GetTickCount() | 1u;
    auto rnd = [&](int a, int b) { seed = seed * 1664525u + 1013904223u; return a + (int)((seed >> 8) % (unsigned)(b - a + 1)); };
    static const unsigned pal[13] = { 0xFF3DFF5A, 0xFF00E5FF, 0xFFFFFFFF, 0xFFFF4FA3, 0xFFFF3B47, 0xFFFF8A3D, 0xFFFFC83D, 0xFFFFF04D,
                                      0xFFC6FF3D, 0xFFB47CFF, 0xFF2EF2C8, 0xFFA8EEFF, 0xFF5CFFB0 };
    Xh x = XhDefault(); x.name = L"Surprise"; int* v = x.v;
    int c = (int)pal[rnd(0, 12)], c2 = (int)pal[rnd(0, 12)];
    for (int key : { XK_LNCOL, XK_OLCOL, XK_DTCOL, XK_RGCOL, XK_SHCOL, XK_GLOWCOL }) v[key] = c;
    v[XK_LNLEN] = rnd(3, 8); v[XK_LNTHK] = rnd(1, 2) + (rnd(0, 4) == 0); v[XK_LNGAP] = rnd(1, 5);
    switch (rnd(0, 6)) {
    case 1: v[XK_LNARMS] = 14; break;
    case 2: v[XK_LN] = 0; v[XK_DT] = 1; v[XK_RG] = 1; v[XK_RGRAD] = rnd(6, 11); v[XK_RGTHK] = rnd(1, 2); if (rnd(0, 1)) { v[XK_RGSEG] = rnd(2, 6); v[XK_RGGAP] = rnd(25, 60); } break;
    case 3: v[XK_LN] = rnd(0, 1); v[XK_LNLEN] = rnd(2, 4); v[XK_LNTHK] = 1; v[XK_SH] = rnd(1, 7); v[XK_SHSZ] = rnd(5, 9); v[XK_SHTHK] = rnd(1, 2); break;
    case 4: v[XK_OL] = 1; v[XK_OLLEN] = rnd(2, 4); v[XK_OLTHK] = v[XK_LNTHK]; v[XK_OLGAP] = v[XK_LNGAP] + v[XK_LNLEN] + rnd(2, 5); if (rnd(0, 1)) v[XK_OLCOL] = c2; break;
    case 5: v[XK_RG] = 1; v[XK_RGTHK] = 1; v[XK_RGRAD] = v[XK_LNGAP] + v[XK_LNLEN] + rnd(2, 4); v[XK_LNTHK] = 1; break;
    case 6: v[XK_LN] = 0; v[XK_DT] = 1; v[XK_DTSZ] = rnd(2, 5); v[XK_DTSH] = rnd(0, 2); break;
    }
    if (!v[XK_DT] && rnd(0, 2) == 0) { v[XK_DT] = 1; v[XK_DTSZ] = rnd(1, 2); if (rnd(0, 2) == 0) v[XK_DTCOL] = c2; }
    if (rnd(0, 3) == 0) { v[XK_OT] = 0; v[XK_GLOW] = rnd(45, 80); v[XK_GLOWSZ] = rnd(3, 7); }
    if (v[XK_LN] && rnd(0, 7) == 0) v[XK_LNROT] = 45;
    if (v[XK_LN] && rnd(0, 6) == 0) { v[XK_GRAD] = 1; v[XK_TIPCOL] = rnd(0, 1) ? (int)((unsigned)c & 0xFFFFFFu) : c2; }
    if (rnd(0, 7) == 0) { v[XK_ANIM] = 1 << rnd(0, 3); if (rnd(0, 2) == 0) v[XK_ANIM] |= 1 << rnd(0, 3); }
    gX = x; gXSelMine = -1; gXSelPre = -1; gXDirty = true; gXPop = 1.f; SetTimerZoom(); SaveIni(); Kick();
}
static void XReset() {
    if (gXSelMine >= 0) XLoad(true, gXSelMine);
    else if (gXSelPre >= 0) XLoad(false, gXSelPre);
    else { gX = gXPre.empty() ? XhDefault() : gXPre[0]; gXSelPre = 0; gXDirty = true; SaveIni(); Kick(); }
    ShowToast(L"CROSSHAIR", L"Reset", -1.f);
}
static void XColorPick(const Item& it, float x, float y, bool start) {     // the color row: hue/saturation pad, swatches, opacity
    float lx = x - gParOX - it.r.x, ly = y - gParOY - it.r.y;
    float hx = 36, hw = 104, sx = hx + hw + 6, ax = sx + 44, aw = 50;
    int key = it.arg; unsigned c = (unsigned)gX.v[key];
    if (start) gXCZone = lx >= hx && lx < hx + hw ? 1 : (lx >= ax && lx < ax + aw ? 2 : (lx >= sx && lx < sx + 40 ? 3 : 0));
    if (gXCZone == 1) {
        float h = std::max(0.f, std::min(359.f, (lx - hx) / hw * 360.f)), sat = 1.f - std::max(0.f, std::min(1.f, (ly - 2) / (it.r.h - 4))) * 0.8f;
        c = (HsvToRgb(h, sat, 1.f) & 0xFFFFFFu) | (c & 0xFF000000u);
        if ((c >> 24) == 0) c |= 0xFF000000u;
    } else if (gXCZone == 2) {
        unsigned a = (unsigned)lroundf(std::max(0.f, std::min(1.f, (lx - ax) / aw)) * 255.f);
        c = (c & 0xFFFFFFu) | (a << 24);
    } else if (gXCZone == 3 && start) {
        c = (lx < sx + 20 ? 0xFFFFFFu : 0x000000u) | (c & 0xFF000000u);
        if ((c >> 24) == 0) c |= 0xFF000000u;
    } else return;
    gX.v[key] = (int)c; gXDirty = true; SaveIni(); Kick();
}

// ---- update checker (asks GitHub for the latest release tag only)
struct UpdRes { int state; bool manual; std::wstring tag, url; };
static int VerCmp(const std::wstring& a, const std::wstring& b) {
    int va[3] = { 0, 0, 0 }, vb[3] = { 0, 0, 0 };
    auto parse = [](const std::wstring& t, int* v) {
        size_t i = 0; int k = 0;
        while (i < t.size() && !iswdigit(t[i])) i++;
        for (; i < t.size() && k < 3; i++) {
            if (iswdigit(t[i])) { if (v[k] < 100000) v[k] = v[k] * 10 + (t[i] - L'0'); }
            else if (t[i] == L'.') k++;
            else break;
        }
    };
    parse(a, va); parse(b, vb);
    for (int k = 0; k < 3; k++) if (va[k] != vb[k]) return va[k] < vb[k] ? -1 : 1;
    return 0;
}
static DWORD WINAPI UpdThread(LPVOID p) {
    CrashThreadInit();
    UpdRes* r = new UpdRes(); r->manual = p != nullptr; r->state = 3;
    HINTERNET ses = WinHttpOpen(L"Vitality-UpdateCheck", 4 /* automatic proxy */, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) ses = WinHttpOpen(L"Vitality-UpdateCheck", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (ses) {
        WinHttpSetTimeouts(ses, 6000, 6000, 6000, 8000);
        HINTERNET con = WinHttpConnect(ses, L"api.github.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
        HINTERNET req = con ? WinHttpOpenRequest(con, L"GET", L"/repos/codingisfun22/Vitality/releases/latest", nullptr, WINHTTP_NO_REFERER,
                                                 WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE) : nullptr;
        if (req && WinHttpSendRequest(req, L"Accept: application/vnd.github+json\r\n", (DWORD)-1L, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
            WinHttpReceiveResponse(req, nullptr)) {
            DWORD code = 0, len = sizeof code;
            WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &code, &len, WINHTTP_NO_HEADER_INDEX);
            if (code == 404) r->state = 1;                       // no release published yet
            else if (code == 200) {
                std::string body; DWORD avail = 0;
                while (body.size() < (1u << 20) && WinHttpQueryDataAvailable(req, &avail) && avail) {
                    std::string chunk(avail, '\0'); DWORD got = 0;
                    if (!WinHttpReadData(req, &chunk[0], avail, &got) || !got) break;
                    body.append(chunk.data(), got);
                }
                size_t k = body.find("\"tag_name\"");
                size_t col = k == std::string::npos ? k : body.find(':', k);
                size_t a = col == std::string::npos ? col : body.find('"', col + 1);
                size_t b = a == std::string::npos ? a : body.find('"', a + 1);
                if (b != std::string::npos && b - a > 1 && b - a < 40) {
                    for (size_t i = a + 1; i < b; i++) if (body[i] > 32 && body[i] < 127) r->tag += (wchar_t)body[i];
                    r->state = VerCmp(APP_VER, r->tag) < 0 ? 2 : 1;
                }
                // the release's .exe download (a file named like Vitality*.exe is preferred), for the one-click updater
                std::string best;
                for (size_t q = body.find("\"browser_download_url\""); q != std::string::npos; q = body.find("\"browser_download_url\"", q + 1)) {
                    size_t c2 = body.find(':', q), u0 = c2 == std::string::npos ? c2 : body.find('"', c2 + 1), u1 = u0 == std::string::npos ? u0 : body.find('"', u0 + 1);
                    if (u1 == std::string::npos || u1 - u0 < 10 || u1 - u0 > 600) continue;
                    std::string u = body.substr(u0 + 1, u1 - u0 - 1), lo = u;
                    for (auto& ch : lo) ch = (char)tolower((unsigned char)ch);
                    if (lo.compare(0, 19, "https://github.com/") != 0 || lo.size() < 5 || lo.compare(lo.size() - 4, 4, ".exe") != 0) continue;
                    if (best.empty() || lo.find("vitality") != std::string::npos) best = u;
                }
                for (char ch : best) if (ch > 32 && ch < 127) r->url += (wchar_t)ch;
            }
        }
        if (req) WinHttpCloseHandle(req);
        if (con) WinHttpCloseHandle(con);
        WinHttpCloseHandle(ses);
    }
    if (!hWnd || !PostMessageW(hWnd, WM_APP + 5, 0, (LPARAM)r)) delete r;
    return 0;
}
static void StartUpdateCheck(bool manual) {
    if (gUpdThread) {
        if (WaitForSingleObject(gUpdThread, 0) == WAIT_TIMEOUT) return;
        CloseHandle(gUpdThread); gUpdThread = nullptr;
    }
    if (manual) ShowToast(L"UPDATES", L"Checking...", -1.f);
    int prev = gUpdState; gUpdState = 4;
    gUpdThread = CreateThread(nullptr, 0, UpdThread, manual ? (LPVOID)1 : nullptr, 0, nullptr);
    if (!gUpdThread) gUpdState = prev == 4 ? 3 : prev;
    Kick();
}
// ---- one-click updater: download the new exe next to this one, swap them, restart
static DWORD WINAPI UpdDownThread(LPVOID) {
    CrashThreadInit();
    wchar_t exe[MAX_PATH] = {}; GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring cur = exe, tmp = cur + L".new", url = gUpdUrl;
    bool ok = false; std::wstring err = L"Couldn't download the update.";
    URL_COMPONENTS uc; memset(&uc, 0, sizeof uc); uc.dwStructSize = sizeof uc;
    wchar_t host[256] = {}, path[2048] = {}; uc.lpszHostName = host; uc.dwHostNameLength = 255; uc.lpszUrlPath = path; uc.dwUrlPathLength = 2047;
    HINTERNET ses = nullptr, con = nullptr, req = nullptr;
    if (WinHttpCrackUrl(url.c_str(), 0, 0, &uc) && uc.nScheme == INTERNET_SCHEME_HTTPS) {
        ses = WinHttpOpen(L"Vitality-Updater", 4, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!ses) ses = WinHttpOpen(L"Vitality-Updater", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (ses) { WinHttpSetTimeouts(ses, 10000, 10000, 15000, 30000); con = WinHttpConnect(ses, host, uc.nPort, 0); }
        if (con) req = WinHttpOpenRequest(con, L"GET", path, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    }
    if (req && WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) && WinHttpReceiveResponse(req, nullptr)) {   // follows GitHub's redirect
        DWORD code = 0, len = sizeof code; WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &code, &len, WINHTTP_NO_HEADER_INDEX);
        DWORD total = 0; len = sizeof total; WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &total, &len, WINHTTP_NO_HEADER_INDEX);
        HANDLE f = code == 200 ? CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr) : INVALID_HANDLE_VALUE;
        if (code == 200 && f == INVALID_HANDLE_VALUE) err = L"Can't write next to Vitality.exe here. Download it from the releases page.";
        if (f != INVALID_HANDLE_VALUE) {
            std::vector<char> buf(1 << 16); DWORD got = 0, sum = 0; bool wr = true;
            while (wr && WinHttpReadData(req, buf.data(), (DWORD)buf.size(), &got) && got) {
                DWORD w2 = 0; wr = WriteFile(f, buf.data(), got, &w2, nullptr) && w2 == got; sum += got;
                if (total) gUpdProg = std::min(1.f, sum / (float)total);
                if (sum > 200u * 1024u * 1024u) wr = false;
            }
            CloseHandle(f);
            ok = wr && sum > 100 * 1024 && (!total || sum == total);
        }
    }
    if (req) WinHttpCloseHandle(req); if (con) WinHttpCloseHandle(con); if (ses) WinHttpCloseHandle(ses);
    if (ok) {                                                           // it must be a real 64-bit Windows program
        HANDLE f = CreateFileW(tmp.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        unsigned char hd[1024] = {}; DWORD rd = 0;
        if (f != INVALID_HANDLE_VALUE) { ReadFile(f, hd, sizeof hd, &rd, nullptr); CloseHandle(f); }
        DWORD pe = rd >= 64 ? *(DWORD*)(hd + 60) : 0;
        ok = rd >= 512 && hd[0] == 'M' && hd[1] == 'Z' && pe + 6 < rd && memcmp(hd + pe, "PE\0\0", 4) == 0 && *(WORD*)(hd + pe + 4) == 0x8664;
        if (!ok) err = L"The download wasn't a valid Vitality program.";
    }
    if (ok) {                                                           // swap: a running exe can be renamed, not overwritten
        std::wstring old = cur + L".old";
        DeleteFileW(old.c_str());
        if (MoveFileExW(cur.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            if (!MoveFileExW(tmp.c_str(), cur.c_str(), MOVEFILE_REPLACE_EXISTING)) { MoveFileExW(old.c_str(), cur.c_str(), MOVEFILE_REPLACE_EXISTING); ok = false; err = L"Couldn't put the new version in place."; }
        } else { ok = false; err = L"Can't replace Vitality.exe here (it may need admin rights). Download it from the releases page."; }
    }
    if (!ok) DeleteFileW(tmp.c_str());
    gUpdErr = ok ? std::wstring() : err;
    InterlockedExchange(&gUpdDl, ok ? 2 : 3);
    if (hWnd) PostMessageW(hWnd, WM_APP + 9, ok ? 1 : 0, 0);
    return 0;
}
static void UpdStart() {
    if (gUpdDl == 1 || gUpdUrl.empty()) return;
    gUpdProg = 0.f; gUpdErr.clear(); InterlockedExchange(&gUpdDl, 1);
    HANDLE t = CreateThread(nullptr, 0, UpdDownThread, nullptr, 0, nullptr);
    if (t) CloseHandle(t); else { InterlockedExchange(&gUpdDl, 3); gUpdErr = L"Couldn't start the download."; }
    Kick();
}
static void UpdRestart() {                                              // start the new exe; it waits for this one to close
    wchar_t exe[MAX_PATH] = {}; GetModuleFileNameW(nullptr, exe, MAX_PATH);
    ShellExecuteW(nullptr, L"open", exe, L"--updated", nullptr, SW_SHOWNORMAL);
    Quit();
}
// Opens a new GitHub issue with the version and Windows build already filled in.
static void OpenBugReport() {
    std::wstring body = L"**What happened?**\n\n\n**What were you doing when it happened?**\n\n\n"
                        L"**If Vitality closed by itself:** attach the newest .txt from Settings > General > CRASH REPORTS.\n\n---\n";
    body += std::wstring(L"Vitality ") + APP_VER + (gChannel == CH_STEAM ? L" (Steam)" : gChannel == CH_STORE ? L" (Microsoft Store)" : L"") + L"  |  ";
    for (const char* c = gCrashOs; *c; c++) body += (wchar_t)*c;
    auto enc = [](const std::wstring& t) {                              // URL-encode (the text is plain ASCII)
        std::wstring o; wchar_t h[8];
        for (wchar_t ch : t) {
            if ((ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z') || (ch >= L'0' && ch <= L'9') || ch == L'-' || ch == L'_' || ch == L'.' || ch == L'~') o += ch;
            else { swprintf(h, 8, L"%%%02X", (unsigned)(ch & 0xFF)); o += h; }
        }
        return o;
    };
    std::wstring url = L"https://github.com/codingisfun22/Vitality/issues/new?labels=bug&body=" + enc(body);
    ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}
static void OpenUpdatePage() { ShellExecuteW(nullptr, L"open", L"https://github.com/codingisfun22/Vitality/releases/latest", nullptr, nullptr, SW_SHOWNORMAL); }
static void TrayBalloon(const std::wstring& title, const std::wstring& text) {
    NOTIFYICONDATAW n = nid; n.uFlags = NIF_INFO; n.dwInfoFlags = NIIF_INFO;
    CopyW(n.szInfoTitle, 64, title); CopyW(n.szInfo, 256, text);
    Shell_NotifyIconW(NIM_MODIFY, &n);
}
static std::wstring UpdText() {
    if (gUpdState == 1) return L"You're up to date";
    if (gUpdState == 2) return L"Update available: " + gUpdTag;
    if (gUpdState == 3) return L"Couldn't reach GitHub";
    if (gUpdState == 4) return L"Checking for updates...";
    return L"Not checked yet";
}

// ---- resolution, refresh rate, HDR
static int gResMon = 0; static std::vector<DMode> gRM; static DMode gRCur = { 0, 0, 0 };
static bool gResConfirm = false; static DWORD gResUntil = 0; static std::wstring gResDev, gResDesc; static float gResT = 0.f;
static DEVMODEW gResOld, gResNew;
static DMode CurMode(int mi) {
    DMode m = { 0, 0, 0 };
    if (mi < 0 || mi >= (int)MON.size()) return m;
    DEVMODEW dm; memset(&dm, 0, sizeof dm); dm.dmSize = sizeof dm;
    if (EnumDisplaySettingsW(MON[mi].dev.c_str(), ENUM_CURRENT_SETTINGS, &dm)) { m.w = (int)dm.dmPelsWidth; m.h = (int)dm.dmPelsHeight; m.hz = (int)dm.dmDisplayFrequency; }
    return m;
}
static std::vector<DMode> ModesOf(int mi) {
    std::vector<DMode> v;
    if (mi < 0 || mi >= (int)MON.size()) return v;
    DEVMODEW dm; memset(&dm, 0, sizeof dm); dm.dmSize = sizeof dm;
    DWORD bpp = EnumDisplaySettingsW(MON[mi].dev.c_str(), ENUM_CURRENT_SETTINGS, &dm) ? dm.dmBitsPerPel : 0;
    for (DWORD k = 0; k < 6000; k++) {
        memset(&dm, 0, sizeof dm); dm.dmSize = sizeof dm;
        if (!EnumDisplaySettingsExW(MON[mi].dev.c_str(), k, &dm, gResRaw ? 2 /* EDS_RAWMODE: every mode the driver has */ : 0)) break;
        if (bpp && dm.dmBitsPerPel != bpp) continue;
        if (dm.dmPelsWidth < 640 || dm.dmPelsHeight < 480 || dm.dmDisplayFrequency < 24) continue;
        DMode m = { (int)dm.dmPelsWidth, (int)dm.dmPelsHeight, (int)dm.dmDisplayFrequency };
        bool dup = false; for (auto& e : v) if (e.w == m.w && e.h == m.h && e.hz == m.hz) { dup = true; break; }
        if (!dup) v.push_back(m);
    }
    return v;
}
static DMode NativeOf(const std::vector<DMode>& v) {
    DMode b = { 0, 0, 0 };
    for (auto& m : v) {
        long long a = (long long)m.w * m.h, ab = (long long)b.w * b.h;
        if (a > ab || (a == ab && m.hz > b.hz)) b = m;
    }
    return b;
}
static int MaxHzAt(const std::vector<DMode>& v, int w, int h) { int b = 0; for (auto& m : v) if (m.w == w && m.h == h) b = std::max(b, m.hz); return b; }
// mode wheels: scroll, drag or click through every resolution and refresh rate
struct WEnt { int w, h, hz; bool custom, listed; };
struct Wheel { float pos = 0.f, vel = 0.f, tgt = 0.f; bool drag = false; float y0 = 0.f, p0 = 0.f, moved = 0.f; LARGE_INTEGER lastT; };
static std::vector<WEnt> gWRes; static std::vector<int> gWHz;
static Wheel gWh[2]; static int gWDrag = -1, gWResSel = -1, gWHzSel = 0; static DMode gWantSel = { 0, 0, 0 };
static float gPvW = 1.f, gPvH = 1.f, gSelPop = 0.f;
static const float WROW = 34.f, WTH = 0.30f;
static int WheelCount(int k) { return k == 0 ? (int)gWRes.size() : (int)gWHz.size(); }
static float WClamp(int k, float v) { int n = WheelCount(k); return std::max(0.f, std::min((float)std::max(0, n - 1), v)); }
static void WheelBuildHz() {
    int prevHz = (gWHzSel >= 0 && gWHzSel < (int)gWHz.size()) ? gWHz[gWHzSel] : gRCur.hz;
    gWHz.clear();
    if (gWResSel < 0 || gWResSel >= (int)gWRes.size()) return;
    const WEnt& e = gWRes[gWResSel];
    auto add = [](int hz) { if (hz > 0 && std::find(gWHz.begin(), gWHz.end(), hz) == gWHz.end()) gWHz.push_back(hz); };
    for (auto& m : gRM) if (m.w == e.w && m.h == e.h) add(m.hz);
    if (gWHz.empty()) { DMode n = NativeOf(gRM); for (auto& m : gRM) if (m.w == n.w && m.h == n.h) add(m.hz); }   // unlisted size: offer the panel's rates
    if (e.hz > 0) add(e.hz);
    if (gWHz.empty()) add(60);
    std::sort(gWHz.begin(), gWHz.end(), [](int a, int b) { return a > b; });
    int sel = 0; for (int k = 0; k < (int)gWHz.size(); k++) if (gWHz[k] == prevHz) sel = k;
    if (e.hz > 0) for (int k = 0; k < (int)gWHz.size(); k++) if (gWHz[k] == e.hz) sel = k;
    gWHzSel = sel;
    gWh[1].pos = WClamp(1, gWh[1].pos); gWh[1].tgt = (float)sel;
}
static void ResRefresh() {
    if (MON.empty()) { gRM.clear(); gRCur = { 0, 0, 0 }; gWRes.clear(); gWHz.clear(); return; }
    gResMon = std::max(0, std::min((int)MON.size() - 1, gResMon));
    gRM = ModesOf(gResMon); gRCur = CurMode(gResMon);
    gWRes.clear();
    for (auto& m : gRM) {
        bool dup = false; for (auto& e : gWRes) if (e.w == m.w && e.h == m.h) { dup = true; break; }
        if (!dup) gWRes.push_back({ m.w, m.h, 0, false, true });
    }
    for (auto& c : gCustom) {
        bool found = false;
        for (auto& e : gWRes) if (e.w == c.w && e.h == c.h) { e.custom = true; e.hz = c.hz; found = true; }
        if (!found) gWRes.push_back({ c.w, c.h, c.hz, true, false });
    }
    std::sort(gWRes.begin(), gWRes.end(), [](const WEnt& a, const WEnt& b) {
        long long x = (long long)a.w * a.h, y = (long long)b.w * b.h; return x != y ? x > y : a.w > b.w; });
    int sel = 0;
    DMode want = gWantSel.w ? gWantSel : gRCur;
    for (int k = 0; k < (int)gWRes.size(); k++) if (gWRes[k].w == want.w && gWRes[k].h == want.h) sel = k;
    gWantSel = { 0, 0, 0 };
    if (!gWh[0].drag) { gWh[0].tgt = (float)sel; gWh[0].pos = WClamp(0, gWh[0].pos); if (gWResSel < 0) gWh[0].pos = (float)sel; }
    gWResSel = sel; gWHzSel = -1; WheelBuildHz();
    for (int k = 0; k < (int)gWHz.size(); k++) if (gWHz[k] == gRCur.hz && gWRes.size() && gWRes[sel].w == gRCur.w && gWRes[sel].h == gRCur.h) { gWHzSel = k; gWh[1].tgt = (float)k; }
}
static std::wstring AspectText(int w, int h) {
    if (w <= 0 || h <= 0) return L"";
    float a = (float)w / h;
    struct A { float v; const wchar_t* t; };
    static const A T[] = { { 16.f / 9, L"16:9" }, { 16.f / 10, L"16:10" }, { 4.f / 3, L"4:3" }, { 5.f / 4, L"5:4" }, { 64.f / 27, L"21:9" }, { 43.f / 18, L"21:9" },
                           { 21.f / 9, L"21:9" }, { 32.f / 9, L"32:9" }, { 3.f / 2, L"3:2" }, { 1.f, L"1:1" }, { 5.f / 3, L"5:3" } };
    for (auto& t : T) if (fabsf(a - t.v) < 0.012f) return t.t;
    wchar_t b[16]; swprintf(b, 16, L"%.2f:1", a); return b;
}
static std::wstring ModeText(int w, int h, int hz) {
    return std::to_wstring(w) + L" \u00D7 " + std::to_wstring(h) + (hz > 0 ? L"  \u00B7  " + std::to_wstring(hz) + L" Hz" : L"");
}
static void ModeTouched(int i);
static bool ResApply(int w, int h, int hz) {
    if (gResConfirm || gResMon < 0 || gResMon >= (int)MON.size() || w <= 0 || h <= 0 || hz <= 0) return false;
    const std::wstring& dev = MON[gResMon].dev;
    DEVMODEW old; memset(&old, 0, sizeof old); old.dmSize = sizeof old;
    if (!EnumDisplaySettingsW(dev.c_str(), ENUM_CURRENT_SETTINGS, &old)) return false;
    DEVMODEW dm; memset(&dm, 0, sizeof dm); dm.dmSize = sizeof dm;
    dm.dmPelsWidth = (DWORD)w; dm.dmPelsHeight = (DWORD)h; dm.dmDisplayFrequency = (DWORD)hz;
    dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_DISPLAYFIXEDOUTPUT;
    DMode n = NativeOf(gRM);
    dm.dmDisplayFixedOutput = (gResStretch && !(w == n.w && h == n.h)) ? DMDFO_STRETCH : DMDFO_DEFAULT;
    LONG rc = ChangeDisplaySettingsExW(dev.c_str(), &dm, nullptr, 0, nullptr);          // trial only: not saved until you keep it
    if (rc != DISP_CHANGE_SUCCESSFUL) { dm.dmFields &= ~(DWORD)DM_DISPLAYFIXEDOUTPUT; rc = ChangeDisplaySettingsExW(dev.c_str(), &dm, nullptr, 0, nullptr); }
    if (rc != DISP_CHANGE_SUCCESSFUL) { ShowToast(L"DISPLAY", L"Mode refused", -1.f); return false; }
    old.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_DISPLAYFIXEDOUTPUT;
    gResOld = old; gResNew = dm; gResDev = dev;
    ModeTouched(gResMon);
    gResDesc = L"Screen " + std::to_wstring(MON[gResMon].num) + L"  \u00B7  " + ModeText(w, h, hz);
    gResConfirm = true; gResUntil = GetTickCount() + 15000;
    Kick();
    return true;
}
static void ResKeep() {
    if (!gResConfirm) return;
    gResConfirm = false;
    if (ChangeDisplaySettingsExW(gResDev.c_str(), &gResNew, nullptr, CDS_UPDATEREGISTRY, nullptr) != DISP_CHANGE_SUCCESSFUL) {
        gResNew.dmFields &= ~(DWORD)DM_DISPLAYFIXEDOUTPUT;
        ChangeDisplaySettingsExW(gResDev.c_str(), &gResNew, nullptr, CDS_UPDATEREGISTRY, nullptr);
    }
    ShowToast(L"DISPLAY", L"Mode kept", -1.f); Kick();
}
static void ResRevert() {
    if (!gResConfirm) return;
    gResConfirm = false;
    if (ChangeDisplaySettingsExW(gResDev.c_str(), &gResOld, nullptr, 0, nullptr) != DISP_CHANGE_SUCCESSFUL) {
        gResOld.dmFields &= ~(DWORD)DM_DISPLAYFIXEDOUTPUT;
        if (ChangeDisplaySettingsExW(gResDev.c_str(), &gResOld, nullptr, 0, nullptr) != DISP_CHANGE_SUCCESSFUL)
            ChangeDisplaySettingsExW(gResDev.c_str(), nullptr, nullptr, 0, nullptr);       // back to the saved mode
    }
    ShowToast(L"DISPLAY", L"Changed back", -1.f); Kick();
}
// Display modes as they were when Vitality started. A full exit puts them back, so it's like nothing happened.
struct StartMode { bool ok, touched; DEVMODEW dm; };
static StartMode gStartMode[MAXMON];
static void GuardModes(GuardShm* g) {
    if (!g) return;
    for (int i = 0; i < (int)MON.size() && i < MAXMON; i++) {
        g->modeOk[i] = gStartMode[i].ok && gStartMode[i].touched ? 1 : 0;   // only screens Vitality changed
        g->modeW[i] = gStartMode[i].dm.dmPelsWidth; g->modeH[i] = gStartMode[i].dm.dmPelsHeight;
        g->modeHz[i] = gStartMode[i].dm.dmDisplayFrequency; g->modeFix[i] = gStartMode[i].dm.dmDisplayFixedOutput;
    }
}
static void ModeTouched(int i) { if (i >= 0 && i < MAXMON && !gStartMode[i].touched) { gStartMode[i].touched = true; GuardModes(gGuardShm); } }
static void RememberModes() {
    for (int i = 0; i < (int)MON.size() && i < MAXMON; i++) {
        memset(&gStartMode[i].dm, 0, sizeof(DEVMODEW)); gStartMode[i].dm.dmSize = sizeof(DEVMODEW);
        gStartMode[i].touched = false;
        gStartMode[i].ok = EnumDisplaySettingsW(MON[i].dev.c_str(), ENUM_CURRENT_SETTINGS, &gStartMode[i].dm) != 0;
    }
}
static void RestoreModes() {
    for (int i = 0; i < (int)MON.size() && i < MAXMON; i++) {
        if (!gStartMode[i].ok || !gStartMode[i].touched) continue;   // leave changes made outside Vitality alone
        DEVMODEW c; memset(&c, 0, sizeof c); c.dmSize = sizeof c;
        if (!EnumDisplaySettingsW(MON[i].dev.c_str(), ENUM_CURRENT_SETTINGS, &c)) continue;
        DEVMODEW o = gStartMode[i].dm;
        if (c.dmPelsWidth == o.dmPelsWidth && c.dmPelsHeight == o.dmPelsHeight && c.dmDisplayFrequency == o.dmDisplayFrequency && c.dmDisplayFixedOutput == o.dmDisplayFixedOutput) continue;
        o.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_DISPLAYFIXEDOUTPUT;
        if (ChangeDisplaySettingsExW(MON[i].dev.c_str(), &o, nullptr, CDS_UPDATEREGISTRY, nullptr) != DISP_CHANGE_SUCCESSFUL) {
            o.dmFields &= ~(DWORD)DM_DISPLAYFIXEDOUTPUT;
            ChangeDisplaySettingsExW(MON[i].dev.c_str(), &o, nullptr, CDS_UPDATEREGISTRY, nullptr);
        }
    }
}
static void ResPreset(int w, int h) {
    int hz = MaxHzAt(gRM, w, h);
    if (!hz) { ShowToast(L"DISPLAY", L"Not supported", -1.f); return; }
    ResApply(w, h, hz);
}
static void ResMaxHz() {
    int hz = MaxHzAt(gRM, gRCur.w, gRCur.h);
    if (hz <= gRCur.hz) { ShowToast(L"REFRESH", F(L"Already max %d Hz", gRCur.hz), -1.f); return; }
    ResApply(gRCur.w, gRCur.h, hz);
}
static void ResNative() { DMode n = NativeOf(gRM); ResPreset(n.w, n.h); }
static const WEnt* WSel() { return gWResSel >= 0 && gWResSel < (int)gWRes.size() ? &gWRes[gWResSel] : nullptr; }
static int WSelHz() { return gWHz.empty() ? 0 : gWHz[std::max(0, std::min((int)gWHz.size() - 1, gWHzSel))]; }
static void WheelApply() {
    const WEnt* e = WSel(); int hz = WSelHz();
    if (!e || !hz) return;
    WEnt c = *e;
    if (!ResApply(c.w, c.h, hz) && !c.listed) {
        gNoteTitle = L"ADD IT TO YOUR DRIVER FIRST";
        gNoteValue = std::to_wstring(c.w) + L" \u00D7 " + std::to_wstring(c.h) + L": NVIDIA Control Panel > Change resolution > Customize, or AMD Software > Display > Custom resolution. Then it works here.";
        gNoteTarget = 1; gNoteUntil = GetTickCount() + 9000; Kick();
    }
}
static void CustomAdd() {
    if (gCustW.empty() && gCustH.empty()) {                   // empty boxes + a custom size selected = remove it
        const WEnt* e = WSel();
        if (e && e->custom) {
            int w = e->w, h = e->h;
            gCustom.erase(std::remove_if(gCustom.begin(), gCustom.end(), [w, h](const DMode& c) { return c.w == w && c.h == h; }), gCustom.end());
            SaveIni(); gRebuild = true; ShowToast(L"CUSTOM", L"Removed", -1.f);
        } else ShowToast(L"CUSTOM", L"Type a size first", -1.f);
        return;
    }
    int w = _wtoi(gCustW.c_str()), h = _wtoi(gCustH.c_str()), hz = _wtoi(gCustHz.c_str());
    if (w < 320 || h < 240 || w > 15360 || h > 8640) { ShowToast(L"CUSTOM", L"Size out of range", -1.f); return; }
    if (hz && (hz < 24 || hz > 1000)) { ShowToast(L"CUSTOM", L"Hz out of range", -1.f); return; }
    gCustom.erase(std::remove_if(gCustom.begin(), gCustom.end(), [w, h](const DMode& c) { return c.w == w && c.h == h; }), gCustom.end());
    gCustom.insert(gCustom.begin(), { w, h, hz });
    if (gCustom.size() > 24) gCustom.resize(24);
    gCustW.clear(); gCustH.clear(); gCustHz.clear(); gFocus = -1;
    gWantSel = { w, h, hz }; gRebuild = true; SaveIni();
    ShowToast(L"CUSTOM", std::to_wstring(w) + L" \u00D7 " + std::to_wstring(h) + L" added", -1.f);
}
static void WheelRelease(float y) {
    if (gWDrag < 0 || gWDrag >= (int)IT.size()) { gWDrag = -1; return; }
    const Item& it = IT[gWDrag]; Wheel& wh = gWh[it.arg];
    wh.drag = false;
    if (wh.moved < 4.f) {                                       // a tap: spin to the row you clicked
        float cy = it.r.y + it.r.h / 2 + gParOY, s2 = std::max(-0.98f, std::min(0.98f, (y - cy) / (WROW / WTH)));
        wh.tgt = WClamp(it.arg, roundf(wh.pos) + roundf(asinf(s2) / WTH));
    } else wh.tgt = WClamp(it.arg, roundf(wh.pos + wh.vel * 0.22f));   // flick: keep spinning, then snap
    gWDrag = -1; Kick();
}
static void ToggleHdr() {
    bool to = !HdrOn(gResMon);
    if (!SetHdr(gResMon, to)) { ShowToast(L"HDR", L"Windows refused", -1.f); return; }
    ShowToast(L"HDR", to ? L"Turning on" : L"Turning off", -1.f);
    SetTimer(hWnd, 3, 900, nullptr);
}
static std::wstring HdrList(bool selectedOnly) {
    std::wstring h;
    for (int i = 0; i < (int)MON.size(); i++)
        if (HdrOn(i) && (!selectedOnly || MaskOn(gMonMask, i))) h += (h.empty() ? L"" : L", ") + std::to_wstring(MON[i].num);
    return h;
}
static void CheckRefreshHint() {                     // one-time tip when a screen runs below its best refresh rate
    for (int i = 0; i < (int)MON.size(); i++) {
        bool raw = gResRaw; gResRaw = false;                 // only modes the monitor itself reports
        DMode c = CurMode(i); std::vector<DMode> v = ModesOf(i);
        gResRaw = raw;
        int mx = MaxHzAt(v, c.w, c.h);
        if (c.hz > 0 && mx >= c.hz + 10) {
            std::wstring key = MON[i].dev + L":" + std::to_wstring(c.hz) + L":" + std::to_wstring(mx);
            if (gHzSeen.find(key) != std::wstring::npos) continue;
            gHzSeen += L"|" + key; if (gHzSeen.size() > 220) gHzSeen.erase(0, gHzSeen.size() - 220); SaveIni();
            ShowToast(L"REFRESH", std::to_wstring(c.hz) + L" of " + std::to_wstring(mx) + L" Hz", -1.f);
            gNoteTitle = L"SCREEN " + std::to_wstring(MON[i].num) + L" RUNS AT " + std::to_wstring(c.hz) + L" HZ";
            gNoteValue = L"It can do " + std::to_wstring(mx) + L" Hz. Open Resolution and press Max refresh rate.";
            gNoteTarget = 1; gNoteUntil = GetTickCount() + 7000; Kick();
            return;
        }
    }
}

// ---- builders
static Item MK(IType t, int page, float x, float y, float w, float h) {
    Item it; it.t = t; it.page = page; it.r = { x, y, w, h }; it.mn = 0; it.mx = 0; it.def = INT_MIN; it.arg = 0; it.prof = false;
    it.hov = it.prs = it.vis = it.flash = 0.f; it.init = false; it.card = -1; it.smask = 0; it.amn = 0; it.amx = 0; return it;
}
static void CD(int page, float x, float y, float w, float h, const std::wstring& t) { CARDS.push_back({ page, { x, y, w, h }, t }); }
static void SL(int page, float x, float y, float w, const std::wstring& lab, int mn, int mx, int def, bool prof,
               std::function<int()> g, std::function<void(int)> s, std::function<std::wstring(int)> f, std::function<bool()> act = nullptr) {
    Item it = MK(T_SLIDER, page, x, y, w, 46); it.text = lab; it.mn = mn; it.mx = mx; it.def = def; it.prof = prof;
    it.get = g; it.set = s; it.fmt = f; it.active = act; it.amn = mn; it.amx = mx; IT.push_back(it);
}
static void SLA(int page, float x, float y, float w, const std::wstring& lab, int mn, int mx, int amn, int amx, int def, bool prof,
                std::function<int()> g, std::function<void(int)> s, std::function<std::wstring(int)> f, std::function<bool()> act = nullptr) {
    SL(page, x, y, w, lab, gExt ? amn : mn, gExt ? amx : mx, def, prof, g, s, f, act);
    IT.back().amn = amn; IT.back().amx = amx;
}
static void TG(int page, float x, float y, float w, const std::wstring& lab, bool prof, std::function<int()> g, std::function<void(int)> s) {
    Item it = MK(T_TOGGLE, page, x, y, w, 34); it.text = lab; it.prof = prof; it.get = g; it.set = s; IT.push_back(it);
}
static void BT(int page, float x, float y, float w, float h, const std::wstring& t, std::function<void()> c, int style = 0) {
    Item it = MK(T_BUTTON, page, x, y, w, h); it.text = t; it.click = c; it.arg = style; IT.push_back(it);
}
static void LB(int page, float x, float y, float w, float h, const std::wstring& t, int style, std::function<std::wstring()> dyn = nullptr) {
    Item it = MK(T_LABEL, page, x, y, w, h); it.text = t; it.dyn = dyn; it.arg = style; IT.push_back(it);
}
static void AssignCards() {
    for (auto& it : IT) {
        it.card = -1;
        if (it.page >= NPAGES && it.page != PG_COMPACT) continue;
        for (int c = 0; c < (int)CARDS.size(); c++) {
            const CardDef& cd = CARDS[c];
            if (cd.page != it.page) continue;
            if (it.r.x >= cd.r.x - 1 && it.r.y >= cd.r.y - 1 && it.r.x <= cd.r.x + cd.r.w && it.r.y <= cd.r.y + cd.r.h) { it.card = c; break; }
        }
    }
}

// Floating part editor: one list of settings per crosshair part, laid out like a settings sheet.
static void BuildPartPopups(int page, float ox, float pw, int m) {
    const float cx0 = ox + 22, cw = pw - 44;
    for (int p = 0; p < 11; p++) {
        size_t first = IT.size();
        float y = 84;
        auto mark = [&]() { IT.back().shown = [p]() { return gXPopPart == p; }; };
        auto setv = [](int key, int val) { gX.v[key] = val; gXDirty = true; SetTimerZoom(); SaveIni(); Kick(); };
        auto TGR = [&](const wchar_t* t, const wchar_t* sub, std::function<int()> g, std::function<void(int)> st) {
            TG(page, cx0, y, cw, std::wstring(t) + (sub ? std::wstring(L"\n") + sub : std::wstring()), false, g, st);
            IT.back().r.h = 40; mark(); y += 46; };
        auto TGK = [&](const wchar_t* t, const wchar_t* sub, int key) {
            TGR(t, sub, [key]() { return gX.v[key] ? 1 : 0; }, [key](int v) { gX.v[key] = v ? 1 : 0; gXDirty = true; SetTimerZoom(); SaveIni(); }); };
        auto SLR = [&](const wchar_t* lab, int key, const wchar_t* unit) {
            std::wstring u = unit;
            SL(page, cx0, y, cw, lab, XFL[key].mn, XFL[key].mx, XFL[key].def, false, [key]() { return gX.v[key]; },
               [key](int v) { gX.v[key] = v; gXDirty = true; SetTimerZoom(); SaveIni(); }, [u](int v) { return std::to_wstring(v) + u; });
            mark(); y += 50; };
        auto SWR = [&](const wchar_t* t, const wchar_t* sub, int key) {
            Item it = MK(T_XSWR, page, cx0, y, cw, 40); it.arg = key; it.text = std::wstring(t) + L"\n" + sub;
            it.click = [key]() { CPOpen(key); }; IT.push_back(it); mark(); y += 46; };
        auto CHIPS = [&](const wchar_t* lab, int n, int perRow, std::function<const wchar_t*(int)> name, std::function<void(int)> click, std::function<int(int)> on) {
            LB(page, cx0, y, cw, 18, lab, 0); mark(); y += 24;
            float gw = (cw - 6.f * (perRow - 1)) / perRow;
            for (int k = 0; k < n; k++) {
                BT(page, cx0 + (k % perRow) * (gw + 6), y + (k / perRow) * 36.f, gw, 30, name(k), [click, k]() { click(k); }, 2);
                IT.back().get = [on, k]() { return on(k); }; mark();
            }
            y += ((n + perRow - 1) / perRow) * 36.f + 8; };
        auto NOTE = [&](const wchar_t* t) { LB(page, cx0, y, cw, 44, t, 2); mark(); y += 50; };
        switch (p) {
        case 0:
            TGK(L"Show lines", L"The main cross", XK_LN);
            SWR(L"Color", L"Tap to pick any color", XK_LNCOL);
            SLR(L"Length", XK_LNLEN, L" px"); SLR(L"Thickness", XK_LNTHK, L" px"); SLR(L"Gap", XK_LNGAP, L" px");
            SLR(L"Angle", XK_LNROT, L"\u00B0"); SLR(L"Top and bottom extra", XK_LNVLEN, L" px");
            CHIPS(L"Arms and style", 6, 6, [](int k) { static const wchar_t* n[6] = { L"TOP", L"RIGHT", L"BOTTOM", L"LEFT", L"ROUND", L"FADE" }; return n[k]; },
                  [setv](int k) { if (k < 4) setv(XK_LNARMS, gX.v[XK_LNARMS] ^ (1 << k)); else if (k == 4) setv(XK_LNCAP, gX.v[XK_LNCAP] ^ 1); else setv(XK_GRAD, gX.v[XK_GRAD] ^ 1); },
                  [](int k) { return k < 4 ? (gX.v[XK_LNARMS] >> k) & 1 : (k == 4 ? gX.v[XK_LNCAP] : gX.v[XK_GRAD]); });
            SWR(L"Tip color", L"With Fade on: pick see-through to fade out", XK_TIPCOL);
            break;
        case 1:
            TGK(L"Show outer lines", L"A second set further out", XK_OL);
            SWR(L"Color", L"Tap to pick any color", XK_OLCOL);
            SLR(L"Length", XK_OLLEN, L" px"); SLR(L"Thickness", XK_OLTHK, L" px"); SLR(L"Gap", XK_OLGAP, L" px");
            NOTE(L"Outer lines follow the arms and angle you set on Lines.");
            break;
        case 2:
            TGK(L"Show dot", L"Sits right in the middle", XK_DT);
            SWR(L"Color", L"Tap to pick any color", XK_DTCOL);
            SLR(L"Size", XK_DTSZ, L" px");
            CHIPS(L"Shape", 3, 3, [](int k) { return XDOT[k]; }, [setv](int k) { setv(XK_DTSH, k); }, [](int k) { return gX.v[XK_DTSH] == k ? 1 : 0; });
            break;
        case 3:
            TGK(L"Show ring", L"A circle around the middle", XK_RG);
            SWR(L"Color", L"Tap to pick any color", XK_RGCOL);
            SLR(L"Radius", XK_RGRAD, L" px"); SLR(L"Thickness", XK_RGTHK, L" px");
            SL(page, cx0, y, cw, L"Segments", 0, 12, 0, false, []() { return gX.v[XK_RGSEG]; }, [](int v) { gX.v[XK_RGSEG] = v; gXDirty = true; SaveIni(); },
               [](int v) { return v < 2 ? std::wstring(L"Full circle") : std::to_wstring(v) + L" pieces"; }); mark(); y += 50;
            SLR(L"Gap between pieces", XK_RGGAP, L"\u00B0");
            break;
        case 4:
            CHIPS(L"Shape", 8, 4, [](int k) { return XSHAPE[k]; }, [setv](int k) { setv(XK_SH, k); }, [](int k) { return gX.v[XK_SH] == k ? 1 : 0; });
            SWR(L"Color", L"Tap to pick any color", XK_SHCOL);
            SLR(L"Size", XK_SHSZ, L" px"); SLR(L"Thickness", XK_SHTHK, L" px");
            break;
        case 5:
            TGK(L"Outline", L"A thin edge that keeps it readable", XK_OT);
            SWR(L"Color", L"Half-transparent black looks cleanest", XK_OTCOL);
            SLR(L"Thickness", XK_OTTHK, L" px");
            break;
        case 6:
            TGR(L"Glow", L"Soft light around the crosshair", []() { return XPartOn(6); }, [](int) { XPartToggle(6); });
            SWR(L"Color", L"Tap to pick any color", XK_GLOWCOL);
            SLR(L"Strength", XK_GLOW, L"%"); SLR(L"Size", XK_GLOWSZ, L" px");
            BT(page, cx0, y, cw, 30, L"MATCH THE LINES COLOR", [setv]() { setv(XK_GLOWCOL, gX.v[XK_LNCOL]); }, 2); mark(); y += 40;
            break;
        case 7:
            CHIPS(L"Effects (pick as many as you like)", 5, 5, [](int k) { return k == 1 ? L"RGB" : XANIM[k]; },
                  [setv](int k) { setv(XK_ANIM, k == 0 ? 0 : (gX.v[XK_ANIM] ^ (1 << (k - 1)))); },
                  [](int k) { return k == 0 ? (gX.v[XK_ANIM] == 0 ? 1 : 0) : ((gX.v[XK_ANIM] >> (k - 1)) & 1); });
            SLR(L"Speed", XK_ASPD, L"%"); SLR(L"Opacity", XK_ALPHA, L"%");
            NOTE(L"Mix them: RGB cycles the rainbow, Pulse fades, Spin turns everything, Breathe grows and shrinks. They play on the cursor too.");
            break;
        case 8:
            SLR(L"Spread when firing", XK_SPREAD, L" px");
            TGK(L"Color when firing", L"Flash a color while you shoot", XK_FIRE);
            SWR(L"Firing color", L"Tap to pick any color", XK_FIRECOL);
            NOTE(L"Reacts to your left mouse button. Hold left mouse on the preview to try it.");
            break;
        case 9:
            SLR(L"Scale", XK_SCALE, L"%"); SLR(L"Move left / right", XK_OFFX, L" px"); SLR(L"Move up / down", XK_OFFY, L" px");
            TGR(L"Crisp pixels", L"Snap to whole pixels so it stays sharp", []() { return gXCrisp ? 1 : 0; }, [](int v) { gXCrisp = v != 0; gXDirty = true; SaveIni(); });
            TGR(L"Center on the game", L"Use the middle of a windowed game", []() { return gXGameWin ? 1 : 0; }, [](int v) { gXGameWin = v != 0; SaveIni(); });
            BT(page, cx0, y, cw, 30, L"BACK TO THE MIDDLE", [setv]() { gX.v[XK_OFFX] = 0; setv(XK_OFFY, 0); }, 2); mark(); y += 40;
            break;
        case 10:
            TGR(L"Hide while aiming", L"While you hold right mouse", []() { return gXAds ? 1 : 0; }, [](int v) { gXAds = v != 0; SetTimerZoom(); SaveIni(); });
            TGR(L"Hide from capture", L"Screenshots, recordings and streams", []() { return gXRec ? 1 : 0; }, [](int v) { gXRec = v != 0; SaveIni(); });
            TGR(L"Hide over Vitality", L"While this window is in front", []() { return gXHideFocus ? 1 : 0; }, [](int v) { gXHideFocus = v != 0; SaveIni(); });
            TGR(L"Replace mouse cursor", L"Use this crosshair as your Windows arrow", []() { return gXCursor ? 1 : 0; },
                [](int v) { if (v) { gXCursor = true; XCursorUpdate(); SaveIni(); ShowToast(L"CURSOR", L"Crosshair", -1.f); } else XCursorReset(); });
            BT(page, cx0, y, cw, 30, L"RESET MOUSE CURSOR TO NORMAL", XCursorReset, 2); mark(); y += 40;
            NOTE(L"Ctrl+Alt+X turns it on or off anywhere. Shows over borderless and windowed games.");
            break;
        }
        float h = y + 16;
        float oy = m == 0 ? std::max(76.f, std::min(380.f - h / 2, 694.f - h)) : 62.f;
        for (size_t i = first; i < IT.size(); i++) IT[i].r.y += oy;
        gPopR[m][p] = { ox, oy, pw, h };
        Item cl = MK(T_ICON, page, ox + pw - 50, oy + 18, 34, 34); cl.arg = 2; cl.click = []() { gPartPop = false; Kick(); };
        IT.push_back(cl); mark();
    }
}
static void BuildColorPopup(int page, RF r) {
    { Item it = MK(T_CPICK, page, r.x + 20, r.y + 64, 260, 254); IT.push_back(it); }
    BT(page, r.x + 20, r.y + r.h - 50, 260, 34, L"DONE", CPClose, 1);
}
// Compact mode: every page as a tab. Tabs sit side by side and slide; each scrolls on its own.
static void BuildCompactTabs() {
    AssignCards();
    const int base = (int)IT.size(), baseCards = (int)CARDS.size();
    auto tabShown = [](int t) { return [t]() { return fabsf(gCTabSp.x - CSLOT[t] * CW) < CW * 1.02f; }; };
    static const int pageOf[9] = { -1, 0, 1, 2, 3, 4, 5, 6, 7 };
    auto clone = [](int t) {
        (void)t;
        return [](const Item& s) {
            switch (s.t) {
            case T_SLIDER: case T_TOGGLE: case T_BUTTON: case T_ZKEY: case T_MONCHIP: case T_LOOKCHIP: case T_FIELD: case T_WHEEL: return true;
            case T_LABEL: return s.arg == 1 || s.arg == 4 || s.arg == 5;
            default: return false;
            }
        };
    };
    for (int t = 1; t <= 7; t++) {
        int pg = pageOf[t];
        float x0 = CSLOT[t] * CW + 18, w = CW - 36, y = CTOP + 50;
        { static const wchar_t* tn[8] = { L"Screens", L"Display", L"Color", L"Looks", L"Profiles", L"Zoom", L"Resolution", L"Crosshair" };
          LB(PG_COMPACT, x0, CTOP + 8, w, 34, tn[pg], 5); IT.back().shown = tabShown(t); }
        if (t == 1) {                                                   // screens: quick chips
            CD(PG_COMPACT, x0 - 8, y, w + 16, 82, L"PICK SCREENS");
            for (int i = 0; i < (int)MON.size() && i < 5; i++) {
                Item it = MK(T_MONCHIP, PG_COMPACT, x0 + i * 64.f, y + 38, 56, 30); it.arg = i;
                it.click = [i]() { gMonMask ^= 1u << (MON[i].num & 31); SaveIni(); Kick(); };
                it.shown = tabShown(t); IT.push_back(it);
            }
            y += 96;
        }
        if (t == 4) {                                                   // looks: chip grid
            float chw = (w - 24) / 4.f;
            CD(PG_COMPACT, x0 - 8, y, w + 16, 40 + ((NLOOKS + 4) / 4) * 54.f, L"LOOKS");
            for (int i = 0; i < NLOOKS + 1; i++) {
                Item it = MK(T_LOOKCHIP, PG_COMPACT, x0 + (i % 4) * (chw + 8), y + 36 + (i / 4) * 54.f, chw, 46); it.arg = i;
                if (i < NLOOKS) it.click = [i]() { PushUndo(false); ApplyLookTo(P[cur], LOOKS[i]); gPreviewLook = -1; ShowToast(L"LOOK APPLIED", LOOKS[i].name, -1.f); Kick(); };
                else it.click = DoReset;
                it.shown = tabShown(t); IT.push_back(it);
            }
            y += 54 + ((NLOOKS + 4) / 4) * 54.f;
        }
        auto ok = clone(t);
        for (int c = 0; c < baseCards; c++) {
            if (CARDS[c].page != pg) continue;
            std::vector<int> idx;
            for (int i = 0; i < base; i++) if (IT[i].page == pg && IT[i].card == c && ok(IT[i])) idx.push_back(i);
            if (idx.empty()) continue;
            {   // wide two-column cards: left column first, then right
                const RF cr = CARDS[c].r; bool twoCol = cr.w > 600.f; float mid = cr.x + cr.w / 2;
                std::stable_sort(idx.begin(), idx.end(), [twoCol, mid](int a, int b) {
                    const RF &ra = IT[a].r, &rb = IT[b].r;
                    int ca = twoCol && ra.x >= mid - 20 ? 1 : 0, cb = twoCol && rb.x >= mid - 20 ? 1 : 0;
                    if (ca != cb) return ca < cb;
                    return fabsf(ra.y - rb.y) > 6.f ? ra.y < rb.y : ra.x < rb.x; });
            }
            float cy0 = y; std::wstring title = CARDS[c].title;
            CD(PG_COMPACT, x0 - 8, y, w + 16, 0, title); int ci = (int)CARDS.size() - 1;
            y += 38;
            size_t k = 0;
            while (k < idx.size()) {
                float ry = IT[idx[k]].r.y; std::vector<int> row;
                while (k < idx.size() && fabsf(IT[idx[k]].r.y - ry) < 8.f) row.push_back(idx[k++]);
                bool allSmall = true;
                for (int i : row) { int tt = IT[i].t; if (!(tt == T_BUTTON || tt == T_MONCHIP || tt == T_LOOKCHIP || tt == T_FIELD || tt == T_WHEEL || (tt == T_LABEL && IT[i].arg == 4))) allSmall = false; }
                if (row.size() > 1 && allSmall) {
                    float mnx = 1e9f, mxx = -1e9f, rh = 0.f;
                    for (int i : row) { mnx = std::min(mnx, IT[i].r.x); mxx = std::max(mxx, IT[i].r.x + IT[i].r.w); }
                    float sc = std::min(1.f, w / std::max(1.f, mxx - mnx));
                    for (int i : row) {
                        Item cl = IT[i]; cl.page = PG_COMPACT; cl.card = -1; cl.shown = tabShown(t);
                        cl.r = { x0 + (IT[i].r.x - mnx) * sc, y, IT[i].r.w * sc, IT[i].r.h };
                        IT.push_back(cl); rh = std::max(rh, cl.r.h);
                    }
                    y += rh + 8;
                } else {
                    for (int i : row) {
                        Item cl = IT[i]; cl.page = PG_COMPACT; cl.card = -1; cl.shown = tabShown(t);
                        bool wide = cl.t == T_SLIDER || cl.t == T_TOGGLE || cl.t == T_ZKEY || cl.t == T_LABEL || cl.t == T_WHEEL || cl.r.w > w * 0.7f;
                        cl.r = { x0, y, wide ? w : std::min(w, cl.r.w), cl.r.h };
                        IT.push_back(cl); y += cl.r.h + (cl.t == T_SLIDER ? 4.f : 8.f);
                    }
                }
            }
            CARDS[ci].r.h = y - cy0 + 8; y += 16;
        }
        gCMax[t] = std::max(0.f, y - (CH - 56) + 10);
    }
    // crosshair tab
    {
        const int t = 8; float x0 = CSLOT[t] * CW + 18, w = CW - 36, y = CTOP + 50;
        auto sh = tabShown(t);
        LB(PG_COMPACT, x0, CTOP + 8, w, 34, L"Crosshair", 5); IT.back().shown = sh;
        TG(PG_COMPACT, x0, y, w, L"On screen\nCtrl+Alt+X anywhere", false, []() { return gXOn ? 1 : 0; },
           [](int v) { gXOn = v != 0; gXDirty = true; SetTimerZoom(); SaveIni(); ShowToast(L"CROSSHAIR", gXOn ? L"ON" : L"OFF", -1.f); });
        IT.back().r.h = 40; IT.back().shown = sh; y += 52;
        CD(PG_COMPACT, x0 - 8, y, w + 16, 190, L"CROSSHAIR");
        { Item it = MK(T_XPREV, PG_COMPACT, x0, y + 34, w, 104); it.shown = sh; IT.push_back(it); }
        BT(PG_COMPACT, x0, y + 148, 30, 28, L"<", []() { XStep(-1); }); IT.back().shown = sh;
        LB(PG_COMPACT, x0 + 36, y + 148, w - 72, 28, L"", 4, []() { return gX.name; }); IT.back().shown = sh;
        BT(PG_COMPACT, x0 + w - 30, y + 148, 30, 28, L">", []() { XStep(1); }); IT.back().shown = sh;
        y += 204;
        CD(PG_COMPACT, x0 - 8, y, w + 16, 38 + 6 * 46.f, L"CUSTOMIZE");
        float tw = (w - 8) / 2;
        for (int p = 0; p < 12; p++) { Item it = MK(T_XPART, PG_COMPACT, x0 + (p % 2) * (tw + 8), y + 36 + (p / 2) * 46.f, tw, 40); it.arg = p; it.shown = sh; IT.push_back(it); }
        y += 52 + 6 * 46.f;
        CD(PG_COMPACT, x0 - 8, y, w + 16, 118, L"SAVE AND SHARE");
        { Item it = MK(T_FIELD, PG_COMPACT, x0, y + 36, w, 30); it.arg = 5; it.shown = sh; IT.push_back(it); }
        float bw4 = (w - 12) / 4;
        BT(PG_COMPACT, x0, y + 76, bw4, 28, L"SAVE", XSaveMine, 2); IT.back().shown = sh;
        BT(PG_COMPACT, x0 + (bw4 + 4), y + 76, bw4, 28, L"PASTE", XPasteCode, 2); IT.back().shown = sh;
        BT(PG_COMPACT, x0 + 2 * (bw4 + 4), y + 76, bw4, 28, L"RESET", XReset, 2); IT.back().shown = sh;
        BT(PG_COMPACT, x0 + 3 * (bw4 + 4), y + 76, bw4, 28, L"SHARE", XCopyCode, 2); IT.back().get = []() { return 1; }; IT.back().shown = sh;
        y += 132;
        BT(PG_COMPACT, x0, y, w, 34, L"OPEN THE FULL LIBRARY", []() { ToggleCompact(); GoPage(7); }, 1); IT.back().shown = sh;
        y += 48;
        gCMax[t] = std::max(0.f, y - (CH - 56) + 10);
    }
}
static void BuildUI() {
    TuneRanges();
    IT.clear(); CARDS.clear();
    const float cx = 238, colW = 420, c2 = 672;

    // ---------- header + sidebar (global)
    { Item it = MK(T_ICON, PG_GLOBAL, W - 150, 14, 36, 36); it.arg = 0; it.click = []() { if (gSettings) CloseSettings(); else { gSettings = true; gTabClock = 0.f; Kick(); } }; IT.push_back(it); }
    { Item it = MK(T_ICON, PG_GLOBAL, W - 108, 14, 36, 36); it.arg = 1; it.click = []() { ShowWindow(hWnd, SW_MINIMIZE); }; IT.push_back(it); }
    { Item it = MK(T_ICON, PG_GLOBAL, W - 66, 14, 36, 36);  it.arg = 2; it.click = []() { if (gCloseTray) { gShowTarget = 0; Kick(); } else Quit(); }; IT.push_back(it); }
    { Item it = MK(T_ICON, PG_GLOBAL, W - 400, 14, 36, 36); it.arg = 3; it.click = []() { DoUndoRedo(false); }; IT.push_back(it); }
    { Item it = MK(T_ICON, PG_GLOBAL, W - 362, 14, 36, 36); it.arg = 4; it.click = []() { DoUndoRedo(true); }; IT.push_back(it); }
    { Item it = MK(T_ICON, PG_GLOBAL, W - 442, 14, 36, 36); it.arg = 6; it.click = []() { ToggleCompact(); }; IT.push_back(it); }
    TG(PG_GLOBAL, W - 300, 15, 134, L"EFFECTS", false, []() { return gEnabled ? 1 : 0; }, [](int v) { gEnabled = v != 0; });
    BT(PG_GLOBAL, W - 660, 18, 140, 28, L"", OpenUpdatePage, 1);
    IT.back().dyn = []() { return L"UPDATE  " + gUpdTag; }; IT.back().shown = []() { return gUpdState == 2; };
    const wchar_t* nav[NPAGES] = { L"SCREENS", L"DISPLAY", L"COLOR", L"LOOKS", L"PROFILES", L"ZOOM", L"RESOLUTION", L"CROSSHAIR" };
    for (int i = 0; i < NPAGES; i++) {
        Item it = MK(T_NAV, PG_GLOBAL, 0, NAVY + NAV_SLOT[i] * NAVS, SBW, NAVS - 2); it.text = nav[i]; it.arg = i; it.click = [i]() { GoPage(i); }; IT.push_back(it);
    }
    SLA(PG_GLOBAL, 22, 420, SBW - 44, L"Intensity", 0, 100, 0, 200, 100, false, []() { return gIntensity; }, [](int v) { gIntensity = v; }, [](int v) { return F(L"%d%%", v); });
    LB(PG_GLOBAL, 22, H - PRV - 122, 160, 16, L"ACTIVE PROFILE", 2);
    BT(PG_GLOBAL, 22, H - PRV - 98, 30, 28, L"<", []() { SelectProfile(cur - 1); });
    LB(PG_GLOBAL, 56, H - PRV - 98, SBW - 112, 28, L"", 1, []() { return P[cur].name; });
    BT(PG_GLOBAL, SBW - 22 - 30, H - PRV - 98, 30, 28, L">", []() { SelectProfile(cur + 1); });
    LB(PG_GLOBAL, 22, H - PRV - 58, 180, 36, L"", 2, []() {
        int n = 0, a = 0; for (auto& d : NV) { if (d.vendor) a++; else n++; }
        std::wstring g = n && a ? L"NVIDIA + AMD" : (a ? L"AMD" : (n ? L"NVIDIA" : L"GAMMA ONLY"));
        return g + L"  \u00B7  " + std::to_wstring(SelectedCount()) + L"/" + std::to_wstring(MON.size()) + L" SCREENS\n" +
               (gMagOk ? (gLiveMagOn ? L"COLOR LAYER ON" : L"COLOR LAYER OFF") : L"COLOR LAYER N/A"); });

    // ---------- page 0: screens
    {
        CD(0, cx, 150, 854, 196, L"SCREENS");
        if (!MON.empty()) {
            long mnx = LONG_MAX, mny = LONG_MAX, mxx = LONG_MIN, mxy = LONG_MIN;
            for (auto& m : MON) { mnx = std::min(mnx, m.rc.left); mny = std::min(mny, m.rc.top); mxx = std::max(mxx, m.rc.right); mxy = std::max(mxy, m.rc.bottom); }
            float mx0 = 256, my0 = 188, mw = 500, mh = 140;
            float bw = (float)std::max(1L, mxx - mnx), bh = (float)std::max(1L, mxy - mny);
            float sc = std::min(mw / bw, mh / bh), ox = mx0 + (mw - bw * sc) / 2, oy = my0 + (mh - bh * sc) / 2;
            for (int i = 0; i < (int)MON.size(); i++) {
                const RECT& rc = MON[i].rc;
                Item it = MK(T_MON, 0, ox + (rc.left - mnx) * sc + 4, oy + (rc.top - mny) * sc + 4, (rc.right - rc.left) * sc - 8, (rc.bottom - rc.top) * sc - 8);
                it.arg = i;
                it.click = [i]() { gMonMask ^= 1u << (MON[i].num & 31); SaveIni(); Kick(); };
                IT.push_back(it);
            }
        }
        LB(0, 786, 188, 290, 24, L"", 1, []() {
            int s = SelectedCount();
            return s == 0 ? std::wstring(L"No screens selected") : std::to_wstring(s) + L" of " + std::to_wstring(MON.size()) + L" screens selected"; });
        LB(0, 786, 214, 290, 52, L"Click a screen to include or exclude it. Gamma and GPU vibrance only change on selected screens; the color layer covers every screen.", 2);
        BT(0, 786, 268, 136, 30, L"IDENTIFY", []() { Identify(); });
        BT(0, 932, 268, 140, 30, L"ALL SCREENS", []() { gMonMask = 0xFFFFFFFFu; SaveIni(); Kick(); });
        BT(0, 786, 306, 140, 30, L"MATCH SCREENS", OpenWizard);
        BT(0, 932, 306, 140, 30, L"BEST COLORS", OpenTuner, 1);

        bool hasN = false, hasA = false; for (auto& d : NV) { if (d.vendor) hasA = true; else hasN = true; }
        std::wstring vt = hasN && hasA ? L"GPU VIBRANCE  \u00B7  NVIDIA + AMD" : (hasA ? L"GPU VIBRANCE  \u00B7  AMD RADEON SATURATION" : L"GPU VIBRANCE  \u00B7  NVIDIA DIGITAL VIBRANCE");
        int rows = NV.empty() ? 1 : ((int)NV.size() + 1) / 2;
        float yV = 360, hV = 40 + rows * 50.f + 8;
        CD(0, cx, yV, 854, hV, NV.empty() ? std::wstring(L"GPU VIBRANCE") : vt);
        if (!NV.empty()) for (size_t i = 0; i < NV.size() && i < 4; i++) {
            int d = (int)i;
            SL(0, (d % 2) ? c2 + 18 : cx + 18, yV + 40 + (d / 2) * 50.f, colW - 36, NV[i].name, NV[i].mn, NV[i].mx, NV[i].neutral, true,
               [d]() { return VibLevel(d); }, [d](int v) { P[cur].nv[d] = v; },
               [d](int v) { return MaskOn(gMonMask, NV[d].mon) ? VibText(d, v) : std::wstring(L"OFF"); },
               [d]() { return MaskOn(gMonMask, NV[d].mon); });
            if (NV[d].vendor == 0) {                               // type NVIDIA vibrance in Control Panel percent (50-100%)
                IT.back().toDisp = [d](int v) { int span = std::max(1, NV[d].mx - NV[d].mn); return 50 + (v - NV[d].mn) * 50 / span; };
                IT.back().fromDisp = [d](int p) { int span = std::max(1, NV[d].mx - NV[d].mn); return NV[d].mn + (int)lroundf((p - 50) * span / 50.f); };
            }
        } else LB(0, cx + 18, yV + 40, 800, 36, L"No NVIDIA or AMD driver-controlled screen found. The Display and Color pages still work on any GPU.", 2);
        LB(0, cx, yV + hV + 14, 854, 40, L"Driver-level, the same setting NVIDIA Control Panel and AMD Software change. Works in exclusive fullscreen and never touches the game.", 2);
    }
    // ---------- page 1: display (gamma)
    {
        CD(1, cx, 150, colW, 36 + 5 * 46 + 12, L"TONE");
        for (int i = 0; i < 5; i++)
            SLA(1, cx + 18, 186 + i * 46.f, colW - 36, GN[i], GMIN[i], GMAX[i], GXMIN[i], GXMAX[i], GDEF[i], true, [i]() { return P[cur].g[i]; }, [i](int v) { P[cur].g[i] = v; },
               [i](int v) { return (i == 0 || i == 3 || i == 4) ? SignedF(v) : F(L"%d%%", v); });
        CD(1, c2, 150, colW, 36 + 6 * 46 + 12, L"CHANNELS");
        for (int i = 5; i < NG; i++)
            SLA(1, c2 + 18, 186 + (i - 5) * 46.f, colW - 36, GN[i], GMIN[i], GMAX[i], GXMIN[i], GXMAX[i], GDEF[i], true, [i]() { return P[cur].g[i]; }, [i](int v) { P[cur].g[i] = v; },
               [](int v) { return F(L"%d%%", v); });
        CD(1, cx, 442, colW, 170, L"RESPONSE CURVE");
        LB(1, c2, 488, colW, 110, L"", 2, []() {
            std::wstring h = HdrList(true);
            if (h.empty()) return std::wstring(L"Applies to the screens selected on the Screens page. Works on any GPU and in exclusive fullscreen.");
            return L"HDR is on for screen " + h + L". Windows ignores gamma tables in HDR, so this page pauses there and comes back by itself when HDR is off. GPU vibrance and the color layer still work in HDR."; });
    }
    // ---------- page 2: color matrix
    {
        CD(2, cx, 150, colW, 36 + 36 + 4 * 46 + 10, L"SATURATION & HUE");
        TG(2, cx + 18, 184, colW - 36, L"Enable color layer", true, []() { return P[cur].magOn; }, [](int v) { if (gMagOk) P[cur].magOn = v; });
        for (int i = 0; i < 4; i++)
            SLA(2, cx + 18, 222 + i * 46.f, colW - 36, MNm[i], MMIN[i], MMAX[i], MXMIN[i], MXMAX[i], MDEF[i], true, [i]() { return P[cur].m[i]; }, [i](int v) { P[cur].m[i] = v; },
               [i](int v) { return i == 0 ? F(L"%d%%", v) : (i == 1 ? F(L"%d\u00B0", v) : SignedF(v)); }, []() { return P[cur].magOn != 0; });
        float yB = 150 + 36 + 36 + 4 * 46 + 10 + 14;
        CD(2, cx, yB, colW, 36 + 3 * 46 + 8, L"LIGHT");
        for (int i = 4; i < 7; i++)
            SLA(2, cx + 18, yB + 36 + (i - 4) * 46.f, colW - 36, MNm[i], MMIN[i], MMAX[i], MXMIN[i], MXMAX[i], MDEF[i], true, [i]() { return P[cur].m[i]; }, [i](int v) { P[cur].m[i] = v; },
               [i](int v) { return i == 6 ? SignedF(v) : F(L"%d%%", v); }, []() { return P[cur].magOn != 0; });
        CD(2, c2, 150, colW, 36 + 6 * 46 + 12, L"CHANNEL MIX");
        for (int i = 7; i < NM; i++)
            SLA(2, c2 + 18, 186 + (i - 7) * 46.f, colW - 36, MNm[i], MMIN[i], MMAX[i], MXMIN[i], MXMAX[i], MDEF[i], true, [i]() { return P[cur].m[i]; }, [i](int v) { P[cur].m[i] = v; },
               [i](int v) { return i < 10 ? F(L"%d%%", v) : SignedF(v); }, []() { return P[cur].magOn != 0; });
        CD(2, c2, 488, colW, 124, L"HUE MAP");
    }
    // ---------- page 3: looks
    {
        const float cw = 203, ch = 124, gp = 14;
        for (int i = 0; i < NLOOKS + 1; i++) {
            float x = cx + (i % 4) * (cw + gp), y = 150 + (i / 4) * (ch + gp);
            Item it = MK(T_LOOK, 3, x, y, cw, ch); it.arg = i;
            if (i < NLOOKS) it.click = [i]() { PushUndo(false); ApplyLookTo(P[cur], LOOKS[i]); gPreviewLook = -1; ShowToast(L"LOOK APPLIED", LOOKS[i].name, -1.f); Kick(); };
            else it.click = DoReset;
            IT.push_back(it);
        }
    }
    // ---------- page 5: zoom
    {
        CD(5, cx, 150, colW, 272, L"ZOOM LENS");
        TG(5, cx + 18, 184, colW - 36, L"Enable zoom", false, []() { return gZoomOn ? 1 : 0; }, [](int v) { gZoomOn = v != 0; SetTimerZoom(); SaveIni(); });
        { Item it = MK(T_ZKEY, 5, cx + 18, 220, colW - 36, 34); it.click = []() {
            gZoomCap = true; for (int k = 0; k < 256; k++) gZCapDown[k] = (GetAsyncKeyState(k) & 0x8000) != 0; Kick(); }; IT.push_back(it); }
        TG(5, cx + 18, 256, colW - 36, L"Hold to zoom (off = press to toggle)", false, []() { return gZoomHold ? 1 : 0; }, [](int v) { gZoomHold = v != 0; SaveIni(); });
        TG(5, cx + 18, 292, colW - 36, L"Smooth zoom-in animation", false, []() { return gZoomSmooth ? 1 : 0; }, [](int v) { gZoomSmooth = v != 0; SaveIni(); });
        TG(5, cx + 18, 328, colW - 36, L"Follow mouse (off = middle of screen)", false, []() { return gZoomFollow ? 1 : 0; }, [](int v) { gZoomFollow = v != 0; SaveIni(); });
        SL(5, cx + 18, 366, colW - 36, L"Zoom level", 12, 80, 25, false, []() { return gZoomLvl; }, [](int v) { gZoomLvl = v; SaveIni(); },
           [](int v) { wchar_t b[16]; swprintf(b, 16, L"%d.%dx", v / 10, v % 10); return std::wstring(b); });
        IT.back().toDisp = [](int v) { return v * 10; }; IT.back().fromDisp = [](int p) { return (int)lroundf(p / 10.f); };
        CD(5, c2, 150, colW, 276, L"LENS");
        SL(5, c2 + 18, 186, colW - 36, L"Lens width", 40, 1200, 420, false, []() { return gZoomW; }, [](int v) { gZoomW = v; SaveIni(); }, [](int v) { return F(L"%d px", v); });
        SL(5, c2 + 18, 234, colW - 36, L"Lens height", 40, 900, 300, false, []() { return gZoomH; }, [](int v) { gZoomH = v; SaveIni(); }, [](int v) { return F(L"%d px", v); });
        TG(5, c2 + 18, 282, colW - 36, L"Circle lens", false, []() { return gZoomCircle ? 1 : 0; }, [](int v) { gZoomCircle = v != 0; SaveIni(); });
        SL(5, c2 + 18, 322, colW - 36, L"Border glow", 0, 100, 60, false, []() { return gZoomBorder; }, [](int v) { gZoomBorder = v; SaveIni(); }, [](int v) { return F(L"%d%%", v); });
        SL(5, c2 + 18, 370, colW - 36, L"Vertical offset", -400, 400, 0, false, []() { return gZoomOffY; }, [](int v) { gZoomOffY = v; SaveIni(); }, [](int v) { return F(L"%+d px", v); });
        CD(5, cx, 440, 854, 172, L"LENS PREVIEW");
        BT(5, cx + 854 - 18 - 150, 440 + 124, 150, 32, L"TEST LENS", []() { gZoomTest = true; gZoomTestUntil = GetTickCount() + 2600; Kick(); }, 1);
    }
    // ---------- page 6: resolution, refresh rate, HDR
    {
        ResRefresh();
        CD(6, cx, 150, colW, 168, L"SCREEN");
        BT(6, cx + 18, 184, 30, 28, L"<", []() { if (!MON.empty()) { gResMon = (gResMon + (int)MON.size() - 1) % (int)MON.size(); gRebuild = true; } });
        LB(6, cx + 52, 184, colW - 104, 28, L"", 4, []() { return MON.empty() ? std::wstring(L"No screens") : L"Screen " + std::to_wstring(MON[gResMon].num) + L"  \u00B7  " + MON[gResMon].name; });
        BT(6, cx + colW - 18 - 30, 184, 30, 28, L">", []() { if (!MON.empty()) { gResMon = (gResMon + 1) % (int)MON.size(); gRebuild = true; } });
        LB(6, cx + 18, 220, colW - 36, 30, L"", 5, []() { return gRCur.w ? ModeText(gRCur.w, gRCur.h, gRCur.hz) : std::wstring(L"Unknown mode"); });
        LB(6, cx + 18, 252, colW - 36, 18, L"", 2, []() {
            DMode n = NativeOf(gRM); int mx = MaxHzAt(gRM, gRCur.w, gRCur.h);
            if (mx > gRCur.hz + 1) return L"Running below max: this resolution can do " + std::to_wstring(mx) + L" Hz";
            return n.w ? L"Native " + std::to_wstring(n.w) + L" \u00D7 " + std::to_wstring(n.h) + L"  \u00B7  up to " + std::to_wstring(MaxHzAt(gRM, n.w, n.h)) + L" Hz" : std::wstring(); });
        float hb2 = (colW - 36 - 12) / 2;
        BT(6, cx + 18, 278, hb2, 30, L"MAX REFRESH RATE", ResMaxHz, 1);
        BT(6, cx + 18 + hb2 + 12, 278, hb2, 30, L"NATIVE RESOLUTION", ResNative);
        CD(6, c2, 150, colW, 168, L"HDR");
        LB(6, c2 + 18, 184, colW - 36, 24, L"", 1, []() {
            return std::wstring(HdrOn(gResMon) ? L"HDR is on" : (HdrSup(gResMon) ? L"HDR is off" : L"This screen doesn't support HDR")); });
        LB(6, c2 + 18, 212, colW - 36, 62, L"", 2, []() {
            return std::wstring(HdrOn(gResMon)
                ? L"Vitality adjusts automatically: gamma (Display page, screen matching) pauses on this screen while HDR is on. GPU vibrance and the color layer keep working."
                : L"Vitality detects HDR by itself. If you turn HDR on, gamma pauses on this screen while GPU vibrance and the color layer keep working."); });
        BT(6, c2 + 18, 278, colW - 36, 30, L"", ToggleHdr);
        IT.back().dyn = []() { return std::wstring(HdrOn(gResMon) ? L"TURN HDR OFF" : L"TURN HDR ON"); };
        IT.back().active = []() { return HdrSup(gResMon) || HdrOn(gResMon); };

        CD(6, cx, 332, 854, 280, L"RESOLUTION");
        { Item it = MK(T_WHEEL, 6, cx + 18, 368, 300, 228); it.arg = 0; IT.push_back(it); }
        { Item it = MK(T_WHEEL, 6, cx + 330, 368, 150, 228); it.arg = 1; IT.push_back(it); }
        const float x0 = cx + 498;
        BT(6, x0, 474, 338, 36, L"", WheelApply, 1);
        IT.back().dyn = []() {
            const WEnt* e = WSel(); int hz = WSelHz();
            if (!e) return std::wstring(L"NO MODES");
            if (e->w == gRCur.w && e->h == gRCur.h && hz == gRCur.hz) return std::wstring(L"THIS IS YOUR CURRENT MODE");
            return L"APPLY  " + std::to_wstring(e->w) + L" \u00D7 " + std::to_wstring(e->h) + L"  \u00B7  " + std::to_wstring(hz) + L" HZ"; };
        IT.back().active = []() { const WEnt* e = WSel(); return e && !(e->w == gRCur.w && e->h == gRCur.h && WSelHz() == gRCur.hz); };
        { Item it = MK(T_FIELD, 6, x0, 522, 74, 30); it.arg = 2; IT.push_back(it); }
        LB(6, x0 + 74, 522, 16, 30, L"\u00D7", 4);
        { Item it = MK(T_FIELD, 6, x0 + 90, 522, 74, 30); it.arg = 3; IT.push_back(it); }
        LB(6, x0 + 164, 522, 16, 30, L"@", 4);
        { Item it = MK(T_FIELD, 6, x0 + 180, 522, 60, 30); it.arg = 4; IT.push_back(it); }
        BT(6, x0 + 250, 522, 88, 30, L"", CustomAdd);
        IT.back().dyn = []() { const WEnt* e = WSel(); return std::wstring(gCustW.empty() && gCustH.empty() && e && e->custom ? L"REMOVE" : L"ADD"); };
        TG(6, x0, 562, 156, L"Stretch to fill", false, []() { return gResStretch ? 1 : 0; }, [](int v) { gResStretch = v != 0; SaveIni(); });
        TG(6, x0 + 176, 562, 162, L"All driver modes", false, []() { return gResRaw ? 1 : 0; }, [](int v) { gResRaw = v != 0; SaveIni(); gRebuild = true; });
    }
    // ---------- page 7: crosshair
    {
        const float lx = cx, rx2 = cx + 434;
        // library
        CD(7, lx, 150, 420, 462, L"LIBRARY");
        for (int k = 0; k < 9; k++) {
            int row = k < 5 ? 0 : 1, col = k < 5 ? k : k - 5;
            float bw = (420 - 36 - 16) / 5.f;
            BT(7, lx + 18 + col * (bw + 4), 182 + row * 28, bw, 24, XCAT[k], [k]() { gXCat = k; gXGPos = gXGTgt = 0.f; SaveIni(); Kick(); }, 2);
            IT.back().get = [k]() { return gXCat == k ? 1 : 0; };
            if (k == 8) IT.back().dyn = []() { return L"MINE \u00B7 " + std::to_wstring(gXMine.size()); };
        }
        { Item it = MK(T_XGAL, 7, lx + 14, 242, XGW, XGH); IT.push_back(it); }
        { Item it = MK(T_FIELD, 7, lx + 18, 568, 128, 28); it.arg = 5; IT.push_back(it); }
        BT(7, lx + 150, 568, 56, 28, L"SAVE", XSaveMine, 2);
        BT(7, lx + 210, 568, 58, 28, L"DELETE", XDelMine, 2);
        IT.back().active = []() { return gXSelMine >= 0 && gXSelMine < (int)gXMine.size(); };
        BT(7, lx + 272, 568, 56, 28, L"PASTE", XPasteCode, 2);
        BT(7, lx + 332, 568, 70, 28, L"SHARE", XCopyCode, 2); IT.back().get = []() { return 1; };

        // live preview
        CD(7, rx2, 150, 420, 214, L"LIVE PREVIEW");
        { Item it = MK(T_XPREV, 7, rx2 + 18, 178, 384, 140); IT.push_back(it); }
        TG(7, rx2 + 18, 324, 112, L"On screen", false, []() { return gXOn ? 1 : 0; },
           [](int v) { gXOn = v != 0; gXDirty = true; SetTimerZoom(); SaveIni(); ShowToast(L"CROSSHAIR", gXOn ? L"ON" : L"OFF", -1.f); });
        BT(7, rx2 + 134, 329, 60, 26, L"", []() { gXBg = (gXBg + 1) % 6; SaveIni(); Kick(); }, 2);
        IT.back().dyn = []() { static const wchar_t* n[6] = { L"DARK", L"LIGHT", L"SKY", L"FOREST", L"DESERT", L"GRID" }; return std::wstring(n[gXBg % 6]); };
        BT(7, rx2 + 198, 329, 46, 26, L"", []() { gXZoom = gXZoom == 1 ? 2 : (gXZoom == 2 ? 4 : 1); SaveIni(); Kick(); }, 2);
        IT.back().dyn = []() { return std::to_wstring(gXZoom) + L"X"; };
        BT(7, rx2 + 248, 329, 50, 26, L"RESET", XReset, 2);
        BT(7, rx2 + 302, 329, 100, 26, L"", []() { if (gXCursor) XCursorReset(); else { gXCursor = true; XCursorUpdate(); SaveIni(); ShowToast(L"CURSOR", L"Crosshair", -1.f); } }, 2);
        IT.back().dyn = []() { return std::wstring(gXCursor ? L"RESET CURSOR" : L"USE AS CURSOR"); };
        IT.back().get = []() { return gXCursor ? 1 : 0; };
        // part tiles
        CD(7, rx2, 378, 420, 234, L"CUSTOMIZE");
        for (int p = 0; p < 12; p++) { Item it = MK(T_XPART, 7, rx2 + 18 + (p % 3) * 129.3f, 410 + (p / 3) * 48.f, 125, 44); it.arg = p; IT.push_back(it); }
    }
    BuildPartPopups(PG_XPOP, 232, 436, 0);
    BuildPartPopups(PG_XPOPC, 8, CW - 16, 1);
    BuildColorPopup(PG_CPOP, RF{ 690, 316, 300, 372 });
    BuildColorPopup(PG_CPOPC, RF{ 40, 176, 300, 372 });
    // ---------- display-mode confirm panel
    BT(PG_RESC, RCX + 30, RCY + RCH - 60, 170, 34, L"CHANGE BACK", ResRevert);
    BT(PG_RESC, RCX + RCW - 30 - 170, RCY + RCH - 60, 170, 34, L"KEEP", ResKeep, 1);
    // ---------- page 4: profiles
    {
        CD(4, cx, 150, 400, 40 + 8 * 38 + 52, L"PROFILES");
        for (int i = 0; i < 8; i++) {
            Item it = MK(T_PROF, 4, cx + 14, 190 + i * 38.f, 372, 36); it.arg = i; it.click = [i]() { if (i < (int)P.size()) SelectProfile(i); }; IT.push_back(it);
        }
        float yb = 190 + 8 * 38 + 6;
        BT(4, cx + 14, yb, 118, 30, L"NEW", DoNew); BT(4, cx + 141, yb, 118, 30, L"DELETE", DoDelete); BT(4, cx + 268, yb, 118, 30, L"SAVE", DoSave, 1);
        float rx = cx + 430, rw = 854 - 430;
        CD(4, rx, 150, rw, 250, L"DETAILS");
        LB(4, rx + 18, 192, rw - 36, 16, L"PROFILE NAME", 2);
        gEditName = { rx + 18, 212, rw - 36, 30 };
        LB(4, rx + 18, 262, rw - 36, 16, L"GAME WINDOW TITLE CONTAINS", 2);
        gEditTitle = { rx + 18, 282, rw - 36, 30 };
        { Item it = MK(T_FIELD, 4, gEditName.x, gEditName.y, gEditName.w, gEditName.h); it.arg = 0; IT.push_back(it); }
        { Item it = MK(T_FIELD, 4, gEditTitle.x, gEditTitle.y, gEditTitle.w, gEditTitle.h); it.arg = 1; IT.push_back(it); }
        float bw = (rw - 36 - 24) / 3.f;
        BT(4, rx + 18, 336, bw, 30, L"RESET", DoReset);
        BT(4, rx + 18 + bw + 12, 336, bw, 30, L"SHARE", OpenShare, 1);
        BT(4, rx + 18 + 2 * (bw + 12), 336, bw, 30, L"IMPORT", OpenShare);
        LB(4, rx, 414, rw, 80, L"SHARE turns this preset into a code or a .vitality file anyone can import. You can also drop a .vitality file onto the window. Auto-switch (Settings > General) loads a profile when a window title contains the text above.", 2);
    }
    // ---------- settings panel
    {
        const wchar_t* tabs[6] = { L"KEYBINDS", L"GENERAL", L"APPEARANCE", L"ABOUT", L"GLASS", L"BACKDROP" };
        for (int i = 0; i < 6; i++) {
            Item it = MK(T_TAB, PG_SC, SPX + 30 + STAB_SLOT[i] * 120.f, SPY + 64, 110, 32); it.text = tabs[i]; it.arg = i;
            it.click = [i]() { if (gSetTab != i) { gSetTab = i; gTabClock = 0.f; if (gCap >= 0) { gCap = -1; RegAll(); } } Kick(); };
            IT.push_back(it);
        }
        BT(PG_SC, SPX + SPW - 30 - 110, SPY + 22, 110, 30, L"DONE", CloseSettings, 1);   // up in the header, clear of every tab's rows
        // keybinds
        for (int i = 0; i < NB; i++) {
            Item it = MK(T_KEY, PG_S0, SPX + 30 + (i / 6) * 420.f, SPY + 112 + (i % 6) * 38.f, 380, 34); it.arg = i;
            it.click = [i]() { gCap = i; UnregAll(); SetFocus(hWnd); Kick(); };
            IT.push_back(it);
        }
        LB(PG_S0, SPX + 30, SPY + 348, 780, 20, L"Click a key box, then press the new combo (Ctrl, Alt, Shift or Win plus a key, or an F-key alone). Esc cancels.", 2);
        BT(PG_S0, SPX + 30, SPY + SPH - 52, 160, 30, L"RESET KEYBINDS", []() {
            for (int i = 0; i < NB; i++) { BINDS[i].mod = DEF_MOD[i]; BINDS[i].vk = DEF_VK[i]; }
            gCap = -1; RegAll(); SaveIni(); Kick(); });
        // general
        float lx = SPX + 30, rx = SPX + 450, cw = 380;
        LB(PG_S1, lx, SPY + 108, cw, 22, L"Startup and tray", 1);
        TG(PG_S1, lx, SPY + 136, cw, L"Start with Windows", false, []() { return gStartup ? 1 : 0; }, [](int v) { gStartup = v != 0; SetStartup(gStartup); });
        IT.back().shown = []() { return gChannel != CH_STORE; };
        BT(PG_S1, lx, SPY + 138, cw, 30, L"START WITH WINDOWS...", []() { ShellExecuteW(nullptr, L"open", L"ms-settings:startupapps", nullptr, nullptr, SW_SHOWNORMAL); }, 1);
        IT.back().shown = []() { return gChannel == CH_STORE; };
        TG(PG_S1, lx, SPY + 172, cw, L"Start hidden in tray", false, []() { return gStartHidden ? 1 : 0; }, [](int v) { gStartHidden = v != 0; });
        TG(PG_S1, lx, SPY + 208, cw, L"Close button hides to tray", false, []() { return gCloseTray ? 1 : 0; }, [](int v) { gCloseTray = v != 0; });
        LB(PG_S1, lx, SPY + 252, cw, 22, L"Keeping your colors", 1);
        TG(PG_S1, lx, SPY + 280, cw, L"Keep re-applying (fixes fullscreen resets)", false, []() { return gKeep ? 1 : 0; }, [](int v) { gKeep = v != 0; });
        SL(PG_S1, lx, SPY + 316, cw, L"Re-apply interval", 1, 10, 2, false, []() { return gReapplyS; }, [](int v) { gReapplyS = v; }, [](int v) { return F(L"%d s", v); }, []() { return gKeep; });
        TG(PG_S1, lx, SPY + 364, cw, L"Auto-switch profile by window title", false, []() { return gAuto ? 1 : 0; }, [](int v) { gAuto = v != 0; });
        LB(PG_S1, rx, SPY + 108, cw, 22, L"Safety", 1);
        TG(PG_S1, rx, SPY + 136, cw, L"Restore screens if Vitality crashes", false, []() { return gGuardOn ? 1 : 0; },
           [](int v) { gGuardOn = v != 0; if (gGuardOn) GuardArm(); else GuardDisarm(); SaveIni(); });
        TG(PG_S1, rx, SPY + 172, cw, L"Hide pop-ups over fullscreen apps", false, []() { return gHideFS ? 1 : 0; }, [](int v) { gHideFS = v != 0; });
        LB(PG_S1, rx, SPY + 210, cw, 40, L"Closing Vitality always puts every screen back the way it was. Keep pop-ups hidden over fullscreen for anti-cheat games.", 2);
        LB(PG_S1, rx, SPY + 252, cw, 22, L"Advanced", 1);
        TG(PG_S1, rx, SPY + 280, cw, L"Screen matching (from Match screens)", false, []() { return gCalOn ? 1 : 0; }, [](int v) { gCalOn = v != 0; });
        TG(PG_S1, rx, SPY + 316, cw, L"Max ranges (unlock every slider)", false, []() { return gExt ? 1 : 0; }, [](int v) { gExt = v != 0; gRebuild = true; SaveIni(); });
        BT(PG_S1, rx, SPY + 356, 220, 30, L"UNLOCK FULL GAMMA", UnlockGamma);
        IT.back().shown = []() { return gChannel != CH_STORE; };
        BT(PG_S1, rx + 232, SPY + 356, cw - 232, 30, L"CRASH REPORTS", OpenCrashFolder);
        // appearance
        LB(PG_S2, lx, SPY + 108, cw, 22, L"Motion", 1);
        TG(PG_S2, lx, SPY + 134, cw, L"Animations", false, []() { return gAnim ? 1 : 0; }, [](int v) { gAnim = v != 0; });
        TG(PG_S2, lx, SPY + 170, cw, L"Smooth screen transitions", false, []() { return gSmooth ? 1 : 0; }, [](int v) { gSmooth = v != 0; });
        SL(PG_S2, lx, SPY + 206, cw, L"Transition speed", 1, 100, 55, false, []() { return gTransSpeed; }, [](int v) { gTransSpeed = v; }, [](int v) { return F(L"%d", v); }, []() { return gSmooth; });
        TG(PG_S2, lx, SPY + 256, cw, L"Floating orbs and particles", false, []() { return gAmbient ? 1 : 0; }, [](int v) { gAmbient = v != 0; });
        TG(PG_S2, lx, SPY + 292, cw, L"Cursor spotlight", false, []() { return gSpot ? 1 : 0; }, [](int v) { gSpot = v != 0; });
        TG(PG_S2, lx, SPY + 328, cw, L"Parallax depth", false, []() { return gParallax ? 1 : 0; }, [](int v) { gParallax = v != 0; });
        TG(PG_S2, lx, SPY + 364, cw, L"Live preview when hovering looks", false, []() { return gHoverPrev ? 1 : 0; }, [](int v) { gHoverPrev = v != 0; });
        LB(PG_S2, rx, SPY + 108, cw, 22, L"Look", 1);
        SL(PG_S2, rx, SPY + 134, cw, L"Glow intensity", 0, 100, 70, false, []() { return gGlow; }, [](int v) { gGlow = v; }, [](int v) { return F(L"%d%%", v); });
        TG(PG_S2, rx, SPY + 184, cw, L"Change pop-ups (OSD)", false, []() { return gToasts ? 1 : 0; }, [](int v) { gToasts = v != 0; });
        LB(PG_S2, rx, SPY + 226, cw, 22, L"Text", 1);
        { Item it = MK(T_FONTGAL, PG_S2, rx, SPY + 252, cw, 126); IT.push_back(it); }
        SL(PG_S2, rx, SPY + 388, cw, L"Text size", 80, 135, 100, false, []() { return gTextPct; }, [](int v) { if (v != gTextPct) { gTextPct = v; gTextReset = true; SaveIni(); Kick(); } }, [](int v) { return F(L"%d%%", v); });
        // about: version and updates
        LB(PG_S3, lx, SPY + 114, cw, 32, L"", 5, []() { return std::wstring(L"Vitality ") + APP_VER; });
        LB(PG_S3, lx, SPY + 150, cw, 18, L"by slep  \u00B7  made with Claude  \u00B7  MIT license", 2);
        LB(PG_S3, lx, SPY + 184, cw, 24, L"", 1, []() { return UpdText(); });
        IT.back().shown = []() { return SelfUpdates(); };
        TG(PG_S3, lx, SPY + 216, cw, L"Check for updates automatically", false, []() { return gUpdAuto ? 1 : 0; }, [](int v) { gUpdAuto = v != 0; SaveIni(); });
        IT.back().shown = []() { return SelfUpdates(); };
        BT(PG_S3, lx, SPY + 262, 140, 30, L"CHECK NOW", []() { StartUpdateCheck(true); });
        IT.back().shown = []() { return SelfUpdates(); };
        BT(PG_S3, lx + 152, SPY + 262, 228, 30, L"", OpenUpdatePage, 1);
        IT.back().dyn = []() { return gUpdState == 2 ? L"DOWNLOAD " + gUpdTag : std::wstring(L"OPEN RELEASES PAGE"); };
        IT.back().shown = []() { return SelfUpdates(); };
        LB(PG_S3, lx, SPY + 304, cw, 44, L"The check only asks GitHub for the newest version number. Nothing about you or your PC is sent.", 2);
        IT.back().r.h = 40; IT.back().shown = []() { return SelfUpdates(); };
        LB(PG_S3, lx, SPY + 184, cw, 44, L"", 2, []() { return gChannel == CH_STEAM ? std::wstring(L"Updates arrive automatically through Steam.") : std::wstring(L"Updates arrive automatically through the Microsoft Store."); });
        IT.back().r.h = 40; IT.back().shown = []() { return !SelfUpdates(); };
        LB(PG_S3, rx, SPY + 114, cw, 32, L"Found a problem?", 5);
        LB(PG_S3, rx, SPY + 150, cw, 44, L"Something broken, looking wrong or crashing? Report it on GitHub and it gets fixed.", 2);
        IT.back().r.h = 40;
        BT(PG_S3, rx, SPY + 204, 180, 30, L"REPORT A BUG", OpenBugReport, 1);
        BT(PG_S3, rx + 192, SPY + 204, cw - 192, 30, L"CRASH REPORTS", OpenCrashFolder);
        LB(PG_S3, rx, SPY + 246, cw, 44, L"If Vitality closed by itself, attach the newest file from CRASH REPORTS. It shows exactly where it broke.", 2);
        IT.back().r.h = 40;
        // glass tab: glass is the only look, so this is where all of it is tuned
        LB(PG_S4, lx, SPY + 108, cw, 22, L"Glass", 1);
        {
            static const wchar_t* gl[4] = { L"CLEAR", L"REGULAR", L"THICK", L"TINTED" };
            float bw = (cw - 18) / 4;
            for (int k = 0; k < 4; k++) {
                BT(PG_S4, lx + k * (bw + 6), SPY + 132, bw, 26, gl[k], [k]() { gGlassLook = k; SaveIni(); Kick(); }, 2);
                IT.back().get = [k]() { return gGlassLook == k ? 1 : 0; };
            }
        }
        {   // what shows behind the glass: a backdrop (full liquid glass), or your desktop
            static const wchar_t* bn[3] = { L"BACKDROP", L"BLURRED", L"SEE-THROUGH" };
            static const int md[3] = { 3, 2, 0 };
            float bw = (cw - 12) / 3;
            for (int k = 0; k < 3; k++) {
                int mode = md[k];
                BT(PG_S4, lx + k * (bw + 6), SPY + 164, bw, 26, bn[k], [mode]() { gGlassBlur = mode; ApplyBackdrop(); SaveIni(); Kick(); }, 2);
                IT.back().get = [mode]() { return gGlassBlur == mode ? 1 : 0; };
            }
        }
        auto pct = [](int v) { return v == 0 ? std::wstring(L"Flat") : F(L"%d%%", v); };
        auto bdOn = []() { return gGlassBlur == 3; };
        SL(PG_S4, lx, SPY + 198, cw, L"Panel refraction", 0, 500, 100, false, []() { return gGlassRefr; }, [](int v) { gGlassRefr = v; SaveIni(); Kick(); }, pct, bdOn);
        SL(PG_S4, lx, SPY + 241, cw, L"Control refraction", 0, 500, 100, false, []() { return gCtlRefr; }, [](int v) { gCtlRefr = v; SaveIni(); Kick(); }, pct, bdOn);
        SL(PG_S4, lx, SPY + 284, cw, L"Frost (blur)", 0, 100, 25, false, []() { return gGlassFrost; }, [](int v) { gGlassFrost = v; SaveIni(); Kick(); }, [](int v) { return F(L"%d%%", v); });
        SL(PG_S4, lx, SPY + 327, cw, L"Panels see-through", 0, 100, 45, false, []() { return gGlassPanel; }, [](int v) { gGlassPanel = v; SaveIni(); Kick(); }, [](int v) { return F(L"%d%%", v); });
        SL(PG_S4, lx, SPY + 370, cw, L"See-through", 0, 100, 60, false, []() { return gGlassAmt; }, [](int v) { gGlassAmt = v; SaveIni(); Kick(); }, [](int v) { return F(L"%d%%", v); });
        BT(PG_S4, lx, SPY + 418, cw, 28, L"CHOOSE BACKDROP", []() { gSetTab = 5; gTabClock = 0.f; Kick(); }, 1);
        IT.back().shown = []() { return gGlassBlur == 3; };
        SL(PG_S4, rx, SPY + 108, cw, L"Grain", 0, 100, 20, false, []() { return gGlassGrain; }, [](int v) { gGlassGrain = v; SaveIni(); Kick(); }, [](int v) { return F(L"%d%%", v); });
        { Item it = MK(T_XSWR, PG_S4, rx, SPY + 156, cw, 40); it.arg = 1000; it.text = L"Tint\nColor and strength of the glass"; it.click = []() { CPOpen(1000); }; IT.push_back(it); }
        TG(PG_S4, rx, SPY + 204, cw, L"Edge light\nA light that travels around the window", false, []() { return gGlassEdge ? 1 : 0; }, [](int v) { gGlassEdge = v != 0; SaveIni(); Kick(); });
        IT.back().r.h = 40;
        LB(PG_S4, rx, SPY + 256, cw, 22, L"Cursor lens", 1);
        TG(PG_S4, rx, SPY + 280, cw, L"Cursor lens\nLiquid glass around your mouse", false, []() { return gLensOn ? 1 : 0; }, [](int v) { gLensOn = v != 0; SaveIni(); Kick(); });
        IT.back().r.h = 40;
        SL(PG_S4, rx, SPY + 326, cw, L"Lens size", 50, 320, 120, false, []() { return gLensSize; }, [](int v) { gLensSize = v; SaveIni(); Kick(); }, [](int v) { return F(L"%d", v); }, []() { return gLensOn; });
        SL(PG_S4, rx, SPY + 372, cw, L"Lens refraction", 0, 500, 100, false, []() { return gLensRefr; }, [](int v) { gLensRefr = v; SaveIni(); Kick(); }, pct, []() { return gLensOn; });
        // backdrop tab
        {
            float bw = (SPW - 60 - (NBC - 1) * 6) / (float)NBC;
            for (int k = 0; k < NBC; k++) {
                BT(PG_S5, SPX + 30 + k * (bw + 6), SPY + 108, bw, 28, BCN[k], [k]() { gBgCat = k; gBgScr = gBgScrT = 0.f; Kick(); }, 2);
                IT.back().get = [k]() { return gBgCat == k ? 1 : 0; };
            }
        }
        { Item it = MK(T_BGGAL, PG_S5, SPX + 30, SPY + 146, SPW - 60, 250); IT.push_back(it); }
        BT(PG_S5, SPX + 30, SPY + 408, 230, 30, L"ADD PICTURES OR VIDEOS", []() { BgPickFile(); }, 1);
        BT(PG_S5, SPX + 268, SPY + 408, 90, 30, L"REMOVE", []() {           // takes the one in use off your list
            for (size_t i = 0; i < gBgFiles.size(); i++) if (_wcsicmp(gBgFiles[i].c_str(), gBgFile.c_str()) == 0) { BgCustomRemove((int)i); return; }
            BgClearFile();
        });
        IT.back().shown = []() { return gBgKind != 0 && gBgSel == 0; };
        TG(PG_S5, SPX + 372, SPY + 406, 300, L"Animated backdrop", false, []() { return gBgAnim ? 1 : 0; }, [](int v) { gBgAnim = v != 0; SaveIni(); Kick(); });
    }
    // ---------- compact mode: header, tab bar, home tab
    {
        const int PC = PG_COMPACT; const float iw = CW - 60;
        { Item it = MK(T_ICON, PC, CW - 122, 11, 34, 34); it.arg = 6; it.click = []() { ToggleCompact(); }; IT.push_back(it); }
        { Item it = MK(T_ICON, PC, CW - 84, 11, 34, 34);  it.arg = 1; it.click = []() { ShowWindow(hWnd, SW_MINIMIZE); }; IT.push_back(it); }
        { Item it = MK(T_ICON, PC, CW - 46, 11, 34, 34);  it.arg = 2; it.click = []() { if (gCloseTray) { gShowTarget = 0; Kick(); } else Quit(); }; IT.push_back(it); }
        for (int t = 0; t < 9; t++) { Item it = MK(T_CTAB, PC, 14 + CSLOT[t] * CTW, 62, CTW, 38); it.arg = t; it.click = [t]() { gCTab = t; Kick(); }; IT.push_back(it); }
        auto sh = []() { return fabsf(gCTabSp.x) < CW * 1.02f; };
        float y = CTOP + 50;
        LB(PC, 18, CTOP + 8, CW - 36, 34, L"Home", 5); IT.back().shown = sh;
        BT(PC, 18, y, 30, 30, L"<", []() { SelectProfile(cur - 1); }); IT.back().shown = sh;
        LB(PC, 52, y, CW - 104, 30, L"", 4, []() { return P[cur].name; }); IT.back().shown = sh;
        BT(PC, CW - 48, y, 30, 30, L">", []() { SelectProfile(cur + 1); }); IT.back().shown = sh;
        y += 44;
        TG(PC, 18, y, CW - 36, L"Effects", false, []() { return gEnabled ? 1 : 0; }, [](int v) { gEnabled = v != 0; }); IT.back().shown = sh;
        y += 48;
        CD(PC, 12, y, CW - 24, 186, L"ADJUST");
        SLA(PC, 30, y + 36, iw, L"Intensity", 0, 100, 0, 200, 100, false, []() { return gIntensity; }, [](int v) { gIntensity = v; }, [](int v) { return F(L"%d%%", v); }); IT.back().shown = sh;
        SL(PC, 30, y + 82, iw, L"GPU vibrance", 0, 100, 0, true, []() { return WVibGet(); }, [](int v) { WVibSet(v); },
           [](int) { int d = FirstActiveGpu(); return d >= 0 ? VibText(d, VibLevel(d)) : std::wstring(L"N/A"); }, []() { return FirstActiveGpu() >= 0; }); IT.back().shown = sh;
        SLA(PC, 30, y + 128, iw, L"Saturation", 0, 300, 0, 1000, 100, true, []() { return P[cur].m[0]; }, [](int v) { if (gMagOk) { P[cur].m[0] = v; P[cur].magOn = 1; } },
           [](int v) { return P[cur].magOn ? F(L"%d%%", v) : std::wstring(L"OFF"); }, []() { return (bool)gMagOk; }); IT.back().shown = sh;
        y += 200;
        CD(PC, 12, y, CW - 24, 74, L"SCREENS");
        for (int i = 0; i < (int)MON.size() && i < 5; i++) {
            Item it = MK(T_MONCHIP, PC, 30 + i * 64.f, y + 33, 56, 28); it.arg = i;
            it.click = [i]() { gMonMask ^= 1u << (MON[i].num & 31); SaveIni(); Kick(); };
            it.shown = sh; IT.push_back(it);
        }
        y += 88;
        CD(PC, 12, y, CW - 24, 40 + ((NLOOKS + 4) / 4) * 54.f, L"LOOKS");
        float chw = (CW - 24 - 36 - 24) / 4.f;
        for (int i = 0; i < NLOOKS + 1; i++) {
            Item it = MK(T_LOOKCHIP, PC, 30 + (i % 4) * (chw + 8), y + 36 + (i / 4) * 54.f, chw, 46); it.arg = i;
            if (i < NLOOKS) it.click = [i]() { PushUndo(false); ApplyLookTo(P[cur], LOOKS[i]); gPreviewLook = -1; ShowToast(L"LOOK APPLIED", LOOKS[i].name, -1.f); Kick(); };
            else it.click = DoReset;
            it.shown = sh; IT.push_back(it);
        }
        y += 54 + ((NLOOKS + 4) / 4) * 54.f;
        gCMax[0] = std::max(0.f, y - (CH - 56) + 10);
    }
    // ---------- match-screens wizard
    {
        const int PWZ = PG_WIZ;
        for (int i = 0; i < (int)MON.size() && i < 6; i++) {
            Item it = MK(T_WIZMON, PWZ, WZX + 30 + i * 128.f, WZY + 132, 118, 60); it.arg = i;
            it.click = [i]() {
                if (gWizStep == 0) { gWizRef = i; if (gWizTgt == i) gWizTgt = -1; WizPickTarget(); }
                else if (i != gWizRef || MON.size() == 1) gWizTgt = i;
                gPatchDirty = true; Kick(); };
            IT.push_back(it);
        }
        const int stepOf[NCAL] = { 1, 1, 2, 2, 3 };
        const int rowOf[NCAL]  = { 0, 1, 0, 1, 0 };
        for (int k = 0; k < NCAL; k++) {
            SLA(PWZ, WZX + 30, WZY + 240 + rowOf[k] * 56.f, 400, CALN[k], CMIN[k], CMAX[k], CXMIN[k], CXMAX[k], CDEF[k], false,
               [k]() { return gWizTgt >= 0 && gWizTgt < MAXMON ? gCal[gWizTgt][k] : CDEF[k]; },
               [k](int v) { if (gWizTgt >= 0 && gWizTgt < MAXMON) gCal[gWizTgt][k] = v; },
               [k](int v) {
                   if (k == 0) return v == 0 ? std::wstring(L"Neutral") : (v > 0 ? L"Warmer +" + std::to_wstring(v) : L"Cooler " + std::to_wstring(v));
                   if (k == 1) return v == 0 ? std::wstring(L"Neutral") : (v > 0 ? L"Pink +" + std::to_wstring(v) : L"Green " + std::to_wstring(v));
                   if (k == 4) return SignedF(v);
                   return F(L"%d%%", v); });
            IT.back().smask = 1 << stepOf[k];
        }
        BT(PWZ, WZX + 30, WZY + WZH - 54, 110, 32, L"CANCEL", []() { CloseWizard(false); }); IT.back().smask = 1 << 0;
        BT(PWZ, WZX + 30, WZY + WZH - 54, 110, 32, L"BACK", []() { WizGo(-1); });          IT.back().smask = 0x1E;
        BT(PWZ, WZX + 152, WZY + WZH - 54, 150, 32, L"RESET SCREEN", []() { if (gWizTgt >= 0 && gWizTgt < MAXMON) for (int k = 0; k < NCAL; k++) gCal[gWizTgt][k] = CDEF[k]; Kick(); });
        IT.back().smask = 0x0E;
        BT(PWZ, WZX + WZW - 30 - 130, WZY + WZH - 54, 130, 32, L"NEXT", []() { WizGo(1); }, 1); IT.back().smask = 0x0F;
        BT(PWZ, WZX + WZW - 30 - 130, WZY + WZH - 54, 130, 32, L"FINISH", []() { CloseWizard(true); }, 1); IT.back().smask = 1 << 4;
        TG(PWZ, WZX + 30, WZY + 240, 400, L"Screen matching on", false, []() { return gCalOn ? 1 : 0; }, [](int v) { gCalOn = v != 0; }); IT.back().smask = 1 << 4;
        BT(PWZ, WZX + 30, WZY + 292, 190, 32, L"RESET ALL SCREENS", []() { CalResetAll(); Kick(); }); IT.back().smask = 1 << 4;
    }
    // ---------- best colors tuner
    {
        const int PT = PG_TUN; const float y0 = 222, sp = 48;
        auto tsl = [&](int step, float y, const wchar_t* lab, int k, std::function<std::wstring(int)> f, const wchar_t* tip, bool adv) {
            SL(PT, TIX, y, TIW, lab, TUMIN[k], TUMAX[k], TUDEF[k], false, [k]() { return TunV(k); }, [k](int v) { TunV(k) = v; Kick(); }, f);
            IT.back().smask = 1 << step; IT.back().tip = tip;
            if (adv) IT.back().shown = []() { return gTunAdv; };
        };
        auto pct = [](int v) { return F(L"%d%%", v); };
        auto sg = [](int v) { return v == 0 ? std::wstring(L"0") : SignedF(v); };
        auto gam = [](int v) { return v == 100 ? std::wstring(L"Neutral") : (v > 100 ? L"Lighter +" + std::to_wstring(v - 100) : L"Darker " + std::to_wstring(v - 100)); };
        // 0 start
        BT(PT, TIX, TCY + TCH - 112, TIW, 40, L"AUTO TUNE ALL SCREENS", []() { TunAutoAll(); gTunStep = 7; gTunStepT = 0.f; Kick(); }, 1);
        IT.back().smask = 1 << 0; IT.back().tip = L"One click. Every screen gets its own fix from what it reports about itself, and a Best Colors profile is made and selected so you can see the result on the Display and Color pages.";
        // 1 dark parts
        tsl(1, y0, L"Dark level", TU_BLKALL, sg, L"Raises or lowers the deepest blacks. Aim for square 2 barely visible and square 1 gone.", false);
        tsl(1, y0 + sp, L"Shadow detail", TU_SHADOW, sg, L"Brings out detail in dark areas without making black look gray.", false);
        tsl(1, y0 + sp * 2 + 14, L"Red dark level", TU_BLK + 0, sg, L"Dark level for red only. Use it if dark areas look reddish or the red squares are easier or harder to see.", true);
        tsl(1, y0 + sp * 3 + 14, L"Green dark level", TU_BLK + 1, sg, L"Dark level for green only.", true);
        tsl(1, y0 + sp * 4 + 14, L"Blue dark level", TU_BLK + 2, sg, L"Dark level for blue only.", true);
        // 2 bright parts
        tsl(2, y0, L"Bright level", TU_WHTALL, pct, L"How bright pure white is. Lower it if bright squares melt into the white.", false);
        tsl(2, y0 + sp, L"Highlight recovery", TU_HIGH, pct, L"Gently compresses the very brightest tones so detail there comes back.", false);
        tsl(2, y0 + sp * 2 + 14, L"Red bright level", TU_WHT + 0, pct, L"White strength for red only. Lower it if whites look pinkish.", true);
        tsl(2, y0 + sp * 3 + 14, L"Green bright level", TU_WHT + 1, pct, L"White strength for green only. Lower it if whites look greenish.", true);
        tsl(2, y0 + sp * 4 + 14, L"Blue bright level", TU_WHT + 2, pct, L"White strength for blue only. Lower it if whites look bluish.", true);
        // 3 midtones
        tsl(3, y0, L"Midtones", TU_GAMALL, gam, L"How light the in-between tones are (gamma). Slide until the middle square disappears into its stripes.", false);
        tsl(3, y0 + sp + 14, L"Red midtones", TU_GAM + 0, gam, L"Midtones for red only, using the red box.", true);
        tsl(3, y0 + sp * 2 + 14, L"Green midtones", TU_GAM + 1, gam, L"Midtones for green only, using the green box.", true);
        tsl(3, y0 + sp * 3 + 14, L"Blue midtones", TU_GAM + 2, gam, L"Midtones for blue only, using the blue box.", true);
        // 4 tints
        {
            static const wchar_t* ln[6] = { L"ALL", L"10%", L"30%", L"50%", L"70%", L"90%" };
            float bw = (TIW - 25) / 6.f;
            for (int k = 0; k < 6; k++) {
                BT(PT, TIX + k * (bw + 5), y0, bw, 30, ln[k], [k]() { gTunLvl = k; Kick(); }, 2);
                IT.back().get = [k]() { return gTunLvl == k ? 1 : 0; }; IT.back().smask = 1 << 4;
                IT.back().shown = []() { return gTunAdv; };
                IT.back().tip = k == 0 ? L"Fix the tint of every gray at once." : L"Fix the tint of just this brightness of gray. Monitors are often tinted at one brightness and fine at another.";
            }
            Item it = MK(T_TUNPAD, PT, TIX + (TIW - 236) / 2, y0 + 46, 236, 236); it.smask = 1 << 4;
            it.tip = L"Drag the dot away from the tint you see. Grays look blue? Drag toward warmer. Greenish? Drag toward pink."; IT.push_back(it);
        }
        // 5 colors
        {
            static const wchar_t* cn[6] = { L"RED", L"YLW", L"GRN", L"CYN", L"BLU", L"MAG" };
            static const wchar_t* cf[6] = { L"red", L"yellow", L"green", L"cyan", L"blue", L"magenta" };
            float bw = (TIW - 25) / 6.f;
            for (int k = 0; k < 6; k++) {
                BT(PT, TIX + k * (bw + 5), y0, bw, 30, cn[k], [k]() { gTunCol = k; Kick(); }, 2);
                IT.back().get = [k]() { return gTunCol == k ? 1 : 0; }; IT.back().smask = 1 << 5;
                IT.back().tip = std::wstring(L"Adjust ") + cf[k] + L". The sliders below change only this color (and nudge its neighbors a little).";
            }
            static const wchar_t* pn[3] = { L"Shade", L"Richness", L"Brightness" };
            static const wchar_t* pt[3] = { L"Shifts this color toward its neighbor, like making red more orange or more pink.", L"How strong this color is. Lower it if it looks cartoonish, raise it if dull.", L"How light or dark this color looks." };
            for (int q = 0; q < 3; q++) {
                SL(PT, TIX, y0 + 44 + q * sp, TIW, pn[q], -100, 100, 0, false,
                   [q]() { return TunV(TU_COL + gTunCol * 3 + q); }, [q](int v) { TunV(TU_COL + gTunCol * 3 + q) = v; Kick(); },
                   [q](int v) {
                       if (v == 0) return std::wstring(L"Neutral");
                       if (q == 0) { static const wchar_t* tw[6][2] = { { L"pinker", L"more orange" }, { L"more orange", L"more green" }, { L"more yellow", L"more teal" },
                                                                        { L"greener", L"bluer" }, { L"more cyan", L"more purple" }, { L"more purple", L"redder" } };
                                     return std::wstring(tw[gTunCol][v > 0 ? 1 : 0]) + L" " + std::to_wstring(abs(v)); }
                       return SignedF(v); });
                IT.back().smask = 1 << 5; IT.back().tip = pt[q];
            }
            tsl(5, y0 + 44 + sp * 3 + 16, L"All colors richness", TU_SAT, pct, L"How colorful everything is. 100% is unchanged.", false);
            tsl(5, y0 + 44 + sp * 4 + 16, L"Calm wide-color screen", TU_GAMUT, [](int v) { return v == 0 ? std::wstring(L"Off") : F(L"%d%%", v); },
                L"Wide-color monitors make normal colors look too strong (orange skin, neon grass). This maps them back to normal.", false);
            IT.back().shown = []() { return MonEdid(TunM()).ok; };
        }
        // 6 favorites
        BT(PT, TIX, y0 + 44, (TIW - 12) / 2, 84, L"A", []() { AbShow(0); }, 2); IT.back().get = []() { return gAbShow == 0 ? 1 : 0; };
        IT.back().smask = 1 << 6; IT.back().shown = []() { return !gAbDone; }; IT.back().tip = L"Show option A on the picture.";
        BT(PT, TIX + (TIW - 12) / 2 + 12, y0 + 44, (TIW - 12) / 2, 84, L"B", []() { AbShow(1); }, 2); IT.back().get = []() { return gAbShow == 1 ? 1 : 0; };
        IT.back().smask = 1 << 6; IT.back().shown = []() { return !gAbDone; }; IT.back().tip = L"Show option B on the picture.";
        BT(PT, TIX, y0 + 142, TIW, 36, L"KEEP THIS ONE", []() { AbKeep(); }, 1);
        IT.back().smask = 1 << 6; IT.back().shown = []() { return !gAbDone && gAbShow >= 0; }; IT.back().tip = L"Keep the option you're looking at. The next pick gets finer.";
        BT(PT, TIX, y0 + 190, TIW, 30, L"SKIP", []() { gAbShow = -1; AbApply(gAbCenter); if (gAbDim < 2) AbBegin(gAbDim + 1); else gAbDone = true; Kick(); });
        IT.back().smask = 1 << 6; IT.back().shown = []() { return !gAbDone; }; IT.back().tip = L"Can't tell the difference? Skip to the next kind of pick.";
        // 7 done
        TG(PT, TIX, y0, TIW, L"Best colors on\nScreen fixes under every profile", false, []() { return gTuneOn ? 1 : 0; }, [](int v) { gTuneOn = v != 0; Kick(); });
        IT.back().r.h = 40; IT.back().smask = 1 << 7; IT.back().tip = L"Turns the per-screen fixes on or off. Your profiles still work either way.";
        TG(PT, TIX, y0 + 54, TIW, L"Show before\nEverything off, to compare", false, []() { return gTunBefore ? 1 : 0; }, [](int v) { gTunBefore = v != 0; Kick(); });
        IT.back().r.h = 40; IT.back().smask = 1 << 7; IT.back().tip = L"Shows your screen with no fixes and no profile, so you can compare.";
        BT(PT, TIX, y0 + 116, TIW, 32, L"AUTO TUNE ALL SCREENS AGAIN", []() { TunAutoAll(); }); IT.back().smask = 1 << 7;
        IT.back().tip = L"Throws away the fixes and runs the one-click tune on every screen again.";
        // more control (steps 1-4)
        TG(PT, TIX, TCY + TCH - 104, TIW, L"More control\nRed, green and blue separately", false, []() { return gTunAdv ? 1 : 0; }, [](int v) { gTunAdv = v != 0; if (!gTunAdv) gTunLvl = 0; Kick(); });
        IT.back().r.h = 40; IT.back().smask = 0x1E; IT.back().tip = L"Shows extra sliders for each color and each gray level. Leave it off for the simple version.";
        // footer
        float fy = TCY + TCH - 52, fw = (TIW - 16) / 3;
        BT(PT, TIX, fy, fw, 32, L"CANCEL", []() { CloseTuner(false); }); IT.back().smask = 1 << 0; IT.back().tip = L"Close without changing anything.";
        BT(PT, TIX, fy, fw, 32, L"BACK", []() { TunGo(-1); }); IT.back().smask = 0xFE;
        BT(PT, TIX + fw + 8, fy, fw, 32, L"RESET", []() { TunResetStep(); }); IT.back().smask = 0xFE; IT.back().tip = L"Undo everything on this step.";
        BT(PT, TIX + (fw + 8) * 2, fy, fw, 32, L"GUIDED", []() { TunGo(1); }, 1); IT.back().smask = 1 << 0; IT.back().tip = L"Tune this screen by eye, step by step. About two minutes.";
        BT(PT, TIX + (fw + 8) * 2, fy, fw, 32, L"NEXT", []() { TunGo(1); }, 1); IT.back().smask = 0x7E;
        BT(PT, TIX + (fw + 8) * 2, fy, fw, 32, L"SAVE", []() { CloseTuner(true); }, 1); IT.back().smask = 1 << 7; IT.back().tip = L"Keep everything and close.";
    }
    // ---------- share panel
    BT(PG_UPD, SHX + 40, SHY + SHH - 80, 200, 36, L"UPDATE NOW", []() { if (gUpdDl == 2) UpdRestart(); else UpdStart(); }, 1);
    IT.back().dyn = []() { return gUpdDl == 1 ? std::wstring(L"DOWNLOADING...") : gUpdDl == 2 ? std::wstring(L"RESTART NOW") : gUpdDl == 3 ? std::wstring(L"TRY AGAIN") : std::wstring(L"UPDATE NOW"); };
    BT(PG_UPD, SHX + 252, SHY + SHH - 80, 130, 36, L"LATER", []() { if (gUpdDl != 1) { gUpdAsk = false; Kick(); } });
    BT(PG_UPD, SHX + 394, SHY + SHH - 80, 266, 36, L"SKIP THIS VERSION", []() { if (gUpdDl != 1) { gUpdSkip = gUpdTag; gUpdAsk = false; SaveIni(); Kick(); } });
    IT.back().dyn = []() { return gUpdDl == 3 ? std::wstring(L"OPEN RELEASES PAGE") : std::wstring(L"SKIP THIS VERSION"); };
    IT.back().click = []() { if (gUpdDl == 3) { OpenUpdatePage(); gUpdAsk = false; Kick(); } else if (gUpdDl != 1) { gUpdSkip = gUpdTag; gUpdAsk = false; SaveIni(); Kick(); } };
    BT(PG_SHARE, SHX + 30, SHY + 196, 150, 32, L"COPY CODE", CopyCode, 1);
    BT(PG_SHARE, SHX + 192, SHY + 196, 150, 32, L"SAVE FILE", SaveFileDlg);
    BT(PG_SHARE, SHX + 30, SHY + 296, 150, 32, L"PASTE CODE", []() { PasteCode(); CloseShare(); });
    BT(PG_SHARE, SHX + 192, SHY + 296, 150, 32, L"OPEN FILE", []() { OpenFileDlg(); CloseShare(); });
    BT(PG_SHARE, SHX + SHW - 30 - 120, SHY + SHH - 52, 120, 30, L"DONE", CloseShare);
    BuildCompactTabs();
    AssignCards();
    gCardHov.assign(CARDS.size(), 0.f);
}

// ================================================================== drawing
static const int SW_COL[15][3] = {
    { 220, 50, 50 }, { 240, 140, 40 }, { 240, 220, 60 }, { 60, 190, 80 }, { 50, 200, 210 }, { 60, 100, 230 }, { 150, 80, 220 }, { 240, 120, 170 }, { 224, 172, 140 },
    { 30, 30, 30 }, { 80, 80, 80 }, { 130, 130, 130 }, { 180, 180, 180 }, { 225, 225, 225 }, { 255, 255, 255 } };
static void DrawSwatchesF(float x, float y, float w, float h, const float* g, const float* m, bool useMag, float gap) {
    MAGFX fx; BuildMatF(m, fx);
    float sw = (w - gap * 14) / 15.f;
    for (int i = 0; i < 15; i++) {
        float sx = x + i * (sw + gap);
        int o[3]; PreviewRGBF(g, useMag, fx, SW_COL[i][0], SW_COL[i][1], SW_COL[i][2], o);
        FillRR(sx, y, sw, h * 0.28f, 3, Cc(SW_COL[i][0], SW_COL[i][1], SW_COL[i][2], 0.85f));
        FillRR(sx, y + h * 0.28f + 3, sw, h * 0.72f - 3, 4, Cc(o[0], o[1], o[2]));
    }
}
static void HsvRGB(float h, int out[3]) {
    float r = Clamp01(fabsf(fmodf(h * 6.f, 6.f) - 3.f) - 1.f), g = Clamp01(2.f - fabsf(fmodf(h * 6.f, 6.f) - 2.f)), b = Clamp01(2.f - fabsf(fmodf(h * 6.f, 6.f) - 4.f));
    out[0] = (int)(r * 255); out[1] = (int)(g * 255); out[2] = (int)(b * 255);
}
static bool ItemVisible(const Item& it) { return !(it.t == T_PROF && it.arg >= (int)P.size()) && !(it.shown && !it.shown()); }

static void ChevronIcon(float cx, float cy, bool left, const D2D1_COLOR_F& c) {
    float s = left ? 1.f : -1.f;
    Line(cx + 2.5f * s, cy - 5, cx - 2.5f * s, cy, c, 1.6f);
    Line(cx - 2.5f * s, cy, cx + 2.5f * s, cy + 5, c, 1.6f);
}
static void Spotlight(float x, float y, float w, float h, float r) {
    if (!gSpot || gMX < 0) return;
    float dx = std::max(std::max(x - gMX, 0.f), gMX - (x + w)), dy = std::max(std::max(y - gMY, 0.f), gMY - (y + h));
    float d = sqrtf(dx * dx + dy * dy); if (d > 160.f) return;
    float k = (1.f - d / 160.f) * gA;
    if (!C->rad) return;
    C->rad->SetCenter(D2D1::Point2F(gMX, gMY)); C->rad->SetGradientOriginOffset(D2D1::Point2F(0, 0));
    C->rad->SetRadiusX(240); C->rad->SetRadiusY(240);
    C->rad->SetOpacity(0.05f * k);
    C->rt->FillRoundedRectangle(D2D1::RoundedRect(Rc(x, y, w, h), r, r), C->rad);
    C->rad->SetOpacity(0.55f * k);
    C->rt->DrawRoundedRectangle(D2D1::RoundedRect(Rc(x + 0.5f, y + 0.5f, w - 1, h - 1), r, r), C->rad, 1.f);
}

static ID2D1Bitmap* gGrainBmp = nullptr; static ID2D1BitmapBrush* gGrainBr = nullptr; static void* gGrainRT = nullptr;
static void DrawGrain(float w, float h, float op) {
    ID2D1RenderTarget* rt = C->rt;
    if (gGrainRT != RtTok(rt)) { SafeRelease(gGrainBr); SafeRelease(gGrainBmp); gGrainRT = RtTok(rt); }
    if (!gGrainBmp) {
        std::vector<UINT32> px(160 * 160); unsigned sd = 12345u;
        for (auto& p : px) { sd = sd * 1664525u + 1013904223u; UINT32 a = (sd >> 18) & 63, c = (sd >> 30) ? a : 0; p = (a << 24) | (c << 16) | (c << 8) | c; }
        rt->CreateBitmap(D2D1::SizeU(160, 160), px.data(), 160 * 4, D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED)), &gGrainBmp);
        if (gGrainBmp) rt->CreateBitmapBrush(gGrainBmp, D2D1::BitmapBrushProperties(D2D1_EXTEND_MODE_WRAP, D2D1_EXTEND_MODE_WRAP, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR), &gGrainBr);
    }
    if (!gGrainBr) return;
    gGrainBr->SetOpacity(op);
    rt->FillRectangle(D2D1::RectF(0, 0, w, h), gGrainBr);
}
static void GrainReset() { SafeRelease(gGrainBr); SafeRelease(gGrainBmp); gGrainRT = nullptr; }
// Glass mode is one continuous sheet: the header, sidebar and preview strip get no panes of their own
// and no divider lines, so nothing marks where one ends and the next begins. Solid mode keeps both.
static void DivLine(float x, float y, float w, float h, D2D1_COLOR_F solid = Cc(28, 28, 28)) { if (!GlassOn()) FillRR(x, y, w, h, 0, solid); }
static void ChromePane(float x, float y, float w, float h, D2D1_COLOR_F solid) { if (!GlassOn()) FillRR(x, y, w, h, 0, solid); }
static void Plate(float x, float y, float w, float h, float r) {   // what controls sit on: real glass with a backdrop, dark glass without
    if (!GlassOn()) return;
    if (!GlassPanel(x, y, w, h, r, false, gCtlRefr)) {                // see-through window: tinted glass you can see the desktop through
        FillRR(x, y, w, h, r, Cc(14, 14, 16, std::min(0.93f, GCard() + 0.08f)));
        if (r > 0.01f) StrokeRR(x, y, w, h, r, Cc(255, 255, 255, 0.10f));
    }
}
static bool GlassUI() { return GlassFx() && gGlFrame && C && C->rt == (ID2D1RenderTarget*)gDC; }   // controls can be drawn as glass this frame
static void DrawItem(Item& it, int idx) {
    if (!ItemVisible(it)) return;                                       // hidden items (and profile rows past the end) never draw
    const RF& r = it.r;
    float hv = it.hov;
    switch (it.t) {
    case T_SLIDER: {
        float saveA = gA; bool act = !it.active || it.active();
        if (!act) gA *= 0.42f;
        int iv = (int)lroundf(it.vis);
        std::wstring vt = it.fmt ? it.fmt(iv) : F(L"%d", iv);
        float vw = r.w < 200 ? 44.f : 96.f, fs = r.w < 200 ? 11.5f : 13.f;
        Txt(it.text, r.x, r.y, r.w - vw, 20, fs, 0, GlassOn() ? Mix(220, 255, hv) : Mix(150, 255, hv));
        Txt(vt, r.x + r.w - vw, r.y, vw, 20, fs, 1, Cc(255, 255, 255), 2);
        float ty = r.y + 34, x0 = r.x + 7, x1 = r.x + r.w - 7;
        float kx = std::max(x0, std::min(x1, x0 + (it.vis - it.mn) * (x1 - x0) / (float)std::max(1, it.mx - it.mn)));
        bool drag = gDrag == idx;
        if (GlassUI()) {
            // Liquid glass slider: a glass tube with glowing liquid inside, and a knob that is a white glass pill
            // at rest and swells (with a bounce) into a clear lens while you drag it, stretching with speed.
            bool setItem = (it.page >= PG_S0 && it.page <= PG_S4) || it.page == PG_S5;
            bool lens = PostLensOK(setItem);
            float m = it.sp.x, mc = Clamp01(m);
            float tx0 = x0 - 7, tw = x1 - x0 + 14, th = 12.f, tyy = ty - th / 2;
            if (!lens) FillRR(tx0, tyy, tw, th, th / 2, Cc(0, 0, 0, 0.18f));      // (clear tube when it's a real lens)
            FillRR(tx0 + 4, ty - 1.f, tw - 8, 2.f, 1.f, Cc(255, 255, 255, 0.22f + 0.08f * hv));   // the whole track, dim, so you can see where it goes
            if (kx > x0) {                                                        // the liquid: a crisp line of light inside the clear tube
                float lw = kx - tx0 - 4;
                GlowRR(tx0 + 4, ty - 1.5f, lw, 3, 1.5f, 0.45f + 0.35f * hv + 0.3f * mc);
                FillRR(tx0 + 4, ty - 1.5f, lw, 3, 1.5f, Cc(255, 255, 255, 0.95f));
            }
            if (it.def != INT_MIN) { float dx = x0 + (it.def - it.mn) * (x1 - x0) / (float)std::max(1, it.mx - it.mn); Circle(dx, ty, 1.5f, Cc(255, 255, 255, 0.5f)); }
            if (lens) PostLensAdd(tx0, tyy, tw, th, th / 2, D2D1::ColorF(1, 1, 1, 0.f), gCtlRefr);   // the tube is a lens too
            else StrokeRR(tx0, tyy, tw, th, th / 2, Cc(255, 255, 255, 0.14f), 1.f);
            float st = std::min(0.45f, fabsf(it.kv) * 0.35f);                    // liquid stretch with speed
            float kw = (30.f + 4.f * hv + 10.f * m) * (1.f + st), kh = (20.f + 2.f * hv + 6.f * m) * (1.f - st * 0.3f);
            kw = std::max(10.f, kw); kh = std::max(8.f, kh);
            // clear like the cursor lens at rest; while you hold or drag it, a little frost and a sharp marker at the
            // exact value (the middle of the lens doesn't bend, so the marker stays crisp) make it easy to follow
            FillRR(kx - 1.f, ty - kh * 0.30f, 2.f, kh * 0.60f, 1.f, Cc(255, 255, 255, 0.45f + 0.5f * mc));
            FillRR(kx - kw / 2 + 1.f, ty - kh / 2 + 2.5f, kw - 2.f, kh, kh / 2, Cc(0, 0, 0, 0.18f));   // a soft shadow under the bead
            D2D1_COLOR_F tint = D2D1::ColorF(1, 1, 1, 0.10f + 0.14f * mc + 0.04f * hv);   // a whisper of frost at rest (easy to spot), a bit more while held
            if (lens) PostLensAdd(kx - kw / 2, ty - kh / 2, kw, kh, kh / 2, tint, gCtlRefr);
            else if (GlassPanel(kx - kw / 2, ty - kh / 2, kw, kh, kh / 2, false, gCtlRefr)) {
                FillRR(kx - kw / 2, ty - kh / 2, kw, kh, kh / 2, D2D1::ColorF(1, 1, 1, (0.14f + 0.14f * mc) * gA));
            } else Circle(kx, ty, 7.f, Cc(255, 255, 255));
        } else {
        FillRR(x0, ty - 1, x1 - x0, 2, 1, Cc(44, 44, 44));
        if (it.def != INT_MIN) { float dx = x0 + (it.def - it.mn) * (x1 - x0) / (float)std::max(1, it.mx - it.mn); FillRR(dx - 0.5f, ty - 4, 1, 8, 0, Cc(92, 92, 92)); }
        FillRR(x0, ty - 1, kx - x0, 2, 1, Cc(255, 255, 255));
        GlowCircle(kx, ty, 6, 0.3f + 0.7f * hv + (drag ? 0.5f : 0.f));
        float kr = 6.f + 1.5f * hv + (drag ? 1.2f : 0.f);
        Circle(kx, ty, kr, Cc(255, 255, 255));
        }
        if (it.prs > 0.01f || drag) {                              // floating value bubble
            float e = drag ? 1.f : it.prs;
            float bw = std::max(54.f, TextW(vt, 11.5f, 1, 0) + 22), bh = 22, bx = kx - bw / 2, by = ty - 40 - e * 6;
            float sA = gA; gA *= e;
            GlowRR(bx, by, bw, bh, 7, 0.7f);
            if (GlassPanel(bx, by - 2, bw, bh + 2, (bh + 2) / 2, false, gCtlRefr)) {   // glass bubble
                FillRR(bx, by - 2, bw, bh + 2, (bh + 2) / 2, Cc(0, 0, 0, 0.22f));
                Txt(vt, bx, by - 1, bw, bh, 11.5f, 1, Cc(255, 255, 255), 1);
            } else {
            FillRR(bx, by, bw, bh, 7, Cc(255, 255, 255));
            if (gTri) { XF tx(D2D1::Matrix3x2F::Translation(kx, by + bh - 0.5f)); C->rt->FillGeometry(gTri, B(Cc(255, 255, 255))); }
            Txt(vt, bx, by, bw, bh, 11.5f, 1, Cc(0, 0, 0), 1);
            }
            gA = sA;
        }
        gA = saveA;
        break;
    }
    case T_TOGGLE: {
        { size_t nl = it.text.find(L'\n');
          if (nl == std::wstring::npos) Txt(it.text, r.x, r.y, r.w - 56, r.h, 13, 0, GlassOn() ? Mix(225, 255, hv) : Mix(185, 255, hv));
          else { Txt(it.text.substr(0, nl), r.x, r.y + 1, r.w - 56, 20, 13, 0, Mix(205, 255, hv)); Txt(it.text.substr(nl + 1), r.x, r.y + 20, r.w - 56, 17, 10.5f, 0, Cc(118, 118, 118)); } }
        float sw = 40, sh = 20, sx = r.x + r.w - sw, sy = r.y + (r.h - sh) / 2, on = Clamp01(it.sp.x);
        if (GlassUI()) {
            // liquid glass switch, exactly like the cursor lens: a clear bending track with a line of light that shows on / off
            float sw2 = 46, sh2 = 24; sx = r.x + r.w - sw2; sy = r.y + (r.h - sh2) / 2;
            bool tl = PostLensOK((it.page >= PG_S0 && it.page <= PG_S4) || it.page == PG_S5);
            if (!tl) FillRR(sx, sy, sw2, sh2, sh2 / 2, Cc(255, 255, 255, 0.05f));   // (no lens here: a faint track, no rim)
            {   // no knob: just the line of light. Off = a short dim line, on = it runs the whole track and glows (it stretches as it moves)
                float st = std::min(5.f, fabsf(it.sp.v) * 0.3f), lw = std::min(sw2 - 12.f, (sw2 - 12) * (0.28f + 0.72f * on) + st), th2 = 3.f + 0.6f * on;
                float la = (0.30f + 0.65f * on + 0.08f * hv) * gA;
                if (on > 0.01f) GlowRR(sx + 6, sy + sh2 / 2 - th2 / 2, lw, th2, th2 / 2, on * 0.85f);
                FillRR(sx + 6, sy + sh2 / 2 - th2 / 2, lw, th2, th2 / 2, D2D1::ColorF(1, 1, 1, Clamp01(la)));
                if (tl) PostLensAdd(sx, sy, sw2, sh2, sh2 / 2, D2D1::ColorF(1, 1, 1, 0.f), gCtlRefr);   // the clear track bends it
                // (no outline: it read as a ring around the switch)
            }
            break;
        }
        Plate(sx, sy, sw, sh, sh / 2);
        if (on > 0.02f) GlowRR(sx, sy, sw, sh, sh / 2, on * 0.9f);
        StrokeRR(sx, sy, sw, sh, sh / 2, Mix(95, 255, std::max(on, hv * 0.6f)));
        if (on > 0.01f) FillRR(sx, sy, sw, sh, sh / 2, Cc(255, 255, 255, on));
        float kx = sx + 10 + it.sp.x * (sw - sh), stretch = std::min(4.f, fabsf(it.sp.v) * 0.25f);
        FillRR(kx - 6 - stretch / 2, sy + 4, 12 + stretch, 12, 6, Mix(150, 0, on));
        break;
    }
    case T_BUTTON: {
        std::wstring bt = it.dyn ? it.dyn() : it.text, l2;
        { size_t nl = bt.find(L'\n'); if (nl != std::wstring::npos) { l2 = bt.substr(nl + 1); bt = bt.substr(0, nl); } }
        bool prim = it.arg == 1 || (it.get && it.get() == 1);
        bool act = !it.active || it.active();
        float saveA = gA; if (!act) { gA *= 0.32f; hv = 0.f; }
        float lift = it.prs;
        float mgx = hv > 0.01f && gMX > -100 ? std::max(-0.5f, std::min(0.5f, (gMX - gParOX - (r.x + r.w / 2)) / r.w)) * 4.f * hv : 0.f;
        float mgy = hv > 0.01f && gMY > -100 ? std::max(-0.5f, std::min(0.5f, (gMY - gParOY - (r.y + r.h / 2)) / r.h)) * 3.f * hv : 0.f;
        XF mag(D2D1::Matrix3x2F::Translation(mgx, mgy));
        auto label = [&](const D2D1_COLOR_F& c1, const D2D1_COLOR_F& c2) {
            if (it.arg == 2 && l2.empty()) TrackedC(bt, r.x, r.y + lift, r.w, r.h, 9.f, 1, c1, 1.0f);
            else if (l2.empty()) TrackedC(bt, r.x, r.y + lift, r.w, r.h, 11, 1, c1, 1.6f);
            else { TrackedC(bt, r.x, r.y + lift - 7, r.w, r.h, 11.5f, 1, c1, 1.0f); TrackedC(l2, r.x, r.y + lift + 9, r.w, r.h, 8.5f, 1, c2, 1.4f); }
        };
        if (GlassUI()) {                                                // liquid glass capsule
            float br = std::min(r.h / 2.f, 15.f);
            bool ok = GlassPanel(r.x, r.y + lift, r.w, r.h, br, false, gCtlRefr);
            if (prim) {
                GlowRR(r.x, r.y, r.w, r.h, br, 0.25f + 0.75f * hv);
                float v = (228 + 27 * hv) / 255.f;
                FillRR(r.x, r.y + lift, r.w, r.h, br, D2D1::ColorF(v, v, v, (ok ? 0.88f : 1.f) * gA));   // milky white glass
                label(Cc(0, 0, 0), Cc(70, 70, 70));
            } else {
                if (!ok) FillRR(r.x, r.y + lift, r.w, r.h, br, Cc(14, 14, 16, 0.93f));
                if (hv > 0.02f) { GlowRR(r.x, r.y, r.w, r.h, br, hv * 0.45f); FillRR(r.x, r.y + lift, r.w, r.h, br, Cc(255, 255, 255, 0.07f * hv)); }
                GlassShine(r.x, r.y + lift, r.w, r.h, br, hv);
                if (bt == L"<" || bt == L">") ChevronIcon(r.x + r.w / 2, r.y + r.h / 2 + lift, bt == L"<", Mix(205, 255, hv));
                else label(Mix(215, 255, hv), Cc(150, 150, 150));
            }
            gA = saveA;
            break;
        }
        if (!prim) Plate(r.x, r.y + lift, r.w, r.h, 7);
        if (prim) {
            GlowRR(r.x, r.y, r.w, r.h, 7, 0.25f + 0.75f * hv);
            FillRR(r.x, r.y + lift, r.w, r.h, 7, Mix(228, 255, hv));
            label(Cc(0, 0, 0), Cc(70, 70, 70));
        } else {
            if (hv > 0.02f) { GlowRR(r.x, r.y, r.w, r.h, 7, hv * 0.5f); FillRR(r.x, r.y, r.w, r.h, 7, Cc(255, 255, 255, 0.06f * hv)); }
            StrokeRR(r.x, r.y, r.w, r.h, 7, Mix(58, 200, hv));
            if (bt == L"<" || bt == L">") ChevronIcon(r.x + r.w / 2, r.y + r.h / 2 + lift, bt == L"<", Mix(190, 255, hv));
            else label(Mix(190, 255, hv), Cc(115, 115, 115));
        }
        gA = saveA;
        break;
    }
    case T_NAV: {
        float s = it.vis;
        { static const int nic[8] = { IC_SCREENS, IC_DISPLAY, IC_COLOR, IC_LOOKS, IC_PROFILES, IC_ZOOM, IC_RES, IC_XHAIR };
          float pop = 1.f + 0.12f * s * (gAnim ? 0.5f + 0.5f * sinf(gTime * 2.2f) : 1.f) * 0.4f;
          if (s > 0.02f) GlowCircle(34, r.y + r.h / 2, 6.f, 0.35f * s);
          DrawIcon(nic[it.arg % 8], 34, r.y + r.h / 2, 16.f * pop, Mix(90, 255, std::max(s, hv)), 1.5f); }
        float tx = 58 + hv * 4.f * (1.f - s), ty = r.y + (r.h - 14 * 1.4f) / 2.f;
        if (s > 0.02f) TrackedGlow(it.text, tx, ty, 14, 1, s * 0.8f, 2.2f);
        Tracked(it.text, tx, ty, 14, 1, Mix(115, 255, std::max(s, hv * 0.8f)), 2.2f);
        break;
    }
    case T_ZKEY: {
        Txt(L"Zoom key", r.x, r.y, r.w - 190, r.h, 13, 0, Mix(185, 255, hv));
        float bx = r.x + r.w - 184, bw = 184, by = r.y + 3, bh = r.h - 6;
        Plate(bx, by, bw, bh, 6);
        float pulse = gZoomCap ? 0.5f + 0.5f * sinf(gTime * 7.f) : 0.f;
        if (gZoomCap || hv > 0.02f) GlowRR(bx, by, bw, bh, 6, gZoomCap ? 0.4f + 0.6f * pulse : hv * 0.5f);
        if (gZoomCap) FillRR(bx, by, bw, bh, 6, Cc(255, 255, 255, 0.07f));
        StrokeRR(bx, by, bw, bh, 6, gZoomCap ? Mix(140, 255, pulse) : Mix(62, 200, hv));
        std::wstring t;
        switch (gZoomKey) { case VK_RBUTTON: t = L"RIGHT MOUSE"; break; case VK_MBUTTON: t = L"MIDDLE MOUSE"; break; case VK_XBUTTON1: t = L"MOUSE 4"; break; case VK_XBUTTON2: t = L"MOUSE 5"; break; default: t = KeyName((UINT)gZoomKey); }
        TrackedC(gZoomCap ? std::wstring(L"PRESS A KEY OR BUTTON\u2026") : t, bx, by, bw, bh, 10, 1, gZoomCap ? Cc(255, 255, 255) : Mix(210, 255, hv), 1.2f);
        break;
    }
    case T_KEY: {
        Plate(r.x, r.y, r.w, r.h, 8);
        const Bind& b = BINDS[it.arg];
        bool cap = gCap == it.arg;
        Txt(b.label, r.x, r.y, r.w - 190, r.h, 13, 0, Mix(185, 255, hv));
        float bx = r.x + r.w - 184, bw = 184, by = r.y + 3, bh = r.h - 6;
        Plate(bx, by, bw, bh, 6);
        float pulse = cap ? 0.5f + 0.5f * sinf(gTime * 7.f) : 0.f;
        if (cap || hv > 0.02f) GlowRR(bx, by, bw, bh, 6, cap ? 0.4f + 0.6f * pulse : hv * 0.5f);
        if (cap) FillRR(bx, by, bw, bh, 6, Cc(255, 255, 255, 0.07f));
        StrokeRR(bx, by, bw, bh, 6, cap ? Mix(140, 255, pulse) : Mix(62, 200, hv));
        std::wstring t = cap ? std::wstring(L"PRESS KEYS\u2026") : BindText(b);
        TrackedC(t, bx, by, bw, bh, 10, 1, cap ? Cc(255, 255, 255) : (b.failed ? Cc(140, 140, 140) : Mix(210, 255, hv)), 1.2f);
        if (b.failed && !cap) Txt(L"IN USE", bx - 58, r.y, 54, r.h, 9, 1, Cc(140, 140, 140), 2);
        break;
    }
    case T_LOOK: {
        bool neutral = it.arg >= NLOOKS, live = gPreviewLook == it.arg;
        float lift = -3.f * hv;
        float x = r.x, y = r.y + lift, w = r.w, h = r.h;
        GlowRR(x, y, w, h, 12, hv * 0.55f + it.flash + (live ? 0.35f : 0.f));
        int bg = 13 + (int)(10 * hv);
        if (GlassUI()) {                                                // glass card (Plate made the glass), lifting with the mouse
            GlassPanel(x, y, w, h, 12, true);
            if (hv > 0.01f) FillRR(x, y, w, h, 12, Cc(255, 255, 255, 0.05f * hv));
            GlassShine(x, y, w, h, 12, hv);
            float sel = std::max(std::max(hv, it.flash), live ? 1.f : 0.f);
            if (sel > 0.01f) StrokeRR(x, y, w, h, 12, Cc(255, 255, 255, 0.55f * sel), 1.2f);
        } else if (GlassOn()) {                                         // see-through window: tinted glass card like the rest of the app
            FillRR(x, y, w, h, 12, Cc(bg, bg, bg, GCard()));
            FillRR(x + 12, y + 1, w - 24, 1, 0, Cc(255, 255, 255, 0.12f + 0.1f * hv));
            float sel = std::max(std::max(hv, it.flash), live ? 1.f : 0.f);
            StrokeRR(x, y, w, h, 12, Cc(255, 255, 255, 0.10f + 0.45f * sel));
        } else {
        FillRR(x, y, w, h, 12, Cc(bg, bg, bg, 0.92f));
        StrokeRR(x, y, w, h, 12, Mix(36, 235, std::max(std::max(hv, it.flash), live ? 1.f : 0.f)));
        }
        Spotlight(x, y, w, h, 12);
        Txt(neutral ? L"Neutral" : LOOKS[it.arg].name, x + 14, y + 12, w - 28, 20, 14, 1, Cc(255, 255, 255));
        TxtWrap(neutral ? L"Reset everything to default" : LOOKS[it.arg].desc, x + 14, y + 34, w - 28, 34, 11, Cc(140, 140, 140));
        if (live) {
            float pw = 52, px = x + w - pw - 10, py = y + 12;
            FillRR(px, py, pw, 18, 9, Cc(255, 255, 255));
            Circle(px + 10, py + 9, 2.5f, Cc(0, 0, 0, 0.5f + 0.5f * sinf(gTime * 6.f)));
            Txt(L"LIVE", px + 16, py, pw - 20, 18, 9.5f, 3, Cc(0, 0, 0));
        }
        Profile tp = NewProfile(L"");
        if (!neutral) ApplyLookBase(tp, LOOKS[it.arg]);
        float g[NG], m[NM]; ProfileF(tp, g, m);
        DrawSwatchesF(x + 14, y + h - 40, w - 28, 28, g, m, !neutral, 2.f);
        break;
    }
    case T_PROF: {
        Plate(r.x, r.y, r.w, r.h, 12);
        bool act = it.arg == cur;
        if (act || hv > 0.02f) FillRR(r.x, r.y, r.w, r.h, 7, Cc(255, 255, 255, act ? 0.08f : 0.05f * hv));
        if (act) { GlowRR(r.x, r.y + 8, 3, r.h - 16, 1.5f, 0.8f); FillRR(r.x, r.y + 8, 3, r.h - 16, 1.5f, Cc(255, 255, 255)); }
        Txt(P[it.arg].name, r.x + 16, r.y, r.w - 100, r.h, 13, act ? 1 : 0, Mix(150, 255, act ? 1.f : hv));
        if (act) Txt(L"ACTIVE", r.x + r.w - 80, r.y, 70, r.h, 9, 1, Cc(170, 170, 170), 2);
        break;
    }
    case T_ICON: {
        float cx = r.x + r.w / 2, cy = r.y + r.h / 2;
        bool dis = (it.arg == 3 && gUndo.empty()) || (it.arg == 4 && gRedo.empty());
        if (hv > 0.02f && !dis) { FillRR(r.x, r.y, r.w, r.h, 9, Cc(255, 255, 255, 0.08f * hv)); GlowRR(r.x, r.y, r.w, r.h, 9, hv * 0.4f); }
        D2D1_COLOR_F c = dis ? Cc(70, 70, 70) : Mix(150, 255, std::max(hv, it.arg == 0 ? gSetT : 0.f));
        if (it.arg == 0) {
            XF xf(D2D1::Matrix3x2F::Rotation(gGear * 90.f, D2D1::Point2F(cx, cy)));
            C->rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 4.f, 4.f), B(c), 1.6f);
            C->rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 7.5f, 7.5f), B(c), 1.6f);
            for (int i = 0; i < 8; i++) { float a = i * 0.785398f; C->rt->DrawLine(D2D1::Point2F(cx + cosf(a) * 7.5f, cy + sinf(a) * 7.5f), D2D1::Point2F(cx + cosf(a) * 10.5f, cy + sinf(a) * 10.5f), B(c), 3.f); }
        } else if (it.arg == 1) Line(cx - 6, cy + 3, cx + 6, cy + 3, c, 1.6f);
        else if (it.arg == 2) { Line(cx - 5.5f, cy - 5.5f, cx + 5.5f, cy + 5.5f, c, 1.6f); Line(cx - 5.5f, cy + 5.5f, cx + 5.5f, cy - 5.5f, c, 1.6f); }
        else if (it.arg == 6) {
            C->rt->DrawRoundedRectangle(D2D1::RoundedRect(Rc(cx - 7.5f, cy - 6, 15, 12), 2.5f, 2.5f), B(c), 1.4f);
            if (gCompact) { Line(cx - 2.5f, cy + 2.5f, cx + 3, cy - 2.5f, c, 1.4f); Line(cx + 3, cy - 2.5f, cx - 0.5f, cy - 2.5f, c, 1.4f); Line(cx + 3, cy - 2.5f, cx + 3, cy + 1, c, 1.4f); }
            else FillRR(cx + 0.5f, cy - 0.5f, 4.5f, 4, 1, c);
        }
        else {
            float s = it.arg == 3 ? 1.f : -1.f;
            Line(cx + 6 * s, cy + 5, cx + 6 * s, cy - 1, c, 1.6f); Line(cx + 6 * s, cy - 1, cx - 5 * s, cy - 1, c, 1.6f);
            Line(cx - 5 * s, cy - 1, cx - 1.5f * s, cy - 4.5f, c, 1.6f); Line(cx - 5 * s, cy - 1, cx - 1.5f * s, cy + 2.5f, c, 1.6f);
        }
        break;
    }
    case T_HOLD: {
        Plate(r.x, r.y, r.w, r.h, 14);
        float on = gCmpT;
        GlowRR(r.x, r.y, r.w, r.h, 14, hv * 0.4f + on);
        if (on > 0.01f) FillRR(r.x, r.y, r.w, r.h, 14, Cc(255, 255, 255, on));
        StrokeRR(r.x, r.y, r.w, r.h, 14, Mix(70, 230, std::max(hv, on)));
        TrackedC(L"A/B", r.x, r.y, r.w, r.h, 10.5f, 3, Mix(200, 0, on), 1.5f);
        break;
    }
    case T_TAB: {
        bool act = gSetTab == it.arg;
        TrackedC(it.text, r.x, r.y, r.w, r.h, 11, 1, Mix(110, 255, std::max(act ? 1.f : 0.f, hv * 0.8f)), 2.f);
        break;
    }
    case T_MON: {
        const Mon& m = MON[it.arg];
        float s = it.vis;
        float x = r.x, y = r.y - 2.f * hv, w = r.w, h = r.h;
        GlowRR(x, y, w, h, 8, s * 0.65f + hv * 0.3f);
        if (GlassUI()) { GlassPanel(x, y, w, h, 10, false, gCtlRefr); FillRR(x, y, w, h, 10, Cc(255, 255, 255, 0.02f + 0.05f * s + 0.03f * hv)); }
        else FillRR(x, y, w, h, 8, Cc(255, 255, 255, 0.035f + 0.075f * s + 0.03f * hv));
        StrokeRR(x, y, w, h, 8, Mix(55, 255, std::max(s, hv * 0.5f)), 1.f + s * 0.5f);
        Spotlight(x, y, w, h, 8);
        float np = std::min(34.f, h * 0.42f);
        float ny = h > 64 ? y + h * 0.18f : y + (h - np * 1.3f) / 2;
        Txt(std::to_wstring(m.num), x, ny, w, np * 1.3f, np, 2, Mix(90, 255, s), 1);
        if (h > 64) Txt(m.name, x + 6, ny + np * 1.25f, w - 12, 16, 10.5f, 1, Mix(80, 220, s), 1);
        if (h > 84) Txt(std::to_wstring(m.rc.right - m.rc.left) + L" \u00D7 " + std::to_wstring(m.rc.bottom - m.rc.top) + (m.hz > 1 ? L"  \u00B7  " + std::to_wstring(m.hz) + L" Hz" : L""),
                        x + 6, ny + np * 1.25f + 15, w - 12, 15, 9.5f, 0, Cc(120, 120, 120), 1);
        std::wstring tag = m.primary ? L"MAIN" : (m.internal ? L"LAPTOP" : L"");
        if (HdrOn(it.arg)) tag += tag.empty() ? L"HDR" : L"  \u00B7  HDR";
        if (!tag.empty() && w > 70) Tracked(tag, x + 8, y + 6, 8.5f, 1, Mix(80, 190, s), 1.4f);
        Circle(x + w - 11, y + 11, 3.f, s > 0.5f ? Cc(255, 255, 255) : Cc(70, 70, 70));
        if (s > 0.5f) GlowCircle(x + w - 11, y + 11, 2.f, 0.6f);
        break;
    }
    case T_MONCHIP: {
        Plate(r.x, r.y, r.w, r.h, 8);
        float s = it.vis;
        GlowRR(r.x, r.y, r.w, r.h, 8, s * 0.6f + hv * 0.3f);
        FillRR(r.x, r.y, r.w, r.h, 8, Cc(255, 255, 255, s * 0.95f + 0.04f * hv));
        StrokeRR(r.x, r.y, r.w, r.h, 8, Mix(60, 255, std::max(s, hv * 0.6f)));
        Txt(std::to_wstring(MON[it.arg].num), r.x, r.y, r.w, r.h, 13, 3, s > 0.5f ? Cc(0, 0, 0) : Mix(120, 255, hv), 1);
        break;
    }
    case T_LOOKCHIP: {
        bool neutral = it.arg >= NLOOKS, live = gPreviewLook == it.arg;
        float y = r.y - 2.f * hv;
        Plate(r.x, y, r.w, r.h, 9);
        GlowRR(r.x, y, r.w, r.h, 9, hv * 0.5f + it.flash + (live ? 0.35f : 0.f));
        FillRR(r.x, y, r.w, r.h, 9, Cc(14 + (int)(10 * hv), 14 + (int)(10 * hv), 14 + (int)(10 * hv), 0.92f));
        StrokeRR(r.x, y, r.w, r.h, 9, Mix(38, 235, std::max(std::max(hv, it.flash), live ? 1.f : 0.f)));
        Txt(neutral ? L"Neutral" : LOOKS[it.arg].name, r.x + 7, y + 5, r.w - 14, 18, 10.5f, 1, Cc(255, 255, 255));
        Profile tp = NewProfile(L"");
        if (!neutral) ApplyLookBase(tp, LOOKS[it.arg]);
        float g[NG], m[NM]; ProfileF(tp, g, m);
        DrawSwatchesF(r.x + 7, y + 26, r.w - 14, 13, g, m, !neutral, 1.f);
        break;
    }
    case T_WIZMON: {
        const Mon& m = MON[it.arg];
        bool ref = it.arg == gWizRef, tgt = gWizStep > 0 && it.arg == gWizTgt && it.arg != gWizRef;
        bool sel = gWizStep == 0 ? ref : tgt;
        float y = r.y - 2.f * hv;
        GlowRR(r.x, y, r.w, r.h, 10, (sel ? 0.7f : 0.f) + hv * 0.3f);
        FillRR(r.x, y, r.w, r.h, 10, Cc(255, 255, 255, sel ? 0.1f : 0.03f + 0.04f * hv));
        StrokeRR(r.x, y, r.w, r.h, 10, sel ? Cc(255, 255, 255) : Mix(55, 200, hv), sel ? 1.5f : 1.f);
        Txt(std::to_wstring(m.num), r.x + 12, y + 6, 40, 30, 24, 2, sel || ref ? Cc(255, 255, 255) : Cc(150, 150, 150));
        Txt(m.name, r.x + 12, y + 36, r.w - 20, 16, 10, 1, Cc(150, 150, 150));
        if (ref) { FillRR(r.x + r.w - 44, y + 9, 34, 16, 8, Cc(255, 255, 255)); TrackedC(L"REF", r.x + r.w - 44, y + 9, 34, 16, 8.5f, 3, Cc(0, 0, 0), 1.2f); }
        else if (tgt) TrackedC(L"ADJUST", r.x + r.w - 62, y + 9, 54, 16, 8.5f, 3, Cc(255, 255, 255), 1.2f);
        break;
    }
    case T_FIELD: {
        Plate(r.x, r.y, r.w, r.h, 8);
        float f = it.vis; bool foc = gFocus == it.arg;
        std::wstring& sref = *FieldStr(it.arg);
        GlowRR(r.x, r.y, r.w, r.h, 8, 0.45f * f + 0.15f * hv);
        FillRR(r.x, r.y, r.w, r.h, 8, Cc(16 + (int)(6 * f), 16 + (int)(6 * f), 16 + (int)(6 * f)));
        StrokeRR(r.x, r.y, r.w, r.h, 8, Mix(60, 235, std::max(f, hv * 0.5f)));
        float tx = r.x + 11;
        if (sref.empty() && !foc) {
            const wchar_t* ph = it.arg == 0 ? L"Profile name" : it.arg == 1 ? L"Part of the game's window title, e.g. valorant" : it.arg == 2 ? L"Width" : it.arg == 3 ? L"Height" : it.arg == 4 ? L"Hz" : L"Crosshair name";
            Txt(ph, tx, r.y, r.w - 22, r.h, 13, 0, Cc(85, 85, 85));
        }
        IDWriteTextLayout* l = sref.empty() ? nullptr : Lay(sref, 13, 0, 2000, r.h, 0, 2, 0);
        if (foc && gSelAll && l) { DWRITE_TEXT_METRICS m; l->GetMetrics(&m); FillRR(tx - 1, r.y + 6, m.widthIncludingTrailingWhitespace + 2, r.h - 12, 3, Cc(255, 255, 255, 0.22f)); }
        if (l) { C->rt->PushAxisAlignedClip(Rc(r.x + 4, r.y, r.w - 8, r.h), D2D1_ANTIALIAS_MODE_ALIASED); TxtL(l, tx, r.y, Cc(240, 240, 240)); C->rt->PopAxisAlignedClip(); }
        if (foc) {
            float cxp = 0;
            if (l) { DWRITE_HIT_TEST_METRICS hm; float px = 0, py = 0; l->HitTestTextPosition((UINT32)std::min<size_t>((size_t)gCaret, sref.size()), FALSE, &px, &py, &hm); cxp = px; }
            float a = 0.55f + 0.45f * cosf(gCaretT * 5.5f);
            FillRR(tx + cxp - 0.5f, r.y + 7, 1.6f, r.h - 14, 0.8f, Cc(255, 255, 255, a));
        }
        break;
    }
    case T_XGAL: {
        std::vector<std::pair<bool, int>> L; XList(L);
        float cw = r.w / 4.f, mx = gMX - gParOX, my = gMY - gParOY;
        C->rt->PushAxisAlignedClip(Rc(r.x, r.y, r.w, r.h), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        for (int i = 0; i < (int)L.size(); i++) {
            float x = r.x + (i % 4) * cw + 4, y = r.y + (i / 4) * XCELL - gXGPos + 4, w = cw - 8, h = XCELL - 8;
            if (y + h < r.y || y > r.y + r.h) continue;
            const Xh& xh = L[i].first ? gXMine[L[i].second] : gXPre[L[i].second];
            bool sel = L[i].first ? gXSelMine == L[i].second : (gXSelMine < 0 && gXSelPre == L[i].second);
            bool hov = !gXGDrag && mx >= x && mx < x + w && my >= y && my < y + h && my >= r.y && my < r.y + r.h;
            Plate(x, y, w, h, 10);
            if (sel) GlowRR(x, y, w, h, 10, 0.55f + 0.3f * gXPop);
            FillRR(x, y, w, h, 10, Cc(255, 255, 255, sel ? 0.10f : (hov ? 0.07f : 0.03f)));
            StrokeRR(x, y, w, h, 10, sel ? Cc(255, 255, 255, 0.9f) : Mix(36, 110, hov ? 1.f : 0.f));
            bool tc = true; float kk = XThumbK(xh, 26.f, tc);
            { XF hz(D2D1::Matrix3x2F::Scale(D2D1::SizeF(hov ? 1.08f : 1.f, hov ? 1.08f : 1.f), D2D1::Point2F(x + w / 2, y + 38)));
              XBlit((L[i].first ? 100000 : 0) + L[i].second, xh, kk, tc, 0.f, false, x + w / 2, y + 38, 1.f, true); }
            Txt(xh.name, x + 4, y + h - 24, w - 8, 18, 10, sel ? 1 : 0, sel ? Cc(255, 255, 255) : Cc(160, 160, 160), 1);
            if (xh.v[XK_ANIM]) FillRR(x + w - 14, y + 8, 6, 6, 3, Cc(255, 255, 255, 0.5f));
        }
        C->rt->PopAxisAlignedClip();
        float mxs = XGalMax();
        if (mxs > 1.f) {
            float th = r.h - 16, f = Clamp01(gXGPos / mxs), bh = std::max(26.f, th * r.h / (r.h + mxs));
            FillRR(r.x + r.w + 4, r.y + 8, 2, th, 1, Cc(36, 36, 36));
            FillRR(r.x + r.w + 4, r.y + 8 + f * (th - bh), 2, bh, 1, Cc(255, 255, 255, 0.6f));
        }
        if (L.empty()) TxtWrap(gXCat == 8 ? L"Nothing saved yet. Edit a crosshair, give it a name and press Save, or paste a friend's code." : L"No crosshairs here.",
                               r.x + 30, r.y + r.h / 2 - 24, r.w - 60, 60, 11.5f, Cc(120, 120, 120));
        break;
    }
    case T_XPART: {
        int p = it.arg; int on = p < 11 ? XPartOn(p) : -1, ck = p < 11 ? XPartColKey(p) : -1;
        bool open = gPartPop && gXPopPart == p;
        float lift = -2.5f * hv - (open ? 1.f : 0.f);
        XF lf(D2D1::Matrix3x2F::Translation(0, lift));
        Plate(r.x, r.y, r.w, r.h, 11);
        GlowRR(r.x, r.y, r.w, r.h, 11, 0.16f * hv + (open ? 0.55f : 0.f));
        FillRR(r.x, r.y, r.w, r.h, 11, Cc(255, 255, 255, open ? 0.11f : 0.035f + 0.04f * hv));
        StrokeRR(r.x, r.y, r.w, r.h, 11, open ? Cc(255, 255, 255, 0.85f) : Mix(42, 110, hv));
        D2D1_COLOR_F icol = Mix(200, 255, hv);
        if (ck >= 0 && on != 0) {
            unsigned c = (unsigned)gX.v[ck] | 0xFF000000u;
            float lum = (0.3f * ((c >> 16) & 255) + 0.59f * ((c >> 8) & 255) + 0.11f * (c & 255)) / 255.f;
            icol = lum < 0.22f ? Cc(200, 200, 200) : XCol((int)c, gA);
        } else if (on == 0) icol = Cc(85, 85, 85);
        float ix = r.x + 21, iy = r.y + r.h / 2;
        FillRR(ix - 13, iy - 13, 26, 26, 8, Cc(255, 255, 255, on == 0 ? 0.03f : 0.07f));
        if (on > 0 && ck >= 0) GlowCircle(ix, iy, 6.f, 0.25f + 0.25f * hv);
        DrawIcon(XPARTIC[p], ix, iy, 15.f * (1.f + 0.08f * hv), icol, 1.5f);
        Txt(XPARTS[p], r.x + 42, r.y, r.w - 42 - (on >= 0 ? 30.f : 6.f), r.h, 12, 1, on == 0 ? Cc(105, 105, 105) : Mix(215, 255, hv));
        if (on >= 0) {
            float sx = r.x + r.w - 30, sy = r.y + r.h / 2 - 6.5f;
            if (on) { GlowRR(sx, sy, 22, 13, 6.5f, 0.4f); FillRR(sx, sy, 22, 13, 6.5f, Cc(255, 255, 255)); Circle(sx + 15.5f, sy + 6.5f, 4.f, Cc(0, 0, 0)); }
            else { StrokeRR(sx, sy, 22, 13, 6.5f, Cc(80, 80, 80)); Circle(sx + 6.5f, sy + 6.5f, 3.5f, Cc(110, 110, 110)); }
        }
        break;
    }
    case T_XSWR: {
        size_t nl = it.text.find(L'\n');
        std::wstring t1 = nl == std::wstring::npos ? it.text : it.text.substr(0, nl), t2 = nl == std::wstring::npos ? L"" : it.text.substr(nl + 1);
        Txt(t1, r.x, r.y + 1, r.w - 140, 20, 13, 0, Mix(205, 255, hv));
        if (!t2.empty()) Txt(t2, r.x, r.y + 20, r.w - 70, 17, 10.5f, 0, Cc(118, 118, 118));
        unsigned c = (unsigned)CPRef(it.arg);
        float bw2 = 58, bh2 = 30, bx = r.x + r.w - bw2, by = r.y + (r.h - bh2) / 2;
        bool act = gColPop && gCPKey == it.arg;
        { XF lf(D2D1::Matrix3x2F::Translation(0, -1.5f * hv));
          GlowRR(bx, by, bw2, bh2, 9, 0.18f + 0.45f * hv + (act ? 0.7f : 0.f));
          FillRR(bx, by, bw2, bh2, 9, Cc(58, 58, 58));
          C->rt->PushAxisAlignedClip(Rc(bx, by, bw2, bh2), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
          for (int i = 0; i < 8; i++) for (int j = 0; j < 4; j++) if ((i + j) & 1) C->rt->FillRectangle(Rc(bx + i * bw2 / 8, by + j * bh2 / 4, bw2 / 8, bh2 / 4), B(Cc(92, 92, 92)));
          C->rt->PopAxisAlignedClip();
          FillRR(bx, by, bw2, bh2, 9, XCol((int)c, gA));
          StrokeRR(bx, by, bw2, bh2, 9, Cc(255, 255, 255, act ? 0.95f : 0.3f + 0.4f * hv)); }
        wchar_t hx[16]; swprintf(hx, 16, L"#%06X", c & 0xFFFFFFu);
        Txt(hx, bx - 84, r.y, 76, r.h, 10.5f, 0, Cc(120, 120, 120), 2);
        break;
    }
    case T_CPICK: {
        ID2D1RenderTarget* rt = C->rt;
        float sx = r.x, sy = r.y, sw2 = 222, sh2 = 150;
        auto grad = [&](D2D1_RECT_F rc, float rr, std::initializer_list<D2D1_GRADIENT_STOP> st, D2D1_POINT_2F a, D2D1_POINT_2F b) {
            ID2D1GradientStopCollection* gs = nullptr; ID2D1LinearGradientBrush* gb = nullptr;
            std::vector<D2D1_GRADIENT_STOP> v(st);
            if (SUCCEEDED(rt->CreateGradientStopCollection(v.data(), (UINT32)v.size(), &gs)) && SUCCEEDED(rt->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(a, b), gs, &gb)))
                rt->FillRoundedRectangle(D2D1::RoundedRect(rc, rr, rr), gb);
            SafeRelease(gb); SafeRelease(gs);
        };
        D2D1_COLOR_F hue = XCol((int)(0xFF000000u | HsvToRgb(gCP_h, 1.f, 1.f)), gA);
        FillRR(sx, sy, sw2, sh2, 8, hue);
        grad(Rc(sx, sy, sw2, sh2), 8, { { 0.f, D2D1::ColorF(1, 1, 1, gA) }, { 1.f, D2D1::ColorF(1, 1, 1, 0) } }, D2D1::Point2F(sx, sy), D2D1::Point2F(sx + sw2, sy));
        grad(Rc(sx, sy, sw2, sh2), 8, { { 0.f, D2D1::ColorF(0, 0, 0, 0) }, { 1.f, D2D1::ColorF(0, 0, 0, gA) } }, D2D1::Point2F(sx, sy), D2D1::Point2F(sx, sy + sh2));
        StrokeRR(sx, sy, sw2, sh2, 8, Cc(255, 255, 255, 0.12f));
        { float mx = sx + gCP_s * sw2, my = sy + (1.f - gCP_v) * sh2;
          GlowCircle(mx, my, 7.f, 0.6f);
          rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(mx, my), 7.f, 7.f), B(XCol((int)(0xFF000000u | HsvToRgb(gCP_h, gCP_s, gCP_v)), gA)));
          rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(mx, my), 7.f, 7.f), B(Cc(255, 255, 255)), 2.2f);
          rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(mx, my), 8.6f, 8.6f), B(Cc(0, 0, 0, 0.35f)), 1.f); }
        float hx = sx + 234, hw2 = 26;                                   // hue bar
        grad(Rc(hx, sy, hw2, sh2), 8, { { 0.f, D2D1::ColorF(1, 0, 0, gA) }, { 1.f / 6, D2D1::ColorF(1, 1, 0, gA) }, { 2.f / 6, D2D1::ColorF(0, 1, 0, gA) },
              { 3.f / 6, D2D1::ColorF(0, 1, 1, gA) }, { 4.f / 6, D2D1::ColorF(0, 0, 1, gA) }, { 5.f / 6, D2D1::ColorF(1, 0, 1, gA) }, { 1.f, D2D1::ColorF(1, 0, 0, gA) } },
              D2D1::Point2F(hx, sy), D2D1::Point2F(hx, sy + sh2));
        { float hy = sy + gCP_h / 359.f * sh2; GlowRR(hx - 3, hy - 3.5f, hw2 + 6, 7, 3.5f, 0.6f); FillRR(hx - 3, hy - 3.5f, hw2 + 6, 7, 3.5f, Cc(255, 255, 255)); }
        float ay = sy + 162, aw = 260, ah = 14;                           // opacity bar
        C->rt->PushAxisAlignedClip(Rc(sx, ay, aw, ah), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        FillRR(sx, ay, aw, ah, 0, Cc(60, 60, 60));
        for (int i = 0; i < 37; i++) for (int j = 0; j < 2; j++) if ((i + j) & 1) rt->FillRectangle(Rc(sx + i * 7.f, ay + j * 7.f, 7, 7), B(Cc(100, 100, 100)));
        C->rt->PopAxisAlignedClip();
        { D2D1_COLOR_F c0 = XCol((int)(0xFF000000u | HsvToRgb(gCP_h, gCP_s, gCP_v)), gA), c1 = c0; c1.a = 0.f;
          grad(Rc(sx, ay, aw, ah), 7, { { 0.f, c1 }, { 1.f, c0 } }, D2D1::Point2F(sx, ay), D2D1::Point2F(sx + aw, ay)); }
        StrokeRR(sx, ay, aw, ah, 7, Cc(255, 255, 255, 0.12f));
        { float ax = sx + gCP_a * aw; GlowRR(ax - 3.5f, ay - 3, 7, ah + 6, 3.5f, 0.6f); FillRR(ax - 3.5f, ay - 3, 7, ah + 6, 3.5f, Cc(255, 255, 255)); }
        unsigned cur2 = (unsigned)CPRef(gCPKey);
        float step = aw / 12.f;
        for (int k = 0; k < 12; k++) {                                   // palette
            float cx2 = sx + step * (k + 0.5f), cy2 = sy + 194; unsigned pc = (unsigned)XPAL[k];
            bool on = (pc & 0xFFFFFFu) == (cur2 & 0xFFFFFFu);
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx2, cy2), 8.f, 8.f), B(XCol((int)(pc | 0xFF000000u), gA)));
            rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx2, cy2), on ? 10.5f : 8.f, on ? 10.5f : 8.f), B(Cc(255, 255, 255, on ? 0.95f : 0.18f)), on ? 1.6f : 1.f);
        }
        Tracked(L"RECENT", sx, sy + 214, 8.5f, 1, Cc(110, 110, 110), 1.6f);
        if (gCPRecent.empty()) Txt(L"Colors you pick show up here", sx, sy + 228, aw, 20, 10.5f, 0, Cc(95, 95, 95));
        for (int k = 0; k < (int)gCPRecent.size() && k < 12; k++) {
            float cx2 = sx + step * (k + 0.5f), cy2 = sy + 239;
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx2, cy2), 8.f, 8.f), B(XCol((int)gCPRecent[k], gA)));
            rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx2, cy2), 8.f, 8.f), B(Cc(255, 255, 255, 0.2f)), 1.f);
        }
        break;
    }
    case T_CTAB: {
        static const int ic[9] = { IC_HOME, IC_SCREENS, IC_DISPLAY, IC_COLOR, IC_LOOKS, IC_PROFILES, IC_ZOOM, IC_RES, IC_XHAIR };
        float d = fabsf(gCPillSp.x - (14 + CSLOT[it.arg] * CTW)) / CTW, sel = Clamp01(1.f - d);
        bool glassPill = GlassUI() && PostLensOK(false);
        D2D1_COLOR_F c = sel > 0.5f ? (glassPill ? Cc(255, 255, 255) : Cc(0, 0, 0)) : Mix(110, 245, hv);
        DrawIcon(ic[it.arg], r.x + r.w / 2, r.y + r.h / 2 - 2.f * hv * (1.f - sel), 16.f + 1.5f * hv, c, 1.5f);
        break;
    }
    case T_XCOLOR: {
        unsigned c = (unsigned)gX.v[it.arg];
        float hx = r.x + 36, hw2 = 104, hy = r.y + 2, hh = r.h - 4, sx = hx + hw2 + 6, ax = sx + 44, aw = 50;
        Tracked(it.text, r.x, r.y + r.h / 2 - 6, 8.5f, 1, Cc(120, 120, 120), 1.2f);
        for (int i = 0; i < 26; i++) for (int j = 0; j < 4; j++)      // hue across, saturation down
            C->rt->FillRectangle(Rc(hx + i * hw2 / 26.f, hy + j * hh / 4.f, hw2 / 26.f + 0.6f, hh / 4.f + 0.6f), B(XCol((int)(0xFF000000u | HsvToRgb(i * 360.f / 26.f, 1.f - j * 0.8f / 3.f, 1.f)), gA)));
        StrokeRR(hx, hy, hw2, hh, 3, Cc(255, 255, 255, 0.25f + 0.3f * hv));
        { float h, sat, val; RgbToHsv(c, h, sat, val);
          if (val > 0.05f && sat > 0.05f) { float mxp = hx + h / 360.f * hw2, myp = hy + (1.f - sat) / 0.8f * hh; myp = std::max(hy, std::min(hy + hh, myp));
              C->rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(mxp, myp), 4.f, 4.f), B(Cc(0, 0, 0, 0.8f)), 2.5f);
              C->rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(mxp, myp), 4.f, 4.f), B(Cc(255, 255, 255)), 1.2f); } }
        for (int q = 0; q < 2; q++) {                                 // white / black
            float cxs = sx + 9 + q * 20, cys = r.y + r.h / 2; unsigned sc = q ? 0x000000u : 0xFFFFFFu;
            bool on = (c & 0xFFFFFFu) == sc;
            C->rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cxs, cys), 7.f, 7.f), B(XCol((int)(0xFF000000u | sc), gA)));
            C->rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cxs, cys), on ? 9.f : 7.f, on ? 9.f : 7.f), B(Cc(255, 255, 255, on ? 0.95f : 0.3f)), on ? 1.4f : 1.f);
        }
        for (int i = 0; i < 10; i++) for (int j = 0; j < 2; j++)      // opacity: checker + fade
            C->rt->FillRectangle(Rc(ax + i * aw / 10.f, hy + j * hh / 2.f, aw / 10.f, hh / 2.f), B(((i + j) & 1) ? Cc(70, 70, 70) : Cc(40, 40, 40)));
        for (int i = 0; i < 20; i++) C->rt->FillRectangle(Rc(ax + i * aw / 20.f, hy, aw / 20.f + 0.5f, hh), B(XCol((int)((c & 0xFFFFFFu) | 0xFF000000u), gA * i / 19.f)));
        StrokeRR(ax, hy, aw, hh, 3, Cc(255, 255, 255, 0.25f + 0.3f * hv));
        { float apx = ax + ((c >> 24) & 255) / 255.f * aw; FillRR(apx - 1.5f, hy - 2, 3, hh + 4, 1.5f, Cc(255, 255, 255)); }
        { float qx = r.x + r.w - 22, qy = r.y + 3, qs = r.h - 6;             // current color over a checker
          FillRR(qx, qy, qs, qs, 4, Cc(55, 55, 55)); FillRR(qx, qy, qs / 2, qs / 2, 0, Cc(85, 85, 85)); FillRR(qx + qs / 2, qy + qs / 2, qs / 2, qs / 2, 0, Cc(85, 85, 85));
          FillRR(qx, qy, qs, qs, 4, XCol((int)c, gA)); StrokeRR(qx, qy, qs, qs, 4, Cc(255, 255, 255, 0.4f)); }
        break;
    }
    case T_TUNPAD: DrawTunPad(it, hv); break;
    case T_BGGAL: BgGalDraw(it); break;
    case T_FONTGAL: FontGalDraw(it); break;
    case T_XPREV: break;                                             // drawn by the card; this item only takes input
    case T_XSW: {
        unsigned pc = (unsigned)XPAL[it.arg % 12], cc = XElCol();
        bool sel = (pc & 0xFFFFFFu) == (cc & 0xFFFFFFu);
        float cx2 = r.x + r.w / 2, cy2 = r.y + r.h / 2, rad = 9.f + 1.5f * hv;
        if (sel) { GlowCircle(cx2, cy2, rad, 0.7f); C->rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx2, cy2), rad + 3, rad + 3), B(Cc(255, 255, 255, 0.95f)), 1.5f); }
        C->rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx2, cy2), rad, rad), B(XCol((int)(pc | 0xFF000000u), gA)));
        C->rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx2, cy2), rad, rad), B(Cc(255, 255, 255, 0.25f)), 1.f);
        break;
    }
    case T_WHEEL: {
        Wheel& wh = gWh[it.arg];
        int n = WheelCount(it.arg);
        float cy = r.y + r.h / 2, R = WROW / WTH;
        bool act = wh.drag || hv > 0.02f;
        Plate(r.x, r.y, r.w, r.h, 12);
        GlowRR(r.x, r.y, r.w, r.h, 12, 0.08f + 0.22f * hv + (wh.drag ? 0.3f : 0.f));
        FillRR(r.x, r.y, r.w, r.h, 12, Cc(255, 255, 255, 0.022f + 0.015f * hv));
        StrokeRR(r.x, r.y, r.w, r.h, 12, Mix(38, 120, act ? std::max(hv, wh.drag ? 1.f : 0.f) : 0.f));
        float pulse = (gAnim && gAmbient) ? 0.5f + 0.5f * sinf(gTime * 2.4f) : 1.f;
        float pop = it.arg == 0 ? gSelPop : 0.f;
        float bx = r.x + 6, bw = r.w - 12, by = cy - WROW / 2;
        GlowRR(bx, by, bw, WROW, 9, 0.3f + 0.2f * pulse + 0.5f * pop);
        FillRR(bx, by, bw, WROW, 9, Cc(255, 255, 255, 0.075f + 0.06f * pop));
        StrokeRR(bx, by, bw, WROW, 9, Cc(255, 255, 255, 0.4f + 0.2f * pulse + 0.4f * pop));
        C->rt->PushAxisAlignedClip(Rc(r.x + 1, r.y + 1, r.w - 2, r.h - 2), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        DMode nat = NativeOf(gRM);
        bool curRes = WSel() && WSel()->w == gRCur.w && WSel()->h == gRCur.h;
        int k0 = std::max(0, (int)floorf(wh.pos) - 6), k1 = std::min(n - 1, (int)ceilf(wh.pos) + 6);
        for (int k = k0; k <= k1; k++) {
            float d = k - wh.pos, ang = d * WTH;
            if (fabsf(ang) > 1.42f) continue;
            float yy = cy + R * sinf(ang), sc = cosf(ang), cen = Clamp01(1.f - fabsf(d));
            float sA = gA; gA *= powf(sc, 1.8f);
            XF tf(D2D1::Matrix3x2F::Scale(D2D1::SizeF(1.f + 0.04f * cen, sc), D2D1::Point2F(r.x + r.w / 2, yy)));
            float px = 14.f + 4.f * cen;
            int st = cen > 0.5f ? 1 : 0;
            D2D1_COLOR_F col = Mix(110, 255, cen);
            if (it.arg == 0) {
                const WEnt& e = gWRes[k];
                bool isCur = e.w == gRCur.w && e.h == gRCur.h;
                Txt(std::to_wstring(e.w) + L" \u00D7 " + std::to_wstring(e.h), r.x + 20, yy - WROW / 2, 150, WROW, px, st, col);
                if (r.w >= 260) Txt(AspectText(e.w, e.h), r.x + 160, yy - WROW / 2, 54, WROW, 10.5f, 0, Mix(75, 165, cen));
                const wchar_t* tag = (e.w == nat.w && e.h == nat.h) ? L"NATIVE" : (e.custom ? (e.listed ? L"CUSTOM" : L"CUSTOM *") : nullptr);
                if (tag) {
                    float tw = TextW(tag, 8.f, 3, 1.2f) + 14, tx = r.x + r.w - 16 - tw, ty = yy - 8;
                    if (cen > 0.5f) { FillRR(tx, ty, tw, 16, 8, Cc(255, 255, 255, 0.92f)); TrackedC(tag, tx, ty, tw, 16, 8.f, 3, Cc(0, 0, 0), 1.2f); }
                    else { StrokeRR(tx, ty, tw, 16, 8, Mix(60, 140, cen)); TrackedC(tag, tx, ty, tw, 16, 8.f, 3, Mix(90, 180, cen), 1.2f); }
                }
                if (isCur) { GlowCircle(r.x + 10, yy, 2.f, 0.6f * cen + 0.2f); Circle(r.x + 10, yy, 2.5f, Cc(255, 255, 255)); }
            } else {
                int hz = gWHz[k];
                Txt(std::to_wstring(hz) + L" Hz", r.x, yy - WROW / 2, r.w, WROW, px, st, col, 1);
                if (curRes && hz == gRCur.hz) { GlowCircle(r.x + 14, yy, 2.f, 0.6f * cen + 0.2f); Circle(r.x + 14, yy, 2.5f, Cc(255, 255, 255)); }
            }
            gA = sA;
        }
        C->rt->PopAxisAlignedClip();
        if (n > 1) {                                                 // position rail
            float ty0 = r.y + 18, th = r.h - 36, f = Clamp01(wh.pos / (n - 1));
            FillRR(r.x + r.w - 5, ty0, 2, th, 1, Cc(38, 38, 38));
            FillRR(r.x + r.w - 5, ty0 + f * (th - 20), 2, 20, 1, Cc(255, 255, 255, 0.35f + 0.5f * (act ? 1.f : 0.f)));
        }
        if (n == 0) Txt(L"No modes reported", r.x, r.y, r.w, r.h, 12, 0, Cc(120, 120, 120), 1);
        break;
    }
    case T_LABEL: {
        std::wstring t = it.dyn ? it.dyn() : it.text;
        if (it.arg == 2) TxtWrap(t, r.x, r.y, r.w, r.h, 11, Cc(128, 128, 128));
        else if (it.arg == 1) Txt(t, r.x, r.y, r.w, r.h, 13, 1, Cc(255, 255, 255), (it.page == PG_GLOBAL || it.page == PG_COMPACT) ? 1 : 0);
        else if (it.arg == 4) Txt(t, r.x, r.y, r.w, r.h, 13, 1, Cc(255, 255, 255), 1);
        else if (it.arg == 5) Txt(t, r.x, r.y, r.w, r.h, 22, 2, Cc(255, 255, 255));
        else Txt(t, r.x, r.y, r.w, r.h, 13, 0, Cc(255, 255, 255));
        break;
    }
    }
}

static const wchar_t* PG_TITLE[NPAGES] = { L"Screens", L"Display", L"Color", L"Looks", L"Profiles", L"Zoom", L"Resolution", L"Crosshair" };
static const wchar_t* PG_SUB[NPAGES] = {
    L"Pick which screens change, and set driver-level GPU vibrance for each one.",
    L"Gamma-table tone and channel control per screen. Right-click any slider to type an exact value.",
    L"Color matrix layer: saturation up to 300%, hue, temperature and more. Borderless and windowed only.",
    L"Hover a look to preview it live on your screen. Click to keep it.",
    L"Per-game setups, share codes, and automatic switching by window title.",
    L"A click-through magnifier lens for distant detail. Off until you turn it on.",
    L"Scroll the wheels through every resolution and refresh rate your screen has, or add your own. Every change asks first.",
    L"A crosshair drawn on top of your game. Pick one from the library, change every detail and color, save your own and share codes." };

static void DrawCurveGraph(float x, float y, float w, float h) {
    for (int i = 1; i < 4; i++) FillRR(x + w * i / 4.f, y, 1, h, 0, Cc(255, 255, 255, 0.05f));
    for (int i = 1; i < 3; i++) FillRR(x, y + h * i / 3.f, w, 1, 0, Cc(255, 255, 255, 0.05f));
    Line(x, y + h, x + w, y, Cc(255, 255, 255, 0.12f), 1.f);
    static const int CL[3][3] = { { 255, 80, 80 }, { 80, 230, 120 }, { 90, 150, 255 } };
    for (int ch = 0; ch < 3; ch++) {
        ID2D1PathGeometry* pg = nullptr; if (FAILED(gD2D->CreatePathGeometry(&pg))) return;
        ID2D1GeometrySink* s = nullptr;
        if (SUCCEEDED(pg->Open(&s))) {
            for (int i = 0; i <= 64; i++) {
                float t = i / 64.f, v = CurveF(LG, ch, t);
                D2D1_POINT_2F p = D2D1::Point2F(x + t * w, y + h - v * h);
                if (i == 0) s->BeginFigure(p, D2D1_FIGURE_BEGIN_HOLLOW); else s->AddLine(p);
            }
            s->EndFigure(D2D1_FIGURE_END_OPEN); s->Close(); s->Release();
            C->rt->DrawGeometry(pg, B(Cc(CL[ch][0], CL[ch][1], CL[ch][2], 0.9f)), 1.6f, gRound);
        }
        pg->Release();
    }
}
static void DrawHueMap(float x, float y, float w) {
    MAGFX fx; BuildMatF(LM, fx);
    const int N = 72; float sw = w / N;
    for (int i = 0; i < N; i++) {
        int c[3]; HsvRGB(i / (float)N, c);
        FillRR(x + i * sw, y, sw + 0.6f, 24, 0, Cc(c[0], c[1], c[2]));
        int o[3]; PreviewRGBF(LG, gLiveMagOn, fx, c[0], c[1], c[2], o);
        FillRR(x + i * sw, y + 32, sw + 0.6f, 24, 0, Cc(o[0], o[1], o[2]));
    }
    Tracked(L"IN", x - 30, y + 5, 9, 1, Cc(120, 120, 120), 1.5f);
    Tracked(L"OUT", x - 30, y + 37, 9, 1, Cc(120, 120, 120), 1.5f);
}

static void DrawLogo(float x, float y) {
    {
        float e = gAnim ? EaseBack(gIntroT / 0.55f) : 1.f, sA = gA;
        gA = sA * (gAnim ? Clamp01(gIntroT / 0.25f) : 1.f);
        float s = 28.f * (0.55f + 0.45f * e);
        MarkIcon(x + 14 - s / 2, y + 14 - s / 2, s, true);
        gA = sA;
    }
    const wchar_t* word = L"VITALITY"; float tx = x + 40;
    for (int i = 0; word[i]; i++) {
        std::wstring ch(1, word[i]);
        float e = gAnim ? Ease((gIntroT - 0.12f - i * 0.045f) / 0.4f) : 1.f;
        float sA = gA; gA = sA * e;
        float ty = y + 1 + (1.f - e) * 10.f;
        TrackedGlow(ch, tx, ty, 19, 3, 0.9f, 0);
        Tracked(ch, tx, ty, 19, 3, Cc(255, 255, 255), 0);
        gA = sA;
        tx += TextW(ch, 19, 3, 0) + 3.2f;
    }
}
static void DrawParticles(float x0, float y0, float w, float h) {
    if (!gAmbient || !gAnim) return;
    for (auto& p : PT) {
        float px = x0 + fmodf(p.x + gParOX * 1.7f + 8000.f, w), py = y0 + fmodf(p.y + gParOY * 1.7f + 8000.f, h);
        float tw = 0.55f + 0.45f * sinf(gTime * p.f * 2.3f + p.ph);
        Circle(px, py, p.r, Wa(p.a * tw * gA));
        if (p.r > 1.5f) Radial(px, py, p.r * 5.f, p.a * tw * 0.6f * gA);
    }
}
static void DrawAmbient(float cx, float cy, float rx, float ry, float base) {
    if (!gAmbient || !gAnim) return;
    for (int i = 0; i < 3; i++) {
        float bx = cx + sinf(gTime * 0.11f + i * 2.1f) * rx - gParOX * 2.5f, by = cy + cosf(gTime * 0.083f + i * 1.7f) * ry - gParOY * 2.5f;
        Radial(bx, by, base + base * 0.23f * sinf(gTime * 0.13f + i), 0.05f);
    }
}
static float Stag(int k) { if (!gAnim) return 1.f; return Ease((gPageClock - k * 0.05f) / 0.38f); }
static void DrawPageContents(int page) {
    float baseA = gA; int k = 0;
    for (int c = 0; c < (int)CARDS.size(); c++) if (CARDS[c].page == page) {
        const CardDef& cd = CARDS[c];
        if (page == PG_COMPACT && (cd.r.x + gParOX > CW || cd.r.x + cd.r.w + gParOX < 0 || cd.r.y + gParOY > CH || cd.r.y + cd.r.h + gParOY < CTOP - 40)) continue;
        float e = Stag(k++), hv = c < (int)gCardHov.size() ? gCardHov[c] : 0.f;
        XF xf(D2D1::Matrix3x2F::Translation(0, (1.f - e) * 20.f - 2.5f * hv));
        gA = baseA * e;
        GlowRR(cd.r.x, cd.r.y, cd.r.w, cd.r.h, 14, 0.2f * hv);
        bool gp = GlassPanel(cd.r.x, cd.r.y, cd.r.w, cd.r.h, 14, true);
        if (gp) { if (hv > 0.01f) FillRR(cd.r.x, cd.r.y, cd.r.w, cd.r.h, 14, Cc(255, 255, 255, 0.045f * hv)); GlassShine(cd.r.x, cd.r.y, cd.r.w, cd.r.h, 14, hv); }
        else {                                                          // no backdrop (see-through window): tinted glass card with its own edge
            FillRR(cd.r.x, cd.r.y, cd.r.w, cd.r.h, 14, Cc(11 + (int)(4 * hv), 11 + (int)(4 * hv), 11 + (int)(4 * hv), GCard()));
            if (GlassOn()) FillRR(cd.r.x + 14, cd.r.y + 1, cd.r.w - 28, 1, 0, Cc(255, 255, 255, 0.10f + 0.08f * hv));
            StrokeRR(cd.r.x, cd.r.y, cd.r.w, cd.r.h, 14, GlassOn() ? Cc(255, 255, 255, 0.10f + 0.12f * hv) : Mix(34, 70, hv));
        }
        Spotlight(cd.r.x, cd.r.y, cd.r.w, cd.r.h, 14);
        Tracked(cd.title, cd.r.x + 18, cd.r.y + 13, 10.5f, 1, Cc(125, 125, 125), 2.2f);
        if (cd.title == L"RESPONSE CURVE") DrawCurveGraph(cd.r.x + 18, cd.r.y + 40, cd.r.w - 36, cd.r.h - 56);
        if (cd.title == L"LENS PREVIEW") {
            float mw = 192, mh = 108, mx = cd.r.x + 18, my = cd.r.y + 30;
            StrokeRR(mx, my, mw, mh, 6, Cc(80, 80, 80));
            FillRR(mx + 1, my + 1, mw - 2, mh - 2, 5, Cc(255, 255, 255, 0.03f));
            float ref = MON.empty() ? 1920.f : (float)(MON[0].rc.right - MON[0].rc.left);
            float k = mw / std::max(320.f, ref);
            float lw = std::min(mw - 6, gZoomW * k), lh = std::min(mh - 6, gZoomH * k);
            float lx = mx + (mw - lw) / 2, ly = std::max(my + 3, std::min(my + mh - lh - 3, my + (mh - lh) / 2 + gZoomOffY * k));
            float pulse = (gAmbient && gAnim) ? 0.5f + 0.5f * sinf(gTime * 2.2f) : 1.f;
            GlowRR(lx, ly, lw, lh, gZoomCircle ? std::min(lw, lh) / 2 : 6, 0.25f + 0.35f * pulse * (gZoomBorder / 100.f));
            float rr = gZoomCircle ? std::min(lw, lh) / 2 : 6;
            FillRR(lx, ly, lw, lh, rr, Cc(255, 255, 255, 0.08f));
            {   // faux magnified detail: rings that scale with the zoom level
                C->rt->PushAxisAlignedClip(Rc(lx, ly, lw, lh), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                float z = gZoomLvl / 10.f, ccx = lx + lw / 2, ccy = ly + lh / 2;
                for (int q = 1; q <= 4; q++) C->rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(ccx, ccy), q * 3.f * z, q * 3.f * z), B(Cc(255, 255, 255, 0.35f - q * 0.06f)), 1.f);
                C->rt->PopAxisAlignedClip();
            }
            StrokeRR(lx, ly, lw, lh, rr, Cc(255, 255, 255, 0.9f));
            Txt(F(L"%d.", gZoomLvl / 10) + std::to_wstring(gZoomLvl % 10) + L"x", mx, my + mh + 4, mw, 14, 10, 1, Cc(150, 150, 150), 1);
            TxtWrap(gZoomOn ? (gZoomFollow ? L"The lens glides with your cursor and magnifies whatever is under it. Games that lock the cursor to the middle keep it there. Borderless or windowed only."
                                           : L"Hold your zoom key in a game running borderless or windowed. Exclusive fullscreen is not supported because the lens is drawn on top by Windows.")
                            : L"Zoom is off. Turn on Enable zoom, set your key, then press Test lens to see it.",
                    cd.r.x + 232, cd.r.y + 34, 420, 40, 11.5f, Cc(200, 200, 200));
            TxtWrap(L"Fair play: magnifying the screen is a gameplay advantage in many competitive games and may break their rules. Use it where it's allowed.",
                    cd.r.x + 232, cd.r.y + 80, 420, 40, 10.5f, Cc(125, 125, 125));
        }
        if (cd.title == L"HUE MAP") DrawHueMap(cd.r.x + 52, cd.r.y + 42, cd.r.w - 70);
        if (cd.title == L"LIVE PREVIEW" && cd.page == 7) DrawXPreview(cd.r.x + 18, cd.r.y + 28, cd.r.w - 36, 140);
        if (cd.title == L"CROSSHAIR" && cd.page == PG_COMPACT) DrawXPreview(cd.r.x + 8, cd.r.y + 34, cd.r.w - 16, 104);
        if (cd.title == L"RESOLUTION" && cd.page == 6) {
            Txt(std::to_wstring(gWRes.size()) + L" SIZES", cd.r.x + 18 + TextW(L"RESOLUTION", 10.5f, 1, 2.2f) + 10, cd.r.y + 11, 120, 16, 10, 0, Cc(85, 85, 85));
            Tracked(L"REFRESH", cd.r.x + 330, cd.r.y + 13, 10.5f, 1, Cc(125, 125, 125), 2.2f);
            Tracked(L"PREVIEW", cd.r.x + 498, cd.r.y + 13, 10.5f, 1, Cc(125, 125, 125), 2.2f);
            const WEnt* e = WSel(); int hz = WSelHz();
            DMode nat = NativeOf(gRM);
            float arN = nat.w ? (float)nat.w / nat.h : 16.f / 9.f;
            float x0 = cd.r.x + 498, y0 = cd.r.y + 38, bw = 150, bh = bw / arN;
            if (bh > 90) { bh = 90; bw = bh * arN; }
            float bx = x0, by = y0 + (92 - bh) / 2;
            StrokeRR(bx - 4, by - 4, bw + 8, bh + 8, 7, Cc(64, 64, 64));
            FillRR(bx - 3, by - 3, bw + 6, bh + 6, 6, Cc(10, 10, 10));
            FillRR(bx + bw / 2 - 14, by + bh + 4, 28, 5, 2, Cc(48, 48, 48));          // stand
            float iw = bw * gPvW, ih = bh * gPvH, ix = bx + (bw - iw) / 2, iy = by + (bh - ih) / 2;
            GlowRR(ix, iy, iw, ih, 2, 0.3f + 0.4f * gSelPop);
            FillRR(ix, iy, iw, ih, 2, Cc(255, 255, 255, 0.09f + 0.06f * gSelPop));
            if (e) {                                                  // pixel grid: denser = more pixels
                C->rt->PushAxisAlignedClip(Rc(ix, iy, iw, ih), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                int cols = std::max(4, std::min(40, e->w / 120)), rows = std::max(3, std::min(30, e->h / 120));
                for (int q = 1; q < cols; q++) Line(ix + iw * q / cols, iy, ix + iw * q / cols, iy + ih, Cc(255, 255, 255, 0.09f), 1.f);
                for (int q = 1; q < rows; q++) Line(ix, iy + ih * q / rows, ix + iw, iy + ih * q / rows, Cc(255, 255, 255, 0.09f), 1.f);
                float sweep = gAnim ? fmodf(gTime * 0.35f, 1.f) : 0.5f;
                FillRR(ix, iy + ih * sweep - 1, iw, 2, 0, Cc(255, 255, 255, 0.12f));
                C->rt->PopAxisAlignedClip();
            }
            StrokeRR(ix, iy, iw, ih, 2, Cc(255, 255, 255, 0.9f));
            float tx = bx + bw + 20, tw = x0 + 338 - tx;
            if (e) {
                float s2 = 1.f + 0.06f * gSelPop;
                { XF pp(D2D1::Matrix3x2F::Scale(D2D1::SizeF(s2, s2), D2D1::Point2F(tx, y0 + 10)));
                  Txt(std::to_wstring(e->w) + L" \u00D7 " + std::to_wstring(e->h), tx, y0, tw + 40, 22, 17, 1, Cc(255, 255, 255)); }
                bool full = fabsf((float)e->w / e->h - arN) < 0.01f;
                Txt(AspectText(e->w, e->h) + (full ? L"" : (gResStretch ? L"  \u00B7  STRETCHED" : L"  \u00B7  BLACK BARS")), tx, y0 + 26, tw + 40, 16, 10.5f, 1, Cc(160, 160, 160));
                long long np = (long long)nat.w * nat.h, sp2 = (long long)e->w * e->h;
                int pct = np > 0 ? (int)llroundf(100.f - 100.f * (float)sp2 / (float)np) : 0;
                Txt(pct > 0 ? F(L"%d%% fewer pixels to draw", pct) : (pct < 0 ? F(L"%d%% more pixels than native", -pct) : std::wstring(L"Native pixels")), tx, y0 + 44, tw + 40, 16, 10.5f, 0, Cc(125, 125, 125));
                if (hz > 0) { wchar_t fb[48]; swprintf(fb, 48, L"%d Hz  \u00B7  %.1f ms a frame", hz, 1000.f / hz); Txt(fb, tx, y0 + 62, tw + 40, 16, 10.5f, 0, Cc(125, 125, 125)); }
                if (!e->listed) Txt(L"* add in your GPU driver first", tx, y0 + 80, tw + 40, 14, 9.5f, 0, Cc(150, 150, 150));
            }
        }
        for (int i = 0; i < (int)IT.size(); i++) if (IT[i].card == c && ItemVisible(IT[i])) DrawItem(IT[i], i);
    }
    for (int i = 0; i < (int)IT.size(); i++) {
        Item& it = IT[i];
        if (it.page != page || it.card >= 0 || !ItemVisible(it)) continue;
        if (page == PG_COMPACT && it.r.y < CTOP) continue;
        float e = Stag(it.t == T_LOOK ? it.arg / 2 + 1 : k);
        float ss = it.t == T_LOOK ? 0.94f + 0.06f * EaseBack((gPageClock - (it.arg / 2 + 1) * 0.05f) / 0.45f) : 1.f;
        XF xf(D2D1::Matrix3x2F::Scale(D2D1::SizeF(ss, ss), D2D1::Point2F(it.r.x + it.r.w / 2, it.r.y + it.r.h / 2)) * D2D1::Matrix3x2F::Translation(0, (1.f - e) * 20.f));
        gA = baseA * e;
        DrawItem(it, i);
    }
    gA = baseA;
}

static void HeaderSweep(float w, float y) {
    if (!gAmbient || !gAnim || !C->lin) return;
    float ph = fmodf(gTime, 7.f) / 1.6f;
    if (ph >= 1.f) return;
    float sx = -200 + ph * (w + 400);
    C->lin->SetStartPoint(D2D1::Point2F(sx - 180, 0)); C->lin->SetEndPoint(D2D1::Point2F(sx + 180, 0)); C->lin->SetOpacity(0.55f);
    C->rt->FillRectangle(D2D1::RectF(0, y, w, y + 1), C->lin);
}
static void DrawRippleAndCompare(float w) {
    if (gRipT < 1.f) {
        C->rt->PushAxisAlignedClip(Rc(gRipX, gRipY, gRipW, gRipH), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        float R = Ease(gRipT) * std::max(gRipW, gRipH) * 1.3f;
        Circle(gRipPX, gRipPY, R, Wa(0.28f * (1.f - gRipT)));
        C->rt->PopAxisAlignedClip();
    }
    if (gCmpT > 0.01f) {
        float e = Ease(gCmpT), pw = 190, px = (gCompact ? 0.f : SBW) + (w - (gCompact ? 0.f : SBW) - pw) / 2, py = (gCompact ? 58.f : HDR + 12) - (1.f - e) * 10;
        float sA = gA; gA = e;
        GlowRR(px, py, pw, 28, 14, 0.8f);
        FillRR(px, py, pw, 28, 14, Cc(255, 255, 255));
        TrackedC(L"SHOWING ORIGINAL", px, py, pw, 28, 10.5f, 3, Cc(0, 0, 0), 1.8f);
        gA = sA;
    }
}
static int gNumLastIdx = -1;
static void DrawNumEdit() {
    if (gNumIdx >= 0) gNumLastIdx = gNumIdx;
    int idx = gNumIdx >= 0 ? gNumIdx : gNumLastIdx;
    if (gNumT <= 0.01f || idx < 0 || idx >= (int)IT.size()) return;
    const Item& it = IT[idx];
    bool par = it.page < NPAGES || (it.page == PG_COMPACT && it.r.y >= CTOP);
    float ox = par ? gParOX : 0.f, oy = par ? gParOY : 0.f;
    float bw = 178, bh = 78;
    float bx = std::max(8.f, std::min(LWd() - bw - 8, it.r.x + it.r.w - bw + ox));
    float by = it.r.y - bh - 4 + oy;
    if (by < 60) by = it.r.y + it.r.h + 4 + oy;
    float e = Ease(gNumT), sA = gA; gA = e;
    XF xf(D2D1::Matrix3x2F::Scale(D2D1::SizeF(0.92f + 0.08f * e, 0.92f + 0.08f * e), D2D1::Point2F(bx + bw - 30, by + bh)));
    GlowRR(bx, by, bw, bh, 12, 0.7f);
    bool gl = GlassPanel(bx, by, bw, bh, 14, true);
    if (!gl) { FillRR(bx, by, bw, bh, 12, Cc(10, 10, 10)); StrokeRR(bx, by, bw, bh, 12, Cc(255, 255, 255, 0.55f)); }
    Tracked(L"EXACT VALUE", bx + 14, by + 10, 9, 1, Cc(gl ? 200 : 140, gl ? 200 : 140, gl ? 200 : 140), 1.8f);
    float ix = bx + 12, iy = by + 28, iw = bw - 24, ih = 28;
    if (gl) { FillRR(ix, iy, iw, ih, ih / 2, Cc(0, 0, 0, 0.32f)); StrokeRR(ix, iy, iw, ih, ih / 2, Cc(255, 255, 255, 0.35f)); }   // a glass well for the number
    else { FillRR(ix, iy, iw, ih, 7, Cc(22, 22, 22)); StrokeRR(ix, iy, iw, ih, 7, Cc(255, 255, 255, 0.85f)); }
    std::wstring t = gNumIdx >= 0 ? gNumBuf : std::wstring();
    float tw = t.empty() ? 0.f : TextW(t, 15, 1, 0);
    if (gNumSel && !t.empty()) FillRR(ix + 9, iy + 5, tw + 3, ih - 10, 3, Cc(255, 255, 255, 0.22f));
    if (!t.empty()) Txt(t, ix + 10, iy, iw - 20, ih, 15, 1, Cc(255, 255, 255));
    FillRR(ix + 11 + tw, iy + 6, 1.6f, ih - 12, 0.8f, Cc(255, 255, 255, 0.55f + 0.45f * cosf(gCaretT * 5.5f)));
    int lo = it.toDisp ? it.toDisp(it.amn) : it.amn, hi = it.toDisp ? it.toDisp(it.amx) : it.amx;
    Txt(std::to_wstring(lo) + L" to " + std::to_wstring(hi) + L"   \u00B7   Enter", bx + 14, by + 58, bw - 28, 14, 9.5f, 0, Cc(110, 110, 110));
    gA = sA;
}
static void DrawNote(float w, float yb) {
    if (gNoteT <= 0.01f) return;
    float e = Ease(gNoteT), sA = gA; gA = e;
    float tw = TextW(gNoteTitle, 9.5f, 3, 1.6f), vw = TextW(gNoteValue, 12.5f, 1, 0);
    float pw = tw + vw + 52, ph = 32, px = (w - pw) / 2 + (gCompact ? 0.f : SBW / 2), py = yb - ph - 14 + (1.f - e) * 14.f;
    GlowRR(px, py, pw, ph, 16, 0.8f);
    FillRR(px, py, pw, ph, 16, Cc(255, 255, 255));
    Circle(px + 16, py + ph / 2, 3, Cc(0, 0, 0));
    Tracked(gNoteTitle, px + 28, py + (ph - 9.5f * 1.4f) / 2, 9.5f, 3, Cc(0, 0, 0, 0.6f), 1.6f);
    Txt(gNoteValue, px + 28 + tw + 8, py, vw + 4, ph, 12.5f, 1, Cc(0, 0, 0));
    gA = sA;
}
static bool WizItemOn(const Item& it) { return it.smask == 0 || ((it.smask >> gWizStep) & 1); }
static void DrawWizardOverlay() {
    if (gWizSp.x <= 0.003f && !gWiz) return;
    float e = Clamp01(gWizSp.x), s = 0.93f + 0.07f * gWizSp.x;
    FillRR(0, 0, LWd(), LHt(), 0, D2D1::ColorF(0, 0, 0, 0.78f * e));
    XF pan(D2D1::Matrix3x2F::Scale(D2D1::SizeF(s, s), D2D1::Point2F(WZX + WZW / 2, WZY + WZH / 2)));
    float sA = gA; gA = e;
    GlowRR(WZX, WZY, WZW, WZH, 18, 0.5f);
    FillRR(WZX, WZY, WZW, WZH, 18, Cc(9, 9, 9));
    StrokeRR(WZX, WZY, WZW, WZH, 18, Cc(68, 68, 68));
    static const wchar_t* STEPN[5] = { L"REFERENCE", L"WHITE", L"BRIGHTNESS", L"SHADOWS", L"DONE" };
    Txt(L"Match screens", WZX + 30, WZY + 16, 400, 40, 26, 2, Cc(255, 255, 255));
    Tracked(L"STEP " + std::to_wstring(std::min(gWizStep + 1, 5)) + L" OF 5  \u00B7  " + STEPN[gWizStep], WZX + 32, WZY + 60, 10.5f, 1, Cc(125, 125, 125), 2.2f);
    // progress: five nodes joined by a line that fills with a spring
    {
        float x0 = WZX + WZW - 330, x1 = WZX + WZW - 40, y = WZY + 40;
        FillRR(x0, y - 1, x1 - x0, 2, 1, Cc(45, 45, 45));
        float f = Clamp01(gWizProg.x / 4.f);
        FillRR(x0, y - 1, (x1 - x0) * f, 2, 1, Cc(255, 255, 255));
        for (int i = 0; i < 5; i++) {
            float cx = x0 + (x1 - x0) * i / 4.f; bool done = i <= gWizStep;
            if (i == gWizStep) GlowCircle(cx, y, 6, 0.8f);
            Circle(cx, y, i == gWizStep ? 6.f : 4.5f, done ? Cc(255, 255, 255) : Cc(60, 60, 60));
            Tracked(STEPN[i], cx - TextW(STEPN[i], 8, 1, 1.2f) / 2, y + 12, 8, 1, done ? Cc(170, 170, 170) : Cc(80, 80, 80), 1.2f);
        }
    }
    Tracked(gWizStep == 0 ? L"CHOOSE YOUR REFERENCE SCREEN" : (gWizStep < 4 ? L"SCREEN TO ADJUST" : L"YOUR SCREENS"), WZX + 30, WZY + 106, 10.5f, 1, Cc(125, 125, 125), 2.2f);
    for (int i = 0; i < (int)IT.size(); i++) if (IT[i].page == PG_WIZ && IT[i].t == T_WIZMON) DrawItem(IT[i], i);
    DivLine(WZX + 30, WZY + 214, WZW - 60, 1, Cc(32, 32, 32));
    static const wchar_t* HELP[5] = {
        L"Pick the screen that looks best to you. The other screens will be matched to it.\n\nBefore you start, set every monitor's own brightness to a similar level in its on-screen menu. Profiles are paused while the wizard is open, and a test panel appears on each screen.",
        L"Every screen shows a white panel. Move Warmth until the adjusted screen's white has the same yellow or blue tint as the reference. Then use Tint to remove any green or pink cast.\n\nLook from your normal seat, and glance back and forth rather than staring.",
        L"Left half white, right half gray. Lower White level until both whites look equally bright as the reference, then set Gamma so the grays match.\n\nA screen can only be dimmed to match, so match to the dimmest whites.",
        L"Dark gray bars on black. Adjust Black level until the same number of bars is visible as on the reference, and the darkest bar looks equally faint.",
        L"Done. Matching sits under every profile and works in exclusive fullscreen. Each screen keeps its own correction.\n\nTurn it off any time here or in Settings, or run the wizard again to fine-tune." };
    float te = gAnim ? Ease(gWizStepT / 0.3f) : 1.f;
    {
        XF st(D2D1::Matrix3x2F::Translation((1.f - te) * 16.f, 0));
        gA = e * te;
        if (gWizStep >= 1 && gWizStep <= 3 && MON.size() > 1 && gWizTgt == gWizRef)
            TxtWrap(L"Pick a screen other than the reference above.", WZX + 30, WZY + 236, 400, 40, 12, Cc(200, 200, 200));
        if (gWizStep == 0) TxtWrap(MON.size() > 1 ? L"Click a screen above to make it the reference." : L"Only one screen is connected, so you can still use the steps to correct its white balance and shadows.", WZX + 30, WZY + 240, 400, 60, 12.5f, Cc(210, 210, 210));
        TxtWrap(HELP[gWizStep], WZX + 470, WZY + 236, WZW - 500, 200, 11.5f, Cc(140, 140, 140));
        for (int i = 0; i < (int)IT.size(); i++) {
            const Item& it = IT[i];
            if (it.page != PG_WIZ || it.t == T_WIZMON || !WizItemOn(it)) continue;
            if (it.t == T_SLIDER && (gWizTgt < 0 || (gWizTgt == gWizRef && MON.size() > 1))) continue;
            DrawItem(IT[i], i);
        }
    }
    DrawNumEdit();
    gA = sA;
}
static void DrawShareOverlay() {
    if (gShareSp.x <= 0.003f && !gShare) return;
    float e = Clamp01(gShareSp.x), s = 0.93f + 0.07f * gShareSp.x;
    FillRR(0, 0, LWd(), LHt(), 0, D2D1::ColorF(0, 0, 0, 0.72f * e));
    XF pan(D2D1::Matrix3x2F::Scale(D2D1::SizeF(s, s), D2D1::Point2F(SHX + SHW / 2, SHY + SHH / 2)));
    float sA = gA; gA = e;
    GlowRR(SHX, SHY, SHW, SHH, 16, 0.5f);
    FillRR(SHX, SHY, SHW, SHH, 16, Cc(9, 9, 9));
    StrokeRR(SHX, SHY, SHW, SHH, 16, Cc(68, 68, 68));
    Txt(L"Share preset", SHX + 30, SHY + 16, 400, 40, 26, 2, Cc(255, 255, 255));
    Txt(P[cur].name, SHX + 260, SHY + 16, SHW - 290, 40, 14, 1, Cc(150, 150, 150), 2);
    Tracked(L"SEND THIS CODE OR FILE", SHX + 30, SHY + 70, 10.5f, 1, Cc(125, 125, 125), 2.2f);
    FillRR(SHX + 30, SHY + 92, SHW - 60, 90, 10, Cc(16, 16, 16));
    StrokeRR(SHX + 30, SHY + 92, SHW - 60, 90, 10, Cc(52, 52, 52));
    TxtWrap(gShareCode, SHX + 46, SHY + 104, SHW - 92, 70, 12.5f, Cc(225, 225, 225));
    Txt(L"Works with any Vitality. GPU vibrance is shared as a percentage, so it adapts to NVIDIA or AMD.", SHX + 360, SHY + 196, SHW - 390, 32, 10.5f, 0, Cc(115, 115, 115));
    DivLine(SHX + 30, SHY + 248, SHW - 60, 1, Cc(32, 32, 32));
    Tracked(L"IMPORT A PRESET", SHX + 30, SHY + 266, 10.5f, 1, Cc(125, 125, 125), 2.2f);
    TxtWrap(L"Copy a friend's VITALITY- code and press Paste code, or open their .vitality file. You can also drop a .vitality file anywhere on this window.", SHX + 360, SHY + 292, SHW - 390, 48, 10.5f, Cc(115, 115, 115));
    for (int i = 0; i < (int)IT.size(); i++) if (IT[i].page == PG_SHARE) DrawItem(IT[i], i);
    gA = sA;
}
static Spring gUpdSp;
static void DrawUpdOverlay() {
    if ((gUpdSp.x <= 0.003f && !gUpdAsk) || gCompact) return;
    float e = Clamp01(gUpdSp.x), sc = 0.92f + 0.08f * gUpdSp.x;
    FillRR(0, 0, LWd(), LHt(), 0, D2D1::ColorF(0, 0, 0, 0.55f * e));
    XF pan(D2D1::Matrix3x2F::Scale(D2D1::SizeF(sc, sc), D2D1::Point2F(SHX + SHW / 2, SHY + SHH / 2)));
    float sA = gA; gA = e;
    GlowRR(SHX, SHY, SHW, SHH, 22, 0.6f);
    if (!GlassPanel(SHX, SHY, SHW, SHH, 22, true)) { FillRR(SHX, SHY, SHW, SHH, 22, Cc(10, 10, 12)); StrokeRR(SHX, SHY, SHW, SHH, 22, Cc(70, 70, 70)); }
    else FillRR(SHX, SHY, SHW, SHH, 22, Cc(0, 0, 0, 0.30f));
    float t = gTime;                                                    // a slow ring of light around the version badge
    for (int i = 0; i < 3; i++) { float ph = fmodf(t * 0.6f + i / 3.f, 1.f); StrokeRR(SHX + 40 - ph * 10, SHY + 44 - ph * 10, 84 + ph * 20, 84 + ph * 20, 26 + ph * 10, Cc(255, 255, 255, 0.35f * (1.f - ph)), 1.5f); }
    GlowRR(SHX + 40, SHY + 44, 84, 84, 26, 0.8f);
    FillRR(SHX + 40, SHY + 44, 84, 84, 26, Cc(255, 255, 255, 0.92f));
    Txt(L"NEW", SHX + 40, SHY + 56, 84, 24, 12, 1, Cc(0, 0, 0), 1);
    Txt(gUpdTag, SHX + 40, SHY + 76, 84, 40, 20, 1, Cc(0, 0, 0), 1);
    Txt(L"An update is ready", SHX + 150, SHY + 44, SHW - 190, 40, 28, 2, Cc(255, 255, 255));
    Txt(L"You have " + std::wstring(APP_VER) + L".  Vitality " + gUpdTag + L" is out.", SHX + 152, SHY + 90, SHW - 190, 24, 14, 0, Cc(225, 225, 225));
    std::wstring line = gUpdDl == 1 ? F(L"Downloading...  %d%%", (int)(gUpdProg * 100.f)) : gUpdDl == 2 ? std::wstring(L"Ready. Restart to finish: your settings and profiles stay.")
                      : gUpdDl == 3 ? gUpdErr : std::wstring(L"Update now and Vitality downloads it, swaps it in and restarts. Takes a few seconds.");
    TxtWrap(line, SHX + 152, SHY + 128, SHW - 190, 60, 13, gUpdDl == 3 ? Cc(255, 160, 150) : Cc(190, 190, 190));
    if (gUpdDl == 1 || gUpdDl == 2) {                                   // progress: a glass tube filling with light
        float bx = SHX + 152, by = SHY + 200, bw = SHW - 192, bh = 12, pr = gUpdDl == 2 ? 1.f : (float)gUpdProg;
        FillRR(bx, by, bw, bh, bh / 2, Cc(0, 0, 0, 0.35f));
        if (pr > 0.f) { GlowRR(bx, by, std::max(bh, bw * pr), bh, bh / 2, 0.7f); FillRR(bx, by, std::max(bh, bw * pr), bh, bh / 2, Cc(255, 255, 255, 0.95f)); }
        float sx = bx + fmodf(t * 220.f, bw + 80.f) - 40.f;            // shimmer
        if (gUpdDl == 1) FillRR(std::max(bx, sx), by, std::min(40.f, bx + bw - std::max(bx, sx)), bh, bh / 2, Cc(255, 255, 255, 0.25f));
        StrokeRR(bx, by, bw, bh, bh / 2, Cc(255, 255, 255, 0.18f), 1.f);
    }
    for (int i = 0; i < (int)IT.size(); i++) if (IT[i].page == PG_UPD) DrawItem(IT[i], i);
    gA = sA;
}
static void DrawResConfirm() {
    if (gResT <= 0.003f && !gResConfirm) return;
    float e = Clamp01(gResT), s = 0.93f + 0.07f * e;
    FillRR(0, 0, LWd(), LHt(), 0, D2D1::ColorF(0, 0, 0, 0.74f * e));
    XF pan(D2D1::Matrix3x2F::Scale(D2D1::SizeF(s, s), D2D1::Point2F(RCX + RCW / 2, RCY + RCH / 2)));
    float sA = gA; gA = e;
    GlowRR(RCX, RCY, RCW, RCH, 16, 0.6f);
    FillRR(RCX, RCY, RCW, RCH, 16, Cc(9, 9, 9));
    StrokeRR(RCX, RCY, RCW, RCH, 16, Cc(68, 68, 68));
    Txt(L"Keep this display mode?", RCX + 30, RCY + 20, RCW - 60, 36, 24, 2, Cc(255, 255, 255));
    Txt(gResDesc, RCX + 30, RCY + 62, RCW - 60, 20, 13, 1, Cc(200, 200, 200));
    int left = gResConfirm ? std::max(0, (int)((long)(gResUntil - GetTickCount()) + 999) / 1000) : 0;
    float f = gResConfirm ? Clamp01((float)(long)(gResUntil - GetTickCount()) / 15000.f) : 0.f;
    Txt(L"Changing back in " + std::to_wstring(left) + L" s if you don't answer.", RCX + 30, RCY + 92, RCW - 60, 18, 11.5f, 0, Cc(125, 125, 125));
    float bx = RCX + 30, bw = RCW - 60, by = RCY + 128;
    FillRR(bx, by - 1, bw, 2, 1, Cc(44, 44, 44));
    FillRR(bx, by - 1, bw * f, 2, 1, Cc(255, 255, 255));
    GlowCircle(bx + bw * f, by, 4, 0.8f);
    Circle(bx + bw * f, by, 4, Cc(255, 255, 255));
    Txt(L"Enter keeps it, Esc changes back.", RCX + 30, RCY + 142, RCW - 60, 18, 10.5f, 0, Cc(100, 100, 100));
    for (int i = 0; i < (int)IT.size(); i++) if (IT[i].page == PG_RESC) DrawItem(IT[i], i);
    gA = sA;
}
// A floating card: deep shadow, soft rim light, spring pop.
static void FloatCard(RF r, float e, float rad) {
    GlowRR(r.x, r.y + 8, r.w, r.h, rad, 0.5f * e);
    FillRR(r.x - 6, r.y + 10, r.w + 12, r.h + 8, rad + 6, Cc(0, 0, 0, 0.45f));
    if (!GlassPanel(r.x, r.y, r.w, r.h, rad, true)) FillRR(r.x, r.y, r.w, r.h, rad, Cc(13, 13, 14, GlassOn() ? 0.62f + 0.34f * GBg() : 0.985f));
    FillRR(r.x + 1, r.y + 1, r.w - 2, 44, rad, Cc(255, 255, 255, 0.025f));
    StrokeRR(r.x, r.y, r.w, r.h, rad, Cc(255, 255, 255, 0.13f));
}
// ---- best colors tuner: test patterns and overlay
static ID2D1BitmapBrush* gTunStripe[4] = {}; static void* gTunStripeOwner = nullptr; static float gTunStripeS = 0.f;
static ID2D1Brush* TunStripes(int ch) {                                // 1-pixel alternating lines in real device pixels (gamma test)
    if (gTunStripeOwner != RtTok(C->rt) || gTunStripeS != gS) {
        for (auto& b : gTunStripe) SafeRelease(b);
        gTunStripeOwner = RtTok(C->rt); gTunStripeS = gS;
        for (int c = 0; c < 4; c++) {
            UINT32 on = c == 0 ? 0xFFFFFFFFu : (c == 1 ? 0xFFFF0000u : (c == 2 ? 0xFF00FF00u : 0xFF0000FFu)), px[2] = { on, 0xFF000000u };
            ID2D1Bitmap* bm = nullptr;
            if (SUCCEEDED(C->rt->CreateBitmap(D2D1::SizeU(1, 2), px, 4, D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.f * gS, 96.f * gS), &bm))) {
                C->rt->CreateBitmapBrush(bm, D2D1::BitmapBrushProperties(D2D1_EXTEND_MODE_WRAP, D2D1_EXTEND_MODE_WRAP, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR), &gTunStripe[c]);
                bm->Release();
            }
        }
    }
    return gTunStripe[ch];
}
static void TunFill(float x, float y, float w, float h, float r, float g, float b) { C->rt->FillRectangle(Rc(x, y, w, h), B(D2D1::ColorF(r, g, b, 1.f))); }
static void TunFillU(float x, float y, float w, float h, unsigned c) { TunFill(x, y, w, h, ((c >> 16) & 255) / 255.f, ((c >> 8) & 255) / 255.f, (c & 255) / 255.f); }
static void TunLabel(const std::wstring& t, float x, float y, float w, float v) { Txt(t, x, y, w, 14, 9.5f, 1, D2D1::ColorF(v, v, v, 1.f), 1); }
// A natural-looking test scene: hue/richness field, gray ramp and the "memory colours" eyes judge best.
static void TunScene(float x, float y, float w, float h) {
    TunFill(x, y, w, h, 0.07f, 0.07f, 0.07f);
    float fh = h * 0.42f; int nx = 60, ny = 8;
    for (int i = 0; i < nx; i++) for (int j = 0; j < ny; j++) {
        unsigned c = HsvToRgb(i * 360.f / nx, 1.f - j / (float)ny, 1.f - 0.25f * j / ny);
        TunFillU(x + i * w / nx, y + j * fh / ny, w / nx + 0.6f, fh / ny + 0.6f, c);
    }
    float gy = y + fh + 10, gh = h * 0.12f; int ng = 32;
    for (int i = 0; i < ng; i++) { float v = i / (float)(ng - 1); TunFill(x + i * w / ng, gy, w / ng + 0.6f, gh * 0.55f, v, v, v); }
    for (int i = 0; i < 256; i++) { float v = i / 255.f; TunFill(x + i * w / 256.f, gy + gh * 0.55f, w / 256.f + 0.6f, gh * 0.45f, v, v, v); }
    float my = gy + gh + 14, mh = h - (my - y) - 26;
    static const unsigned mc[10] = { 0xF6D3B8u, 0xE7B08Au, 0xC68642u, 0x8D5524u, 0x6CA6D9u, 0x3F7F3Au, 0x8BB63Eu, 0xF2A23Au, 0xC0392Bu, 0x1E5F8Cu };
    static const wchar_t* mn[10] = { L"SKIN", L"SKIN", L"SKIN", L"SKIN", L"SKY", L"FOLIAGE", L"GRASS", L"ORANGE", L"BRICK", L"OCEAN" };
    float cw = w / 10.f;
    for (int i = 0; i < 10; i++) { TunFillU(x + i * cw + 3, my, cw - 6, mh, mc[i]); TunLabel(mn[i], x + i * cw, my + mh + 6, cw, 0.5f); }
}
// A bobbing arrow and label that point at what to look for.
static void TunGoal(float x, float y, float w, float h, const wchar_t* t, float v) {
    float bob = gAnim ? sinf(gTime * 3.2f) * 4.f : 0.f, cx = x + w / 2, ay = y - 14 + bob;
    D2D1_COLOR_F c = D2D1::ColorF(v, v, v, 1.f);
    C->rt->DrawRectangle(Rc(x - 3, y - 3, w + 6, h + 6), B(c), 1.f);
    if (!t) return;
    ID2D1Factory* f = nullptr; C->rt->GetFactory(&f);
    ID2D1PathGeometry* g = nullptr; ID2D1GeometrySink* s = nullptr;
    if (f && SUCCEEDED(f->CreatePathGeometry(&g)) && SUCCEEDED(g->Open(&s))) {
        s->BeginFigure(D2D1::Point2F(cx - 6, ay - 7), D2D1_FIGURE_BEGIN_FILLED); s->AddLine(D2D1::Point2F(cx + 6, ay - 7)); s->AddLine(D2D1::Point2F(cx, ay)); s->EndFigure(D2D1_FIGURE_END_CLOSED); s->Close();
        C->rt->FillGeometry(g, B(c));
    }
    SafeRelease(s); SafeRelease(g); SafeRelease(f);
    Txt(t, cx - 80, ay - 26, 160, 14, 9, 1, c, 1);
}
static void TunPattern(int step, float x, float y, float w, float h) {
    C->rt->PushAxisAlignedClip(Rc(x, y, w, h), D2D1_ANTIALIAS_MODE_ALIASED);
    switch (step) {
    case 0: case 6: case 7: TunScene(x, y, w, h); break;
    case 1: {                                                          // blacks
        TunFill(x, y, w, h, 0.f, 0.f, 0.f);
        static const int lv[10] = { 2, 4, 6, 8, 10, 13, 16, 20, 25, 30 };
        float bw = w / 12.f, sy = y + h * 0.12f, sh = h * 0.4f;
        for (int i = 0; i < 10; i++) { float v = lv[i] / 255.f; TunFill(x + bw * (1 + i) + 6, sy, bw - 12, sh, v, v, v); TunLabel(std::to_wstring(i + 1), x + bw * (1 + i), sy + sh + 8, bw, 0.32f); }
        TunGoal(x + bw * 2 + 6, sy, bw - 12, sh, L"SQUARE 2: BARELY VISIBLE", 0.4f);
        TunGoal(x + bw + 6, sy, bw - 12, sh, nullptr, 0.22f);
        if (gTunAdv) for (int c = 0; c < 3; c++) for (int i = 0; i < 4; i++) {
            float v = (3 + i * 3) / 255.f, col[3] = { 0, 0, 0 }; col[c] = v;
            float cx = x + w * (0.12f + c * 0.27f) + i * (w * 0.06f), cy = y + h * 0.7f;
            TunFill(cx, cy, w * 0.05f, h * 0.18f, col[0], col[1], col[2]);
        }
        break;
    }
    case 2: {                                                          // whites
        TunFill(x, y, w, h, 1.f, 1.f, 1.f);
        static const int lv[10] = { 254, 252, 250, 248, 246, 244, 241, 238, 234, 230 };
        float bw = w / 12.f, sy = y + h * 0.12f, sh = h * 0.4f;
        for (int i = 0; i < 10; i++) { float v = lv[i] / 255.f; TunFill(x + bw * (1 + i) + 6, sy, bw - 12, sh, v, v, v); TunLabel(std::to_wstring(i + 1), x + bw * (1 + i), sy + sh + 8, bw, 0.7f); }
        TunGoal(x + bw * 2 + 6, sy, bw - 12, sh, L"SQUARE 2: BARELY VISIBLE", 0.55f);
        if (gTunAdv) for (int c = 0; c < 3; c++) for (int i = 0; i < 4; i++) {
            float v = (252 - i * 4) / 255.f, col[3] = { 1, 1, 1 }; col[c] = v;
            float cx = x + w * (0.12f + c * 0.27f) + i * (w * 0.06f), cy = y + h * 0.7f;
            TunFill(cx, cy, w * 0.05f, h * 0.18f, col[0], col[1], col[2]);
        }
        break;
    }
    case 3: {                                                          // gamma: striped frame vs solid middle
        TunFill(x, y, w, h, 0.f, 0.f, 0.f);
        float mid = powf(0.5f, 1.f / 2.2f);
        static const wchar_t* gn[4] = { L"ALL", L"RED", L"GREEN", L"BLUE" };
        for (int c = 0; c < (gTunAdv ? 4 : 1); c++) {
            float bx = x + (c % 2) * w / 2 + 10, byy = y + (c / 2) * h / 2 + 10, bw = w / 2 - 20, bh = h / 2 - 34;
            if (!gTunAdv) { bx = x + w * 0.12f; byy = y + h * 0.1f; bw = w * 0.76f; bh = h * 0.72f; }
            C->rt->FillRectangle(Rc(bx, byy, bw, bh), TunStripes(c));
            float pr = c == 0 ? mid : (c == 1 ? mid : 0.f), pg = c == 0 ? mid : (c == 2 ? mid : 0.f), pb = c == 0 ? mid : (c == 3 ? mid : 0.f);
            TunFill(bx + bw * 0.3f, byy + bh * 0.3f, bw * 0.4f, bh * 0.4f, pr, pg, pb);
            TunLabel(gTunAdv ? std::wstring(gn[c]) : std::wstring(L"MAKE THE MIDDLE SQUARE DISAPPEAR"), bx, byy + bh + 6, bw, 0.5f);
        }
        break;
    }
    case 4: {                                                          // gray balance bands
        TunFill(x, y, w, h, 0.f, 0.f, 0.f);
        static const float lv[5] = { 0.1f, 0.3f, 0.5f, 0.7f, 0.9f };
        float bh = (h - 70) / 5.f;
        for (int i = 0; i < 5; i++) {
            float v = powf(lv[i], 1.f / 2.2f);
            TunFill(x, y + i * bh, w, bh - 4, v, v, v);
            bool sel = gTunLvl == i + 1 || gTunLvl == 0;
            Txt(F(L"%d%%", (int)(lv[i] * 100)), x + 14, y + i * bh + bh / 2 - 9, 80, 18, 11, 1, D2D1::ColorF(v > 0.5f ? 0.f : 1.f, v > 0.5f ? 0.f : 1.f, v > 0.5f ? 0.f : 1.f, sel ? 0.9f : 0.35f));
            if (gTunLvl == i + 1) C->rt->DrawRectangle(Rc(x + 2, y + i * bh + 2, w - 4, bh - 8), B(D2D1::ColorF(1.f, 0.f, 0.5f, 0.9f)), 3.f);
        }
        for (int i = 0; i < 256; i++) { float v = i / 255.f; TunFill(x + i * w / 256.f, y + h - 60, w / 256.f + 0.6f, 60, v, v, v); }
        Txt(L"ALL OF THESE SHOULD LOOK PURE GRAY", x, y + h - 60 - 20, w - 14, 14, 9, 1, D2D1::ColorF(0.55f, 0.55f, 0.55f, 1.f), 2);
        break;
    }
    case 5: {                                                          // every colour: ramps from gray to full, plus memory colours
        TunFill(x, y, w, h, 0.06f, 0.06f, 0.06f);
        static const float base[6][3] = { { 1, 0, 0 }, { 1, 1, 0 }, { 0, 1, 0 }, { 0, 1, 1 }, { 0, 0, 1 }, { 1, 0, 1 } };
        float rh = (h * 0.62f) / 6.f; int n = 24;
        for (int k = 0; k < 6; k++) {
            float ry = y + k * rh;
            for (int i = 0; i < n; i++) {
                float t = i / (float)(n - 1), g = 0.5f;
                TunFill(x + i * w / n, ry, w / n + 0.6f, rh - 4, g + (base[k][0] - g) * t, g + (base[k][1] - g) * t, g + (base[k][2] - g) * t);
            }
            if (k == gTunCol) C->rt->DrawRectangle(Rc(x + 2, ry + 1, w - 4, rh - 6), B(D2D1::ColorF(1, 1, 1, 0.95f)), 2.5f);
        }
        float my = y + h * 0.66f, mh = h * 0.27f;
        static const unsigned mc[8] = { 0xF6D3B8u, 0xE7B08Au, 0xC68642u, 0x8D5524u, 0x6CA6D9u, 0x3F7F3Au, 0x8BB63Eu, 0xF2A23Au };
        static const wchar_t* mn[8] = { L"SKIN", L"SKIN", L"SKIN", L"SKIN", L"SKY", L"FOLIAGE", L"GRASS", L"SUNSET" };
        for (int i = 0; i < 8; i++) { TunFillU(x + i * w / 8 + 3, my, w / 8 - 6, mh, mc[i]); TunLabel(mn[i], x + i * w / 8, my + mh + 6, w / 8, 0.5f); }
        break;
    }
    }
    C->rt->PopAxisAlignedClip();
}
static void DrawTunPad(const Item& it, float hv) {
    const RF& r = it.r;
    float cx = r.x + r.w / 2, cy = r.y + r.h / 2, R = r.w / 2;
    int n = 26;
    for (int j = 0; j < n; j++) for (int i = 0; i < n; i++) {
        float u = (i + 0.5f) / n * 2.f - 1.f, v = -((j + 0.5f) / n * 2.f - 1.f);
        if (u * u + v * v > 1.f) continue;
        float d[3]; TunUV(u, v, d);
        float base = gTunLvl == 0 ? 0.62f : powf(0.1f + 0.2f * (gTunLvl - 1), 1.f / 2.2f);
        C->rt->FillRectangle(Rc(r.x + i * r.w / n, r.y + j * r.h / n, r.w / n + 0.6f, r.h / n + 0.6f),
                             B(D2D1::ColorF(Clamp01(base + d[0] * 0.55f), Clamp01(base + d[1] * 0.55f), Clamp01(base + d[2] * 0.55f), gA)));
    }
    C->rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), R, R), B(Cc(255, 255, 255, 0.3f + 0.3f * hv)), 1.5f);
    FillRR(cx - R, cy - 0.5f, 2 * R, 1, 0, Cc(255, 255, 255, 0.18f)); FillRR(cx - 0.5f, cy - R, 1, 2 * R, 0, Cc(255, 255, 255, 0.18f));
    Txt(L"WARMER", cx + R - 60, cy + 4, 60, 12, 8, 1, Cc(255, 255, 255, 0.6f), 2); Txt(L"COOLER", cx - R, cy + 4, 60, 12, 8, 1, Cc(255, 255, 255, 0.6f));
    Txt(L"PINK", cx - 30, cy - R + 6, 60, 12, 8, 1, Cc(255, 255, 255, 0.6f), 1); Txt(L"GREEN", cx - 30, cy + R - 18, 60, 12, 8, 1, Cc(255, 255, 255, 0.6f), 1);
    int k = TunPadIdx();
    float px = cx + TunV(k) / 100.f * R, py = cy - TunV(k + 1) / 100.f * R;
    GlowCircle(px, py, 9, 0.9f);
    C->rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(px, py), 9.f, 9.f), B(Cc(0, 0, 0, 0.7f)), 3.f);
    C->rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(px, py), 9.f, 9.f), B(Cc(255, 255, 255)), 1.6f);
    Txt(F(L"%+d", TunV(k)) + L"  /  " + F(L"%+d", TunV(k + 1)), r.x, r.y + r.h + 8, r.w, 14, 10, 0, Cc(130, 130, 130), 1);
}
static void DrawTunerOverlay() {
    if (gTunSp.x <= 0.003f && !gTun) return;
    float e = Clamp01(gTunSp.x);
    FillRR(0, 0, LWd(), LHt(), 0, D2D1::ColorF(0.02f, 0.02f, 0.02f, e));
    float sA = gA; gA = e;
    static const wchar_t* SN[TUN_STEPS] = { L"START", L"DARK", L"BRIGHT", L"MIDTONES", L"TINT", L"COLORS", L"FAVORITES", L"DONE" };
    Txt(L"Best colors", 28, 18, 400, 40, 26, 2, Cc(255, 255, 255));
    int m = TunM();
    Tracked(MON.empty() ? std::wstring(L"") : (L"TUNING  \u00B7  " + MON[m].name), 30, 60, 10.5f, 1, Cc(125, 125, 125), 2.2f);
    {   // progress nodes
        float x0 = W - 560, x1 = W - 40, y = 38;
        FillRR(x0, y - 1, x1 - x0, 2, 1, Cc(45, 45, 45));
        FillRR(x0, y - 1, (x1 - x0) * Clamp01(gTunStep / (float)(TUN_STEPS - 1)), 2, 1, Cc(255, 255, 255));
        for (int i = 0; i < TUN_STEPS; i++) {
            float cx = x0 + (x1 - x0) * i / (TUN_STEPS - 1); bool done = i <= gTunStep;
            if (i == gTunStep) GlowCircle(cx, y, 6, 0.8f);
            Circle(cx, y, i == gTunStep ? 6.f : 4.5f, done ? Cc(255, 255, 255) : Cc(60, 60, 60));
            Tracked(SN[i], cx - TextW(SN[i], 8, 1, 1.2f) / 2, y + 12, 8, 1, done ? Cc(170, 170, 170) : Cc(80, 80, 80), 1.2f);
        }
    }
    float te = gAnim ? Ease(gTunStepT / 0.35f) : 1.f;
    {   // the test pattern, full strength (it's what you judge)
        float sa2 = gA; gA = 1.f;
        C->rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix(), e * (0.4f + 0.6f * te)), nullptr);
        TunPattern(gTunStep, TUX, TUY, TUW, TUH);
        C->rt->PopLayer();
        gA = sa2;
        StrokeRR(TUX - 1, TUY - 1, TUW + 2, TUH + 2, 4, Cc(255, 255, 255, 0.12f));
    }
    {   // floating control card
        XF fl(D2D1::Matrix3x2F::Translation((1.f - te) * 18.f, 0));
        RF cr = { TCX, TCY, TCW, TCH };
        FloatCard(cr, e, 18);
        gA = e * te;
        static const wchar_t* TT[TUN_STEPS] = { L"Make every screen its best", L"Dark parts", L"Bright parts", L"Midtones",
                                               L"Remove color tints", L"Colors", L"Pick your favorites", L"All done" };
        static const wchar_t* DO[TUN_STEPS][2] = {
            { L"Auto tune: one click, every screen.", L"Guided: about two minutes, by eye." },
            { L"Drag Dark level until square 2 is barely visible.", L"Square 1 should vanish into the black." },
            { L"Drag Bright level until square 2 is barely visible.", L"Every square should look different from the white." },
            { L"Lean back or squint at the box.", L"Drag Midtones until the middle square disappears." },
            { L"Look at the gray bars. Any blue, yellow, green or pink?", L"Drag the dot the other way until they look pure gray." },
            { L"Pick a color with the buttons.", L"Adjust until skin, sky and grass look natural." },
            { L"Tap A, then B, and watch the picture.", L"Keep the one you like. Nine quick picks." },
            { L"Flip Show before to compare.", L"Press Save to keep it." } };
        Txt(TT[gTunStep], TIX, TCY + 16, TIW, 28, 18, 2, Cc(255, 255, 255));
        for (int q = 0; q < 2; q++) {                                  // two numbered, plain-language steps
            float ry = TCY + 54 + q * 30;
            float pulse = (gAnim && q == 0) ? 0.5f + 0.5f * sinf(gTime * 3.f) : 0.f;
            GlowCircle(TIX + 10, ry + 9, 9, 0.25f + 0.35f * pulse);
            Circle(TIX + 10, ry + 9, 10, Cc(255, 255, 255));
            Txt(std::to_wstring(q + 1), TIX, ry, 20, 18, 11, 2, Cc(0, 0, 0), 1);
            TxtWrap(DO[gTunStep][q], TIX + 28, ry + 1, TIW - 28, 30, 11.5f, Cc(215, 215, 215));
        }
        FillRR(TIX, TCY + 120, TIW, 1, 0, Cc(255, 255, 255, 0.07f));
        if (gTunStep == 0) {
            const EdidI& ed = MonEdid(m);
            std::wstring L1 = MON.empty() ? L"" : MON[m].name + L"  \u00B7  " + std::to_wstring(MON[m].rc.right - MON[m].rc.left) + L"x" + std::to_wstring(MON[m].rc.bottom - MON[m].rc.top) + L"  \u00B7  " + std::to_wstring(MON[m].hz) + L" Hz";
            std::wstring L2 = !ed.ok ? std::wstring(L"Not reported") : (ed.area > 1.12f ? L"Wide, about " + std::to_wstring((int)lroundf(ed.area * 100)) + L"% of standard" :
                              (ed.area < 0.88f ? L"Limited, about " + std::to_wstring((int)lroundf(ed.area * 100)) + L"% of standard" : std::wstring(L"Standard (sRGB-like)")));
            std::wstring L3 = ed.gamOk ? F(L"%d", (int)lroundf(ed.gamma * 10)).insert(1, L".") : std::wstring(L"Not reported");
            bool hdr = ((gHdrMask >> m) & 1) != 0;
            std::wstring L4 = std::to_wstring(MON.size()) + (MON.size() == 1 ? L" screen connected" : L" screens connected, auto tune does them all");
            const wchar_t* lab[5] = { L"SCREEN", L"COLOR RANGE", L"REPORTED GAMMA", L"HDR", L"SCREENS" };
            std::wstring val[5] = { L1, L2, L3, hdr ? L"On: gamma steps are skipped by Windows" : L"Off", L4 };
            for (int i = 0; i < 5; i++) {
                Tracked(lab[i], TIX, TCY + 140 + i * 50, 8.5f, 1, Cc(110, 110, 110), 1.6f);
                Txt(val[i], TIX, TCY + 154 + i * 50, TIW, 20, 12.5f, 1, Cc(230, 230, 230));
            }
        }
        if (gTunAdv && (gTunStep == 1 || gTunStep == 2)) Tracked(L"PER COLOR", TIX, 222 + 96 - 2, 8.5f, 1, Cc(110, 110, 110), 1.6f);
        if (gTunAdv && gTunStep == 3) Tracked(L"PER COLOR", TIX, 222 + 48 - 2, 8.5f, 1, Cc(110, 110, 110), 1.6f);
        if (gTunStep == 6) {
            static const wchar_t* dn[3] = { L"RICHNESS", L"WARMTH", L"CONTRAST" };
            std::wstring s = gAbDone ? std::wstring(L"ALL ROUNDS DONE") : std::wstring(dn[gAbDim]) + L"  \u00B7  ROUND " + std::to_wstring(gAbRound + 1) + L" OF 3";
            Tracked(s, TIX, TCY + 140, 10, 1, Cc(200, 200, 200), 1.8f);
            for (int d = 0; d < 3; d++) for (int r = 0; r < 3; r++) {
                bool done = gAbDone || d < gAbDim || (d == gAbDim && r < gAbRound);
                Circle(TIX + 6 + (d * 3 + r) * 16.f + d * 10, TCY + 166, 4, done ? Cc(255, 255, 255) : Cc(60, 60, 60));
            }
            if (gAbDone) TxtWrap(L"Your picks are in. Press Next to review and save.", TIX, TCY + 190, TIW, 40, 12, Cc(210, 210, 210));
            else if (gAbShow < 0) TxtWrap(L"Tap A or B to see it on the picture.", TIX, TCY + 360, TIW, 40, 11, Cc(130, 130, 130));
        }
        if (gTunStep == 7) {
            const int* t = gTune[m];
            int changed = 0; for (int k = 0; k < NTU; k++) if (t[k] != TUDEF[k]) changed++;
            TxtWrap((changed ? L"This screen has " + std::to_wstring(changed) + L" fixes. " : std::wstring(L"No screen fixes on this screen. ")) + L"Active profile: " + P[cur].name + L". Save keeps everything.",
                    TIX, TCY + 300, TIW, 60, 11, Cc(140, 140, 140));
        }
        for (int i = 0; i < (int)IT.size(); i++) if (IT[i].page == PG_TUN && TunItemOn(IT[i]) && ItemVisible(IT[i])) DrawItem(IT[i], i);
        if (gTunStep == 5) {                                           // colour strips on the colour chips
            static const unsigned cc[6] = { 0xFF3B30u, 0xFFD60Au, 0x34C759u, 0x32D3E0u, 0x0A84FFu, 0xD040E0u };
            float bw = (TIW - 25) / 6.f;
            for (int k = 0; k < 6; k++) FillRR(TIX + k * (bw + 5) + 6, 222 + 24, bw - 12, 3, 1.5f, Cc((cc[k] >> 16) & 255, (cc[k] >> 8) & 255, cc[k] & 255));
        }
        DrawNumEdit();
    }
    gA = sA;
}
// ================================================================== tooltips
// Hover anything for a moment and a small floating card explains it in plain words.
static int gTipIdx = -1; static float gTipT = 0.f;
static std::wstring ItemTip(const Item& it) {
    if (!it.tip.empty()) return it.tip;
    static std::unordered_map<std::wstring, const wchar_t*> T;
    if (T.empty()) {
        const wchar_t* kv[][2] = {
            // display page
            { L"Brightness", L"Lifts or lowers the whole picture evenly." }, { L"Contrast", L"The gap between darks and brights. Higher looks punchier." },
            { L"Gamma", L"How light the midtones are. Higher shows more in shadows." }, { L"Shadows", L"Brightens or deepens only the dark parts." },
            { L"Highlights", L"Brightens or tames only the bright parts." },
            { L"Red gain", L"How strong red is in bright areas. Lower it if the screen looks too warm or pink." },
            { L"Green gain", L"How strong green is in bright areas. Lower it if the screen looks greenish." },
            { L"Blue gain", L"How strong blue is in bright areas. Lower it if the screen looks too cold." },
            { L"Red gamma", L"How strong red is in the midtones." }, { L"Green gamma", L"How strong green is in the midtones." }, { L"Blue gamma", L"How strong blue is in the midtones." },
            // color page
            { L"Saturation", L"How colorful everything is. 100% is normal." }, { L"Hue shift", L"Spins every color around the color wheel. Small amounts only." },
            { L"Temperature", L"Warmer (yellow) or cooler (blue)." }, { L"Tint", L"Pushes the picture toward pink or green." },
            { L"Exposure", L"Overall light level, like a camera." },
            { L"Red offset", L"Adds or removes red everywhere, even in black." }, { L"Green offset", L"Adds or removes green everywhere, even in black." },
            { L"Blue offset", L"Adds or removes blue everywhere, even in black." },
            { L"GPU vibrance", L"Your graphics card's own color boost (NVIDIA Digital Vibrance or AMD Saturation). Works even in exclusive fullscreen." },
            { L"Enable color layer", L"Windows' color filter. Needed for saturation, hue, temperature and the other Color page sliders." },
            // global
            { L"Intensity", L"How strongly the active profile is applied. 0% is off, 100% is exactly as tuned." },
            { L"EFFECTS", L"Master switch. Off puts every screen back to normal and pauses the crosshair and zoom." },
            { L"Effects", L"Master switch. Off puts every screen back to normal and pauses the crosshair and zoom." },
            { L"IDENTIFY", L"Shows a big number on each screen so you know which is which." },
            { L"ALL SCREENS", L"Apply effects to every connected screen." },
            { L"MATCH SCREENS", L"Make several monitors look the same, side by side." },
            { L"BEST COLORS", L"Make every screen look its best: one-click auto tune, or a quick guided tune by eye." },
            { L"NEW", L"Make a new profile." }, { L"DELETE", L"Delete this profile." }, { L"SHARE", L"Turn this into a code or file you can send to anyone." },
            { L"IMPORT", L"Load a profile from a code or a .vitality file." }, { L"RESET", L"Put these settings back to default." }, { L"PASTE", L"Load a crosshair code from your clipboard." },
            { L"OPEN THE FULL LIBRARY", L"Open the big window with every crosshair." },
            // zoom
            { L"Enable zoom", L"Turns the zoom lens on. Hold or press your zoom key in a game." }, { L"Zoom level", L"How much the lens magnifies." },
            { L"Lens width", L"How wide the lens is." }, { L"Lens height", L"How tall the lens is." }, { L"Circle lens", L"Round lens instead of a rectangle." },
            { L"Follow mouse (off = middle of screen)", L"The lens moves with your cursor instead of staying in the middle." },
            { L"Hold to zoom (off = press to toggle)", L"On: zoom while the key is held. Off: press once to zoom, again to stop." },
            { L"Vertical offset", L"Moves the lens up or down from the middle." }, { L"Smooth zoom-in animation", L"The lens grows in smoothly instead of popping." },
            { L"Border glow", L"How bright the edge of the lens is." }, { L"TEST LENS", L"Shows the lens for a few seconds so you can see it." },
            // resolution
            { L"Stretch to fill", L"Lower resolutions fill the whole screen (stretched) instead of black bars." },
            { L"All driver modes", L"Also list modes your driver supports but doesn't advertise." },
            { L"NATIVE RESOLUTION", L"Back to your screen's real resolution." }, { L"MAX REFRESH RATE", L"Use the highest refresh rate your screen supports." },
            // glass
            { L"Glass mode", L"Makes the Vitality window see-through. Buttons stay solid so they're easy to read." },
            { L"See-through", L"How much shows through the window: your desktop, or how bright the backdrop is." }, { L"Panels see-through", L"How much you can see through the cards and panels." },
            { L"Frost", L"A milky haze over the glass." }, { L"Grain", L"Fine texture, like real frosted glass." },
            { L"Edge light", L"A soft light that travels around the window edge." },
            { L"CHOOSE BACKDROP", L"Pick your window background: hundreds of live backdrops, or your own picture or video." },
            { L"UPLOAD PICTURE OR VIDEO", L"Use your own picture or video (mp4, mov, mkv, webm...) as the window background. You can also drop a file on the window." },
            { L"OFF", L"Plain window background." }, { L"ACRYLIC", L"Windows blurs whatever is behind the window." }, { L"BACKDROP", L"A live wallpaper behind Vitality's panels. Pick one in the Backdrop tab." },
            { L"GRADIENTS", L"Soft, clean color blends." }, { L"SCENERY", L"Valleys, hills, mountains, skies, seas, cities, night rain and blossoms." }, { L"SPACE", L"Northern lights, lakes, planets, galaxies, stars and warp." },
            { L"ABSTRACT", L"Silk, orbs, bokeh, facets, lava and plasma." }, { L"NEON", L"Retro suns, grids, rays and rings." }, { L"MOTION", L"Deep sea, rain, snow, fireflies and confetti." },
            { L"REMOVE", L"Stop using your own picture or video." },
            // settings
            { L"Animations", L"All the motion in Vitality's window. Off is calmer and lighter." },
            { L"Cursor lens", L"A squircle of liquid glass rides with your mouse inside Vitality: frosted in the middle, bent hard at the rim." },
            { L"Lens size", L"How big the glass is." },
            { L"Lens refraction", L"How hard the rim bends what's under it." },
            { L"Floating orbs and particles", L"Slow floating lights and specks behind the pages. The backdrop's own motion has its own switch." },
            { L"Animated backdrop", L"Lets the backdrop move. Off keeps it still (lighter on the GPU)." },
            { L"Glass look", L"" }, { L"CLEAR", L"Barely frosted glass: the backdrop shows through crisp, bent at the edges." },
            { L"REGULAR", L"Frosted glass with fine grain, like the original liquid glass." }, { L"THICK", L"Heavy, smoky glass. Easiest to read on busy backdrops." },
            { L"TINTED", L"Frosted glass in your Tint color." }, { L"Frost (blur)", L"How blurry the glass is." },
            { L"Panel refraction", L"How hard the edges of cards and panels bend the backdrop behind them." },
            { L"Control refraction", L"How hard buttons, sliders, switches and the sidebar pill bend the backdrop." },
            { L"BLURRED", L"Your desktop shows behind the glass, blurred by Windows." }, { L"SEE-THROUGH", L"Your desktop shows clearly behind the glass." }, { L"Cursor spotlight", L"Cards light up softly where your mouse is." },
            { L"Parallax depth", L"Cards shift slightly with your mouse for a 3D feel." }, { L"Glow intensity", L"How strong the glows around buttons and sliders are." },
            { L"Transition speed", L"How fast screen colors fade when you switch profiles." },
            { L"Smooth screen transitions", L"Fade between profiles instead of switching instantly." },
            { L"Live preview when hovering looks", L"Hovering a look shows it on your screens before you click." },
            { L"Change pop-ups (OSD)", L"Small pop-ups when you change something with a shortcut." },
            { L"Hide pop-ups over fullscreen apps", L"No pop-ups while a game is fullscreen." },
            { L"Keep re-applying (fixes fullscreen resets)", L"Some games reset colors. This puts yours back every few seconds." },
            { L"Re-apply interval", L"How often colors are put back." },
            { L"Close button hides to tray", L"The X keeps Vitality running by the clock. Off: the X fully closes it." },
            { L"Start with Windows", L"Open Vitality when you sign in." }, { L"Start hidden in tray", L"Start without opening the window." },
            { L"Check for updates automatically", L"Look for a new version once a day." }, { L"CHECK NOW", L"Look for a new version right now." },
            { L"Restore screens if Vitality crashes", L"A tiny helper puts your screens back to normal if Vitality is ended unexpectedly." },
            { L"Max ranges (unlock every slider)", L"Lets every slider go much further. Easy to overdo." },
            { L"Screen matching (from Match screens)", L"Turns the Match screens corrections on or off." },
            { L"Auto-switch profile by window title", L"Switch profiles automatically when a matching game or app is in front." },
            { L"UNLOCK FULL GAMMA", L"Removes Windows' limit on how far gamma can go. Needs a restart." },
            { L"Text size", L"Makes every word in Vitality bigger or smaller." },
            { L"UPDATE NOW", L"Downloads the new Vitality, swaps it in and restarts. Your settings stay." },
            { L"REPORT A BUG", L"Opens a new GitHub issue with your Vitality version and Windows build filled in." },
            { L"CRASH REPORTS", L"Opens the folder where Vitality saves a report if it ever crashes. Send one with a bug report." },
            { L"START WITH WINDOWS...", L"Opens Windows' Startup apps page, where you can turn Vitality on." },
            { L"RESET KEYBINDS", L"All shortcuts back to default." },
            { L"On screen", L"Show the crosshair on your screen." }, { L"DONE", L"Close." },
        };
        for (auto& p : kv) T[p[0]] = p[1];
    }
    std::wstring key = it.text.substr(0, it.text.find(L'\n'));
    switch (it.t) {
    case T_ICON: {
        static const wchar_t* ic[8] = { L"Settings", L"Minimize", L"Close (hides to tray unless you changed that in Settings)", L"Undo (Ctrl+Z)", L"Redo (Ctrl+Y)", nullptr, L"Switch between the big window and compact mode", nullptr };
        return it.arg >= 0 && it.arg < 8 && ic[it.arg] ? ic[it.arg] : L"";
    }
    case T_NAV: {
        static const wchar_t* nv[NPAGES] = { L"Pick which screens Vitality changes, match monitors, GPU vibrance.", L"Brightness, contrast, gamma and color balance.",
            L"Saturation, temperature, tint and more.", L"One-click looks.", L"Your saved profiles.", L"A zoom lens for games.", L"Resolution and refresh rate.", L"Crosshair overlay and library." };
        return it.arg >= 0 && it.arg < NPAGES ? nv[it.arg] : L"";
    }
    case T_KEY: return L"Click, then press a new shortcut. Esc cancels.";
    case T_LOOK: case T_LOOKCHIP: return it.arg >= 0 && it.arg < NLOOKS ? std::wstring(LOOKS[it.arg].desc) + L". Click to apply." : std::wstring(L"Back to neutral.");
    case T_MONCHIP: case T_MON: return L"Click to include or skip this screen.";
    case T_FONTGAL: return gFontHover < 0 ? std::wstring() : (gFontHover == 0 ? std::wstring(L"Automatic: Segoe UI Variable, the Windows 11 font.") : gFonts[gFontHover - 1] + L": click to use it everywhere in Vitality.");
    case T_BGGAL: return gBgHover < 0 ? std::wstring() : gBgHover == 0 ? std::wstring(L"Add your own pictures or videos (pick several at once, or drop them on the window).")
                       : gBgHover >= BG_CUSTOM ? std::wstring(L"Yours: click to use it. The x (or a right-click) takes it off the list.")
                       : BgName(gBgHover) + L": click to make it your window background.";
    case T_TAB: return L"";
    default: break;
    }
    auto f = T.find(key);
    return f == T.end() ? std::wstring() : std::wstring(f->second);
}
static void DrawTooltip() {
    if (gTipIdx < 0 || gTipIdx >= (int)IT.size() || gTipT < 0.5f || gMX < -100) return;
    std::wstring t = ItemTip(IT[gTipIdx]); if (t.empty()) return;
    float e = gAnim ? Ease(Clamp01((gTipT - 0.5f) / 0.18f)) : 1.f;
    IDWriteTextLayout* l = Lay(t, 11.5f, 0, 250, 400, 0, 1, 0); if (!l) return;
    DWRITE_TEXT_METRICS m; l->GetMetrics(&m);
    float bw = std::min(250.f, m.widthIncludingTrailingWhitespace) + 28, bh = m.height + 22;
    float x = gMX + 14, y = gMY + 22;
    if (x + bw > LWd() - 8) x = LWd() - 8 - bw;
    if (y + bh > LHt() - 8) y = gMY - bh - 12;
    x = std::max(8.f, x); y = std::max(8.f, y);
    float sA = gA; gA = e;
    XF pop(D2D1::Matrix3x2F::Scale(D2D1::SizeF(0.94f + 0.06f * e, 0.94f + 0.06f * e), D2D1::Point2F(x, y)) * D2D1::Matrix3x2F::Translation(0, (1.f - e) * 6.f));
    for (int i = 4; i >= 1; --i) FillRR(x - i, y - i + 4, bw + i * 2, bh + i * 2, 10 + i, D2D1::ColorF(0, 0, 0, 0.06f * e));
    GlowRR(x, y, bw, bh, 10, 0.3f);
    if (!GlassPanel(x, y, bw, bh, 12, false)) {
        FillRR(x, y, bw, bh, 10, Cc(16, 16, 18, 0.97f));
        FillRR(x + 10, y + 0.5f, bw - 20, 1, 0, Cc(255, 255, 255, 0.22f));
        StrokeRR(x, y, bw, bh, 10, Cc(255, 255, 255, 0.14f));
    } else FillRR(x, y, bw, bh, 12, Cc(0, 0, 0, 0.25f));                // a little darker so the words read over any backdrop
    TxtL(l, x + 14, y + 11, Cc(228, 228, 228));
    gA = sA;
}
static void DrawPopups() {
    float e = std::max(gPartT, gColT);
    if (e <= 0.003f) return;
    float W2 = gCompact ? CW : W, H2 = gCompact ? CH : H;
    FillRR(0, 0, W2, H2, 0, D2D1::ColorF(0, 0, 0, 0.5f * e));
    if (!gCompact && gPage == 7 && !gSettings) {                     // spotlight: the live preview stays bright while you edit
        float sA = gA; gA = 1.f;
        XF par(D2D1::Matrix3x2F::Translation(gParOX, gParOY));
        float bx = 238 + 434 + 18, by = 150 + 28, bw = 384, bh = 140;
        GlowRR(bx, by, bw, bh, 10, 0.55f * e);
        DrawXPreview(bx, by, bw, bh);
        gA = sA;
    }
    int mode = gCompact ? 1 : 0;
    if (gPartT > 0.003f) {
        RF r = gPopR[mode][std::max(0, std::min(10, gXPopPart))];
        float k = EaseBack(gPartT), sA = gA; gA = Clamp01(gPartT * 1.4f) * (1.f - 0.35f * gColT);
        XF pop(D2D1::Matrix3x2F::Scale(D2D1::SizeF(0.9f + 0.1f * k, 0.9f + 0.1f * k), D2D1::Point2F(r.x + r.w / 2, r.y + 40)) * D2D1::Matrix3x2F::Translation(0, (1.f - k) * 18.f));
        FloatCard(r, gA, 16);
        int p = gXPopPart;
        static const wchar_t* subs[11] = { L"Length, thickness, gap, arms and color", L"A second set of lines further out", L"The dot in the middle",
            L"A circle around the middle", L"Chevrons, boxes, brackets and more", L"The thin edge around everything", L"Soft light around the crosshair",
            L"Animation and opacity", L"Reacts when you shoot", L"Size and where it sits", L"When it shows and hides" };
        float ix = r.x + 22, iy = r.y + 18;
        GlowRR(ix, iy, 42, 42, 12, 0.35f);
        FillRR(ix, iy, 42, 42, 12, Cc(255, 255, 255, 0.08f));
        StrokeRR(ix, iy, 42, 42, 12, Cc(255, 255, 255, 0.2f));
        int ck = XPartColKey(p);
        D2D1_COLOR_F ic = ck >= 0 && ck != XK_OTCOL ? XCol(gX.v[ck] | (int)0xFF000000u, gA) : Cc(255, 255, 255);
        DrawIcon(XPARTIC[p], ix + 21, iy + 21, 20.f, ic, 1.7f);
        Txt(XPARTN[p], r.x + 76, r.y + 16, r.w - 210, 26, 19, 2, Cc(255, 255, 255));
        Txt(subs[p], r.x + 76, r.y + 42, r.w - 210, 18, 11, 0, Cc(125, 125, 125));
        {   // mini live preview in the header
            float mw = 64, mh = 42, mx = r.x + r.w - 60 - mw, my = r.y + 18;
            FillRR(mx, my, mw, mh, 9, Cc(6, 6, 6)); StrokeRR(mx, my, mw, mh, 9, Cc(255, 255, 255, 0.12f));
            C->rt->PushAxisAlignedClip(Rc(mx, my, mw, mh), D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            bool tc = true; float kk = XThumbK(gX, 15.f, tc);
            XBlit(-3, gX, kk, tc, gX.v[XK_SPREAD] * gXTestT * kk, gXTestT > 0.35f, mx + mw / 2, my + mh / 2, 1.f, true);
            C->rt->PopAxisAlignedClip();
        }
        FillRR(r.x + 22, r.y + 72, r.w - 44, 1, 0, Cc(255, 255, 255, 0.07f));
        int pg = gCompact ? PG_XPOPC : PG_XPOP;
        for (int i = 0; i < (int)IT.size(); i++) if (IT[i].page == pg && ItemVisible(IT[i])) DrawItem(IT[i], i);
        gA = sA;
    }
    if (gColT > 0.003f) {
        RF r = ColPopRect();
        float k = EaseBack(gColT), sA = gA; gA = Clamp01(gColT * 1.4f);
        XF pop(D2D1::Matrix3x2F::Scale(D2D1::SizeF(0.88f + 0.12f * k, 0.88f + 0.12f * k), D2D1::Point2F(r.x + r.w - 40, r.y + 30)) * D2D1::Matrix3x2F::Translation(0, (1.f - k) * 14.f));
        FloatCard(r, gA, 18);
        static const int keys[9] = { XK_LNCOL, XK_OLCOL, XK_DTCOL, XK_RGCOL, XK_SHCOL, XK_OTCOL, XK_GLOWCOL, XK_FIRECOL, XK_TIPCOL };
        static const wchar_t* names[9] = { L"LINES COLOR", L"OUTER LINES COLOR", L"DOT COLOR", L"RING COLOR", L"SHAPE COLOR", L"OUTLINE COLOR", L"GLOW COLOR", L"FIRING COLOR", L"TIP COLOR" };
        const wchar_t* nm = L"COLOR";
        for (int q = 0; q < 9; q++) if (keys[q] == gCPKey) nm = names[q];
        if (gCPKey == 1000) nm = L"GLASS TINT";
        Tracked(nm, r.x + 20, r.y + 20, 11, 1, Cc(235, 235, 235), 1.8f);
        unsigned c = (unsigned)CPRef(gCPKey);
        wchar_t hx[40]; swprintf(hx, 40, L"#%06X  \u00B7  %d%%", c & 0xFFFFFFu, (int)lroundf(((c >> 24) & 255) / 2.55f));
        Txt(hx, r.x + 20, r.y + 38, 200, 16, 10.5f, 0, Cc(120, 120, 120));
        float dx = r.x + r.w - 38, dy = r.y + 32;
        GlowCircle(dx, dy, 15.f, 0.7f);
        C->rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dx, dy), 16.f, 16.f), B(Cc(70, 70, 70)));
        C->rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dx, dy), 16.f, 16.f), B(XCol((int)c, gA)));
        C->rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(dx, dy), 16.f, 16.f), B(Cc(255, 255, 255, 0.35f)), 1.2f);
        int pg = gCompact ? PG_CPOPC : PG_CPOP;
        for (int i = 0; i < (int)IT.size(); i++) if (IT[i].page == pg && ItemVisible(IT[i])) DrawItem(IT[i], i);
        gA = sA;
    }
}
static void DrawCompact() {
    C->rt->PushAxisAlignedClip(D2D1::RectF(0, CTOP, CW, CH - 56), D2D1_ANTIALIAS_MODE_ALIASED);
    DrawAmbient(CW / 2, CH / 2, 140, 260, 200);
    DrawParticles(0, CTOP, CW, CH - CTOP - 56);
    {
        XF par(D2D1::Matrix3x2F::Translation(gParOX, gParOY));
        DrawPageContents(PG_COMPACT);
    }
    if (!GlassOn()) for (int i = 0; i < 6; i++) {                    // soft fade under the tab bar and above the footer (glass stays seamless)
        FillRR(0, CTOP + i * 3.f, CW, 3, 0, Cc(0, 0, 0, (0.5f - i * 0.08f) * GBg()));
        FillRR(0, CH - 59 - i * 3.f, CW, 3, 0, Cc(0, 0, 0, (0.5f - i * 0.08f) * GBg()));
    }
    float mx = gCMax[gCTab];
    if (mx > 1.f) {                                                  // scroll rail
        float th = CH - 56 - CTOP - 24, f = Clamp01(gCScr[gCTab] / mx), bh = std::max(30.f, th * th / (th + mx));
        FillRR(CW - 6, CTOP + 12, 2, th, 1, Cc(40, 40, 40));
        FillRR(CW - 6, CTOP + 12 + f * (th - bh), 2, bh, 1, Cc(255, 255, 255, 0.55f));
    }
    C->rt->PopAxisAlignedClip();
    ChromePane(0, 0, CW, CTOP, Cc(0, 0, 0, GBg()));
    DivLine(0, CTOP - 1, CW, 1);
    HeaderSweep(CW, 55);
    DrawLogo(16, 14);
    bool cglass = GlassUI() && GlassPanel(12, 60, CW - 24, 42, 15, true, gCtlRefr);   // the tab bar is a glass capsule
    if (!cglass) FillRR(12, 60, CW - 24, 42, 13, Cc(255, 255, 255, 0.035f));
    {   // sliding tab pill
        float px = gCPillSp.x, stretch = std::min(10.f, fabsf(gCPillSp.v) * 0.012f);
        if (cglass && PostLensOK(false)) {                              // a drop of glass sliding over the icons (it bends them)
            GlowRR(px + 2 - stretch / 2, 63, CTW - 4 + stretch, 36, 12, 0.35f);
            PostLensAdd(px + 2 - stretch / 2, 63, CTW - 4 + stretch, 36, 12, D2D1::ColorF(1, 1, 1, 0.14f), gCtlRefr);
        } else {
            GlowRR(px + 2 - stretch / 2, 63, CTW - 4 + stretch, 36, 11, 0.7f);
            FillRR(px + 2 - stretch / 2, 63, CTW - 4 + stretch, 36, 11, Cc(255, 255, 255));
        }
    }
    for (int i = 0; i < (int)IT.size(); i++) if (IT[i].page == PG_COMPACT && IT[i].r.y < CTOP) DrawItem(IT[i], i);
    ChromePane(0, CH - 56, CW, 56, Cc(4, 4, 4, GBg()));
    DivLine(0, CH - 56, CW, 1);
    DrawSwatchesF(18, CH - 44, CW - 36, 32, LG, LM, gLiveMagOn, 4.f);
    DrawRippleAndCompare(CW);
    DrawNote(CW, CH - 56);
    DrawPopups();
    DrawNumEdit();
}
static void RenderMain() {
    ID2D1RenderTarget* rt = gUseSwap ? (ID2D1RenderTarget*)gDC : (ID2D1RenderTarget*)gHwndRT;
    if (!rt) return;
    C = &gMainCtx;
    gGlFrame = false;
    WatchTick(); BgCacheTrim(); LayTrim(); LensMapsTrim(); XBmTrim();   // caches are emptied only here, between frames, never mid-frame
    rt->BeginDraw();
    ID2D1Image* lensBack = gUseSwap ? LensBegin() : nullptr;          // cursor lens: draw the frame offscreen first
    LensHoleBuild();
    rt->SetTransform(D2D1::Matrix3x2F::Identity());
    if (GlassOn()) {
        unsigned tc = (unsigned)gGlassTint; float ta = (tc >> 24) / 255.f;
        rt->Clear(D2D1::ColorF(((tc >> 16) & 255) / 255.f * ta, ((tc >> 8) & 255) / 255.f * ta, (tc & 255) / 255.f * ta, std::min(1.f, GBg() * 0.82f + ta * 0.22f)));
    } else rt->Clear(D2D1::ColorF(0, 0, 0, 1.f));
    gA = 1.f;
    bool liq = BdDraw();                                               // backdrop: a live wallpaper behind the panels
    if (GlassOn() && gGlassLook == 3) {                                 // tinted glass tints the whole sheet (sidebar, top bar), not only the cards
        unsigned tc = (unsigned)gGlassTint; float ta = (tc >> 24) / 255.f;
        rt->FillRectangle(D2D1::RectF(0, 0, LWd(), LHt()), B(D2D1::ColorF(((tc >> 16) & 255) / 255.f, ((tc >> 8) & 255) / 255.f, (tc & 255) / 255.f, 0.10f + 0.35f * ta)));
    }
    BgThumbPrep();                                                      // gallery pictures, made here while no layers are open
    if (GlassOn()) {                                                    // frost haze + film grain
        if (gGlassFrost > 0 && !liq) rt->FillRectangle(D2D1::RectF(0, 0, LWd(), LHt()), B(D2D1::ColorF(1, 1, 1, gGlassFrost / 100.f * 0.26f)));
        if (gGlassGrain > 0) { bool hp = LensHolePush(); DrawGrain(LWd(), LHt(), gGlassGrain / 100.f * 0.55f); LensHolePop(hp); }
    }
    float sh = Ease(gShowT) * Ease(gModeT);
    bool fadeLayer = GlassOn() && gUseSwap && gDC && sh < 0.999f;      // fade with real transparency instead of black
    if (fadeLayer) gDC->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix(), sh), nullptr);
    {
        XF win(D2D1::Matrix3x2F::Scale(D2D1::SizeF(0.975f + 0.025f * sh, 0.975f + 0.025f * sh), D2D1::Point2F(LWd() / 2, LHt() / 2)));
        if (gCompact) DrawCompact(); else {

        // glass: the ambient glow and particles drift across the whole window, under everything, so the
        // content area doesn't look different from the sidebar and header
        if (GlassOn()) {
            rt->PushAxisAlignedClip(D2D1::RectF(0, 0, W, H), D2D1_ANTIALIAS_MODE_ALIASED);
            DrawAmbient(665, 390, 380, 170, 260);
            DrawParticles(0, 0, W, H);
            rt->PopAxisAlignedClip();
        }
        // sidebar
        ChromePane(0, HDR, SBW, H - HDR - PRV, Cc(6, 6, 6, GBg()));
        DivLine(SBW - 1, HDR, 1, H - HDR - PRV);
        float ny = gNavSp.x;
        float stretch = std::min(10.f, fabsf(gNavSp.v) * 0.02f);
        if (GlassUI()) {                                                // the selection is a drop of glass that slides (and stretches) between pages
            float ph = NAVS - 8 + stretch, py = ny + 3 - stretch / 2;
            if (PostLensOK(false)) PostLensAdd(12, py, SBW - 24, ph, ph / 2, D2D1::ColorF(1, 1, 1, 0.05f), gCtlRefr);   // a lens over the page names
            else { GlassPanel(12, py, SBW - 24, ph, ph / 2, false, gCtlRefr); FillRR(12, py, SBW - 24, ph, ph / 2, Cc(255, 255, 255, 0.06f)); }
        } else {
        FillRR(0, ny, SBW - 1, NAVS - 2, 0, Cc(255, 255, 255, 0.05f));
        GlowRR(0, ny + 6 - stretch / 2, 3, 24 + stretch, 1.5f, 0.9f);
        FillRR(0, ny + 6 - stretch / 2, 3, 24 + stretch, 1.5f, Cc(255, 255, 255));
        }
        DivLine(22, 410, SBW - 44, 1);
        for (int i = 0; i < (int)IT.size(); i++)
            if (IT[i].page == PG_GLOBAL && IT[i].t != T_ICON && IT[i].t != T_TOGGLE && IT[i].t != T_HOLD && IT[i].r.y >= HDR && ItemVisible(IT[i])) DrawItem(IT[i], i);

        // content
        rt->PushAxisAlignedClip(GlassOn() ? D2D1::RectF(0, 0, W, H) : D2D1::RectF(SBW, HDR, W, H - PRV), D2D1_ANTIALIAS_MODE_ALIASED);
        if (!GlassOn()) { DrawAmbient(665, 390, 380, 170, 260); DrawParticles(SBW, HDR, W - SBW, H - HDR - PRV); }
        {
            float e = Ease(gPageT);
            XF pg(D2D1::Matrix3x2F::Translation(gParOX, (1.f - e) * 10.f + gParOY));
            gA = e;
            Txt(PG_TITLE[gPage], 238, 72, 600, 44, 30, 2, Cc(255, 255, 255));
            Txt(PG_SUB[gPage], 240, 116, 850, 20, 12, 0, Cc(125, 125, 125));
            std::wstring hdrSel = (gPage == 1 || gPage == 3) ? HdrList(true) : std::wstring();
            if (!hdrSel.empty() || ((gPage == 1 || gPage == 3) && gGammaPct < 100)) {
                std::wstring tl = !hdrSel.empty() ? L"HDR ON SCREEN " + hdrSel + L"  \u00B7  GAMMA PAUSED THERE"
                                                  : L"WINDOWS GAMMA LIMIT  \u00B7  " + std::to_wstring((int)gGammaPct) + L"% APPLIED";
                float cw = TextW(tl, 9.5f, 3, 1.5f) + 30, cxp = W - 28 - cw, cyp = 80;
                GlowRR(cxp, cyp, cw, 24, 12, 0.5f);
                FillRR(cxp, cyp, cw, 24, 12, Cc(255, 255, 255));
                TrackedC(tl, cxp, cyp, cw, 24, 9.5f, 3, Cc(0, 0, 0), 1.5f);
            }
            DrawPageContents(gPage);
            gA = 1.f;
        }
        rt->PopAxisAlignedClip();

        // header
        ChromePane(0, 0, W, HDR, Cc(0, 0, 0, GBg()));
        DivLine(0, HDR - 1, W, 1);
        HeaderSweep(W, HDR - 1);
        DrawLogo(24, 18);
        for (int i = 0; i < (int)IT.size(); i++)
            if (IT[i].page == PG_GLOBAL && (IT[i].t == T_ICON || IT[i].t == T_TOGGLE || IT[i].t == T_HOLD || IT[i].r.y < HDR) && ItemVisible(IT[i])) DrawItem(IT[i], i);

        // preview strip (live, animates with screen transitions)
        ChromePane(0, H - PRV, W, PRV, Cc(4, 4, 4, GBg()));
        DivLine(0, H - PRV, W, 1);
        Tracked(L"LIVE PREVIEW", 24, H - PRV + 15, 10.5f, 1, Cc(200, 200, 200), 2.2f);
        TxtWrap(L"Top: original. Bottom: what your screen shows now.", 24, H - PRV + 33, 180, 30, 10, Cc(110, 110, 110));
        DrawSwatchesF(238, H - PRV + 14, 854, 44, LG, LM, gLiveMagOn, 6.f);

        DrawRippleAndCompare(W);
        DrawNote(W, H - PRV);
        DrawShareOverlay();
        DrawUpdOverlay();
        DrawWizardOverlay();
        DrawTunerOverlay();
        DrawResConfirm();
        if (!gSettings) DrawPopups();
        if (!gSettings && !gWiz) DrawNumEdit();

        // settings overlay
        if (gSetSp.x > 0.003f || gSettings) {
            float e = Clamp01(gSetSp.x), s = 0.93f + 0.07f * gSetSp.x;
            FillRR(0, 0, W, H, 0, D2D1::ColorF(0, 0, 0, 0.72f * e));
            XF pan(D2D1::Matrix3x2F::Scale(D2D1::SizeF(s, s), D2D1::Point2F(SPX + SPW - 30, SPY)));
            gA = e;
            GlowRR(SPX, SPY, SPW, SPH, 16, 0.5f);
            if (!GlassPanel(SPX, SPY, SPW, SPH, 16, true)) FillRR(SPX, SPY, SPW, SPH, 16, Cc(9, 9, 9, GlassOn() ? 0.55f + 0.4f * GBg() : 1.f));
            StrokeRR(SPX, SPY, SPW, SPH, 16, Cc(68, 68, 68));
            Txt(L"Settings", SPX + 30, SPY + 16, 400, 40, 26, 2, Cc(255, 255, 255));
            Txt(std::wstring(L"Vitality ") + APP_VER + L"  \u00B7  by slep  \u00B7  made with Claude", SPX + SPW - 30 - 110 - 16 - 400, SPY + 22, 400, 30, 11, 0, Cc(110, 110, 110), 2);
            DivLine(SPX + 30, SPY + 98, SPW - 60, 1);
            float ux = gTabSp.x;
            GlowRR(ux + 20, SPY + 96, 70, 3, 1.5f, 0.8f);
            FillRR(ux + 20, SPY + 96, 70, 3, 1.5f, Cc(255, 255, 255));
            for (int i = 0; i < (int)IT.size(); i++) if (IT[i].page == PG_SC) DrawItem(IT[i], i);
            float te = gAnim ? Ease(gTabClock / 0.28f) : 1.f;
            {
                XF tab(D2D1::Matrix3x2F::Translation((1.f - te) * 14.f, 0));
                gA = e * te;
                for (int i = 0; i < (int)IT.size(); i++) if (IT[i].page == SetPg(gSetTab)) DrawItem(IT[i], i);
            }
            DrawNumEdit();
            gA = 1.f;
            DrawPopups();
        }
        if (gSettings || gSetSp.x > 0.003f)
            for (int i = 0; i < (int)IT.size(); i++) if (IT[i].page == PG_GLOBAL && IT[i].t == T_ICON && IT[i].arg == 0) DrawItem(IT[i], i);
        }
    }
    if (!GlassOn()) StrokeRR(0, 0, LWd(), LHt(), 0, Cc(46, 46, 46));
    if (GlassOn() && gGlassEdge) {                                     // glass rim with a light that travels around the edge
        float wd = LWd(), ht = LHt();
        StrokeRR(0.5f, 0.5f, wd - 1, ht - 1, 8, Cc(255, 255, 255, 0.16f));
        FillRR(1, 1, wd - 2, 1, 0, Cc(255, 255, 255, 0.22f));
        if (gAnim && gAmbient) {
            float per = 2 * (wd + ht), d = fmodf(gTime * 160.f, per), px, py;
            if (d < wd) { px = d; py = 0; } else if (d < wd + ht) { px = wd; py = d - wd; } else if (d < 2 * wd + ht) { px = wd - (d - wd - ht); py = ht; } else { px = 0; py = ht - (d - 2 * wd - ht); }
            GlowCircle(px, py, 22.f, 0.35f);
            GlowCircle(px, py, 6.f, 0.6f);
        }
    }
    if (fadeLayer) gDC->PopLayer();
    else if (sh < 0.999f) FillRR(0, 0, LWd(), LHt(), 0, D2D1::ColorF(0, 0, 0, 1.f - sh));
    LensEnd(lensBack);
    if (sh > 0.98f) { rt->SetTransform(D2D1::Matrix3x2F::Identity()); gA = 1.f; DrawTooltip(); }   // on top of the glass knobs
    HRESULT hr = rt->EndDraw();
    if (gUseSwap) {
        HRESULT pr = hr == D2DERR_RECREATE_TARGET ? hr : gSwap->Present(1, 0);
        if (hr == D2DERR_RECREATE_TARGET || pr == DXGI_ERROR_DEVICE_REMOVED || pr == DXGI_ERROR_DEVICE_RESET) gUseSwap = false;
    } else if (hr == D2DERR_RECREATE_TARGET) { ReleaseCtx(gMainCtx); SafeRelease(gHwndRT); gRtGen++; GrainReset(); }
}

// ================================================================== live state (smooth screen transitions)
static void TargetState(float* tg, float* tm, float* tnv, float& tmag) {
    for (int i = 0; i < NG; i++) tg[i] = (float)GDEF[i];
    for (int i = 0; i < NM; i++) tm[i] = (float)MDEF[i];
    for (int d = 0; d < 4; d++) tnv[d] = d < (int)NV.size() ? (float)NV[d].orig : 0.f;
    tmag = 0.f;
    if (!gEnabled || gCompare || gCompareHold || gWiz || (gTun && gTunStep >= 1 && gTunStep <= 5) || gTunBefore) return;   // tuning steps judge the bare screen          // wizard compares the bare screens
    Profile src = P[cur];
    if (gPreviewLook >= 0 && gPreviewLook < NLOOKS) ApplyLookTo(src, LOOKS[gPreviewLook]);
    float k = gIntensity / 100.f;
    for (int i = 0; i < NG; i++) tg[i] = GDEF[i] + (src.g[i] - GDEF[i]) * k;
    if (src.magOn && gMagOk) { for (int i = 0; i < NM; i++) tm[i] = MDEF[i] + (src.m[i] - MDEF[i]) * k; tmag = 1.f; }
    for (int d = 0; d < (int)NV.size() && d < 4; d++)
        tnv[d] = src.nv[d] >= 0 ? NV[d].neutral + (src.nv[d] - NV[d].neutral) * k : (float)NV[d].orig;
}
static bool UpdateLive(float dt) {
    float tg[NG], tm[NM], tnv[4], tmag; TargetState(tg, tm, tnv, tmag);
    bool snap = !gLiveInit || !gSmooth || !gAnim || gDrag >= 0 || wDrag >= 0 || !IsWindowVisible(hWnd) || IsIconic(hWnd);
    float a = snap ? 1.f : 1.f - expf(-(2.f + gTransSpeed * 0.16f) * dt);
    bool moving = false;
    auto step = [&](float& v, float t, float eps) {
        float d = t - v; if (fabsf(d) <= eps) { v = t; return; }
        v += d * a; if (fabsf(t - v) <= eps) v = t; else moving = true;
    };
    for (int i = 0; i < NG; i++) step(LG[i], tg[i], 0.02f);
    for (int i = 0; i < NM; i++) step(LM[i], tm[i], 0.02f);
    for (int d = 0; d < 4; d++) step(LNV[d], tnv[d], 0.05f);
    step(LMag, tmag, 0.002f);
    gLiveInit = true;
    AState s; memset(&s, 0, sizeof s);
    bool mdef = true;
    for (int i = 0; i < NG; i++) s.g[i] = roundf(LG[i] * 10.f) / 10.f;
    for (int i = 0; i < NM; i++) { s.m[i] = roundf(LM[i] * 10.f) / 10.f; if (fabsf(LM[i] - MDEF[i]) > 0.05f) mdef = false; }
    s.magOn = (tmag > 0.5f || !mdef) ? 1 : 0;
    gLiveMagOn = s.magOn != 0;
    for (int d = 0; d < 4; d++) s.nv[d] = d < (int)NV.size() ? (int)lroundf(LNV[d]) : -1;
    s.mask = gMonMask;
    for (int i = 0; i < MAXMON; i++) for (int k = 0; k < NCAL; k++) s.cal[i][k] = (float)gCal[i][k];
    s.calOn = gCalOn ? 1 : 0;
    for (int i = 0; i < MAXMON; i++) for (int k = 0; k < NTU; k++) s.tune[i][k] = (float)gTune[i][k];
    s.tuneOn = (gTuneOn && (gEnabled || gTun) && !gTunBefore && !gCompare && !gCompareHold) ? 1 : 0;
    {   // the colour part covers every screen: use the screen being tuned, otherwise the main one
        int mm = 0; for (int i = 0; i < (int)MON.size() && i < MAXMON; i++) if (MON[i].primary) mm = i;
        if (gTun) mm = TunM();
        float M[3][3]; bool any = TuneMat(s.tune[mm], mm, M);
        for (int r = 0; r < 3; r++) for (int c = 0; c < 3; c++) s.tm[r * 3 + c] = M[r][c];
        s.tmOn = s.tuneOn && any && gMagOk ? 1 : 0;
    }
    PostState(s, false);
    if (moving) gWDirty = true;
    return moving;
}

// ================================================================== animation update
static bool Approach(float& v, float target, float dt, float speed) {
    if (!gAnim) { bool ch = v != target; v = target; return ch; }
    float d = target - v;
    if (fabsf(d) < 0.002f) { bool ch = v != target; v = target; return ch; }
    v += d * (1.f - expf(-speed * dt));
    return true;
}
static bool Eligible(const Item& it) {
    if (!ItemVisible(it)) return false;
    if (it.t == T_BUTTON && it.active && !it.active()) return false;
    if (it.page >= PG_XPOP && it.page <= PG_CPOPC) {
        if (gColPop) return it.page == (gCompact ? PG_CPOPC : PG_CPOP) && gColT > 0.4f;
        if (gPartPop) return it.page == (gCompact ? PG_XPOPC : PG_XPOP) && gPartT > 0.4f;
        return false;
    }
    if (gColPop || gPartPop) return false;
    if (gResConfirm) return it.page == PG_RESC;
    if (it.page == PG_RESC) return false;
    if (gTun) return it.page == PG_TUN && TunItemOn(it) && gTunSp.x > 0.5f;
    if (it.page == PG_TUN) return false;
    if (gWiz) {
        if (it.page != PG_WIZ || !WizItemOn(it)) return false;
        if (it.t == T_SLIDER && (gWizTgt < 0 || (gWizTgt == gWizRef && MON.size() > 1))) return false;
        return true;
    }
    if (it.page == PG_WIZ) return false;
    if (gUpdAsk && !gCompact) return it.page == PG_UPD;                 // (compact mode shows it once you open the full window)
    if (it.page == PG_UPD) return false;
    if (gShare) return it.page == PG_SHARE;
    if (it.page == PG_SHARE) return false;
    if (gCompact) return it.page == PG_COMPACT && gModeT > 0.5f;
    if (it.page == PG_COMPACT) return false;
    if (gSettings) return it.page == PG_SC || it.page == SetPg(gSetTab) || (it.page == PG_GLOBAL && it.t == T_ICON && it.arg == 0);
    if (it.page == PG_GLOBAL) return true;
    if (it.page >= NPAGES) return false;
    return it.page == gPage && gPageT > 0.35f;
}
static int HitTest(float x, float y) {
    for (int i = (int)IT.size() - 1; i >= 0; i--) {
        const Item& it = IT[i];
        if (it.t == T_LABEL || !Eligible(it)) continue;
        float tx = x, ty = y;
        if (gCompact && it.page == PG_COMPACT && it.r.y >= CTOP && (y < CTOP || y > CH - 56)) continue;
        if (it.page < NPAGES || (it.page == PG_COMPACT && it.r.y >= CTOP)) { tx -= gParOX; ty -= gParOY; }
        if (tx >= it.r.x && tx <= it.r.x + it.r.w && ty >= it.r.y && ty <= it.r.y + it.r.h) return i;
    }
    return -1;
}
static void UpdateEdits() {}
static void Update(float dt) {
    bool busy = false;
    if (gRebuild) {
        gRebuild = false; gNumIdx = -1; gHot = gDown = gDrag = -1;
        // any drag that pointed at an item of the old list must end: the new list has different items
        if (gTunPadDrag >= 0 || gXCDrag >= 0 || gWDrag >= 0 || gCPDrag || gXGDrag || gFontDrag >= 0) ReleaseCapture();
        gTunPadDrag = gXCDrag = gWDrag = gXGItem = gCPItem = gTipIdx = gFontDrag = -1; gCPDrag = false; gXGDrag = false; gFontRail = false;
        BuildUI(); gTabClock = 10.f;
    }
    if (gNumIdx >= 0) { busy = true; gCaretT += dt; }
    if (gZoomCap) {
        busy = true;
        for (int k = 2; k < 255; k++) {
            if (k == VK_SHIFT || k == VK_CONTROL || k == VK_MENU) continue;
            bool d = (GetAsyncKeyState(k) & 0x8000) != 0;
            if (d && !gZCapDown[k]) { if (k != VK_ESCAPE) gZoomKey = k; gZoomCap = false; SaveIni(); Kick(); break; }
            gZCapDown[k] = d;
        }
    }
    { static LONG lastPct = 100; if (gGammaPct != lastPct) { lastPct = gGammaPct; Kick(); } }
    busy |= Approach(gNumT, gNumIdx >= 0 ? 1.f : 0.f, dt, gNumIdx >= 0 ? 18.f : 12.f);
    busy |= Approach(gPageT, 1.f, dt, 9.f);
    busy |= gSetSp.Step(gSettings ? 1.f : 0.f, dt, 230.f, 24.f);
    gSetT = Clamp01(gSetSp.x);
    busy |= Approach(gGear, gSettings ? 1.f : 0.f, dt, 7.f);
    busy |= Approach(gShowT, (float)gShowTarget, dt, 10.f);
    busy |= gNavSp.Step(NAVY + NAV_SLOT[gPage] * NAVS, dt, 280.f, 24.f);
    busy |= Approach(gResT, gResConfirm ? 1.f : 0.f, dt, gResConfirm ? 9.f : 12.f);
    if (BdBusy()) busy = true;                                         // the backdrop is moving
    if (LensUpdate(dt)) busy = true;                                   // the cursor lens is moving
    {   // font list scroll glides (Appearance tab; it ran only on the Backdrop tab before, so the wheel did nothing)
        float df = gFontScrT - gFontScr;
        if (fabsf(df) > 0.3f && gAnim) { gFontScr += df * (1.f - expf(-14.f * dt)); busy = true; } else gFontScr = gFontScrT;
    }
    if (gSettings && gSetTab == 5) {                                   // gallery scroll glides
        float d = gBgScrT - gBgScr;
        if (fabsf(d) > 0.3f && gAnim) { gBgScr += d * (1.f - expf(-14.f * dt)); busy = true; } else gBgScr = gBgScrT;
    }
    if (gSettings && gSetTab == 5 && gAnim && gBgAnim) busy = true;    // live backdrop thumbnails
    if ((gPage == 7 && !gCompact) || (gCompact && gCTab == 8) || gPartPop) {
        if (gAnim) busy = true;                                   // animated thumbnails and preview
        float mxs = XGalMax();
        if (!gXGDrag) {
            gXGTgt = std::max(0.f, std::min(mxs, gXGTgt));
            float d = gXGTgt - gXGPos;
            if (fabsf(d) > 0.3f && gAnim) { gXGPos += d * (1.f - expf(-13.f * dt)); busy = true; } else gXGPos = gXGTgt;
        }
        busy |= Approach(gXPop, 0.f, dt, 5.f);
        float tt = gXTest ? 1.f : 0.f;
        if (gXTestT != tt) { gXTestT = gXTest ? std::min(1.f, gXTestT + dt * 22.f) : std::max(0.f, gXTestT - dt * 7.f); busy = true; }
    }
    if ((gPage == 6 && !gCompact) || (gCompact && gCTab == 7)) {
        for (int k = 0; k < 2; k++) {
            Wheel& wh = gWh[k];
            if (WheelCount(k) <= 0 || wh.drag) { if (wh.drag) busy = true; continue; }
            float x = wh.tgt - wh.pos;
            if (!gAnim) { wh.pos = wh.tgt; wh.vel = 0.f; continue; }
            if (fabsf(x) > 0.0006f || fabsf(wh.vel) > 0.0006f) {
                float sdt = std::min(dt, 0.02f); int steps = (int)ceilf(dt / sdt);
                for (int q = 0; q < steps; q++) { float acc = (wh.tgt - wh.pos) * 170.f - wh.vel * 24.f; wh.vel += acc * sdt; wh.pos += wh.vel * sdt; }
                busy = true;
            } else { wh.pos = wh.tgt; wh.vel = 0.f; }
        }
        int n0 = WheelCount(0);
        if (n0 > 0) {
            int rs = std::max(0, std::min(n0 - 1, (int)lroundf(gWh[0].drag ? gWh[0].pos : gWh[0].tgt)));
            if (rs != gWResSel) { gWResSel = rs; WheelBuildHz(); gSelPop = 1.f; }
        }
        int n1 = WheelCount(1);
        if (n1 > 0) gWHzSel = std::max(0, std::min(n1 - 1, (int)lroundf(gWh[1].drag ? gWh[1].pos : gWh[1].tgt)));
        float fw = 1.f, fh = 1.f;
        if (const WEnt* e = WSel()) {
            DMode nat = NativeOf(gRM);
            float arN = nat.w ? (float)nat.w / nat.h : 16.f / 9.f, ar = (float)e->w / e->h;
            if (!gResStretch && fabsf(ar - arN) > 0.01f) { if (ar < arN) fw = ar / arN; else fh = arN / ar; }
        }
        busy |= Approach(gPvW, fw, dt, 10.f);
        busy |= Approach(gPvH, fh, dt, 10.f);
        busy |= Approach(gSelPop, 0.f, dt, 5.f);
    }
    if (gResConfirm) busy = true;
    busy |= gTabSp.Step(SPX + 30 + STAB_SLOT[gSetTab] * 120.f, dt, 320.f, 28.f);
    busy |= Approach(gCmpT, (gCompare || gCompareHold) ? 1.f : 0.f, dt, 16.f);
    busy |= gShareSp.Step(gShare ? 1.f : 0.f, dt, 230.f, 24.f);
    busy |= gUpdSp.Step(gUpdAsk && !gCompact ? 1.f : 0.f, dt, 230.f, 22.f);
    if (gUpdAsk && (gUpdDl == 1 || gUpdSp.x > 0.01f)) busy = true;   // progress and the badge's ring keep animating
    busy |= gWizSp.Step(gWiz ? 1.f : 0.f, dt, 230.f, 24.f);
    busy |= gWizProg.Step((float)gWizStep, dt, 160.f, 20.f);
    if (gAnim) { gWizStepT += dt; if (gWizStepT < 0.5f) busy = true; } else gWizStepT = 10.f;
    busy |= gTunSp.Step(gTun ? 1.f : 0.f, dt, 230.f, 24.f);
    {   // tooltips: hover a moment
        int th = (gDown < 0 && gDrag < 0 && gTunPadDrag < 0 && GetForegroundWindow() == hWnd) ? gHot : -1;
        if (th != gTipIdx) { gTipIdx = th; gTipT = 0.f; }
        else if (th >= 0) { if (gTipT < 0.75f) busy = true; gTipT += dt; }
    }
    if (gAnim) { gTunStepT += dt; if (gTunStepT < 0.5f) busy = true; } else gTunStepT = 10.f;
    if (gTun) {                                                        // the tuner follows whichever screen the window is on
        int wm = TunWinMon();
        if (wm != gTunMon) { gTunMon = wm; gAbDone = false; AbBegin(0); }
    }
    if (gNoteTarget == 1 && GetTickCount() > gNoteUntil) gNoteTarget = 0;
    busy |= Approach(gNoteT, (float)gNoteTarget, dt, gNoteTarget ? 14.f : 9.f);
    if (gFocus >= 0) { gCaretT += dt; busy = true; }
    if (gAnim) {
        gPageClock += dt; if (gPageClock < 1.4f) busy = true;
        gTabClock += dt; if (gTabClock < 0.5f) busy = true;
        gIntroT += dt; if (gIntroT < 1.6f) busy = true;
    } else gPageClock = gTabClock = gIntroT = 10.f;
    if (gRipT < 1.f) { gRipT = gAnim ? std::min(1.f, gRipT + dt * 1.7f) : 1.f; busy = true; }

    // compact <-> full transition (fade out, resize, fade in)
    if (gWantCompact != gCompact) {
        busy = true;
        if (gAnim) Approach(gModeT, 0.f, dt, 24.f); else gModeT = 0.f;
        if (gModeT < 0.03f) { gCompact = gWantCompact; gModeT = 0.f; gHot = -1; gPageClock = 0.f; gIntroT = 0.f; ApplyWindowSize(); }
    } else busy |= Approach(gModeT, 1.f, dt, 9.f);

    // parallax depth + particles + card hover
    {
        float tx = 0.f, ty = 0.f;
        if (gParallax && gAnim && gMX > -100 && !gSettings && !gShare && !gWiz && gDrag < 0) {
            tx = -(gMX - LWd() / 2) / (LWd() / 2) * 5.f; ty = -(gMY - LHt() / 2) / (LHt() / 2) * 4.f;
        }
        if (gDrag < 0) { busy |= Approach(gParBX, tx, dt, 5.f); busy |= Approach(gParBY, ty, dt, 5.f); }
        busy |= Approach(gPartT, gPartPop ? 1.f : 0.f, dt, gPartPop ? 9.f : 16.f);
        busy |= Approach(gColT, gColPop ? 1.f : 0.f, dt, gColPop ? 10.f : 18.f);
        if (gCompact) {
            busy |= gCTabSp.Step(CSLOT[gCTab] * CW, dt, 150.f, 23.f);
            busy |= gCPillSp.Step(14.f + CSLOT[gCTab] * CTW, dt, 300.f, 26.f);
            for (int t = 0; t < 9; t++) {
                gCScrT[t] = std::max(0.f, std::min(gCMax[t], gCScrT[t]));
                if (fabsf(gCScrT[t] - gCScr[t]) > 0.3f && gAnim) { gCScr[t] += (gCScrT[t] - gCScr[t]) * (1.f - expf(-14.f * dt)); busy = true; } else gCScr[t] = gCScrT[t];
            }
        }
        gParOX = gParBX - (gCompact ? gCTabSp.x : 0.f);
        gParOY = gParBY - (gCompact ? gCScr[gCTab] : 0.f);
        if (gAmbient && gAnim)
            for (auto& p : PT) { p.y -= p.vy * dt; p.x += sinf(gTime * p.f + p.ph) * 5.f * dt; if (p.y < -8.f) { p.y = H + 8.f; p.x = Rnd() * W; } }
        int pg = gCompact ? PG_COMPACT : gPage;
        for (int c = 0; c < (int)CARDS.size() && c < (int)gCardHov.size(); c++) {
            if (CARDS[c].page != pg) { gCardHov[c] = 0.f; continue; }
            const RF& r = CARDS[c].r; float mx = gMX - gParOX, my = gMY - gParOY;
            bool in = !gSettings && !gShare && !gWiz && mx >= r.x && mx <= r.x + r.w && my >= r.y && my <= r.y + r.h;
            busy |= Approach(gCardHov[c], in ? 1.f : 0.f, dt, 10.f);
        }
    }

    // live hover preview on Looks
    int lh = -1;
    if (gHoverPrev && !gSettings && gHot >= 0 && IT[gHot].arg < NLOOKS && GetForegroundWindow() == hWnd &&
        ((!gCompact && gPage == 3 && IT[gHot].t == T_LOOK) || (gCompact && IT[gHot].t == T_LOOKCHIP))) lh = IT[gHot].arg;
    if (lh != gLookHoverIdx) {
        gLookHoverIdx = lh; gLookHoverTick = GetTickCount();
        if (lh < 0) gPreviewLook = -1; else if (gPreviewLook >= 0) gPreviewLook = lh;
    } else if (lh >= 0 && gPreviewLook != lh && GetTickCount() - gLookHoverTick > 220) gPreviewLook = lh;

    bool setVis = gSettings || gSetSp.x > 0.003f;
    for (int i = 0; i < (int)IT.size(); i++) {
        Item& it = IT[i];
        bool vis = gCompact ? it.page == PG_COMPACT : (it.page == gPage || it.page == PG_GLOBAL || (setVis && it.page >= PG_S0 && it.page <= PG_SC));
        if (it.page == PG_SHARE) vis = gShare || gShareSp.x > 0.003f;
        if (it.page == PG_UPD) vis = gUpdAsk || gUpdSp.x > 0.003f;
        if (it.page == PG_WIZ) vis = gWiz || gWizSp.x > 0.003f;
        if (it.page == PG_TUN) vis = gTun || gTunSp.x > 0.003f;
        if (it.page == PG_S5) vis = setVis;
        if (it.page == PG_RESC) vis = gResConfirm || gResT > 0.003f;
        if (it.page == PG_XPOP || it.page == PG_XPOPC) vis = it.page == (gCompact ? PG_XPOPC : PG_XPOP) && (gPartPop || gPartT > 0.003f);
        if (it.page == PG_CPOP || it.page == PG_CPOPC) vis = it.page == (gCompact ? PG_CPOPC : PG_CPOP) && (gColPop || gColT > 0.003f);
        if (!vis) continue;
        bool hot = (gHot == i) && Eligible(it);
        busy |= Approach(it.hov, hot ? 1.f : 0.f, dt, 18.f);
        busy |= Approach(it.prs, (gDown == i) ? 1.f : 0.f, dt, gDown == i ? 30.f : 9.f);
        busy |= Approach(it.flash, 0.f, dt, 4.f);
        if (it.t == T_SLIDER) {
            float tgt = (float)it.get();
            if (!it.init || gDrag == i) { it.vis = tgt; it.init = true; }
            else busy |= Approach(it.vis, tgt, dt, 16.f);
            busy |= it.sp.Step(gDrag == i ? 1.f : 0.f, dt, 260.f, 13.f);   // knob morph: white pill <-> clear lens, with a little bounce
            float nv = (it.vis - it.mn) / (float)std::max(1, it.mx - it.mn);
            if (it.kp < -0.5f || dt <= 0.f) it.kp = nv;
            float inst = (nv - it.kp) / std::max(dt, 0.001f); it.kp = nv;
            it.kv += (inst - it.kv) * Clamp01(dt * 18.f);
            if (fabsf(it.kv) > 0.01f) busy = true; else it.kv = 0.f;
        } else if (it.t == T_TOGGLE) {
            float tgt = it.get() ? 1.f : 0.f;
            if (!it.init) { it.sp.x = tgt; it.init = true; }
            busy |= it.sp.Step(tgt, dt, 420.f, 24.f);
        } else if (it.t == T_NAV) busy |= Approach(it.vis, gPage == it.arg ? 1.f : 0.f, dt, 12.f);
        else if (it.t == T_FIELD) busy |= Approach(it.vis, gFocus == it.arg ? 1.f : 0.f, dt, 14.f);
        else if (it.t == T_MON || it.t == T_MONCHIP) {
            float tgt = MaskOn(gMonMask, it.arg) ? 1.f : 0.f;
            if (!it.init) { it.vis = tgt; it.init = true; }
            busy |= Approach(it.vis, tgt, dt, 12.f);
        }
    }
    if (gCap >= 0 || gPreviewLook >= 0) busy = true;
    gBusy = busy;
    if (gShowTarget == 0 && gShowT < 0.02f && IsWindowVisible(hWnd) && !IsIconic(hWnd)) ShowWindow(hWnd, SW_HIDE);
    UpdateEdits();
}

// ================================================================== actions
static void SliderFromX(Item& it, float x) {
    if (it.page < NPAGES || it.page == PG_COMPACT) x -= gParOX;
    float x0 = it.r.x + 7, x1 = it.r.x + it.r.w - 7;
    float t = Clamp01((x - x0) / std::max(1.f, x1 - x0));
    int v = it.mn + (int)(t * (it.mx - it.mn) + 0.5f);
    if (v != it.get()) it.set(v);
    Kick();
}
static std::wstring ForegroundTitle() {           // reads only the title text; never opens the game process
    HWND f = GetForegroundWindow(); if (!f) return L"";
    wchar_t t[256] = {}; GetWindowTextW(f, t, 256);
    std::wstring r = t; for (auto& c : r) c = (wchar_t)towlower(c);
    return r;
}
static void AutoSwitch() {
    static std::wstring last;
    std::wstring e = ForegroundTitle();
    if (e.empty() || e == last) return;
    last = e;
    if (e.find(L"vitality") != std::wstring::npos) return;
    int target = 0;
    for (size_t i = 0; i < P.size(); i++) {
        std::wstring pe = P[i].title; for (auto& c : pe) c = (wchar_t)towlower(c);
        if (!pe.empty() && e.find(pe) != std::wstring::npos) { target = (int)i; break; }
    }
    if (target != cur) { SelectProfile(target); ShowToast(L"AUTO PROFILE", P[cur].name, -1.f); }
}
static void TrayInit() {
    memset(&nid, 0, sizeof nid);
    nid.cbSize = sizeof nid; nid.hWnd = hWnd; nid.uID = 1;
    nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid.uCallbackMessage = WM_APP + 1;
    nid.hIcon = gIconSm ? gIconSm : (gIcon ? gIcon : LoadIconW(nullptr, IDI_APPLICATION));
    wcscpy_s(nid.szTip, L"Vitality");
    Shell_NotifyIconW(NIM_ADD, &nid);
}
static UINT gTaskbarMsg = 0;
static void TrayTip() {                                    // tooltip shows the active profile
    static std::wstring last;
    std::wstring t = L"Vitality  \u00B7  " + P[cur].name + (gEnabled ? L"" : L"  (off)");
    if (t == last) return;
    last = t; CopyW(nid.szTip, 128, t);
    NOTIFYICONDATAW n = nid; n.uFlags = NIF_TIP; Shell_NotifyIconW(NIM_MODIFY, &n);
}
static int FirstActiveGpu() {
    for (int d = 0; d < (int)NV.size() && d < 4; d++) if (MaskOn(gMonMask, NV[d].mon)) return d;
    return NV.empty() ? -1 : 0;
}
static void NudgeVibrance(int pct) {
    PushUndo(true);
    for (size_t d = 0; d < NV.size() && d < 4; d++) {
        if (!MaskOn(gMonMask, NV[d].mon)) continue;
        int span = NV[d].mx - NV[d].mn;
        P[cur].nv[d] = std::max(NV[d].mn, std::min(NV[d].mx, VibLevel((int)d) + span * pct / 100));
    }
    Kick();
}
static void NudgeSaturation(int d) {
    if (!gMagOk) return;
    PushUndo(true);
    P[cur].m[0] = std::max(MMIN[0], std::min(gExt ? MXMAX[0] : MMAX[0], P[cur].m[0] + d));
    P[cur].magOn = 1; Kick();
}

// ================================================================== floating layers (per-pixel alpha, Direct2D)
typedef HRESULT (WINAPI *PFN_GDFM)(HMONITOR, int, UINT*, UINT*);
static PFN_GDFM pGetDpiForMonitor = nullptr;
static float MonScale(HMONITOR hm) {
    UINT x = 96, y = 96;
    if (pGetDpiForMonitor && SUCCEEDED(pGetDpiForMonitor(hm, 0, &x, &y))) return x / 96.f;
    HDC dc = GetDC(nullptr); int d = GetDeviceCaps(dc, LOGPIXELSX); ReleaseDC(nullptr, dc); return d / 96.f;
}
struct Layer {
    HWND h = nullptr; float lw = 0, lh = 0, s = 0; int pw = 0, ph = 0;
    HDC mem = nullptr; HBITMAP bmp = nullptr, old = nullptr; ID2D1DCRenderTarget* dcrt = nullptr; Ctx ctx; void* bits = nullptr;
    void Free() {
        ReleaseCtx(ctx); if (dcrt) gRtGen++; SafeRelease(dcrt);
        if (mem) { SelectObject(mem, old); DeleteObject(bmp); DeleteDC(mem); mem = nullptr; bmp = nullptr; }
    }
    void Ensure(float scale) {
        int npw = (int)ceilf(lw * scale), nph = (int)ceilf(lh * scale);
        if (dcrt && fabsf(scale - s) < 0.01f && npw == pw && nph == ph) return;
        Free(); s = scale; pw = npw; ph = nph;
        HDC sdc = GetDC(nullptr); mem = CreateCompatibleDC(sdc);
        BITMAPINFO bi; memset(&bi, 0, sizeof bi);
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER); bi.bmiHeader.biWidth = pw; bi.bmiHeader.biHeight = -ph;
        bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        bits = nullptr; bmp = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        old = (HBITMAP)SelectObject(mem, bmp); ReleaseDC(nullptr, sdc);
        D2D1_RENDER_TARGET_PROPERTIES p = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.f * s, 96.f * s);
        if (FAILED(gD2D->CreateDCRenderTarget(&p, &dcrt))) { dcrt = nullptr; return; }
        RECT rc = { 0, 0, pw, ph }; dcrt->BindDC(mem, &rc);
        dcrt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        ctx.rt = dcrt; CreateCtxRes(ctx);
    }
    bool Begin() {
        if (!dcrt) return false;
        C = &ctx; gA = 1.f;
        dcrt->BeginDraw(); dcrt->SetTransform(D2D1::Matrix3x2F::Identity()); dcrt->Clear(D2D1::ColorF(0, 0, 0, 0));
        return true;
    }
    void End(POINT* dst, float alpha) {
        HRESULT hr = dcrt->EndDraw();
        if (hr == D2DERR_RECREATE_TARGET) { float sc = s; Free(); s = 0; Ensure(sc); return; }
        Present(dst, alpha);
    }
    void Present(POINT* dst, float alpha) {
        POINT src = { 0, 0 }; SIZE sz = { pw, ph };
        BLENDFUNCTION bf = { AC_SRC_OVER, 0, (BYTE)(Clamp01(alpha) * 255.f), AC_SRC_ALPHA };
        UpdateLayeredWindow(h, nullptr, dst, &sz, mem, &src, 0, &bf, ULW_ALPHA);
    }
};
static Layer LT;
static std::vector<Layer> LI;                                  // identify, one per screen
static std::vector<Layer> gPatch;                                  // match-screens test patches, one per screen
static std::vector<POINT> gPatchPos;
static const float TW = 340, TH = 110, IW = 380, IH = 270;
static float gToastT = 0.f; static int gToastTarget = 0; static DWORD gToastUntil = 0; static bool gToastDirty = false;
static std::wstring gToastTitle, gToastValue; static float gToastFrac = -1.f;
static float gIdentT = 0.f; static int gIdentTarget = 0; static DWORD gIdentUntil = 0;
static bool gFS = false;
static HINSTANCE gInst;

static bool IsFullscreenForeground() {
    HWND f = GetForegroundWindow();
    if (!f || f == hWnd || f == GetDesktopWindow() || f == GetShellWindow()) return false;
    wchar_t cls[64] = {}; GetClassNameW(f, cls, 64);
    if (!wcscmp(cls, L"WorkerW") || !wcscmp(cls, L"Progman")) return false;
    RECT r; if (!GetWindowRect(f, &r)) return false;
    MONITORINFO mi; mi.cbSize = sizeof mi;
    if (!GetMonitorInfoW(MonitorFromWindow(f, MONITOR_DEFAULTTONEAREST), &mi)) return false;
    return r.left <= mi.rcMonitor.left && r.top <= mi.rcMonitor.top && r.right >= mi.rcMonitor.right && r.bottom >= mi.rcMonitor.bottom;
}
static void ShowToast(const std::wstring& t, const std::wstring& v, float frac) {
    if (GetForegroundWindow() == hWnd && IsWindowVisible(hWnd) && !IsIconic(hWnd)) {
        gNoteTitle = t; gNoteValue = v; gNoteTarget = 1; gNoteUntil = GetTickCount() + 1700; Kick();
        return;
    }
    if (!gToasts || !LT.h || (gHideFS && gFS)) return;
    gToastTitle = t; gToastValue = v; gToastFrac = frac;
    gToastTarget = 1; gToastUntil = GetTickCount() + 1500; gToastDirty = true;
}
static void LayerShadow(float x, float y, float w, float h, float r) {
    for (int i = 8; i >= 1; --i) FillRR(x - i, y - i + 5, w + i * 2, h + i * 2, r + i, D2D1::ColorF(0, 0, 0, 0.035f));
}
static void RenderToast() {
    const float x = 18, y = 18, w = TW - 36, h = TH - 36;
    LayerShadow(x, y, w, h, 14);
    GlowRR(x, y, w, h, 14, 0.4f);
    FillRR(x, y, w, h, 14, D2D1::ColorF(0.025f, 0.025f, 0.025f, 0.94f));
    StrokeRR(x, y, w, h, 14, Wa(0.2f));
    Tracked(gToastTitle, x + 18, y + 13, 10.f, 1, Cc(160, 160, 160), 2.2f);
    Txt(gToastValue, x + 120, y + 9, w - 138, 24, 15, 1, Cc(255, 255, 255), 2);
    if (gToastFrac >= 0.f) {
        float f = Clamp01(gToastFrac), bx = x + 18, bw = w - 36, by = y + 40;
        FillRR(bx, by - 1, bw, 2, 1, Cc(50, 50, 50));
        FillRR(bx, by - 1, bw * f, 2, 1, Cc(255, 255, 255));
        GlowCircle(bx + bw * f, by, 4, 0.8f);
        Circle(bx + bw * f, by, 4, Cc(255, 255, 255));
    }
    Txt(L"PROFILE  \u00B7  " + P[cur].name, x + 18, y + h - 22, w - 36, 14, 10.5f, 0, Cc(120, 120, 120));
}
static int WVibGet() {
    int d = FirstActiveGpu(); if (d < 0) return 0;
    return (int)lroundf((VibLevel(d) - NV[d].neutral) * 100.f / std::max(1, NV[d].mx - NV[d].neutral));
}
static void WVibSet(int b) {
    for (size_t i = 0; i < NV.size() && i < 4; i++)
        if (MaskOn(gMonMask, NV[i].mon)) P[cur].nv[i] = NV[i].neutral + (int)lroundf((NV[i].mx - NV[i].neutral) * b / 100.f);
}
static void RenderPatch(int i) {
    const Mon& m = MON[i];
    float w = gPatch[i].lw, h = gPatch[i].lh;
    bool ref = i == gWizRef, tgt = i == gWizTgt && !ref;
    FillRR(0, 0, w, h, 16, D2D1::ColorF(0.03f, 0.03f, 0.03f, 1.f));
    StrokeRR(0, 0, w, h, 16, ref ? Wa(0.9f) : (tgt ? Wa(0.6f) : Wa(0.2f)), ref || tgt ? 2.f : 1.f);
    float px = 14, py = 14, pw = w - 28, ph = h - 54;
    D2D1_RECT_F pr = Rc(px, py, pw, ph);
    auto fill = [&](float x, float y, float ww, float hh, float v) { C->rt->FillRectangle(Rc(x, y, ww, hh), B(D2D1::ColorF(v, v, v, 1.f))); };
    C->rt->PushAxisAlignedClip(pr, D2D1_ANTIALIAS_MODE_ALIASED);
    switch (gWizStep) {
    case 0: fill(px, py, pw, ph, 128 / 255.f);
            Txt(std::to_wstring(m.num), px, py, pw, ph, std::min(ph * 0.55f, 120.f), 2, D2D1::ColorF(1, 1, 1, 0.95f), 1); break;
    case 1: fill(px, py, pw, ph, 1.f); break;
    case 2: fill(px, py, pw / 2, ph, 1.f); fill(px + pw / 2, py, pw - pw / 2, ph, 128 / 255.f); break;
    case 3: {
        fill(px, py, pw, ph, 0.f);
        static const int LV[4] = { 5, 10, 20, 40 };
        float bw = pw / 9.f;
        for (int k = 0; k < 4; k++) fill(px + bw * (1 + k * 2), py + ph * 0.2f, bw, ph * 0.6f, LV[k] / 255.f);
        break;
    }
    }
    C->rt->PopAxisAlignedClip();
    std::wstring role = ref ? L"REFERENCE" : (tgt ? L"ADJUSTING" : L"");
    Txt(L"Display " + std::to_wstring(m.num) + L"  \u00B7  " + m.name, 18, h - 38, w - 140, 26, 11.5f, 1, D2D1::ColorF(0.85f, 0.85f, 0.85f, 1.f));
    if (!role.empty()) {
        float rw = TextW(role, 9, 3, 1.4f) + 18;
        if (ref) FillRR(w - 18 - rw, h - 34, rw, 18, 9, D2D1::ColorF(1, 1, 1, 1)); else StrokeRR(w - 18 - rw, h - 34, rw, 18, 9, Wa(0.8f));
        TrackedC(role, w - 18 - rw, h - 34, rw, 18, 9, 3, ref ? D2D1::ColorF(0, 0, 0, 1) : D2D1::ColorF(1, 1, 1, 1), 1.4f);
    }
}
static void PlacePatch(int i, float& lw, float& lh, POINT& pos, float& sc) {
    const RECT& rc = MON[i].rc;
    HMONITOR hm = MonitorFromRect(&rc, MONITOR_DEFAULTTONEAREST);
    sc = MonScale(hm);
    RECT mw; GetWindowRect(hWnd, &mw);
    RECT inter; bool overlap = IntersectRect(&inter, &rc, &mw) != 0;
    float want = 560.f * sc, wantH = 400.f * sc;
    RECT area = rc;
    if (overlap) {                                             // use the largest free strip beside the app window
        RECT cand[4] = { { rc.left, rc.top, mw.left, rc.bottom }, { mw.right, rc.top, rc.right, rc.bottom },
                         { rc.left, rc.top, rc.right, mw.top }, { rc.left, mw.bottom, rc.right, rc.bottom } };
        long best = -1;
        for (auto& c : cand) { long a = std::max(0L, c.right - c.left) * std::max(0L, c.bottom - c.top); if (a > best) { best = a; area = c; } }
    }
    float aw = (float)(area.right - area.left) - 40.f * sc, ah = (float)(area.bottom - area.top) - 40.f * sc;
    float k = std::min(1.f, std::min(aw / want, ah / wantH));
    k = std::max(k, 0.35f);
    lw = 560.f * k; lh = 400.f * k;
    int pw = (int)ceilf(lw * sc), ph = (int)ceilf(lh * sc);
    pos.x = (area.left + area.right - pw) / 2; pos.y = (area.top + area.bottom - ph) / 2;
}
static void RenderIdentify(int i, float e) {
    const Mon& m = MON[i];
    bool sel = MaskOn(gMonMask, i);
    const float x = 20, y = 20, w = IW - 40, h = IH - 40;
    LayerShadow(x, y, w, h, 22);
    GlowRR(x, y, w, h, 22, 0.6f);
    FillRR(x, y, w, h, 22, D2D1::ColorF(0.02f, 0.02f, 0.02f, 0.93f));
    StrokeRR(x, y, w, h, 22, Wa(sel ? 0.45f : 0.15f));
    float s = 0.6f + 0.4f * EaseBack(e);
    {
        XF xf(D2D1::Matrix3x2F::Scale(D2D1::SizeF(s, s), D2D1::Point2F(IW / 2, 110)));
        float gl = gGlow / 100.f;
        for (int k = 0; k < 8; k++) { float a = k * 0.785398f; Txt(std::to_wstring(m.num), x + cosf(a) * 2.5f, 40 + sinf(a) * 2.5f, w, 130, 110, 2, Wa(0.06f * gl * (sel ? 1.f : 0.4f)), 1); }
        Txt(std::to_wstring(m.num), x, 40, w, 130, 110, 2, sel ? Cc(255, 255, 255) : Cc(120, 120, 120), 1);
    }
    Txt(m.name, x, 170, w, 22, 15, 1, Cc(255, 255, 255), 1);
    Txt(std::to_wstring(m.rc.right - m.rc.left) + L" \u00D7 " + std::to_wstring(m.rc.bottom - m.rc.top) + (m.hz > 1 ? L"  \u00B7  " + std::to_wstring(m.hz) + L" Hz" : L""),
        x, 192, w, 18, 11, 0, Cc(140, 140, 140), 1);
    float pw = 96, px = (IW - pw) / 2, py = 214;
    if (sel) { FillRR(px, py, pw, 20, 10, Cc(255, 255, 255)); TrackedC(L"SELECTED", px, py, pw, 20, 9, 3, Cc(0, 0, 0), 1.4f); }
    else { StrokeRR(px, py, pw, 20, 10, Cc(90, 90, 90)); TrackedC(L"EXCLUDED", px, py, pw, 20, 9, 3, Cc(120, 120, 120), 1.4f); }
}
// ---- zoom lens: Desktop Duplication capture -> scaled into a click-through, capture-excluded window
struct ZCap {
    ID3D11Device* dev = nullptr; ID3D11DeviceContext* ctx = nullptr; IDXGIOutputDuplication* dup = nullptr;
    ID3D11Texture2D* full = nullptr; ID3D11Texture2D* stage = nullptr;
    HMONITOR mon = nullptr; RECT out = { 0, 0, 0, 0 }; int sw = 0, sh = 0; bool have = false, haveFull = false;
    std::vector<BYTE> px; DWORD retryAt = 0;
};
static ZCap gZC;
static ID2D1Device* gZD2D = nullptr; static ID2D1DeviceContext* gZDC = nullptr; static Ctx gZCtx;
static ID2D1Bitmap1 *gZSrc = nullptr, *gZMid = nullptr, *gZTgt = nullptr, *gZRead = nullptr;
static ID2D1Effect* gZSharpFx = nullptr; static int gZMidW = 0, gZMidH = 0, gZTgtW = 0, gZTgtH = 0, gZReadW = 0, gZReadH = 0;
static const char* kZoomHLSL = R"HLSL(
cbuffer C : register(b0) { float2 srcOrigin; float2 srcSize; float2 texSize; float2 dstSize; float sharp; float3 pad; };
Texture2D tex : register(t0);
float4 VS(uint id : SV_VertexID) : SV_Position { float2 p = float2((id << 1) & 2, id & 2); return float4(p * float2(2, -2) + float2(-1, 1), 0, 1); }
float L3(float x) { x = abs(x); if (x < 1e-4) return 1.0; if (x >= 3.0) return 0.0; float a = 3.14159265 * x; return 3.0 * sin(a) * sin(a / 3.0) / (a * a); }
float3 TS(int2 q) { return tex.Load(int3(clamp(q, int2(0, 0), int2(texSize) - 1), 0)).rgb; }
float3 TD(int2 q) { return tex.Load(int3(clamp(q, int2(0, 0), int2(dstSize) - 1), 0)).rgb; }
float4 PSL(float4 pos : SV_Position) : SV_Target {
    float2 sp = srcOrigin + pos.xy / dstSize * srcSize - 0.5;
    float2 fb = floor(sp); int2 b = int2(fb); float2 f = sp - fb;
    float wx[6]; float wy[6]; float sx = 0, sy = 0;
    [unroll] for (int k = 0; k < 6; k++) { wx[k] = L3(k - 2 - f.x); wy[k] = L3(k - 2 - f.y); sx += wx[k]; sy += wy[k]; }
    float3 acc = 0;
    [unroll] for (int y = 0; y < 6; y++) { float3 row = 0; [unroll] for (int x = 0; x < 6; x++) row += TS(b + int2(x - 2, y - 2)) * wx[x]; acc += row * wy[y]; }
    acc /= (sx * sy);
    float3 c0 = TS(b), c1 = TS(b + int2(1, 0)), c2 = TS(b + int2(0, 1)), c3 = TS(b + int2(1, 1));
    float3 mn = min(min(c0, c1), min(c2, c3)), mx = max(max(c0, c1), max(c2, c3));
    return float4(clamp(acc, mn, mx), 1);
}
float4 PSC(float4 pos : SV_Position) : SV_Target {
    int2 p = int2(pos.xy);
    float3 e = TD(p), b = TD(p + int2(0, -1)), d = TD(p + int2(-1, 0)), f = TD(p + int2(1, 0)), h = TD(p + int2(0, 1));
    float3 mn = min(min(min(d, e), min(f, b)), h), mx = max(max(max(d, e), max(f, b)), h);
    float3 amp = sqrt(saturate(min(mn, 2.0 - mx) / max(mx, 1e-5)));
    float3 w = amp * (-1.0 / lerp(8.0, 5.0, sharp));
    return float4(saturate(((b + d + f + h) * w + e) / (1.0 + 4.0 * w)), 1);
}
)HLSL";
typedef HRESULT (WINAPI *PFN_D3DCompile)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
struct ZFx {
    bool ok = false, tried = false;
    ID3D11VertexShader* vs = nullptr; ID3D11PixelShader* psL = nullptr; ID3D11PixelShader* psC = nullptr; ID3D11Buffer* cb = nullptr;
    ID3D11Texture2D* t1 = nullptr; ID3D11Texture2D* t2 = nullptr; ID3D11RenderTargetView* rtv1 = nullptr; ID3D11RenderTargetView* rtv2 = nullptr;
    ID3D11ShaderResourceView* srv1 = nullptr; ID3D11ShaderResourceView* srvFull = nullptr; ID3D11Texture2D* fullFor = nullptr;
    ID2D1Bitmap1* bmp2 = nullptr; int w = 0, h = 0;
};
static ZFx gZF;
static void ZFxFreeTargets() {
    SafeRelease(gZF.bmp2); SafeRelease(gZF.srv1); SafeRelease(gZF.rtv1); SafeRelease(gZF.rtv2); SafeRelease(gZF.t1); SafeRelease(gZF.t2); gZF.w = gZF.h = 0;
}
static void ZFxFree() {
    ZFxFreeTargets(); SafeRelease(gZF.srvFull); gZF.fullFor = nullptr;
    SafeRelease(gZF.vs); SafeRelease(gZF.psL); SafeRelease(gZF.psC); SafeRelease(gZF.cb);
    gZF.ok = false; gZF.tried = false;
}
static const GUID kClsidSharpen = { 0xc9b887cb, 0xc5ff, 0x4dc5, { 0x97, 0x79, 0x27, 0x3d, 0xcf, 0x41, 0x7c, 0x7d } };
static float gZoomT = 0.f; static bool gZPrevDown = false, gZToggled = false;
static Layer LZ; static bool gZShown = false;
static ID2D1Bitmap* gZBmp = nullptr; static ID2D1BitmapBrush* gZBrush = nullptr; static void* gZBmpRT = nullptr; static int gZBmpW = 0, gZBmpH = 0;
static void SetTimerZoom() { if (gZoomOn || (gXOn && (gXAds || gX.v[XK_SPREAD] > 0 || gX.v[XK_FIRE]))) SetTimer(hWnd, 2, 10, nullptr); else KillTimer(hWnd, 2); }
static void ZCapFree() {
    ZFxFree();
    ReleaseCtx(gZCtx);
    if (gZDC) gZDC->SetTarget(nullptr);
    SafeRelease(gZSharpFx); SafeRelease(gZRead); SafeRelease(gZTgt); SafeRelease(gZMid); SafeRelease(gZSrc);
    SafeRelease(gZDC); SafeRelease(gZD2D); gZMidW = gZMidH = gZTgtW = gZTgtH = gZReadW = gZReadH = 0;
    SafeRelease(gZC.stage); SafeRelease(gZC.full); SafeRelease(gZC.dup); SafeRelease(gZC.ctx); SafeRelease(gZC.dev);
    gZC.mon = nullptr; gZC.have = gZC.haveFull = false; gZC.sw = gZC.sh = 0;
}
static bool ZCapInit(HMONITOR hm) {
    ZCapFree();
    IDXGIFactory1* f = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&f))) return false;
    IDXGIAdapter1* ad = nullptr; IDXGIOutput* out = nullptr; bool found = false;
    for (UINT a = 0; !found && f->EnumAdapters1(a, &ad) != DXGI_ERROR_NOT_FOUND; a++) {
        for (UINT o = 0; ad->EnumOutputs(o, &out) != DXGI_ERROR_NOT_FOUND; o++) {
            DXGI_OUTPUT_DESC d; out->GetDesc(&d);
            if (d.Monitor == hm) { gZC.out = d.DesktopCoordinates; found = true; break; }
            out->Release(); out = nullptr;
        }
        if (!found) { ad->Release(); ad = nullptr; }
    }
    f->Release();
    if (!found) return false;
    D3D_FEATURE_LEVEL lv[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
    HRESULT hr = D3D11CreateDevice(ad, D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, lv, 3, D3D11_SDK_VERSION, &gZC.dev, nullptr, &gZC.ctx);
    IDXGIOutput1* o1 = nullptr;
    if (SUCCEEDED(hr)) hr = out->QueryInterface(__uuidof(IDXGIOutput1), (void**)&o1);
    if (SUCCEEDED(hr)) hr = o1->DuplicateOutput(gZC.dev, &gZC.dup);
    SafeRelease(o1); out->Release(); ad->Release();
    if (SUCCEEDED(hr) && gD2D1) {                             // Direct2D on the capture GPU: cubic upscale + sharpen there
        IDXGIDevice* dxd = nullptr;
        hr = gZC.dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxd);
        if (SUCCEEDED(hr)) hr = gD2D1->CreateDevice(dxd, &gZD2D);
        SafeRelease(dxd);
        if (SUCCEEDED(hr)) hr = gZD2D->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &gZDC);
        if (SUCCEEDED(hr)) {
            gZDC->SetDpi(96.f, 96.f);
            gZCtx.rt = gZDC; CreateCtxRes(gZCtx);
            if (FAILED(gZDC->CreateEffect(kClsidSharpen, &gZSharpFx))) gZSharpFx = nullptr;
        }
    } else if (SUCCEEDED(hr)) hr = E_FAIL;
    if (FAILED(hr)) { ZCapFree(); return false; }
    gZC.mon = hm;
    return true;
}
static bool ZCapGrab(int sx, int sy, int sw, int sh) {      // desktop coordinates, physical pixels
    if (!gZC.dup) return false;
    DXGI_OUTDUPL_FRAME_INFO fi; IDXGIResource* res = nullptr;
    HRESULT hr = gZC.dup->AcquireNextFrame(0, &fi, &res);
    if (hr == DXGI_ERROR_ACCESS_LOST) { HMONITOR m = gZC.mon; ZCapInit(m); return false; }
    if (SUCCEEDED(hr)) {
        ID3D11Texture2D* tex = nullptr;
        if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&tex)) && tex) {
            if (!gZC.full) {
                D3D11_TEXTURE2D_DESC td; tex->GetDesc(&td);
                td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE; td.CPUAccessFlags = 0; td.MiscFlags = 0; td.MipLevels = 1; td.ArraySize = 1;
                if (SUCCEEDED(gZC.dev->CreateTexture2D(&td, nullptr, &gZC.full)) && gZDC) {
                    IDXGISurface* surf = nullptr;
                    if (SUCCEEDED(gZC.full->QueryInterface(__uuidof(IDXGISurface), (void**)&surf))) {
                        gZDC->CreateBitmapFromDxgiSurface(surf, D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE,
                            D2D1::PixelFormat(td.Format, D2D1_ALPHA_MODE_IGNORE), 96.f, 96.f), &gZSrc);
                        surf->Release();
                    }
                }
            }
            if (gZC.full) { gZC.ctx->CopyResource(gZC.full, tex); gZC.haveFull = true; }
            tex->Release();
        }
        res->Release(); gZC.dup->ReleaseFrame();
    }
    if (!gZC.haveFull) return false;                          // keep the newest full frame so static screens still work
    if (gZSrc) return true;
    if (!gZC.stage || gZC.sw != sw || gZC.sh != sh) {
        SafeRelease(gZC.stage);
        D3D11_TEXTURE2D_DESC td; memset(&td, 0, sizeof td);
        td.Width = (UINT)sw; td.Height = (UINT)sh; td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_STAGING; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(gZC.dev->CreateTexture2D(&td, nullptr, &gZC.stage))) return false;
        gZC.sw = sw; gZC.sh = sh;
    }
    const RECT& o = gZC.out;
    int x0 = std::max(sx, (int)o.left), y0 = std::max(sy, (int)o.top), x1 = std::min(sx + sw, (int)o.right), y1 = std::min(sy + sh, (int)o.bottom);
    if (x1 <= x0 || y1 <= y0) return false;
    D3D11_BOX bx = { (UINT)(x0 - o.left), (UINT)(y0 - o.top), 0, (UINT)(x1 - o.left), (UINT)(y1 - o.top), 1 };
    gZC.ctx->CopySubresourceRegion(gZC.stage, 0, (UINT)(x0 - sx), (UINT)(y0 - sy), 0, gZC.full, 0, &bx);
    D3D11_MAPPED_SUBRESOURCE ms;
    if (FAILED(gZC.ctx->Map(gZC.stage, 0, D3D11_MAP_READ, 0, &ms))) return false;
    gZC.px.resize((size_t)sw * sh * 4);
    for (int y = 0; y < sh; y++) memcpy(&gZC.px[(size_t)y * sw * 4], (const BYTE*)ms.pData + (size_t)y * ms.RowPitch, (size_t)sw * 4);
    gZC.ctx->Unmap(gZC.stage, 0);
    gZC.have = true;
    return true;
}
static bool ZoomKeyActive() {
    if (!gZoomOn || gZoomCap) { gZPrevDown = false; return false; }
    bool down = (GetAsyncKeyState(gZoomKey) & 0x8000) != 0;
    if (gZoomHold) { gZPrevDown = down; return down; }
    if (down && !gZPrevDown) gZToggled = !gZToggled;
    gZPrevDown = down;
    return gZToggled;
}
static void RenderZoomRing(float w, float h, float rr) {
    float pad = 14;
    if (gZoomBorder > 0) {
        float a = gZoomBorder / 100.f;
        for (int i = 6; i >= 1; --i) C->rt->DrawRoundedRectangle(D2D1::RoundedRect(Rc(pad, pad, w, h), rr, rr), B(Wa(a * 0.06f)), i * 2.2f);
        C->rt->DrawRoundedRectangle(D2D1::RoundedRect(Rc(pad, pad, w, h), rr, rr), B(Wa(0.35f + 0.6f * a)), 1.6f);
    }
}
static bool ZFxInit() {
    if (gZF.ok) return true;
    if (gZF.tried || !gZC.dev) return false;
    gZF.tried = true;
    HMODULE dc = LoadLibraryW(L"d3dcompiler_47.dll");
    PFN_D3DCompile comp = dc ? (PFN_D3DCompile)GetProcAddress(dc, "D3DCompile") : nullptr;
    if (!comp) return false;
    auto build = [&](const char* entry, const char* target, ID3DBlob** out) {
        ID3DBlob* err = nullptr;
        HRESULT hr = comp(kZoomHLSL, strlen(kZoomHLSL), "zoom", nullptr, nullptr, entry, target, 1 << 15 /* OPTIMIZATION_LEVEL3 */, 0, out, &err);
        SafeRelease(err);
        return SUCCEEDED(hr);
    };
    ID3DBlob *bv = nullptr, *bl = nullptr, *bc = nullptr;
    bool okb = build("VS", "vs_4_0", &bv) && build("PSL", "ps_4_0", &bl) && build("PSC", "ps_4_0", &bc);
    if (okb) {
        okb = SUCCEEDED(gZC.dev->CreateVertexShader(bv->GetBufferPointer(), bv->GetBufferSize(), nullptr, &gZF.vs)) &&
              SUCCEEDED(gZC.dev->CreatePixelShader(bl->GetBufferPointer(), bl->GetBufferSize(), nullptr, &gZF.psL)) &&
              SUCCEEDED(gZC.dev->CreatePixelShader(bc->GetBufferPointer(), bc->GetBufferSize(), nullptr, &gZF.psC));
    }
    SafeRelease(bv); SafeRelease(bl); SafeRelease(bc);
    if (okb) {
        D3D11_BUFFER_DESC bd; memset(&bd, 0, sizeof bd); bd.ByteWidth = 48; bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        okb = SUCCEEDED(gZC.dev->CreateBuffer(&bd, nullptr, &gZF.cb));
    }
    if (!okb) { bool t = gZF.tried; ZFxFree(); gZF.tried = t; return false; }
    gZF.ok = true;
    return true;
}
// Lanczos-3 upscale (anti-ringing) + contrast-adaptive sharpen into a w x h texture, wrapped for Direct2D.
static ID2D1Bitmap1* ZFxRun(int w, int h, float ox, float oy, float sw, float sh) {
    if (!ZFxInit() || !gZC.full || !gZDC) return nullptr;
    if (gZF.fullFor != gZC.full) {
        SafeRelease(gZF.srvFull);
        if (FAILED(gZC.dev->CreateShaderResourceView(gZC.full, nullptr, &gZF.srvFull))) return nullptr;
        gZF.fullFor = gZC.full;
    }
    if (gZF.w != w || gZF.h != h || !gZF.bmp2) {
        ZFxFreeTargets();
        D3D11_TEXTURE2D_DESC td; memset(&td, 0, sizeof td);
        td.Width = (UINT)w; td.Height = (UINT)h; td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(gZC.dev->CreateTexture2D(&td, nullptr, &gZF.t1)) || FAILED(gZC.dev->CreateTexture2D(&td, nullptr, &gZF.t2)) ||
            FAILED(gZC.dev->CreateRenderTargetView(gZF.t1, nullptr, &gZF.rtv1)) || FAILED(gZC.dev->CreateRenderTargetView(gZF.t2, nullptr, &gZF.rtv2)) ||
            FAILED(gZC.dev->CreateShaderResourceView(gZF.t1, nullptr, &gZF.srv1))) { ZFxFreeTargets(); return nullptr; }
        IDXGISurface* surf = nullptr;
        if (SUCCEEDED(gZF.t2->QueryInterface(__uuidof(IDXGISurface), (void**)&surf))) {
            gZDC->CreateBitmapFromDxgiSurface(surf, D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.f, 96.f), &gZF.bmp2);
            surf->Release();
        }
        if (!gZF.bmp2) { ZFxFreeTargets(); return nullptr; }
        gZF.w = w; gZF.h = h;
    }
    D3D11_TEXTURE2D_DESC fd; gZC.full->GetDesc(&fd);
    float cbd[12] = { ox, oy, sw, sh, (float)fd.Width, (float)fd.Height, (float)w, (float)h, 0.35f /* gentle CAS */, 0, 0, 0 };
    ID3D11DeviceContext* c = gZC.ctx;
    c->UpdateSubresource(gZF.cb, 0, nullptr, cbd, 0, 0);
    D3D11_VIEWPORT vp = { 0, 0, (float)w, (float)h, 0, 1 };
    ID3D11ShaderResourceView* nullSrv = nullptr;
    c->IASetInputLayout(nullptr);
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->VSSetShader(gZF.vs, nullptr, 0);
    c->RSSetState(nullptr); c->OMSetBlendState(nullptr, nullptr, 0xffffffff); c->OMSetDepthStencilState(nullptr, 0);
    c->RSSetViewports(1, &vp);
    c->PSSetConstantBuffers(0, 1, &gZF.cb);
    c->OMSetRenderTargets(1, &gZF.rtv1, nullptr);               // pass 1: Lanczos-3
    c->PSSetShader(gZF.psL, nullptr, 0);
    c->PSSetShaderResources(0, 1, &gZF.srvFull);
    c->Draw(3, 0);
    c->PSSetShaderResources(0, 1, &nullSrv);
    c->OMSetRenderTargets(1, &gZF.rtv2, nullptr);               // pass 2: contrast-adaptive sharpen
    c->PSSetShader(gZF.psC, nullptr, 0);
    c->PSSetShaderResources(0, 1, &gZF.srv1);
    c->Draw(3, 0);
    c->PSSetShaderResources(0, 1, &nullSrv);
    c->OMSetRenderTargets(0, nullptr, nullptr);
    return gZF.bmp2;
}
static bool ZEnsureBmp(ID2D1Bitmap1*& b, int w, int h, D2D1_BITMAP_OPTIONS opt, int& cw, int& ch) {
    if (b && cw == w && ch == h) return true;
    SafeRelease(b);
    D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(opt, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.f, 96.f);
    if (FAILED(gZDC->CreateBitmap(D2D1::SizeU(w, h), nullptr, 0, &bp, &b))) { b = nullptr; return false; }
    cw = w; ch = h; return true;
}
// Renders the lens (cubic upscale, optional sharpen, shaped mask, glow ring) on the GPU and copies it into LZ's pixels.
static bool ZoomRenderGPU(int w, int h, float pad, float rr, float sc, const D2D1_RECT_F& src, const D2D1_RECT_F& dst, ID2D1Image* pre) {
    if (!gZDC || !gZSrc || !LZ.bits) return false;
    int pw = LZ.pw, ph = LZ.ph;
    if (!pre && !ZEnsureBmp(gZMid, w, h, D2D1_BITMAP_OPTIONS_TARGET, gZMidW, gZMidH)) return false;
    if (!ZEnsureBmp(gZTgt, pw, ph, D2D1_BITMAP_OPTIONS_TARGET, gZTgtW, gZTgtH)) return false;
    if (!ZEnsureBmp(gZRead, pw, ph, (D2D1_BITMAP_OPTIONS)(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW), gZReadW, gZReadH)) return false;
    ID2D1Image* img = pre;
    if (img) img->AddRef();
    else {                                                     // fallback: cubic upscale + mild thresholded sharpen
        gZDC->SetTarget(gZMid);
        gZDC->BeginDraw();
        gZDC->SetTransform(D2D1::Matrix3x2F::Identity());
        gZDC->Clear(D2D1::ColorF(0, 0, 0, 1));
        gZDC->DrawBitmap(gZSrc, dst, 1.f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC, &src);
        if (FAILED(gZDC->EndDraw())) return false;
        img = gZMid; img->AddRef();
        if (gZSharpFx) {
            gZSharpFx->SetInput(0, gZMid);
            gZSharpFx->SetValue(0 /* SHARPNESS */, 0.6f);
            gZSharpFx->SetValue(1 /* THRESHOLD */, 0.04f);
            img->Release(); gZSharpFx->GetOutput(&img);
        }
    }
    // mask to the lens shape, glow ring
    gZDC->SetTarget(gZTgt);
    gZDC->BeginDraw();
    gZDC->SetTransform(D2D1::Matrix3x2F::Identity());
    gZDC->Clear(D2D1::ColorF(0, 0, 0, 0));
    ID2D1ImageBrush* ib = nullptr;
    if (SUCCEEDED(gZDC->CreateImageBrush(img, D2D1::ImageBrushProperties(D2D1::RectF(0, 0, (float)w, (float)h), D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR), &ib))) {
        ib->SetTransform(D2D1::Matrix3x2F::Translation(pad, pad));
        gZDC->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(pad, pad, pad + w, pad + h), rr, rr), ib);
        ib->Release();
    }
    img->Release();
    if (gZoomBorder > 0) {
        Ctx* sv = C; float sA = gA; C = &gZCtx; gA = 1.f;
        float a = gZoomBorder / 100.f;
        D2D1_ROUNDED_RECT ring = D2D1::RoundedRect(D2D1::RectF(pad, pad, pad + w, pad + h), rr, rr);
        for (int i = 6; i >= 1; --i) gZDC->DrawRoundedRectangle(ring, B(Wa(a * 0.06f)), i * 2.2f * sc);
        gZDC->DrawRoundedRectangle(ring, B(Wa(0.35f + 0.6f * a)), 1.6f * sc);
        C = sv; gA = sA;
    }
    if (FAILED(gZDC->EndDraw())) return false;
    // read back into the layered window's pixels
    if (FAILED(gZRead->CopyFromBitmap(nullptr, gZTgt, nullptr))) return false;
    D2D1_MAPPED_RECT mr;
    if (FAILED(gZRead->Map(D2D1_MAP_OPTIONS_READ, &mr))) return false;
    GdiFlush();
    for (int y = 0; y < ph; y++) memcpy((BYTE*)LZ.bits + (size_t)y * pw * 4, mr.bits + (size_t)y * mr.pitch, (size_t)pw * 4);
    gZRead->Unmap();
    return true;
}
static void ZoomHide() {
    if (LZ.h && IsWindowVisible(LZ.h)) ShowWindow(LZ.h, SW_HIDE);
    gZShown = false;
}
static bool ZoomUpdate(float dt) {
    if (gZoomTest && GetTickCount() > gZoomTestUntil) gZoomTest = false;
    bool want = gEnabled && (ZoomKeyActive() || gZoomTest);       // Effects off = everything off
    if (!want && gZoomT <= 0.f) { if (gZC.dev && !gZoomOn) ZCapFree(); return false; }
    if (!LZ.h) {
        LZ.lw = 100; LZ.lh = 100;
        LZ.h = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            L"VitalityLayer", L"", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, gInst, nullptr);
        if (!LZ.h) return false;
        SetWindowDisplayAffinity(LZ.h, 0x00000011);           // WDA_EXCLUDEFROMCAPTURE: the lens never sees itself
    }
    if (gZoomSmooth && gAnim) Approach(gZoomT, want ? 1.f : 0.f, dt, want ? 16.f : 24.f); else gZoomT = want ? 1.f : 0.f;
    if (gZoomT <= 0.002f) { ZoomHide(); return false; }

    HWND fg = GetForegroundWindow();
    POINT cur; GetCursorPos(&cur);
    HMONITOR hm = gZoomFollow ? MonitorFromPoint(cur, MONITOR_DEFAULTTOPRIMARY) : MonitorFromWindow(fg ? fg : hWnd, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi; mi.cbSize = sizeof mi; GetMonitorInfoW(hm, &mi);
    float sc = MonScale(hm);
    int w = (int)(gZoomW * sc), h = (int)(gZoomH * sc);
    float scx, scy;                                            // what gets magnified (desktop pixels)
    int lcx, lcy;                                              // where the lens sits
    if (gZoomFollow) {
        static float fxs = 0.f, fys = 0.f; static HMONITOR lastMon = nullptr;
        if (!gZShown || lastMon != hm || !gAnim) { fxs = (float)cur.x; fys = (float)cur.y; }
        else { float k = 1.f - expf(-38.f * dt); fxs += (cur.x - fxs) * k; fys += (cur.y - fys) * k; }   // glides, never lags far
        lastMon = hm;
        scx = fxs; scy = fys;
        lcx = (int)lroundf(fxs); lcy = (int)lroundf(fys) + (int)(gZoomOffY * sc);
        const RECT& m = mi.rcMonitor;                           // keep the whole lens on the screen
        lcx = std::max((int)m.left + w / 2, std::min((int)m.right - (w - w / 2), lcx));
        lcy = std::max((int)m.top + h / 2, std::min((int)m.bottom - (h - h / 2), lcy));
    } else {
        lcx = (mi.rcMonitor.left + mi.rcMonitor.right) / 2; lcy = (mi.rcMonitor.top + mi.rcMonitor.bottom) / 2 + (int)(gZoomOffY * sc);
        scx = (float)lcx; scy = (float)lcy;
    }
    int cxp = (int)lroundf(scx), cyp = (int)lroundf(scy);
    int x = lcx - w / 2, y = lcy - h / 2;
    float e = gZoomSmooth && gAnim ? Ease(gZoomT) : 1.f;
    float f = 1.f + (gZoomLvl / 10.f - 1.f) * e;

    if ((gZC.mon != hm || !gZC.dup) && GetTickCount() >= gZC.retryAt) { if (!ZCapInit(hm)) gZC.retryAt = GetTickCount() + 700; }
    int sw = std::max(8, (int)lroundf(w / f)), sh = std::max(8, (int)lroundf(h / f));
    bool ok = gZC.mon == hm && ZCapGrab(cxp - sw / 2, cyp - sh / 2, sw, sh);

    float lw = w / sc, lh = h / sc, rr = gZoomCircle ? std::min(lw, lh) / 2.f : 8.f;
    void* prevRT = LZ.dcrt;
    LZ.lw = lw + 28; LZ.lh = lh + 28; LZ.Ensure(sc);
    if (ok && gZSrc && gZDC) {
        const RECT& o = gZC.out;
        float ow = (float)(o.right - o.left), oh = (float)(o.bottom - o.top);
        float swf = w / f, shf = h / f;                         // exact zoom factor; centre is fixed, so there is no shimmer
        float fx = scx - o.left - swf / 2.f, fy = scy - o.top - shf / 2.f;
        fx = std::max(0.f, std::min(ow - swf, fx)); fy = std::max(0.f, std::min(oh - shf, fy));
        D2D1_RECT_F srcR = D2D1::RectF(fx, fy, fx + swf, fy + shf);
        D2D1_RECT_F dstR = D2D1::RectF(0, 0, (float)w, (float)h);
        float pad = roundf(14.f * sc), rrp = gZoomCircle ? std::min(w, h) / 2.f : 8.f * sc;
        ID2D1Bitmap1* pre = ZFxRun(w, h, fx, fy, swf, shf);
        if (ZoomRenderGPU(w, h, pad, rrp, sc, srcR, dstR, pre)) {
            POINT pos = { x - (int)pad, y - (int)pad };
            LZ.Present(&pos, gZoomSmooth && gAnim ? Ease(gZoomT) : 1.f);
            if (!gZShown) { SetWindowPos(LZ.h, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW); gZShown = true; }
            return true;
        }
        ok = false;
    }
    if (LZ.dcrt != prevRT) { SafeRelease(gZBrush); SafeRelease(gZBmp); gZBmpRT = nullptr; }
    if (!LZ.Begin()) return true;
    D2D1_ROUNDED_RECT shape = D2D1::RoundedRect(Rc(14, 14, lw, lh), rr, rr);
    if (ok) {
        if (!gZBmp || gZBmpRT != RtTok(LZ.dcrt) || gZBmpW != sw || gZBmpH != sh) {
            SafeRelease(gZBrush); SafeRelease(gZBmp);
            D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.f, 96.f);
            if (SUCCEEDED(LZ.dcrt->CreateBitmap(D2D1::SizeU(sw, sh), bp, &gZBmp)))
                LZ.dcrt->CreateBitmapBrush(gZBmp, D2D1::BitmapBrushProperties(D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR), &gZBrush);
            gZBmpRT = RtTok(LZ.dcrt); gZBmpW = sw; gZBmpH = sh;
        }
        if (gZBmp && gZBrush) {
            gZBmp->CopyFromMemory(nullptr, gZC.px.data(), (UINT32)sw * 4);
            D2D1_SIZE_F bs = gZBmp->GetSize();                  // DIPs of the bitmap at 96 dpi
            gZBrush->SetTransform(D2D1::Matrix3x2F::Scale(D2D1::SizeF(lw / bs.width, lh / bs.height)) * D2D1::Matrix3x2F::Translation(14, 14));
            LZ.dcrt->FillRoundedRectangle(shape, gZBrush);
        }
    } else {
        LZ.dcrt->FillRoundedRectangle(shape, B(D2D1::ColorF(0.04f, 0.04f, 0.04f, 0.92f)));
        Txt(L"Can't capture this screen", 14, 14 + lh / 2 - 12, lw, 24, 12, 1, Wa(0.8f), 1);
    }
    RenderZoomRing(lw, lh, rr);
    if (LZ.dcrt->EndDraw() == D2DERR_RECREATE_TARGET) { LZ.Free(); LZ.s = 0; SafeRelease(gZBrush); SafeRelease(gZBmp); return true; }
    POINT pos = { x - (int)(14 * sc), y - (int)(14 * sc) };
    LZ.Present(&pos, gZoomSmooth && gAnim ? Ease(gZoomT) : 1.f);
    if (!gZShown) { SetWindowPos(LZ.h, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW); gZShown = true; }
    return true;                                               // update every frame while the lens is up
}
// ---- crosshair overlay: a tiny click-through window centred on the game's screen
static Layer LXH; static bool gXShown = false; static POINT gXPos = { -99999, -99999 }; static DWORD gXTop = 0;
static HMONITOR gXMon = nullptr;
static void XhHide() { if (LXH.h && IsWindowVisible(LXH.h)) ShowWindow(LXH.h, SW_HIDE); gXShown = false; }
// ---- crosshair as the Windows mouse cursor (the normal arrow is swapped; Windows puts it back on restore)
static const DWORD XCURIDS[] = { 32512, 32513, 32514, 32515, 32516, 32642, 32643, 32644, 32645, 32646, 32648, 32649, 32650, 32651, 32671, 32672 };
static const int XNCUR = (int)(sizeof XCURIDS / sizeof XCURIDS[0]);
static void XCursorRestore() {
    if (!gXCurApplied) return;
    SystemParametersInfoW(SPI_SETCURSORS, 0, nullptr, 0);
    gXCurApplied = false; gXCurHash = 0;
}
static void XCursorReset() {
    gXCursor = false; gXCurApplied = false; gXCurHash = 0;
    SystemParametersInfoW(SPI_SETCURSORS, 0, nullptr, 0);         // also fixes a cursor left over from a crash
    SaveIni(); ShowToast(L"CURSOR", L"Back to normal", -1.f); Kick();
}
// Writes frames (straight-alpha BGRA, n x n) as an animated cursor (.ani) the way Windows expects it.
static bool XWriteAni(const std::wstring& path, const std::vector<std::vector<UINT32>>& frames, int n, int jif) {
    auto u16 = [](std::vector<BYTE>& b, unsigned v) { b.push_back((BYTE)v); b.push_back((BYTE)(v >> 8)); };
    auto u32 = [](std::vector<BYTE>& b, unsigned v) { for (int i = 0; i < 4; i++) b.push_back((BYTE)(v >> (8 * i))); };
    auto tag = [](std::vector<BYTE>& b, const char* t) { b.insert(b.end(), t, t + 4); };
    int maskRow = ((n + 31) / 32) * 4;
    std::vector<BYTE> list; tag(list, "fram");
    for (auto& px : frames) {
        std::vector<BYTE> c;
        u16(c, 0); u16(c, 2); u16(c, 1);                                   // cursor file header
        c.push_back((BYTE)n); c.push_back((BYTE)n); c.push_back(0); c.push_back(0);
        u16(c, (unsigned)(n / 2)); u16(c, (unsigned)(n / 2));             // hotspot in the exact centre
        u32(c, 40u + (unsigned)(n * n * 4 + maskRow * n)); u32(c, 22);
        u32(c, 40); u32(c, (unsigned)n); u32(c, (unsigned)(n * 2)); u16(c, 1); u16(c, 32); u32(c, 0);
        u32(c, (unsigned)(n * n * 4 + maskRow * n)); u32(c, 0); u32(c, 0); u32(c, 0); u32(c, 0);
        for (int y = n - 1; y >= 0; y--) for (int x = 0; x < n; x++) u32(c, px[(size_t)y * n + x]);
        c.insert(c.end(), (size_t)maskRow * n, (BYTE)0);
        tag(list, "icon"); u32(list, (unsigned)c.size()); list.insert(list.end(), c.begin(), c.end());
        if (c.size() & 1) list.push_back(0);
    }
    std::vector<BYTE> body; tag(body, "ACON");
    tag(body, "anih"); u32(body, 36); u32(body, 36); u32(body, (unsigned)frames.size()); u32(body, (unsigned)frames.size());
    u32(body, 0); u32(body, 0); u32(body, 0); u32(body, 0); u32(body, (unsigned)jif); u32(body, 1);
    tag(body, "LIST"); u32(body, (unsigned)list.size()); body.insert(body.end(), list.begin(), list.end());
    std::vector<BYTE> f; tag(f, "RIFF"); u32(f, (unsigned)body.size()); f.insert(f.end(), body.begin(), body.end());
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD wr = 0; BOOL ok = WriteFile(h, f.data(), (DWORD)f.size(), &wr, nullptr); CloseHandle(h);
    return ok && wr == f.size();
}
static void XStraight(std::vector<UINT32>& out, size_t cnt) {        // premultiplied -> straight alpha
    out.resize(cnt);
    for (size_t i = 0; i < cnt; i++) {
        UINT32 c = gXBuf[i], a = c >> 24;
        if (!a) { out[i] = 0; continue; }
        UINT32 r = std::min(255u, ((c >> 16) & 255) * 255 / a), g = std::min(255u, ((c >> 8) & 255) * 255 / a), b = std::min(255u, (c & 255) * 255 / a);
        out[i] = (a << 24) | (r << 16) | (g << 8) | b;
    }
}
static void XCursorUpdate() {
    if (!gXCursor || !gEnabled) { XCursorRestore(); return; }
    unsigned long long h = 1469598103934665603ull;
    for (int i = 0; i < NXK; i++) { h ^= (unsigned)gX.v[i]; h *= 1099511628211ull; }
    h ^= gXCrisp ? 7u : 3u; h *= 1099511628211ull; h ^= gAnim ? 11u : 5u; h *= 1099511628211ull;
    if (gXCurApplied && h == gXCurHash) return;
    static DWORD last = 0; DWORD now = GetTickCount();
    int anim = gAnim ? gX.v[XK_ANIM] : 0;
    if (gXCurApplied && now - last < (DWORD)(anim ? 300 : 120)) return;   // while dragging a slider, update a few times a second
    last = now;
    if (anim) {                                                     // effects on: build a looping animated cursor
        float spd = gX.v[XK_ASPD] / 40.f, P = 0.f;
        if (anim & 1) P = std::max(P, 360.f / (70.f * spd));
        if (anim & 2) P = std::max(P, 6.2832f / (4.f * spd));
        if (anim & 4) P = std::max(P, 360.f / (90.f * spd));
        if (anim & 8) P = std::max(P, 6.2832f / (3.f * spd));
        P = std::max(0.4f, std::min(8.f, P));
        int N = std::max(12, std::min(48, (int)lroundf(P * 24.f))), jif = std::max(1, (int)lroundf(P / N * 60.f));
        float k = gX.v[XK_SCALE] / 100.f;
        int n = XhRender(gX, k, gXCrisp, 0.f, 0.f, false, 0.f);
        if (n > 127) { k *= 124.f / n; }
        std::vector<std::vector<UINT32>> frames((size_t)N);
        gXLoopP = P;
        int n0 = 0; bool ok = true;
        for (int f = 0; f < N && ok; f++) {
            int nf = XhRender(gX, k, n > 127 ? false : gXCrisp, (float)f / N, 0.f, false, 0.f);
            if (f == 0) n0 = nf;
            ok = nf > 0 && nf == n0 && nf <= 255;
            if (ok) XStraight(frames[(size_t)f], (size_t)nf * nf);
        }
        gXLoopP = 0.f;
        if (!ok) return;
        wchar_t tmp[MAX_PATH]; GetTempPathW(MAX_PATH, tmp);
        static int flip = 0; flip ^= 1;
        std::wstring path = std::wstring(tmp) + L"vitality_cursor" + std::to_wstring(flip) + L".ani";
        if (!XWriteAni(path, frames, n0, jif)) return;
        for (int q = 0; q < XNCUR; q++) {                               // every cursor shape: arrow, text, hand, resize, busy...
            HCURSOR hc = (HCURSOR)LoadImageW(nullptr, path.c_str(), IMAGE_CURSOR, 0, 0, LR_LOADFROMFILE);
            if (!hc) break;
            if (SetSystemCursor(hc, XCURIDS[q])) { if (q == 0) { gXCurApplied = true; gXCurHash = h; } }
            else DestroyCursor(hc);
        }
        DeleteFileW(path.c_str());
        return;
    }
    float k = gX.v[XK_SCALE] / 100.f;
    int n = XhRender(gX, k, gXCrisp, 0.f, 0.f, false, 0.f);
    if (n > 255) { k *= 250.f / n; n = XhRender(gX, k, false, 0.f, 0.f, false, 0.f); }
    if (n <= 0 || n > 255) return;
    BITMAPINFO bi; memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER); bi.bmiHeader.biWidth = n; bi.bmiHeader.biHeight = -n;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC sdc = GetDC(nullptr);
    HBITMAP color = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, sdc);
    if (!color) return;
    UINT32* px = (UINT32*)bits;
    for (size_t i = 0; i < (size_t)n * n; i++) {                   // cursors want straight (not premultiplied) alpha
        UINT32 c = gXBuf[i], a = c >> 24;
        if (!a) { px[i] = 0; continue; }
        UINT32 r = std::min(255u, ((c >> 16) & 255) * 255 / a), g = std::min(255u, ((c >> 8) & 255) * 255 / a), b = std::min(255u, (c & 255) * 255 / a);
        px[i] = (a << 24) | (r << 16) | (g << 8) | b;
    }
    std::vector<BYTE> zeros((size_t)((n + 15) / 16) * 2 * n, 0);
    HBITMAP mask = CreateBitmap(n, n, 1, 1, zeros.data());
    ICONINFO ii; ii.fIcon = FALSE; ii.xHotspot = (DWORD)(n / 2); ii.yHotspot = (DWORD)(n / 2); ii.hbmMask = mask; ii.hbmColor = color;
    HCURSOR hc = (HCURSOR)CreateIconIndirect(&ii);
    DeleteObject(mask); DeleteObject(color);
    if (!hc) return;
    for (int q = 1; q < XNCUR; q++) {                                   // text, hand, resize, busy... all become the crosshair too
        HCURSOR cp = (HCURSOR)CopyImage(hc, IMAGE_CURSOR, 0, 0, 0);
        if (cp && !SetSystemCursor(cp, XCURIDS[q])) DestroyCursor(cp);
    }
    if (SetSystemCursor(hc, 32512 /* OCR_NORMAL */)) { gXCurApplied = true; gXCurHash = h; }   // Windows now owns hc
    else DestroyCursor(hc);
}
static int gXN = 0; static DWORD gXLastTick = 0;
static bool XhairUpdate() {
    XCursorUpdate();
    HWND fg = GetForegroundWindow();
    DWORD now = GetTickCount(); float dt = gXLastTick ? std::min(0.1f, (now - gXLastTick) / 1000.f) : 0.016f; gXLastTick = now;
    bool needPoll = gXOn && (gXAds || gX.v[XK_SPREAD] > 0 || gX.v[XK_FIRE]);
    static bool lastPoll = false;
    if (needPoll != lastPoll) { lastPoll = needPoll; SetTimerZoom(); }
    bool want = gEnabled && gXOn && !(gXAds && (GetAsyncKeyState(VK_RBUTTON) & 0x8000)) && !(gXHideFocus && fg == hWnd);
    if (!want) { XhHide(); gXFireT = 0.f; return false; }
    if (!LXH.h) {
        LXH.h = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            L"VitalityLayer", L"", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, gInst, nullptr);
        if (!LXH.h) return false;
        gXDirty = true; gXN = 0;
    }
    static int aff = -1;
    int wantAff = gXRec ? 0x11 : 0;
    if (aff != wantAff) { SetWindowDisplayAffinity(LXH.h, (DWORD)wantAff); aff = wantAff; }
    bool ours = fg == hWnd || fg == LXH.h || fg == LZ.h || !fg;
    bool dyn = gX.v[XK_SPREAD] > 0 || gX.v[XK_FIRE];
    bool firing = dyn && !ours && (GetAsyncKeyState(VK_LBUTTON) & 0x8000);
    float prevF = gXFireT;
    gXFireT = firing ? std::min(1.f, gXFireT + dt * 22.f) : std::max(0.f, gXFireT - dt * 7.f);
    bool fireAnim = gXFireT != prevF || firing;
    if (!ours) gXMon = MonitorFromWindow(fg, MONITOR_DEFAULTTOPRIMARY);
    if (!gXMon) { POINT o = { 0, 0 }; gXMon = MonitorFromPoint(o, MONITOR_DEFAULTTOPRIMARY); }
    MONITORINFO mi; mi.cbSize = sizeof mi; GetMonitorInfoW(gXMon, &mi);
    POINT c = { (mi.rcMonitor.left + mi.rcMonitor.right) / 2, (mi.rcMonitor.top + mi.rcMonitor.bottom) / 2 };
    if (gXGameWin && !ours) {
        RECT cr2; POINT tl = { 0, 0 };
        if (GetClientRect(fg, &cr2) && cr2.right > 100 && cr2.bottom > 100 && ClientToScreen(fg, &tl)) c = { tl.x + cr2.right / 2, tl.y + cr2.bottom / 2 };
    }
    c.x += gX.v[XK_OFFX]; c.y += gX.v[XK_OFFY];
    float k = gX.v[XK_SCALE] / 100.f;
    bool anim = gX.v[XK_ANIM] != 0 && gAnim;
    int half = gXN / 2;
    POINT pos = { c.x - half, c.y - half };
    if (gXDirty || anim || fireAnim || !gXN) {
        float e = 1.f - (1.f - gXFireT) * (1.f - gXFireT);
        int n = XhRender(gX, k, gXCrisp, gTime, gX.v[XK_SPREAD] * k * e, gXFireT > 0.35f, gX.v[XK_SPREAD] * k);
        if (!n) return true;
        if (n != gXN || !LXH.bits) { gXN = n; LXH.lw = LXH.lh = (float)n; LXH.Ensure(1.f); }
        if (!LXH.bits || LXH.pw != n) return true;
        for (int y = 0; y < n; y++) memcpy((BYTE*)LXH.bits + (size_t)y * LXH.pw * 4, &gXBuf[(size_t)y * n], (size_t)n * 4);
        GdiFlush();
        half = n / 2; pos = { c.x - half, c.y - half };
        LXH.Present(&pos, 1.f); gXPos = pos; gXDirty = false;
    } else if (pos.x != gXPos.x || pos.y != gXPos.y) { LXH.Present(&pos, 1.f); gXPos = pos; }
    if (!gXShown) {
        SetWindowPos(LXH.h, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        gXShown = true; gXTop = GetTickCount();
    } else if (GetTickCount() - gXTop > 1000) {                  // stay above borderless games that grab topmost
        SetWindowPos(LXH.h, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        gXTop = GetTickCount();
    }
    return anim || fireAnim;
}
static void Identify() {
    if (LI.size() != MON.size()) {
        for (auto& l : LI) { l.Free(); if (l.h) DestroyWindow(l.h); }
        LI.clear(); LI.resize(MON.size());
        for (size_t i = 0; i < MON.size(); i++) {
            LI[i].lw = IW; LI[i].lh = IH;
            LI[i].h = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                L"VitalityLayer", L"", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, gInst, nullptr);
        }
    }
    gIdentTarget = 1; gIdentUntil = GetTickCount() + 2400;
}
static LRESULT CALLBACK LayerProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_NCHITTEST) return HTTRANSPARENT;
    if (m == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (m == WM_DPICHANGED) return 0;
    return DefWindowProcW(h, m, w, l);
}
static bool UpdateFloat(float dt) {
    bool busy = false;
    if (LT.h) {
        if (gToastTarget == 1 && (GetTickCount() > gToastUntil || (gHideFS && gFS))) gToastTarget = 0;
        bool guiOpen = IsWindowVisible(hWnd) && !IsIconic(hWnd);
        bool mv;
        if (guiOpen) mv = Approach(gToastT, (float)gToastTarget, dt, 12.f);
        else { mv = gToastT != (float)gToastTarget; gToastT = (float)gToastTarget; }
        busy |= mv;
        if (gToastT > 0.003f) {
            if (mv || gToastDirty || !IsWindowVisible(LT.h)) {
                static HMONITOR thm = nullptr;
                if (gToastDirty || !thm) thm = MonitorFromWindow(GetForegroundWindow(), MONITOR_DEFAULTTOPRIMARY);
                float ps = LT.s; LT.Ensure(MonScale(thm));
                if ((gToastDirty || ps != LT.s) && LT.Begin()) { RenderToast(); if (LT.dcrt->EndDraw() == D2DERR_RECREATE_TARGET) { float sc = LT.s; LT.Free(); LT.s = 0; LT.Ensure(sc); } }
                if (LT.dcrt) {
                    MONITORINFO mi; mi.cbSize = sizeof mi; GetMonitorInfoW(thm, &mi);
                    float e = Ease(gToastT);
                    POINT dst = { mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - LT.pw) / 2, mi.rcWork.top + (int)((10.f - (1.f - e) * 20.f) * LT.s) };
                    LT.Present(&dst, e);
                    if (!IsWindowVisible(LT.h)) ShowWindow(LT.h, SW_SHOWNOACTIVATE);
                }
                gToastDirty = false;
            }
        } else if (IsWindowVisible(LT.h)) ShowWindow(LT.h, SW_HIDE);
    }
    if (gWiz && gPatch.size() != MON.size()) {
        for (auto& l : gPatch) { l.Free(); if (l.h) DestroyWindow(l.h); }
        gPatch.clear(); gPatch.resize(MON.size()); gPatchPos.assign(MON.size(), POINT{ INT_MIN, INT_MIN });
        for (size_t i = 0; i < MON.size(); i++)
            gPatch[i].h = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                L"VitalityLayer", L"", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, gInst, nullptr);
        gPatchDirty = true;
    }
    if (!gPatch.empty()) {
        bool want = gWiz && gWizStep < 4;
        bool mv = Approach(gPatchT, want ? 1.f : 0.f, dt, 10.f);
        busy |= mv;
        for (size_t i = 0; i < gPatch.size() && i < MON.size(); i++) {
            Layer& L = gPatch[i];
            if (gPatchT > 0.003f) {
                float lw, lh, sc; POINT pos; PlacePatch((int)i, lw, lh, pos, sc);
                bool resized = fabsf(lw - L.lw) > 0.5f || fabsf(lh - L.lh) > 0.5f || fabsf(sc - L.s) > 0.01f || !L.dcrt;
                L.lw = lw; L.lh = lh; L.Ensure(sc);
                if ((resized || gPatchDirty) && L.Begin()) { RenderPatch((int)i); if (L.dcrt->EndDraw() == D2DERR_RECREATE_TARGET) { L.Free(); L.s = 0; } }
                bool moved = pos.x != gPatchPos[i].x || pos.y != gPatchPos[i].y;
                if (L.dcrt && (mv || resized || gPatchDirty || moved)) {
                    L.Present(&pos, Ease(gPatchT)); gPatchPos[i] = pos;
                    if (!IsWindowVisible(L.h)) ShowWindow(L.h, SW_SHOWNOACTIVATE);
                }
            } else if (IsWindowVisible(L.h)) ShowWindow(L.h, SW_HIDE);
        }
        gPatchDirty = false;
    }
    if (!LI.empty()) {
        if (gIdentTarget == 1 && GetTickCount() > gIdentUntil) gIdentTarget = 0;
        bool mv = Approach(gIdentT, (float)gIdentTarget, dt, 8.f);
        busy |= mv || gIdentTarget == 1;
        for (size_t i = 0; i < LI.size() && i < MON.size(); i++) {
            Layer& L = LI[i];
            if (gIdentT > 0.003f) {
                HMONITOR hm = MonitorFromRect(&MON[i].rc, MONITOR_DEFAULTTONEAREST);
                L.Ensure(MonScale(hm));
                if (L.Begin()) {
                    RenderIdentify((int)i, gIdentT);
                    const RECT& rc = MON[i].rc;
                    POINT dst = { (rc.left + rc.right - L.pw) / 2, (rc.top + rc.bottom - L.ph) / 2 };
                    L.End(&dst, Ease(gIdentT));
                    if (!IsWindowVisible(L.h)) ShowWindow(L.h, SW_SHOWNOACTIVATE);
                }
            } else if (IsWindowVisible(L.h)) ShowWindow(L.h, SW_HIDE);
        }
    }
    return busy;
}
static HICON MakeIcon(int sz) {
    HDC sdc = GetDC(nullptr); HDC mem = CreateCompatibleDC(sdc);
    BITMAPINFO bi; memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER); bi.bmiHeader.biWidth = sz; bi.bmiHeader.biHeight = -sz;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr; HBITMAP bmp = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, sdc);
    if (!bmp) { DeleteDC(mem); return nullptr; }
    HBITMAP old = (HBITMAP)SelectObject(mem, bmp);
    D2D1_RENDER_TARGET_PROPERTIES p = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.f, 96.f);
    ID2D1DCRenderTarget* rt = nullptr;
    if (SUCCEEDED(gD2D->CreateDCRenderTarget(&p, &rt))) {
        RECT rc = { 0, 0, sz, sz }; rt->BindDC(mem, &rc);
        Ctx cx; cx.rt = rt; CreateCtxRes(cx);
        Ctx* sv = C; float sA = gA; C = &cx; gA = 1.f;
        rt->BeginDraw(); rt->Clear(D2D1::ColorF(0, 0, 0, 0));
        float s = (float)sz, m = s * 0.03f, rr = s * 0.25f;
        FillRR(m, m, s - 2 * m, s - 2 * m, rr, D2D1::ColorF(0.05f, 0.05f, 0.055f, 1));
        Radial(s * 0.5f, s * 0.38f, s * 0.6f, 0.12f);
        StrokeRR(m, m, s - 2 * m, s - 2 * m, rr, Wa(0.24f), std::max(1.f, s / 48.f));
        if (sz >= 28) MarkIcon(s * 0.15f, s * 0.15f, s * 0.7f, false, true);
        else MarkIcon(s * 0.08f, s * 0.08f, s * 0.84f, false, false);
        rt->EndDraw();
        C = sv; gA = sA; ReleaseCtx(cx); rt->Release(); gRtGen++;
    }
    DWORD* px = (DWORD*)bits;                                   // icons want straight alpha
    for (int i = 0; i < sz * sz; i++) {
        DWORD v = px[i]; BYTE a = (BYTE)(v >> 24);
        if (a == 0 || a == 255) continue;
        unsigned ua = a, ur = (unsigned)((v >> 16) & 255u), ug = (unsigned)((v >> 8) & 255u), ub = (unsigned)(v & 255u);
        BYTE r = (BYTE)std::min(255u, ur * 255u / ua), g = (BYTE)std::min(255u, ug * 255u / ua), b = (BYTE)std::min(255u, ub * 255u / ua);
        px[i] = ((DWORD)a << 24) | ((DWORD)r << 16) | ((DWORD)g << 8) | b;
    }
    SelectObject(mem, old); DeleteDC(mem);
    HBITMAP mask = CreateBitmap(sz, sz, 1, 1, nullptr);
    ICONINFO ii; memset(&ii, 0, sizeof ii); ii.fIcon = TRUE; ii.hbmColor = bmp; ii.hbmMask = mask;
    HICON ic = CreateIconIndirect(&ii);
    DeleteObject(bmp); DeleteObject(mask);
    return ic;
}

// ================================================================== main window
static int gPW, gPH;
static float FitScale(HMONITOR hm) {
    float s = MonScale(hm);
    MONITORINFO mi; mi.cbSize = sizeof mi;
    if (GetMonitorInfoW(hm, &mi)) {
        s = std::min(s, (mi.rcWork.right - mi.rcWork.left - 24) / LWd());
        s = std::min(s, (mi.rcWork.bottom - mi.rcWork.top - 24) / LHt());
    }
    return std::max(0.5f, s);
}
static void ReleaseSwap() {
    ReleaseCtx(gMainCtx);
    if (gDC) gDC->SetTarget(nullptr);
    SafeRelease(gTarget); SafeRelease(gDC); SafeRelease(gD2DDev); gRtGen++;
    if (gSwapWait) { CloseHandle(gSwapWait); gSwapWait = nullptr; }
    BdFree(); LensFree(); GlFree(); GrainReset(); PostFreeFwd();
    SafeRelease(gDcVis); SafeRelease(gDcTgt); SafeRelease(gDcDev); gCompActive = false;
    SafeRelease(gSwap); SafeRelease(gD3D);
    gUseSwap = false;
}
static bool CreateSwapTarget() {
    IDXGISurface* surf = nullptr;
    if (FAILED(gSwap->GetBuffer(0, __uuidof(IDXGISurface), (void**)&surf))) return false;
    D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, gCompActive ? D2D1_ALPHA_MODE_PREMULTIPLIED : D2D1_ALPHA_MODE_IGNORE), 96.f * gS, 96.f * gS);
    HRESULT hr = gDC->CreateBitmapFromDxgiSurface(surf, &bp, &gTarget);
    surf->Release();
    if (FAILED(hr)) return false;
    gDC->SetTarget(gTarget); gDC->SetDpi(96.f * gS, 96.f * gS);
    return true;
}
// ================================================================== backdrops
// The window can sit on a live wallpaper: hundreds of animated scenes, or your own picture or video.
// Panels stay normal; how much of the backdrop shows through is set by Panels see-through.
static ID2D1Bitmap1 *gBgPlasma = nullptr; static ID2D1SolidColorBrush* gBgSolid = nullptr;
static std::unordered_map<unsigned long long, ID2D1RadialGradientBrush*> gBgRad;
static std::unordered_map<std::wstring, ID2D1LinearGradientBrush*> gBgLin;
static void* gBdOwner = nullptr;
// ---- palettes: base, then five accents
struct BgPal { const wchar_t* n; unsigned c[6]; };
static const BgPal PALS[] = {
    { L"AURORA",   { 0x06070Eu, 0x3A5BFFu, 0x9B3BFFu, 0x00D1B2u, 0xFF3B8Bu, 0x2AA8FFu } },   // 0
    { L"SUNSET",   { 0x0D0505u, 0xFF5E3Au, 0xFF2D7Au, 0xFFB23Bu, 0x8A2BE2u, 0xFF7B54u } },   // 1
    { L"OCEAN",    { 0x020A10u, 0x0077FFu, 0x00C2D1u, 0x1E3CFFu, 0x00E09Au, 0x3FA9F5u } },   // 2
    { L"MONO",     { 0x050505u, 0xFFFFFFu, 0xB8B8B8u, 0x8A8A8Au, 0xDDDDDDu, 0x9A9A9Au } },   // 3
    { L"LAGOON",   { 0x021012u, 0x00B3A4u, 0x00E5FFu, 0x0066FFu, 0x7CFFCBu, 0x00897Bu } },   // 4
    { L"PEACH",    { 0x140A08u, 0xFF9A76u, 0xFFC3A0u, 0xFF6F91u, 0xFFD6A5u, 0xF78FB3u } },   // 5
    { L"BERRY",    { 0x0C0410u, 0xB5179Eu, 0x7209B7u, 0xF72585u, 0x560BADu, 0xFF4D9Du } },   // 6
    { L"MINT",     { 0x04100Au, 0x3DDC97u, 0xB8F2E6u, 0x00C49Au, 0x9BF6FFu, 0x52B788u } },   // 7
    { L"EMBER",    { 0x0E0402u, 0xFF4800u, 0xFF8C00u, 0xC1121Fu, 0xFFB703u, 0x9D0208u } },   // 8
    { L"NEBULA",   { 0x03020Au, 0x5A189Au, 0xFF006Eu, 0x3A86FFu, 0x8338ECu, 0xFB5607u } },   // 9
    { L"CITRUS",   { 0x0E0C02u, 0xFFD60Au, 0xA7C957u, 0xFF9F1Cu, 0xF9F871u, 0x6A994Eu } },   // 10
    { L"ROSE",     { 0x10060Au, 0xFF8FABu, 0xFB6F92u, 0xFFC2D1u, 0xC9184Au, 0xFFE5ECu } },   // 11
    { L"GLACIER",  { 0x040A10u, 0xA2D2FFu, 0xBDE0FEu, 0x48CAE4u, 0xE0FBFCu, 0x5E60CEu } },   // 12
    { L"FOREST",   { 0x030A05u, 0x2D6A4Fu, 0x74C69Du, 0x1B4332u, 0xB7E4C7u, 0x40916Cu } },   // 13
    { L"LAVENDER", { 0x0A0812u, 0xB8A1FFu, 0xE0C3FCu, 0x8EC5FCu, 0xC084FCu, 0xF0ABFCu } },   // 14
    { L"MIDNIGHT", { 0x02030Au, 0x1E3A8Au, 0x3B82F6u, 0x0EA5E9u, 0x6366F1u, 0x93C5FDu } },   // 15
    { L"CORAL",    { 0x0F0606u, 0xFF6B6Bu, 0xFFD93Du, 0x6BCB77u, 0x4D96FFu, 0xFF8E9Eu } },   // 16
    { L"GOLD",     { 0x0C0904u, 0xD4AF37u, 0xF5D06Fu, 0xB8860Bu, 0xFFF1C1u, 0x8C6A1Fu } },   // 17
    { L"NEON",     { 0x05010Au, 0xFF00E5u, 0x00F0FFu, 0x7B2FFFu, 0x00FF9Cu, 0xFF4D00u } },   // 18
    { L"DESERT",   { 0x140C06u, 0xE9A15Bu, 0xD9763Eu, 0xB5532Au, 0xF2C894u, 0x7A3420u } },   // 19
    { L"ARCTIC",   { 0x050A0Fu, 0xE0F7FFu, 0x9BE7FFu, 0x5AC8FAu, 0xC7D2FEu, 0xFFFFFFu } },   // 20
    { L"CHERRY",   { 0x120406u, 0xE63946u, 0xFF7096u, 0xFFB3C6u, 0x9D0208u, 0xFFCCD5u } },   // 21
    { L"JADE",     { 0x03100Cu, 0x00A86Bu, 0x50C878u, 0x2E8B57u, 0xA8E6CFu, 0x00704Au } },   // 22
    { L"DUSK",     { 0x0C0614u, 0xF4A261u, 0xE76F51u, 0x9D4EDDu, 0x2A9D8Fu, 0xE9C46Au } },   // 23
    { L"STEEL",    { 0x07090Cu, 0x8D99AEu, 0xEDF2F4u, 0x5C6B7Au, 0xB0BEC5u, 0x778DA9u } },   // 24
    { L"CANDY",    { 0x0A0610u, 0xFF9CEEu, 0xB28DFFu, 0x85E3FFu, 0xFFF5BAu, 0xAFF8DBu } },   // 25
    { L"VOLCANO",  { 0x0A0302u, 0xFF2E00u, 0xFF7A00u, 0xFFC300u, 0x8B0000u, 0xFF5A36u } },   // 26
    { L"SAKURA",   { 0x100A0Cu, 0xFFB7C5u, 0xFFD1DCu, 0xF8BBD0u, 0xE1BEE7u, 0xFFF0F5u } },   // 27
};
enum { BK_FILE, BK_MESH, BK_MINIMAL, BK_SWIRL, BK_WAVES, BK_PEAKS, BK_SKY, BK_SEA, BK_NORTH, BK_GALAXY, BK_STARS, BK_SILK, BK_ORBS, BK_BOKEH,
       BK_RETRO, BK_GRID, BK_RAYS, BK_PRISM, BK_RINGS, BK_CANDY, BK_CHECK, BK_TYPE, BK_LAVA, BK_PLASMA, BK_FACETS, BK_RAIN, BK_SNOW, BK_FIREFLY, BK_CONFETTI, BK_CITY,
       BK_LAKE, BK_PLANET, BK_BLOSSOM, BK_UNDER, BK_WARP, BK_PLEXUS, BK_LOFI, BK_VALLEY };
struct BgDef { std::wstring n; int kind, cat, pal, var; };
static std::vector<BgDef> BGS;
static void BgBuildList() {
    if (!BGS.empty()) return;
    BGS.push_back({ L"YOUR FILE", BK_FILE, BC_ALL, 0, 0 });
    struct Fam { const wchar_t* n; int kind, cat; std::vector<int> pals; };
    std::vector<Fam> F = {
        { L"LAKE",      BK_LAKE,     BC_SPACE,    { 4, 0, 7, 22, 9, 14, 6, 12 } },
        { L"PLANET",    BK_PLANET,   BC_SPACE,    { 9, 0, 15, 1, 26, 14, 2, 23 } },
        { L"NIGHT RAIN", BK_LOFI,    BC_SCENERY,  { 9, 15, 6, 18, 0, 23 } },
        { L"VALLEY",    BK_VALLEY,   BC_SCENERY,  { 1, 23, 19, 13, 5, 2, 14, 11 } },
        { L"BLOSSOM",   BK_BLOSSOM,  BC_SCENERY,  { 27, 11, 25, 5, 14 } },
        { L"DEEP SEA",  BK_UNDER,    BC_MOTION,   { 2, 4, 15, 22, 12 } },
        { L"WARP",      BK_WARP,     BC_SPACE,    { 15, 18, 0, 3, 9 } },
        { L"NETWORK",   BK_PLEXUS,   BC_ABSTRACT, { 0, 15, 9, 2, 18, 24, 7 } },
        { L"MESH",      BK_MESH,     BC_GRADIENT, { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27 } },
        { L"MINIMAL",   BK_MINIMAL,  BC_GRADIENT, { 0, 1, 2, 4, 5, 6, 7, 9, 11, 12, 14, 15, 17, 19, 20, 21, 22, 23, 25, 27 } },
        { L"SWIRL",     BK_SWIRL,    BC_GRADIENT, { 0, 1, 6, 9, 14, 16, 18, 23, 25, 26 } },
        { L"HILLS",     BK_WAVES,    BC_SCENERY,  { 19, 2, 14, 1, 22, 15, 5, 13, 23, 11, 12, 8, 6, 27 } },
        { L"PEAKS",     BK_PEAKS,    BC_SCENERY,  { 1, 2, 15, 23, 12, 19, 14, 13, 5, 9, 20, 26 } },
        { L"SKY",       BK_SKY,      BC_SCENERY,  { 1, 5, 23, 15, 11, 12, 19, 14, 27, 17 } },
        { L"SEA",       BK_SEA,      BC_SCENERY,  { 1, 2, 23, 15, 5, 4, 26, 14 } },
        { L"CITY",      BK_CITY,     BC_SCENERY,  { 15, 9, 23, 18 } },
        { L"NORTHERN",  BK_NORTH,    BC_SPACE,    { 4, 0, 7, 22, 9, 14, 6, 2, 12, 18 } },
        { L"GALAXY",    BK_GALAXY,   BC_SPACE,    { 9, 0, 15, 6, 14, 1, 26, 12 } },
        { L"STARS",     BK_STARS,    BC_SPACE,    { 9, 15, 0, 6, 2, 24 } },
        { L"SILK",      BK_SILK,     BC_ABSTRACT, { 0, 1, 2, 5, 6, 9, 11, 14, 17, 18, 20, 23, 25, 27 } },
        { L"ORBS",      BK_ORBS,     BC_ABSTRACT, { 0, 1, 2, 6, 7, 14, 16, 18, 25, 27 } },
        { L"BOKEH",     BK_BOKEH,    BC_ABSTRACT, { 17, 15, 1, 11, 18, 2, 23, 26, 14, 12 } },
        { L"FACETS",    BK_FACETS,   BC_ABSTRACT, { 0, 2, 6, 9, 12, 13, 15, 19, 23, 24 } },
        { L"LAVA",      BK_LAVA,     BC_ABSTRACT, { 26, 8, 6, 18, 2, 14 } },
        { L"PLASMA",    BK_PLASMA,   BC_ABSTRACT, { 0, 1, 7, 9 } },
        { L"RETRO",     BK_RETRO,    BC_NEON,     { 18, 9, 1, 6, 15, 23 } },
        { L"GRID",      BK_GRID,     BC_NEON,     { 18, 0, 4, 9 } },
        { L"RAYS",      BK_RAYS,     BC_NEON,     { 0, 1, 18, 17 } },
        { L"PRISM",     BK_PRISM,    BC_NEON,     { 3, 15 } },
        { L"RAIN",      BK_RAIN,     BC_MOTION,   { 15, 2, 24, 9 } },
        { L"SNOW",      BK_SNOW,     BC_MOTION,   { 15, 12, 20, 14 } },
        { L"FIREFLIES", BK_FIREFLY,  BC_MOTION,   { 13, 22, 17, 15 } },
        { L"CONFETTI",  BK_CONFETTI, BC_MOTION,   { 16, 25, 18 } },
    };
    for (auto& f : F) for (size_t i = 0; i < f.pals.size(); i++) BGS.push_back({ std::wstring(f.n) + L" " + PALS[f.pals[i]].n, f.kind, f.cat, f.pals[i], (int)i });
}
static int NBg() { BgBuildList(); return (int)BGS.size(); }
static std::wstring BgName(int id) { BgBuildList(); return id >= 0 && id < (int)BGS.size() ? BGS[id].n : L""; }
static int BgFind(const std::wstring& n) { BgBuildList(); for (int i = 0; i < (int)BGS.size(); i++) if (BGS[i].n == n) return i; return 1; }
// ---- your own picture or video
static std::vector<UINT32> gBgPx; static int gBgW = 0, gBgH = 0; static ID2D1Bitmap1* gBgBmp = nullptr; static bool gBgNew = false;
static HANDLE gVidTh = nullptr; static volatile LONG gVidPause = 1, gVidFresh = 0, gVidFail = 0;
// Each video thread gets its own copy of the path and its own stop flag; the last of the two owners frees it.
struct VidCtx { std::wstring path; volatile LONG stop; volatile LONG refs; };
static VidCtx* gVidCtx = nullptr;
static void VidCtxRelease(VidCtx* c) { if (c && InterlockedDecrement(&c->refs) == 0) delete c; }
static CRITICAL_SECTION gVidCs; static bool gVidCsOk = false; static std::vector<UINT32> gVidPx; static int gVidW = 0, gVidH = 0;

static bool BdActive() { return GlassOn() && gGlassBlur == 3 && gUseSwap && gDC; }
static void BdFree() {
    SafeRelease(gBgPlasma); SafeRelease(gBgSolid); SafeRelease(gBgBmp); gBgNew = !gBgPx.empty();
    for (auto& kv : gBgRad) SafeRelease(kv.second); gBgRad.clear();
    for (auto& kv : gBgLin) SafeRelease(kv.second); gBgLin.clear();
    BgThumbFreeFwd();
    gBdOwner = nullptr;
}
// The gradient caches are keyed by colour and alpha. Animated backdrops (and the gallery's 260+ live
// thumbnails) keep asking for new ones, so they are emptied between frames once they get big. Without
// this they grew without limit until Direct2D ran out of memory and crashed.
static void BgCacheTrim() {
    if (gBgRad.size() > 1024) { for (auto& kv : gBgRad) SafeRelease(kv.second); gBgRad.clear(); }
    if (gBgLin.size() > 1024) { for (auto& kv : gBgLin) SafeRelease(kv.second); gBgLin.clear(); }
}
static bool BdBusy() { return BdActive() && ((gAnim && gBgAnim) || (gBgKind == 2 && gBgSel == 0)); }
static D2D1_COLOR_F LqC(unsigned c, float a) { return D2D1::ColorF(((c >> 16) & 255) / 255.f, ((c >> 8) & 255) / 255.f, (c & 255) / 255.f, a); }
static unsigned LqDark(unsigned c, float k) { return ((unsigned)std::min(255.f, ((c >> 16) & 255) * k) << 16) | ((unsigned)std::min(255.f, ((c >> 8) & 255) * k) << 8) | (unsigned)std::min(255.f, (c & 255) * k); }
static unsigned LqMix(unsigned a, unsigned b, float t) {
    auto ch = [&](int s) { return (unsigned)lroundf(((a >> s) & 255) * (1.f - t) + ((b >> s) & 255) * t) << s; };
    return ch(16) | ch(8) | ch(0);
}
static float LqHash(int i, int s) { unsigned h = (unsigned)i * 374761393u + (unsigned)s * 668265263u; h = (h ^ (h >> 13)) * 1274126177u; return ((h ^ (h >> 16)) & 0xFFFFFF) / 16777216.f; }
static bool BdReady() {
    if (!gUseSwap || !gDC) return false;
    if (gBdOwner != RtTok(gDC)) { BdFree(); gBdOwner = RtTok(gDC); }
    return true;
}
static ID2D1SolidColorBrush* BgS(unsigned c, float a) {
    if (!gBgSolid) gDC->CreateSolidColorBrush(LqC(c, a), &gBgSolid);
    else gBgSolid->SetColor(LqC(c, a));
    return gBgSolid;
}
static void BgBlob(float cx, float cy, float rx, float ry, unsigned c, float a) {
    if (rx < 0.5f || ry < 0.5f) return;
    a = std::max(0.f, std::min(1.f, a));
    unsigned long long key = ((unsigned long long)(unsigned)lroundf(a * 63.f) << 32) | c;   // 64 alpha steps: animated glows reuse brushes
    a = lroundf(a * 63.f) / 63.f;
    auto it = gBgRad.find(key); ID2D1RadialGradientBrush* b = it == gBgRad.end() ? nullptr : it->second;
    if (!b) {
        ID2D1GradientStopCollection* gs = nullptr;
        D2D1_GRADIENT_STOP st[3] = { { 0.f, LqC(c, a) }, { 0.45f, LqC(c, a * 0.45f) }, { 1.f, LqC(c, 0.f) } };
        if (FAILED(gDC->CreateGradientStopCollection(st, 3, &gs))) return;
        gDC->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(0, 0), 100.f, 100.f), gs, &b);
        gs->Release(); if (!b) return; gBgRad[key] = b;
    }
    b->SetCenter(D2D1::Point2F(cx, cy)); b->SetRadiusX(rx); b->SetRadiusY(ry);
    gDC->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rx, ry), b);
}
// Linear gradient through up to 3 stops (alpha per stop), cached by colours.
static ID2D1LinearGradientBrush* BgLin(int n, const unsigned* c, const float* a, float x0, float y0, float x1, float y1) {
    float aq[3];                                                        // 64 alpha steps so fading gradients reuse brushes
    for (int i = 0; i < 3; i++) aq[i] = i < n ? lroundf(std::max(0.f, std::min(1.f, a[i])) * 63.f) / 63.f : 0.f;
    a = aq;
    wchar_t k[96]; swprintf(k, 96, L"%d|%06X%02d|%06X%02d|%06X%02d", n, c[0], (int)lroundf(a[0] * 63), c[1], (int)lroundf(a[1] * 63), n > 2 ? c[2] : 0, n > 2 ? (int)lroundf(a[2] * 63) : 0);
    auto it = gBgLin.find(k); ID2D1LinearGradientBrush* b = it == gBgLin.end() ? nullptr : it->second;
    if (!b) {
        ID2D1GradientStopCollection* gs = nullptr; D2D1_GRADIENT_STOP st[3];
        for (int i = 0; i < n; i++) { st[i].position = n == 2 ? (float)i : i * 0.5f; st[i].color = LqC(c[i], a[i]); }
        if (FAILED(gDC->CreateGradientStopCollection(st, n, &gs))) return nullptr;
        gDC->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(0, 1)), gs, &b);
        gs->Release(); if (!b) return nullptr; gBgLin[k] = b;
    }
    b->SetStartPoint(D2D1::Point2F(x0, y0)); b->SetEndPoint(D2D1::Point2F(x1, y1));
    return b;
}
static void BgGrad(float x, float y, float w, float h, unsigned top, unsigned bot) {
    unsigned c[2] = { top, bot }; float a[2] = { 1.f, 1.f };
    ID2D1LinearGradientBrush* b = BgLin(2, c, a, 0, y, 0, y + h); if (b) gDC->FillRectangle(D2D1::RectF(x, y, x + w, y + h), b);
}
static void BgGrad3(float x, float y, float w, float h, unsigned top, unsigned mid, unsigned bot) {
    unsigned c[3] = { top, mid, bot }; float a[3] = { 1.f, 1.f, 1.f };
    ID2D1LinearGradientBrush* b = BgLin(3, c, a, 0, y, 0, y + h); if (b) gDC->FillRectangle(D2D1::RectF(x, y, x + w, y + h), b);
}
static ID2D1PathGeometry* BgPath(const D2D1_POINT_2F* p, int n, bool closed) {
    ID2D1Factory* f = nullptr; gDC->GetFactory(&f); if (!f) return nullptr;
    ID2D1PathGeometry* g = nullptr; ID2D1GeometrySink* s = nullptr;
    if (SUCCEEDED(f->CreatePathGeometry(&g)) && SUCCEEDED(g->Open(&s))) {
        s->BeginFigure(p[0], closed ? D2D1_FIGURE_BEGIN_FILLED : D2D1_FIGURE_BEGIN_HOLLOW); s->AddLines(p + 1, n - 1);
        s->EndFigure(closed ? D2D1_FIGURE_END_CLOSED : D2D1_FIGURE_END_OPEN); s->Close();
    }
    SafeRelease(s); f->Release();
    return g;
}
static void BgPoly(const D2D1_POINT_2F* p, int n, ID2D1Brush* br) { ID2D1PathGeometry* g = BgPath(p, n, true); if (g) { gDC->FillGeometry(g, br); g->Release(); } }
static void BgLine(const D2D1_POINT_2F* p, int n, ID2D1Brush* br, float wd) { ID2D1PathGeometry* g = BgPath(p, n, false); if (g) { gDC->DrawGeometry(g, br, wd); g->Release(); } }
static void BgCover(ID2D1Bitmap1* bmp, float x0, float y0, float w, float h) {
    D2D1_SIZE_F bs = bmp->GetSize(); if (bs.width < 1 || bs.height < 1) return;
    float k = std::max(w / bs.width, h / bs.height), dw = bs.width * k, dh = bs.height * k, cx = x0 + w / 2, cy = y0 + h / 2;
    gDC->DrawBitmap(bmp, D2D1::RectF(cx - dw / 2, cy - dh / 2, cx + dw / 2, cy + dh / 2), 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
}
// Paints backdrop `id` into the rect. Everything scales with the rect so thumbnails look like the real thing.
static void BgPaint(int id, float x0, float y0, float w, float h, float t) {
    if (!(w > 2.f && h > 2.f && w < 20000.f && h < 20000.f) || !std::isfinite(t)) return;   // every pattern steps by its size
    BgBuildList();
    if (id < 0 || id >= (int)BGS.size()) id = 1;
    if (id == 0 && !gBgBmp) id = 1;
    const BgDef& d = BGS[id]; const unsigned* c = PALS[d.pal].c; int v = d.var;
    float sc = std::max(w, h) / 1100.f, S = std::max(w, h);
    bool mono = d.pal == 3;
    gDC->FillRectangle(D2D1::RectF(x0, y0, x0 + w, y0 + h), BgS(c[0], 1.f));
    switch (d.kind) {
    case BK_FILE: BgCover(gBgBmp, x0, y0, w, h); break;
    case BK_LAKE: {                                                    // northern lights over mountains, mirrored in a still lake
        float hz = y0 + h * 0.62f;
        BgGrad(x0, y0, w, hz - y0, LqDark(c[0], 1.f), LqDark(c[3], 0.3f));
        for (int i = 0; i < 90; i++) {
            float sx = x0 + LqHash(i, 1) * w, sy = y0 + LqHash(i, 2) * (hz - y0) * 0.8f, tw = 0.5f + 0.5f * sinf(t * (1.f + LqHash(i, 3)) + i);
            float rr = std::max(0.5f, (0.5f + LqHash(i, 4)) * sc * 1.3f);
            gDC->FillEllipse(D2D1::Ellipse(D2D1::Point2F(sx, sy), rr, rr), BgS(0xFFFFFFu, 0.3f + 0.5f * tw));
            gDC->FillEllipse(D2D1::Ellipse(D2D1::Point2F(sx, 2.f * hz - sy), rr, rr), BgS(0xFFFFFFu, (0.3f + 0.5f * tw) * 0.25f));
        }
        for (int pass = 0; pass < 2; pass++) {
            for (int k = 0; k < 3; k++) {
                const int Q = 80; float sw = w / Q;
                for (int q = 0; q < Q; q++) {
                    float x = x0 + q * sw, u = (x - x0) / S;
                    float bot = y0 + h * (0.34f + 0.07f * k) + h * 0.07f * sinf(u * 4.f + t * (0.15f + 0.05f * k) + k * 2.f + v) + h * 0.03f * sinf(u * 11.f - t * 0.33f + k);
                    float hh = h * (0.2f + 0.1f * (0.5f + 0.5f * sinf(u * 9.f + t * 0.5f + k * 3.f)) - 0.03f * k);
                    float fl = 0.55f + 0.45f * sinf(u * 23.f + t * 1.3f + k);
                    if (pass == 0) {
                        unsigned cc[3] = { c[1 + k], c[1 + k], LqMix(c[1 + k], 0xFFFFFFu, 0.35f) }; float aa[3] = { 0.f, 0.2f * fl, 0.72f * fl };
                        ID2D1LinearGradientBrush* br = BgLin(3, cc, aa, 0, bot - hh, 0, bot);
                        if (br) gDC->FillRectangle(D2D1::RectF(x, bot - hh, x + sw + 0.6f, bot), br);
                    } else {
                        float rb = 2.f * hz - bot, rt = rb + hh * 0.8f;
                        unsigned cc[3] = { LqMix(c[1 + k], 0xFFFFFFu, 0.2f), c[1 + k], c[1 + k] }; float aa[3] = { 0.17f * fl, 0.05f * fl, 0.f };
                        ID2D1LinearGradientBrush* br = BgLin(3, cc, aa, 0, rb, 0, rt);
                        if (br) gDC->FillRectangle(D2D1::RectF(x, rb, x + sw + 0.6f, rt), br);
                    }
                }
            }
            if (pass == 0) {
                for (int k = 0; k < 2; k++) {                          // mountains
                    D2D1_POINT_2F p[70]; int n = 0;
                    for (int q = 0; q <= 64; q++) {
                        float x = x0 + w * q / 64.f, u = (x - x0) / S * 5.f + v * 3.1f + k * 7.7f;
                        float r = fabsf(sinf(u * 1.3f)) * 0.55f + fabsf(sinf(u * 2.9f + 1.f)) * 0.3f + fabsf(sinf(u * 6.7f + 2.f)) * 0.15f;
                        p[n++] = D2D1::Point2F(x, hz - h * (0.24f - 0.09f * k) * r);
                    }
                    p[n++] = D2D1::Point2F(x0 + w, hz + 1); p[n++] = D2D1::Point2F(x0, hz + 1);
                    BgPoly(p, n, BgS(LqMix(LqDark(c[3], 0.3f), 0x000000u, 0.55f + 0.3f * k), 1.f));
                }
                gDC->FillRectangle(D2D1::RectF(x0, hz, x0 + w, y0 + h), BgS(LqDark(c[0], 0.9f), 1.f));
            }
        }
        for (int k = 0; k < 2; k++) {                                  // mountains mirrored
            D2D1_POINT_2F p[70]; int n = 0;
            for (int q = 0; q <= 64; q++) {
                float x = x0 + w * q / 64.f, u = (x - x0) / S * 5.f + v * 3.1f + k * 7.7f;
                float r = fabsf(sinf(u * 1.3f)) * 0.55f + fabsf(sinf(u * 2.9f + 1.f)) * 0.3f + fabsf(sinf(u * 6.7f + 2.f)) * 0.15f;
                p[n++] = D2D1::Point2F(x, hz + h * (0.24f - 0.09f * k) * r * 0.9f);
            }
            p[n++] = D2D1::Point2F(x0 + w, hz - 1); p[n++] = D2D1::Point2F(x0, hz - 1);
            BgPoly(p, n, BgS(LqMix(LqDark(c[3], 0.25f), 0x000000u, 0.5f + 0.25f * k), 0.85f));
        }
        for (int i = 0; i < 26; i++) {                                 // ripples on the water
            float yy = hz + (y0 + h - hz) * (0.05f + 0.95f * LqHash(i, 8)), ww2 = w * (0.05f + 0.15f * LqHash(i, 9));
            float xx = x0 + fmodf(LqHash(i, 10) * w + t * 8.f * sc * (LqHash(i, 11) - 0.5f) + w * 5.f, w);
            gDC->FillRectangle(D2D1::RectF(xx - ww2 / 2, yy, xx + ww2 / 2, yy + std::max(0.6f, sc)), BgS(0xFFFFFFu, 0.05f + 0.06f * sinf(t + i)));
        }
        break;
    }
    case BK_PLANET: {
        BgBlob(x0 + w * 0.25f, y0 + h * 0.3f, S * 0.45f, S * 0.3f, c[1], 0.45f);
        BgBlob(x0 + w * 0.4f, y0 + h * 0.75f, S * 0.35f, S * 0.22f, c[3], 0.35f);
        for (int i = 0; i < 140; i++) {
            float sx = x0 + fmodf(LqHash(i, 1) * w - t * 2.f * sc * (0.3f + LqHash(i, 5)) + w * 10.f, w), sy = y0 + LqHash(i, 2) * h;
            float rr = std::max(0.5f, (0.4f + 1.2f * LqHash(i, 4) * LqHash(i, 4)) * sc * 1.4f);
            gDC->FillEllipse(D2D1::Ellipse(D2D1::Point2F(sx, sy), rr, rr), BgS(0xFFFFFFu, 0.3f + 0.6f * (0.5f + 0.5f * sinf(t * 1.5f + i))));
        }
        float pr = S * 0.24f, pcx = x0 + w * 0.66f, pcy = y0 + h * 0.58f;
        BgBlob(pcx, pcy, pr * 1.55f, pr * 1.55f, c[2], 0.45f);         // atmosphere
        unsigned pc[3] = { LqMix(c[2], 0xFFFFFFu, 0.35f), c[2], LqDark(c[0], 1.f) }; float pa[3] = { 1, 1, 1 };
        ID2D1LinearGradientBrush* pb = BgLin(3, pc, pa, pcx - pr * 0.8f, pcy - pr * 0.8f, pcx + pr * 0.9f, pcy + pr * 0.9f);
        if (pb) gDC->FillEllipse(D2D1::Ellipse(D2D1::Point2F(pcx, pcy), pr, pr), pb);
        for (int b = 0; b < 5; b++) {                                  // cloud bands drifting across the face
            float by = pcy - pr * 0.6f + b * pr * 0.3f, bw = pr * (0.9f - fabsf(b - 2.f) * 0.15f);
            float off = fmodf(t * 4.f * sc * (1.f + b * 0.3f), bw * 0.6f);
            BgBlob(pcx - bw * 0.3f + off, by, bw * 0.7f, pr * 0.05f, 0xFFFFFFu, 0.08f);
        }
        D2D1::Matrix3x2F keep; gDC->GetTransform(&keep);
        gDC->SetTransform(D2D1::Matrix3x2F::Rotation(-18.f + 2.f * sinf(t * 0.1f), D2D1::Point2F(pcx, pcy)) * keep);
        gDC->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(pcx, pcy), pr * 1.75f, pr * 0.36f), BgS(LqMix(c[4], 0xFFFFFFu, 0.4f), 0.55f), std::max(1.f, pr * 0.05f));
        gDC->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(pcx, pcy), pr * 1.95f, pr * 0.42f), BgS(LqMix(c[4], 0xFFFFFFu, 0.2f), 0.3f), std::max(0.7f, pr * 0.025f));
        gDC->SetTransform(keep);
        float ma = t * 0.15f + v, mx2 = pcx + cosf(ma) * pr * 2.3f, my2 = pcy + sinf(ma) * pr * 0.5f;
        gDC->FillEllipse(D2D1::Ellipse(D2D1::Point2F(mx2, my2), pr * 0.11f, pr * 0.11f), BgS(0xD8D8E0u, 0.95f));
        break;
    }
    case BK_BLOSSOM: {
        BgGrad3(x0, y0, w, h, LqMix(c[3], 0x8EC5FCu, 0.5f), LqMix(c[1], 0xFFFFFFu, 0.3f), LqMix(c[2], c[1], 0.5f));
        BgBlob(x0 + w * 0.75f, y0 + h * 0.25f, S * 0.35f, S * 0.35f, 0xFFF4E0u, 0.6f);
        for (int k = 0; k < 2; k++) {                                  // soft distant hills
            D2D1_POINT_2F p[44]; int n = 0;
            for (int q = 0; q <= 40; q++) { float x = x0 + w * q / 40.f; p[n++] = D2D1::Point2F(x, y0 + h * (0.72f + 0.08f * k) + h * 0.04f * sinf((x - x0) / S * (3.f + k) + k * 2.f + v)); }
            p[n++] = D2D1::Point2F(x0 + w, y0 + h + 2); p[n++] = D2D1::Point2F(x0, y0 + h + 2);
            BgPoly(p, n, BgS(LqMix(c[1], c[4], 0.4f + 0.3f * k), 0.75f + 0.2f * k));
        }
        D2D1::Matrix3x2F keep; gDC->GetTransform(&keep);
        for (int i = 0; i < 80; i++) {
            float sp = (25.f + 30.f * LqHash(i, 2)) * sc, sz = std::max(2.5f, (6.f + 6.f * LqHash(i, 3)) * sc);
            float y = y0 + fmodf(LqHash(i, 1) * h + t * sp, h + 20) - 10;
            float x = x0 + fmodf(LqHash(i, 4) * w + t * sp * 0.6f + sinf(t * 0.9f + i) * 22.f * sc + w * 5.f, w);
            gDC->SetTransform(D2D1::Matrix3x2F::Rotation(t * (40.f + 80.f * LqHash(i, 5)) + i * 37.f, D2D1::Point2F(x, y)) * keep);
            gDC->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x, y), sz, sz * 0.55f), BgS(LqMix(c[1], 0xFFFFFFu, 0.3f * LqHash(i, 6)), 0.85f));
        }
        gDC->SetTransform(keep);
        break;
    }
    case BK_UNDER: {
        BgGrad3(x0, y0, w, h, LqMix(c[2], 0xFFFFFFu, 0.15f), LqDark(c[1], 0.7f), LqDark(c[0], 1.f));
        for (int k = 0; k < 9; k++) {                                  // light shafts from the surface
            float cx = x0 + w * (0.08f + 0.11f * k) + sinf(t * 0.25f + k * 1.7f) * w * 0.03f, ww2 = w * (0.025f + 0.03f * LqHash(k, v + 1));
            D2D1_POINT_2F p[4] = { { cx - ww2, y0 }, { cx + ww2, y0 }, { cx + ww2 * 3.f + w * 0.12f, y0 + h }, { cx - ww2 + w * 0.12f, y0 + h } };
            unsigned cc[2] = { 0xFFFFFFu, 0xFFFFFFu }; float aa[2] = { 0.16f * (0.6f + 0.4f * sinf(t * 0.7f + k)), 0.f };
            ID2D1LinearGradientBrush* br = BgLin(2, cc, aa, 0, y0, 0, y0 + h * 0.9f);
            if (br) BgPoly(p, 4, br);
        }
        for (int i = 0; i < 60; i++) {                                 // drifting specks
            float px2 = x0 + fmodf(LqHash(i, 1) * w + sinf(t * 0.3f + i) * 15.f * sc + w * 5.f, w), py2 = y0 + fmodf(LqHash(i, 2) * h - t * 6.f * sc + h * 10.f, h);
            gDC->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px2, py2), std::max(0.5f, sc), std::max(0.5f, sc)), BgS(0xFFFFFFu, 0.25f));
        }
        for (int i = 0; i < 26; i++) {                                 // bubbles rising
            float r = (3.f + 10.f * LqHash(i, 3)) * sc + 0.8f, sp = (30.f + 60.f * LqHash(i, 4)) * sc;
            float by = y0 + h + r - fmodf(LqHash(i, 5) * (h + 2 * r) + t * sp, h + 2 * r);
            float bx = x0 + LqHash(i, 6) * w + sinf(t * 2.f + i) * 6.f * sc;
            gDC->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(bx, by), r, r), BgS(0xFFFFFFu, 0.45f), std::max(0.6f, sc));
            gDC->FillEllipse(D2D1::Ellipse(D2D1::Point2F(bx - r * 0.35f, by - r * 0.35f), r * 0.25f, r * 0.25f), BgS(0xFFFFFFu, 0.6f));
        }
        break;
    }
    case BK_WARP: {
        BgBlob(x0 + w / 2, y0 + h / 2, S * 0.4f, S * 0.4f, c[1], 0.25f);
        float cx = x0 + w / 2, cy = y0 + h / 2;
        for (int i = 0; i < 340; i++) {
            float a = LqHash(i, 1) * 6.2832f, z = 1.f - fmodf(LqHash(i, 2) + t * (0.12f + 0.1f * LqHash(i, 3)), 1.f);
            float r0 = S * 0.03f / std::max(0.03f, z), r1 = r0 * (1.f + 0.5f * (1.f - z) * (1.f - z));
            if (r0 > S) continue;
            D2D1_POINT_2F p[2] = { { cx + cosf(a) * r0, cy + sinf(a) * r0 }, { cx + cosf(a) * r1, cy + sinf(a) * r1 } };
            unsigned col = LqHash(i, 4) < 0.7f ? 0xFFFFFFu : c[1 + i % 5];
            BgLine(p, 2, BgS(col, Clamp01((1.f - z) * 1.4f)), std::max(0.6f, (1.6f - z) * sc * 1.5f));
        }
        break;
    }
    case BK_PLEXUS: {
        BgGrad(x0, y0, w, h, LqDark(c[0], 1.f), LqDark(c[3], 0.3f));
        BgBlob(x0 + w * 0.5f, y0 + h * 0.5f, S * 0.5f, S * 0.35f, c[1], 0.2f);
        const int N = 46; float px2[N], py2[N];
        for (int i = 0; i < N; i++) {
            px2[i] = x0 + w * (0.5f + 0.48f * sinf(t * (0.05f + 0.06f * LqHash(i, 1)) + LqHash(i, 2) * 6.28f));
            py2[i] = y0 + h * (0.5f + 0.46f * sinf(t * (0.04f + 0.05f * LqHash(i, 3)) + LqHash(i, 4) * 6.28f));
        }
        float D = S * 0.16f, lw = std::max(0.5f, sc * 1.1f);
        for (int i = 0; i < N; i++) for (int j = i + 1; j < N; j++) {
            float dx = px2[i] - px2[j], dy = py2[i] - py2[j], dd = sqrtf(dx * dx + dy * dy);
            if (dd > D) continue;
            D2D1_POINT_2F p[2] = { { px2[i], py2[i] }, { px2[j], py2[j] } };
            BgLine(p, 2, BgS(LqMix(c[1], c[2], LqHash(i, 5)), 0.6f * (1.f - dd / D)), lw);
        }
        for (int i = 0; i < N; i++) {
            BgBlob(px2[i], py2[i], 8.f * sc + 2.f, 8.f * sc + 2.f, c[2], 0.5f);
            gDC->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px2[i], py2[i]), std::max(0.8f, 2.f * sc), std::max(0.8f, 2.f * sc)), BgS(0xFFFFFFu, 0.9f));
        }
        break;
    }
    case BK_LOFI: {                                                    // rainy night street
        float hz = y0 + h * 0.66f;
        BgGrad(x0, y0, w, hz - y0, LqDark(c[0], 1.f), LqDark(c[1], 0.55f));
        for (int L = 0; L < 2; L++) {
            float bw = (34.f - L * 8.f) * sc * 2.f, x = x0 - LqHash(L, 9) * bw; int b = 0;
            unsigned col = LqMix(LqDark(c[1], 0.4f), 0x000000u, 0.45f + L * 0.25f);
            while (x < x0 + w) {
                float ww2 = bw * (0.7f + 0.8f * LqHash(b, L * 11 + v)), hh = h * (0.2f + 0.1f * L + 0.3f * LqHash(b, L * 13 + v + 1)), top = hz - hh;
                gDC->FillRectangle(D2D1::RectF(x, top, x + ww2, hz), BgS(col, 1.f));
                float wsz = std::max(1.2f, 3.f * sc * 1.6f), gap = std::max(4.f, wsz * 2.2f);
                for (float wy = top + gap; wy < hz - gap; wy += gap) for (float wx = x + gap * 0.6f; wx < x + ww2 - gap * 0.6f; wx += gap) {
                    int id2 = (int)(wx * 7.f + wy * 13.f) + b * 31;
                    if (LqHash(id2, 2) < 0.55f) continue;
                    unsigned wc = LqHash(id2, 4) < 0.3f ? c[2] : 0xFFD9A0u;
                    gDC->FillRectangle(D2D1::RectF(wx, wy, wx + wsz, wy + wsz), BgS(wc, (0.4f + 0.5f * LqHash(id2, 3)) * (L == 1 ? 1.f : 0.6f)));
                    if (L == 1 && LqHash(id2, 6) < 0.25f) {            // its reflection streak on the wet street
                        float ry = 2.f * hz - wy, rl = (hz - wy) * 0.6f;
                        unsigned cc[2] = { wc, wc }; float aa[2] = { 0.22f, 0.f };
                        ID2D1LinearGradientBrush* br = BgLin(2, cc, aa, 0, hz, 0, ry + rl);
                        if (br) gDC->FillRectangle(D2D1::RectF(wx, hz, wx + wsz, ry + rl * 0.3f), br);
                    }
                }
                x += ww2 + bw * 0.1f; b++;
            }
        }
        BgGrad(x0, hz, w, y0 + h - hz, LqDark(c[1], 0.35f), LqDark(c[0], 0.9f));
        for (int k = 0; k < 3; k++) {                                  // neon signs and their glow on the street
            float nx = x0 + w * (0.2f + 0.3f * k + 0.05f * LqHash(k, v)), ny = hz - h * (0.18f + 0.1f * LqHash(k, v + 3));
            float fl = (LqHash((int)(t * 6.f) + k * 17, 3) < 0.04f) ? 0.3f : 1.f;
            BgBlob(nx, ny, S * 0.06f, S * 0.03f, c[2 + k % 3], 0.8f * fl);
            gDC->FillRectangle(D2D1::RectF(nx - S * 0.03f, ny - S * 0.006f, nx + S * 0.03f, ny + S * 0.006f), BgS(LqMix(c[2 + k % 3], 0xFFFFFFu, 0.5f), 0.9f * fl));
            BgBlob(nx, 2.f * hz - ny, S * 0.05f, S * 0.09f, c[2 + k % 3], 0.35f * fl);
        }
        int N = std::max(40, (int)(140 * std::min(1.f, sc * 1.5f)));
        for (int i = 0; i < N; i++) {
            float sp = (600.f + 400.f * LqHash(i, 2)) * sc, len = (12.f + 18.f * LqHash(i, 3)) * sc;
            float y = y0 + fmodf(LqHash(i, 1) * (h + len) + t * sp, h + len) - len, x = x0 + LqHash(i, 4) * w;
            D2D1_POINT_2F p[2] = { { x, y }, { x - len * 0.1f, y + len } };
            BgLine(p, 2, BgS(0xCFE3FFu, 0.3f + 0.25f * LqHash(i, 5)), std::max(0.7f, 1.2f * sc));
        }
        break;
    }
    case BK_VALLEY: {                                                  // layered landscape drifting slowly, with clouds and birds
        BgGrad3(x0, y0, w, h * 0.8f, LqMix(c[4], 0x7FB2E5u, 0.4f), LqMix(c[1], 0xFFFFFFu, 0.35f), LqMix(c[1], c[3], 0.5f));
        float sx = x0 + w * (0.3f + 0.4f * LqHash(v, 3)), sy = y0 + h * 0.36f;
        BgBlob(sx, sy, S * 0.3f, S * 0.3f, c[3], 0.5f);
        gDC->FillEllipse(D2D1::Ellipse(D2D1::Point2F(sx, sy), S * 0.05f, S * 0.05f), BgS(LqMix(c[3], 0xFFFFFFu, 0.6f), 1.f));
        for (int i = 0; i < 7; i++) {
            float cx = x0 + fmodf(LqHash(i, v + 3) * w * 1.4f + t * (5.f + 5.f * LqHash(i, 5)) * sc, w * 1.4f) - w * 0.2f, cy = y0 + h * (0.1f + 0.25f * LqHash(i, 4));
            BgBlob(cx, cy, S * 0.1f, S * 0.03f, 0xFFFFFFu, 0.35f);
            BgBlob(cx + S * 0.05f, cy - S * 0.01f, S * 0.07f, S * 0.03f, 0xFFFFFFu, 0.3f);
        }
        for (int k = 0; k < 5; k++) {
            D2D1_POINT_2F p[70]; int n = 0;
            float base = y0 + h * (0.5f + 0.1f * k), A = h * (0.09f - 0.01f * k), drift = t * (1.5f + 3.f * k) * sc;
            unsigned col = LqMix(LqMix(c[1], 0xFFFFFFu, 0.4f), LqDark(c[2], 0.35f), 0.2f + 0.2f * k);
            for (int q = 0; q <= 64; q++) {
                float x = x0 + w * q / 64.f, u = (x - x0 + drift) / S * (2.f + k) + k * 5.3f + v;
                p[n++] = D2D1::Point2F(x, base - A * (0.6f * sinf(u) + 0.3f * sinf(u * 2.3f + 1.f) + 0.1f * sinf(u * 5.1f)));
            }
            p[n++] = D2D1::Point2F(x0 + w, y0 + h + 2); p[n++] = D2D1::Point2F(x0, y0 + h + 2);
            BgPoly(p, n, BgS(col, 1.f));
            if (k >= 2) for (int q = 0; q < 22; q++) {                 // trees on the nearer hills
                float tx = x0 + fmodf(LqHash(q, k * 7 + v) * w * 1.2f - drift + w * 10.f, w * 1.2f) - w * 0.1f;
                float u = (tx - x0 + drift) / S * (2.f + k) + k * 5.3f + v;
                float ty = base - A * (0.6f * sinf(u) + 0.3f * sinf(u * 2.3f + 1.f) + 0.1f * sinf(u * 5.1f));
                float th = h * (0.025f + 0.012f * k) * (0.7f + 0.6f * LqHash(q, k)), tw = th * 0.35f;
                D2D1_POINT_2F tp[3] = { { tx, ty - th }, { tx + tw, ty + 2 }, { tx - tw, ty + 2 } };
                BgPoly(tp, 3, BgS(LqDark(col, 0.75f), 1.f));
            }
        }
        for (int i = 0; i < 6; i++) {                                  // birds
            float bx = x0 + fmodf(LqHash(i, 30) * w + t * (20.f + 10.f * LqHash(i, 31)) * sc + w * 5.f, w * 1.2f) - w * 0.1f, by = y0 + h * (0.15f + 0.2f * LqHash(i, 32));
            float flap = sinf(t * 6.f + i * 2.f) * 3.f * sc, bs = 6.f * sc + 1.f;
            D2D1_POINT_2F p[3] = { { bx - bs, by - flap }, { bx, by }, { bx + bs, by - flap } };
            BgLine(p, 3, BgS(0x202020u, 0.7f), std::max(0.7f, 1.2f * sc));
        }
        break;
    }
    case BK_MESH: {
        static const float bp[5][6] = { { 0.22f, 0.30f, 0.22f, 0.18f, 0.071f, 0.52f }, { 0.78f, 0.25f, 0.20f, 0.22f, 0.053f, 0.46f }, { 0.55f, 0.80f, 0.28f, 0.16f, 0.061f, 0.55f },
                                        { 0.10f, 0.85f, 0.18f, 0.20f, 0.083f, 0.40f }, { 0.92f, 0.78f, 0.16f, 0.24f, 0.047f, 0.42f } };
        float ca = mono ? 0.30f : 0.95f;
        for (int i = 0; i < 5; i++) {
            int j = (i + v) % 5;
            float cx = x0 + w * (bp[j][0] + bp[j][2] * sinf(t * bp[j][4] * 6.283f + i * 1.9f + v));
            float cy = y0 + h * (bp[j][1] + bp[j][3] * cosf(t * bp[j][4] * 5.1f + i * 2.7f + v));
            float R = S * bp[j][5] * (1.f + 0.08f * sinf(t * 0.37f + i));
            BgBlob(cx, cy, R, R, c[i + 1], ca);
        }
        break;
    }
    case BK_MINIMAL: {
        float ang = (v % 4) * 0.6f + 0.4f + 0.15f * sinf(t * 0.05f), ca = cosf(ang), sa = sinf(ang), cx = x0 + w / 2, cy = y0 + h / 2, L = S * 0.75f;
        unsigned cc[3] = { LqDark(c[1], 0.85f), LqMix(c[1], c[2], 0.5f), LqDark(c[2], 0.8f) }; float aa[3] = { 1, 1, 1 };
        ID2D1LinearGradientBrush* b = BgLin(3, cc, aa, cx - ca * L, cy - sa * L, cx + ca * L, cy + sa * L);
        if (b) gDC->FillRectangle(D2D1::RectF(x0, y0, x0 + w, y0 + h), b);
        BgBlob(x0 + w * (0.75f + 0.08f * sinf(t * 0.11f)), y0 + h * (0.25f + 0.08f * cosf(t * 0.09f)), S * 0.5f, S * 0.5f, c[3], 0.45f);
        BgBlob(x0 + w * (0.2f + 0.06f * cosf(t * 0.08f)), y0 + h * 0.9f, S * 0.45f, S * 0.3f, LqMix(c[4], 0xFFFFFFu, 0.2f), 0.3f);
        break;
    }
    case BK_SWIRL: {
        float cx = x0 + w * (0.5f + 0.1f * sinf(t * 0.07f)), cy = y0 + h * (0.5f + 0.1f * cosf(t * 0.05f)), R = S * 1.2f, rot = t * 0.08f + v;
        const int N = 90;
        for (int k = 0; k < N; k++) {
            float a0 = rot + k * 6.2832f / N, a1 = rot + (k + 1.4f) * 6.2832f / N, f = k * 5.f / N; int i0 = (int)f % 5; float fr = f - floorf(f);
            unsigned col = LqMix(c[1 + i0], c[1 + (i0 + 1) % 5], fr);
            D2D1_POINT_2F p[3] = { { cx, cy }, { cx + cosf(a0) * R, cy + sinf(a0) * R }, { cx + cosf(a1) * R, cy + sinf(a1) * R } };
            BgPoly(p, 3, BgS(col, 1.f));
        }
        BgBlob(cx, cy, S * 0.55f, S * 0.55f, c[0], 0.75f);
        BgBlob(cx, cy, S * 0.2f, S * 0.2f, 0xFFFFFFu, 0.25f);
        break;
    }
    case BK_WAVES: {
        BgGrad(x0, y0, w, h, LqDark(c[0], 1.f), LqDark(c[4], 0.45f));
        BgBlob(x0 + w * 0.7f, y0 + h * 0.22f, w * 0.35f, w * 0.35f, c[3], 0.55f);
        for (int k = 0; k < 4; k++) {
            D2D1_POINT_2F p[44]; int n = 0;
            float base = y0 + h * (0.36f + 0.16f * k), A = h * (0.07f - 0.008f * k), f = 6.283f / (w * (1.25f - 0.15f * k));
            for (int q = 0; q <= 40; q++) {
                float x = x0 + w * q / 40.f, xx = x - x0 + v * 37.f * sc;
                p[n++] = D2D1::Point2F(x, base + A * sinf(xx * f + t * (0.25f + 0.08f * k) + k * 1.3f) + A * 0.45f * sinf(xx * f * 2.3f - t * 0.31f + k));
            }
            p[n++] = D2D1::Point2F(x0 + w, y0 + h + 2); p[n++] = D2D1::Point2F(x0, y0 + h + 2);
            unsigned cc[2] = { c[1 + k], LqDark(c[1 + k], 0.4f) }; float aa[2] = { 1, 1 };
            ID2D1LinearGradientBrush* br = BgLin(2, cc, aa, 0, base - A, 0, y0 + h);
            if (br) BgPoly(p, n, br);
        }
        break;
    }
    case BK_PEAKS: {
        unsigned top = LqDark(c[1], 0.25f), hor = LqMix(c[3], c[2], 0.4f);
        BgGrad3(x0, y0, w, h * 0.75f, top, LqDark(c[2], 0.75f), hor);
        float sx = x0 + w * (0.3f + 0.4f * LqHash(v, 1)), sy = y0 + h * (0.34f + 0.02f * sinf(t * 0.05f));
        BgBlob(sx, sy, S * 0.3f, S * 0.3f, c[3], 0.5f);
        gDC->FillEllipse(D2D1::Ellipse(D2D1::Point2F(sx, sy), S * 0.045f, S * 0.045f), BgS(LqMix(c[3], 0xFFFFFFu, 0.4f), 0.95f));
        for (int k = 0; k < 5; k++) {
            D2D1_POINT_2F p[70]; int n = 0;
            float base = y0 + h * (0.5f + 0.1f * k), A = h * (0.17f - 0.025f * k), drift = t * (2.f + 3.f * k) * sc;
            for (int q = 0; q <= 64; q++) {
                float x = x0 + w * q / 64.f, u = (x - x0 + drift) / S * 6.f + v * 3.1f + k * 7.7f;
                float r = fabsf(sinf(u * 1.3f)) * 0.55f + fabsf(sinf(u * 2.9f + 1.f)) * 0.3f + fabsf(sinf(u * 6.7f + 2.f)) * 0.15f;
                p[n++] = D2D1::Point2F(x, base - A * r);
            }
            p[n++] = D2D1::Point2F(x0 + w, y0 + h + 2); p[n++] = D2D1::Point2F(x0, y0 + h + 2);
            float f = k / 4.f;
            unsigned col = LqMix(LqMix(hor, c[1], 0.45f), LqDark(c[0], 0.6f), 0.15f + 0.85f * f);
            BgPoly(p, n, BgS(col, 1.f));
        }
        break;
    }
    case BK_SKY: {
        BgGrad3(x0, y0, w, h, LqDark(c[4], 0.35f), LqMix(c[2], c[1], 0.5f), LqMix(c[1], c[3], 0.6f));
        float sx = x0 + w * (0.25f + 0.5f * LqHash(v, 2)), sy = y0 + h * (0.72f + 0.03f * sinf(t * 0.05f));
        BgBlob(sx, sy, S * 0.5f, S * 0.35f, c[3], 0.55f);
        gDC->FillEllipse(D2D1::Ellipse(D2D1::Point2F(sx, sy), S * 0.06f, S * 0.06f), BgS(LqMix(c[3], 0xFFFFFFu, 0.55f), 1.f));
        for (int i = 0; i < 9; i++) {
            float cx = x0 + fmodf(LqHash(i, v + 3) * w * 1.4f + t * (6.f + 6.f * LqHash(i, 5)) * sc, w * 1.4f) - w * 0.2f;
            float cy = y0 + h * (0.12f + 0.45f * LqHash(i, 4));
            BgBlob(cx, cy, S * (0.12f + 0.1f * LqHash(i, 6)), S * 0.035f, 0xFFFFFFu, 0.16f);
        }
        break;
    }
    case BK_SEA: {
        float hz = y0 + h * 0.58f;
        BgGrad3(x0, y0, w, hz - y0, LqDark(c[4], 0.3f), LqMix(c[2], c[1], 0.4f), LqMix(c[1], c[3], 0.5f));
        BgGrad(x0, hz, w, y0 + h - hz, LqDark(LqMix(c[2], c[0], 0.3f), 0.7f), LqDark(c[0], 0.9f));
        float sx = x0 + w * (0.35f + 0.3f * LqHash(v, 7));
        BgBlob(sx, hz, S * 0.4f, S * 0.18f, c[3], 0.6f);
        gDC->FillEllipse(D2D1::Ellipse(D2D1::Point2F(sx, hz - S * 0.01f), S * 0.05f, S * 0.05f), BgS(LqMix(c[3], 0xFFFFFFu, 0.5f), 1.f));
        gDC->FillRectangle(D2D1::RectF(x0, hz, x0 + w, y0 + h), BgS(LqDark(c[0], 0.8f), 0.35f));
        for (int i = 0; i < 46; i++) {
            float yy = hz + 3 + i * (y0 + h - hz) / 46.f, spread = (0.02f + 0.25f * i / 46.f) * w;
            float sh = 0.5f + 0.5f * sinf(t * 1.7f + i * 1.3f), ww = spread * (0.4f + 0.6f * sh);
            gDC->FillRectangle(D2D1::RectF(sx - ww / 2 + sinf(t + i) * 6.f * sc, yy, sx + ww / 2, yy + std::max(0.7f, 1.6f * sc)), BgS(LqMix(c[3], 0xFFFFFFu, 0.3f), 0.25f + 0.4f * sh * (1.f - i / 46.f)));
        }
        break;
    }
    case BK_CITY: {
        BgGrad3(x0, y0, w, h, LqDark(c[0], 1.f), LqDark(c[1], 0.6f), LqMix(c[2], c[3], 0.4f));
        gDC->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x0 + w * 0.78f, y0 + h * 0.2f), S * 0.035f, S * 0.035f), BgS(0xF2F2E6u, 0.95f));
        BgBlob(x0 + w * 0.78f, y0 + h * 0.2f, S * 0.12f, S * 0.12f, 0xFFFFFFu, 0.15f);
        for (int L = 0; L < 3; L++) {
            float bw = (28.f - L * 6.f) * sc * 2.2f, x = x0 - LqHash(L, 9) * bw; int b = 0;
            unsigned col = LqMix(LqDark(c[1], 0.5f), 0x000000u, 0.35f + L * 0.25f);
            while (x < x0 + w) {
                float ww = bw * (0.7f + 0.8f * LqHash(b, L * 11 + v)), hh = h * (0.15f + 0.08f * L + (0.35f - 0.08f * L) * LqHash(b, L * 13 + v + 1));
                float top = y0 + h - hh;
                gDC->FillRectangle(D2D1::RectF(x, top, x + ww, y0 + h), BgS(col, 1.f));
                if (L == 2 || L == 1) {
                    float wsz = std::max(1.2f, 3.f * sc * 1.6f), gap = std::max(4.f, wsz * 2.2f);
                    for (float wy = top + gap; wy < y0 + h - gap; wy += gap) for (float wx = x + gap * 0.6f; wx < x + ww - gap * 0.6f; wx += gap) {
                        int id2 = (int)(wx * 7.f + wy * 13.f) + b * 31;
                        float on = LqHash(id2, 2);
                        if (on < 0.45f) continue;
                        float tw = on > 0.97f ? 0.5f + 0.5f * sinf(t * 2.f + id2) : 1.f;
                        gDC->FillRectangle(D2D1::RectF(wx, wy, wx + wsz, wy + wsz), BgS(LqMix(c[3], 0xFFE9A8u, 0.5f), (0.35f + 0.5f * LqHash(id2, 3)) * tw * (L == 2 ? 1.f : 0.6f)));
                    }
                }
                x += ww + bw * 0.12f; b++;
            }
        }
        break;
    }
    case BK_NORTH: {
        BgGrad(x0, y0, w, h, LqDark(c[0], 1.f), LqDark(c[3], 0.25f));
        for (int i = 0; i < 70; i++) {
            float x = x0 + LqHash(i, 1) * w, y = y0 + LqHash(i, 2) * h * 0.7f, tw = 0.5f + 0.5f * sinf(t * (1.f + LqHash(i, 3)) + i);
            gDC->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x, y), std::max(0.5f, 0.9f * sc * 1.3f), std::max(0.5f, 0.9f * sc * 1.3f)), BgS(0xFFFFFFu, 0.25f + 0.5f * tw));
        }
        for (int k = 0; k < 3; k++) {                                   // curtains: vertical rays hanging from a wavy lower edge
            const int Q = 90; float sw = w / Q;
            for (int q = 0; q < Q; q++) {
                float x = x0 + q * sw, u = (x - x0) / S;
                float bot = y0 + h * (0.42f + 0.1f * k) + h * 0.09f * sinf(u * 4.f + t * (0.16f + 0.05f * k) + k * 2.f + v) + h * 0.035f * sinf(u * 11.f - t * 0.35f + k);
                float hh = h * (0.28f + 0.14f * (0.5f + 0.5f * sinf(u * 9.f + t * 0.5f + k * 3.f)) - 0.04f * k);
                float fl = 0.55f + 0.45f * sinf(u * 23.f + t * 1.3f + k);
                unsigned cc[3] = { c[1 + k], c[1 + k], LqMix(c[1 + k], 0xFFFFFFu, 0.35f) }; float aa[3] = { 0.f, 0.22f * fl, 0.75f * fl };
                ID2D1LinearGradientBrush* br = BgLin(3, cc, aa, 0, bot - hh, 0, bot);
                if (br) gDC->FillRectangle(D2D1::RectF(x, bot - hh, x + sw + 0.6f, bot), br);
            }
        }
        BgBlob(x0 + w / 2, y0 + h, w * 0.7f, h * 0.25f, c[2], 0.25f);
        break;
    }
    case BK_GALAXY: {
        BgBlob(x0 + w * 0.5f, y0 + h * 0.5f, S * 0.5f, S * 0.3f, c[1], 0.5f);
        BgBlob(x0 + w * 0.35f, y0 + h * 0.4f, S * 0.3f, S * 0.25f, c[2], 0.4f);
        BgBlob(x0 + w * 0.65f, y0 + h * 0.62f, S * 0.3f, S * 0.22f, c[3], 0.35f);
        int N = std::max(60, (int)(420 * std::min(1.f, sc)));
        float cx = x0 + w / 2, cy = y0 + h / 2, rot = t * 0.04f + v;
        for (int i = 0; i < N; i++) {
            float r = powf(LqHash(i, 1), 0.7f), arm = (i & 1) ? 3.1416f : 0.f, a = arm + r * 5.5f + rot + (LqHash(i, 2) - 0.5f) * 0.6f;
            float x = cx + cosf(a) * r * S * 0.45f, y = cy + sinf(a) * r * S * 0.25f, rs = std::max(0.5f, (0.6f + 1.3f * LqHash(i, 3)) * sc * 1.2f);
            unsigned col = LqHash(i, 4) < 0.7f ? 0xFFFFFFu : c[1 + i % 5];
            gDC->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x, y), rs, rs), BgS(col, 0.35f + 0.55f * (1.f - r) * (0.6f + 0.4f * sinf(t * 2.f + i))));
        }
        BgBlob(cx, cy, S * 0.09f, S * 0.06f, 0xFFF6E0u, 0.9f);
        break;
    }
    case BK_STARS: {
        BgBlob(x0 + w * 0.3f, y0 + h * 0.4f, w * 0.4f, h * 0.35f, c[1], 0.6f);
        BgBlob(x0 + w * 0.75f, y0 + h * 0.65f, w * 0.35f, h * 0.3f, c[3], 0.45f);
        for (int i = 0; i < 160; i++) {
            float dp = 0.3f + LqHash(i, 7);
            float x = x0 + fmodf(LqHash(i, 1) * w - t * 6.f * dp * sc + w * 10.f, w), y = y0 + LqHash(i, 2) * h;
            float tw = 0.5f + 0.5f * sinf(t * (1.f + 2.f * LqHash(i, 3)) + i);
            float r = (0.5f + 1.4f * LqHash(i, 4) * LqHash(i, 4)) * std::max(0.6f, sc * 1.4f);
            gDC->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x, y), r, r), BgS(0xFFFFFFu, 0.35f + 0.6f * tw));
        }
        break;
    }
    case BK_SILK: {
        BgGrad(x0, y0, w, h, LqDark(c[0], 1.f), LqDark(c[3], 0.25f));
        BgBlob(x0 + w * 0.6f, y0 + h * 0.5f, S * 0.5f, S * 0.3f, c[1], 0.3f);
        for (int r2 = 0; r2 < 2; r2++) {
            const int N = 34;
            for (int i = 0; i < N; i++) {
                D2D1_POINT_2F p[50]; float fi = i / (float)(N - 1);
                for (int q = 0; q < 50; q++) {
                    float x = x0 + w * q / 49.f, u = (x - x0) / S;
                    float y = y0 + h * (0.45f + 0.12f * r2) + h * 0.18f * sinf(u * 3.2f + t * 0.22f + fi * 0.9f + r2 * 2.f + v)
                            + h * 0.07f * sinf(u * 7.f - t * 0.17f + fi * 2.2f) + (fi - 0.5f) * h * 0.12f * sinf(u * 2.f + t * 0.1f);
                    p[q] = D2D1::Point2F(x, y);
                }
                unsigned col = r2 ? LqMix(c[3], c[4], fi) : LqMix(c[1], c[2], fi);
                BgLine(p, 50, BgS(col, 0.55f), std::max(0.6f, 1.3f * sc * 1.5f));
            }
        }
        break;
    }
    case BK_ORBS: {
        BgGrad(x0, y0, w, h, LqDark(c[1], 0.3f), LqDark(c[0], 1.f));
        for (int i = 0; i < 9; i++) {
            float r = S * (0.05f + 0.09f * LqHash(i, v + 1));
            float cx = x0 + w * (0.08f + 0.84f * LqHash(i, v + 2)) + sinf(t * (0.2f + 0.1f * LqHash(i, 3)) + i) * w * 0.03f;
            float cy = y0 + h * (0.1f + 0.8f * LqHash(i, v + 4)) + cosf(t * (0.17f + 0.1f * LqHash(i, 5)) + i * 2.f) * h * 0.04f;
            unsigned col = c[1 + i % 5];
            BgBlob(cx, cy + r * 0.3f, r * 1.6f, r * 1.2f, col, 0.25f);
            unsigned cc[2] = { LqMix(col, 0xFFFFFFu, 0.35f), LqDark(col, 0.45f) }; float aa[2] = { 1, 1 };
            ID2D1LinearGradientBrush* b = BgLin(2, cc, aa, cx - r * 0.6f, cy - r * 0.8f, cx + r * 0.5f, cy + r);
            if (b) gDC->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), b);
            BgBlob(cx - r * 0.35f, cy - r * 0.4f, r * 0.45f, r * 0.35f, 0xFFFFFFu, 0.6f);
        }
        break;
    }
    case BK_BOKEH: {
        BgGrad(x0, y0, w, h, LqDark(c[0], 1.f), LqDark(c[1], 0.2f));
        for (int i = 0; i < 30; i++) {
            float r = (16.f + 60.f * LqHash(i, 3 + v)) * sc, sp = (8.f + 22.f * LqHash(i, 4)) * sc;
            float cx = x0 + fmodf(LqHash(i, 1 + v) * w + sinf(t * 0.2f + i) * 20.f * sc + w * 4.f, w + 2 * r) - r;
            float cy = y0 + h + r - fmodf(LqHash(i, 2 + v) * (h + 2 * r) + t * sp + (h + 2 * r) * 4.f, h + 2 * r);
            unsigned col = c[1 + i % 5]; float a = 0.16f + 0.22f * LqHash(i, 5);
            gDC->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), BgS(col, a));
            gDC->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), BgS(col, a + 0.25f), 1.5f * std::max(0.4f, sc));
        }
        break;
    }
    case BK_FACETS: {
        int cols = 10, rows = 6; float cw = w / (cols - 1), ch = h / (rows - 1);
        auto P = [&](int i, int j) {
            float jx = (i == 0 || i == cols - 1) ? 0.f : (LqHash(i * 31 + j, v + 7) - 0.5f) * cw * 0.7f;
            float jy = (j == 0 || j == rows - 1) ? 0.f : (LqHash(i * 17 + j, v + 9) - 0.5f) * ch * 0.7f;
            return D2D1::Point2F(x0 + i * cw + jx, y0 + j * ch + jy);
        };
        for (int j = 0; j < rows - 1; j++) for (int i = 0; i < cols - 1; i++) for (int tri = 0; tri < 2; tri++) {
            D2D1_POINT_2F p[3] = { P(i, j), tri ? P(i + 1, j + 1) : P(i + 1, j), tri ? P(i, j + 1) : P(i + 1, j + 1) };
            float fx = (p[0].x + p[1].x + p[2].x) / 3.f, fy = (p[0].y + p[1].y + p[2].y) / 3.f;
            float u = (fx - x0) / w, vv = (fy - y0) / h;
            unsigned col = LqMix(LqMix(c[1], c[2], u), LqMix(c[3], c[0], 0.3f), vv * 0.8f);
            float lite = 0.75f + 0.25f * LqHash(i * 7 + j * 3 + tri, v) + 0.15f * sinf(t * 0.5f + u * 4.f - vv * 2.f);
            BgPoly(p, 3, BgS(LqDark(col, lite), 1.f));
        }
        break;
    }
    case BK_RETRO: {
        float hz = y0 + h * 0.62f;
        BgGrad3(x0, y0, w, hz - y0, LqDark(c[3], 0.25f), LqDark(c[1], 0.7f), c[1]);
        for (int i = 0; i < 40; i++) gDC->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x0 + LqHash(i, 1) * w, y0 + LqHash(i, 2) * (hz - y0) * 0.6f), std::max(0.5f, sc), std::max(0.5f, sc)), BgS(0xFFFFFFu, 0.5f));
        float sr = S * 0.16f, sx = x0 + w / 2, sy = hz - sr * 0.35f;
        BgBlob(sx, sy, sr * 2.2f, sr * 2.2f, c[1], 0.5f);
        unsigned sc2[2] = { 0xFFE66Du, c[1] }; float sa2[2] = { 1, 1 };
        ID2D1LinearGradientBrush* sb = BgLin(2, sc2, sa2, 0, sy - sr, 0, sy + sr);
        if (sb) gDC->FillEllipse(D2D1::Ellipse(D2D1::Point2F(sx, sy), sr, sr), sb);
        for (int k = 0; k < 6; k++) { float yy = sy + sr * (0.05f + k * 0.17f), hh = sr * (0.03f + k * 0.018f); gDC->FillRectangle(D2D1::RectF(sx - sr, yy, sx + sr, yy + hh), BgS(LqDark(c[1], 0.7f), 1.f)); }
        gDC->FillRectangle(D2D1::RectF(x0, hz, x0 + w, y0 + h), BgS(LqDark(c[0], 1.f), 1.f));
        float lw = std::max(0.7f, 1.6f * sc);
        for (int i = -12; i <= 12; i++) {
            D2D1_POINT_2F p[2] = { { sx + i * w * 0.012f, hz }, { sx + i * w * 0.16f, y0 + h } };
            BgLine(p, 2, BgS(c[2], 0.75f), lw);
        }
        float ph = fmodf(t * 0.35f, 1.f);
        for (int k = 0; k < 14; k++) { float z = (k + ph) / 14.f, yy = hz + (y0 + h - hz) * z * z; gDC->FillRectangle(D2D1::RectF(x0, yy, x0 + w, yy + lw), BgS(c[2], 0.3f + 0.6f * z)); }
        BgBlob(sx, hz, w * 0.6f, h * 0.06f, c[2], 0.5f);
        break;
    }
    case BK_GRID: {
        BgGrad(x0, y0, w, h, LqDark(c[3], 0.35f), 0x000000u);
        BgBlob(x0 + w * 0.5f, y0 + h * 0.55f, w * 0.45f, h * 0.5f, c[1], 0.45f);
        float g = 56.f * sc, ox = fmodf(t * 10.f * sc + g * 100.f, g), oy = fmodf(t * 16.f * sc + g * 100.f, g), lw = std::max(0.6f, 2.f * sc);
        for (float x = x0 - g + ox; x < x0 + w + g; x += g) gDC->FillRectangle(D2D1::RectF(x, y0, x + lw, y0 + h), BgS(c[2], 0.5f));
        for (float y = y0 - g + oy; y < y0 + h + g; y += g) gDC->FillRectangle(D2D1::RectF(x0, y, x0 + w, y + lw), BgS(c[2], 0.5f));
        break;
    }
    case BK_RAYS: {
        BgGrad(x0, y0, w, h, LqDark(c[0], 1.f), LqDark(c[2], 0.3f));
        float cx = x0 + w * 0.5f, cy = y0 + h * 1.05f, R = S * 1.6f, a0 = t * 0.06f + v;
        for (int k = 0; k < 18; k++) {
            float a = a0 + k * 6.283f / 18.f, da = 6.283f / 36.f;
            D2D1_POINT_2F p[3] = { { cx, cy }, { cx + cosf(a) * R, cy + sinf(a) * R }, { cx + cosf(a + da) * R, cy + sinf(a + da) * R } };
            BgPoly(p, 3, BgS(c[1 + k % 3], 0.5f));
        }
        BgBlob(cx, cy - h * 0.2f, w * 0.5f, w * 0.5f, 0xFFFFFFu, 0.3f);
        break;
    }
    case BK_PRISM: {
        float bw = w / 8.f, sk = h * 0.36f, off = fmodf(t * 18.f * sc, bw * 7.f);
        for (int k = -2; k < 10; k++) {
            float x = x0 + k * bw * 1.15f - off + bw * 2.f;
            D2D1_POINT_2F p[4] = { { x, y0 - 2 }, { x + bw, y0 - 2 }, { x + bw - sk, y0 + h + 2 }, { x - sk, y0 + h + 2 } };
            BgPoly(p, 4, BgS(HsvToRgb(((k + 14) % 7) * 51.4f + t * 6.f + v * 30.f, 0.8f, 1.f), 0.9f));
        }
        break;
    }
    case BK_RINGS: {
        float cx = x0 + w * 0.5f, cy = y0 + h * 0.5f, step = 46.f * sc, mx = S * 0.8f, off = fmodf(t * 22.f * sc, step * 3.f);
        for (int k = 0; k * step < mx + step * 3; k++) {
            float r = k * step + off; if (r < 2.f) continue;
            gDC->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), BgS(c[1 + k % 3], 0.8f), 15.f * sc);
        }
        break;
    }
    case BK_CANDY: {
        float sw = 70.f * sc, off = fmodf(t * 20.f * sc + sw * 500.f, sw * 5.f);
        int k = 0;
        for (float x = x0 - sw * 5.f + off; x < x0 + w; x += sw, k++) gDC->FillRectangle(D2D1::RectF(x, y0, x + sw + 0.5f, y0 + h), BgS(c[1 + ((k % 5) + 5) % 5], 1.f));
        break;
    }
    case BK_CHECK: {
        unsigned lo = d.pal == 3 ? 0xE9E9EEu : LqMix(c[2], 0xFFFFFFu, 0.4f), hi = d.pal == 3 ? 0xB4B9C4u : c[1];
        gDC->FillRectangle(D2D1::RectF(x0, y0, x0 + w, y0 + h), BgS(lo, 1.f));
        float g = 64.f * sc, ox = fmodf(t * 12.f * sc + g * 200.f, 2 * g), oy = fmodf(t * 12.f * sc + g * 200.f, 2 * g);
        int row = 0;
        for (float y = y0 - 2 * g + oy; y < y0 + h; y += g, row++) {
            int col = 0;
            for (float x = x0 - 2 * g + ox; x < x0 + w; x += g, col++) if ((row + col) & 1) gDC->FillRectangle(D2D1::RectF(x, y, x + g, y + g), BgS(hi, 1.f));
        }
        break;
    }
    case BK_TYPE: {
        float fs = 118.f * sc, lh = fs * 1.05f;
        int row = 0;
        for (float y = y0 - lh + fmodf(lh * 50.f, lh); y < y0 + h; y += lh, row++) {
            float off = fmodf(t * (row & 1 ? 26.f : -26.f) * sc + 4000.f * sc, 700.f * sc);
            Txt(L"VITALITY  VITALITY  VITALITY", x0 - 700.f * sc + off, y, w + 1400.f * sc, lh, fs, 3, LqC(row % 3 == 1 ? c[2] : c[1], row % 3 == 1 ? 0.95f : 0.85f));
        }
        break;
    }
    case BK_LAVA: {
        BgBlob(x0 + w * 0.5f, y0 + h, w * 0.8f, h * 0.6f, c[1], 0.5f);
        for (int i = 0; i < 7; i++) {
            float r = (70.f + 70.f * LqHash(i, 9 + v)) * sc;
            float cx = x0 + w * (0.1f + 0.8f * LqHash(i, 1 + v)) + sinf(t * 0.13f + i * 2.f) * w * 0.08f;
            float cy = y0 + h * (0.5f + 0.42f * sinf(t * (0.09f + 0.05f * LqHash(i, 2)) + i * 1.7f));
            float rx = r * (1.f + 0.12f * sinf(t * 0.5f + i));
            BgBlob(cx, cy, rx * 1.9f, r * 1.9f, c[1 + i % 5], 0.55f);
            BgBlob(cx, cy, rx * 1.05f, r * 1.05f, LqMix(c[1 + i % 5], 0xFFFFFFu, 0.15f), 1.f);
        }
        break;
    }
    case BK_PLASMA: {
        const int pw = 96, ph = 60; static UINT32 px[pw * ph];
        for (int y = 0; y < ph; y++) for (int x = 0; x < pw; x++) {
            float u = x / (float)pw * 6.f, vv = y / (float)ph * 4.f;
            float s = sinf(u + t * 0.6f) + sinf(vv * 1.3f - t * 0.45f) + sinf((u + vv) * 0.7f + t * 0.3f) + sinf(sqrtf(u * u + vv * vv) * 1.2f - t * 0.5f);
            float uu = Clamp01((s + 4.f) / 8.f) * 3.f; int seg = std::min(2, (int)uu);
            unsigned col = LqMix(c[1 + seg], c[2 + seg], uu - seg);
            px[y * pw + x] = 0xFF000000u | LqDark(col, 0.65f + 0.1f * s);
        }
        if (!gBgPlasma) gDC->CreateBitmap(D2D1::SizeU(pw, ph), px, pw * 4, D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE)), &gBgPlasma);
        else gBgPlasma->CopyFromMemory(nullptr, px, pw * 4);
        if (gBgPlasma) gDC->DrawBitmap(gBgPlasma, D2D1::RectF(x0, y0, x0 + w, y0 + h), 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        break;
    }
    case BK_RAIN: {
        BgGrad(x0, y0, w, h, LqDark(c[0], 1.f), LqDark(c[1], 0.35f));
        BgBlob(x0 + w * 0.5f, y0 + h * 1.05f, w * 0.7f, h * 0.35f, c[3], 0.35f);
        int N = std::max(40, (int)(160 * std::min(1.f, sc * 1.5f)));
        for (int i = 0; i < N; i++) {
            float sp = (500.f + 400.f * LqHash(i, 2)) * sc, len = (14.f + 22.f * LqHash(i, 3)) * sc;
            float y = y0 + fmodf(LqHash(i, 1) * (h + len) + t * sp, h + len) - len, x = x0 + LqHash(i, 4) * w * 1.1f - (y - y0) * 0.12f;
            D2D1_POINT_2F p[2] = { { x, y }, { x - len * 0.12f, y + len } };
            BgLine(p, 2, BgS(LqMix(c[2], 0xFFFFFFu, 0.6f), 0.35f + 0.3f * LqHash(i, 5)), std::max(0.8f, 1.4f * sc));
        }
        break;
    }
    case BK_SNOW: {
        BgGrad(x0, y0, w, h, LqDark(c[1], 0.3f), LqDark(c[2], 0.55f));
        BgBlob(x0 + w * 0.3f, y0 + h * 0.2f, w * 0.4f, h * 0.3f, c[2], 0.25f);
        int N = std::max(50, (int)(170 * std::min(1.f, sc * 1.5f)));
        for (int i = 0; i < N; i++) {
            float dp = 0.4f + LqHash(i, 6), sp = (25.f + 35.f * dp) * sc, r = std::max(0.6f, (1.f + 2.2f * dp * LqHash(i, 3)) * sc);
            float y = y0 + fmodf(LqHash(i, 1) * h + t * sp, h + 8) - 4, x = x0 + fmodf(LqHash(i, 2) * w + sinf(t * 0.8f + i) * 14.f * sc + w * 10.f, w);
            gDC->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x, y), r, r), BgS(0xFFFFFFu, 0.45f + 0.4f * LqHash(i, 4)));
        }
        break;
    }
    case BK_FIREFLY: {
        BgGrad(x0, y0, w, h, LqDark(c[0], 1.f), LqDark(c[1], 0.45f));
        for (int i = 0; i < 46; i++) {
            float x = x0 + w * (LqHash(i, 1) + 0.06f * sinf(t * (0.3f + 0.3f * LqHash(i, 2)) + i)), y = y0 + h * (0.3f + 0.7f * LqHash(i, 3) + 0.05f * cosf(t * (0.25f + 0.3f * LqHash(i, 4)) + i * 2.f));
            float gl = 0.5f + 0.5f * sinf(t * (1.2f + LqHash(i, 5)) + i * 3.f);
            BgBlob(x, y, 14.f * sc + 2.f, 14.f * sc + 2.f, c[4] == 0 ? 0xFFE066u : LqMix(c[2], 0xFFE066u, 0.6f), 0.5f * gl);
            gDC->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x, y), std::max(0.6f, 1.6f * sc), std::max(0.6f, 1.6f * sc)), BgS(0xFFF7C2u, 0.4f + 0.6f * gl));
        }
        break;
    }
    case BK_CONFETTI: {
        BgGrad(x0, y0, w, h, LqDark(c[0], 1.f), LqDark(c[4], 0.3f));
        D2D1::Matrix3x2F keep; gDC->GetTransform(&keep);
        for (int i = 0; i < 110; i++) {
            float sp = (40.f + 50.f * LqHash(i, 2)) * sc, sz = std::max(3.f, (10.f + 10.f * LqHash(i, 3)) * sc);
            float y = y0 + fmodf(LqHash(i, 1) * h + t * sp, h + 20) - 10, x = x0 + fmodf(LqHash(i, 4) * w + sinf(t + i) * 10.f * sc + w * 5.f, w);
            gDC->SetTransform(D2D1::Matrix3x2F::Rotation(t * (60.f + 120.f * LqHash(i, 5)) + i * 40.f, D2D1::Point2F(x, y)) * keep);
            gDC->FillRectangle(D2D1::RectF(x - sz / 2, y - sz / 4, x + sz / 2, y + sz / 4), BgS(c[1 + i % 5], 0.9f));
        }
        gDC->SetTransform(keep);
        break;
    }
    }
}
// ---- loading your own picture or video
static bool BgIsVideo(const std::wstring& p) {
    size_t d = p.find_last_of(L'.'); if (d == std::wstring::npos) return false;
    std::wstring e = p.substr(d + 1); for (auto& ch : e) ch = (wchar_t)towlower(ch);
    static const wchar_t* vx[] = { L"mp4", L"m4v", L"mov", L"wmv", L"avi", L"mkv", L"webm", L"mpg", L"mpeg", L"3gp", L"ts", L"mts", L"m2ts", L"asf" };
    for (auto v : vx) if (e == v) return true;
    return false;
}
static bool BgIsMedia(const std::wstring& p) {
    if (BgIsVideo(p)) return true;
    size_t d = p.find_last_of(L'.'); if (d == std::wstring::npos) return false;
    std::wstring e = p.substr(d + 1); for (auto& ch : e) ch = (wchar_t)towlower(ch);
    static const wchar_t* ix[] = { L"png", L"jpg", L"jpeg", L"bmp", L"gif", L"webp", L"tif", L"tiff", L"heic", L"heif", L"avif", L"jxr", L"ico", L"dds" };
    for (auto v : ix) if (e == v) return true;
    return false;
}
static void VidStop(DWORD waitMs = 3000) {
    if (gVidCtx) InterlockedExchange(&gVidCtx->stop, 1);
    if (gVidTh) { WaitForSingleObject(gVidTh, waitMs); CloseHandle(gVidTh); gVidTh = nullptr; }   // a slow thread finishes on its own later
    VidCtxRelease(gVidCtx); gVidCtx = nullptr;
    InterlockedExchange(&gVidFresh, 0);
}
static void CrashThreadInit();
static DWORD WINAPI VidThread(LPVOID arg) {
    VidCtx* ctx = (VidCtx*)arg;
    CrashThreadInit(); InterlockedExchange(&gVidTid, (LONG)GetCurrentThreadId());
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IMFAttributes* at = nullptr; IMFSourceReader* rd = nullptr;
    HRESULT hr = MFCreateAttributes(&at, 1);
    if (SUCCEEDED(hr)) { at->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE); hr = MFCreateSourceReaderFromURL(ctx->path.c_str(), at, &rd); }
    SafeRelease(at);
    const DWORD VS = (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM;
    UINT32 nw = 0, nh = 0, w = 0, h = 0;
    if (SUCCEEDED(hr)) {
        rd->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE); rd->SetStreamSelection(VS, TRUE);
        IMFMediaType* nt = nullptr;
        if (SUCCEEDED(rd->GetNativeMediaType(VS, 0, &nt))) { MFGetAttributeSize(nt, MF_MT_FRAME_SIZE, &nw, &nh); nt->Release(); }
        IMFMediaType* mt = nullptr; hr = MFCreateMediaType(&mt);
        if (SUCCEEDED(hr)) {
            mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video); mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
            UINT32 tw = nw, th = nh;                                     // decode small: it gets blurred and bent anyway
            if (tw > 1280) { th = (UINT32)((unsigned long long)th * 1280 / tw); tw = 1280; }
            if (th > 1280) { tw = (UINT32)((unsigned long long)tw * 1280 / th); th = 1280; }
            tw &= ~1u; th &= ~1u;
            if (tw && th) MFSetAttributeSize(mt, MF_MT_FRAME_SIZE, tw, th);
            hr = rd->SetCurrentMediaType(VS, nullptr, mt);
            if (FAILED(hr)) { mt->DeleteItem(MF_MT_FRAME_SIZE); hr = rd->SetCurrentMediaType(VS, nullptr, mt); }
            mt->Release();
        }
        if (SUCCEEDED(hr)) { IMFMediaType* ct = nullptr; if (SUCCEEDED(rd->GetCurrentMediaType(VS, &ct))) { MFGetAttributeSize(ct, MF_MT_FRAME_SIZE, &w, &h); ct->Release(); } }
    }
    if (FAILED(hr) || !w || !h || w > 8192 || h > 8192) { if (!ctx->stop) InterlockedExchange(&gVidFail, 1); SafeRelease(rd); CoUninitialize(); VidCtxRelease(ctx); return 0; }
    std::vector<UINT32> loc((size_t)w * h);
    LARGE_INTEGER fq, base; QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&base);
    LONGLONG ts0 = 0; bool rebase = true; int frames = 0;
    while (!ctx->stop) {
        if (gVidPause) { Sleep(40); rebase = true; continue; }
        DWORD si = 0, fl = 0; LONGLONG ts = 0; IMFSample* smp = nullptr;
        hr = rd->ReadSample(VS, 0, &si, &fl, &ts, &smp);
        if (FAILED(hr)) break;
        if (fl & MF_SOURCE_READERF_ENDOFSTREAM) {                      // loop forever
            SafeRelease(smp);
            if (!frames) break;
            PROPVARIANT pv; PropVariantInit(&pv); pv.vt = VT_I8; pv.hVal.QuadPart = 0;
            rd->SetCurrentPosition(GUID_NULL, pv); PropVariantClear(&pv); rebase = true; continue;
        }
        if (fl & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
            IMFMediaType* ct = nullptr;
            if (SUCCEEDED(rd->GetCurrentMediaType(VS, &ct))) { UINT32 a = 0, b = 0; MFGetAttributeSize(ct, MF_MT_FRAME_SIZE, &a, &b); ct->Release(); if (a && b && a <= 8192 && b <= 8192) { w = a; h = b; loc.assign((size_t)w * h, 0); } }
        }
        if (!smp) continue;
        if (rebase) { QueryPerformanceCounter(&base); ts0 = ts; rebase = false; }
        for (;;) {                                                     // wait for this frame's moment
            if (ctx->stop || gVidPause) break;
            LARGE_INTEGER now; QueryPerformanceCounter(&now);
            double wait = (ts - ts0) / 1e7 - (double)(now.QuadPart - base.QuadPart) / fq.QuadPart;
            if (wait <= 0.002) break;
            if (wait > 1.0) { rebase = true; break; }
            Sleep((DWORD)std::min(15.0, wait * 1000.0));
        }
        IMFMediaBuffer* mb = nullptr;
        if (SUCCEEDED(smp->ConvertToContiguousBuffer(&mb))) {
            IMF2DBuffer* b2 = nullptr; BYTE* p0 = nullptr; LONG pitch = 0; bool ok = false;
            if (SUCCEEDED(mb->QueryInterface(__uuidof(IMF2DBuffer), (void**)&b2)) && SUCCEEDED(b2->Lock2D(&p0, &pitch))) {
                if (loc.size() == (size_t)w * h && (LONG)(w * 4) <= (pitch < 0 ? -pitch : pitch)) {
                    for (UINT32 y = 0; y < h; y++) { const UINT32* s = (const UINT32*)(p0 + (LONG_PTR)y * pitch); UINT32* dd = &loc[(size_t)y * w]; for (UINT32 x = 0; x < w; x++) dd[x] = s[x] | 0xFF000000u; }
                    ok = true;
                }
                b2->Unlock2D();
            } else {
                BYTE* p = nullptr; DWORD mx = 0, cur = 0;
                if (SUCCEEDED(mb->Lock(&p, &mx, &cur))) {
                    if (cur >= w * h * 4 && loc.size() == (size_t)w * h) { for (size_t i = 0; i < (size_t)w * h; i++) loc[i] = ((const UINT32*)p)[i] | 0xFF000000u; ok = true; }
                    mb->Unlock();
                }
            }
            SafeRelease(b2); mb->Release();
            if (ok && !ctx->stop) {
                EnterCriticalSection(&gVidCs); gVidPx = loc; gVidW = (int)w; gVidH = (int)h; LeaveCriticalSection(&gVidCs);
                InterlockedExchange(&gVidFresh, 1); frames++;
            }
        }
        smp->Release();
    }
    if (!frames && !ctx->stop) InterlockedExchange(&gVidFail, 1);
    SafeRelease(rd); CoUninitialize();
    VidCtxRelease(ctx);
    return 0;
}
static bool BgLoadPicture(const std::wstring& p) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    IWICImagingFactory* f = nullptr; IWICBitmapDecoder* dec = nullptr; IWICBitmapFrameDecode* fr = nullptr; IWICBitmapScaler* scl = nullptr; IWICFormatConverter* cv = nullptr;
    bool ok = false;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, __uuidof(IWICImagingFactory), (void**)&f)) &&
        SUCCEEDED(f->CreateDecoderFromFilename(p.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) && SUCCEEDED(dec->GetFrame(0, &fr))) {
        UINT w = 0, h = 0; fr->GetSize(&w, &h);
        IWICBitmapSource* src = fr;
        if (w > 2560 || h > 2560) {
            float k = 2560.f / std::max(w, h); UINT nw = std::max(1u, (UINT)(w * k)), nh = std::max(1u, (UINT)(h * k));
            if (SUCCEEDED(f->CreateBitmapScaler(&scl)) && SUCCEEDED(scl->Initialize(fr, nw, nh, WICBitmapInterpolationModeFant))) { src = scl; w = nw; h = nh; }
        }
        if (w && h && SUCCEEDED(f->CreateFormatConverter(&cv)) && SUCCEEDED(cv->Initialize(src, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.f, WICBitmapPaletteTypeMedianCut))) {
            std::vector<UINT32> px((size_t)w * h);
            if (SUCCEEDED(cv->CopyPixels(nullptr, w * 4, (UINT)(px.size() * 4), (BYTE*)px.data()))) {
                for (auto& v : px) v |= 0xFF000000u;                    // treat it as opaque
                gBgPx.swap(px); gBgW = (int)w; gBgH = (int)h; ok = true;
            }
        }
    }
    SafeRelease(cv); SafeRelease(scl); SafeRelease(fr); SafeRelease(dec); SafeRelease(f);
    return ok;
}
// Use a picture or video as the backdrop. quiet: no toasts (loading the saved one at startup).
static bool BgSetFile(const std::wstring& p, bool quiet) {
    bool vid = BgIsVideo(p), ok = false;
    VidStop();
    if (!vid && BgLoadPicture(p)) { gBgKind = 1; gBgNew = true; SafeRelease(gBgBmp); ok = true; }
    else {
        static bool mf = false;
        if (!mf) mf = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET));
        if (mf) {
            if (!gVidCsOk) { InitializeCriticalSection(&gVidCs); gVidCsOk = true; }
            InterlockedExchange(&gVidFail, 0); InterlockedExchange(&gVidPause, 0);
            VidCtx* c = new VidCtx(); c->path = p; c->stop = 0; c->refs = 2;
            gVidTh = CreateThread(nullptr, 0, VidThread, c, 0, nullptr);
            if (gVidTh) { gVidCtx = c; gBgKind = 2; ok = true; SafeRelease(gBgBmp); gBgPx.clear(); }
            else delete c;
        }
    }
    if (!ok) { if (!quiet) ShowToast(L"BACKDROP", L"Can't open that file", -1.f); return false; }
    gBgFile = p; gBgSel = 0; BgListAdd(p);
    if (!quiet) {
        gGlass = true; gGlassBlur = 3; ApplyBackdrop();
        size_t s = p.find_last_of(L"\\/"); ShowToast(vid ? L"LIVE BACKDROP" : L"BACKDROP", s == std::wstring::npos ? p : p.substr(s + 1), -1.f);
    }
    SaveIni(); Kick();
    return true;
}
static void BgClearFile() {
    VidStop(); gBgKind = 0; gBgPx.clear(); SafeRelease(gBgBmp); gBgFile.clear();
    if (gBgSel == 0) gBgSel = 1;
    SaveIni(); Kick();
}
static void BgPickFile() {                                              // pick one or many: they all join your backdrops, the first one is used
    static wchar_t buf[32768]; buf[0] = 0;
    OPENFILENAMEW of; memset(&of, 0, sizeof of); of.lStructSize = sizeof of; of.hwndOwner = hWnd;
    of.lpstrFilter = L"Pictures and videos\0*.png;*.jpg;*.jpeg;*.bmp;*.gif;*.webp;*.tif;*.tiff;*.heic;*.heif;*.avif;*.mp4;*.m4v;*.mov;*.wmv;*.avi;*.mkv;*.webm;*.mpg;*.mpeg\0"
                     L"Videos\0*.mp4;*.m4v;*.mov;*.wmv;*.avi;*.mkv;*.webm;*.mpg;*.mpeg\0Pictures\0*.png;*.jpg;*.jpeg;*.bmp;*.gif;*.webp;*.tif;*.tiff;*.heic;*.heif;*.avif\0All files\0*.*\0";
    of.lpstrFile = buf; of.nMaxFile = 32768; of.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_ALLOWMULTISELECT | OFN_EXPLORER;
    if (!GetOpenFileNameW(&of)) return;
    std::vector<std::wstring> files; std::wstring dir = buf; const wchar_t* q = buf + dir.size() + 1;
    if (!*q) files.push_back(dir);                                      // just one file: the whole path
    else for (; *q; q += wcslen(q) + 1) files.push_back(dir + L"\\" + q);
    for (size_t i = files.size(); i-- > 1;) if (BgIsMedia(files[i])) BgListAdd(files[i]);
    if (!files.empty()) BgSetFile(files[0], false);
    if (files.size() > 1) ShowToast(L"BACKDROPS", std::to_wstring(files.size()) + L" added", -1.f);
}
static void BgCustomRemove(int i) {
    if (i < 0 || i >= (int)gBgFiles.size()) return;
    std::wstring p = gBgFiles[i];
    if (gBgSel == 0 && _wcsicmp(p.c_str(), gBgFile.c_str()) == 0) BgClearFile();
    gBgFiles.erase(gBgFiles.begin() + i);
    SaveIni(); Kick();
}
// Gets the newest picture/video frame onto the GPU.
static void BgSync() {
    if (gBgNeedLoad) { gBgNeedLoad = false; if (!gBgFile.empty()) BgSetFile(gBgFile, true); }
    if (gBgSel == 0 && gBgKind == 0) gBgSel = 1;                        // always something behind the glass
    if (gBgKind == 2) {
        if (gVidFail) { InterlockedExchange(&gVidFail, 0); VidStop(); gBgKind = 0; ShowToast(L"BACKDROP", L"Can't play that video", -1.f); if (gBgSel == 0) gBgSel = 1; return; }
        if (gVidFresh && gVidCsOk) {
            EnterCriticalSection(&gVidCs);
            if (!gBgBmp || gBgW != gVidW || gBgH != gVidH) {
                SafeRelease(gBgBmp); gBgW = gVidW; gBgH = gVidH;
                gDC->CreateBitmap(D2D1::SizeU(gBgW, gBgH), gVidPx.data(), (UINT32)gBgW * 4,
                    D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE)), &gBgBmp);
            } else gBgBmp->CopyFromMemory(nullptr, gVidPx.data(), (UINT32)gBgW * 4);
            LeaveCriticalSection(&gVidCs);
            InterlockedExchange(&gVidFresh, 0);
        }
    } else if (gBgKind == 1 && (gBgNew || !gBgBmp) && !gBgPx.empty()) {
        SafeRelease(gBgBmp);
        gDC->CreateBitmap(D2D1::SizeU(gBgW, gBgH), gBgPx.data(), (UINT32)gBgW * 4,
            D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE)), &gBgBmp);
        gBgNew = false;
    }
}
// ================================================================== glass panels
// With a backdrop, every card and bar is a slab of liquid glass over it: the backdrop behind is blurred,
// bent hard at the rim with the same curve as OverShifted's LiquidGlass (f(x) = 1 - b(ce)^(-dx-a)),
// with fine grain, a light top-left rim and a darker bottom-right one, a soft shadow and a rim light from the mouse.
static ID2D1Bitmap1 *gGlBack = nullptr, *gGlMap = nullptr, *gGlNoise = nullptr;
static ID2D1Effect *gGlBlur = nullptr, *gGlDisp = nullptr, *gGlSat = nullptr, *gGlGain = nullptr, *gGlArith = nullptr;
static ID2D1BitmapBrush1* gGlNoiseBr = nullptr; static ID2D1ImageBrush* gGlBr = nullptr; static ID2D1RadialGradientBrush* gGlRim = nullptr;
static ID2D1LinearGradientBrush *gGlSpec = nullptr, *gGlSheen = nullptr, *gGlDepth = nullptr, *gGlShine = nullptr;
static void* gGlOwner = nullptr;
struct GlPane { float x, y, w, h, r, k; };
static ID2D1Bitmap1* gGlMapFull = nullptr; static bool gGlMapDirty = true;
static std::vector<GlPane> gGlPanes, gGlPrev; static unsigned long long gGlKey = 1; static int gGlMW = 0, gGlMH = 0; static std::vector<UINT32> gGlMapPx;
static const float GL_CELL = 2.f, GL_MAXOFF = 140.f;
static void GlFree() {
    SafeRelease(gGlBack); SafeRelease(gGlMap); SafeRelease(gGlMapFull); gGlMapDirty = true; SafeRelease(gGlNoise); SafeRelease(gGlBlur); SafeRelease(gGlDisp); SafeRelease(gGlSat); SafeRelease(gGlGain); SafeRelease(gGlArith);
    SafeRelease(gGlNoiseBr); SafeRelease(gGlBr); SafeRelease(gGlRim); SafeRelease(gGlSpec); SafeRelease(gGlSheen); SafeRelease(gGlDepth); SafeRelease(gGlShine); gGlOwner = nullptr; gGlKey = 1; gGlMW = gGlMH = 0;
}
static bool GlassFx() { return BdActive(); }                            // glass panels bend the backdrop, so they need one
static const GUID kGlBlur = { 0x1feb6d69, 0x2fe6, 0x4ac9, { 0x8c, 0x58, 0x1d, 0x7f, 0x93, 0xe7, 0xa6, 0xa5 } };
static const GUID kGlDisp = { 0xedc48364, 0x0417, 0x4111, { 0x94, 0x50, 0x43, 0x84, 0x5f, 0xa9, 0xf8, 0x90 } };
static const GUID kGlColor = { 0x921f03d6, 0x641c, 0x47df, { 0x85, 0x2d, 0xb4, 0xbb, 0x61, 0x53, 0xae, 0x11 } };
static const GUID kGlArithG = { 0xfc151437, 0x049a, 0x4784, { 0xa2, 0x4a, 0xf1, 0xc4, 0xda, 0xf2, 0x09, 0x87 } };
// Blur sigma (DIPs), tint and grain for each glass look.
static void GlLook(float& sigma, unsigned& tint, float& tintA, float& grain) {
    float fr = gGlassFrost / 50.f;                                       // Frost slider scales the blur (25 = the look's own)
    switch (gGlassLook) {
    case 0: sigma = 0.6f * fr; tint = 0xFFFFFFu; tintA = 0.f; grain = 0.f; break;              // clear: like the cursor lens, no frost, no grain
    default: sigma = 7.f * fr; tint = 0xFFFFFFu; tintA = 0.07f; grain = 1.f; break;            // regular
    case 2: sigma = 14.f * fr; tint = 0x0A0A10u; tintA = 0.42f; grain = 0.8f; break;           // thick
    case 3: { sigma = 9.f * fr; unsigned tc = (unsigned)gGlassTint; tint = tc & 0xFFFFFFu; tintA = 0.18f + 0.3f * ((tc >> 24) / 255.f); grain = 1.f; break; }   // tinted
    }
}
static bool GlMake(D2D1_SIZE_U ps, float dpx) {
    if (gGlOwner != RtTok(gDC)) {
        GlFree(); gGlOwner = RtTok(gDC);
        if (FAILED(gDC->CreateEffect(kGlBlur, &gGlBlur))) { GlFree(); gGlOwner = RtTok(gDC); return false; }
        gGlBlur->SetValue(2, (UINT32)1);                                 // hard edges: no dark halo at the window edge
        if (SUCCEEDED(gDC->CreateEffect(kGlColor, &gGlSat))) {          // glass makes colours a touch richer and brighter
            float s2 = 1.18f, lr = 0.2126f, lg = 0.7152f, lb = 0.0722f, b0 = 0.025f;
            gGlSat->SetValue(0, D2D1::Matrix5x4F(lr * (1 - s2) + s2, lr * (1 - s2), lr * (1 - s2), 0, lg * (1 - s2), lg * (1 - s2) + s2, lg * (1 - s2), 0,
                                                 lb * (1 - s2), lb * (1 - s2), lb * (1 - s2) + s2, 0, 0, 0, 0, 1, b0, b0, b0, 0));
            gGlSat->SetInputEffect(0, gGlBlur);
        }
        if (SUCCEEDED(gDC->CreateEffect(kGlDisp, &gGlDisp))) {
            gGlDisp->SetValue(1, (UINT32)0); gGlDisp->SetValue(2, (UINT32)1);   // x from red, y from green
            if (gGlSat) gGlDisp->SetInputEffect(0, gGlSat); else gGlDisp->SetInputEffect(0, gGlBlur);
            if (SUCCEEDED(gDC->CreateEffect(kGlColor, &gGlGain)) && SUCCEEDED(gDC->CreateEffect(kGlArithG, &gGlArith))) {
                gGlGain->SetValue(0, D2D1::Matrix5x4F(0, 0, 0, 0,  0, 0, 0, 0,  1, 1, 1, 0,  0, 0, 0, 0,  0, 0, 0, 1));
                gGlArith->SetValue(0, D2D1::Vector4F(2.f * 0.3f, 1.f - 0.3f, 0.f, 0.f)); gGlArith->SetValue(1, (BOOL)TRUE);
                gGlArith->SetInputEffect(0, gGlDisp); gGlArith->SetInputEffect(1, gGlGain);
            } else { SafeRelease(gGlGain); SafeRelease(gGlArith); }
        }
        const int N = 128; std::vector<UINT32> np((size_t)N * N);       // grain tile
        for (int i = 0; i < N * N; i++) {
            float v = LqHash(i, 77) * 2.f - 1.f; UINT32 a = (UINT32)lroundf(fabsf(v) * 0.09f * 255.f);
            np[i] = (a << 24) | (v > 0 ? (a << 16) | (a << 8) | a : 0u);
        }
        gDC->CreateBitmap(D2D1::SizeU(N, N), np.data(), N * 4, D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dpx, dpx), &gGlNoise);
        if (gGlNoise) gDC->CreateBitmapBrush(gGlNoise, D2D1::BitmapBrushProperties1(D2D1_EXTEND_MODE_WRAP, D2D1_EXTEND_MODE_WRAP, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR), &gGlNoiseBr);
        ID2D1GradientStopCollection* gs = nullptr;
        D2D1_GRADIENT_STOP st[2] = { { 0.f, D2D1::ColorF(1, 1, 1, 1) }, { 1.f, D2D1::ColorF(1, 1, 1, 0) } };
        if (SUCCEEDED(gDC->CreateGradientStopCollection(st, 2, &gs))) { gDC->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(0, 0), 200.f, 200.f), gs, &gGlRim); gs->Release(); }
        // Liquid glass edge light: bright where light enters (top left), softer where it leaves (bottom right)
        D2D1_GRADIENT_STOP sp[4] = { { 0.f, D2D1::ColorF(1, 1, 1, 0.75f) }, { 0.3f, D2D1::ColorF(1, 1, 1, 0.07f) }, { 0.7f, D2D1::ColorF(1, 1, 1, 0.05f) }, { 1.f, D2D1::ColorF(1, 1, 1, 0.38f) } };
        if (SUCCEEDED(gDC->CreateGradientStopCollection(sp, 4, &gs))) { gDC->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(1, 1)), gs, &gGlSpec); gs->Release(); }
        D2D1_GRADIENT_STOP sh2[2] = { { 0.f, D2D1::ColorF(1, 1, 1, 1) }, { 1.f, D2D1::ColorF(1, 1, 1, 0) } };   // sheen across the top
        if (SUCCEEDED(gDC->CreateGradientStopCollection(sh2, 2, &gs))) { gDC->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(0, 1)), gs, &gGlSheen); gs->Release(); }
        D2D1_GRADIENT_STOP dp2[2] = { { 0.f, D2D1::ColorF(0, 0, 0, 0) }, { 1.f, D2D1::ColorF(0, 0, 0, 1) } };   // thickness: a little shade at the bottom
        if (SUCCEEDED(gDC->CreateGradientStopCollection(dp2, 2, &gs))) { gDC->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(0, 1)), gs, &gGlDepth); gs->Release(); }
        D2D1_GRADIENT_STOP sw3[3] = { { 0.f, D2D1::ColorF(1, 1, 1, 0) }, { 0.5f, D2D1::ColorF(1, 1, 1, 0.16f) }, { 1.f, D2D1::ColorF(1, 1, 1, 0) } };   // hover light sweep
        if (SUCCEEDED(gDC->CreateGradientStopCollection(sw3, 3, &gs))) { gDC->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(1, 0)), gs, &gGlShine); gs->Release(); }
    }
    if (!gGlBlur) return false;
    if (!gGlBack || gGlBack->GetPixelSize().width != ps.width || gGlBack->GetPixelSize().height != ps.height) {
        SafeRelease(gGlBack); SafeRelease(gGlBr); SafeRelease(gGlMapFull); gGlMapDirty = true;
        gDC->CreateBitmap(ps, nullptr, 0, D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dpx, dpx), &gGlBack);
        // the bend map at the same size as the backdrop copy, so the two line up pixel for pixel
        gDC->CreateBitmap(ps, nullptr, 0, D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dpx, dpx), &gGlMapFull);
    }
    return gGlBack != nullptr;
}
// The lens map: how far each spot of each pane bends what's behind it (rebuilt only when the panes move).
static void GlBuildMap(float ww, float wh) {
    int mw = std::max(8, (int)ceilf(ww / GL_CELL)), mh = std::max(8, (int)ceilf(wh / GL_CELL));
    unsigned long long key = 1469598103934665603ULL ^ (unsigned long long)(mw * 7919 + mh) ^ (unsigned long long)gGlassRefr * 1000003ULL;
    for (auto& p : gGlPrev) { float v[6] = { p.x, p.y, p.w, p.h, p.r, p.k * 50.f }; for (float f : v) { key ^= (unsigned long long)(long long)lroundf(f * 2.f); key *= 1099511628211ULL; } }
    if (key == gGlKey && gGlMap) return;
    gGlKey = key; gGlMapDirty = true;
    if (mw != gGlMW || mh != gGlMH) { gGlMW = mw; gGlMH = mh; SafeRelease(gGlMap); }
    gGlMapPx.assign((size_t)mw * mh, 0xFF808080u);
    const float A = 0.7f, Bc = 2.3f, D = 6.9f, lnCE = logf(5.2f * 2.718281828459045f);
    for (auto& p : gGlPrev) {
        const float fp = p.k;                                           // panels and controls have their own refraction
        float Rn = std::max(18.f, std::min(110.f, std::min(p.w, p.h) * 0.5f)), band = Rn * std::min(0.6f, 0.32f + 0.07f * std::max(0.f, fp - 1.f));   // stronger glass bends a wider rim
        int i0 = std::max(0, (int)floorf(p.x / GL_CELL)), i1 = std::min(mw - 1, (int)ceilf((p.x + p.w) / GL_CELL));
        int j0 = std::max(0, (int)floorf(p.y / GL_CELL)), j1 = std::min(mh - 1, (int)ceilf((p.y + p.h) / GL_CELL));
        float cx = p.x + p.w / 2, cy = p.y + p.h / 2, r = std::min(p.r, std::min(p.w, p.h) / 2), hx = p.w / 2 - r, hy = p.h / 2 - r;
        for (int j = j0; j <= j1; j++) for (int i = i0; i <= i1; i++) {
            float px = (i + 0.5f) * GL_CELL - cx, py = (j + 0.5f) * GL_CELL - cy;
            float qx = fabsf(px) - hx, qy = fabsf(py) - hy, sx = px < 0 ? -1.f : 1.f, sy = py < 0 ? -1.f : 1.f;
            float ox = std::max(qx, 0.f), oy = std::max(qy, 0.f), ol = sqrtf(ox * ox + oy * oy);
            float sdf = ol + std::min(std::max(qx, qy), 0.f) - r;
            if (sdf > 0.f) continue;
            size_t k = (size_t)j * mw + i;
            float dist = -sdf;
            if (dist >= band) { gGlMapPx[k] = 0xFF808080u; continue; }        // later panes cover earlier ones
            float nx, ny;
            if (qx > 0 && qy > 0) { nx = ox / ol * sx; ny = oy / ol * sy; } else if (qx > qy) { nx = sx; ny = 0.f; } else { nx = 0.f; ny = sy; }
            float f = 1.f - Bc * expf((-D * (dist / Rn) - A) * lnCE);
            float s = powf(std::max(1e-3f, f), fp), off = std::min(GL_MAXOFF, (1.f - s) * Rn);
            float dx = -nx * off, dy = -ny * off;                       // look further inside: the rim stretches what's behind
            UINT32 rr = (UINT32)std::max(0L, std::min(255L, lroundf(127.5f + dx / (2.f * GL_MAXOFF) * 255.f)));
            UINT32 gg = (UINT32)std::max(0L, std::min(255L, lroundf(127.5f + dy / (2.f * GL_MAXOFF) * 255.f)));
            float gt = Clamp01((dist / Rn - 0.10f) / (0.f - 0.10f)), gsm = gt * gt * (3.f - 2.f * gt);
            UINT32 bb = (UINT32)std::max(0L, std::min(255L, lroundf((0.5f + 0.5f * sinf(atan2f(-ny, nx) - 0.5f) * gsm) * 255.f)));   // the lens's angled glow
            gGlMapPx[k] = 0xFF000000u | (rr << 16) | (gg << 8) | bb;
        }
    }
    if (!gGlMap) gDC->CreateBitmap(D2D1::SizeU(mw, mh), gGlMapPx.data(), (UINT32)mw * 4,
        D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.f / GL_CELL, 96.f / GL_CELL), &gGlMap);
    else gGlMap->CopyFromMemory(nullptr, gGlMapPx.data(), (UINT32)mw * 4);
}
// After the backdrop is in gGlBack: blur it, bend it, and make the brush panes fill with.
static bool GlPrepare(float ww, float wh) {
    GlBuildMap(ww, wh);
    // The map is built at one cell per 2 DIPs. An effect input's own DPI isn't applied, so feeding it in
    // directly made it cover only the top-left quarter of the window, and everything outside that got a
    // fixed shift: the "glass bar that just sits". It is drawn up to full size first (by DIP rectangle).
    if (gGlMap && gGlMapFull && gGlMapDirty) {
        ID2D1Image* cur = nullptr; gDC->GetTarget(&cur);
        gDC->SetTarget(gGlMapFull);
        gDC->Clear(D2D1::ColorF(0.5f, 0.5f, 0.5f, 1.f));
        gDC->DrawBitmap(gGlMap, D2D1::RectF(0, 0, gGlMW * GL_CELL, gGlMH * GL_CELL), 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        gDC->SetTarget(cur); SafeRelease(cur);
        gGlMapDirty = false;
    }
    gGlPrev.swap(gGlPanes); gGlPanes.clear();
    float sigma; unsigned tint; float ta, gr; GlLook(sigma, tint, ta, gr);
    gGlBlur->SetInput(0, gGlBack);
    gGlBlur->SetValue(0, std::max(0.01f, sigma));
    ID2D1Effect* last = gGlSat ? gGlSat : gGlBlur;
    if (gGlDisp && gGlMapFull) { gGlDisp->SetInput(1, gGlMapFull); gGlDisp->SetValue(0, 2.f * GL_MAXOFF); last = gGlDisp; if (gGlArith && gGlGain) { gGlGain->SetInput(0, gGlMapFull); last = gGlArith; } }
    ID2D1Image* out = nullptr; last->GetOutput(&out);
    if (!out) return false;
    if (!gGlBr) gDC->CreateImageBrush(out, D2D1::ImageBrushProperties(D2D1::RectF(0, 0, ww, wh), D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP, D2D1_INTERPOLATION_MODE_LINEAR), &gGlBr);
    if (gGlBr) { gGlBr->SetImage(out); D2D1_RECT_F sr = D2D1::RectF(0, 0, ww, wh); gGlBr->SetSourceRectangle(&sr); }
    out->Release();
    return gGlBr != nullptr;
}
// Fills a rounded rect with liquid glass. Returns false when glass panels are off (caller draws its normal fill).
static bool GlassPanel(float x, float y, float w, float h, float r, bool shadow, int refr) {
    if (!GlassFx() || !gGlBr || !gGlFrame || !gDC || C->rt != (ID2D1RenderTarget*)gDC || w <= 2 || h <= 2) return false;
    D2D1::Matrix3x2F T; C->rt->GetTransform(&T);
    // Square panes are the window's own chrome (header, sidebar, preview strip). They join edge to edge,
    // so they get no bent rim: that is what drew dark bands where they meet. Rounded cards keep the lens rim.
    if (r > 0.01f && gA > 0.05f) gGlPanes.push_back({ x * T._11 + T._31, y * T._22 + T._32, w * T._11, h * T._22, r * T._11, (refr < 0 ? gGlassRefr : refr) / 100.f });
    D2D1::Matrix3x2F inv = T; if (!inv.Invert()) return false;
    if (shadow) for (int i = 4; i >= 1; --i) FillRR(x - i * 1.5f, y - i * 1.5f + 5, w + i * 3.f, h + i * 3.f, r + i * 1.5f, D2D1::ColorF(0, 0, 0, 0.045f * gA));
    gGlBr->SetTransform(inv); gGlBr->SetOpacity(Clamp01(gA));
    if (r <= 0.01f) C->rt->FillRectangle(Rc(x, y, w, h), gGlBr);
    else C->rt->FillRoundedRectangle(D2D1::RoundedRect(Rc(x, y, w, h), r, r), gGlBr);
    float sigma; unsigned tint; float ta, gr; GlLook(sigma, tint, ta, gr);
    FillRR(x, y, w, h, r, D2D1::ColorF(((tint >> 16) & 255) / 255.f, ((tint >> 8) & 255) / 255.f, (tint & 255) / 255.f, ta * gA));
    float wash = 0.5f * (1.f - gGlassPanel / 100.f);                      // keeps text readable over bright backdrops
    if (wash > 0.01f) FillRR(x, y, w, h, r, D2D1::ColorF(0.03f, 0.03f, 0.04f, wash * gA));
    if (gGlNoiseBr && gGlassGrain > 0) {
        gGlNoiseBr->SetTransform(inv); gGlNoiseBr->SetOpacity(Clamp01(gr * gGlassGrain / 90.f * gA));
        bool hp = LensHolePush();
        if (r <= 0.01f) C->rt->FillRectangle(Rc(x, y, w, h), gGlNoiseBr); else C->rt->FillRoundedRectangle(D2D1::RoundedRect(Rc(x, y, w, h), r, r), gGlNoiseBr);
        LensHolePop(hp);
    }
    if (r > 0.01f) {
        D2D1_ROUNDED_RECT shape = D2D1::RoundedRect(Rc(x, y, w, h), r, r);
        if (gGlSheen) {                                                  // sheen: the top of the slab catches more light
            float sh = std::min(h, std::max(10.f, std::min(34.f, h * 0.55f)));
            gGlSheen->SetStartPoint(D2D1::Point2F(0, y)); gGlSheen->SetEndPoint(D2D1::Point2F(0, y + sh)); gGlSheen->SetOpacity(Clamp01(0.11f * gA));
            C->rt->FillRoundedRectangle(shape, gGlSheen);
        }
        if (gGlDepth && h > 18) {                                        // thickness: a soft shade along the bottom inside edge
            float dh = std::min(18.f, h * 0.3f);
            gGlDepth->SetStartPoint(D2D1::Point2F(0, y + h - dh)); gGlDepth->SetEndPoint(D2D1::Point2F(0, y + h)); gGlDepth->SetOpacity(Clamp01(0.16f * gA));
            C->rt->FillRoundedRectangle(shape, gGlDepth);
        }
        if (gGlSpec) {                                                   // specular rim, like the lens glow
            gGlSpec->SetStartPoint(D2D1::Point2F(x, y)); gGlSpec->SetEndPoint(D2D1::Point2F(x + std::min(w, h * 2.5f + 40.f), y + h)); gGlSpec->SetOpacity(Clamp01(gA));
            float rw = h < 40 ? 1.1f : 1.5f;
            C->rt->DrawRoundedRectangle(D2D1::RoundedRect(Rc(x + rw / 2, y + rw / 2, w - rw, h - rw), std::max(0.f, r - rw / 2), std::max(0.f, r - rw / 2)), gGlSpec, rw);
        }
        if (gGlRim && gMX > -100) {                                       // the edge catches the light where the mouse is
            D2D1_POINT_2F m = inv.TransformPoint(D2D1::Point2F(gMX, gMY));
            gGlRim->SetCenter(m); gGlRim->SetRadiusX(220.f); gGlRim->SetRadiusY(220.f); gGlRim->SetOpacity(Clamp01(0.6f * gA));
            C->rt->DrawRoundedRectangle(D2D1::RoundedRect(Rc(x + 0.5f, y + 0.5f, w - 1.f, h - 1.f), r, r), gGlRim, 1.3f);
        }
    }
    return true;
}
// A band of light that sweeps across glass as the mouse arrives (t = hover 0..1), and back as it leaves.
static void GlassShine(float x, float y, float w, float h, float r, float t) {
    if (!gGlShine || t < 0.02f || t > 0.985f || !GlassUI()) return;
    float band = std::min(110.f, w * 0.35f + 30.f), bx = x - band + (w + band * 2.f) * t;
    gGlShine->SetStartPoint(D2D1::Point2F(bx - band * 0.5f, y)); gGlShine->SetEndPoint(D2D1::Point2F(bx + band * 0.5f, y + h * 0.35f));
    gGlShine->SetOpacity(Clamp01(sinf(t * 3.14159f) * 1.1f * gA));
    C->rt->FillRoundedRectangle(D2D1::RoundedRect(Rc(x, y, w, h), r, r), gGlShine);
}
// Paints the chosen backdrop as the window background.
static bool BdDraw() {
    if (!BdActive() || !BdReady()) return false;
    BgSync();
    float ww = LWd(), wh = LHt(), sh = Ease(gShowT) * Ease(gModeT);
    D2D1::Matrix3x2F keep; gDC->GetTransform(&keep);
    gDC->SetTransform(D2D1::Matrix3x2F::Identity());
    float sA = gA; gA = 1.f;
    float tt = (gAnim && gBgAnim) ? gTime : 3.f, dim = (1.f - gGlassAmt / 100.f) * 0.75f;   // See-through: how bright the backdrop shows
    ID2D1Image* back = nullptr; gDC->GetTarget(&back);
    ID2D1Bitmap1* tb = nullptr; D2D1_SIZE_U ps = { 0, 0 };
    if (back && SUCCEEDED(back->QueryInterface(__uuidof(ID2D1Bitmap1), (void**)&tb))) { ps = tb->GetPixelSize(); tb->Release(); }
    float dpx, dpy; gDC->GetDpi(&dpx, &dpy);
    if (ps.width && GlMake(ps, dpx)) {                                  // glass panels: keep the backdrop to bend it
        gDC->SetTarget(gGlBack);
        gDC->Clear(D2D1::ColorF(0, 0, 0, 1));
        BgPaint(gBgSel, 0, 0, ww, wh, tt);
        if (dim > 0.01f) gDC->FillRectangle(D2D1::RectF(0, 0, ww, wh), B(D2D1::ColorF(0, 0, 0, dim)));
        gDC->SetTarget(back);
        gDC->DrawBitmap(gGlBack, D2D1::RectF(0, 0, ww, wh), sh, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
        gGlFrame = GlPrepare(ww, wh);
    } else {
        gDC->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix(), sh), nullptr);
        gDC->PushAxisAlignedClip(D2D1::RectF(0, 0, ww, wh), D2D1_ANTIALIAS_MODE_ALIASED);
        BgPaint(gBgSel, 0, 0, ww, wh, tt);
        if (dim > 0.01f) gDC->FillRectangle(D2D1::RectF(0, 0, ww, wh), B(D2D1::ColorF(0, 0, 0, dim)));
        gDC->PopAxisAlignedClip();
        gDC->PopLayer();
    }
    SafeRelease(back);
    gA = sA;
    gDC->SetTransform(keep);
    return true;
}
// ---- the gallery: a scrolling grid of live thumbnails
static const int BGCOLS = 7;
static std::vector<int> BgVisible() {                                   // the add tile, then your own backdrops, then the built-in ones
    std::vector<int> v; v.push_back(0);
    if (gBgCat == 0) for (int i = 0; i < (int)gBgFiles.size(); i++) v.push_back(BG_CUSTOM + i);
    for (int i = 1; i < NBg(); i++) if (gBgCat == 0 || BGS[i].cat == gBgCat) v.push_back(i);
    return v;
}
static void BgGalGeom(const RF& r, float& tw, float& th, float& step) { tw = (r.w - 14 - (BGCOLS - 1) * 10.f) / BGCOLS; th = tw * 0.6f; step = th + 10.f; }
static float BgGalMax(const RF& r) {
    float tw, th, step; BgGalGeom(r, tw, th, step);
    int rows = ((int)BgVisible().size() + BGCOLS - 1) / BGCOLS;
    return std::max(0.f, rows * step - 10.f - r.h);
}
static int BgGalAt(const RF& r, float x, float y) {
    float tw, th, step; BgGalGeom(r, tw, th, step);
    float lx = x - r.x, ly = y - r.y + gBgScr;
    if (lx < 0 || y < r.y || y > r.y + r.h || lx > BGCOLS * (tw + 10.f)) return -1;
    int col = (int)(lx / (tw + 10.f)), row = (int)(ly / step);
    if (lx - col * (tw + 10.f) > tw || ly - row * step > th) return -1;
    std::vector<int> v = BgVisible(); int k = row * BGCOLS + col;
    return k >= 0 && k < (int)v.size() ? v[k] : -1;
}
static bool BgGalOnRemove(const RF& r, float x, float y) {             // over the little x of one of your tiles?
    float tw, th, step; BgGalGeom(r, tw, th, step);
    float lx = x - r.x, ly = y - r.y + gBgScr; if (lx < 0 || ly < 0) return false;
    int col = (int)(lx / (tw + 10.f)), row = (int)(ly / step);
    float cx = col * (tw + 10.f) + tw - 12, cy = row * step + 12;
    return (lx - cx) * (lx - cx) + (ly - cy) * (ly - cy) < 100.f;
}
static void BgPick(int id) {
    if (id < 0) return;
    if (id == 0) { BgPickFile(); return; }
    if (id >= BG_CUSTOM) {                                              // one of yours
        int i = id - BG_CUSTOM; if (i >= (int)gBgFiles.size()) return;
        std::wstring p = gBgFiles[i];
        if (GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) { ShowToast(L"BACKDROP", L"That file is gone, removed it", -1.f); BgCustomRemove(i); return; }
        if (!(gBgSel == 0 && _wcsicmp(p.c_str(), gBgFile.c_str()) == 0 && gBgKind != 0)) BgSetFile(p, false);
        return;
    }
    gBgSel = id;
    if (!(gGlass && gGlassBlur == 3)) { gGlass = true; gGlassBlur = 3; ApplyBackdrop(); }
    SaveIni(); Kick();
}
// The gallery used to paint every visible backdrop live, every frame (30+ full scenes): very laggy.
// Now each tile is painted once into a small picture (rounded corners and shade baked in), a few per
// frame, and only the tile under the mouse plays live.
static std::unordered_map<int, ID2D1Bitmap1*> gThumb; static void* gThumbOwner = nullptr; static float gThumbW = 0, gThumbH = 0;
static std::unordered_map<std::wstring, ID2D1Bitmap1*> gCThumb;      // your pictures, made small once (videos show a play tile)
static void BgThumbFree() { for (auto& kv : gThumb) SafeRelease(kv.second); gThumb.clear(); for (auto& kv : gCThumb) SafeRelease(kv.second); gCThumb.clear(); }
// Decodes a picture straight to tile size (cover crop), with the rounded corners and the bottom shade baked in.
static bool BgThumbDecode(const std::wstring& p, UINT pw, UINT ph, float rad, float shade, std::vector<UINT32>& out) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    IWICImagingFactory* f = nullptr; IWICBitmapDecoder* dec = nullptr; IWICBitmapFrameDecode* fr = nullptr; IWICBitmapScaler* scl = nullptr; IWICFormatConverter* cv = nullptr;
    bool ok = false;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, __uuidof(IWICImagingFactory), (void**)&f)) &&
        SUCCEEDED(f->CreateDecoderFromFilename(p.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) && SUCCEEDED(dec->GetFrame(0, &fr))) {
        UINT w = 0, h = 0; fr->GetSize(&w, &h);
        if (w && h) {
            float k = std::max(pw / (float)w, ph / (float)h);
            UINT sw = std::max(pw, (UINT)ceilf(w * k)), sh = std::max(ph, (UINT)ceilf(h * k));
            if (SUCCEEDED(f->CreateBitmapScaler(&scl)) && SUCCEEDED(scl->Initialize(fr, sw, sh, WICBitmapInterpolationModeFant)) &&
                SUCCEEDED(f->CreateFormatConverter(&cv)) && SUCCEEDED(cv->Initialize(scl, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.f, WICBitmapPaletteTypeMedianCut))) {
                out.assign((size_t)pw * ph, 0);
                WICRect rc = { (INT)((sw - pw) / 2), (INT)((sh - ph) / 2), (INT)pw, (INT)ph };
                ok = SUCCEEDED(cv->CopyPixels(&rc, pw * 4, (UINT)(out.size() * 4), (BYTE*)out.data()));
            }
        }
    }
    SafeRelease(cv); SafeRelease(scl); SafeRelease(fr); SafeRelease(dec); SafeRelease(f);
    if (!ok) return false;
    for (UINT y = 0; y < ph; y++) for (UINT x = 0; x < pw; x++) {
        float X = x + 0.5f - pw * 0.5f, Y = y + 0.5f - ph * 0.5f;
        float qx = fabsf(X) - (pw * 0.5f - rad), qy = fabsf(Y) - (ph * 0.5f - rad);
        float ox = std::max(qx, 0.f), oy = std::max(qy, 0.f), d = sqrtf(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.f) - rad;
        float a = Clamp01(0.5f - d);                                    // rounded corners (anti-aliased)
        float t = shade > 0.f ? Clamp01((y - (ph - shade)) / shade) : 0.f, m = a * (1.f - 0.65f * t);
        UINT32 c = out[(size_t)y * pw + x];
        UINT32 r = (UINT32)(((c >> 16) & 255) * m), g = (UINT32)(((c >> 8) & 255) * m), b = (UINT32)((c & 255) * m), al = (UINT32)(255.f * a + 0.5f);
        out[(size_t)y * pw + x] = (al << 24) | (r << 16) | (g << 8) | b;
    }
    return true;
}
static void BgThumbFreeFwd() { BgThumbFree(); }
static void BgThumbPrep() {
    if (!gSettings || SetPg(gSetTab) != PG_S5 || !BdReady() || !gDC) return;
    const Item* gal = nullptr; for (auto& it : IT) if (it.t == T_BGGAL) { gal = &it; break; }
    if (!gal) return;
    float tw, th, step; BgGalGeom(gal->r, tw, th, step);
    if (gThumbOwner != RtTok(gDC) || fabsf(tw - gThumbW) > 0.5f || fabsf(th - gThumbH) > 0.5f) { BgThumbFree(); gThumbOwner = RtTok(gDC); gThumbW = tw; gThumbH = th; }
    std::vector<int> v = BgVisible();
    int r0 = std::max(0, (int)(gBgScr / step) - 1), r1 = (int)((gBgScr + gal->r.h) / step) + 2;
    float dpx, dpy; gDC->GetDpi(&dpx, &dpy); float k = dpx / 96.f;
    UINT32 pw = (UINT32)std::max(8.f, ceilf(tw * k)), ph = (UINT32)std::max(8.f, ceilf(th * k));
    ID2D1Image* cur = nullptr; int made = 0;
    D2D1::Matrix3x2F keep; gDC->GetTransform(&keep);
    for (int row = r0; row <= r1 && made < 6; row++) for (int col = 0; col < BGCOLS && made < 6; col++) {
        int kk = row * BGCOLS + col; if (kk >= (int)v.size()) break;
        int id = v[kk];
        if (id >= BG_CUSTOM) {                                          // one of your pictures: decode it small, once
            int ci = id - BG_CUSTOM; if (ci >= (int)gBgFiles.size()) continue;
            const std::wstring& fp = gBgFiles[ci];
            if (gCThumb.count(fp) || BgIsVideo(fp)) continue;
            std::vector<UINT32> px; ID2D1Bitmap1* cb = nullptr;
            if (BgThumbDecode(fp, pw, ph, 9.f * k, 24.f * k, px))
                gDC->CreateBitmap(D2D1::SizeU(pw, ph), px.data(), pw * 4, D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dpx, dpx), &cb);
            gCThumb[fp] = cb; made += 3;                                // (a decode is heavier than a painted tile)
            continue;
        }
        if (id == 0 || gThumb.count(id)) continue;
        ID2D1Bitmap1* b = nullptr;
        if (FAILED(gDC->CreateBitmap(D2D1::SizeU(pw, ph), nullptr, 0, D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dpx, dpx), &b)) || !b) continue;
        if (!cur) gDC->GetTarget(&cur);
        gDC->SetTarget(b); gDC->SetTransform(D2D1::Matrix3x2F::Identity()); gDC->Clear(D2D1::ColorF(0, 0, 0, 0));
        ID2D1Factory* f = nullptr; gDC->GetFactory(&f); ID2D1RoundedRectangleGeometry* g = nullptr;
        bool lay = f && SUCCEEDED(f->CreateRoundedRectangleGeometry(D2D1::RoundedRect(Rc(0, 0, tw, th), 9, 9), &g));
        if (lay) gDC->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), g, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE), nullptr);
        float sA = gA; gA = 1.f;
        BgPaint(id, 0, 0, tw, th, 3.f);
        unsigned cc[2] = { 0x000000u, 0x000000u }; float aa[2] = { 0.f, 0.65f };
        ID2D1LinearGradientBrush* sb = BgLin(2, cc, aa, 0, th - 24, 0, th);
        if (sb) gDC->FillRectangle(Rc(0, th - 24, tw, 24), sb);
        gA = sA;
        if (lay) gDC->PopLayer();
        SafeRelease(g); SafeRelease(f);
        gThumb[id] = b; made++;
    }
    if (cur) { gDC->SetTarget(cur); cur->Release(); }
    gDC->SetTransform(keep);
    if (gThumb.size() > 320) BgThumbFree();
    if (made) Kick();                                                   // keep going until every visible tile is ready
}
static void BgTileDraw(int id, float x, float y, float w, float h, float hv, bool sel);
static void BgCustomTileDraw(int id, float x, float y, float w, float h, float hv, bool sel) {
    int ci = id - BG_CUSTOM; if (ci < 0 || ci >= (int)gBgFiles.size()) return;
    const std::wstring& fp = gBgFiles[ci];
    if (sel) GlowRR(x, y, w, h, 9, 0.9f);
    bool vid = BgIsVideo(fp), cur = gBgSel == 0 && gBgKind != 0 && _wcsicmp(fp.c_str(), gBgFile.c_str()) == 0;
    auto th = gCThumb.find(fp);
    if (cur && gBgBmp && BdReady()) {                                   // the one in use: live (a video plays here too)
        ID2D1Factory* f = nullptr; gDC->GetFactory(&f); ID2D1RoundedRectangleGeometry* g = nullptr;
        if (f && SUCCEEDED(f->CreateRoundedRectangleGeometry(D2D1::RoundedRect(Rc(x, y, w, h), 9, 9), &g))) {
            gDC->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), g, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix(), gA), nullptr);
            D2D1_SIZE_F bs = gBgBmp->GetSize(); float k = std::max(w / std::max(1.f, bs.width), h / std::max(1.f, bs.height));
            float sw = w / k, sh = h / k; D2D1_RECT_F src = D2D1::RectF((bs.width - sw) / 2, (bs.height - sh) / 2, (bs.width + sw) / 2, (bs.height + sh) / 2);
            gDC->DrawBitmap(gBgBmp, Rc(x, y, w, h), 1.f, D2D1_INTERPOLATION_MODE_LINEAR, &src);
            gDC->PopLayer(); g->Release();
        }
        SafeRelease(f);
    } else if (!vid && th != gCThumb.end() && th->second) {
        gDC->DrawBitmap(th->second, Rc(x, y, w, h), gA, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    } else {                                                            // a video (or a picture still loading): a quiet tile with a play mark
        FillRR(x, y, w, h, 9, Cc(18, 18, 24));
        if (vid) {
            float cx = x + w / 2, cy = y + h / 2 - 6, r = std::min(w, h) * 0.16f;
            StrokeRR(cx - r, cy - r, 2 * r, 2 * r, r, Cc(255, 255, 255, 0.7f), 1.4f);
            D2D1_POINT_2F a = D2D1::Point2F(cx - r * 0.3f, cy - r * 0.42f), b = D2D1::Point2F(cx + r * 0.45f, cy), c = D2D1::Point2F(cx - r * 0.3f, cy + r * 0.42f);
            C->rt->DrawLine(a, b, B(Cc(255, 255, 255, 0.85f)), 1.6f, gRound); C->rt->DrawLine(b, c, B(Cc(255, 255, 255, 0.85f)), 1.6f, gRound); C->rt->DrawLine(c, a, B(Cc(255, 255, 255, 0.85f)), 1.6f, gRound);
        }
    }
    size_t sl = fp.find_last_of(L"\\/"), dt = fp.find_last_of(L'.');
    std::wstring nm = fp.substr(sl == std::wstring::npos ? 0 : sl + 1); if (dt != std::wstring::npos && dt > sl + 1) nm = nm.substr(0, nm.size() - (fp.size() - dt));
    for (auto& ch : nm) ch = (wchar_t)towupper(ch);
    if (nm.size() > 22) nm = nm.substr(0, 21) + L"..";
    TrackedC(nm, x + 4, y + h - 17, w - 8, 15, 7.5f, 1, Cc(255, 255, 255, 0.95f), 0.8f);
    StrokeRR(x, y, w, h, 9, sel ? Cc(255, 255, 255) : Cc(255, 255, 255, 0.12f + 0.45f * hv), sel ? 2.f : 1.f);
    if (hv > 0.5f) {                                                    // remove: the little x in the corner
        D2D1::Matrix3x2F T; C->rt->GetTransform(&T);
        float mx = (gMX - T._31) / std::max(0.01f, T._11), my = (gMY - T._32) / std::max(0.01f, T._22);
        float cx = x + w - 12, cy = y + 12; bool on = (mx - cx) * (mx - cx) + (my - cy) * (my - cy) < 100.f;
        FillRR(cx - 8, cy - 8, 16, 16, 8, on ? Cc(230, 60, 60, 0.95f) : Cc(0, 0, 0, 0.6f));
        C->rt->DrawLine(D2D1::Point2F(cx - 3.2f, cy - 3.2f), D2D1::Point2F(cx + 3.2f, cy + 3.2f), B(Cc(255, 255, 255)), 1.5f, gRound);
        C->rt->DrawLine(D2D1::Point2F(cx + 3.2f, cy - 3.2f), D2D1::Point2F(cx - 3.2f, cy + 3.2f), B(Cc(255, 255, 255)), 1.5f, gRound);
    }
}
static void BgTileDraw(int id, float x, float y, float w, float h, float hv, bool sel) {
    if (id >= BG_CUSTOM) { BgCustomTileDraw(id, x, y, w, h, hv, sel); return; }
    if (sel) GlowRR(x, y, w, h, 9, 0.9f);
    auto th = gThumb.find(id);
    bool live = id == 0 || (hv > 0.5f && gAnim && gBgAnim);
    if (BdReady() && !live && th != gThumb.end() && th->second) {           // the ready-made picture: one quick draw
        gDC->DrawBitmap(th->second, Rc(x, y, w, h), gA, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    } else if (BdReady() && !live) {
        FillRR(x, y, w, h, 9, Cc(20, 20, 22));                          // still being made: a quiet placeholder for a frame or two
    } else if (BdReady()) {
        ID2D1Factory* f = nullptr; gDC->GetFactory(&f);
        ID2D1RoundedRectangleGeometry* g = nullptr;
        if (f && SUCCEEDED(f->CreateRoundedRectangleGeometry(D2D1::RoundedRect(Rc(x, y, w, h), 9, 9), &g))) {
            gDC->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), g, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix(), gA), nullptr);
            float sA = gA; gA = 1.f;
            if (id == 0) {
                gDC->FillRectangle(Rc(x, y, w, h), BgS(0x101014u, 1.f));
                for (int q = 0; q < 2; q++) gDC->FillRectangle(q ? Rc(x + w / 2 - 1, y + h / 2 - 15, 2, 20) : Rc(x + w / 2 - 10, y + h / 2 - 6, 20, 2), BgS(0xFFFFFFu, 0.85f));
            } else BgPaint(id, x, y, w, h, (gAnim && gBgAnim) ? gTime : 3.f);
            gA = sA;
            unsigned cc[2] = { 0x000000u, 0x000000u }; float aa[2] = { 0.f, 0.65f };
            ID2D1LinearGradientBrush* sb = BgLin(2, cc, aa, 0, y + h - 24, 0, y + h);
            if (sb) gDC->FillRectangle(Rc(x, y + h - 24, w, 24), sb);
            gDC->PopLayer();
            g->Release();
        }
        SafeRelease(f);
    } else FillRR(x, y, w, h, 9, Cc(20, 20, 22));
    (void)th;
    std::wstring nm = BgName(id);
    if (id == 0) nm = L"ADD YOURS";
    TrackedC(nm, x, y + h - 17, w, 15, 7.5f, 1, Cc(255, 255, 255, 0.95f), 0.8f);
    StrokeRR(x, y, w, h, 9, sel ? Cc(255, 255, 255) : Cc(255, 255, 255, 0.12f + 0.45f * hv), sel ? 2.f : 1.f);
}
static void BgGalDraw(const Item& it) {
    const RF& r = it.r;
    float tw, th, step; BgGalGeom(r, tw, th, step);
    std::vector<int> v = BgVisible();
    D2D1::Matrix3x2F T; C->rt->GetTransform(&T);
    float mx = (gMX - T._31) / std::max(0.01f, T._11), my = (gMY - T._32) / std::max(0.01f, T._22);
    gBgHover = gMX > -100 ? BgGalAt(r, mx, my) : -1;
    C->rt->PushAxisAlignedClip(Rc(r.x - 4, r.y, r.w + 8, r.h), D2D1_ANTIALIAS_MODE_ALIASED);
    int r0 = std::max(0, (int)(gBgScr / step)), r1 = (int)((gBgScr + r.h) / step) + 1;
    for (int row = r0; row <= r1; row++) for (int col = 0; col < BGCOLS; col++) {
        int k = row * BGCOLS + col; if (k >= (int)v.size()) break;
        int id = v[k]; float x = r.x + col * (tw + 10.f), y = r.y + row * step - gBgScr;
        bool hv = id == gBgHover;
        bool sel = id >= BG_CUSTOM ? (gBgSel == 0 && gBgKind != 0 && id - BG_CUSTOM < (int)gBgFiles.size() && _wcsicmp(gBgFiles[id - BG_CUSTOM].c_str(), gBgFile.c_str()) == 0)
                                   : (id != 0 && id == gBgSel);
        BgTileDraw(id, x, y - (hv ? 2.f : 0.f), tw, th, hv ? 1.f : 0.f, sel);
    }
    C->rt->PopAxisAlignedClip();
    float mxs = BgGalMax(r);
    if (mxs > 1.f) {                                                   // scroll rail
        float bh = std::max(30.f, r.h * r.h / (r.h + mxs)), f = Clamp01(gBgScr / mxs);
        FillRR(r.x + r.w - 4, r.y, 2, r.h, 1, Cc(40, 40, 40));
        FillRR(r.x + r.w - 4, r.y + f * (r.h - bh), 2, bh, 1, Cc(255, 255, 255, 0.6f));
    }
}
// ================================================================== font gallery
// Each font is shown in itself. Tiles are made from a small cache of per-font text, so the list scrolls smoothly.
static std::unordered_map<std::wstring, IDWriteTextLayout*> gFontPrev;
static void FontPrevTrim() { if (gFontPrevFull || gTextReset) { gFontPrevFull = false; for (auto& kv : gFontPrev) SafeRelease(kv.second); gFontPrev.clear(); } }
static const float FG_H = 38.f, FG_GAP = 8.f;
static int FontGalCount() { return (int)gFonts.size() + 1; }
static float FontGalMax(const RF& r) { int rows = (FontGalCount() + 1) / 2; return std::max(0.f, rows * (FG_H + FG_GAP) - FG_GAP - r.h); }
static int FontGalAt(const RF& r, float x, float y) {
    float tw = (r.w - 14.f - FG_GAP) / 2.f, lx = x - r.x, ly = y - r.y + gFontScr;
    if (lx < 0 || y < r.y || y > r.y + r.h || lx > tw * 2 + FG_GAP) return -1;
    int col = lx > tw + FG_GAP * 0.5f ? 1 : 0, row = (int)(ly / (FG_H + FG_GAP));
    if (ly - row * (FG_H + FG_GAP) > FG_H) return -1;
    int k = row * 2 + col; return k < FontGalCount() ? k : -1;
}
static IDWriteTextLayout* FontPrev(const std::wstring& fam, float w) {
    std::wstring key = fam + L"|" + std::to_wstring((int)w);
    auto it = gFontPrev.find(key); if (it != gFontPrev.end()) return it->second;
    if (gFontPrev.size() > 700) gFontPrevFull = true;                  // let go between frames (LayTrim), never mid-frame
    IDWriteTextFormat* f = nullptr; IDWriteTextLayout* l = nullptr;
    if (gDW && SUCCEEDED(gDW->CreateTextFormat(fam.c_str(), nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 15.f, L"en-us", &f)) && f) {
        f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP); f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        IDWriteInlineObject* e = nullptr; gDW->CreateEllipsisTrimmingSign(f, &e);
        DWRITE_TRIMMING tr = { DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 }; f->SetTrimming(&tr, e);
        gDW->CreateTextLayout(fam.c_str(), (UINT32)fam.size(), f, std::max(10.f, w), FG_H, &l);
        SafeRelease(e); f->Release();
    }
    gFontPrev[key] = l;
    return l;
}
static void FontPick(int k) {
    if (k < 0) return;
    gFontPick = k == 0 ? std::wstring() : gFonts[k - 1];
    FontApply(); SaveIni(); Kick();
}
static void FontGalDraw(const Item& it) {
    const RF& r = it.r;
    float tw = (r.w - 14.f - FG_GAP) / 2.f;
    D2D1::Matrix3x2F T; C->rt->GetTransform(&T);
    float mx = (gMX - T._31) / std::max(0.01f, T._11), my = (gMY - T._32) / std::max(0.01f, T._22);
    gFontHover = gMX > -100 ? FontGalAt(r, mx, my) : -1;
    int sel = 0; if (!gFontPick.empty()) for (int i = 0; i < (int)gFonts.size(); i++) if (gFonts[i] == gFontPick) { sel = i + 1; break; }
    C->rt->PushAxisAlignedClip(Rc(r.x - 6, r.y - 2, r.w + 12, r.h + 4), D2D1_ANTIALIAS_MODE_ALIASED);
    int r0 = std::max(0, (int)(gFontScr / (FG_H + FG_GAP))), r1 = (int)((gFontScr + r.h) / (FG_H + FG_GAP)) + 1;
    for (int row = r0; row <= r1; row++) for (int col = 0; col < 2; col++) {
        int k = row * 2 + col; if (k >= FontGalCount()) break;
        float x = r.x + col * (tw + FG_GAP), y = r.y + row * (FG_H + FG_GAP) - gFontScr;
        bool hv = k == gFontHover, on = k == sel;
        if (hv) y -= 1.5f;
        if (on) GlowRR(x, y, tw, FG_H, 11, 0.8f);
        Plate(x, y, tw, FG_H, 11);
        if (!GlassOn()) FillRR(x, y, tw, FG_H, 11, Cc(18, 18, 20));
        if (on) FillRR(x, y, tw, FG_H, 11, Cc(255, 255, 255, 0.16f));
        else if (hv) FillRR(x, y, tw, FG_H, 11, Cc(255, 255, 255, 0.07f));
        if (on || hv) StrokeRR(x, y, tw, FG_H, 11, Cc(255, 255, 255, on ? 0.8f : 0.3f), 1.2f);
        const std::wstring fam = k == 0 ? gFamAuto : gFonts[k - 1];
        if (k == 0) Txt(L"Automatic", x + 12, y, tw - 40, FG_H, 14, 1, Cc(255, 255, 255));
        else TxtL(FontPrev(fam, tw - 40), x + 12, y, on ? Cc(255, 255, 255) : Mix(215, 255, hv ? 1.f : 0.f));
        if (on) {                                                       // a small check mark
            float cx = x + tw - 18, cy = y + FG_H / 2;
            C->rt->DrawLine(D2D1::Point2F(cx - 5, cy), D2D1::Point2F(cx - 1.5f, cy + 3.5f), B(Cc(255, 255, 255)), 2.f, gRound);
            C->rt->DrawLine(D2D1::Point2F(cx - 1.5f, cy + 3.5f), D2D1::Point2F(cx + 5, cy - 4), B(Cc(255, 255, 255)), 2.f, gRound);
        }
    }
    C->rt->PopAxisAlignedClip();
    float mxs = FontGalMax(r);
    if (mxs > 1.f) {
        float bh = std::max(26.f, r.h * r.h / (r.h + mxs)), f = Clamp01(gFontScr / mxs);
        FillRR(r.x + r.w - 4, r.y, 3, r.h, 1.5f, Cc(255, 255, 255, 0.10f));
        FillRR(r.x + r.w - 4, r.y + f * (r.h - bh), 3, bh, 1.5f, Cc(255, 255, 255, 0.7f));
    }
}
// ================================================================== cursor lens
// Liquid glass around the mouse inside Vitality, ported from OverShifted/LiquidGlass (MIT): a squircle of
// clear glass that bends what's under it hard at the rim and adds a soft angled glow. No grain.
// The frame is drawn offscreen, the small square under the cursor is read back and shaded on the CPU.
static ID2D1Bitmap1 *gLensScene = nullptr, *gLensRead = nullptr, *gLensOut = nullptr; static void* gLensOwner = nullptr;
static float gLensA = 0.f, gLensAV = 0.f;
static std::vector<UINT32> gLensReg, gLensPx; static std::vector<float> gLensCh[3], gLensTmp;
static ID2D1PathGeometry* gLensHole = nullptr;
static void LensFree() { SafeRelease(gLensScene); SafeRelease(gLensRead); SafeRelease(gLensOut); SafeRelease(gLensHole); gLensOwner = nullptr; }
static bool LensWanted() { return gLensOn && BdActive() && gUseSwap && gDC && !gTun && gMX > -100.f && IsWindowVisible(hWnd) && !IsIconic(hWnd); }
static bool LensActive() { return gLensOn && BdActive() && gUseSwap && gDC && !gTun && gLensA > 0.004f; }
// The window's film grain is kept out of the spot under the lens, so the lens never magnifies grain.
static void LensHoleBuild() {
    SafeRelease(gLensHole);
    if (!LensActive() || gMX < -100.f || !gD2D) return;
    float hs = gLensSize * 0.5f + 0.5f, cx = gMX, cy = gMY, wd = LWd(), ht = LHt();
    if (FAILED(gD2D->CreatePathGeometry(&gLensHole))) { gLensHole = nullptr; return; }
    ID2D1GeometrySink* sk = nullptr;
    if (FAILED(gLensHole->Open(&sk))) { SafeRelease(gLensHole); return; }
    sk->SetFillMode(D2D1_FILL_MODE_ALTERNATE);                         // outer rect minus the squircle
    sk->BeginFigure(D2D1::Point2F(-4, -4), D2D1_FIGURE_BEGIN_FILLED);
    sk->AddLine(D2D1::Point2F(wd + 4, -4)); sk->AddLine(D2D1::Point2F(wd + 4, ht + 4)); sk->AddLine(D2D1::Point2F(-4, ht + 4));
    sk->EndFigure(D2D1_FIGURE_END_CLOSED);
    const int N = 96;
    for (int i = 0; i < N; i++) {                                       // |x|^3 + |y|^3 = 1
        float a = i * 6.2831853f / N, c = cosf(a), sn = sinf(a);
        float x = (c < 0 ? -1.f : 1.f) * powf(fabsf(c), 2.f / 3.f), y = (sn < 0 ? -1.f : 1.f) * powf(fabsf(sn), 2.f / 3.f);
        D2D1_POINT_2F pt = D2D1::Point2F(cx + x * hs, cy + y * hs);
        if (i == 0) sk->BeginFigure(pt, D2D1_FIGURE_BEGIN_FILLED); else sk->AddLine(pt);
    }
    sk->EndFigure(D2D1_FIGURE_END_CLOSED);
    if (FAILED(sk->Close())) { sk->Release(); SafeRelease(gLensHole); return; }
    sk->Release();
}
static bool LensHolePush() {                                            // call with the transform the grain is drawn under
    if (!gLensHole || !gDC || C->rt != (ID2D1RenderTarget*)gDC) return false;
    D2D1::Matrix3x2F T; gDC->GetTransform(&T);
    D2D1::Matrix3x2F inv = T; if (!inv.Invert()) return false;
    gDC->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), gLensHole, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, inv), nullptr);
    return true;
}
static void LensHolePop(bool pushed) { if (pushed && gDC) gDC->PopLayer(); }
static bool LensUpdate(float dt) {
    dt = std::min(dt, 0.05f);
    bool want = LensWanted();
    for (int i = 0; i < 2; i++) { float h = dt / 2; gLensAV += (220.f * ((want ? 1.f : 0.f) - gLensA) - 30.f * gLensAV) * h; gLensA += gLensAV * h; }
    if (!want && gLensA < 0.003f) { gLensA = 0.f; gLensAV = 0.f; }
    gLensA = std::min(gLensA, 1.f);
    return fabsf(gLensAV) > 0.01f || (want && gLensA < 0.997f);
}
static bool gSceneOn = false;
static ID2D1Image* LensBegin() {
    gSceneOn = false;
    if (!LensActive() && !(BdActive() && gUseSwap && gDC)) return nullptr;   // glass controls read the frame too
    if (gLensOwner != RtTok(gDC)) { LensFree(); gLensOwner = RtTok(gDC); }
    ID2D1Image* back = nullptr; gDC->GetTarget(&back);
    ID2D1Bitmap1* tb = nullptr; D2D1_SIZE_U ps = { 0, 0 };
    if (back && SUCCEEDED(back->QueryInterface(__uuidof(ID2D1Bitmap1), (void**)&tb))) { ps = tb->GetPixelSize(); tb->Release(); }
    if (!back || ps.width == 0) { SafeRelease(back); return nullptr; }
    if (!gLensScene || gLensScene->GetPixelSize().width != ps.width || gLensScene->GetPixelSize().height != ps.height) {
        SafeRelease(gLensScene);
        float dx, dy; gDC->GetDpi(&dx, &dy);
        gDC->CreateBitmap(ps, nullptr, 0, D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dx, dy), &gLensScene);
    }
    if (!gLensScene) { SafeRelease(back); return nullptr; }
    gDC->SetTarget(gLensScene);
    gSceneOn = true;
    return back;
}
// ---- the shader, on the CPU (same maths and default look as the original's showcase)
struct LgParams { float power, a, b, c, d, fPower, noise, glowW, glowBias, glowE0, glowE1; };
static void LgBoxBlur(std::vector<float>& ch, std::vector<float>& tmp, int w, int h, int r) {
    if (r <= 0) return;
    float inv = 1.f / (2 * r + 1);
    for (int y = 0; y < h; y++) {
        const float* s = &ch[(size_t)y * w]; float* d = &tmp[(size_t)y * w];
        float acc = s[0] * (r + 1); for (int i = 1; i <= r; i++) acc += s[std::min(i, w - 1)];
        for (int x = 0; x < w; x++) { d[x] = acc * inv; acc += s[std::min(x + r + 1, w - 1)] - s[std::max(x - r, 0)]; }
    }
    for (int x = 0; x < w; x++) {
        float acc = tmp[x] * (r + 1); for (int i = 1; i <= r; i++) acc += tmp[(size_t)std::min(i, h - 1) * w + x];
        for (int y = 0; y < h; y++) { ch[(size_t)y * w + x] = acc * inv; acc += tmp[(size_t)std::min(y + r + 1, h - 1) * w + x] - tmp[(size_t)std::max(y - r, 0) * w + x]; }
    }
}
static float LgSdSuper(float px, float py, float n) {                  // signed distance to |x|^n + |y|^n = 1 (approx.)
    float ax = fabsf(px), ay = fabsf(py), num, den;
    if (n == 3.f) { num = ax * ax * ax + ay * ay * ay - 1.f; den = 3.f * sqrtf(ax * ax * ax * ax + ay * ay * ay * ay) + 0.00001f; }
    else { num = powf(ax, n) + powf(ay, n) - 1.f; den = n * sqrtf(powf(ax, 2.f * n - 2.f) + powf(ay, 2.f * n - 2.f)) + 0.00001f; }
    return num / den;
}
static void LgRender(int rw, int rh, float lcx, float lcy, float hs, float sigma, const LgParams& P, int sx0, int sy0, int ow, int oh, float ox0, float oy0) {
    size_t n = (size_t)rw * rh;
    gLensTmp.resize(n);
    for (int k = 0; k < 3; k++) { gLensCh[k].resize(n); for (size_t i = 0; i < n; i++) gLensCh[k][i] = ((gLensReg[i] >> (k * 8)) & 255) / 255.f; }
    if (sigma > 0.3f) {                                                 // three box passes ~ a gaussian blur
        int r = std::max(1, (int)((sqrtf(12.f * sigma * sigma / 3.f + 1.f) - 1.f) / 2.f + 0.5f));
        for (int k = 0; k < 3; k++) for (int p = 0; p < 3; p++) LgBoxBlur(gLensCh[k], gLensTmp, rw, rh, r);
    }
    gLensPx.assign((size_t)ow * oh, 0u);
    // How much the glass shrinks the view, by distance from the rim: f(x) = 1 - b (ce)^(-dx-a), raised to the
    // refraction power. Kept in a table so the per-pixel work is just a lookup.
    static float lut[1025]; static float lutKey[6] = { -1.f, 0, 0, 0, 0, 0 };
    const float LUT_MAX = 1.5f;
    if (lutKey[0] != P.fPower || lutKey[1] != P.a || lutKey[2] != P.b || lutKey[3] != P.c || lutKey[4] != P.d) {
        const float lnCE = logf(P.c * 2.718281828459045f);
        for (int k = 0; k <= 1024; k++) {
            float dist = k * LUT_MAX / 1024.f, f = 1.f - P.b * expf((-P.d * dist - P.a) * lnCE);
            lut[k] = powf(std::max(1e-4f, f), P.fPower);
        }
        lutKey[0] = P.fPower; lutKey[1] = P.a; lutKey[2] = P.b; lutKey[3] = P.c; lutKey[4] = P.d;
    }
    auto shrink = [&](float dist) {
        if (dist >= LUT_MAX) return lut[1024];
        float u = dist * (1024.f / LUT_MAX); int k = (int)u; float t = u - k;
        return lut[k] + (lut[k + 1] - lut[k]) * t;
    };
    auto mapTo = [&](float X, float Y, float& sx, float& sy) {          // where this spot of the glass looks
        float px = (X - lcx) / hs, py = (Y - lcy) / hs;
        float s = shrink(std::max(0.f, -LgSdSuper(px, py, P.power)));
        sx = lcx + px * s * hs - 0.5f; sy = lcy + py * s * hs - 0.5f;
    };
    auto fetch = [&](float sx, float sy, float* acc) {                  // bilinear read of the scene
        int x0 = (int)floorf(sx), y0 = (int)floorf(sy); float fx = sx - x0, fy = sy - y0;
        int xa = std::max(0, std::min(rw - 1, x0)), xb = std::max(0, std::min(rw - 1, x0 + 1)), ya = std::max(0, std::min(rh - 1, y0)), yb = std::max(0, std::min(rh - 1, y0 + 1));
        size_t i00 = (size_t)ya * rw + xa, i10 = (size_t)ya * rw + xb, i01 = (size_t)yb * rw + xa, i11 = (size_t)yb * rw + xb;
        float w00 = (1 - fx) * (1 - fy), w10 = fx * (1 - fy), w01 = (1 - fx) * fy, w11 = fx * fy;
        for (int k = 0; k < 3; k++) { const float* c = gLensCh[k].data(); acc[k] += c[i00] * w00 + c[i10] * w10 + c[i01] * w01 + c[i11] * w11; }
    };
    for (int j = 0; j < oh; j++) for (int i = 0; i < ow; i++) {
        float X = ox0 + i + 0.5f, Y = oy0 + j + 0.5f, px = (X - lcx) / hs, py = (Y - lcy) / hs;
        float dd = LgSdSuper(px, py, P.power);
        float alpha = Clamp01(0.5f - dd * hs);                          // antialiased squircle edge
        if (alpha <= 0.f) continue;
        float dist = std::max(0.f, -dd);
        float acc[3] = { 0.f, 0.f, 0.f };
        float sx, sy; mapTo(X, Y, sx, sy);
        // The rim squeezes a lot of the scene into a few pixels, mostly across the rim. One sample per pixel
        // there sparkles like grain, so rim pixels average several samples spread across the rim (the middle
        // stays a sharp 1:1 copy).
        float s0 = shrink(dist);
        if (dist < 0.4f && s0 < 0.999f) {
            float nx = px * fabsf(px), ny = py * fabsf(py), nl = sqrtf(nx * nx + ny * ny);   // squircle normal
            if (nl > 1e-6f) { nx /= nl; ny /= nl; } else { nx = 1.f; ny = 0.f; }
            float ax, ay, bx, by; mapTo(X + nx, Y + ny, ax, ay); mapTo(X - ny, Y + nx, bx, by);
            float fu = sqrtf((ax - sx) * (ax - sx) + (ay - sy) * (ay - sy)), fv = sqrtf((bx - sx) * (bx - sx) + (by - sy) * (by - sy));
            int nu = fu > 1.15f ? std::min(12, (int)ceilf(fu * 1.5f)) : 1, nv = fv > 1.15f ? std::min(4, (int)ceilf(fv * 1.5f)) : 1;
            if (nu * nv > 1) {
                for (int b = 0; b < nv; b++) for (int a = 0; a < nu; a++) {
                    float tu = (a + 0.5f) / nu - 0.5f, tv = (b + 0.5f) / nv - 0.5f, qx, qy;
                    mapTo(X + nx * tu - ny * tv, Y + ny * tu + nx * tv, qx, qy); fetch(qx, qy, acc);
                }
                float inv = 1.f / (nu * nv); acc[0] *= inv; acc[1] *= inv; acc[2] *= inv;
            } else fetch(sx, sy, acc);
        } else fetch(sx, sy, acc);
        float t = Clamp01((dist - P.glowE0) / (P.glowE1 - P.glowE0)), sm = t * t * (3.f - 2.f * t);
        float mul = sinf(atan2f(-py, px) - 0.5f) * P.glowW * sm + 1.f + P.glowBias;   // texture space has y up
        UINT32 o = (UINT32)lroundf(alpha * 255.f) << 24;
        for (int k = 0; k < 3; k++) o |= (UINT32)lroundf(Clamp01(acc[k] * mul) * alpha * 255.f) << (k * 8);
        gLensPx[(size_t)j * ow + i] = o;
    }
    (void)sx0; (void)sy0;
}

// ================================================================== glass controls that bend the UI under them
// Slider and switch knobs and the sidebar pill are true lenses, like the cursor lens: the frame is drawn
// offscreen first, then each one is drawn on top by bending what is really under it (the track, the
// icons) with the same curve as the cursor lens, plus its angled glow. All on the GPU.
struct PostLens { float x, y, w, h, r, a; D2D1_COLOR_F tint; int refr; };
static std::vector<PostLens> gPost;
static ID2D1Bitmap1* gPostMap = nullptr; static ID2D1Effect *gPostDisp = nullptr, *gPostGain = nullptr, *gPostArith = nullptr; static void* gPostOwner = nullptr;
static std::unordered_map<unsigned long long, ID2D1Bitmap1*> gLensMaps;
static const float POST_MAXOFF = 40.f, LENS_GLOW = 0.3f;
static void PostFree();
static void PostFreeFwd() { PostFree(); }
static void PostFree() {
    SafeRelease(gPostMap); SafeRelease(gPostDisp); SafeRelease(gPostGain); SafeRelease(gPostArith);
    for (auto& kv : gLensMaps) SafeRelease(kv.second); gLensMaps.clear(); gPostOwner = nullptr;
}
static bool PostLensOK(bool settingsItem) {
    return gSceneOn && gGlFrame && C && C->rt == (ID2D1RenderTarget*)gDC && gA > 0.05f && gNumT < 0.01f && gPartT < 0.003f && gColT < 0.003f &&
           !gWiz && !gTun && (!gSettings || settingsItem);
}
static void PostLensAdd(float x, float y, float w, float h, float r, D2D1_COLOR_F tint, int refr) {
    D2D1::Matrix3x2F T; C->rt->GetTransform(&T);
    gPost.push_back({ x * T._11 + T._31, y * T._22 + T._32, w * T._11, h * T._22, r * T._11, Clamp01(gA), tint, refr });
}
// One lens's bend map at its own size: rounded-rect shape, OverShifted's f(x) across the whole lens,
// red/green = where to look, blue = the angled glow (0.5 = none).
static void LensMapsTrim() { if (gLensMaps.size() > 160) { for (auto& kv : gLensMaps) SafeRelease(kv.second); gLensMaps.clear(); } }
static ID2D1Bitmap1* LensMapGet(float w, float h, float r, int refr, float k, float dpx) {
    w = std::max(2.f, roundf(w)); h = std::max(2.f, roundf(h)); r = roundf(r);                 // whole pixels: one map serves many frames
    unsigned long long key = 1469598103934665603ULL;
    int v[5] = { (int)w, (int)h, (int)r, refr, (int)lroundf(k * 100) };
    for (int x : v) { key ^= (unsigned long long)(unsigned)x; key *= 1099511628211ULL; }
    auto it = gLensMaps.find(key); if (it != gLensMaps.end()) return it->second;
    int pw = std::max(2, (int)ceilf(w * k)), ph = std::max(2, (int)ceilf(h * k));
    std::vector<UINT32> px((size_t)pw * ph, 0xFF808080u);
    const float A = 0.7f, Bc = 2.3f, D = 6.9f, lnCE = logf(5.2f * 2.718281828459045f), fp = refr / 100.f, maxpx = POST_MAXOFF * k;
    float gk = Clamp01((std::min(w, h) - 16.f) / 90.f) * 0.9f + 0.1f;  // small lenses (switches, slider tubes) get almost no rim glow: no ring
    float Rn = std::max(4.f, std::min(w, h) * 0.5f), rr = std::min(r, std::min(w, h) * 0.5f), hx = w / 2 - rr, hy = h / 2 - rr;
    for (int j = 0; j < ph; j++) for (int i = 0; i < pw; i++) {
        float X = (i + 0.5f) / k - w / 2, Y = (j + 0.5f) / k - h / 2;
        float qx = fabsf(X) - hx, qy = fabsf(Y) - hy, sx = X < 0 ? -1.f : 1.f, sy = Y < 0 ? -1.f : 1.f;
        float ox = std::max(qx, 0.f), oy = std::max(qy, 0.f), ol = sqrtf(ox * ox + oy * oy);
        float sdf = ol + std::min(std::max(qx, qy), 0.f) - rr;
        if (sdf > 0.f) continue;
        float dn = -sdf / Rn, nx, ny;
        if (qx > 0 && qy > 0) { nx = ox / ol * sx; ny = oy / ol * sy; } else if (qx > qy) { nx = sx; ny = 0.f; } else { nx = 0.f; ny = sy; }
        float f = 1.f - Bc * expf((-D * dn - A) * lnCE), s2 = powf(std::max(1e-3f, f), fp);
        float off = std::min(maxpx, (1.f - s2) * Rn * k);
        float t = Clamp01((dn - 0.08f) / (0.f - 0.08f)), sm = t * t * (3.f - 2.f * t);
        float g = sinf(atan2f(-ny, nx) - 0.5f) * sm * gk;               // the lens's glow: bright on one side of the rim, shaded on the other
        UINT32 R = (UINT32)std::max(0L, std::min(255L, lroundf((0.5f - nx * off / (2.f * maxpx)) * 255.f)));
        UINT32 G = (UINT32)std::max(0L, std::min(255L, lroundf((0.5f - ny * off / (2.f * maxpx)) * 255.f)));
        UINT32 B = (UINT32)std::max(0L, std::min(255L, lroundf((0.5f + 0.5f * g) * 255.f)));
        px[(size_t)j * pw + i] = 0xFF000000u | (R << 16) | (G << 8) | B;
    }
    ID2D1Bitmap1* b = nullptr;
    gDC->CreateBitmap(D2D1::SizeU(pw, ph), px.data(), (UINT32)pw * 4, D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), dpx, dpx), &b);
    gLensMaps[key] = b;
    return b;
}
static const GUID kFxArith = { 0xfc151437, 0x049a, 0x4784, { 0xa2, 0x4a, 0xf1, 0xc4, 0xda, 0xf2, 0x09, 0x87 } };
static const GUID kFxDisp = { 0xedc48364, 0x0417, 0x4111, { 0x94, 0x50, 0x43, 0x84, 0x5f, 0xa9, 0xf8, 0x90 } };
static const GUID kFxColor = { 0x921f03d6, 0x641c, 0x47df, { 0x85, 0x2d, 0xb4, 0xbb, 0x61, 0x53, 0xae, 0x11 } };
// gain = blue channel as gray; out = scene * (1 + glow * (2 * gain - 1))
static void GainSetup(ID2D1Effect* gain, ID2D1Effect* arith, float glow) {
    gain->SetValue(0, D2D1::Matrix5x4F(0, 0, 0, 0,  0, 0, 0, 0,  1, 1, 1, 0,  0, 0, 0, 0,  0, 0, 0, 1));
    arith->SetValue(0, D2D1::Vector4F(2.f * glow, 1.f - glow, 0.f, 0.f));
    arith->SetValue(1, (BOOL)TRUE);
}
static void PostDraw(ID2D1Image* back) {
    std::vector<PostLens> L; L.swap(gPost);
    if (L.empty() || !gLensScene || !gDC) return;
    if (gPostOwner != RtTok(gDC)) {
        PostFree(); gPostOwner = RtTok(gDC);
        gDC->CreateEffect(kFxDisp, &gPostDisp); gDC->CreateEffect(kFxColor, &gPostGain); gDC->CreateEffect(kFxArith, &gPostArith);
        if (gPostDisp) { gPostDisp->SetValue(1, (UINT32)0); gPostDisp->SetValue(2, (UINT32)1); }
        if (gPostGain && gPostArith) GainSetup(gPostGain, gPostArith, LENS_GLOW);
    }
    if (!gPostDisp) return;
    float dpx, dpy; gDC->GetDpi(&dpx, &dpy); float k = dpx / 96.f;
    D2D1_SIZE_U ps = gLensScene->GetPixelSize();
    if (!gPostMap || gPostMap->GetPixelSize().width != ps.width || gPostMap->GetPixelSize().height != ps.height) {
        SafeRelease(gPostMap);
        gDC->CreateBitmap(ps, nullptr, 0, D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dpx, dpx), &gPostMap);
        if (!gPostMap) return;
    }
    gDC->SetTarget(gPostMap);                                           // all the lenses' maps, in place
    gDC->SetTransform(D2D1::Matrix3x2F::Identity());
    gDC->Clear(D2D1::ColorF(0.5f, 0.5f, 0.5f, 1.f));
    for (auto& l : L) { ID2D1Bitmap1* m = LensMapGet(l.w, l.h, l.r, l.refr, k, dpx); if (m) gDC->DrawBitmap(m, D2D1::RectF(l.x, l.y, l.x + l.w, l.y + l.h), 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR); }
    gDC->SetTarget(back);
    gPostDisp->SetInput(0, gLensScene); gPostDisp->SetInput(1, gPostMap); gPostDisp->SetValue(0, 2.f * POST_MAXOFF * k);
    ID2D1Image* out = nullptr;
    if (gPostGain && gPostArith) { gPostGain->SetInput(0, gPostMap); gPostArith->SetInputEffect(0, gPostDisp); gPostArith->SetInputEffect(1, gPostGain); gPostArith->GetOutput(&out); }
    else gPostDisp->GetOutput(&out);
    if (!out) return;
    ID2D1Factory* f = nullptr; gDC->GetFactory(&f);
    for (auto& l : L) {
        ID2D1RoundedRectangleGeometry* g = nullptr;
        D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(l.x, l.y, l.x + l.w, l.y + l.h), l.r, l.r);
        if (!f || FAILED(f->CreateRoundedRectangleGeometry(rr, &g))) continue;
        gDC->PushLayer(D2D1::LayerParameters1(D2D1::RectF(l.x - 1, l.y - 1, l.x + l.w + 1, l.y + l.h + 1), g, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix(), l.a), nullptr);
        gDC->DrawImage(out);
        if (l.tint.a > 0.002f) { ID2D1SolidColorBrush* tb = nullptr; gDC->CreateSolidColorBrush(l.tint, &tb); if (tb) { gDC->FillRoundedRectangle(rr, tb); tb->Release(); } }
        // nothing else on top: like the cursor lens, the glass is only the bend and its angled glow (from the map)
        gDC->PopLayer();
        g->Release();
    }
    SafeRelease(f); out->Release();
}
static void LensEnd(ID2D1Image* back) {
    if (!back) { gPost.clear(); return; }
    gDC->SetTarget(back); back->Release();
    gDC->SetTransform(D2D1::Matrix3x2F::Identity());
    gDC->DrawImage(gLensScene, D2D1::Point2F(0, 0), D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, D2D1_COMPOSITE_MODE_SOURCE_COPY);
    PostDraw(back);
    gSceneOn = false;
    if (gMX < -100.f || !LensActive()) return;
    float dpx, dpy; gDC->GetDpi(&dpx, &dpy); float k = dpx / 96.f;
    D2D1_SIZE_U ss = gLensScene->GetPixelSize();
    float hs = gLensSize * 0.5f * k, cx = gMX * k, cy = gMY * k;
    float sigma = 0.f;                                                 // always clear glass
    int m = (int)ceilf(3.f * sigma) + 2;
    int lx0 = (int)floorf(cx - hs), ly0 = (int)floorf(cy - hs), ow = (int)ceilf(2.f * hs) + 2, oh = ow;
    int rx0 = std::max(0, lx0 - m), ry0 = std::max(0, ly0 - m), rx1 = std::min((int)ss.width, lx0 + ow + m), ry1 = std::min((int)ss.height, ly0 + oh + m);
    int rw = rx1 - rx0, rh = ry1 - ry0;
    if (rw < 4 || rh < 4) return;
    if (!gLensRead || (int)gLensRead->GetPixelSize().width < rw || (int)gLensRead->GetPixelSize().height < rh) {
        SafeRelease(gLensRead);
        UINT32 bw = (UINT32)std::max(rw, 256), bh = (UINT32)std::max(rh, 256);
        gDC->CreateBitmap(D2D1::SizeU(bw, bh), nullptr, 0, D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED)), &gLensRead);
        if (!gLensRead) return;
    }
    gDC->Flush();                                                      // make sure the frame is really in the offscreen copy
    D2D1_POINT_2U dp = { 0, 0 }; D2D1_RECT_U sr = { (UINT32)rx0, (UINT32)ry0, (UINT32)rx1, (UINT32)ry1 };
    if (FAILED(gLensRead->CopyFromBitmap(&dp, gLensScene, &sr))) return;
    D2D1_MAPPED_RECT mr;
    if (FAILED(gLensRead->Map(D2D1_MAP_OPTIONS_READ, &mr))) return;
    gLensReg.resize((size_t)rw * rh);
    for (int y = 0; y < rh; y++) memcpy(&gLensReg[(size_t)y * rw], mr.bits + (size_t)y * mr.pitch, (size_t)rw * 4);
    gLensRead->Unmap();
    static const LgParams P = { 3.f, 0.7f, 2.3f, 5.2f, 6.9f, 1.f, 0.f, 0.3f, 0.f, 0.06f, 0.f };    // the original's showcase settings, minus the grain
    LgParams Q = P; Q.fPower = gLensRefr / 100.f;
    LgRender(rw, rh, cx - rx0, cy - ry0, hs, sigma, Q, rx0, ry0, ow, oh, (float)(lx0 - rx0), (float)(ly0 - ry0));
    if (!gLensOut || (int)gLensOut->GetPixelSize().width != ow || (int)gLensOut->GetPixelSize().height != oh) {
        SafeRelease(gLensOut);
        gDC->CreateBitmap(D2D1::SizeU(ow, oh), nullptr, 0, D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dpx, dpy), &gLensOut);
        if (!gLensOut) return;
    }
    gLensOut->CopyFromMemory(nullptr, gLensPx.data(), (UINT32)ow * 4);
    gDC->DrawBitmap(gLensOut, D2D1::RectF(lx0 / k, ly0 / k, (lx0 + ow) / k, (ly0 + oh) / k), Clamp01(gLensA), D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
}
static void ApplyBackdrop() {
    if (!hWnd) return;
    bool on = GlassOn() && gGlassBlur == 2;
    struct XMargins { int l, r, t, b; };
    typedef HRESULT (WINAPI *PFN_Ext)(HWND, const XMargins*);
    HMODULE dw = LoadLibraryW(L"dwmapi.dll");
    PFN_Ext ext = dw ? (PFN_Ext)GetProcAddress(dw, "DwmExtendFrameIntoClientArea") : nullptr;
    XMargins m = { 0, 0, 0, 0 }; if (on) m = { -1, -1, -1, -1 };
    if (ext) ext(hWnd, &m);
    struct ACCENT { int state, flags; unsigned color; int anim; };
    struct WCAD { int attr; void* data; SIZE_T size; };
    typedef BOOL (WINAPI *PFN_SWCA)(HWND, WCAD*);
    PFN_SWCA swca = (PFN_SWCA)GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetWindowCompositionAttribute");
    if (swca) {
        ACCENT a = { on ? 4 : 0, 2, 0x01101010u, 0 };                 // 4 = acrylic
        WCAD d = { 19, &a, sizeof a };
        if (!swca(hWnd, &d) && on) { a.state = 3; swca(hWnd, &d); }   // older Windows 10: plain blur
    }
}
static int gGfxD2D = 0, gGfxD3D = 0;                                    // graphics debug mode: did each checker really turn on? (0 off, 1 on, -1 missing)
static bool GfxDebug() {
#ifdef _DEBUG
    return true;
#else
    return wcsstr(GetCommandLineW(), L"--gfxdebug") != nullptr;
#endif
}
static bool CreateSwapChainRT() {
    if (!gD2D1) return false;
    // (Plain device. Turning on Direct3D's lock and "no driver threads" here made Direct2D crash inside its own
    // command buffer, d2d1.dll+0xd77cc, many times an hour; the damage they were meant to stop is fixed at its source.)
    UINT fl = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL lv[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
    HRESULT hr = E_FAIL;
    if (GfxDebug()) {                                                   // Direct3D's debug layer (Windows "Graphics Tools" optional feature)
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, fl | D3D11_CREATE_DEVICE_DEBUG, lv, 4, D3D11_SDK_VERSION, &gD3D, nullptr, nullptr);
        gGfxD3D = SUCCEEDED(hr) ? 1 : -1;
        if (SUCCEEDED(hr)) {
            ID3D11InfoQueue* iq = nullptr;
            if (SUCCEEDED(gD3D->QueryInterface(__uuidof(ID3D11InfoQueue), (void**)&iq)) && iq) {
                iq->SetBreakOnSeverity(D3D11_MESSAGE_SEVERITY_CORRUPTION, TRUE); iq->SetBreakOnSeverity(D3D11_MESSAGE_SEVERITY_ERROR, TRUE); iq->Release();
            }
        }
    }
    if (FAILED(hr)) hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, fl, lv, 4, D3D11_SDK_VERSION, &gD3D, nullptr, nullptr);
    if (FAILED(hr)) hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, fl, lv + 1, 3, D3D11_SDK_VERSION, &gD3D, nullptr, nullptr);
    if (FAILED(hr)) return false;
    IDXGIDevice1* dx = nullptr; IDXGIAdapter* ad = nullptr; IDXGIFactory2* fac = nullptr;
    hr = gD3D->QueryInterface(__uuidof(IDXGIDevice1), (void**)&dx);
    if (SUCCEEDED(hr)) hr = dx->GetAdapter(&ad);
    if (SUCCEEDED(hr)) hr = ad->GetParent(__uuidof(IDXGIFactory2), (void**)&fac);
    RECT rc; GetClientRect(hWnd, &rc);
    DXGI_SWAP_CHAIN_DESC1 d; memset(&d, 0, sizeof d);
    d.Width = (UINT)std::max(1L, rc.right); d.Height = (UINT)std::max(1L, rc.bottom); d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1; d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; d.BufferCount = 2;
    d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL; d.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    d.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    if (SUCCEEDED(hr) && gComp) {                                  // composition swap chain: real transparency
        typedef HRESULT (WINAPI *PFN_DCCD)(IDXGIDevice*, REFIID, void**);
        HMODULE dcm = LoadLibraryW(L"dcomp.dll");
        PFN_DCCD dccd = dcm ? (PFN_DCCD)GetProcAddress(dcm, "DCompositionCreateDevice") : nullptr;
        DXGI_SWAP_CHAIN_DESC1 cd = d; cd.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED; cd.Scaling = DXGI_SCALING_STRETCH;
        HRESULT ch = dccd ? fac->CreateSwapChainForComposition(gD3D, &cd, nullptr, &gSwap) : E_FAIL;
        if (FAILED(ch) && dccd) { cd.Flags = 0; ch = fac->CreateSwapChainForComposition(gD3D, &cd, nullptr, &gSwap); }
        if (SUCCEEDED(ch)) ch = dccd(dx, __uuidof(IDCompositionDevice), (void**)&gDcDev);
        if (SUCCEEDED(ch)) ch = gDcDev->CreateTargetForHwnd(hWnd, TRUE, &gDcTgt);
        if (SUCCEEDED(ch)) ch = gDcDev->CreateVisual(&gDcVis);
        if (SUCCEEDED(ch)) ch = gDcVis->SetContent(gSwap);
        if (SUCCEEDED(ch)) ch = gDcTgt->SetRoot(gDcVis);
        if (SUCCEEDED(ch)) ch = gDcDev->Commit();
        if (SUCCEEDED(ch)) { gCompActive = true; d.Flags = cd.Flags; }
        else { SafeRelease(gDcVis); SafeRelease(gDcTgt); SafeRelease(gDcDev); SafeRelease(gSwap); }
    }
    if (SUCCEEDED(hr) && !gCompActive) {
        hr = fac->CreateSwapChainForHwnd(gD3D, hWnd, &d, nullptr, nullptr, &gSwap);
        if (FAILED(hr)) { d.Flags = 0; hr = fac->CreateSwapChainForHwnd(gD3D, hWnd, &d, nullptr, nullptr, &gSwap); }
    }
    if (SUCCEEDED(hr)) fac->MakeWindowAssociation(hWnd, DXGI_MWA_NO_ALT_ENTER);
    if (SUCCEEDED(hr) && d.Flags) {
        IDXGISwapChain2* s2 = nullptr;
        if (SUCCEEDED(gSwap->QueryInterface(__uuidof(IDXGISwapChain2), (void**)&s2))) { s2->SetMaximumFrameLatency(1); gSwapWait = s2->GetFrameLatencyWaitableObject(); s2->Release(); }
    }
    if (SUCCEEDED(hr)) hr = gD2D1->CreateDevice(dx, &gD2DDev);
    if (SUCCEEDED(hr)) hr = gD2DDev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &gDC);
    SafeRelease(dx); SafeRelease(ad); SafeRelease(fac);
    if (FAILED(hr) || !CreateSwapTarget()) { ReleaseSwap(); return false; }
    gDC->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    gMainCtx.rt = gDC; CreateCtxRes(gMainCtx);
    gUseSwap = true;
    return true;
}
static void ResizeMain(int w, int h) {
    if (w <= 0 || h <= 0) return;
    if (gUseSwap && gSwap) {
        gDC->SetTarget(nullptr); SafeRelease(gTarget);
        HRESULT hr = gSwap->ResizeBuffers(0, (UINT)w, (UINT)h, DXGI_FORMAT_UNKNOWN, gSwapWait ? DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT : 0);
        if (FAILED(hr) || !CreateSwapTarget()) ReleaseSwap();
    } else if (gHwndRT) { gHwndRT->SetDpi(96.f * gS, 96.f * gS); gHwndRT->Resize(D2D1::SizeU(w, h)); }
    Kick();
}
static bool CreateMainRT() {
    if (gSwap && !gUseSwap) ReleaseSwap();
    if (CreateSwapChainRT()) return true;
    RECT rc; GetClientRect(hWnd, &rc);
    D2D1_RENDER_TARGET_PROPERTIES p = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.f * gS, 96.f * gS);
    D2D1_HWND_RENDER_TARGET_PROPERTIES hp = D2D1::HwndRenderTargetProperties(hWnd, D2D1::SizeU(std::max(1L, rc.right), std::max(1L, rc.bottom)), D2D1_PRESENT_OPTIONS_NONE);
    if (FAILED(gD2D->CreateHwndRenderTarget(&p, &hp, &gHwndRT))) { gHwndRT = nullptr; return false; }
    gHwndRT->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    gMainCtx.rt = gHwndRT; CreateCtxRes(gMainCtx);
    return true;
}
static void ApplyWindowSize() {
    RECT r; GetWindowRect(hWnd, &r);
    int cxp = (r.left + r.right) / 2, cyp = (r.top + r.bottom) / 2;
    HMONITOR hm = MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST);
    gS = FitScale(hm);
    gPW = (int)(LWd() * gS + 0.5f); gPH = (int)(LHt() * gS + 0.5f);
    MONITORINFO mi; mi.cbSize = sizeof mi; GetMonitorInfoW(hm, &mi);
    int x = std::max((int)mi.rcWork.left, std::min((int)mi.rcWork.right - gPW, cxp - gPW / 2));
    int y = std::max((int)mi.rcWork.top, std::min((int)mi.rcWork.bottom - gPH, cyp - gPH / 2));
    SetWindowPos(hWnd, nullptr, x, y, gPW, gPH, SWP_NOZORDER | SWP_NOACTIVATE);
    ResizeMain(gPW, gPH);
}
static void ToggleCompact() {
    if (gWiz) return;
    if (gSettings) CloseSettings();
    gShare = false; Unfocus();
    gWantCompact = !gWantCompact; SaveIni(); Kick();
}
static void BeginSliderDrag(int i, float x) {
    if (IT[i].prof) PushUndo(false);
    gDrag = i; SetCapture(hWnd); SliderFromX(IT[i], x);
}

static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (gTaskbarMsg && m == gTaskbarMsg) { TrayInit(); return 0; }
    switch (m) {
    case WM_CREATE: {
        hWnd = h;
        BuildUI();
        DragAcceptFiles(h, TRUE);
        RegAll(); TrayInit();
        gTaskbarMsg = RegisterWindowMessageW(L"TaskbarCreated");
        SetTimerZoom();
        SetTimer(h, 1, 250, nullptr);
        SetTimer(h, 4, 8000, nullptr);                         // first update check shortly after start
        SetTimer(h, 5, 2500, nullptr);                         // refresh-rate tip
        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: { PAINTSTRUCT ps; BeginPaint(h, &ps); EndPaint(h, &ps); gDirty = true; return 0; }
    case WM_SIZE: if (w != SIZE_MINIMIZED) ResizeMain(LOWORD(l), HIWORD(l)); return 0;
    case WM_DPICHANGED: {
        RECT* sr = (RECT*)l;
        gS = FitScale(MonitorFromRect(sr, MONITOR_DEFAULTTONEAREST));
        gPW = (int)(LWd() * gS + 0.5f); gPH = (int)(LHt() * gS + 0.5f);
        SetWindowPos(h, nullptr, sr->left, sr->top, gPW, gPH, SWP_NOZORDER | SWP_NOACTIVATE);
        ResizeMain(gPW, gPH);
        return 0;
    }
    case WM_NCHITTEST: {
        POINT pt = { (short)LOWORD(l), (short)HIWORD(l) }; ScreenToClient(h, &pt);
        float x = pt.x / gS, y = pt.y / gS;
        float hh = gCompact ? 56.f : HDR;
        if (y >= 0 && y < hh && !gSettings) {
            for (auto& it : IT) if (it.page == (gCompact ? PG_COMPACT : PG_GLOBAL) && (it.t == T_ICON || it.t == T_TOGGLE || it.t == T_HOLD) &&
                x >= it.r.x && x <= it.r.x + it.r.w && y >= it.r.y && y <= it.r.y + it.r.h) return HTCLIENT;
            return HTCAPTION;
        }
        return HTCLIENT;
    }
    case WM_LBUTTONDOWN: {
        gLensDown = true;
        if (GetFocus() != h) SetFocus(h);
        if (gNumIdx >= 0) { NumApply(true); return 0; }            // click away commits the typed value
        float x = (short)LOWORD(l) / gS, y = (short)HIWORD(l) / gS;
        if (gColPop || gPartPop) {                                   // click outside a floating card closes it
            RF pr = gColPop ? ColPopRect() : PartPopRect();
            if (!(x >= pr.x && x <= pr.x + pr.w && y >= pr.y && y <= pr.y + pr.h)) {
                if (gColPop) CPClose(); else { gPartPop = false; SaveIni(); }
                Kick(); return 0;
            }
        }
        if (gShare) {
            bool inPanel = x >= SHX && x <= SHX + SHW && y >= SHY && y <= SHY + SHH;
            if (!inPanel && HitTest(x, y) < 0) { CloseShare(); return 0; }
        }
        {
            int fi = HitTest(x, y);
            if (fi >= 0 && IT[fi].t == T_FIELD) {
                const Item& it = IT[fi];
                gFocus = it.arg; gSelAll = false; gCaretT = 0.f;
                std::wstring& fs = *FieldStr(it.arg);
                gCaret = (int)fs.size();
                if (!fs.empty()) {
                    IDWriteTextLayout* lay = Lay(fs, 13, 0, 2000, it.r.h, 0, 2, 0);
                    BOOL tr = FALSE, ins = FALSE; DWRITE_HIT_TEST_METRICS hm;
                    if (lay && SUCCEEDED(lay->HitTestPoint(x - gParOX - (it.r.x + 11), y - gParOY - it.r.y, &tr, &ins, &hm))) gCaret = (int)hm.textPosition + (tr ? 1 : 0);
                }
                Kick(); return 0;
            }
            Unfocus();
        }
        if (gSettings) {
            bool inPanel = x >= SPX && x <= SPX + SPW && y >= SPY && y <= SPY + SPH;
            if (!inPanel && HitTest(x, y) < 0) { CloseSettings(); return 0; }
        }
        int i = HitTest(x, y);
        if (i < 0) return 0;
        Item& it = IT[i]; gDown = i;
        if (it.t == T_XPART) {
            bool par = it.page < NPAGES || it.page == PG_COMPACT;
            float lx = x - (par ? gParOX : 0.f);
            if (it.arg < 11 && XPartOn(it.arg) >= 0 && lx >= it.r.x + it.r.w - 34) XPartToggle(it.arg);
            else if (it.arg == 11) XSurprise();
            else { gXPopPart = it.arg; gXTab = it.arg; gPartPop = true; SaveIni(); }
            Kick(); return 0;
        }
        if (it.t == T_CPICK) { gCPItem = i; gCPDrag = true; CPPick(it, x, y, true); SetCapture(h); Kick(); return 0; }
        if (it.t == T_BGGAL) {
            int id = BgGalAt(it.r, x, y);
            if (id >= BG_CUSTOM && BgGalOnRemove(it.r, x, y)) BgCustomRemove(id - BG_CUSTOM); else BgPick(id);
            Kick(); return 0;
        }
        if (it.t == T_FONTGAL) {                                        // drag to scroll (or grab the rail); a tap picks the font
            float lx = x - (it.page < NPAGES ? gParOX : 0.f), ly = y - (it.page < NPAGES ? gParOY : 0.f);
            gFontDrag = i; gFontDragX0 = lx; gFontDragY0 = ly; gFontDragS0 = gFontScrT; gFontMoved = 0.f;
            gFontRail = lx >= it.r.x + it.r.w - 12.f && FontGalMax(it.r) > 1.f;
            if (gFontRail) { float mxs = FontGalMax(it.r); gFontScrT = gFontScr = std::max(0.f, std::min(mxs, (ly - it.r.y) / it.r.h * (it.r.h + mxs) - it.r.h * 0.5f)); }
            SetCapture(h); Kick(); return 0;
        }
        if (it.t == T_TUNPAD) { gTunPadDrag = i; TunPadPick(it, x, y); SetCapture(h); return 0; }
        if (it.t == T_XCOLOR) { gXCDrag = i; XColorPick(it, x, y, true); SetCapture(h); Kick(); return 0; }
        if (it.t == T_XPREV) { gXTest = true; SetCapture(h); Kick(); return 0; }
        if (it.t == T_XGAL) {
            gXGDrag = true; gXGy0 = y; gXGp0 = gXGPos; gXGMoved = 0.f; gXGVel = 0.f; QueryPerformanceCounter(&gXGT);
            gXGItem = i; SetCapture(h); Kick(); return 0;
        }
        if (it.t == T_WHEEL) {
            Wheel& wh = gWh[it.arg];
            wh.drag = true; wh.y0 = y; wh.p0 = wh.pos; wh.moved = 0.f; wh.vel = 0.f; QueryPerformanceCounter(&wh.lastT);
            gWDrag = i; SetCapture(h); Kick(); return 0;
        }
        if (it.t == T_SLIDER) BeginSliderDrag(i, x);
        else if (it.t == T_TOGGLE && it.set && it.get) { if (it.prof) PushUndo(false); auto st = it.set; st(it.get() ? 0 : 1); }
        else if (it.t == T_HOLD) { gCompareHold = true; SetCapture(h); }
        else if (it.click) {
            if (it.t != T_ICON) {
                bool par = it.page < NPAGES || (it.page == PG_COMPACT && it.r.y >= CTOP);
                gRipX = it.r.x + (par ? gParOX : 0.f); gRipY = it.r.y + (par ? gParOY : 0.f); gRipW = it.r.w; gRipH = it.r.h; gRipPX = x; gRipPY = y; gRipT = 0.f;
            }
            if (it.t == T_LOOK) it.flash = 1.f;
            std::function<void()> fn = it.click; fn();
        }
        Kick(); return 0;
    }
    case WM_RBUTTONDOWN: {
        float x = (short)LOWORD(l) / gS, y = (short)HIWORD(l) / gS;
        int i = HitTest(x, y);
        if (gNumIdx >= 0) NumApply(true);
        if (i >= 0 && IT[i].t == T_SLIDER) { Unfocus(); NumOpen(i); }
        if (i >= 0 && IT[i].t == T_BGGAL) { int id = BgGalAt(IT[i].r, x, y); if (id >= BG_CUSTOM) BgCustomRemove(id - BG_CUSTOM); }   // right-click takes one of yours off the list
        return 0;
    }
    case WM_LBUTTONDBLCLK: {
        float x = (short)LOWORD(l) / gS, y = (short)HIWORD(l) / gS;
        int i = HitTest(x, y);
        if (i >= 0 && IT[i].t == T_FIELD) { gFocus = IT[i].arg; gSelAll = true; gCaret = (int)FieldStr(gFocus)->size(); Kick(); return 0; }
        if (i >= 0 && IT[i].t == T_SLIDER && IT[i].def != INT_MIN) { if (IT[i].prof) PushUndo(false); IT[i].set(IT[i].def); Kick(); return 0; }
        return WndProc(h, WM_LBUTTONDOWN, w, l);
    }
    case WM_MOUSEWHEEL: {
        if (gNumIdx >= 0) NumApply(true);
        POINT pt = { (short)LOWORD(l), (short)HIWORD(l) }; ScreenToClient(h, &pt);
        int i = HitTest(pt.x / gS, pt.y / gS);
        if (i >= 0 && IT[i].t == T_FONTGAL) { gFontScrT = std::max(0.f, std::min(FontGalMax(IT[i].r), gFontScrT - GET_WHEEL_DELTA_WPARAM(w) / 120.f * 64.f)); Kick(); return 0; }
        if (i >= 0 && IT[i].t == T_BGGAL) { gBgScrT = std::max(0.f, std::min(BgGalMax(IT[i].r), gBgScrT - GET_WHEEL_DELTA_WPARAM(w) / 120.f * 72.f)); Kick(); return 0; }
        if (gCompact && !gPartPop && !gColPop && pt.y / gS >= CTOP && (i < 0 || (IT[i].t != T_WHEEL && IT[i].t != T_XGAL && IT[i].t != T_XPREV))) {
            gCScrT[gCTab] = std::max(0.f, std::min(gCMax[gCTab], gCScrT[gCTab] - GET_WHEEL_DELTA_WPARAM(w) / 120.f * 72.f));
            Kick(); return 0;
        }
        if (i >= 0 && IT[i].t == T_XPREV) { gXZoom = GET_WHEEL_DELTA_WPARAM(w) > 0 ? (gXZoom == 1 ? 2 : 4) : (gXZoom == 4 ? 2 : 1); SaveIni(); Kick(); return 0; }
        if (i >= 0 && IT[i].t == T_XGAL) {
            gXGTgt = std::max(0.f, std::min(XGalMax(), gXGTgt - GET_WHEEL_DELTA_WPARAM(w) / 120.f * 84.f));
            Kick(); return 0;
        }
        if (i >= 0 && IT[i].t == T_WHEEL) {
            static int acc = 0;
            acc += GET_WHEEL_DELTA_WPARAM(w);
            int notches = acc / 120; acc %= 120;
            if (notches) { Wheel& wh = gWh[IT[i].arg]; wh.tgt = WClamp(IT[i].arg, roundf(wh.tgt) - notches); Kick(); }
            return 0;
        }
        if (i >= 0 && IT[i].t == T_SLIDER) {
            if (IT[i].prof) PushUndo(true);
            int step = std::max(1, (IT[i].mx - IT[i].mn) / 100);
            IT[i].set(std::max(IT[i].mn, std::min(IT[i].mx, IT[i].get() + (GET_WHEEL_DELTA_WPARAM(w) > 0 ? step : -step))));
            Kick();
        }
        return 0;
    }
    case WM_MOUSEMOVE: {
        float x = (short)LOWORD(l) / gS, y = (short)HIWORD(l) / gS;
        gMX = x; gMY = y;
        if (gLensOn) Kick();                                           // the lens follows every move
        if (gDrag >= 0) { SliderFromX(IT[gDrag], x); return 0; }
        if (gXCDrag >= 0 && gXCDrag < (int)IT.size()) { XColorPick(IT[gXCDrag], x, y, false); return 0; }
        if (gCPDrag && gCPItem >= 0 && gCPItem < (int)IT.size()) { CPPick(IT[gCPItem], x, y, false); return 0; }
        if (gTunPadDrag >= 0 && gTunPadDrag < (int)IT.size()) { TunPadPick(IT[gTunPadDrag], x, y); return 0; }
        if (gFontDrag >= 0 && gFontDrag < (int)IT.size()) {
            const Item& g = IT[gFontDrag]; float ly = y - (g.page < NPAGES ? gParOY : 0.f), mxs = FontGalMax(g.r);
            gFontMoved = std::max(gFontMoved, fabsf(ly - gFontDragY0));
            if (gFontRail) gFontScrT = gFontScr = std::max(0.f, std::min(mxs, (ly - g.r.y) / g.r.h * (g.r.h + mxs) - g.r.h * 0.5f));
            else if (gFontMoved > 4.f) gFontScrT = gFontScr = std::max(0.f, std::min(mxs, gFontDragS0 - (ly - gFontDragY0)));
            Kick(); return 0;
        }
        if (gXGDrag) {
            LARGE_INTEGER now, fq; QueryPerformanceCounter(&now); QueryPerformanceFrequency(&fq);
            float dts = std::max(0.001f, (float)((double)(now.QuadPart - gXGT.QuadPart) / (double)fq.QuadPart));
            float np = gXGp0 - (y - gXGy0), mxs = XGalMax();
            if (np < 0.f) np *= 0.35f; else if (np > mxs) np = mxs + (np - mxs) * 0.35f;
            gXGVel = gXGVel * 0.55f + ((np - gXGPos) / dts) * 0.45f;
            gXGPos = gXGTgt = np; gXGMoved = std::max(gXGMoved, fabsf(y - gXGy0)); gXGT = now;
            Kick(); return 0;
        }
        if (gWDrag >= 0 && gWDrag < (int)IT.size()) {
            int k = IT[gWDrag].arg; Wheel& wh = gWh[k]; int n = WheelCount(k);
            LARGE_INTEGER now, fq; QueryPerformanceCounter(&now); QueryPerformanceFrequency(&fq);
            float dts = std::max(0.001f, (float)((double)(now.QuadPart - wh.lastT.QuadPart) / (double)fq.QuadPart));
            float np = wh.p0 - (y - wh.y0) / WROW, top = (float)std::max(0, n - 1);
            if (np < 0.f) np *= 0.35f; else if (np > top) np = top + (np - top) * 0.35f;     // rubber band at the ends
            wh.vel = wh.vel * 0.55f + ((np - wh.pos) / dts) * 0.45f;
            wh.pos = np; wh.moved = std::max(wh.moved, fabsf(y - wh.y0)); wh.lastT = now;
            Kick(); return 0;
        }
        int i = HitTest(x, y);
        if (i != gHot) { gHot = i; TRACKMOUSEEVENT t = { sizeof t, TME_LEAVE, h, 0 }; TrackMouseEvent(&t); }
        Kick();
        return 0;
    }
    case WM_MOUSELEAVE: gHot = -1; gMX = gMY = -999.f; Kick(); return 0;
    case WM_LBUTTONUP:
        gLensDown = false; Kick();
        if (gTunPadDrag >= 0) { gTunPadDrag = -1; ReleaseCapture(); gDown = -1; Kick(); return 0; }
        if (gFontDrag >= 0) {
            int k = gFontDrag; gFontDrag = -1; ReleaseCapture(); gDown = -1;
            if (!gFontRail && gFontMoved < 5.f && k < (int)IT.size() && IT[k].t == T_FONTGAL) FontPick(FontGalAt(IT[k].r, gFontDragX0, gFontDragY0));
            gFontRail = false; Kick(); return 0;
        }
        if (gXCDrag >= 0 || gXTest || gCPDrag) { gXCDrag = -1; gXTest = false; gCPDrag = false; ReleaseCapture(); gDown = -1; Kick(); return 0; }
        if (gXGDrag) {
            gXGDrag = false; ReleaseCapture(); gDown = -1;
            float x = (short)LOWORD(l) / gS, y = (short)HIWORD(l) / gS;
            if (gXGMoved < 5.f && gXGItem >= 0 && gXGItem < (int)IT.size()) {         // a tap picks the crosshair under the cursor
                const Item& g = IT[gXGItem];
                float lx2 = x - gParOX - g.r.x, ly2 = y - gParOY - g.r.y;
                if (lx2 >= 0 && ly2 >= 0 && lx2 < g.r.w && ly2 < g.r.h) {
                    int col = (int)(lx2 / (g.r.w / 4.f)), row = (int)((ly2 + gXGPos) / XCELL), idx = row * 4 + col;
                    std::vector<std::pair<bool, int>> L; XList(L);
                    if (idx >= 0 && idx < (int)L.size()) XLoad(L[idx].first, L[idx].second);
                }
            } else gXGTgt = std::max(0.f, std::min(XGalMax(), gXGPos + gXGVel * 0.3f));
            Kick(); return 0;
        }
        if (gWDrag >= 0) { WheelRelease((short)HIWORD(l) / gS); ReleaseCapture(); gDown = -1; return 0; }
        if (gDrag >= 0 || gCompareHold) ReleaseCapture();
        gDrag = -1; gCompareHold = false; gDown = -1; Kick(); return 0;
    case WM_CAPTURECHANGED:
        if ((HWND)l != h) {
            gDrag = -1; gCompareHold = false;
            if (gWDrag >= 0 && gWDrag < (int)IT.size()) { Wheel& wh = gWh[IT[gWDrag].arg]; wh.drag = false; wh.tgt = WClamp(IT[gWDrag].arg, roundf(wh.pos)); }
            gWDrag = -1;
            gXGDrag = false; gXCDrag = -1; gXTest = false; gCPDrag = false; gTunPadDrag = -1; gFontDrag = -1; gFontRail = false;
        }
        return 0;
    case WM_SETCURSOR:
        if (LOWORD(l) == HTCLIENT) { SetCursor(LoadCursorW(nullptr, gHot >= 0 ? (IT[gHot].t == T_FIELD ? IDC_IBEAM : (IT[gHot].t == T_WHEEL ? IDC_SIZENS : IDC_HAND)) : IDC_ARROW)); return TRUE; }
        break;
    case WM_KEYDOWN: case WM_SYSKEYDOWN: {
        UINT vk = (UINT)w;
        if (gZoomCap) return 0;
        if (gCap >= 0) {
            if (vk == VK_ESCAPE) { gCap = -1; RegAll(); Kick(); return 0; }
            if (vk == VK_CONTROL || vk == VK_SHIFT || vk == VK_MENU || vk == VK_LWIN || vk == VK_RWIN) return 0;
            UINT mod = 0;
            if (GetKeyState(VK_CONTROL) & 0x8000) mod |= MOD_CONTROL;
            if (GetKeyState(VK_MENU) & 0x8000)    mod |= MOD_ALT;
            if (GetKeyState(VK_SHIFT) & 0x8000)   mod |= MOD_SHIFT;
            if ((GetKeyState(VK_LWIN) | GetKeyState(VK_RWIN)) & 0x8000) mod |= MOD_WIN;
            if (!mod && !(vk >= VK_F1 && vk <= VK_F24)) return 0;
            BINDS[gCap].mod = mod; BINDS[gCap].vk = vk; gCap = -1; RegAll(); SaveIni(); Kick();
            return 0;
        }
        bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        if (gNumIdx >= 0) {
            gCaretT = 0.f;
            if (vk == VK_RETURN) { NumApply(true); return 0; }
            if (vk == VK_ESCAPE) { NumCancel(); return 0; }
            if (vk == VK_UP || vk == VK_DOWN) {
                int step = (GetKeyState(VK_SHIFT) & 0x8000) ? 10 : 1;
                long v = gNumBuf.empty() || gNumBuf == L"-" ? 0 : wcstol(gNumBuf.c_str(), nullptr, 10);
                gNumBuf = std::to_wstring(v + (vk == VK_UP ? step : -step)); gNumSel = false;
                NumApply(false);
                Item& it = IT[gNumIdx]; int cv = it.get(); gNumBuf = std::to_wstring(it.toDisp ? it.toDisp(cv) : cv);
                return 0;
            }
            if (ctrl && vk == 'V') {
                std::wstring c = GetClip(), t;
                for (wchar_t ch : c) if (iswdigit(ch) || (ch == L'-' && t.empty())) t += ch;
                if (!t.empty()) { gNumBuf = t.substr(0, 8); gNumSel = false; }
                Kick(); return 0;
            }
            if (ctrl && vk == 'A') { gNumSel = true; Kick(); return 0; }
            return 0;
        }
        if (gFocus >= 0) {
            std::wstring& fs = *FieldStr(gFocus);
            gCaret = std::max(0, std::min(gCaret, (int)fs.size())); gCaretT = 0.f;
            if (vk == VK_RETURN || vk == VK_ESCAPE || vk == VK_TAB) {
                if (vk == VK_TAB && (gFocus == 0 || gFocus == 2 || gFocus == 3)) { gFocus++; gCaret = (int)FieldStr(gFocus)->size(); gSelAll = false; }
                else if (vk == VK_RETURN && gFocus >= 2 && gFocus <= 4) { gFocus = -1; CustomAdd(); }
                else Unfocus();
                Kick(); return 0;
            }
            if (vk == VK_LEFT)  { gSelAll = false; if (gCaret > 0) gCaret--; Kick(); return 0; }
            if (vk == VK_RIGHT) { gSelAll = false; if (gCaret < (int)fs.size()) gCaret++; Kick(); return 0; }
            if (vk == VK_HOME)  { gSelAll = false; gCaret = 0; Kick(); return 0; }
            if (vk == VK_END)   { gSelAll = false; gCaret = (int)fs.size(); Kick(); return 0; }
            if (vk == VK_DELETE) { if (gSelAll) { fs.clear(); gCaret = 0; gSelAll = false; } else if (gCaret < (int)fs.size()) fs.erase((size_t)gCaret, 1); SaveIni(); Kick(); return 0; }
            if (ctrl && vk == 'A') { gSelAll = true; gCaret = (int)fs.size(); Kick(); return 0; }
            if (ctrl && vk == 'C') { SetClip(fs); return 0; }
            if (ctrl && vk == 'V') {
                std::wstring c = GetClip(); std::wstring t;
                bool digits = gFocus >= 2 && gFocus <= 4;
                for (wchar_t ch : c) if (ch >= 32 && ch != 127 && (!digits || iswdigit(ch))) t += ch;
                if (gSelAll) { fs.clear(); gCaret = 0; gSelAll = false; }
                size_t cap = digits ? 5 : (gFocus == 5 ? 32 : 48);
                t = t.substr(0, cap - std::min(cap, fs.size()));
                fs.insert((size_t)gCaret, t); gCaret += (int)t.size(); SaveIni(); Kick(); return 0;
            }
            if (ctrl) return 0;
            return 0;
        }
        if (vk == VK_ESCAPE && gColPop) { CPClose(); return 0; }
        if (vk == VK_ESCAPE && gPartPop) { gPartPop = false; Kick(); return 0; }
        if (vk == VK_RETURN && gColPop) { CPClose(); return 0; }
        if (gResConfirm && (vk == VK_ESCAPE || vk == VK_RETURN)) { if (vk == VK_RETURN) ResKeep(); else ResRevert(); return 0; }
        if (vk == VK_ESCAPE && gWiz) { CloseWizard(false); return 0; }
        if (vk == VK_ESCAPE && gTun) { CloseTuner(false); return 0; }
        if (vk == VK_ESCAPE && gShare) { CloseShare(); return 0; }
        if (vk == VK_ESCAPE && gSettings) { CloseSettings(); return 0; }
        if (ctrl && vk == 'Z' && !gShare && !gWiz) { DoUndoRedo(false); return 0; }
        if (ctrl && (vk == 'Y' || (vk == 'Z' && (GetKeyState(VK_SHIFT) & 0x8000)))) { DoUndoRedo(true); return 0; }
        if (ctrl && vk >= '1' && vk <= '8' && !gSettings && !gCompact && !gWiz) { GoPage(NAV_ORDER[vk - '1']); return 0; }
        break;
    }
    case WM_CHAR: case WM_SYSCHAR:
        if (gCap >= 0) return 0;
        if (gNumIdx >= 0 && m == WM_CHAR) {
            wchar_t ch = (wchar_t)w;
            if (ch == 8) { if (gNumSel) gNumBuf.clear(); else if (!gNumBuf.empty()) gNumBuf.pop_back(); gNumSel = false; }
            else if (iswdigit(ch) || ch == L'-') {
                if (gNumSel) { gNumBuf.clear(); gNumSel = false; }
                if (ch == L'-') { if (gNumBuf.empty()) gNumBuf = L"-"; else if (gNumBuf[0] == L'-') gNumBuf.erase(0, 1); else gNumBuf.insert(0, 1, L'-'); }
                else if (gNumBuf.size() < 7) gNumBuf += ch;
            }
            gCaretT = 0.f; Kick();
            return 0;
        }
        if (gFocus >= 0 && m == WM_CHAR) {
            std::wstring& fs = *FieldStr(gFocus);
            wchar_t ch = (wchar_t)w;
            gCaret = std::max(0, std::min(gCaret, (int)fs.size())); gCaretT = 0.f;
            if (ch == 8) { if (gSelAll) { fs.clear(); gCaret = 0; gSelAll = false; } else if (gCaret > 0) { fs.erase((size_t)gCaret - 1, 1); gCaret--; } }
            else if (ch >= 32 && ch != 127) {
                if (gSelAll) { fs.clear(); gCaret = 0; gSelAll = false; }
                bool digits = gFocus >= 2 && gFocus <= 4;
                if (digits ? (iswdigit(ch) && fs.size() < 5) : fs.size() < (gFocus == 5 ? 32u : 48u)) { fs.insert(fs.begin() + gCaret, ch); gCaret++; }
            }
            SaveIni(); Kick();
            return 0;
        }
        break;
    case WM_DROPFILES: {
        HDROP hd = (HDROP)w; UINT n = DragQueryFileW(hd, 0xFFFFFFFF, nullptr, 0);
        std::vector<std::wstring> media;
        for (UINT i = 0; i < n && i < 64; i++) { wchar_t f[MAX_PATH] = {}; if (DragQueryFileW(hd, i, f, MAX_PATH)) { if (BgIsMedia(f)) media.push_back(f); else if (i < 16) ImportFile(f); } }
        for (size_t i = media.size(); i-- > 1;) BgListAdd(media[i]);   // several pictures or videos: they all join your backdrops
        if (!media.empty()) BgSetFile(media[0], false);
        if (media.size() > 1) ShowToast(L"BACKDROPS", std::to_wstring(media.size()) + L" added", -1.f);
        DragFinish(hd);
        ShowMain();
        return 0;
    }
    case WM_COPYDATA: {
        const COPYDATASTRUCT* cd = (const COPYDATASTRUCT*)l;
        if (cd && cd->dwData == 0x5654 && cd->cbData >= sizeof(wchar_t)) {
            std::wstring p((const wchar_t*)cd->lpData, cd->cbData / sizeof(wchar_t));
            while (!p.empty() && p.back() == 0) p.pop_back();
            ImportFile(p); ShowMain();
        }
        return TRUE;
    }
    case WM_COMMAND:
        switch (LOWORD(w)) {
        case 9001: ShowMain(); break;
        case 9002: gEnabled = !gEnabled; Kick(); break;
        case 9004: ToggleCompact(); break;
        case 9005: Identify(); break;
        case 9006: gCompare = !gCompare; Kick(); break;
        case 9003: Quit(); break;
        case 9007: gStartup = !gStartup; SetStartup(gStartup); break;
        case 9008: StartUpdateCheck(true); break;
        case 9009: OpenUpdatePage(); break;
        case 9011: XCursorReset(); break;
        case 9010: gXOn = !gXOn; gXDirty = true; SetTimerZoom(); SaveIni(); ShowToast(L"CROSSHAIR", gXOn ? L"ON" : L"OFF", -1.f); break;
        default:
            if (LOWORD(w) >= 9100 && LOWORD(w) < 9140 && LOWORD(w) - 9100 < (int)P.size()) {
                SelectProfile(LOWORD(w) - 9100); ShowToast(L"PROFILE", P[cur].name, -1.f);
            }
        }
        Kick();
        return 0;
    case WM_HOTKEY:
        switch (w) {
        case 1: ToggleWindow(); break;
        case 2: gEnabled = !gEnabled; Kick(); ShowToast(L"EFFECTS", gEnabled ? L"ON" : L"OFF", -1.f); break;
        case 3: case 4: {
            NudgeVibrance(w == 3 ? 5 : -5);
            int d = FirstActiveGpu();
            if (d >= 0) ShowToast(L"GPU VIBRANCE", VibText(d, VibLevel(d)), (float)(VibLevel(d) - NV[d].mn) / std::max(1, NV[d].mx - NV[d].mn));
            break;
        }
        case 5: case 6:
            NudgeSaturation(w == 5 ? 10 : -10);
            if (gMagOk) ShowToast(L"SATURATION", F(L"%d%%", P[cur].m[0]), P[cur].m[0] / 300.f);
            break;
        case 7: case 8: SelectProfile(w == 7 ? cur + 1 : cur - 1); ShowToast(L"PROFILE", P[cur].name, -1.f); break;
        case 9: ToggleCompact(); break;
        case 10: gCompare = !gCompare; Kick(); ShowToast(L"COMPARE", gCompare ? L"ORIGINAL" : L"FILTERED", -1.f); break;
        case 11: gXOn = !gXOn; gXDirty = true; SetTimerZoom(); SaveIni(); Kick(); ShowToast(L"CROSSHAIR", gXOn ? L"ON" : L"OFF", -1.f); break;
        }
        return 0;
    case WM_ENTERSIZEMOVE: if (BdActive()) SetTimer(h, 6, 16, nullptr); return 0;
    case WM_EXITSIZEMOVE: KillTimer(h, 6); Kick(); return 0;
    case WM_TIMER: {
        if (w == 6) {                                                  // the move loop blocks the main loop: draw frames from here
            static LARGE_INTEGER lt; LARGE_INTEGER nw, fq; QueryPerformanceCounter(&nw); QueryPerformanceFrequency(&fq);
            float dt = lt.QuadPart ? std::min(0.05f, (float)((double)(nw.QuadPart - lt.QuadPart) / fq.QuadPart)) : 0.016f; lt = nw;
            gTime += dt; Update(dt); RenderMain();
            return 0;
        }
        if (w == 3) { KillTimer(h, 3); if (ScanHdr() && gPostedOnce) PostState(gLastPosted, true); Kick(); return 0; }
        if (w == 4) {
            KillTimer(h, 4); SetTimer(h, 4, 30 * 60 * 1000, nullptr);
            int nowMin = (int)(time(nullptr) / 60);
            static bool firstCheck = true;                             // every start, then every 6 hours
            if (SelfUpdates() && gUpdAuto && (firstCheck || gUpdLast <= 0 || nowMin - gUpdLast >= 6 * 60 || nowMin < gUpdLast)) StartUpdateCheck(false);
            firstCheck = false;
            return 0;
        }
        if (w == 5) { KillTimer(h, 5); if (IsWindowVisible(h)) CheckRefreshHint(); return 0; }
        if (w != 1) return 0;
        static int ms = 0, hdrMs = 0; ms += 250; hdrMs += 250;
        if (hdrMs >= 2000) { hdrMs = 0; if (ScanHdr()) { if (gPostedOnce) PostState(gLastPosted, true); Kick(); } }
        if (gResConfirm && (long)(GetTickCount() - gResUntil) >= 0) ResRevert();
        TrayTip();
        if (gSaveDue && (int)(GetTickCount() - gSaveDue) >= 0) { gSaveDue = 0; WriteIniNow(); }
        { bool fs = IsFullscreenForeground(); if (fs != gFS) { gFS = fs; gWDirty = true; } }
        if (gAuto) AutoSwitch();
        if (gKeep && gEnabled && ms >= gReapplyS * 1000) { ms = 0; if (gPostedOnce) PostState(gLastPosted, true); }
        return 0;
    }
    case WM_DISPLAYCHANGE: {
        RefreshMons(); ScanHdr(); gRebuild = true;
        RECT wr; GetWindowRect(h, &wr);
        POINT c = { (wr.left + wr.right) / 2, (wr.top + wr.bottom) / 2 };
        if (!MonitorFromPoint(c, MONITOR_DEFAULTTONULL)) {         // keep the window on a screen after a mode change
            POINT o = { 0, 0 }; MONITORINFO mi; mi.cbSize = sizeof mi;
            if (GetMonitorInfoW(MonitorFromPoint(o, MONITOR_DEFAULTTOPRIMARY), &mi))
                SetWindowPos(h, nullptr, mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - (wr.right - wr.left)) / 2,
                             mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - (wr.bottom - wr.top)) / 2, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
        if (gPostedOnce) PostState(gLastPosted, true);
        Kick();
        return 0;
    }
    case WM_APP + 9: Kick(); return 0;                                  // update download finished (the dialog shows the result)
    case WM_APP + 5: {
        UpdRes* r = (UpdRes*)l;
        if (!r) return 0;
        gUpdState = r->state;
        if (r->state == 2) { gUpdTag = r->tag; gUpdUrl = r->url; }
        if (r->state == 2 && SelfUpdates() && !gUpdUrl.empty() && (r->manual || gUpdTag != gUpdSkip) && gUpdDl != 1) {
            gUpdAsk = true; gUpdErr.clear();                            // ask: update now, later, or skip this version
            if (!IsWindowVisible(h)) TrayBalloon(L"Vitality update available", L"Version " + gUpdTag + L" is ready. Open Vitality to update.");
            if (r->state != 3) { gUpdLast = (int)(time(nullptr) / 60); SaveIni(); }
            delete r; Kick();
            return 0;
        }
        if (r->state != 3) { gUpdLast = (int)(time(nullptr) / 60); SaveIni(); }
        if (r->state == 2 && (r->manual || gUpdTag != gUpdSeen)) {
            gUpdSeen = gUpdTag; SaveIni();
            ShowToast(L"UPDATE", gUpdTag + L" is out", -1.f);
            TrayBalloon(L"Vitality update available", L"Version " + gUpdTag + L" is out. Click here to download it.");
        } else if (r->manual) ShowToast(L"UPDATES", r->state == 1 ? L"Up to date" : L"Couldn't check", -1.f);
        delete r; Kick();
        return 0;
    }
    case WM_QUERYENDSESSION: return TRUE;
    case WM_ENDSESSION:
        if (w) {                                                   // signing out or shutting down: put the screens back first
            XCursorRestore();
            if (gResConfirm) ResRevert();
            RestoreModes();
            PullTexts(); WriteIniNow();
            EnterCriticalSection(&gCS); gQuit = true; LeaveCriticalSection(&gCS);
            SetEvent(gEvt);
            if (gWorker && WaitForSingleObject(gWorker, 2500) == WAIT_OBJECT_0) GuardDisarm();
        }
        return 0;
    case WM_APP + 1:
        if (l == WM_LBUTTONUP || l == WM_LBUTTONDBLCLK) ShowMain();
        else if (l == WM_USER + 5) { if (gUpdState == 2) OpenUpdatePage(); }          // balloon clicked
        else if (l == WM_RBUTTONUP || l == WM_CONTEXTMENU) {
            HMENU mn = CreatePopupMenu(), pm = CreatePopupMenu();
            for (int i = 0; i < (int)P.size() && i < 40; i++) AppendMenuW(pm, MF_STRING | (i == cur ? MF_CHECKED : 0), 9100 + i, P[i].name.c_str());
            AppendMenuW(mn, MF_STRING, 9001, L"Show Vitality");
            AppendMenuW(mn, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(mn, MF_STRING | (gEnabled ? MF_CHECKED : 0), 9002, L"Effects on");
            AppendMenuW(mn, MF_POPUP, (UINT_PTR)pm, L"Profile");
            AppendMenuW(mn, MF_STRING | (gCompare ? MF_CHECKED : 0), 9006, L"Compare (show original)");
            AppendMenuW(mn, MF_STRING | (gWantCompact ? MF_CHECKED : 0), 9004, L"Compact mode");
            AppendMenuW(mn, MF_STRING | (gXOn ? MF_CHECKED : 0), 9010, L"Crosshair");
            AppendMenuW(mn, MF_STRING, 9011, L"Reset mouse cursor");
            AppendMenuW(mn, MF_STRING, 9005, L"Identify screens");
            AppendMenuW(mn, MF_SEPARATOR, 0, nullptr);
            if (gChannel != CH_STORE) AppendMenuW(mn, MF_STRING | (gStartup ? MF_CHECKED : 0), 9007, L"Start with Windows");
            if (SelfUpdates()) {
                if (gUpdState == 2) AppendMenuW(mn, MF_STRING, 9009, (L"Download update " + gUpdTag).c_str());
                else AppendMenuW(mn, MF_STRING, 9008, L"Check for updates");
            }
            AppendMenuW(mn, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(mn, MF_STRING, 9003, L"Exit");
            POINT pt; GetCursorPos(&pt); SetForegroundWindow(h);
            TrackPopupMenu(mn, TPM_RIGHTBUTTON, pt.x, pt.y, 0, h, nullptr);
            PostMessageW(h, WM_NULL, 0, 0);
            DestroyMenu(mn);
        }
        return 0;
    case WM_CLOSE: if (gCloseTray) { gShowTarget = 0; Kick(); } else Quit(); return 0;
    case WM_DESTROY:
        VidStop(400);
        XCursorRestore();
        if (gResConfirm) ResRevert();
        RestoreModes();
        PullTexts(); WriteIniNow();
        EnterCriticalSection(&gCS); gQuit = true; LeaveCriticalSection(&gCS);
        SetEvent(gEvt);
        if (gWorker && WaitForSingleObject(gWorker, 3000) == WAIT_OBJECT_0) GuardDisarm();   // worker restored vibrance, gamma, color layer
        Shell_NotifyIconW(NIM_DELETE, &nid);
        UnregAll();
        PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

static void CrashState(char* out, size_t cap) {
    char ver[16] = {}; for (int i = 0; i < 15 && APP_VER[i]; i++) ver[i] = (char)APP_VER[i];
    snprintf(out, cap, "v%s %s | page %d%s%s | effects %d | screens %d | %s | glass %d/%d look %d | backdrop %d (kind %d) | lens %d | crosshair %d cursor %d | tuning %d",
             ver, gChannel == CH_STEAM ? "Steam" : gChannel == CH_STORE ? "Store" : "direct", gPage, gCompact ? " compact" : "", gSettings ? " settings" : "",
             gEnabled ? 1 : 0, (int)MON.size(), gUseSwap ? "swapchain" : "hwnd-rt", gGlass ? 1 : 0, gGlassBlur, gGlassLook, gBgSel, gBgKind, gLensOn ? 1 : 0,
             gXOn ? 1 : 0, gXCursor ? 1 : 0, gTun ? 1 : 0);
}
int WINAPI wWinMain(HINSTANCE hi, HINSTANCE, PWSTR cmd, int) {
    gInst = hi;
    {
        int ac = 0; LPWSTR* av = CommandLineToArgvW(GetCommandLineW(), &ac);
        if (av && ac >= 3 && !wcscmp(av[1], L"--guard")) { DWORD pid = (DWORD)wcstoul(av[2], nullptr, 10); LocalFree(av); return GuardMain(pid); }
        if (av) LocalFree(av);
    }
    CrashInit();
    DetectChannel();
    std::wstring argFile;
    {
        int ac = 0; LPWSTR* av = CommandLineToArgvW(GetCommandLineW(), &ac);
        for (int i = 1; av && i < ac; i++) { DWORD at = GetFileAttributesW(av[i]); if (at != INVALID_FILE_ATTRIBUTES && !(at & FILE_ATTRIBUTE_DIRECTORY)) argFile = av[i]; }
        if (av) LocalFree(av);
    }
    bool justUpdated = wcsstr(GetCommandLineW(), L"--updated") != nullptr;
    HANDLE mtx = CreateMutexW(nullptr, TRUE, L"Vitality.SingleInstance");
    for (int tries = 0; justUpdated && GetLastError() == ERROR_ALREADY_EXISTS && tries < 100; tries++) {   // the old version is still closing
        if (mtx) CloseHandle(mtx); Sleep(100); mtx = CreateMutexW(nullptr, TRUE, L"Vitality.SingleInstance");
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND ex = FindWindowW(L"VitalityWnd", nullptr);
        if (ex && !argFile.empty()) {
            COPYDATASTRUCT cd; cd.dwData = 0x5654; cd.cbData = (DWORD)((argFile.size() + 1) * sizeof(wchar_t)); cd.lpData = (void*)argFile.c_str();
            SendMessageW(ex, WM_COPYDATA, 0, (LPARAM)&cd);
        } else if (ex) PostMessageW(ex, WM_COMMAND, 9001, 0);
        return 0;
    }
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    {
        typedef BOOL (WINAPI *PFN_SPDAC)(HANDLE);
        PFN_SPDAC spdac = (PFN_SPDAC)GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetProcessDpiAwarenessContext");
        if (!spdac || !spdac((HANDLE)(LONG_PTR)-4)) SetProcessDPIAware();
        HMODULE shc = LoadLibraryW(L"shcore.dll");
        if (shc) pGetDpiForMonitor = (PFN_GDFM)GetProcAddress(shc, "GetDpiForMonitor");
    }
    // Graphics debug mode (Debug builds, or --gfxdebug): Direct2D and Direct3D check every call and, under the Visual Studio
    // debugger, stop right on the line that misuses them (instead of crashing later somewhere inside Windows).
    D2D1_FACTORY_OPTIONS fo; fo.debugLevel = GfxDebug() ? D2D1_DEBUG_LEVEL_INFORMATION : D2D1_DEBUG_LEVEL_NONE;
    if (fo.debugLevel != D2D1_DEBUG_LEVEL_NONE) {
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, __uuidof(ID2D1Factory), &fo, (void**)&gD2D))) { gD2D = nullptr; gGfxD2D = -1; }   // (needs the Windows SDK's debug layer)
        else gGfxD2D = 1;
    }
    if ((!gD2D && FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, __uuidof(ID2D1Factory), nullptr, (void**)&gD2D))) ||
        // Our own (isolated) DirectWrite factory, not Windows' shared one: the memory watch caught DirectWrite
        // unlocking a lock at the shared factory's address while Direct2D drew text (the cause of the crashes).
        (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_ISOLATED, __uuidof(IDWriteFactory), (IUnknown**)&gDW)) &&
         FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown**)&gDW)))) {
        MessageBoxW(nullptr, L"Direct2D is not available on this PC.", L"Vitality", MB_ICONERROR); return 1;
    }
    if (SUCCEEDED(gD2D->CreatePathGeometry(&gTri))) {
        ID2D1GeometrySink* sk = nullptr;
        if (SUCCEEDED(gTri->Open(&sk))) {
            sk->BeginFigure(D2D1::Point2F(-5, 0), D2D1_FIGURE_BEGIN_FILLED);
            sk->AddLine(D2D1::Point2F(5, 0)); sk->AddLine(D2D1::Point2F(0, 5.5f));
            sk->EndFigure(D2D1_FIGURE_END_CLOSED); sk->Close(); sk->Release();
        }
    }
    gD2D->QueryInterface(__uuidof(ID2D1Factory1), (void**)&gD2D1);
    gD2D->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND), nullptr, 0, &gRound);
    {   // diagnostics for the DirectWrite crash (see "memory watch"): our own factory, and Windows' shared one that Direct2D uses
        static IDWriteFactory* shared = nullptr;                        // (kept for the whole run so the watched object stays alive)
        DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown**)&shared);
        WatchArm(gDW, shared);
    }

    for (int i = 0; i < NB; i++) { DEF_MOD[i] = BINDS[i].mod; DEF_VK[i] = BINDS[i].vk; }
    CalResetAll();
    gIni = PickIniPath();

    InitMonitors(); ScanHdr(); InitNvapi(); InitAdl(); LoadMag();
    InitializeCriticalSection(&gCS);
    gEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    gWorkerReady = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    gWorker = CreateThread(nullptr, 0, Worker, nullptr, 0, &gWorkerTid);
    if (gWorker) WaitForSingleObject(gWorkerReady, 3000);
    LoadIni();
    FontsInit();
    RememberModes();
    if (gGuardOn) GuardArm();
    gStartup = GetStartup();
    gNavSp.x = NAVY + NAV_SLOT[gPage] * NAVS; gTabSp.x = SPX + 30 + STAB_SLOT[gSetTab] * 120.f; gCTabSp.x = CSLOT[gCTab] * CW; gCPillSp.x = 14.f + CSLOT[gCTab] * CTW;

    {
        POINT o0 = { 0, 0 }; float ps = MonScale(MonitorFromPoint(o0, MONITOR_DEFAULTTOPRIMARY));
        int big = std::max(32, (int)lroundf(32.f * ps)), sm = std::max(16, (int)lroundf(16.f * ps));
        gIcon = (HICON)LoadImageW(hi, MAKEINTRESOURCEW(1), IMAGE_ICON, big, big, 0);
        gIconSm = (HICON)LoadImageW(hi, MAKEINTRESOURCEW(1), IMAGE_ICON, sm, sm, 0);
        if (!gIcon) gIcon = MakeIcon(64);
        if (!gIconSm) gIconSm = MakeIcon(sm);
    }
    srand(GetTickCount());
    for (auto& p : PT) { p.x = Rnd() * W; p.y = Rnd() * H; p.vy = 5.f + Rnd() * 13.f; p.r = 0.6f + Rnd() * 1.5f; p.a = 0.05f + Rnd() * 0.16f; p.ph = Rnd() * 6.28f; p.f = 0.3f + Rnd() * 0.8f; }

    WNDCLASSEXW wc; memset(&wc, 0, sizeof wc); wc.cbSize = sizeof wc;
    wc.style = CS_DROPSHADOW | CS_DBLCLKS; wc.lpfnWndProc = WndProc; wc.hInstance = hi; wc.lpszClassName = L"VitalityWnd";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW); wc.hbrBackground = nullptr;
    wc.hIcon = gIcon ? gIcon : LoadIconW(nullptr, IDI_APPLICATION); wc.hIconSm = gIconSm ? gIconSm : wc.hIcon;
    RegisterClassExW(&wc);
    WNDCLASSW lc; memset(&lc, 0, sizeof lc);
    lc.lpfnWndProc = LayerProc; lc.hInstance = hi; lc.lpszClassName = L"VitalityLayer"; lc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassW(&lc);

    POINT origin = { 0, 0 };
    HMONITOR pm = MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
    gS = FitScale(pm);
    MONITORINFO pmi; pmi.cbSize = sizeof pmi; GetMonitorInfoW(pm, &pmi);
    RECT wa = pmi.rcWork;
    gPW = (int)(LWd() * gS + 0.5f); gPH = (int)(LHt() * gS + 0.5f);
    int x = wa.left + ((wa.right - wa.left) - gPW) / 2, y = wa.top + ((wa.bottom - wa.top) - gPH) / 2;
    {
        HMODULE dcm = LoadLibraryW(L"dcomp.dll");
        gComp = dcm && GetProcAddress(dcm, "DCompositionCreateDevice");
    }
    HWND win = CreateWindowExW(gComp ? 0x00200000L /* WS_EX_NOREDIRECTIONBITMAP */ : 0, L"VitalityWnd", L"Vitality", WS_POPUP | WS_MINIMIZEBOX | WS_SYSMENU | WS_CLIPCHILDREN,
        x, y, gPW, gPH, nullptr, nullptr, hi, nullptr);
    CreateMainRT();
    ApplyBackdrop();
    for (int st = 0; st < 4; st++) { IDWriteTextLayout* l = Lay(L"Vitality 0123456789% Aa", 13, st, 400, 20, 0, 0, 0); if (l) { DWRITE_TEXT_METRICS mt; l->GetMetrics(&mt); } }
    {   // render every page once off-screen so first visits are instant
        bool c0 = gCompact;
        gCompact = false;
        for (int p = 0; p < NPAGES; p++) { gPage = p; gPageT = 1.f; gPageClock = 10.f; RenderMain(); }
        gSettings = true; gSetSp.x = 1.f;
        for (int t = 0; t < 6; t++) { gSetTab = t; gTabClock = 10.f; RenderMain(); }
        gSettings = false; gSetSp.x = 0.f; gSetTab = 1; gPage = 0; gPageT = 0.f;
        gCompact = true; RenderMain();
        gCompact = c0; gPageClock = 0.f; gIntroT = 0.f;
    }

    LT.lw = TW; LT.lh = TH;
    LT.h = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        L"VitalityLayer", L"", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, hi, nullptr);

    HMODULE dw = LoadLibraryW(L"dwmapi.dll");
    typedef HRESULT (WINAPI *PFN_Dwm)(HWND, DWORD, LPCVOID, DWORD);
    typedef HRESULT (WINAPI *PFN_Flush)();
    PFN_Dwm dwmSet = dw ? (PFN_Dwm)GetProcAddress(dw, "DwmSetWindowAttribute") : nullptr;
    PFN_Flush dwmFlush = dw ? (PFN_Flush)GetProcAddress(dw, "DwmFlush") : nullptr;
    if (dwmSet) { int round = 2; dwmSet(win, 33, &round, sizeof round); }

    bool hidden = ((cmd && wcsstr(cmd, L"/min")) || gStartHidden) && argFile.empty();
    if (!argFile.empty()) ImportFile(argFile);
    if (hidden) { gShowTarget = 0; gShowT = 0.f; }
    else { ShowWindow(win, SW_SHOW); SetForegroundWindow(win); }

    LARGE_INTEGER fq, last, now; QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&last);
    {   // after an update: remove the previous exe and say so
        wchar_t exe[MAX_PATH] = {}; GetModuleFileNameW(nullptr, exe, MAX_PATH);
        DeleteFileW((std::wstring(exe) + L".old").c_str());
        if (wcsstr(GetCommandLineW(), L"--updated")) { gUpdState = 1; ShowToast(L"UPDATED", std::wstring(L"You're on ") + APP_VER, -1.f); }
        if (GfxDebug()) {                                               // say plainly whether the checkers are on (pop-up + Visual Studio's Output window)
            auto st = [](int v) { return v == 1 ? L"ON" : v == -1 ? L"MISSING" : L"OFF"; };
            std::wstring m = std::wstring(L"Direct2D check ") + st(gGfxD2D) + L"  |  Direct3D check " + st(gGfxD3D);
            ShowToast(L"GRAPHICS DEBUG", m, -1.f);
            OutputDebugStringW((L"\n===== Vitality graphics debug: " + m + L" =====\n").c_str());
        }
    }
    MSG msg;
    bool wantFrame = true;
    for (;;) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) goto done;
            TranslateMessage(&msg); DispatchMessageW(&msg);
        }
        bool vis = IsWindowVisible(win) && !IsIconic(win);
        {   // hidden or minimized: stop every visual effect and get out of the game's way; back to normal the moment it opens
            static bool lastVis = true;
            if (vis != lastVis) {
                lastVis = vis;
                SetPriorityClass(GetCurrentProcess(), vis ? NORMAL_PRIORITY_CLASS : BELOW_NORMAL_PRIORITY_CLASS);
                typedef BOOL (WINAPI *PFN_SPI)(HANDLE, int, LPVOID, DWORD);
                static PFN_SPI spi = (PFN_SPI)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetProcessInformation");
                if (spi) { struct { ULONG ver, mask, state; } pt = { 1, 1, vis ? 0u : 1u }; spi(GetCurrentProcess(), 4 /* ProcessPowerThrottling */, &pt, sizeof pt); }
                if (vis) gDirty = true;
            }
        }
        InterlockedExchange(&gVidPause, (vis && BdActive() && gBgSel == 0) ? 0 : 1);   // a backdrop video only plays when it can be seen
        if (vis && wantFrame && gUseSwap && gSwapWait) {
            WaitForSingleObjectEx(gSwapWait, 100, TRUE);        // paced exactly one frame per refresh
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) goto done;
                TranslateMessage(&msg); DispatchMessageW(&msg);
            }
            vis = IsWindowVisible(win) && !IsIconic(win);
        }
        QueryPerformanceCounter(&now);
        float dt = std::min(0.05f, (float)((double)(now.QuadPart - last.QuadPart) / (double)fq.QuadPart)); last = now;
        gTime += dt;
        bool liveBusy = UpdateLive(dt);
        if (vis) Update(dt);
        bool fbusy = UpdateFloat(dt);
        bool zbusy = ZoomUpdate(dt);
        bool xbusy = XhairUpdate();
        bool ambient = vis && gAmbient && gAnim && GetForegroundWindow() == win;
        bool rendered = false;
        if (vis && (gDirty || gBusy || ambient || liveBusy)) {
            if (!gHwndRT && !gUseSwap) CreateMainRT();
            gDirty = false;
            LARGE_INTEGER t0, t1; QueryPerformanceCounter(&t0);
            RenderMain();
            QueryPerformanceCounter(&t1);
            rendered = true;
            bool paced = gUseSwap && gSwapWait;
            if (!paced && (double)(t1.QuadPart - t0.QuadPart) / (double)fq.QuadPart < 0.002) { if (dwmFlush) dwmFlush(); else Sleep(8); }
        }
        wantFrame = vis && (gDirty || gBusy || ambient || liveBusy);
        if (!rendered) {
            if (liveBusy || fbusy || zbusy || xbusy) { if (dwmFlush) dwmFlush(); else Sleep(8); }
            else { WaitMessage(); QueryPerformanceCounter(&last); wantFrame = true; }
        }
    }
done:
    VidStop(400);
    if (mtx) CloseHandle(mtx);
    // Settings are saved and the screens restored by now. End here instead of running global destructors,
    // which could race a helper thread that is still finishing (a classic crash on exit).
    TerminateProcess(GetCurrentProcess(), 0);
    return 0;
}
