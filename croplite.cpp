// Made by Kushagra
// CropLite: a small tray version of PowerToys Crop And Lock, following its source
// (microsoft/PowerToys, MIT License, Copyright (c) Microsoft Corporation).
// Ctrl+Win+Shift+R  crop the active window (drag a box, Esc cancels)
// Ctrl+Win+Shift+T  thumbnail crop (live picture, not clickable)
// Ctrl+Win+Shift+X  restore all cropped windows
// Closing a crop window restores the original.
// Right-click the tray icon > Settings (or double-click it). Hotkeys can be changed there.
#ifndef UNICODE
#define UNICODE
#define _UNICODE
#endif
#include <windows.h>
#include <windowsx.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <commctrl.h>
#include <commdlg.h>
#include <algorithm>
#include <string>
#include <vector>
#include <cstdlib>

struct Crop {
    HWND host, target;
    LONG_PTR style, exStyle;
    WINDOWPLACEMENT placement;
    RECT rect;
    HTHUMBNAIL thumb;  // set in thumbnail mode only
    SIZE size;
    SIZE limit;  // most of the app that can be shown (reparent mode)
};

static std::vector<Crop> g_crops;
static HINSTANCE g_inst;
static HWND g_main, g_overlay, g_pending;
static POINT g_start, g_end;
static bool g_dragging, g_thumbMode;
static UINT g_taskbarMsg;

enum { HK_CROP = 1, HK_RESTORE = 2, HK_THUMB = 3, WM_TRAY = WM_APP + 1, ID_RESTORE = 10, ID_QUIT = 11, ID_SETTINGS = 12 };

static void Warn(const wchar_t* text) { MessageBoxW(nullptr, text, L"CropLite", MB_ICONWARNING | MB_TOPMOST); }

// ---------------------------------------------------------------- settings
struct Settings {
    DWORD bar = 0;                  // 0 dark, 1 light, 2 custom
    DWORD barColor = RGB(32, 32, 32);
    DWORD icon = 0;                 // 0 white, 1 black, 2 white on black tile, 3 custom file
    wchar_t iconFile[MAX_PATH] = L"";
    DWORD onTop = 1;
    DWORD dim = 1;                  // 0 light, 1 medium, 2 strong
    DWORD keys[3] = { MAKELONG('R', MOD_CONTROL | MOD_WIN | MOD_SHIFT),    // crop
                      MAKELONG('T', MOD_CONTROL | MOD_WIN | MOD_SHIFT),    // thumbnail
                      MAKELONG('X', MOD_CONTROL | MOD_WIN | MOD_SHIFT) };  // restore all
};
static Settings g_set;
static const wchar_t* const REG_APP = L"Software\\CropLite";
static const wchar_t* const REG_RUN = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static const wchar_t* const REG_APPROVED =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";
static const int HOTKEY_ID[3] = { HK_CROP, HK_THUMB, HK_RESTORE };

static void LoadNum(const wchar_t* name, DWORD& value, DWORD max) {
    DWORD v, size = sizeof(v);
    if (!RegGetValueW(HKEY_CURRENT_USER, REG_APP, name, RRF_RT_REG_DWORD, nullptr, &v, &size) && v <= max)
        value = v;
}

static void SaveNum(const wchar_t* name, DWORD v) {
    RegSetKeyValueW(HKEY_CURRENT_USER, REG_APP, name, REG_DWORD, &v, sizeof(v));
}

static void LoadSettings() {
    LoadNum(L"TitleBar", g_set.bar, 2);
    LoadNum(L"TitleColor", g_set.barColor, 0xFFFFFF);
    LoadNum(L"Icon", g_set.icon, 3);
    LoadNum(L"OnTop", g_set.onTop, 1);
    LoadNum(L"Dim", g_set.dim, 2);
    LoadNum(L"KeyCrop", g_set.keys[0], 0xFFFFFFFF);
    LoadNum(L"KeyThumb", g_set.keys[1], 0xFFFFFFFF);
    LoadNum(L"KeyRestore", g_set.keys[2], 0xFFFFFFFF);
    DWORD size = sizeof(g_set.iconFile);
    if (RegGetValueW(HKEY_CURRENT_USER, REG_APP, L"IconFile", RRF_RT_REG_SZ, nullptr, g_set.iconFile, &size))
        g_set.iconFile[0] = 0;
}

static void SaveSettings() {
    SaveNum(L"TitleBar", g_set.bar);
    SaveNum(L"TitleColor", g_set.barColor);
    SaveNum(L"Icon", g_set.icon);
    SaveNum(L"OnTop", g_set.onTop);
    SaveNum(L"Dim", g_set.dim);
    SaveNum(L"KeyCrop", g_set.keys[0]);
    SaveNum(L"KeyThumb", g_set.keys[1]);
    SaveNum(L"KeyRestore", g_set.keys[2]);
    RegSetKeyValueW(HKEY_CURRENT_USER, REG_APP, L"IconFile", REG_SZ, g_set.iconFile,
                    (DWORD)((wcslen(g_set.iconFile) + 1) * sizeof(wchar_t)));
}

// On unless missing, or switched off in Task Manager's Startup apps list.
static bool StartupOn() {
    if (RegGetValueW(HKEY_CURRENT_USER, REG_RUN, L"CropLite", RRF_RT_REG_SZ, nullptr, nullptr, nullptr))
        return false;
    BYTE state[16] = {};
    DWORD size = sizeof(state);
    if (!RegGetValueW(HKEY_CURRENT_USER, REG_APPROVED, L"CropLite", RRF_RT_REG_BINARY, nullptr, state, &size))
        return !(state[0] & 1);
    return true;
}

static bool SetStartup(bool on) {
    if (!on) {
        LSTATUS s = RegDeleteKeyValueW(HKEY_CURRENT_USER, REG_RUN, L"CropLite");
        return s == ERROR_SUCCESS || s == ERROR_FILE_NOT_FOUND;
    }
    wchar_t path[MAX_PATH], quoted[MAX_PATH + 3];
    DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (!n || n >= MAX_PATH) return false;
    wsprintfW(quoted, L"\"%s\"", path);
    RegDeleteKeyValueW(HKEY_CURRENT_USER, REG_APPROVED, L"CropLite");
    return !RegSetKeyValueW(HKEY_CURRENT_USER, REG_RUN, L"CropLite", REG_SZ, quoted,
                            (DWORD)((wcslen(quoted) + 1) * sizeof(wchar_t)));
}

// The chosen icon at the given size. Falls back to the white mark if a custom file is gone.
// Icons are kept until exit, because open windows may still be showing them.
struct CachedIcon { DWORD choice; int size; std::wstring file; HICON icon; };
static std::vector<CachedIcon> g_icons;

static HICON AppIcon(int size) {
    std::wstring file = g_set.icon == 3 ? g_set.iconFile : L"";
    for (const CachedIcon& c : g_icons)
        if (c.choice == g_set.icon && c.size == size && c.file == file) return c.icon;
    HICON h = nullptr;
    if (g_set.icon == 3)
        h = (HICON)LoadImageW(nullptr, g_set.iconFile, IMAGE_ICON, size, size, LR_LOADFROMFILE);
    if (!h) {
        int id = g_set.icon == 1 ? 3 : g_set.icon == 2 ? 1 : 2;
        h = (HICON)LoadImageW(g_inst, MAKEINTRESOURCEW(id), IMAGE_ICON, size, size, 0);
    }
    g_icons.push_back({ g_set.icon, size, file, h });
    return h;
}

static void StyleHost(HWND host) {
    BOOL dark = g_set.bar != 1;
    COLORREF back = 0xFFFFFFFF /* DWMWA_COLOR_DEFAULT */, text = 0xFFFFFFFF;
    if (g_set.bar == 2) {
        back = g_set.barColor;
        int light = (GetRValue(back) * 299 + GetGValue(back) * 587 + GetBValue(back) * 114) / 1000;
        dark = light < 140;
        text = dark ? RGB(255, 255, 255) : RGB(0, 0, 0);
    }
    DwmSetWindowAttribute(host, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
    DwmSetWindowAttribute(host, 35 /* DWMWA_CAPTION_COLOR */, &back, sizeof(back));
    DwmSetWindowAttribute(host, 36 /* DWMWA_TEXT_COLOR */, &text, sizeof(text));
    SendMessageW(host, WM_SETICON, ICON_SMALL, (LPARAM)AppIcon(GetSystemMetrics(SM_CXSMICON)));
    SendMessageW(host, WM_SETICON, ICON_BIG, (LPARAM)AppIcon(GetSystemMetrics(SM_CXICON)));
}

// Give the window back exactly as it was.
static void Release(const Crop& c) {
    if (c.thumb) { DwmUnregisterThumbnail(c.thumb); return; }
    if (!IsWindow(c.target)) return;
    SetWindowPos(c.target, nullptr, c.rect.left, c.rect.top, c.rect.right - c.rect.left,
                 c.rect.bottom - c.rect.top, SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    SetParent(c.target, nullptr);
    WINDOWPLACEMENT p = c.placement;
    if (p.showCmd != SW_SHOWMAXIMIZED) p.showCmd = SW_RESTORE;
    SetWindowPlacement(c.target, &p);
    SetWindowLongPtrW(c.target, GWL_EXSTYLE, c.exStyle);
    SetWindowLongPtrW(c.target, GWL_STYLE, c.style & ~(LONG_PTR)WS_CHILD);
    RedrawWindow(c.target, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_FRAME | RDW_ALLCHILDREN);
}

static int FindByHost(HWND h) {
    for (size_t i = 0; i < g_crops.size(); ++i)
        if (g_crops[i].host == h) return (int)i;
    return -1;
}

// Always release the target BEFORE destroying its host, or the target dies with it.
static void CloseCrop(HWND host) {
    int i = FindByHost(host);
    if (i >= 0) {
        Crop c = g_crops[i];
        g_crops.erase(g_crops.begin() + i);
        Release(c);
    }
    DestroyWindow(host);
}

static void RestoreAll() {
    while (!g_crops.empty()) CloseCrop(g_crops.back().host);
}

static LRESULT CALLBACK HostProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    int i = FindByHost(h);
    if (m == WM_CLOSE) { CloseCrop(h); return 0; }
    if (i >= 0 && !g_crops[i].thumb) {
        const Crop& c = g_crops[i];
        if (m == WM_SIZE && w != SIZE_MINIMIZED) {  // bigger window shows more of the app
            HWND box = FindWindowExW(h, nullptr, L"CropLiteBox", nullptr);
            if (box) SetWindowPos(box, nullptr, 0, 0, LOWORD(l), HIWORD(l), SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        if (m == WM_GETMINMAXINFO) {  // but never past the app's edge
            RECT r = { 0, 0, c.limit.cx, c.limit.cy };
            AdjustWindowRectExForDpi(&r, (DWORD)GetWindowLongPtrW(h, GWL_STYLE), FALSE, 0, GetDpiForWindow(h));
            ((MINMAXINFO*)l)->ptMaxTrackSize = { r.right - r.left, r.bottom - r.top };
            return 0;
        }
        // hand activation to the real window
        HWND t = g_crops[i].target;
        if (m == WM_MOUSEACTIVATE) {
            if (GetForegroundWindow() != t) SetForegroundWindow(t);
            return MA_NOACTIVATE;
        }
        if (m == WM_ACTIVATE && LOWORD(w) == WA_ACTIVE) SetForegroundWindow(t);
    }
    if (i >= 0 && g_crops[i].thumb && m == WM_SIZE) {  // scale, keeping the shape
        const Crop& c = g_crops[i];
        RECT r;
        GetClientRect(h, &r);
        double k = std::min((double)r.right / c.size.cx, (double)r.bottom / c.size.cy);
        int dw = (int)(c.size.cx * k), dh = (int)(c.size.cy * k);
        DWM_THUMBNAIL_PROPERTIES p = {};
        p.dwFlags = DWM_TNP_RECTDESTINATION;
        p.rcDestination = { (r.right - dw) / 2, (r.bottom - dh) / 2, (r.right + dw) / 2, (r.bottom + dh) / 2 };
        DwmUpdateThumbnailProperties(c.thumb, &p);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

// Windows 11 apps built this way (Notepad, Paint) break when reparented.
static BOOL CALLBACK FindModern(HWND h, LPARAM found) {
    wchar_t cls[128] = L"";
    GetClassNameW(h, cls, 128);
    if (!wcscmp(cls, L"Microsoft.UI.Content.DesktopChildSiteBridge")) *(bool*)found = true;
    return !*(bool*)found;
}

static bool IsModern(HWND h) {
    wchar_t cls[64] = L"";
    GetClassNameW(h, cls, 64);
    bool found = !wcscmp(cls, L"ApplicationFrameWindow");
    if (!found) EnumChildWindows(h, FindModern, (LPARAM)&found);
    return found;
}

static void MakeCrop(HWND target, RECT sel) {
    if (!IsWindow(target)) return;
    bool thumb = g_thumbMode || IsModern(target);
    Crop c = {};
    c.target = target;
    c.placement.length = sizeof(c.placement);
    GetWindowPlacement(target, &c.placement);
    GetWindowRect(target, &c.rect);
    c.style = GetWindowLongPtrW(target, GWL_STYLE);
    c.exStyle = GetWindowLongPtrW(target, GWL_EXSTYLE);
    RECT w = c.rect;
    int cw = sel.right - sel.left, ch = sel.bottom - sel.top;
    c.size = { cw, ch };

    DWORD style = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
    if (!thumb) style &= ~WS_MAXIMIZEBOX;
    c.limit = { w.right - sel.left, w.bottom - sel.top };
    RECT r = sel;
    AdjustWindowRectExForDpi(&r, style, FALSE, 0, GetDpiForWindow(target));
    wchar_t title[256] = L"Cropped window";
    GetWindowTextW(target, title, 256);
    c.host = CreateWindowExW(0, L"CropLiteHost", title, style, r.left, r.top, r.right - r.left,
                             r.bottom - r.top, nullptr, nullptr, g_inst, nullptr);
    if (!c.host) return;
    StyleHost(c.host);

    if (thumb) {
        if (FAILED(DwmRegisterThumbnail(c.host, target, &c.thumb))) {
            DestroyWindow(c.host);
            Warn(L"Windows could not make a thumbnail of this window.");
            return;
        }
        DWM_THUMBNAIL_PROPERTIES p = {};
        p.dwFlags = DWM_TNP_SOURCECLIENTAREAONLY | DWM_TNP_VISIBLE | DWM_TNP_OPACITY |
                    DWM_TNP_RECTDESTINATION | DWM_TNP_RECTSOURCE;
        p.fSourceClientAreaOnly = FALSE;
        p.fVisible = TRUE;
        p.opacity = 255;
        p.rcDestination = { 0, 0, cw, ch };
        p.rcSource = { sel.left - w.left, sel.top - w.top, sel.right - w.left, sel.bottom - w.top };
        DwmUpdateThumbnailProperties(c.thumb, &p);
        g_crops.push_back(c);
        SetWindowPos(c.host, g_set.onTop ? HWND_TOPMOST : HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
        return;
    }

    if (IsZoomed(target)) {
        // Leave the maximized state but keep the same size, so the selection still lines up.
        ShowWindow(target, SW_RESTORE);
        SetWindowPos(target, nullptr, w.left, w.top, w.right - w.left, w.bottom - w.top, SWP_NOZORDER);
    }
    HWND box = CreateWindowExW(0, L"CropLiteBox", L"", WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
                               0, 0, cw, ch, c.host, nullptr, g_inst, nullptr);
    SetWindowPos(c.host, g_set.onTop ? HWND_TOPMOST : HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW | SWP_NOACTIVATE);
    SetParent(target, box);
    SetWindowLongPtrW(target, GWL_STYLE, GetWindowLongPtrW(target, GWL_STYLE) | WS_CHILD);
    if (!box || GetAncestor(target, GA_PARENT) != box) {
        Release(c);
        DestroyWindow(c.host);
        Warn(L"Windows would not allow this window to be cropped. It may be running as administrator.");
        return;
    }
    g_crops.push_back(c);
    SetWindowPos(target, nullptr, w.left - sel.left, w.top - sel.top, 0, 0,
                 SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
    SetForegroundWindow(target);
}

static RECT DragRect() {
    RECT r = { std::min(g_start.x, g_end.x), std::min(g_start.y, g_end.y),
               std::max(g_start.x, g_end.x), std::max(g_start.y, g_end.y) };
    return r;
}

static LRESULT CALLBACK OverlayProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_LBUTTONDOWN:
        g_start = g_end = { GET_X_LPARAM(l), GET_Y_LPARAM(l) };
        g_dragging = true;
        SetCapture(h);
        return 0;
    case WM_MOUSEMOVE:
        if (g_dragging) {
            g_end = { GET_X_LPARAM(l), GET_Y_LPARAM(l) };
            InvalidateRect(h, nullptr, TRUE);
        }
        return 0;
    case WM_LBUTTONUP: {
        if (!g_dragging) return 0;
        g_dragging = false;
        ReleaseCapture();
        g_end = { GET_X_LPARAM(l), GET_Y_LPARAM(l) };
        RECT local = DragRect(), client, sel;
        GetClientRect(h, &client);
        IntersectRect(&sel, &local, &client);
        MapWindowPoints(h, nullptr, (POINT*)&sel, 2);
        HWND target = g_pending;
        DestroyWindow(h);
        if (sel.right - sel.left >= 40 && sel.bottom - sel.top >= 40) MakeCrop(target, sel);
        return 0;
    }
    case WM_KEYDOWN:
        if (w == VK_ESCAPE) DestroyWindow(h);
        return 0;
    case WM_RBUTTONUP:
        DestroyWindow(h);
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        if (g_dragging) {
            RECT r = DragRect();
            FillRect(dc, &r, (HBRUSH)GetStockObject(WHITE_BRUSH));
        }
        EndPaint(h, &ps);
        return 0;
    }
    case WM_DESTROY:
        g_overlay = nullptr;
        g_dragging = false;
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

static void StartCrop() {
    if (g_overlay) return;
    HWND t = GetForegroundWindow();
    if (!t || t == GetShellWindow() || FindByHost(t) >= 0) return;
    DWORD pid = 0;
    GetWindowThreadProcessId(t, &pid);
    if (pid == GetCurrentProcessId()) return;
    wchar_t cls[64] = L"";
    GetClassNameW(t, cls, 64);
    if (!wcscmp(cls, L"Progman") || !wcscmp(cls, L"WorkerW") || !wcscmp(cls, L"Shell_TrayWnd")) return;
    RECT r;
    GetWindowRect(t, &r);
    g_pending = t;
    g_overlay = CreateWindowExW(WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TOOLWINDOW, L"CropLiteOverlay", L"",
                                WS_POPUP, r.left, r.top, r.right - r.left, r.bottom - r.top,
                                nullptr, nullptr, g_inst, nullptr);
    if (!g_overlay) return;
    const BYTE shade[3] = { 60, 100, 160 };
    SetLayeredWindowAttributes(g_overlay, 0, shade[g_set.dim], LWA_ALPHA);
    ShowWindow(g_overlay, SW_SHOW);
    SetForegroundWindow(g_overlay);
}

static void Tray(DWORD action) {
    NOTIFYICONDATAW n = {};
    n.cbSize = sizeof(n);
    n.hWnd = g_main;
    n.uID = 1;
    n.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    n.uCallbackMessage = WM_TRAY;
    n.hIcon = AppIcon(GetSystemMetrics(SM_CXSMICON));
    lstrcpyW(n.szTip, L"CropLite - double-click for settings");
    Shell_NotifyIconW(action, &n);
}

// ---------------------------------------------------------------- settings window
enum {
    C_STARTUP = 100, C_BAR, C_COLOR, C_ICON, C_BROWSE, C_PREVIEW, C_ONTOP, C_DIM,
    C_MOD = 200,  // 4 check boxes per hotkey row
    C_KEY = 220,  // one key list per row
    C_DEFAULTS = 230
};
static HWND g_settings;
static HFONT g_font, g_bold;
static Settings g_edit;  // what the window shows, applied on Save
struct Item { HWND h; RECT r; bool bold; };
static std::vector<Item> g_items;
static const UINT MODS[4] = { MOD_CONTROL, MOD_WIN, MOD_SHIFT, MOD_ALT };
static const int CLIENT_W = 460, CLIENT_H = 490;

static HWND Add(const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h,
                int id, bool bold = false) {
    HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, g_settings,
                             (HMENU)(INT_PTR)id, g_inst, nullptr);
    g_items.push_back({ c, { x, y, w, h }, bold });
    return c;
}

static void Layout() {
    UINT dpi = GetDpiForWindow(g_settings);
    NONCLIENTMETRICSW m = {};
    m.cbSize = sizeof(m);
    SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(m), &m, 0, dpi);
    if (g_font) DeleteObject(g_font);
    if (g_bold) DeleteObject(g_bold);
    g_font = CreateFontIndirectW(&m.lfMessageFont);
    m.lfMessageFont.lfWeight = FW_SEMIBOLD;
    g_bold = CreateFontIndirectW(&m.lfMessageFont);
    for (const Item& i : g_items) {
        SendMessageW(i.h, WM_SETFONT, (WPARAM)(i.bold ? g_bold : g_font), TRUE);
        SetWindowPos(i.h, nullptr, MulDiv(i.r.left, dpi, 96), MulDiv(i.r.top, dpi, 96),
                     MulDiv(i.r.right, dpi, 96), MulDiv(i.r.bottom, dpi, 96), SWP_NOZORDER | SWP_NOACTIVATE);
    }
    InvalidateRect(g_settings, nullptr, TRUE);
}

static HWND Ctl(int id) { return GetDlgItem(g_settings, id); }
static int Sel(int id) { return (int)SendMessageW(Ctl(id), CB_GETCURSEL, 0, 0); }
static void Check(int id, bool on) { SendMessageW(Ctl(id), BM_SETCHECK, on, 0); }
static bool Checked(int id) { return SendMessageW(Ctl(id), BM_GETCHECK, 0, 0) == BST_CHECKED; }

static void Preview() {
    Settings keep = g_set;
    g_set = g_edit;
    int size = MulDiv(24, GetDpiForWindow(g_settings), 96);
    HICON icon = (HICON)CopyImage(AppIcon(size), IMAGE_ICON, size, size, 0);
    g_set = keep;
    HICON old = (HICON)SendMessageW(Ctl(C_PREVIEW), STM_SETICON, (WPARAM)icon, 0);
    if (old) DestroyIcon(old);
    InvalidateRect(Ctl(C_PREVIEW), nullptr, TRUE);
}

static void Fill(bool startup) {
    Check(C_STARTUP, startup);
    SendMessageW(Ctl(C_BAR), CB_SETCURSEL, g_edit.bar, 0);
    EnableWindow(Ctl(C_COLOR), g_edit.bar == 2);
    SendMessageW(Ctl(C_ICON), CB_SETCURSEL, g_edit.icon, 0);
    EnableWindow(Ctl(C_BROWSE), g_edit.icon == 3);
    Check(C_ONTOP, g_edit.onTop);
    SendMessageW(Ctl(C_DIM), CB_SETCURSEL, g_edit.dim, 0);
    for (int row = 0; row < 3; ++row) {
        for (int k = 0; k < 4; ++k) Check(C_MOD + row * 4 + k, HIWORD(g_edit.keys[row]) & MODS[k]);
        int count = (int)SendMessageW(Ctl(C_KEY + row), CB_GETCOUNT, 0, 0);
        for (int i = 0; i < count; ++i)
            if (SendMessageW(Ctl(C_KEY + row), CB_GETITEMDATA, i, 0) == LOWORD(g_edit.keys[row]))
                SendMessageW(Ctl(C_KEY + row), CB_SETCURSEL, i, 0);
    }
    Preview();
}

// Registers each hotkey that is free. Returns the first row that failed, or -1.
static int RegisterKeys(const DWORD keys[3]) {
    int bad = -1;
    for (int i = 0; i < 3; ++i) UnregisterHotKey(g_main, HOTKEY_ID[i]);
    for (int i = 0; i < 3; ++i)
        if (!RegisterHotKey(g_main, HOTKEY_ID[i], HIWORD(keys[i]) | MOD_NOREPEAT, LOWORD(keys[i])) && bad < 0)
            bad = i;
    return bad;
}

static void SettingsWarn(const wchar_t* text) {
    MessageBoxW(g_settings, text, L"CropLite", MB_ICONWARNING);
}

static bool Save() {
    for (int row = 0; row < 3; ++row) {
        UINT mods = 0;
        for (int k = 0; k < 4; ++k)
            if (Checked(C_MOD + row * 4 + k)) mods |= MODS[k];
        UINT vk = (UINT)SendMessageW(Ctl(C_KEY + row), CB_GETITEMDATA, Sel(C_KEY + row), 0);
        if (!(mods & (MOD_CONTROL | MOD_WIN | MOD_ALT))) {
            SettingsWarn(L"Each hotkey needs Ctrl, Win or Alt.");
            return false;
        }
        g_edit.keys[row] = MAKELONG(vk, mods);
    }
    if (g_edit.keys[0] == g_edit.keys[1] || g_edit.keys[0] == g_edit.keys[2] || g_edit.keys[1] == g_edit.keys[2]) {
        SettingsWarn(L"Two actions use the same hotkey.");
        return false;
    }
    int bad = RegisterKeys(g_edit.keys);
    if (bad >= 0) {
        RegisterKeys(g_set.keys);
        const wchar_t* names[3] = { L"Crop", L"Thumbnail", L"Restore all" };
        wchar_t text[160];
        wsprintfW(text, L"The \"%s\" hotkey is already used by Windows or another app. Pick another.", names[bad]);
        SettingsWarn(text);
        return false;
    }
    g_edit.onTop = Checked(C_ONTOP);
    g_edit.dim = Sel(C_DIM);
    g_set = g_edit;
    SaveSettings();
    if (Checked(C_STARTUP) != StartupOn() && !SetStartup(Checked(C_STARTUP)))
        SettingsWarn(L"Windows did not allow the start-up setting to be changed.");
    Tray(NIM_MODIFY);
    for (const Crop& c : g_crops) {
        StyleHost(c.host);
        SetWindowPos(c.host, g_set.onTop ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    return true;
}

static void Browse() {
    wchar_t file[MAX_PATH] = L"";
    OPENFILENAMEW o = {};
    o.lStructSize = sizeof(o);
    o.hwndOwner = g_settings;
    o.lpstrFilter = L"Icon files (*.ico)\0*.ico\0";
    o.lpstrFile = file;
    o.nMaxFile = MAX_PATH;
    o.Flags = OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&o)) return;
    HICON test = (HICON)LoadImageW(nullptr, file, IMAGE_ICON, 32, 32, LR_LOADFROMFILE);
    if (!test) { SettingsWarn(L"That file could not be read as an icon."); return; }
    DestroyIcon(test);
    lstrcpynW(g_edit.iconFile, file, MAX_PATH);
    Preview();
}

static void PickColor() {
    static COLORREF custom[16];
    CHOOSECOLORW c = {};
    c.lStructSize = sizeof(c);
    c.hwndOwner = g_settings;
    c.rgbResult = g_edit.barColor;
    c.lpCustColors = custom;
    c.Flags = CC_FULLOPEN | CC_RGBINIT;
    if (ChooseColorW(&c)) g_edit.barColor = c.rgbResult;
}

static LRESULT CALLBACK SettingsProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_COMMAND: {
        int id = LOWORD(w), code = HIWORD(w);
        if (id == C_BAR && code == CBN_SELCHANGE) {
            g_edit.bar = Sel(C_BAR);
            EnableWindow(Ctl(C_COLOR), g_edit.bar == 2);
        }
        if (id == C_ICON && code == CBN_SELCHANGE) {
            g_edit.icon = Sel(C_ICON);
            EnableWindow(Ctl(C_BROWSE), g_edit.icon == 3);
            Preview();
        }
        if (id == C_COLOR) PickColor();
        if (id == C_BROWSE) Browse();
        if (id == C_DEFAULTS) {
            g_edit = Settings();
            Fill(Checked(C_STARTUP));
        }
        if (id == IDOK && Save()) DestroyWindow(h);
        if (id == IDCANCEL) DestroyWindow(h);
        return 0;
    }
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN:
        // The icon preview sits on grey so both the white and the black mark show.
        if ((HWND)l == GetDlgItem(h, C_PREVIEW)) {
            static HBRUSH grey = CreateSolidBrush(RGB(128, 128, 128));
            return (LRESULT)grey;
        }
        SetBkColor((HDC)w, GetSysColor(COLOR_WINDOW));
        return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
    case WM_DPICHANGED: {
        const RECT* r = (const RECT*)l;
        SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        Layout();
        Preview();
        return 0;
    }
    case WM_DESTROY:
        g_settings = nullptr;
        g_items.clear();
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

static void OpenSettings() {
    if (g_settings) {
        ShowWindow(g_settings, SW_RESTORE);
        SetForegroundWindow(g_settings);
        return;
    }
    g_edit = g_set;
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    g_settings = CreateWindowExW(WS_EX_CONTROLPARENT, L"CropLiteSettings", L"CropLite settings", style,
                                 CW_USEDEFAULT, CW_USEDEFAULT, 100, 100, nullptr, nullptr, g_inst, nullptr);
    if (!g_settings) return;
    UINT dpi = GetDpiForWindow(g_settings);
    RECT r = { 0, 0, MulDiv(CLIENT_W, dpi, 96), MulDiv(CLIENT_H, dpi, 96) };
    AdjustWindowRectExForDpi(&r, style, FALSE, WS_EX_CONTROLPARENT, dpi);
    MONITORINFO mi = { sizeof(mi) };
    GetMonitorInfoW(MonitorFromWindow(g_settings, MONITOR_DEFAULTTOPRIMARY), &mi);
    int w = r.right - r.left, h = r.bottom - r.top;
    SetWindowPos(g_settings, nullptr, (mi.rcWork.left + mi.rcWork.right - w) / 2,
                 (mi.rcWork.top + mi.rcWork.bottom - h) / 2, w, h, SWP_NOZORDER);

    const DWORD CHECK = BS_AUTOCHECKBOX | WS_TABSTOP, LIST = CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP;
    const DWORD PUSH = BS_PUSHBUTTON | WS_TABSTOP;
    Add(L"STATIC", L"General", 0, 20, 14, 200, 20, -1, true);
    Add(L"BUTTON", L"Start CropLite when Windows starts", CHECK, 28, 38, 320, 22, C_STARTUP);

    Add(L"STATIC", L"Look", 0, 20, 74, 200, 20, -1, true);
    Add(L"STATIC", L"Title bar colour", 0, 28, 102, 120, 20, -1);
    HWND bar = Add(L"COMBOBOX", L"", LIST, 160, 98, 160, 200, C_BAR);
    for (const wchar_t* s : { L"Dark", L"Light", L"Custom" }) SendMessageW(bar, CB_ADDSTRING, 0, (LPARAM)s);
    Add(L"BUTTON", L"Pick\x2026", PUSH, 330, 97, 90, 26, C_COLOR);
    Add(L"STATIC", L"Icon", 0, 28, 136, 80, 20, -1);
    Add(L"STATIC", L"", SS_ICON | SS_CENTERIMAGE, 118, 130, 32, 32, C_PREVIEW);
    HWND icon = Add(L"COMBOBOX", L"", LIST, 160, 132, 160, 200, C_ICON);
    for (const wchar_t* s : { L"White mark", L"Black mark", L"White on black", L"My own .ico file" })
        SendMessageW(icon, CB_ADDSTRING, 0, (LPARAM)s);
    Add(L"BUTTON", L"Browse\x2026", PUSH, 330, 131, 90, 26, C_BROWSE);

    Add(L"STATIC", L"Crop windows", 0, 20, 178, 200, 20, -1, true);
    Add(L"BUTTON", L"Keep cropped windows on top", CHECK, 28, 202, 320, 22, C_ONTOP);
    Add(L"STATIC", L"Selection shading", 0, 28, 236, 120, 20, -1);
    HWND dim = Add(L"COMBOBOX", L"", LIST, 160, 232, 160, 200, C_DIM);
    for (const wchar_t* s : { L"Light", L"Medium", L"Strong" }) SendMessageW(dim, CB_ADDSTRING, 0, (LPARAM)s);

    Add(L"STATIC", L"Hotkeys", 0, 20, 272, 200, 20, -1, true);
    const wchar_t* rows[3] = { L"Crop (clickable)", L"Thumbnail crop", L"Restore all" };
    const wchar_t* mods[4] = { L"Ctrl", L"Win", L"Shift", L"Alt" };
    for (int row = 0; row < 3; ++row) {
        int y = 300 + row * 34;
        Add(L"STATIC", rows[row], 0, 28, y + 3, 110, 20, -1);
        for (int k = 0; k < 4; ++k)
            Add(L"BUTTON", mods[k], CHECK, 144 + k * 56, y, 54, 22, C_MOD + row * 4 + k);
        HWND key = Add(L"COMBOBOX", L"", LIST, 372, y - 1, 66, 260, C_KEY + row);
        auto item = [key](const wchar_t* name, UINT vk) {
            int i = (int)SendMessageW(key, CB_ADDSTRING, 0, (LPARAM)name);
            SendMessageW(key, CB_SETITEMDATA, i, vk);
        };
        for (wchar_t ch = 'A'; ch <= 'Z'; ++ch) { wchar_t s[2] = { ch, 0 }; item(s, ch); }
        for (wchar_t ch = '0'; ch <= '9'; ++ch) { wchar_t s[2] = { ch, 0 }; item(s, ch); }
        for (int f = 1; f <= 11; ++f) { wchar_t s[4]; wsprintfW(s, L"F%d", f); item(s, VK_F1 + f - 1); }
    }

    Add(L"BUTTON", L"Defaults", PUSH, 20, 444, 90, 30, C_DEFAULTS);
    Add(L"BUTTON", L"Save", BS_DEFPUSHBUTTON | WS_TABSTOP, 252, 444, 90, 30, IDOK);
    Add(L"BUTTON", L"Cancel", PUSH, 350, 444, 90, 30, IDCANCEL);

    Layout();
    Fill(StartupOn());
    SendMessageW(g_settings, WM_SETICON, ICON_SMALL, (LPARAM)AppIcon(GetSystemMetrics(SM_CXSMICON)));
    SendMessageW(g_settings, WM_SETICON, ICON_BIG, (LPARAM)LoadIconW(g_inst, MAKEINTRESOURCEW(1)));
    ShowWindow(g_settings, SW_SHOW);
    SetForegroundWindow(g_settings);
    SetFocus(Ctl(C_STARTUP));
}

static LRESULT CALLBACK MainProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == g_taskbarMsg) { Tray(NIM_ADD); return 0; }  // Explorer restarted
    switch (m) {
    case WM_HOTKEY:
        if (w == HK_RESTORE) RestoreAll();
        else if (!g_overlay) { g_thumbMode = (w == HK_THUMB); StartCrop(); }
        return 0;
    case WM_TIMER:  // drop crops whose app has closed
        for (size_t i = g_crops.size(); i-- > 0;)
            if (!IsWindow(g_crops[i].target)) CloseCrop(g_crops[i].host);
        return 0;
    case WM_TRAY:
        if (LOWORD(l) == WM_LBUTTONDBLCLK) OpenSettings();
        if (LOWORD(l) == WM_RBUTTONUP) {
            HMENU menu = CreatePopupMenu();
            AppendMenuW(menu, MF_STRING, ID_SETTINGS, L"Settings\x2026");
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(menu, MF_STRING, ID_RESTORE, L"Restore all");
            AppendMenuW(menu, MF_STRING, ID_QUIT, L"Quit");
            AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, L"Made by Kushagra");
            POINT p;
            GetCursorPos(&p);
            SetForegroundWindow(h);
            TrackPopupMenu(menu, TPM_RIGHTBUTTON, p.x, p.y, 0, h, nullptr);
            DestroyMenu(menu);
        }
        return 0;
    case WM_COMMAND:
        if (LOWORD(w) == ID_SETTINGS) OpenSettings();
        if (LOWORD(w) == ID_RESTORE) RestoreAll();
        if (LOWORD(w) == ID_QUIT) DestroyWindow(h);
        return 0;
    case WM_QUERYENDSESSION:
        RestoreAll();
        return TRUE;
    case WM_CLOSE:
        DestroyWindow(h);
        return 0;
    case WM_DESTROY:
        RestoreAll();
        Tray(NIM_DELETE);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

static LONG WINAPI OnCrash(EXCEPTION_POINTERS*) {
    for (const Crop& c : g_crops) Release(c);
    return EXCEPTION_CONTINUE_SEARCH;
}

static void Register(const wchar_t* name, WNDPROC proc, HBRUSH brush, LPCWSTR cursor) {
    WNDCLASSW wc = {};
    wc.lpfnWndProc = proc;
    wc.hInstance = g_inst;
    wc.lpszClassName = name;
    wc.hIcon = LoadIconW(g_inst, MAKEINTRESOURCEW(2));
    wc.hbrBackground = brush;
    wc.hCursor = LoadCursorW(nullptr, cursor);
    RegisterClassW(&wc);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
    CreateMutexW(nullptr, TRUE, L"CropLite.SingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {  // opening it again shows Settings
        HWND running = FindWindowW(L"CropLiteMain", nullptr);
        if (running) {
            DWORD pid = 0;
            GetWindowThreadProcessId(running, &pid);
            AllowSetForegroundWindow(pid);
            PostMessageW(running, WM_COMMAND, ID_SETTINGS, 0);
        }
        return 0;
    }
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    SetUnhandledExceptionFilter(OnCrash);
    g_inst = inst;
    INITCOMMONCONTROLSEX cc = { sizeof(cc), ICC_STANDARD_CLASSES };
    InitCommonControlsEx(&cc);
    LoadSettings();
    if (StartupOn()) SetStartup(true);  // keep the path right if the .exe was moved

    Register(L"CropLiteMain", MainProc, nullptr, IDC_ARROW);
    Register(L"CropLiteHost", HostProc, (HBRUSH)GetStockObject(BLACK_BRUSH), IDC_ARROW);
    Register(L"CropLiteBox", DefWindowProcW, (HBRUSH)GetStockObject(BLACK_BRUSH), IDC_ARROW);
    Register(L"CropLiteOverlay", OverlayProc, (HBRUSH)GetStockObject(BLACK_BRUSH), IDC_CROSS);

    Register(L"CropLiteSettings", SettingsProc, GetSysColorBrush(COLOR_WINDOW), IDC_ARROW);

    g_taskbarMsg = RegisterWindowMessageW(L"TaskbarCreated");
    g_main = CreateWindowExW(WS_EX_TOOLWINDOW, L"CropLiteMain", L"CropLite", WS_POPUP,
                             0, 0, 0, 0, nullptr, nullptr, inst, nullptr);
    Tray(NIM_ADD);

    if (RegisterKeys(g_set.keys) >= 0) {
        Warn(L"A hotkey is already taken. Close PowerToys Crop And Lock or similar tools, "
             L"or pick another hotkey in Settings.");
        OpenSettings();
    }
    SetTimer(g_main, 1, 1000, nullptr);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (g_settings && IsDialogMessageW(g_settings, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}
