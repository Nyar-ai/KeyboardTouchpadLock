/*
 * KeyboardTouchpadLock — Windows 11 键盘 + 触摸板锁定小工具
 *
 * 键盘：WH_KEYBOARD_LL 吞物理键；Space+Esc 同时按下解锁（钩子内自跟踪）。
 * 触摸板：锁定时关闭触摸板本身（先 Ctrl+Win+F24 系统开关，失败再 CM_Disable_DevNode）。
 *         锁定期间不安装 WH_MOUSE_LL，不用时间窗吞鼠标。
 * 外接鼠标：不碰；不锁屏、不用 BlockInput。
 *
 * 许可：原创实现，未复制 GPL 代码。
 */

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define _WIN32_WINNT 0x0602

#include <windows.h>
#include <shellapi.h>
#include <commctrl.h>
#include <shlobj.h>
#include <cfgmgr32.h>

#include <gdiplus.h>
#include <io.h>
#include <fcntl.h>

#include "../res/resource.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <set>
#include <algorithm>
#include <cmath>

/* -------------------------------------------------------------------------- */
/* 常量                                                                        */
/* -------------------------------------------------------------------------- */

static const wchar_t kAppName[] = L"KeyboardTouchpadLock";
static const wchar_t kWndClass[] = L"KTLockHiddenWnd";
static const wchar_t kBtnClass[] = L"KTLockUnlockBtn";
static const wchar_t kConfigName[] = L"ktlock_pos.ini";
static const wchar_t kRestoreName[] = L"ktlock_restore.ini";
static const wchar_t kMutexMain[] = L"Local\\KeyboardTouchpadLock_Single";

static const UINT WMAPP_TRAY = WM_APP + 1;
static const UINT WMAPP_UNLOCK = WM_APP + 2;
static const UINT ID_TRAY_LOCK = 1001;
static const UINT ID_TRAY_UNLOCK = 1002;
static const UINT ID_TRAY_EXIT = 1003;
static const UINT ID_TRAY_LISTDEV = 1004;

/* 设计尺寸：100% 缩放（96 DPI）下的逻辑像素 */
static const int kBtnDesignW = 112;
static const int kBtnDesignH = 48;
static const int kBtnDesignKnobD = 36; /* 圆钮直径 */
static const int kBtnDesignInset = 6;  /* 圆钮距胶囊内侧 */
static const int kBtnDesignBorder = 2;
static const int kBtnDesignDragThresh = 3;
static const float kLockShapeRatio = 0.80f; /* 锁形状相对原设计的比例，闭合和打开都留在圆钮内 */

static const int kAnimMoveMs = 280;
static const int kAnimHoldMs = 140; /* 右侧停住，打开锁可见 */
static const int kAnimFadeMs = 180;
static const UINT_PTR kAnimTimerId = 1;

static const COLORREF kBtnFill = RGB(30, 41, 59);
static const COLORREF kBtnOrange = RGB(251, 146, 60);
static const COLORREF kBtnLockDark = RGB(15, 23, 42);

#ifndef WM_DPICHANGED
#define WM_DPICHANGED 0x02E0
#endif
#ifndef USER_DEFAULT_SCREEN_DPI
#define USER_DEFAULT_SCREEN_DPI 96
#endif
#ifndef MDT_EFFECTIVE_DPI
#define MDT_EFFECTIVE_DPI 0
#endif
#ifndef MONITOR_DEFAULTTONEAREST
#define MONITOR_DEFAULTTONEAREST 2
#endif

static const USHORT kUsagePageDigitizer = 0x0D;
static const USHORT kUsageTouchPad = 0x05;
#ifndef SPI_GETTOUCHPADPARAMETERS
#define SPI_GETTOUCHPADPARAMETERS 0x00AE
#endif
#ifndef TOUCHPAD_PARAMETERS_VERSION_1
#define TOUCHPAD_PARAMETERS_VERSION_1 1
#endif

/*
 * 与 winuser.h TOUCHPAD_PARAMETERS_V1 对齐（只读 GET；失败则忽略 SPI）。
 * 位域按文档：两段 BOOL:1 字段各打包进一个 DWORD，touchpadEnabled 是第一段第 4 位。
 */
struct TouchpadParametersV1 {
  UINT versionNumber;
  UINT maxSupportedContacts;
  UINT legacyTouchpadFeatures;
  UINT touchpadPresent : 1;
  UINT legacyTouchpadPresent : 1;
  UINT externalMousePresent : 1;
  UINT touchpadEnabled : 1;
  UINT touchpadActive : 1;
  UINT feedbackSupported : 1;
  UINT clickForceSupported : 1;
  UINT Reserved1 : 25;
  UINT allowActiveWhenMousePresent : 1;
  UINT feedbackEnabled : 1;
  UINT tapEnabled : 1;
  UINT tapAndDragEnabled : 1;
  UINT twoFingerTapEnabled : 1;
  UINT rightClickZoneEnabled : 1;
  UINT mouseAccelSettingHonored : 1;
  UINT panEnabled : 1;
  UINT zoomEnabled : 1;
  UINT scrollDirectionReversed : 1;
  UINT Reserved2 : 22;
  UINT sensitivityLevel;
  UINT cursorSpeed;
  UINT feedbackIntensity;
  UINT clickForceSensitivity;
  UINT rightClickZoneWidth;
  UINT rightClickZoneHeight;
};

enum class TpMethod { None = 0, Sys = 1, Dev = 2 };
enum class MarkerPhase { None = 0, Preparing = 1, Confirmed = 2 };
enum class TpState { Unknown = 0, Off = 1, On = 2 };

/* 第一档结果：只有 FailedNoEffect 才允许尝试第二档 */
enum class SysDisableResult {
  SuccessAlreadyOff, /* 用户本来关着，未切换 */
  SuccessTurnedOff,  /* 我们切换并确认已关 */
  FailedNoEffect,    /* 未发送，或发送后仍确认是开 → 可试第二档 */
  FailedAmbiguous    /* 已发送但回读 Unknown：不试第二档，保留标记 */
};

/* -------------------------------------------------------------------------- */
/* 全局状态                                                                    */
/* -------------------------------------------------------------------------- */

static HINSTANCE g_hInst = nullptr;
static HWND g_hwndMain = nullptr;
static HWND g_hwndBtn = nullptr;
static HHOOK g_kbHook = nullptr;
static NOTIFYICONDATAW g_nid = {};
static bool g_trayAdded = false;
static volatile bool g_locked = false;
static HPOWERNOTIFY g_powerNotify = nullptr;
static HANDLE g_watchdogProcess = nullptr;

static volatile bool g_spaceDown = false;
static volatile bool g_escDown = false;
static volatile bool g_suppressSpaceUntilUp = false;
static volatile bool g_suppressEscUntilUp = false;

static bool g_btnDragging = false;
static bool g_btnMoved = false;
static POINT g_btnDragStart = {};
static RECT g_btnStartRect = {};
static int g_btnX = -1;
static int g_btnY = -1;

enum class BtnAnimPhase { None = 0, Move = 1, Hold = 2, Fade = 3 };
static BtnAnimPhase g_animPhase = BtnAnimPhase::None;
static DWORD g_animPhaseStart = 0;
static bool g_animActive = false;
static UINT g_btnDpi = USER_DEFAULT_SCREEN_DPI;
static HICON g_trayIcon = nullptr;
static ULONG_PTR g_gdiplusToken = 0;

static std::vector<HANDLE> g_touchpadMouseDevices;
static std::vector<HANDLE> g_touchpadDigitizerDevices;

/* 与 ktlock_restore.ini 同步的会话状态 */
static bool g_tpNeedRestore = false;
static TpMethod g_tpMethod = TpMethod::None;
static MarkerPhase g_tpPhase = MarkerPhase::None;
static std::vector<std::wstring> g_disabledInstanceIds;

/* -------------------------------------------------------------------------- */
/* 工具                                                                        */
/* -------------------------------------------------------------------------- */

static std::wstring GetExeDir() {
  wchar_t path[MAX_PATH] = {};
  GetModuleFileNameW(nullptr, path, MAX_PATH);
  std::wstring p(path);
  size_t pos = p.find_last_of(L"\\/");
  if (pos == std::wstring::npos) return L".";
  return p.substr(0, pos);
}

static std::wstring GetExePath() {
  wchar_t path[MAX_PATH] = {};
  GetModuleFileNameW(nullptr, path, MAX_PATH);
  return path;
}

static std::wstring ConfigPath() {
  return GetExeDir() + L"\\" + kConfigName;
}

static std::wstring RestorePath() {
  return GetExeDir() + L"\\" + kRestoreName;
}

static void HideIniIfPresent(const std::wstring& path) {
  DWORD attrs = GetFileAttributesW(path.c_str());
  if (attrs == INVALID_FILE_ATTRIBUTES) return;
  if (attrs & FILE_ATTRIBUTE_HIDDEN) return;
  /* 只加隐藏位，保留其他属性；失败不影响锁定/恢复 */
  SetFileAttributesW(path.c_str(), attrs | FILE_ATTRIBUTE_HIDDEN);
}

static void HideConfigFilesIfPresent() {
  HideIniIfPresent(ConfigPath());
  HideIniIfPresent(RestorePath());
}

/*
 * 覆盖写入 ini：已存在时 OPEN_EXISTING + 截断，保留隐藏等原属性；
 * 不存在时 CREATE_ALWAYS。写完后由调用方再设隐藏。
 * 盒子上无法用 Wine 实机验证隐藏覆盖；采用保留属性的打开方式作为首选。
 */
static FILE* OpenIniForRewrite(const std::wstring& path) {
  DWORD attrs = GetFileAttributesW(path.c_str());
  HANDLE h = INVALID_HANDLE_VALUE;
  if (attrs == INVALID_FILE_ATTRIBUTES) {
    h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  } else {
    h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
      if (SetFilePointer(h, 0, nullptr, FILE_BEGIN) == INVALID_SET_FILE_POINTER ||
          !SetEndOfFile(h)) {
        CloseHandle(h);
        return nullptr;
      }
    }
  }
  if (h == INVALID_HANDLE_VALUE) return nullptr;
  int fd = _open_osfhandle(reinterpret_cast<intptr_t>(h), _O_WRONLY);
  if (fd == -1) {
    CloseHandle(h);
    return nullptr;
  }
  FILE* f = _fdopen(fd, "w");
  if (!f) {
    _close(fd);
    return nullptr;
  }
  return f;
}

static void LoadBtnPos() {
  g_btnX = -1;
  g_btnY = -1;
  FILE* f = _wfopen(ConfigPath().c_str(), L"r");
  if (!f) return;
  int x = 0, y = 0;
  if (fwscanf(f, L"x=%d\ny=%d", &x, &y) == 2) {
    g_btnX = x;
    g_btnY = y;
  }
  fclose(f);
}

static void SaveBtnPos() {
  if (!g_hwndBtn) return;
  RECT rc = {};
  GetWindowRect(g_hwndBtn, &rc);
  g_btnX = rc.left;
  g_btnY = rc.top;
  FILE* f = OpenIniForRewrite(ConfigPath());
  if (!f) return;
  if (fwprintf(f, L"x=%d\ny=%d\n", g_btnX, g_btnY) < 0) {
    fclose(f);
    return;
  }
  if (fclose(f) != 0) return;
  HideIniIfPresent(ConfigPath());
}

/* -------------------------------------------------------------------------- */
/* DPI（按名字动态查找；目标版本仍是 0x0602，不抬高）                            */
/* -------------------------------------------------------------------------- */

typedef UINT (WINAPI* PFN_GetDpiForWindow)(HWND);
typedef HRESULT (WINAPI* PFN_GetDpiForMonitor)(HMONITOR, int, UINT*, UINT*);

static PFN_GetDpiForWindow DynGetDpiForWindow() {
  static PFN_GetDpiForWindow fn =
      (PFN_GetDpiForWindow)(void*)GetProcAddress(GetModuleHandleW(L"user32.dll"),
                                                 "GetDpiForWindow");
  return fn;
}

static PFN_GetDpiForMonitor DynGetDpiForMonitor() {
  static PFN_GetDpiForMonitor fn = nullptr;
  static bool tried = false;
  if (!tried) {
    tried = true;
    HMODULE mod = LoadLibraryW(L"shcore.dll");
    if (mod) {
      fn = (PFN_GetDpiForMonitor)(void*)GetProcAddress(mod, "GetDpiForMonitor");
    }
  }
  return fn;
}

static UINT DpiFromMonitor(HMONITOR mon) {
  if (!mon) return USER_DEFAULT_SCREEN_DPI;
  PFN_GetDpiForMonitor getMon = DynGetDpiForMonitor();
  if (getMon) {
    UINT dx = 0, dy = 0;
    if (SUCCEEDED(getMon(mon, MDT_EFFECTIVE_DPI, &dx, &dy)) && dx > 0)
      return dx;
  }
  return USER_DEFAULT_SCREEN_DPI;
}

static UINT GetDpiForPoint(POINT pt) {
  HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
  return DpiFromMonitor(mon);
}

static UINT GetDpiForHwnd(HWND hwnd) {
  if (hwnd && IsWindow(hwnd)) {
    PFN_GetDpiForWindow getWnd = DynGetDpiForWindow();
    if (getWnd) {
      UINT d = getWnd(hwnd);
      if (d > 0) return d;
    }
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    return DpiFromMonitor(mon);
  }
  return USER_DEFAULT_SCREEN_DPI;
}

static int ScaleDesignPx(int designPx, UINT dpi) {
  return (int)((designPx * (int)dpi + USER_DEFAULT_SCREEN_DPI / 2) /
               USER_DEFAULT_SCREEN_DPI);
}

static float DpiScaleFactor(UINT dpi) {
  return (float)dpi / (float)USER_DEFAULT_SCREEN_DPI;
}

static void GetBtnPixelSize(UINT dpi, int* outW, int* outH) {
  *outW = ScaleDesignPx(kBtnDesignW, dpi);
  *outH = ScaleDesignPx(kBtnDesignH, dpi);
}

static void GetMonitorWorkAreaFromPoint(POINT pt, RECT* outWa) {
  HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
  MONITORINFO mi = {};
  mi.cbSize = sizeof(mi);
  if (mon && GetMonitorInfoW(mon, &mi)) {
    *outWa = mi.rcWork;
    return;
  }
  SystemParametersInfoW(SPI_GETWORKAREA, 0, outWa, 0);
}

static void ClampBtnToWorkArea(int& x, int& y, int w, int h) {
  POINT anchor = {x + w / 2, y + h / 2};
  RECT wa = {};
  GetMonitorWorkAreaFromPoint(anchor, &wa);
  if (x < wa.left) x = wa.left;
  if (y < wa.top) y = wa.top;
  if (x + w > wa.right) x = wa.right - w;
  if (y + h > wa.bottom) y = wa.bottom - h;
  /* 若工作区比开关还小，贴左上，避免负宽 */
  if (x < wa.left) x = wa.left;
  if (y < wa.top) y = wa.top;
}

static bool WideContainsI(const std::wstring& hay, const wchar_t* needle) {
  std::wstring h = hay;
  std::wstring n = needle;
  for (auto& c : h) c = (wchar_t)towlower(c);
  for (auto& c : n) c = (wchar_t)towlower(c);
  return h.find(n) != std::wstring::npos;
}

/* -------------------------------------------------------------------------- */
/* 恢复标记                                                                    */
/* -------------------------------------------------------------------------- */

struct RestoreMarker {
  bool owned = false;
  MarkerPhase phase = MarkerPhase::None;
  bool needRestore = false;
  TpMethod method = TpMethod::None;
  std::vector<std::wstring> instanceIds;
};

static void ClearRestoreMarkerMemory() {
  g_tpNeedRestore = false;
  g_tpMethod = TpMethod::None;
  g_tpPhase = MarkerPhase::None;
  g_disabledInstanceIds.clear();
}

/* 只有确认已恢复或不需要恢复才允许调用 */
static void ClearRestoreMarker() {
  DeleteFileW(RestorePath().c_str());
  ClearRestoreMarkerMemory();
}

static bool WriteRestoreMarker(MarkerPhase phase, bool needRestore, TpMethod method,
                               const std::vector<std::wstring>& ids) {
  FILE* f = OpenIniForRewrite(RestorePath());
  if (!f) return false;
  fwprintf(f, L"version=2\n");
  fwprintf(f, L"owned=1\n");
  const wchar_t* ph = L"none";
  if (phase == MarkerPhase::Preparing) ph = L"preparing";
  else if (phase == MarkerPhase::Confirmed) ph = L"confirmed";
  fwprintf(f, L"phase=%ls\n", ph);
  fwprintf(f, L"need_restore=%d\n", needRestore ? 1 : 0);
  const wchar_t* m = L"none";
  if (method == TpMethod::Sys) m = L"sys";
  else if (method == TpMethod::Dev) m = L"dev";
  fwprintf(f, L"method=%ls\n", m);
  fwprintf(f, L"count=%d\n", (int)ids.size());
  for (size_t i = 0; i < ids.size(); ++i) {
    fwprintf(f, L"id%u=%ls\n", (unsigned)i, ids[i].c_str());
  }
  if (fclose(f) != 0) return false;
  HideIniIfPresent(RestorePath());
  g_tpPhase = phase;
  g_tpNeedRestore = needRestore;
  g_tpMethod = method;
  g_disabledInstanceIds = ids;
  return true;
}

static RestoreMarker ReadRestoreMarker() {
  RestoreMarker m;
  FILE* f = _wfopen(RestorePath().c_str(), L"r");
  if (!f) return m;
  wchar_t line[1024];
  while (fgetws(line, 1024, f)) {
    size_t len = wcslen(line);
    while (len && (line[len - 1] == L'\n' || line[len - 1] == L'\r')) {
      line[--len] = 0;
    }
    if (wcsncmp(line, L"owned=", 6) == 0) {
      m.owned = _wtoi(line + 6) != 0;
    } else if (wcsncmp(line, L"phase=", 6) == 0) {
      if (wcscmp(line + 6, L"preparing") == 0 || wcscmp(line + 6, L"p") == 0)
        m.phase = MarkerPhase::Preparing;
      else if (wcscmp(line + 6, L"confirmed") == 0 || wcscmp(line + 6, L"c") == 0)
        m.phase = MarkerPhase::Confirmed;
      else m.phase = MarkerPhase::None;
    } else if (wcsncmp(line, L"need_restore=", 13) == 0) {
      m.needRestore = _wtoi(line + 13) != 0;
    } else if (wcsncmp(line, L"changed=", 8) == 0) {
      /* 兼容旧版标记字段 */
      m.needRestore = _wtoi(line + 8) != 0;
      if (m.phase == MarkerPhase::None) m.phase = MarkerPhase::Confirmed;
    } else if (wcsncmp(line, L"method=", 7) == 0) {
      if (wcscmp(line + 7, L"sys") == 0 || wcscmp(line + 7, L"s") == 0)
        m.method = TpMethod::Sys;
      else if (wcscmp(line + 7, L"dev") == 0 || wcscmp(line + 7, L"d") == 0)
        m.method = TpMethod::Dev;
      else m.method = TpMethod::None;
    } else if (wcsncmp(line, L"count=", 6) == 0) {
      int count = _wtoi(line + 6);
      if (count < 0) count = 0;
      if (count > 64) count = 64;
      m.instanceIds.resize((size_t)count);
    } else if (wcsncmp(line, L"id", 2) == 0) {
      wchar_t* eq = wcschr(line, L'=');
      if (!eq) continue;
      int idx = _wtoi(line + 2);
      if (idx < 0) continue;
      if (idx >= (int)m.instanceIds.size()) m.instanceIds.resize((size_t)idx + 1);
      m.instanceIds[(size_t)idx] = eq + 1;
    }
  }
  fclose(f);
  return m;
}

/* -------------------------------------------------------------------------- */
/* 设备路径 / 名称                                                             */
/* -------------------------------------------------------------------------- */

static std::wstring HardwareKeyFromPath(const std::wstring& path) {
  size_t pos = path.find(L"HID#");
  if (pos == std::wstring::npos) {
    pos = path.find(L"hid#");
    if (pos == std::wstring::npos) return L"";
  }
  pos += 4;
  size_t end = path.find(L"#", pos);
  std::wstring mid =
      path.substr(pos, end == std::wstring::npos ? std::wstring::npos : end - pos);
  size_t cut = mid.find(L"&MI_");
  if (cut == std::wstring::npos) cut = mid.find(L"&Mi_");
  if (cut == std::wstring::npos) cut = mid.find(L"&COL");
  if (cut == std::wstring::npos) cut = mid.find(L"&Col");
  if (cut == std::wstring::npos) cut = mid.find(L"&col");
  if (cut != std::wstring::npos) mid = mid.substr(0, cut);
  for (auto& c : mid) c = (wchar_t)towupper(c);
  return mid;
}

static std::wstring InstanceIdFromDevicePath(const std::wstring& path) {
  if (path.size() < 4) return L"";
  std::wstring s = path;
  if (s.rfind(L"\\\\?\\", 0) == 0) s = s.substr(4);
  else if (s.rfind(L"\\??\\", 0) == 0) s = s.substr(4);
  size_t brace = s.rfind(L"#{");
  if (brace != std::wstring::npos) s = s.substr(0, brace);
  for (auto& c : s) {
    if (c == L'#') c = L'\\';
  }
  return s;
}

static bool LooksLikeTouchpadName(const std::wstring& name) {
  static const wchar_t* strong[] = {
      L"touchpad", L"touch pad", L"touch_pad", L"trackpad", L"track pad",
      L"synaptics", L"elantech", L"elan pointing", L"elan input",
      L"alps pointing", L"precision touchpad", L"precision touch pad",
      L"hid-compliant touch pad", L"compatible touch pad", nullptr};
  for (int i = 0; strong[i]; ++i) {
    if (WideContainsI(name, strong[i])) return true;
  }
  return false;
}

static std::wstring GetRawDeviceName(HANDLE hDevice) {
  UINT size = 0;
  GetRawInputDeviceInfoW(hDevice, RIDI_DEVICENAME, nullptr, &size);
  if (size == 0) return L"";
  std::wstring name(size, L'\0');
  if (GetRawInputDeviceInfoW(hDevice, RIDI_DEVICENAME, &name[0], &size) ==
      (UINT)-1) {
    return L"";
  }
  while (!name.empty() && name.back() == L'\0') name.pop_back();
  return name;
}

static bool GetHidUsage(HANDLE hDevice, USHORT* page, USHORT* usage) {
  RID_DEVICE_INFO info = {};
  info.cbSize = sizeof(info);
  UINT cb = sizeof(info);
  if (GetRawInputDeviceInfoW(hDevice, RIDI_DEVICEINFO, &info, &cb) == (UINT)-1)
    return false;
  if (info.dwType != RIM_TYPEHID) return false;
  *page = info.hid.usUsagePage;
  *usage = info.hid.usUsage;
  return true;
}

static bool HandleInList(const std::vector<HANDLE>& list, HANDLE h) {
  for (HANDLE x : list) {
    if (x == h) return true;
  }
  return false;
}

static void RefreshTouchpadDeviceLists() {
  g_touchpadMouseDevices.clear();
  g_touchpadDigitizerDevices.clear();

  UINT n = 0;
  GetRawInputDeviceList(nullptr, &n, sizeof(RAWINPUTDEVICELIST));
  if (n == 0) return;
  std::vector<RAWINPUTDEVICELIST> list(n);
  UINT got = GetRawInputDeviceList(list.data(), &n, sizeof(RAWINPUTDEVICELIST));
  if (got == (UINT)-1) return;

  std::set<std::wstring> touchpadHardwareKeys;

  for (UINT i = 0; i < got; ++i) {
    HANDLE h = list[i].hDevice;
    std::wstring name = GetRawDeviceName(h);
    std::wstring key = HardwareKeyFromPath(name);

    if (list[i].dwType == RIM_TYPEHID) {
      USHORT page = 0, usage = 0;
      if (GetHidUsage(h, &page, &usage) && page == kUsagePageDigitizer &&
          usage == kUsageTouchPad) {
        g_touchpadDigitizerDevices.push_back(h);
        if (!key.empty()) touchpadHardwareKeys.insert(key);
      }
    }
    if (LooksLikeTouchpadName(name) && !key.empty()) {
      touchpadHardwareKeys.insert(key);
    }
  }

  for (UINT i = 0; i < got; ++i) {
    if (list[i].dwType != RIM_TYPEMOUSE) continue;
    HANDLE h = list[i].hDevice;
    std::wstring name = GetRawDeviceName(h);
    std::wstring key = HardwareKeyFromPath(name);
    bool isTp = false;
    if (!key.empty() && touchpadHardwareKeys.count(key)) isTp = true;
    if (LooksLikeTouchpadName(name)) isTp = true;
    if (isTp) g_touchpadMouseDevices.push_back(h);
  }
}

/*
 * 第二档识别：必须有 Digitizer 0x0D/0x05，且全部落在唯一硬件键上。
 * 带上同键兄弟鼠标集合。无 Digitizer 或键不唯一 → 失败，不用名称猜。
 */
static std::vector<std::wstring> IdentifyTouchpadInstanceIds() {
  RefreshTouchpadDeviceLists();

  UINT n = 0;
  GetRawInputDeviceList(nullptr, &n, sizeof(RAWINPUTDEVICELIST));
  if (n == 0) return {};
  std::vector<RAWINPUTDEVICELIST> list(n);
  UINT got = GetRawInputDeviceList(list.data(), &n, sizeof(RAWINPUTDEVICELIST));
  if (got == (UINT)-1) return {};

  std::set<std::wstring> digiKeys;
  std::vector<std::wstring> digiIds;

  for (UINT i = 0; i < got; ++i) {
    HANDLE h = list[i].hDevice;
    std::wstring name = GetRawDeviceName(h);
    std::wstring key = HardwareKeyFromPath(name);
    std::wstring iid = InstanceIdFromDevicePath(name);
    if (iid.empty()) continue;

    if (list[i].dwType == RIM_TYPEHID) {
      USHORT page = 0, usage = 0;
      if (GetHidUsage(h, &page, &usage) && page == kUsagePageDigitizer &&
          usage == kUsageTouchPad) {
        digiIds.push_back(iid);
        if (!key.empty()) digiKeys.insert(key);
      }
    }
  }

  if (digiIds.empty()) return {};
  /* 多个不同硬件键，或不存在可用硬件键 → 不唯一 */
  if (digiKeys.size() != 1) return {};

  const std::wstring onlyKey = *digiKeys.begin();
  std::vector<std::wstring> result;
  auto addUnique = [&result](const std::wstring& id) {
    if (std::find(result.begin(), result.end(), id) == result.end())
      result.push_back(id);
  };

  /* 只纳入属于该唯一硬件键的 Digitizer，避免空键节点混入 */
  for (UINT i = 0; i < got; ++i) {
    if (list[i].dwType != RIM_TYPEHID) continue;
    HANDLE h = list[i].hDevice;
    std::wstring name = GetRawDeviceName(h);
    if (HardwareKeyFromPath(name) != onlyKey) continue;
    USHORT page = 0, usage = 0;
    if (!GetHidUsage(h, &page, &usage) || page != kUsagePageDigitizer ||
        usage != kUsageTouchPad)
      continue;
    std::wstring iid = InstanceIdFromDevicePath(name);
    if (!iid.empty()) addUnique(iid);
  }
  if (result.empty()) return {};

  for (UINT i = 0; i < got; ++i) {
    if (list[i].dwType != RIM_TYPEMOUSE) continue;
    std::wstring name = GetRawDeviceName(list[i].hDevice);
    if (HardwareKeyFromPath(name) != onlyKey) continue;
    std::wstring iid = InstanceIdFromDevicePath(name);
    if (!iid.empty()) addUnique(iid);
  }
  return result;
}

/* -------------------------------------------------------------------------- */
/* 触摸板系统开关状态（只读）                                                    */
/* -------------------------------------------------------------------------- */

static bool ReadRegEnabled(HKEY root, TpState* out) {
  HKEY key = nullptr;
  LONG rc = RegOpenKeyExW(
      root,
      L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\PrecisionTouchPad\\Status",
      0, KEY_READ, &key);
  if (rc != ERROR_SUCCESS) return false;
  DWORD val = 0, type = 0, cb = sizeof(val);
  rc = RegQueryValueExW(key, L"Enabled", nullptr, &type, (LPBYTE)&val, &cb);
  RegCloseKey(key);
  if (rc != ERROR_SUCCESS || (type != REG_DWORD && type != REG_BINARY))
    return false;
  *out = (val != 0) ? TpState::On : TpState::Off;
  return true;
}

static bool ReadSpiTouchpadEnabled(TpState* out) {
  TouchpadParametersV1 p = {};
  p.versionNumber = TOUCHPAD_PARAMETERS_VERSION_1;
  if (!SystemParametersInfoW(SPI_GETTOUCHPADPARAMETERS, sizeof(p), &p, 0)) {
    return false;
  }
  *out = p.touchpadEnabled ? TpState::On : TpState::Off;
  return true;
}

static TpState ReadTouchpadSwitchState() {
  TpState states[3];
  bool ok[3] = {false, false, false};
  ok[0] = ReadRegEnabled(HKEY_LOCAL_MACHINE, &states[0]);
  ok[1] = ReadRegEnabled(HKEY_CURRENT_USER, &states[1]);
  ok[2] = ReadSpiTouchpadEnabled(&states[2]);

  TpState candidate = TpState::Unknown;
  bool have = false;
  for (int i = 0; i < 3; ++i) {
    if (!ok[i]) continue;
    if (!have) {
      candidate = states[i];
      have = true;
    } else if (states[i] != candidate) {
      return TpState::Unknown;
    }
  }
  return have ? candidate : TpState::Unknown;
}

static bool SendCtrlWinF24() {
  INPUT in[6] = {};
  auto setKey = [](INPUT& i, WORD vk, bool up) {
    i.type = INPUT_KEYBOARD;
    i.ki.wVk = vk;
    i.ki.dwFlags = up ? KEYEVENTF_KEYUP : 0;
  };
  setKey(in[0], VK_CONTROL, false);
  setKey(in[1], VK_LWIN, false);
  setKey(in[2], VK_F24, false);
  setKey(in[3], VK_F24, true);
  setKey(in[4], VK_LWIN, true);
  setKey(in[5], VK_CONTROL, true);
  return SendInput(6, in, sizeof(INPUT)) == 6;
}

/* 系统开关恢复：只有当前确实为关才切换；成功或已是开返回 true；Unknown/失败返回 false */
static bool TryEnableTouchpadSys() {
  TpState st = ReadTouchpadSwitchState();
  if (st == TpState::Unknown) return false;
  if (st == TpState::On) return true;
  if (!SendCtrlWinF24()) return false;
  Sleep(350);
  return ReadTouchpadSwitchState() == TpState::On;
}

/*
 * 第一档。调用方已先读原状态并写好 preparing 标记：
 *   原状态为开：preparing 即 need_restore=1（关闭前就标记“可能由本工具关掉”）；
 *   原状态为关：preparing need_restore=0；
 *   原状态未知：不调用本函数、不发送。
 */
static SysDisableResult TryDisableTouchpadSys(TpState before) {
  if (before == TpState::Unknown) return SysDisableResult::FailedNoEffect;
  if (before == TpState::Off) return SysDisableResult::SuccessAlreadyOff;

  if (!SendCtrlWinF24()) {
    /* 发送失败：只有确认仍为开才算没有关掉 */
    return ReadTouchpadSwitchState() == TpState::On
               ? SysDisableResult::FailedNoEffect
               : SysDisableResult::FailedAmbiguous;
  }
  Sleep(350);
  TpState after = ReadTouchpadSwitchState();
  if (after == TpState::Off) return SysDisableResult::SuccessTurnedOff;
  if (after == TpState::On) return SysDisableResult::FailedNoEffect;
  return SysDisableResult::FailedAmbiguous;
}

/* -------------------------------------------------------------------------- */
/* 设备节点禁用 / 启用（不加 CM_DISABLE_PERSIST）                                */
/* -------------------------------------------------------------------------- */

static bool LocateDevNode(const std::wstring& iid, DEVINST* dn) {
  return CM_Locate_DevNodeW(dn, const_cast<DEVINSTID_W>(iid.c_str()),
                            CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS;
}

static bool IsDevNodeDisabled(DEVINST dn) {
  ULONG status = 0, problem = 0;
  if (CM_Get_DevNode_Status(&status, &problem, dn, 0) != CR_SUCCESS) return false;
  return (status & DN_HAS_PROBLEM) && (problem == CM_PROB_DISABLED);
}

static bool IsInstanceDisabled(const std::wstring& iid) {
  DEVINST dn = 0;
  if (!LocateDevNode(iid, &dn)) return false;
  return IsDevNodeDisabled(dn);
}

/* 三态：Off=已禁用，On=未禁用，Unknown=定位不到或读状态失败 */
static TpState QueryInstanceDisabled(const std::wstring& iid) {
  DEVINST dn = 0;
  if (!LocateDevNode(iid, &dn)) return TpState::Unknown;
  ULONG status = 0, problem = 0;
  CONFIGRET cr = CM_Get_DevNode_Status(&status, &problem, dn, 0);
  if (cr == CR_SUCCESS) {
    if ((status & DN_HAS_PROBLEM) && problem == CM_PROB_DISABLED) return TpState::Off;
    return TpState::On;
  }
  if (cr == CR_NO_SUCH_DEVNODE) return TpState::Unknown;
  return TpState::Unknown;
}

static bool DisableDevNodeByInstanceId(const std::wstring& iid) {
  DEVINST dn = 0;
  if (!LocateDevNode(iid, &dn)) return false;
  if (CM_Disable_DevNode(dn, 0) != CR_SUCCESS) return false;
  Sleep(150);
  return IsDevNodeDisabled(dn);
}

static bool EnableDevNodeByInstanceId(const std::wstring& iid) {
  DEVINST dn = 0;
  if (!LocateDevNode(iid, &dn)) return false;
  return CM_Enable_DevNode(dn, 0) == CR_SUCCESS;
}

/*
 * 只禁用 planned（关闭前已写进 preparing 标记、当时未禁用的节点）。
 * 中途失败则撤回已禁用的；撤回后逐个确认已不再禁用，undoOk=false 表示仍有节点禁用或无法确认。
 */
static bool TryDisableTouchpadDev(const std::vector<std::wstring>& planned,
                                  std::vector<std::wstring>* disabledByUs,
                                  bool* undoOk, std::wstring* errOut) {
  disabledByUs->clear();
  *undoOk = true;
  if (planned.empty()) return true; /* 全部本来就禁用：不碰 */

  std::vector<std::wstring> done;
  for (const auto& id : planned) {
    if (!DisableDevNodeByInstanceId(id)) {
      bool allBack = true;
      for (const auto& d : done) {
        EnableDevNodeByInstanceId(d);
        if (QueryInstanceDisabled(d) != TpState::On) allBack = false;
      }
      *undoOk = allBack;
      *disabledByUs = done;
      if (errOut) {
        if (!IsUserAnAdmin()) {
          *errOut =
              L"禁用触摸板设备节点失败。通常需要管理员权限；当前未提升，未进入锁定。";
        } else {
          *errOut =
              L"禁用触摸板设备节点失败（节点可能不允许禁用）。未进入锁定。";
        }
        if (!allBack) *errOut += L"\n撤回未完成，已保留恢复标记，下次启动会再试自愈。";
      }
      return false;
    }
    done.push_back(id);
  }
  *disabledByUs = done;
  return true;
}


/* 旧版宽格式 %s 会把实例 ID 截成第一个字符。这种残缺 ID 不能用来启用节点。 */
static bool DevInstanceIdsLookTruncated(const std::vector<std::wstring>& ids) {
  for (const auto& id : ids) {
    if (id.size() <= 1) return true;
  }
  return false;
}

/* 只启用标记里的节点（即本次准备/已经由本工具禁用的节点）；逐个确认已不再禁用 */
static bool EnableTouchpadDevIds(const std::vector<std::wstring>& ids) {
  bool allOk = true;
  for (const auto& id : ids) {
    EnableDevNodeByInstanceId(id);
    if (QueryInstanceDisabled(id) != TpState::On) allOk = false;
  }
  return allOk;
}

/* -------------------------------------------------------------------------- */
/* 恢复：仅成功或不需要恢复时才清标记                                            */
/* -------------------------------------------------------------------------- */

static bool RestoreTouchpadFromMarker(const RestoreMarker& m) {
  if (!m.owned) {
    ClearRestoreMarker();
    return true;
  }
  if (!m.needRestore) {
    ClearRestoreMarker();
    return true;
  }

  bool ok = false;
  if (m.method == TpMethod::Sys) {
    ok = TryEnableTouchpadSys();
  } else if (m.method == TpMethod::Dev) {
    if (m.instanceIds.empty()) ok = false; /* 需要恢复却没有节点记录：保留标记 */
    else if (DevInstanceIdsLookTruncated(m.instanceIds))
      ok = false; /* 旧标记把实例 ID 截成一个字符：不对残缺 ID 启用，保留标记 */
    else ok = EnableTouchpadDevIds(m.instanceIds);
  } else {
    /* 方法未知但 need_restore：无法安全恢复 */
    ok = false;
  }

  if (ok) ClearRestoreMarker();
  /* 失败或状态未知：保留标记，留给下次自愈 */
  return ok;
}

static bool RestoreTouchpadSession() {
  RestoreMarker m;
  m.owned = (g_tpPhase != MarkerPhase::None) || g_tpNeedRestore ||
            (g_tpMethod != TpMethod::None);
  /* 以文件为准更稳 */
  RestoreMarker file = ReadRestoreMarker();
  if (file.owned) m = file;
  else {
    m.needRestore = g_tpNeedRestore;
    m.method = g_tpMethod;
    m.phase = g_tpPhase;
    m.instanceIds = g_disabledInstanceIds;
    m.owned = m.needRestore || m.phase != MarkerPhase::None;
  }
  if (!m.owned) {
    ClearRestoreMarkerMemory();
    return true;
  }
  return RestoreTouchpadFromMarker(m);
}

static void StartupSelfHeal() {
  RestoreMarker m = ReadRestoreMarker();
  if (!m.owned) return;
  RestoreTouchpadFromMarker(m);
}

/* -------------------------------------------------------------------------- */
/* 看门狗                                                                      */
/* -------------------------------------------------------------------------- */

static void StopWatchdogHandleOnly() {
  if (g_watchdogProcess) {
    CloseHandle(g_watchdogProcess);
    g_watchdogProcess = nullptr;
  }
}

static bool IsWatchdogAlive() {
  if (!g_watchdogProcess) return false;
  DWORD code = 0;
  if (!GetExitCodeProcess(g_watchdogProcess, &code)) return false;
  return code == STILL_ACTIVE;
}

static bool StartWatchdog() {
  if (IsWatchdogAlive()) return true;
  StopWatchdogHandleOnly();

  std::wstring exe = GetExePath();
  wchar_t cmd[1024];
  _snwprintf(cmd, 1023, L"\"%s\" --watchdog %lu", exe.c_str(),
             GetCurrentProcessId());
  cmd[1023] = 0;

  STARTUPINFOW si = {};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESHOWWINDOW;
  si.wShowWindow = SW_HIDE;
  PROCESS_INFORMATION pi = {};

  BOOL ok = CreateProcessW(nullptr, cmd, nullptr, nullptr, FALSE,
                           CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
  if (!ok) return false;
  CloseHandle(pi.hThread);
  g_watchdogProcess = pi.hProcess;
  Sleep(50);
  return IsWatchdogAlive();
}

/*
 * 确认父进程已结束后才返回 true。
 * OpenProcess 失败且无法确认已结束（例如权限问题）→ false，调用方不得恢复。
 */
static bool WaitUntilProcessGone(DWORD pid) {
  HANDLE hSync = OpenProcess(SYNCHRONIZE, FALSE, pid);
  if (hSync) {
    WaitForSingleObject(hSync, INFINITE);
    CloseHandle(hSync);
    return true;
  }
  const DWORD errSync = GetLastError();

  HANDLE hQuery = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (hQuery) {
    DWORD code = STILL_ACTIVE;
    while (GetExitCodeProcess(hQuery, &code) && code == STILL_ACTIVE) {
      Sleep(400);
    }
    CloseHandle(hQuery);
    return true;
  }
  const DWORD errQuery = GetLastError();

  /* 两种打开都失败：仅当明确是无效 PID（进程不存在）才视为已结束 */
  if (errSync == ERROR_INVALID_PARAMETER || errQuery == ERROR_INVALID_PARAMETER) {
    return true;
  }
  /* 权限不足或其他错误：无法确认，不恢复 */
  return false;
}

static int RunWatchdog(DWORD parentPid) {
  if (!WaitUntilProcessGone(parentPid)) {
    /* 主进程可能仍在；不要打开触摸板 */
    return 2;
  }
  RestoreMarker m = ReadRestoreMarker();
  RestoreTouchpadFromMarker(m);
  return 0;
}

/* -------------------------------------------------------------------------- */
/* 键盘钩子                                                                    */
/* -------------------------------------------------------------------------- */

static void RequestUnlockFromHook() {
  if (g_hwndMain) PostMessageW(g_hwndMain, WMAPP_UNLOCK, 0, 0);
}

static LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wParam,
                                             LPARAM lParam) {
  if (nCode != HC_ACTION) {
    return CallNextHookEx(g_kbHook, nCode, wParam, lParam);
  }

  const KBDLLHOOKSTRUCT* kb = reinterpret_cast<KBDLLHOOKSTRUCT*>(lParam);
  const bool injected = (kb->flags & LLKHF_INJECTED) != 0;
  const bool isUp = (wParam == WM_KEYUP || wParam == WM_SYSKEYUP);
  const bool isDown = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
  const DWORD vk = kb->vkCode;

  if (injected) {
    return CallNextHookEx(g_kbHook, nCode, wParam, lParam);
  }

  if (vk == VK_SPACE && g_suppressSpaceUntilUp) {
    if (isDown) {
      g_spaceDown = true;
      return 1;
    }
    if (isUp) {
      g_spaceDown = false;
      g_suppressSpaceUntilUp = false;
      return 1;
    }
  }
  if (vk == VK_ESCAPE && g_suppressEscUntilUp) {
    if (isDown) {
      g_escDown = true;
      return 1;
    }
    if (isUp) {
      g_escDown = false;
      g_suppressEscUntilUp = false;
      return 1;
    }
  }

  if (g_locked) {
    if (vk == VK_SPACE) {
      if (isDown) {
        g_spaceDown = true;
        if (g_escDown) {
          g_suppressSpaceUntilUp = true;
          g_suppressEscUntilUp = true;
          RequestUnlockFromHook();
        }
      } else if (isUp) {
        g_spaceDown = false;
      }
      return 1;
    }
    if (vk == VK_ESCAPE) {
      if (isDown) {
        g_escDown = true;
        if (g_spaceDown) {
          g_suppressSpaceUntilUp = true;
          g_suppressEscUntilUp = true;
          RequestUnlockFromHook();
        }
      } else if (isUp) {
        g_escDown = false;
      }
      return 1;
    }
    return 1;
  }

  if (vk == VK_SPACE) {
    if (isDown) g_spaceDown = true;
    else if (isUp) g_spaceDown = false;
  } else if (vk == VK_ESCAPE) {
    if (isDown) g_escDown = true;
    else if (isUp) g_escDown = false;
  }

  return CallNextHookEx(g_kbHook, nCode, wParam, lParam);
}

static bool InstallKeyboardHook() {
  if (g_kbHook) return true;
  g_kbHook = SetWindowsHookExW(WH_KEYBOARD_LL, LowLevelKeyboardProc,
                               GetModuleHandleW(nullptr), 0);
  return g_kbHook != nullptr;
}

static void RemoveKeyboardHook() {
  if (g_kbHook) {
    UnhookWindowsHookEx(g_kbHook);
    g_kbHook = nullptr;
  }
}

/* -------------------------------------------------------------------------- */
/* 解锁开关（分层窗口 + 点开关解锁动画；按实际像素绘制）                          */
/* -------------------------------------------------------------------------- */

static float AnimEaseInOut(float t) {
  if (t <= 0.f) return 0.f;
  if (t >= 1.f) return 1.f;
  return 0.5f - 0.5f * cosf(t * 3.14159265f);
}

static Gdiplus::Color ColorFromRgb(COLORREF c, BYTE a = 255) {
  return Gdiplus::Color(a, GetRValue(c), GetGValue(c), GetBValue(c));
}

/*
 * 锁：锁身不动；锁梁绕左侧铰点转开并略微抬起。
 * openAmount 0=闭合，1=完全打开。跟随滑动连续变化，不用交叉淡化。
 */
static void DrawPadlockIcon(Gdiplus::Graphics& g, float cx, float cy, float dpiScale,
                            const Gdiplus::Color& color, float openAmount) {
  using namespace Gdiplus;
  if (openAmount < 0.f) openAmount = 0.f;
  if (openAmount > 1.f) openAmount = 1.f;

  /* 形状坐标只随屏幕缩放一次，再整体缩到 kLockShapeRatio；锁梁笔画只随屏幕缩放一次，不随形状缩小变细。 */
  const float shape = kLockShapeRatio * dpiScale;
  Pen pen(color, 2.2f * dpiScale);
  pen.SetLineCap(LineCapRound, LineCapRound, DashCapRound);
  pen.SetLineJoin(LineJoinRound);
  SolidBrush br(color);

  /* 闭合时锁梁两端落在锁身上。打开时绕左侧铰点转开并略微抬起，左侧仍连着锁身。 */
  const float leg = 5.4f * shape;
  const float bodyTop = cy - 1.2f * shape;
  const float leftX = cx - leg;
  const float rightX = cx + leg;
  const float legBottom = bodyTop + 1.8f * shape;
  const float arcCy = bodyTop - 6.2f * shape;
  const float hingeX = leftX;
  const float hingeY = bodyTop;
  const float lift = openAmount * 2.2f * shape;
  const float angle = -openAmount * 24.f; /* 右侧转开并抬起，缺口留在锁身右侧 */

  {
    GraphicsState st = g.Save();
    g.TranslateTransform(hingeX, hingeY - lift);
    g.RotateTransform(angle);
    g.TranslateTransform(-hingeX, -hingeY);
    GraphicsPath shackle;
    shackle.StartFigure();
    shackle.AddLine(leftX, legBottom, leftX, arcCy);
    RectF arc(cx - leg, arcCy - leg, leg * 2.f, leg * 2.f);
    /* 从左侧经顶部到右侧。屏幕坐标下 180° 顺时针扫过 270°（上方）。 */
    shackle.AddArc(arc, 180.f, 180.f);
    shackle.AddLine(rightX, arcCy, rightX, legBottom);
    g.DrawPath(&pen, &shackle);
    g.Restore(st);
  }

  const float bodyW = 16.5f * shape;
  const float bodyH = 12.0f * shape;
  const float bodyX = cx - bodyW * 0.5f;
  const float rad = 2.2f * shape;
  GraphicsPath body;
  body.AddArc(bodyX, bodyTop, rad * 2.f, rad * 2.f, 180.f, 90.f);
  body.AddArc(bodyX + bodyW - rad * 2.f, bodyTop, rad * 2.f, rad * 2.f, 270.f, 90.f);
  body.AddArc(bodyX + bodyW - rad * 2.f, bodyTop + bodyH - rad * 2.f, rad * 2.f, rad * 2.f, 0.f, 90.f);
  body.AddArc(bodyX, bodyTop + bodyH - rad * 2.f, rad * 2.f, rad * 2.f, 90.f, 90.f);
  body.CloseFigure();
  g.FillPath(&br, &body);

  SolidBrush hole(Color(255, 30, 41, 59));
  const float holeCy = bodyTop + 3.4f * shape;
  g.FillEllipse(&hole, cx - 1.7f * shape, holeCy, 3.4f * shape, 3.4f * shape);
  g.FillRectangle(&hole, cx - 0.9f * shape, holeCy + 2.2f * shape, 1.8f * shape,
                  3.6f * shape);
}

static void GetAnimVisual(float* circleCxNorm, float* fadeAlpha, float* openAmount) {
  /* circleCxNorm：相对设计宽度的圆心 x（未乘 DPI） */
  const float r = (float)kBtnDesignKnobD * 0.5f;
  const float startCx = (float)kBtnDesignInset + r;
  const float endCx = (float)kBtnDesignW - (float)kBtnDesignInset - r;
  *circleCxNorm = startCx;
  *fadeAlpha = 1.f;
  *openAmount = 0.f;

  if (!g_animActive || g_animPhase == BtnAnimPhase::None) return;

  DWORD now = GetTickCount();
  DWORD elapsed = now - g_animPhaseStart;

  if (g_animPhase == BtnAnimPhase::Move) {
    float t = AnimEaseInOut((float)elapsed / (float)kAnimMoveMs);
    *circleCxNorm = startCx + (endCx - startCx) * t;
    *openAmount = t; /* 滑动过程中锁梁连续打开，到达右侧完全打开 */
  } else if (g_animPhase == BtnAnimPhase::Hold) {
    *circleCxNorm = endCx;
    *openAmount = 1.f;
  } else if (g_animPhase == BtnAnimPhase::Fade) {
    *circleCxNorm = endCx;
    *openAmount = 1.f;
    float t = (float)elapsed / (float)kAnimFadeMs;
    if (t < 0.f) t = 0.f;
    if (t > 1.f) t = 1.f;
    *fadeAlpha = 1.f - t;
  }
}

/* PARGB 位图已是预乘；淡出只按比例缩小各通道，避免二次预乘 */
static void ApplyFadeToPremultiplied(Gdiplus::Bitmap* bmp, float fadeAlpha) {
  using namespace Gdiplus;
  if (fadeAlpha >= 0.999f) return;
  if (fadeAlpha < 0.f) fadeAlpha = 0.f;
  Rect rc(0, 0, (INT)bmp->GetWidth(), (INT)bmp->GetHeight());
  BitmapData data;
  if (bmp->LockBits(&rc, ImageLockModeRead | ImageLockModeWrite,
                    PixelFormat32bppPARGB, &data) != Ok)
    return;
  BYTE* row = (BYTE*)data.Scan0;
  for (int y = 0; y < rc.Height; ++y) {
    BYTE* p = row;
    for (int x = 0; x < rc.Width; ++x) {
      p[0] = (BYTE)((float)p[0] * fadeAlpha + 0.5f);
      p[1] = (BYTE)((float)p[1] * fadeAlpha + 0.5f);
      p[2] = (BYTE)((float)p[2] * fadeAlpha + 0.5f);
      p[3] = (BYTE)((float)p[3] * fadeAlpha + 0.5f);
      p += 4;
    }
    row += data.Stride;
  }
  bmp->UnlockBits(&data);
}

static bool PresentUnlockButton() {
  using namespace Gdiplus;
  if (!g_hwndBtn || !IsWindow(g_hwndBtn)) return false;

  UINT dpi = GetDpiForHwnd(g_hwndBtn);
  if (dpi == 0) dpi = USER_DEFAULT_SCREEN_DPI;
  g_btnDpi = dpi;
  const float s = DpiScaleFactor(dpi);
  int pxW = 0, pxH = 0;
  GetBtnPixelSize(dpi, &pxW, &pxH);

  float circleCxNorm = 0.f, fadeAlpha = 1.f, openAmount = 0.f;
  GetAnimVisual(&circleCxNorm, &fadeAlpha, &openAmount);
  const float circleCx = circleCxNorm * s;
  const float circleR = ((float)kBtnDesignKnobD * 0.5f) * s;

  Bitmap bmp(pxW, pxH, PixelFormat32bppPARGB);
  Graphics g(&bmp);
  g.SetSmoothingMode(SmoothingModeAntiAlias);
  g.SetPixelOffsetMode(PixelOffsetModeHalf);
  g.Clear(Color(0, 0, 0, 0));

  GraphicsPath capsule;
  const float border = (float)kBtnDesignBorder * s;
  RectF caps(border * 0.75f, border * 0.75f, (REAL)pxW - border * 1.5f,
             (REAL)pxH - border * 1.5f);
  REAL rr = caps.Height / 2.f;
  capsule.AddArc(caps.X, caps.Y, rr * 2.f, rr * 2.f, 90.f, 180.f);
  capsule.AddArc(caps.GetRight() - rr * 2.f, caps.Y, rr * 2.f, rr * 2.f, 270.f, 180.f);
  capsule.CloseFigure();

  SolidBrush fill(ColorFromRgb(kBtnFill));
  g.FillPath(&fill, &capsule);
  Pen borderPen(ColorFromRgb(kBtnOrange), border);
  g.DrawPath(&borderPen, &capsule);

  /* 橙色圆钮（不变绿）+ 锁（无文字、无小黑点） */
  SolidBrush circleBr(ColorFromRgb(kBtnOrange));
  g.FillEllipse(&circleBr, circleCx - circleR, (REAL)pxH * 0.5f - circleR,
                circleR * 2.f, circleR * 2.f);
  /* 锁与圆钮按同一个比例 s 随屏幕缩放（不再乘 circleR/18，避免按 s 的平方放大） */
  DrawPadlockIcon(g, circleCx, (REAL)pxH * 0.5f, s,
                  ColorFromRgb(kBtnLockDark), openAmount);

  ApplyFadeToPremultiplied(&bmp, fadeAlpha);

  HBITMAP hbmp = nullptr;
  if (bmp.GetHBITMAP(Color(0, 0, 0, 0), &hbmp) != Ok || !hbmp) return false;

  HDC screen = GetDC(nullptr);
  HDC mem = CreateCompatibleDC(screen);
  HGDIOBJ old = SelectObject(mem, hbmp);

  POINT ptSrc = {0, 0};
  SIZE sizeWin = {pxW, pxH};
  POINT ptDst;
  RECT wr;
  GetWindowRect(g_hwndBtn, &wr);
  ptDst.x = wr.left;
  ptDst.y = wr.top;

  BLENDFUNCTION blend = {};
  blend.BlendOp = AC_SRC_OVER;
  blend.SourceConstantAlpha = 255; /* 淡出只改逐像素 alpha，不用整体透明度接口 */
  blend.AlphaFormat = AC_SRC_ALPHA;

  BOOL ok = UpdateLayeredWindow(g_hwndBtn, screen, &ptDst, &sizeWin, mem, &ptSrc, 0,
                               &blend, ULW_ALPHA);

  SelectObject(mem, old);
  DeleteDC(mem);
  ReleaseDC(nullptr, screen);
  DeleteObject(hbmp);
  return ok != FALSE;
}

static void StopUnlockAnimation(bool destroyButton);

static void AdvanceUnlockAnimation() {
  if (!g_animActive) return;
  DWORD now = GetTickCount();
  DWORD elapsed = now - g_animPhaseStart;

  if (g_animPhase == BtnAnimPhase::Move && elapsed >= (DWORD)kAnimMoveMs) {
    g_animPhase = BtnAnimPhase::Hold;
    g_animPhaseStart = now;
  } else if (g_animPhase == BtnAnimPhase::Hold && elapsed >= (DWORD)kAnimHoldMs) {
    g_animPhase = BtnAnimPhase::Fade;
    g_animPhaseStart = now;
  } else if (g_animPhase == BtnAnimPhase::Fade && elapsed >= (DWORD)kAnimFadeMs) {
    StopUnlockAnimation(true);
    return;
  }
  PresentUnlockButton();
}

static void StartUnlockAnimation() {
  if (!g_hwndBtn || !IsWindow(g_hwndBtn)) return;
  g_animActive = true;
  g_animPhase = BtnAnimPhase::Move;
  g_animPhaseStart = GetTickCount();
  SetTimer(g_hwndBtn, kAnimTimerId, 16, nullptr);
  PresentUnlockButton();
}

static void StopUnlockAnimation(bool destroyButton) {
  if (g_hwndBtn && IsWindow(g_hwndBtn) && g_animActive) {
    KillTimer(g_hwndBtn, kAnimTimerId);
  }
  g_animActive = false;
  g_animPhase = BtnAnimPhase::None;
  if (destroyButton) {
    if (g_hwndBtn && IsWindow(g_hwndBtn)) DestroyWindow(g_hwndBtn);
    g_hwndBtn = nullptr;
  }
}

static LRESULT CALLBACK UnlockBtnProc(HWND hwnd, UINT msg, WPARAM wParam,
                                      LPARAM lParam) {
  switch (msg) {
    case WM_TIMER:
      if (wParam == kAnimTimerId) {
        AdvanceUnlockAnimation();
        return 0;
      }
      break;
    case WM_DPICHANGED: {
      /* 用系统建议矩形，再夹回该显示器工作区；按新 DPI 重画 */
      UINT newDpi = HIWORD(wParam);
      if (newDpi == 0) newDpi = LOWORD(wParam);
      if (newDpi == 0) newDpi = USER_DEFAULT_SCREEN_DPI;
      g_btnDpi = newDpi;
      RECT* suggested = reinterpret_cast<RECT*>(lParam);
      int w = 0, h = 0;
      GetBtnPixelSize(newDpi, &w, &h);
      int x = suggested ? suggested->left : 0;
      int y = suggested ? suggested->top : 0;
      if (!suggested) {
        RECT wr = {};
        GetWindowRect(hwnd, &wr);
        x = wr.left;
        y = wr.top;
      }
      ClampBtnToWorkArea(x, y, w, h);
      SetWindowPos(hwnd, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE);
      PresentUnlockButton();
      return 0;
    }
    case WM_LBUTTONDOWN:
      if (g_animActive) return 0; /* 动画期间忽略再次按下 */
      SetCapture(hwnd);
      g_btnDragging = true;
      g_btnMoved = false;
      GetCursorPos(&g_btnDragStart);
      GetWindowRect(hwnd, &g_btnStartRect);
      return 0;
    case WM_MOUSEMOVE:
      if (g_animActive) return 0;
      if (g_btnDragging && (wParam & MK_LBUTTON)) {
        POINT pt;
        GetCursorPos(&pt);
        int dx = pt.x - g_btnDragStart.x;
        int dy = pt.y - g_btnDragStart.y;
        const int thresh = ScaleDesignPx(kBtnDesignDragThresh, g_btnDpi);
        if (dx > thresh || dx < -thresh || dy > thresh || dy < -thresh)
          g_btnMoved = true;
        int nx = g_btnStartRect.left + dx;
        int ny = g_btnStartRect.top + dy;
        int w = 0, h = 0;
        GetBtnPixelSize(g_btnDpi, &w, &h);
        ClampBtnToWorkArea(nx, ny, w, h);
        SetWindowPos(hwnd, HWND_TOPMOST, nx, ny, w, h, SWP_NOACTIVATE);
        PresentUnlockButton();
      }
      return 0;
    case WM_LBUTTONUP:
      if (g_animActive) return 0;
      if (g_btnDragging) {
        ReleaseCapture();
        g_btnDragging = false;
        if (g_btnMoved) SaveBtnPos();
        else PostMessageW(g_hwndMain, WMAPP_UNLOCK, 1, 0); /* wParam=1：点开关，播动画 */
      }
      return 0;
    case WM_NCHITTEST:
      return HTCLIENT;
    case WM_DESTROY:
      if (g_animActive) {
        KillTimer(hwnd, kAnimTimerId);
        g_animActive = false;
        g_animPhase = BtnAnimPhase::None;
      }
      return 0;
    default:
      return DefWindowProcW(hwnd, msg, wParam, lParam);
  }
  return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static UINT ResolveBtnDpiForShow(int x, int y) {
  if (g_hwndBtn && IsWindow(g_hwndBtn)) return GetDpiForHwnd(g_hwndBtn);
  if (x >= 0 && y >= 0) {
    POINT pt = {x, y};
    return GetDpiForPoint(pt);
  }
  /* 默认位置：主屏工作区右上附近 */
  POINT pt = {0, 0};
  RECT wa = {};
  SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
  pt.x = wa.right - 24;
  pt.y = wa.top + 24;
  return GetDpiForPoint(pt);
}

static void ShowUnlockButton() {
  /* 动画未结束又锁定：先结束旧动画再显示锁定外观 */
  if (g_animActive) StopUnlockAnimation(true);

  if (g_hwndBtn && IsWindow(g_hwndBtn)) {
    UINT dpi = GetDpiForHwnd(g_hwndBtn);
    g_btnDpi = dpi ? dpi : USER_DEFAULT_SCREEN_DPI;
    int w = 0, h = 0;
    GetBtnPixelSize(g_btnDpi, &w, &h);
    RECT wr = {};
    GetWindowRect(g_hwndBtn, &wr);
    int x = wr.left, y = wr.top;
    ClampBtnToWorkArea(x, y, w, h);
    ShowWindow(g_hwndBtn, SW_SHOWNOACTIVATE);
    SetWindowPos(g_hwndBtn, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE);
    PresentUnlockButton();
    return;
  }
  int x = g_btnX, y = g_btnY;
  UINT dpi = ResolveBtnDpiForShow(x, y);
  g_btnDpi = dpi ? dpi : USER_DEFAULT_SCREEN_DPI;
  int w = 0, h = 0;
  GetBtnPixelSize(g_btnDpi, &w, &h);
  if (x < 0 || y < 0) {
    /* 负坐标仍视为未保存（现有行为，不改） */
    RECT wa = {};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    x = wa.right - w - 24;
    y = wa.top + 24;
  }
  ClampBtnToWorkArea(x, y, w, h);
  g_hwndBtn = CreateWindowExW(
      WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kBtnClass,
      L"KTLockSwitch", WS_POPUP, x, y, w, h, nullptr, nullptr, g_hInst, nullptr);
  if (g_hwndBtn) {
    ShowWindow(g_hwndBtn, SW_SHOWNOACTIVATE);
    PresentUnlockButton();
  }
}

static void HideUnlockButton() {
  StopUnlockAnimation(true);
}

/* -------------------------------------------------------------------------- */
/* 锁定 / 解锁                                                                 */
/* -------------------------------------------------------------------------- */

static void UpdateTrayTip();

/* 撤回系统开关关闭。返回 true 仅当确认已是开（本来就是开，或切回并确认）。
 * 读不到不盲切，返回 false，调用方不得清标记。 */
static bool UndoSysIfWeTurnedOff() {
  return TryEnableTouchpadSys();
}

static void DoUnlock(bool animateFromButton = false) {
  /* 恢复失败：界面回到未锁定，但标记保留，下次启动再试自愈 */
  RestoreTouchpadSession();
  g_locked = false;
  UpdateTrayTip();
  /* 只有点按钮解锁才播动画；Space+Esc / 托盘 / 睡眠 / 退出立刻消失 */
  if (animateFromButton && g_hwndBtn && IsWindow(g_hwndBtn) && !g_animActive) {
    StartUnlockAnimation();
  } else {
    HideUnlockButton();
  }
}

static const wchar_t kKeepMarkerNote[] =
    L"\n\n触摸板可能仍处于关闭状态。恢复标记已保留，下次启动本程序会再试自愈。";

static bool DoLock() {
  if (g_locked) return true;

  g_spaceDown = false;
  g_escDown = false;

  if (!g_kbHook && !InstallKeyboardHook()) {
    MessageBoxW(nullptr, L"无法安装键盘钩子。", kAppName, MB_ICONERROR);
    return false;
  }

  const std::vector<std::wstring> noIds;

  /* ---- 第一档：先读原状态 → 写 preparing 标记 → 关闭 ---- */
  TpState before = ReadTouchpadSwitchState();
  SysDisableResult sysRes = SysDisableResult::FailedNoEffect;

  if (before != TpState::Unknown) {
    /* 原状态为开：关闭前就写 need_restore=1，异常退出也能恢复；
       原状态为关：need_restore=0，恢复不得打开 */
    const bool mayClose = (before == TpState::On);
    if (!WriteRestoreMarker(MarkerPhase::Preparing, mayClose, TpMethod::Sys,
                            noIds)) {
      MessageBoxW(nullptr, L"无法写入恢复标记，未进入锁定。", kAppName,
                  MB_ICONERROR);
      return false;
    }
    sysRes = TryDisableTouchpadSys(before);
  }

  if (sysRes == SysDisableResult::SuccessAlreadyOff) {
    if (!WriteRestoreMarker(MarkerPhase::Confirmed, false, TpMethod::Sys, noIds)) {
      /* 本来就关着，不需要恢复 */
      ClearRestoreMarker();
      MessageBoxW(nullptr, L"无法更新恢复标记，未进入锁定。", kAppName, MB_ICONERROR);
      return false;
    }
    if (!StartWatchdog()) {
      ClearRestoreMarker();
      MessageBoxW(nullptr,
                  L"看门狗未能启动，未进入锁定。\n异常退出时无法立刻恢复触摸板。",
                  kAppName, MB_ICONERROR);
      return false;
    }
    g_locked = true;
    ShowUnlockButton();
    UpdateTrayTip();
    return true;
  }

  if (sysRes == SysDisableResult::SuccessTurnedOff) {
    if (!WriteRestoreMarker(MarkerPhase::Confirmed, true, TpMethod::Sys, noIds)) {
      bool undone = UndoSysIfWeTurnedOff();
      std::wstring msg = L"无法更新恢复标记，未进入锁定。";
      if (undone) {
        ClearRestoreMarker();
        msg += L"\n已撤回触摸板关闭。";
      } else {
        msg += kKeepMarkerNote;
      }
      MessageBoxW(nullptr, msg.c_str(), kAppName, MB_ICONERROR);
      return false;
    }
    if (!StartWatchdog()) {
      bool undone = UndoSysIfWeTurnedOff();
      std::wstring msg = L"看门狗未能启动，未进入锁定。";
      if (undone) {
        ClearRestoreMarker();
        msg += L"\n已撤回触摸板关闭。";
      } else {
        msg += kKeepMarkerNote;
      }
      MessageBoxW(nullptr, msg.c_str(), kAppName, MB_ICONERROR);
      return false;
    }
    g_locked = true;
    ShowUnlockButton();
    UpdateTrayTip();
    return true;
  }

  if (sysRes == SysDisableResult::FailedAmbiguous) {
    /* 已发送切换但无法确认：不试第二档；能读到关才撤回；读不到保留标记 */
    WriteRestoreMarker(MarkerPhase::Preparing, true, TpMethod::Sys, noIds);
    bool undone = false;
    if (ReadTouchpadSwitchState() == TpState::Off) {
      undone = UndoSysIfWeTurnedOff();
    }
    std::wstring msg =
        L"已发送触摸板开关切换，但无法确认当前状态。\n"
        L"未进入锁定，未尝试禁用设备节点。";
    if (undone) {
      ClearRestoreMarker();
      msg += L"\n已确认撤回触摸板关闭。";
    } else {
      msg += kKeepMarkerNote;
    }
    MessageBoxW(nullptr, msg.c_str(), kAppName, MB_ICONWARNING);
    return false;
  }

  /* FailedNoEffect（未发送，或发送后确认仍开），或原状态未知（未发送）：
     确认没有由本工具关掉 → 可清标记并试第二档 */
  if (before != TpState::Unknown) ClearRestoreMarker();

  /* ---- 第二档 ---- */
  std::vector<std::wstring> planned = IdentifyTouchpadInstanceIds();
  if (planned.empty()) {
    MessageBoxW(nullptr,
                L"无法关闭触摸板，未进入锁定。\n\n"
                L"第一档（Ctrl+Win+F24）未生效或状态读不到。\n"
                L"第二档：认不准唯一 Digitizer 0x0D/0x05 触摸板节点"
                L"（多个硬件键或不存在）。\n"
                L"未退回鼠标钩子时间窗，未锁屏。",
                kAppName, MB_ICONERROR);
    return false;
  }

  /* 计划禁用 = 当前确认未禁用的节点；本来就禁用的不碰。
     任一节点状态读不到 → 无法确认原状态，第二档失败，不猜。 */
  std::vector<std::wstring> willDisable;
  for (const auto& id : planned) {
    TpState ds = QueryInstanceDisabled(id);
    if (ds == TpState::Unknown) {
      MessageBoxW(nullptr,
                  L"无法关闭触摸板，未进入锁定。\n\n"
                  L"第二档：无法读取触摸板设备节点的禁用状态，不进入锁定。",
                  kAppName, MB_ICONERROR);
      return false;
    }
    if (ds == TpState::On) willDisable.push_back(id);
  }

  /* 关闭前写 preparing：将要禁用的非空 → need_restore=1 并写入这些 ID；全本来禁用 → 0 */
  const bool devNeed = !willDisable.empty();
  if (!WriteRestoreMarker(MarkerPhase::Preparing, devNeed, TpMethod::Dev,
                          willDisable)) {
    MessageBoxW(nullptr, L"无法写入恢复标记，未进入锁定。", kAppName, MB_ICONERROR);
    return false;
  }

  std::vector<std::wstring> disabledByUs;
  bool undoOk = true;
  std::wstring err;
  if (!TryDisableTouchpadDev(willDisable, &disabledByUs, &undoOk, &err)) {
    if (undoOk || !devNeed) ClearRestoreMarker(); /* 撤回失败则保留标记 */
    std::wstring msg =
        L"无法关闭触摸板，未进入锁定。\n\n第二档失败：";
    msg += err.empty() ? L"未知原因。" : err;
    MessageBoxW(nullptr, msg.c_str(), kAppName, MB_ICONERROR);
    return false;
  }

  const bool need = !disabledByUs.empty();
  if (!WriteRestoreMarker(MarkerPhase::Confirmed, need, TpMethod::Dev,
                          disabledByUs)) {
    bool undone = !need || EnableTouchpadDevIds(disabledByUs);
    std::wstring msg = L"无法更新恢复标记，未进入锁定。";
    if (undone) {
      ClearRestoreMarker();
      msg += L"\n已撤回设备禁用。";
    } else {
      msg += kKeepMarkerNote;
    }
    MessageBoxW(nullptr, msg.c_str(), kAppName, MB_ICONERROR);
    return false;
  }

  if (!StartWatchdog()) {
    bool undone = !need || EnableTouchpadDevIds(disabledByUs);
    std::wstring msg = L"看门狗未能启动，未进入锁定。";
    if (undone) {
      ClearRestoreMarker();
      msg += L"\n已撤回触摸板关闭。";
    } else {
      msg += kKeepMarkerNote;
    }
    MessageBoxW(nullptr, msg.c_str(), kAppName, MB_ICONERROR);
    return false;
  }

  g_locked = true;
  ShowUnlockButton();
  UpdateTrayTip();
  return true;
}

/* -------------------------------------------------------------------------- */
/* 调试：列出设备                                                              */
/* -------------------------------------------------------------------------- */

static void ShowDeviceListDialog() {
  RefreshTouchpadDeviceLists();
  auto ids = IdentifyTouchpadInstanceIds();
  UINT n = 0;
  GetRawInputDeviceList(nullptr, &n, sizeof(RAWINPUTDEVICELIST));
  std::wstring msg = L"Raw Input 设备（调试；不再用于吞鼠标）：\n\n";
  if (n == 0) {
    msg += L"（未枚举到设备）\n";
  } else {
    std::vector<RAWINPUTDEVICELIST> list(n);
    UINT got = GetRawInputDeviceList(list.data(), &n, sizeof(RAWINPUTDEVICELIST));
    if (got != (UINT)-1) {
      int idx = 0;
      for (UINT i = 0; i < got; ++i) {
        HANDLE h = list[i].hDevice;
        std::wstring name = GetRawDeviceName(h);
        std::wstring key = HardwareKeyFromPath(name);
        std::wstring iid = InstanceIdFromDevicePath(name);
        std::wstring kind;
        if (list[i].dwType == RIM_TYPEMOUSE) {
          kind = HandleInList(g_touchpadMouseDevices, h) ? L"[触摸板-鼠标集合] "
                                                         : L"[外接/其他鼠标] ";
        } else if (list[i].dwType == RIM_TYPEHID) {
          USHORT page = 0, usage = 0;
          GetHidUsage(h, &page, &usage);
          if (page == kUsagePageDigitizer && usage == kUsageTouchPad)
            kind = L"[触摸板-Digitizer 0x0D/0x05] ";
          else
            continue;
        } else {
          continue;
        }
        ++idx;
        msg += std::to_wstring(idx);
        msg += L". ";
        msg += kind;
        msg += name.empty() ? L"(无名称)" : name;
        if (!key.empty()) {
          msg += L"\n   硬件键: ";
          msg += key;
        }
        if (!iid.empty()) {
          msg += L"\n   实例ID: ";
          msg += iid;
        }
        msg += L"\n\n";
      }
    }
  }
  msg += L"第二档将禁用的实例 ID（须唯一硬件键下的 0x0D/0x05；无名称兜底）：\n";
  if (ids.empty()) {
    msg += L"（无 / 不唯一）\n";
  } else {
    for (size_t i = 0; i < ids.size(); ++i) {
      msg += L"  - ";
      msg += ids[i];
      msg += IsInstanceDisabled(ids[i]) ? L" [已禁用]" : L" [将尝试禁用]";
      msg += L"\n";
    }
  }
  msg +=
      L"\n锁定时关闭触摸板本身（系统开关或设备节点），不安装鼠标钩子。\n"
      L"未在 Lenovo 83NN 实机验证。";
  MessageBoxW(g_hwndMain, msg.c_str(), L"设备列表（调试）", MB_ICONINFORMATION);
}

/* -------------------------------------------------------------------------- */
/* 托盘                                                                        */
/* -------------------------------------------------------------------------- */

static void UpdateTrayTip() {
  if (!g_trayAdded) return;
  wcsncpy(g_nid.szTip,
          g_locked ? L"键盘触摸板锁：已锁定" : L"键盘触摸板锁：未锁定",
          ARRAYSIZE(g_nid.szTip) - 1);
  Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}

static void ShowTrayMenu() {
  POINT pt;
  GetCursorPos(&pt);
  HMENU menu = CreatePopupMenu();
  if (g_locked) {
    AppendMenuW(menu, MF_STRING, ID_TRAY_UNLOCK, L"解锁");
  } else {
    AppendMenuW(menu, MF_STRING, ID_TRAY_LOCK, L"锁定键盘和触摸板");
  }
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING, ID_TRAY_LISTDEV, L"列出鼠标/触摸板设备（调试）");
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING, ID_TRAY_EXIT, L"退出");

  SetForegroundWindow(g_hwndMain);
  TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0,
                 g_hwndMain, nullptr);
  PostMessageW(g_hwndMain, WM_NULL, 0, 0);
  DestroyMenu(menu);
}

static bool AddTrayIcon() {
  memset(&g_nid, 0, sizeof(g_nid));
  g_nid.cbSize = sizeof(g_nid);
  g_nid.hWnd = g_hwndMain;
  g_nid.uID = 1;
  g_nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
  g_nid.uCallbackMessage = WMAPP_TRAY;
  {
    int cx = GetSystemMetrics(SM_CXSMICON);
    int cy = GetSystemMetrics(SM_CYSMICON);
    g_trayIcon = (HICON)LoadImageW(g_hInst, MAKEINTRESOURCEW(IDI_APPICON), IMAGE_ICON,
                                   cx, cy, 0);
    g_nid.hIcon = g_trayIcon ? g_trayIcon : LoadIconW(nullptr, IDI_SHIELD);
  }
  wcsncpy(g_nid.szTip, L"键盘触摸板锁：未锁定", ARRAYSIZE(g_nid.szTip) - 1);
  g_trayAdded = Shell_NotifyIconW(NIM_ADD, &g_nid) != FALSE;
  if (g_trayAdded) {
    g_nid.uVersion = NOTIFYICON_VERSION_4;
    Shell_NotifyIconW(NIM_SETVERSION, &g_nid);
  }
  return g_trayAdded;
}

static void RemoveTrayIcon() {
  if (g_trayAdded) {
    Shell_NotifyIconW(NIM_DELETE, &g_nid);
    g_trayAdded = false;
  }
  if (g_trayIcon) {
    DestroyIcon(g_trayIcon);
    g_trayIcon = nullptr;
  }
  g_nid.hIcon = nullptr;
}

/* -------------------------------------------------------------------------- */
/* 电源通知                                                                    */
/* -------------------------------------------------------------------------- */

static void RegisterPowerNotifications() {
  if (!g_hwndMain) return;
  g_powerNotify =
      RegisterSuspendResumeNotification(g_hwndMain, DEVICE_NOTIFY_WINDOW_HANDLE);
}

static void UnregisterPowerNotifications() {
  if (g_powerNotify) {
    UnregisterSuspendResumeNotification(g_powerNotify);
    g_powerNotify = nullptr;
  }
}

/* -------------------------------------------------------------------------- */
/* 主窗口                                                                      */
/* -------------------------------------------------------------------------- */

static LRESULT CALLBACK MainWndProc(HWND hwnd, UINT msg, WPARAM wParam,
                                    LPARAM lParam) {
  switch (msg) {
    case WM_CREATE:
      return 0;

    case WMAPP_TRAY:
      if (LOWORD(lParam) == WM_RBUTTONUP || LOWORD(lParam) == WM_CONTEXTMENU) {
        ShowTrayMenu();
      } else if (LOWORD(lParam) == WM_LBUTTONDBLCLK) {
        if (g_locked) DoUnlock();
        else DoLock();
      }
      return 0;

    case WMAPP_UNLOCK:
      DoUnlock(wParam != 0);
      return 0;

    case WM_COMMAND:
      switch (LOWORD(wParam)) {
        case ID_TRAY_LOCK:
          DoLock();
          break;
        case ID_TRAY_UNLOCK:
          DoUnlock();
          break;
        case ID_TRAY_LISTDEV:
          ShowDeviceListDialog();
          break;
        case ID_TRAY_EXIT:
          PostMessageW(hwnd, WM_CLOSE, 0, 0);
          break;
      }
      return 0;

    case WM_POWERBROADCAST:
      if (wParam == PBT_APMSUSPEND) {
        DoUnlock();
        return TRUE;
      }
      if (wParam == PBT_APMRESUMEAUTOMATIC || wParam == PBT_APMRESUMESUSPEND ||
          wParam == PBT_APMRESUMECRITICAL) {
        DoUnlock();
        return TRUE;
      }
      return TRUE;

    case WM_DISPLAYCHANGE:
      if (g_hwndBtn && IsWindow(g_hwndBtn)) {
        RECT rc;
        GetWindowRect(g_hwndBtn, &rc);
        int x = rc.left, y = rc.top;
        UINT dpi = GetDpiForHwnd(g_hwndBtn);
        g_btnDpi = dpi ? dpi : USER_DEFAULT_SCREEN_DPI;
        int w = 0, h = 0;
        GetBtnPixelSize(g_btnDpi, &w, &h);
        ClampBtnToWorkArea(x, y, w, h);
        SetWindowPos(g_hwndBtn, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE);
        PresentUnlockButton();
      }
      return 0;

    case WM_CLOSE:
      DoUnlock();
      RemoveKeyboardHook();
      UnregisterPowerNotifications();
      RemoveTrayIcon();
      DestroyWindow(hwnd);
      return 0;

    case WM_DESTROY:
      DoUnlock();
      RemoveKeyboardHook();
      UnregisterPowerNotifications();
      RemoveTrayIcon();
      StopWatchdogHandleOnly();
      PostQuitMessage(0);
      return 0;

    default:
      return DefWindowProcW(hwnd, msg, wParam, lParam);
  }
}

/* -------------------------------------------------------------------------- */
/* 入口                                                                        */
/* -------------------------------------------------------------------------- */

static bool RegisterClasses() {
  WNDCLASSEXW wc = {};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = MainWndProc;
  wc.hInstance = g_hInst;
  wc.lpszClassName = kWndClass;
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.hIcon = LoadIconW(g_hInst, MAKEINTRESOURCEW(IDI_APPICON));
  wc.hIconSm = (HICON)LoadImageW(g_hInst, MAKEINTRESOURCEW(IDI_APPICON), IMAGE_ICON,
                                 GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
  if (!RegisterClassExW(&wc)) return false;

  WNDCLASSEXW bc = {};
  bc.cbSize = sizeof(bc);
  bc.lpfnWndProc = UnlockBtnProc;
  bc.hInstance = g_hInst;
  bc.lpszClassName = kBtnClass;
  bc.hCursor = LoadCursorW(nullptr, IDC_HAND);
  bc.hbrBackground = nullptr; /* 分层窗口自绘，不要系统背景刷 */
  if (!RegisterClassExW(&bc)) return false;
  return true;
}

int APIENTRY wWinMain(HINSTANCE hInstance, HINSTANCE, LPWSTR, int) {
  g_hInst = hInstance;

  int argc = 0;
  LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  if (argv && argc >= 3 && wcscmp(argv[1], L"--watchdog") == 0) {
    DWORD pid = (DWORD)_wtoi(argv[2]);
    LocalFree(argv);
    /* 看门狗不画按钮，不依赖 GDI+，避免绘图库初始化失败挡住恢复 */
    return RunWatchdog(pid);
  }
  if (argv) LocalFree(argv);

  Gdiplus::GdiplusStartupInput gdipInput;
  if (Gdiplus::GdiplusStartup(&g_gdiplusToken, &gdipInput, nullptr) != Gdiplus::Ok) {
    MessageBoxW(nullptr, L"GDI+ 初始化失败。", kAppName, MB_ICONERROR);
    return 1;
  }

  HANDLE mutex = CreateMutexW(nullptr, TRUE, kMutexMain);
  if (!mutex || GetLastError() == ERROR_ALREADY_EXISTS) {
    MessageBoxW(nullptr, L"程序已在运行（请查看托盘）。", kAppName,
                MB_ICONINFORMATION);
    if (mutex) CloseHandle(mutex);
    Gdiplus::GdiplusShutdown(g_gdiplusToken);
    return 0;
  }

  StartupSelfHeal();
  HideConfigFilesIfPresent();

  INITCOMMONCONTROLSEX icc = {sizeof(icc), ICC_WIN95_CLASSES};
  InitCommonControlsEx(&icc);

  if (!RegisterClasses()) {
    MessageBoxW(nullptr, L"注册窗口类失败。", kAppName, MB_ICONERROR);
    CloseHandle(mutex);
    Gdiplus::GdiplusShutdown(g_gdiplusToken);
    return 1;
  }

  LoadBtnPos();

  g_hwndMain = CreateWindowExW(WS_EX_TOOLWINDOW, kWndClass, kAppName, WS_POPUP,
                               0, 0, 0, 0, nullptr, nullptr, hInstance, nullptr);
  if (!g_hwndMain) {
    MessageBoxW(nullptr, L"创建主窗口失败。", kAppName, MB_ICONERROR);
    CloseHandle(mutex);
    Gdiplus::GdiplusShutdown(g_gdiplusToken);
    return 1;
  }

  RegisterPowerNotifications();

  if (!InstallKeyboardHook()) {
    MessageBoxW(nullptr, L"无法安装键盘钩子，程序退出。", kAppName, MB_ICONERROR);
    UnregisterPowerNotifications();
    CloseHandle(mutex);
    Gdiplus::GdiplusShutdown(g_gdiplusToken);
    return 1;
  }

  /* 启动时尝试拉起看门狗；真正进入锁定前还会再次确认必须存活 */
  StartWatchdog();

  if (!AddTrayIcon()) {
    MessageBoxW(nullptr, L"创建托盘图标失败。", kAppName, MB_ICONERROR);
    RemoveKeyboardHook();
    UnregisterPowerNotifications();
    CloseHandle(mutex);
    Gdiplus::GdiplusShutdown(g_gdiplusToken);
    return 1;
  }

  MSG msg;
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }

  RemoveKeyboardHook();
  UnregisterPowerNotifications();
  RemoveTrayIcon();
  StopWatchdogHandleOnly();
  CloseHandle(mutex);
  Gdiplus::GdiplusShutdown(g_gdiplusToken);
  return (int)msg.wParam;
}
