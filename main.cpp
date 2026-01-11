#include <windows.h>
#include <shellapi.h>
#include <commctrl.h>

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>

namespace {
constexpr wchar_t kTrayClassName[] = L"CpsLimiterTrayWindow";
constexpr wchar_t kSettingsClassName[] = L"CpsLimiterSettingsWindow";
constexpr wchar_t kAppName[] = L"CPS Limiter";
constexpr UINT kTrayIconId = 1;
constexpr UINT kTrayMessage = WM_APP + 1;
constexpr int kDefaultLeftCps = 16;
constexpr int kDefaultRightCps = 24;
constexpr int kMaxCps = 50;

constexpr UINT ID_TRAY_TOGGLE = 1001;
constexpr UINT ID_TRAY_SETTINGS = 1002;
constexpr UINT ID_TRAY_EXIT = 1003;

constexpr UINT ID_LEFT_TRACK = 2001;
constexpr UINT ID_LEFT_EDIT = 2002;
constexpr UINT ID_LEFT_SPIN = 2003;
constexpr UINT ID_RIGHT_TRACK = 2004;
constexpr UINT ID_RIGHT_EDIT = 2005;
constexpr UINT ID_RIGHT_SPIN = 2006;
constexpr UINT ID_APPLY = 2007;
constexpr UINT ID_CLOSE = 2008;

class RateLimiter {
public:
    explicit RateLimiter(float cps) { setRate(cps); }

    bool allow() {
        if (rate_ <= 0.0f) {
            return true;
        }

        auto now = std::chrono::steady_clock::now();
        double elapsedMs = std::chrono::duration<double, std::milli>(now - lastRefill_).count();
        lastRefill_ = now;

        double cappedElapsed = elapsedMs;
        double maxElapsed = 1000.0 / static_cast<double>(rate_);
        if (cappedElapsed > maxElapsed) {
            cappedElapsed = maxElapsed;
        }

        double tokensToAdd = (static_cast<double>(rate_) * cappedElapsed) / 1000.0;
        tokens_ += tokensToAdd;
        if (tokens_ > static_cast<double>(rate_)) {
            tokens_ = static_cast<double>(rate_);
        }

        if (tokens_ >= 1.0) {
            tokens_ -= 1.0;
            return true;
        }

        return false;
    }

    void setRate(float cps) {
        if (cps < 0.0f) {
            cps = 0.0f;
        }
        rate_ = cps;
        lastRefill_ = std::chrono::steady_clock::now();
        if (rate_ <= 0.0f) {
            tokens_ = 0.0;
        } else if (tokens_ > static_cast<double>(rate_)) {
            tokens_ = static_cast<double>(rate_);
        } else if (tokens_ <= 0.0) {
            tokens_ = static_cast<double>(rate_);
        }
    }

private:
    float rate_{0.0f};
    double tokens_{0.0};
    std::chrono::steady_clock::time_point lastRefill_{std::chrono::steady_clock::now()};
};

struct SettingsState {
    HWND window{nullptr};
    HWND leftTrack{nullptr};
    HWND leftEdit{nullptr};
    HWND leftSpin{nullptr};
    HWND rightTrack{nullptr};
    HWND rightEdit{nullptr};
    HWND rightSpin{nullptr};
};

HINSTANCE g_instance = nullptr;
HWND g_trayWindow = nullptr;
SettingsState g_settings;
HHOOK g_mouseHook = nullptr;
HANDLE g_hookThread = nullptr;
DWORD g_hookThreadId = 0;
HICON g_trayIcon = nullptr;
std::atomic<bool> g_enabled{true};
int g_leftCps = kDefaultLeftCps;
int g_rightCps = kDefaultRightCps;
std::wstring g_configPath;

RateLimiter g_leftLimiter(static_cast<float>(kDefaultLeftCps));
RateLimiter g_rightLimiter(static_cast<float>(kDefaultRightCps));
std::mutex g_limiterMutex;

std::wstring GetConfigPath() {
    wchar_t modulePath[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, modulePath, MAX_PATH);
    std::wstring path(modulePath);
    size_t dot = path.find_last_of(L'.');
    if (dot != std::wstring::npos) {
        path = path.substr(0, dot);
    }
    path += L".ini";
    return path;
}

HICON CreateTrayIcon() {
    constexpr int kIconSize = 32;
    HDC screen = GetDC(nullptr);
    if (!screen) {
        return nullptr;
    }

    HDC memory = CreateCompatibleDC(screen);
    if (!memory) {
        ReleaseDC(nullptr, screen);
        return nullptr;
    }

    HBITMAP colorBitmap = CreateCompatibleBitmap(screen, kIconSize, kIconSize);
    HBITMAP maskBitmap = CreateBitmap(kIconSize, kIconSize, 1, 1, nullptr);
    if (!colorBitmap || !maskBitmap) {
        if (colorBitmap) {
            DeleteObject(colorBitmap);
        }
        if (maskBitmap) {
            DeleteObject(maskBitmap);
        }
        DeleteDC(memory);
        ReleaseDC(nullptr, screen);
        return nullptr;
    }

    HGDIOBJ oldBitmap = SelectObject(memory, colorBitmap);
    RECT rect{0, 0, kIconSize, kIconSize};
    HBRUSH background = CreateSolidBrush(RGB(30, 144, 255));
    FillRect(memory, &rect, background);
    DeleteObject(background);

    HBRUSH circleBrush = CreateSolidBrush(RGB(255, 255, 255));
    HGDIOBJ oldBrush = SelectObject(memory, circleBrush);
    Ellipse(memory, 4, 4, kIconSize - 4, kIconSize - 4);
    SelectObject(memory, oldBrush);
    DeleteObject(circleBrush);

    SetBkMode(memory, TRANSPARENT);
    SetTextColor(memory, RGB(30, 144, 255));
    HFONT font = CreateFontW(16, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    HGDIOBJ oldFont = SelectObject(memory, font);
    DrawTextW(memory, L"C", -1, &rect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(memory, oldFont);
    DeleteObject(font);

    SelectObject(memory, oldBitmap);
    DeleteDC(memory);
    ReleaseDC(nullptr, screen);

    ICONINFO iconInfo{};
    iconInfo.fIcon = TRUE;
    iconInfo.hbmColor = colorBitmap;
    iconInfo.hbmMask = maskBitmap;

    HICON icon = CreateIconIndirect(&iconInfo);
    DeleteObject(colorBitmap);
    DeleteObject(maskBitmap);
    return icon;
}

void ApplyRates() {
    std::lock_guard<std::mutex> lock(g_limiterMutex);
    g_leftLimiter.setRate(static_cast<float>(g_leftCps));
    g_rightLimiter.setRate(static_cast<float>(g_rightCps));
}

void LoadConfig() {
    g_leftCps = GetPrivateProfileIntW(L"Limits", L"LeftCps", kDefaultLeftCps, g_configPath.c_str());
    g_rightCps = GetPrivateProfileIntW(L"Limits", L"RightCps", kDefaultRightCps, g_configPath.c_str());
    if (g_leftCps < 0) {
        g_leftCps = 0;
    }
    if (g_rightCps < 0) {
        g_rightCps = 0;
    }
    if (g_leftCps > kMaxCps) {
        g_leftCps = kMaxCps;
    }
    if (g_rightCps > kMaxCps) {
        g_rightCps = kMaxCps;
    }
    ApplyRates();
}

void SaveConfig() {
    WritePrivateProfileStringW(L"Limits", L"LeftCps", std::to_wstring(g_leftCps).c_str(), g_configPath.c_str());
    WritePrivateProfileStringW(L"Limits", L"RightCps", std::to_wstring(g_rightCps).c_str(), g_configPath.c_str());
}

int ClampCps(int value) {
    if (value < 0) {
        return 0;
    }
    if (value > kMaxCps) {
        return kMaxCps;
    }
    return value;
}

int ReadEditValue(HWND edit) {
    wchar_t buffer[16] = {};
    GetWindowTextW(edit, buffer, static_cast<int>(std::size(buffer)));
    int value = _wtoi(buffer);
    return ClampCps(value);
}

void UpdateEditValue(HWND edit, int value) {
    std::wstring text = std::to_wstring(value);
    SetWindowTextW(edit, text.c_str());
}

void UpdateSettingsControls(int leftValue, int rightValue) {
    if (g_settings.leftTrack) {
        SendMessageW(g_settings.leftTrack, TBM_SETPOS, TRUE, leftValue);
    }
    if (g_settings.rightTrack) {
        SendMessageW(g_settings.rightTrack, TBM_SETPOS, TRUE, rightValue);
    }
    if (g_settings.leftEdit) {
        UpdateEditValue(g_settings.leftEdit, leftValue);
    }
    if (g_settings.rightEdit) {
        UpdateEditValue(g_settings.rightEdit, rightValue);
    }
}

LRESULT CALLBACK LowLevelMouseProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && g_enabled.load()) {
        if (wParam == WM_LBUTTONDOWN || wParam == WM_RBUTTONDOWN) {
            bool allowed = true;
            std::lock_guard<std::mutex> lock(g_limiterMutex);
            if (wParam == WM_LBUTTONDOWN) {
                allowed = g_leftLimiter.allow();
            } else {
                allowed = g_rightLimiter.allow();
            }
            if (!allowed) {
                return 1;
            }
        }
    }

    return CallNextHookEx(g_mouseHook, nCode, wParam, lParam);
}

DWORD WINAPI HookThreadProc(LPVOID) {
    g_hookThreadId = GetCurrentThreadId();
    g_mouseHook = SetWindowsHookExW(WH_MOUSE_LL, LowLevelMouseProc, g_instance, 0);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
    }

    if (g_mouseHook) {
        UnhookWindowsHookEx(g_mouseHook);
        g_mouseHook = nullptr;
    }

    return 0;
}

void ToggleEnabled() {
    g_enabled.store(!g_enabled.load());
}

void ShowSettingsWindow();

void AddTrayIcon(HWND window) {
    NOTIFYICONDATAW data{};
    data.cbSize = sizeof(data);
    data.hWnd = window;
    data.uID = kTrayIconId;
    data.uFlags = NIF_MESSAGE | NIF_TIP | NIF_ICON;
    data.uCallbackMessage = kTrayMessage;
    data.hIcon = g_trayIcon ? g_trayIcon : LoadIconW(nullptr, MAKEINTRESOURCEW(IDI_APPLICATION));
    wcscpy_s(data.szTip, kAppName);
    Shell_NotifyIconW(NIM_ADD, &data);
}

void RemoveTrayIcon(HWND window) {
    NOTIFYICONDATAW data{};
    data.cbSize = sizeof(data);
    data.hWnd = window;
    data.uID = kTrayIconId;
    Shell_NotifyIconW(NIM_DELETE, &data);
}

void ShowTrayMenu(HWND window) {
    HMENU menu = CreatePopupMenu();
    if (!menu) {
        return;
    }

    bool enabled = g_enabled.load();
    AppendMenuW(menu, MF_STRING, ID_TRAY_TOGGLE, enabled ? L"Disable" : L"Enable");
    AppendMenuW(menu, MF_STRING, ID_TRAY_SETTINGS, L"Settings");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, ID_TRAY_EXIT, L"Exit");

    POINT cursor;
    GetCursorPos(&cursor);
    SetForegroundWindow(window);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON, cursor.x, cursor.y, 0, window, nullptr);
    DestroyMenu(menu);
}

void ApplySettingsFromDialog() {
    int leftValue = ReadEditValue(g_settings.leftEdit);
    int rightValue = ReadEditValue(g_settings.rightEdit);

    g_leftCps = leftValue;
    g_rightCps = rightValue;
    SaveConfig();
    ApplyRates();
    UpdateSettingsControls(leftValue, rightValue);
}

LRESULT CALLBACK SettingsWndProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_CREATE: {
        g_settings.window = window;

        CreateWindowW(L"STATIC", L"Left click CPS:", WS_CHILD | WS_VISIBLE,
                      16, 16, 140, 18, window, nullptr, g_instance, nullptr);
        g_settings.leftTrack = CreateWindowExW(0, TRACKBAR_CLASSW, nullptr,
                                               WS_CHILD | WS_VISIBLE | TBS_AUTOTICKS,
                                               16, 36, 220, 30, window,
                                               reinterpret_cast<HMENU>(ID_LEFT_TRACK), g_instance, nullptr);
        SendMessageW(g_settings.leftTrack, TBM_SETRANGE, TRUE, MAKELONG(0, kMaxCps));
        g_settings.leftEdit = CreateWindowW(L"EDIT", nullptr,
                                            WS_CHILD | WS_VISIBLE | WS_BORDER | ES_NUMBER,
                                            250, 36, 48, 22, window,
                                            reinterpret_cast<HMENU>(ID_LEFT_EDIT), g_instance, nullptr);
        g_settings.leftSpin = CreateWindowW(UPDOWN_CLASSW, nullptr,
                                            WS_CHILD | WS_VISIBLE | UDS_ALIGNRIGHT | UDS_SETBUDDYINT | UDS_ARROWKEYS,
                                            0, 0, 0, 0, window,
                                            reinterpret_cast<HMENU>(ID_LEFT_SPIN), g_instance, nullptr);
        SendMessageW(g_settings.leftSpin, UDM_SETBUDDY, reinterpret_cast<WPARAM>(g_settings.leftEdit), 0);
        SendMessageW(g_settings.leftSpin, UDM_SETRANGE, 0, MAKELONG(kMaxCps, 0));

        CreateWindowW(L"STATIC", L"Right click CPS:", WS_CHILD | WS_VISIBLE,
                      16, 78, 140, 18, window, nullptr, g_instance, nullptr);
        g_settings.rightTrack = CreateWindowExW(0, TRACKBAR_CLASSW, nullptr,
                                                WS_CHILD | WS_VISIBLE | TBS_AUTOTICKS,
                                                16, 98, 220, 30, window,
                                                reinterpret_cast<HMENU>(ID_RIGHT_TRACK), g_instance, nullptr);
        SendMessageW(g_settings.rightTrack, TBM_SETRANGE, TRUE, MAKELONG(0, kMaxCps));
        g_settings.rightEdit = CreateWindowW(L"EDIT", nullptr,
                                             WS_CHILD | WS_VISIBLE | WS_BORDER | ES_NUMBER,
                                             250, 98, 48, 22, window,
                                             reinterpret_cast<HMENU>(ID_RIGHT_EDIT), g_instance, nullptr);
        g_settings.rightSpin = CreateWindowW(UPDOWN_CLASSW, nullptr,
                                             WS_CHILD | WS_VISIBLE | UDS_ALIGNRIGHT | UDS_SETBUDDYINT | UDS_ARROWKEYS,
                                             0, 0, 0, 0, window,
                                             reinterpret_cast<HMENU>(ID_RIGHT_SPIN), g_instance, nullptr);
        SendMessageW(g_settings.rightSpin, UDM_SETBUDDY, reinterpret_cast<WPARAM>(g_settings.rightEdit), 0);
        SendMessageW(g_settings.rightSpin, UDM_SETRANGE, 0, MAKELONG(kMaxCps, 0));

        CreateWindowW(L"BUTTON", L"Apply", WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON,
                      110, 150, 80, 26, window,
                      reinterpret_cast<HMENU>(ID_APPLY), g_instance, nullptr);
        CreateWindowW(L"BUTTON", L"Close", WS_CHILD | WS_VISIBLE,
                      200, 150, 80, 26, window,
                      reinterpret_cast<HMENU>(ID_CLOSE), g_instance, nullptr);

        UpdateSettingsControls(g_leftCps, g_rightCps);
        return 0;
    }
    case WM_HSCROLL: {
        HWND control = reinterpret_cast<HWND>(lParam);
        if (control == g_settings.leftTrack) {
            int value = static_cast<int>(SendMessageW(g_settings.leftTrack, TBM_GETPOS, 0, 0));
            UpdateEditValue(g_settings.leftEdit, value);
        } else if (control == g_settings.rightTrack) {
            int value = static_cast<int>(SendMessageW(g_settings.rightTrack, TBM_GETPOS, 0, 0));
            UpdateEditValue(g_settings.rightEdit, value);
        }
        return 0;
    }
    case WM_COMMAND: {
        switch (LOWORD(wParam)) {
        case ID_APPLY:
            ApplySettingsFromDialog();
            return 0;
        case ID_CLOSE:
            DestroyWindow(window);
            return 0;
        case ID_LEFT_EDIT:
        case ID_RIGHT_EDIT:
            if (HIWORD(wParam) == EN_CHANGE) {
                int leftValue = ReadEditValue(g_settings.leftEdit);
                int rightValue = ReadEditValue(g_settings.rightEdit);
                if (g_settings.leftTrack) {
                    SendMessageW(g_settings.leftTrack, TBM_SETPOS, TRUE, leftValue);
                }
                if (g_settings.rightTrack) {
                    SendMessageW(g_settings.rightTrack, TBM_SETPOS, TRUE, rightValue);
                }
            }
            return 0;
        default:
            return 0;
        }
    }
    case WM_CLOSE:
        DestroyWindow(window);
        return 0;
    case WM_DESTROY:
        g_settings = {};
        return 0;
    default:
        return DefWindowProcW(window, message, wParam, lParam);
    }
}

void ShowSettingsWindow() {
    if (g_settings.window) {
        ShowWindow(g_settings.window, SW_SHOW);
        SetForegroundWindow(g_settings.window);
        return;
    }

    HWND window = CreateWindowExW(WS_EX_DLGMODALFRAME, kSettingsClassName, L"CPS Limiter Settings",
                                  WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU,
                                  CW_USEDEFAULT, CW_USEDEFAULT, 330, 230,
                                  g_trayWindow, nullptr, g_instance, nullptr);
    if (!window) {
        return;
    }

    ShowWindow(window, SW_SHOW);
}

LRESULT CALLBACK TrayWndProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case kTrayMessage:
        if (lParam == WM_RBUTTONUP || lParam == WM_CONTEXTMENU) {
            ShowTrayMenu(window);
        } else if (lParam == WM_LBUTTONDBLCLK) {
            ShowSettingsWindow();
        }
        return 0;
    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case ID_TRAY_TOGGLE:
            ToggleEnabled();
            return 0;
        case ID_TRAY_SETTINGS:
            ShowSettingsWindow();
            return 0;
        case ID_TRAY_EXIT:
            DestroyWindow(window);
            return 0;
        default:
            return 0;
        }
    case WM_DESTROY:
        RemoveTrayIcon(window);
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(window, message, wParam, lParam);
    }
}

bool RegisterWindowClasses() {
    WNDCLASSEXW trayClass{};
    trayClass.cbSize = sizeof(trayClass);
    trayClass.lpfnWndProc = TrayWndProc;
    trayClass.hInstance = g_instance;
    trayClass.lpszClassName = kTrayClassName;
    trayClass.hIcon = g_trayIcon ? g_trayIcon : LoadIconW(nullptr, MAKEINTRESOURCEW(IDI_APPLICATION));
    trayClass.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(IDC_ARROW));

    if (!RegisterClassExW(&trayClass)) {
        return false;
    }

    WNDCLASSEXW settingsClass{};
    settingsClass.cbSize = sizeof(settingsClass);
    settingsClass.lpfnWndProc = SettingsWndProc;
    settingsClass.hInstance = g_instance;
    settingsClass.lpszClassName = kSettingsClassName;
    settingsClass.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(IDC_ARROW));
    settingsClass.hIcon = g_trayIcon ? g_trayIcon : LoadIconW(nullptr, MAKEINTRESOURCEW(IDI_APPLICATION));
    settingsClass.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);

    return RegisterClassExW(&settingsClass) != 0;
}

void ShutdownHook() {
    if (g_hookThreadId != 0) {
        PostThreadMessageW(g_hookThreadId, WM_QUIT, 0, 0);
    }
    if (g_hookThread) {
        WaitForSingleObject(g_hookThread, INFINITE);
        CloseHandle(g_hookThread);
        g_hookThread = nullptr;
    }
}

}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    g_instance = instance;
    g_configPath = GetConfigPath();

    INITCOMMONCONTROLSEX controls{};
    controls.dwSize = sizeof(controls);
    controls.dwICC = ICC_BAR_CLASSES | ICC_UPDOWN_CLASS;
    InitCommonControlsEx(&controls);

    g_trayIcon = CreateTrayIcon();

    if (!RegisterWindowClasses()) {
        return 1;
    }

    g_trayWindow = CreateWindowExW(0, kTrayClassName, kAppName, WS_OVERLAPPEDWINDOW,
                                   0, 0, 0, 0, nullptr, nullptr, g_instance, nullptr);
    if (!g_trayWindow) {
        return 1;
    }

    g_hookThread = CreateThread(nullptr, 0, HookThreadProc, nullptr, 0, &g_hookThreadId);
    if (!g_hookThread) {
        return 1;
    }

    AddTrayIcon(g_trayWindow);
    LoadConfig();

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    ShutdownHook();
    if (g_trayIcon) {
        DestroyIcon(g_trayIcon);
        g_trayIcon = nullptr;
    }
    return 0;
}
