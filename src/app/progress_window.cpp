// The progress window: a small Windows 11 style dialog drawn with GDI. It
// follows the system light or dark theme and accent color, and the monitor DPI.

#include "progress_window.h"

#include <windows.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <objbase.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include <algorithm>
#include <thread>

#include "resource.h"

using Microsoft::WRL::ComPtr;

namespace iris {
namespace {

constexpr wchar_t kClassName[] = L"IrisMediaProgress";
constexpr wchar_t kTitle[] = L"Iris Media";
constexpr UINT kDoneMessage = WM_APP + 1;
constexpr UINT_PTR kShowTimer = 1;
constexpr UINT_PTR kRefreshTimer = 2;
constexpr UINT kShowDelayMs = 700;
constexpr UINT kRefreshMs = 100;
constexpr int kCancelId = IDCANCEL;  // Not IDOK, which Enter sends from anywhere in the window.

// Layout in 96-DPI pixels.
constexpr int kWidth = 420;
constexpr int kHeight = 152;
constexpr int kPadding = 24;
constexpr int kHeadingTop = 20;
constexpr int kDetailTop = 48;
constexpr int kBarTop = 82;
constexpr int kBarHeight = 4;
constexpr int kButtonWidth = 104;
constexpr int kButtonHeight = 32;
constexpr int kButtonTop = 104;

struct Theme {
    bool dark = false;
    COLORREF background{};
    COLORREF text{};
    COLORREF secondaryText{};
    COLORREF track{};
    COLORREF accent{};
    COLORREF buttonFill{};
    COLORREF buttonHover{};
    COLORREF buttonPressed{};
    COLORREF buttonBorder{};
};

DWORD ReadDword(const wchar_t* key, const wchar_t* name, DWORD fallback) {
    DWORD value = 0;
    DWORD size = sizeof(value);
    return RegGetValueW(HKEY_CURRENT_USER, key, name, RRF_RT_REG_DWORD, nullptr, &value, &size) == ERROR_SUCCESS
               ? value
               : fallback;
}

// The accent shades Windows 11 uses for filled controls: a lighter one on dark
// backgrounds, a darker one on light backgrounds.
COLORREF AccentColor(bool dark) {
    BYTE palette[32] = {};
    DWORD size = sizeof(palette);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Accent",
                     L"AccentPalette", RRF_RT_REG_BINARY, nullptr, palette, &size) == ERROR_SUCCESS &&
        size == sizeof(palette)) {
        const BYTE* shade = palette + (dark ? 1 : 4) * 4;  // Light 2 or Dark 1, stored as RGBA.
        return RGB(shade[0], shade[1], shade[2]);
    }
    return dark ? RGB(0x60, 0xCD, 0xFF) : RGB(0x00, 0x5F, 0xB8);
}

Theme CurrentTheme() {
    Theme theme;
    theme.dark = ReadDword(L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                           L"AppsUseLightTheme", 1) == 0;
    if (theme.dark) {
        theme.background = RGB(0x20, 0x20, 0x20);
        theme.text = RGB(0xFF, 0xFF, 0xFF);
        theme.secondaryText = RGB(0xC5, 0xC5, 0xC5);
        theme.track = RGB(0x45, 0x45, 0x45);
        theme.buttonFill = RGB(0x2D, 0x2D, 0x2D);
        theme.buttonHover = RGB(0x32, 0x32, 0x32);
        theme.buttonPressed = RGB(0x27, 0x27, 0x27);
        theme.buttonBorder = RGB(0x3A, 0x3A, 0x3A);
    } else {
        theme.background = RGB(0xF3, 0xF3, 0xF3);
        theme.text = RGB(0x1A, 0x1A, 0x1A);
        theme.secondaryText = RGB(0x5D, 0x5D, 0x5D);
        theme.track = RGB(0xD1, 0xD1, 0xD1);
        theme.buttonFill = RGB(0xFB, 0xFB, 0xFB);
        theme.buttonHover = RGB(0xF6, 0xF6, 0xF6);
        theme.buttonPressed = RGB(0xF0, 0xF0, 0xF0);
        theme.buttonBorder = RGB(0xE0, 0xE0, 0xE0);
    }
    theme.accent = AccentColor(theme.dark);
    return theme;
}

HFONT CreateUiFont(int pixels, int weight) {
    // Segoe UI Variable ships with Windows 11; Windows 10 has Segoe UI.
    for (const wchar_t* face : {L"Segoe UI Variable Text", L"Segoe UI"}) {
        HFONT font = CreateFontW(-pixels, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                 CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, face);
        if (!font) continue;
        const HDC dc = GetDC(nullptr);
        const HGDIOBJ previous = SelectObject(dc, font);
        wchar_t actual[LF_FACESIZE] = {};
        GetTextFaceW(dc, LF_FACESIZE, actual);
        SelectObject(dc, previous);
        ReleaseDC(nullptr, dc);
        if (lstrcmpiW(actual, face) == 0) return font;
        DeleteObject(font);
    }
    return CreateFontW(-pixels, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                       CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
}

std::wstring FileName(const std::wstring& path) {
    const size_t separator = path.find_last_of(L"\\/");
    return separator == std::wstring::npos ? path : path.substr(separator + 1);
}

class ProgressWindow {
public:
    ProgressWindow(const std::wstring& heading, const std::vector<std::wstring>& names, ProgressState& state)
        : heading_(heading), names_(names), state_(state), theme_(CurrentTheme()) {}

    ~ProgressWindow() {
        DeleteFonts();
        if (window_) DestroyWindow(window_);
    }

    ProgressWindow(const ProgressWindow&) = delete;
    ProgressWindow& operator=(const ProgressWindow&) = delete;

    HWND Create() {
        const HINSTANCE instance = GetModuleHandleW(nullptr);
        WNDCLASSEXW windowClass{sizeof(windowClass)};
        windowClass.lpfnWndProc = StaticWindowProc;
        windowClass.hInstance = instance;
        windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        windowClass.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(IDI_IRIS));
        windowClass.lpszClassName = kClassName;
        RegisterClassExW(&windowClass);

        // Centered on the monitor the user is working on (where the cursor is).
        POINT cursor{};
        GetCursorPos(&cursor);
        const HMONITOR monitor = MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST);
        MONITORINFO info{sizeof(info)};
        GetMonitorInfoW(monitor, &info);

        constexpr DWORD kStyle = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU;
        window_ = CreateWindowExW(0, kClassName, kTitle, kStyle, info.rcWork.left, info.rcWork.top, kWidth,
                                  kHeight, nullptr, nullptr, instance, this);
        if (!window_) return nullptr;
        button_ = CreateWindowExW(0, L"BUTTON", L"Cancel", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW, 0,
                                  0, 0, 0, window_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kCancelId)),
                                  instance, nullptr);
        SetWindowSubclass(button_, ButtonProc, 0, reinterpret_cast<DWORD_PTR>(this));
        // The focus ring only appears once the keyboard is used, as in dialogs.
        SendMessageW(window_, WM_CHANGEUISTATE, MAKEWPARAM(UIS_SET, UISF_HIDEFOCUS), 0);
        ApplyDpi(GetDpiForWindow(window_));

        RECT frame{};
        GetWindowRect(window_, &frame);
        const int width = frame.right - frame.left;
        const int height = frame.bottom - frame.top;
        const int x = info.rcWork.left + (info.rcWork.right - info.rcWork.left - width) / 2;
        const int y = info.rcWork.top + (info.rcWork.bottom - info.rcWork.top - height) / 2;
        SetWindowPos(window_, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        ApplyTitleBarTheme();

        SetTimer(window_, kShowTimer, kShowDelayMs, nullptr);
        taskbarCreatedMessage_ = RegisterWindowMessageW(L"TaskbarButtonCreated");
        return window_;
    }

private:
    static LRESULT CALLBACK StaticWindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
        if (message == WM_NCCREATE) {
            const auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        }
        auto* self = reinterpret_cast<ProgressWindow*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        return self ? self->WindowProc(window, message, wParam, lParam)
                    : DefWindowProcW(window, message, wParam, lParam);
    }

    static LRESULT CALLBACK ButtonProc(HWND button, UINT message, WPARAM wParam, LPARAM lParam, UINT_PTR,
                                       DWORD_PTR data) {
        auto* self = reinterpret_cast<ProgressWindow*>(data);
        if (message == WM_MOUSEMOVE && !self->hover_) {
            self->hover_ = true;
            TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, button, 0};
            TrackMouseEvent(&track);
            InvalidateRect(button, nullptr, FALSE);
        } else if (message == WM_MOUSELEAVE) {
            self->hover_ = false;
            InvalidateRect(button, nullptr, FALSE);
        } else if (message == WM_NCDESTROY) {
            RemoveWindowSubclass(button, ButtonProc, 0);
        }
        return DefSubclassProc(button, message, wParam, lParam);
    }

    LRESULT WindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
        if (message == taskbarCreatedMessage_ && message != 0) {
            if (SUCCEEDED(CoCreateInstance(CLSID_TaskbarList, nullptr, CLSCTX_INPROC_SERVER,
                                           IID_PPV_ARGS(&taskbar_))) &&
                FAILED(taskbar_->HrInit())) {
                taskbar_.Reset();
            }
            UpdateTaskbar();
            return 0;
        }
        switch (message) {
            case WM_TIMER:
                if (wParam == kShowTimer) {
                    KillTimer(window, kShowTimer);
                    // The user may be typing somewhere else by now: appear on top but do
                    // not take the keyboard, or a space or Enter would cancel the batch.
                    ShowWindow(window, SW_SHOWNOACTIVATE);
                    for (const HWND place : {HWND_TOPMOST, HWND_NOTOPMOST}) {
                        SetWindowPos(window, place, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                    }
                    SetTimer(window, kRefreshTimer, kRefreshMs, nullptr);
                } else if (wParam == kRefreshTimer) {
                    InvalidateRect(window, nullptr, FALSE);
                    UpdateTaskbar();
                }
                return 0;
            case WM_COMMAND:
                if (LOWORD(wParam) == kCancelId) Cancel();  // The button, or Escape.
                return 0;
            case DM_GETDEFID:
                // Enter presses the button only once the user has moved to it with Tab.
                return GetFocus() == button_ ? MAKELRESULT(kCancelId, DC_HASDEFID) : 0;
            case WM_CLOSE:
                Cancel();  // The window goes away once the conversion has stopped.
                return 0;
            case WM_ERASEBKGND:
                return 1;
            case WM_PAINT:
                Paint(window);
                return 0;
            case WM_CTLCOLORBTN:
                return reinterpret_cast<LRESULT>(GetStockObject(NULL_BRUSH));
            case WM_DRAWITEM:
                DrawButton(*reinterpret_cast<DRAWITEMSTRUCT*>(lParam));
                return TRUE;
            case WM_DPICHANGED: {
                ApplyDpi(HIWORD(wParam));
                const RECT* suggested = reinterpret_cast<RECT*>(lParam);
                SetWindowPos(window, nullptr, suggested->left, suggested->top, suggested->right - suggested->left,
                             suggested->bottom - suggested->top, SWP_NOZORDER | SWP_NOACTIVATE);
                return 0;
            }
            case WM_SETTINGCHANGE:
                if (lParam && lstrcmpW(reinterpret_cast<const wchar_t*>(lParam), L"ImmersiveColorSet") == 0) {
                    theme_ = CurrentTheme();
                    ApplyTitleBarTheme();
                    InvalidateRect(window, nullptr, TRUE);
                    InvalidateRect(button_, nullptr, TRUE);
                }
                return 0;
            case kDoneMessage:
                if (taskbar_) taskbar_->SetProgressState(window, TBPF_NOPROGRESS);
                PostQuitMessage(0);
                return 0;
        }
        return DefWindowProcW(window, message, wParam, lParam);
    }

    int Scale(int value) const { return MulDiv(value, static_cast<int>(dpi_), 96); }

    void DeleteFonts() {
        for (HFONT* font : {&headingFont_, &bodyFont_}) {
            if (*font) DeleteObject(*font);
            *font = nullptr;
        }
    }

    void ApplyDpi(UINT dpi) {
        dpi_ = dpi ? dpi : 96;
        DeleteFonts();
        headingFont_ = CreateUiFont(Scale(16), FW_SEMIBOLD);
        bodyFont_ = CreateUiFont(Scale(14), FW_NORMAL);
        SendMessageW(button_, WM_SETFONT, reinterpret_cast<WPARAM>(bodyFont_), FALSE);

        RECT frame{0, 0, Scale(kWidth), Scale(kHeight)};
        AdjustWindowRectExForDpi(&frame, static_cast<DWORD>(GetWindowLongPtrW(window_, GWL_STYLE)), FALSE, 0,
                                 dpi_);
        SetWindowPos(window_, nullptr, 0, 0, frame.right - frame.left, frame.bottom - frame.top,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        SetWindowPos(button_, nullptr, Scale(kWidth - kPadding - kButtonWidth), Scale(kButtonTop),
                     Scale(kButtonWidth), Scale(kButtonHeight), SWP_NOZORDER | SWP_NOACTIVATE);
    }

    void ApplyTitleBarTheme() {
        constexpr DWORD kUseImmersiveDarkMode = 20;  // DWMWA_USE_IMMERSIVE_DARK_MODE
        const BOOL dark = theme_.dark;
        DwmSetWindowAttribute(window_, kUseImmersiveDarkMode, &dark, sizeof(dark));
    }

    void Cancel() {
        if (state_.cancel.exchange(true)) return;
        EnableWindow(button_, FALSE);
        InvalidateRect(window_, nullptr, FALSE);
    }

    void UpdateTaskbar() {
        if (!taskbar_ || !IsWindowVisible(window_)) return;
        taskbar_->SetProgressState(window_, state_.cancel ? TBPF_PAUSED : TBPF_NORMAL);
        taskbar_->SetProgressValue(window_, static_cast<ULONGLONG>(state_.permille.load()), 1000);
    }

    void Paint(HWND window) {
        PAINTSTRUCT paint;
        const HDC target = BeginPaint(window, &paint);
        RECT client{};
        GetClientRect(window, &client);

        // Draw off-screen first so the refresh never flickers.
        const HDC dc = CreateCompatibleDC(target);
        const HBITMAP bitmap = CreateCompatibleBitmap(target, client.right, client.bottom);
        const HGDIOBJ oldBitmap = SelectObject(dc, bitmap);

        const HBRUSH background = CreateSolidBrush(theme_.background);
        FillRect(dc, &client, background);
        DeleteObject(background);
        SetBkMode(dc, TRANSPARENT);

        const bool canceling = state_.cancel.load();
        const int permille = std::clamp(state_.permille.load(), 0, 1000);
        const size_t index = std::min(state_.index.load(), names_.empty() ? size_t{0} : names_.size() - 1);

        // Heading and percentage.
        const HGDIOBJ oldFont = SelectObject(dc, headingFont_);
        SetTextColor(dc, theme_.text);
        RECT line{Scale(kPadding), Scale(kHeadingTop), client.right - Scale(kPadding), Scale(kDetailTop)};
        const std::wstring percent = std::to_wstring(permille / 10) + L"%";
        DrawTextW(dc, percent.c_str(), -1, &line, DT_RIGHT | DT_SINGLELINE | DT_NOPREFIX);
        RECT percentSize = line;
        DrawTextW(dc, percent.c_str(), -1, &percentSize, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
        RECT headingRect = line;
        headingRect.right -= (percentSize.right - percentSize.left) + Scale(12);
        const std::wstring heading = canceling ? L"Canceling..." : heading_;
        DrawTextW(dc, heading.c_str(), -1, &headingRect, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

        // Current file, and its position in the batch.
        SelectObject(dc, bodyFont_);
        SetTextColor(dc, theme_.secondaryText);
        RECT detailRect{Scale(kPadding), Scale(kDetailTop), client.right - Scale(kPadding), Scale(kBarTop)};
        if (names_.size() > 1) {
            const std::wstring count = std::to_wstring(index + 1) + L" of " + std::to_wstring(names_.size());
            DrawTextW(dc, count.c_str(), -1, &detailRect, DT_RIGHT | DT_SINGLELINE | DT_NOPREFIX);
            RECT countSize = detailRect;
            DrawTextW(dc, count.c_str(), -1, &countSize, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
            detailRect.right -= (countSize.right - countSize.left) + Scale(12);
        }
        const std::wstring name = names_.empty() ? std::wstring() : FileName(names_[index]);
        DrawTextW(dc, name.c_str(), -1, &detailRect, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
        SelectObject(dc, oldFont);

        // Progress bar: a thin track with a rounded accent fill.
        const int barLeft = Scale(kPadding);
        const int barRight = client.right - Scale(kPadding);
        const int barTop = Scale(kBarTop);
        const int barHeight = std::max(2, Scale(kBarHeight));
        const int trackHeight = std::max(1, barHeight / 4);
        const HBRUSH track = CreateSolidBrush(theme_.track);
        RECT trackRect{barLeft, barTop + (barHeight - trackHeight) / 2, barRight,
                       barTop + (barHeight - trackHeight) / 2 + trackHeight};
        FillRect(dc, &trackRect, track);
        DeleteObject(track);
        const int fillRight = barLeft + MulDiv(barRight - barLeft, permille, 1000);
        if (fillRight > barLeft) {
            const HBRUSH accent = CreateSolidBrush(canceling ? theme_.secondaryText : theme_.accent);
            const HGDIOBJ oldBrush = SelectObject(dc, accent);
            const HGDIOBJ oldPen = SelectObject(dc, GetStockObject(NULL_PEN));
            RoundRect(dc, barLeft, barTop, std::max(fillRight, barLeft + barHeight) + 1, barTop + barHeight + 1,
                      barHeight, barHeight);
            SelectObject(dc, oldPen);
            SelectObject(dc, oldBrush);
            DeleteObject(accent);
        }

        BitBlt(target, 0, 0, client.right, client.bottom, dc, 0, 0, SRCCOPY);
        SelectObject(dc, oldBitmap);
        DeleteObject(bitmap);
        DeleteDC(dc);
        EndPaint(window, &paint);
    }

    void DrawButton(const DRAWITEMSTRUCT& item) {
        const HDC dc = item.hDC;
        const RECT bounds = item.rcItem;
        const HBRUSH background = CreateSolidBrush(theme_.background);
        FillRect(dc, &bounds, background);
        DeleteObject(background);

        const bool disabled = (item.itemState & ODS_DISABLED) != 0;
        const bool pressed = (item.itemState & ODS_SELECTED) != 0;
        const COLORREF fill = pressed ? theme_.buttonPressed : hover_ && !disabled ? theme_.buttonHover
                                                                                   : theme_.buttonFill;
        const HBRUSH brush = CreateSolidBrush(fill);
        const HPEN pen = CreatePen(PS_SOLID, 1, theme_.buttonBorder);
        const HGDIOBJ oldBrush = SelectObject(dc, brush);
        const HGDIOBJ oldPen = SelectObject(dc, pen);
        const int radius = Scale(8);
        RoundRect(dc, bounds.left, bounds.top, bounds.right, bounds.bottom, radius, radius);
        SelectObject(dc, oldPen);
        SelectObject(dc, oldBrush);
        DeleteObject(pen);
        DeleteObject(brush);

        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, disabled || pressed ? theme_.secondaryText : theme_.text);
        const HGDIOBJ oldFont = SelectObject(dc, bodyFont_);
        RECT text = bounds;
        DrawTextW(dc, L"Cancel", -1, &text, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(dc, oldFont);

        if ((item.itemState & ODS_FOCUS) && !(item.itemState & ODS_NOFOCUSRECT)) {
            // Windows 11 focus ring: a 2 px outline in the text color.
            const HPEN ring = CreatePen(PS_SOLID, std::max(1, Scale(2)), theme_.text);
            const HGDIOBJ previousPen = SelectObject(dc, ring);
            const HGDIOBJ previousBrush = SelectObject(dc, GetStockObject(NULL_BRUSH));
            RoundRect(dc, bounds.left + 1, bounds.top + 1, bounds.right - 1, bounds.bottom - 1, radius, radius);
            SelectObject(dc, previousBrush);
            SelectObject(dc, previousPen);
            DeleteObject(ring);
        }
    }

    std::wstring heading_;
    const std::vector<std::wstring>& names_;
    ProgressState& state_;
    Theme theme_;
    HWND window_ = nullptr;
    HWND button_ = nullptr;
    HFONT headingFont_ = nullptr;
    HFONT bodyFont_ = nullptr;
    UINT dpi_ = 96;
    bool hover_ = false;
    UINT taskbarCreatedMessage_ = 0;
    ComPtr<ITaskbarList3> taskbar_;
};

}  // namespace

void RunWithProgress(const std::wstring& heading, const std::vector<std::wstring>& names,
                     ProgressState& state, const std::function<void()>& work) {
    ProgressWindow progress(heading, names, state);
    const HWND window = progress.Create();

    std::thread worker([&] {
        const HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED | COINIT_DISABLE_OLE1DDE);
        work();
        if (SUCCEEDED(init)) CoUninitialize();
        if (window) PostMessageW(window, kDoneMessage, 0, 0);
    });

    if (window) {
        MSG message;
        while (GetMessageW(&message, nullptr, 0, 0) > 0) {
            if (!IsDialogMessageW(window, &message)) {
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
        }
    }
    worker.join();
}

}  // namespace iris
