#include "app.h"

#include "discovery.h"
#include "media.h"
#include "protocol.h"
#include "rtp.h"

#include <timeapi.h>

#include <algorithm>
#include <cmath>
#include <cwchar>
#include <memory>
#include <vector>

namespace fd {

namespace {

constexpr wchar_t kMainClass[] = L"FluentDisplayMainWindow";
constexpr wchar_t kPreviewClass[] = L"FluentDisplayPreviewWindow";
constexpr wchar_t kOverlayClass[] = L"FluentDisplayOverlayWindow";

constexpr int kClientWidth = 1180;
constexpr int kClientHeight = 806;
constexpr int kPreviewX = 392;
constexpr int kPreviewY = 24;
constexpr int kPreviewW = 764;
constexpr int kPreviewH = 758;

constexpr int kCard1Y = 84;
constexpr int kCard2Y = 298;
constexpr int kCard3Y = 524;
constexpr int kCardH1 = 202;
constexpr int kCardH2 = 214;
constexpr int kCardH3 = 258;
constexpr int kCardX = 24;
constexpr int kCardW = 352;
constexpr int kLabelX = 40;
constexpr int kValueX = 184;
constexpr int kValueW = 178;
constexpr int kStatsFirstRowY = 558;
constexpr int kStatsRowH = 17;

constexpr UINT_PTR kTimerUi = 1;
constexpr UINT kMsgDiscoveryChanged = WM_APP + 2;

constexpr int64_t kDiscoveryWaitMs = 1800;

enum ControlId : int {
    IDC_HOST = 2001,
    IDC_PORT = 2002,
    IDC_CONNECT = 2003,
    IDC_DISCONNECT = 2004,
    IDC_PROFILE = 2005,
    IDC_CODEC = 2006,
    IDC_FULLSCREEN = 2007,
    IDC_VSYNC = 2008,
    IDC_OVERLAY = 2009,
    IDC_RESOLUTION = 2010,
    IDC_STARTWINDOWS = 2011,
    IDC_HOSTLIST = 2012,
    IDC_CLIP_TO_MAC = 2013,
    IDC_CLIP_FROM_MAC = 2014,
};

constexpr int kHotkeyClipToMac = 1;    // Ctrl+Alt+C
constexpr int kHotkeyClipFromMac = 2;  // Ctrl+Alt+V

const wchar_t* kStatLabels[] = {
    L"Resolutie",
    L"FPS (rx/dec/rend)",
    L"Codec",
    L"Bitrate",
    L"Decode",
    L"Render",
    L"Queue / in\u2192photon",
    L"Packet loss / jitter",
    L"Dropped frames",
    L"RTT",
    L"Decoderbelasting",
    L"Verbindingstype",
    L"Decoder-MFT",
};
constexpr int kStatCount = static_cast<int>(sizeof(kStatLabels) / sizeof(kStatLabels[0]));

std::wstring GetWindowTextString(HWND hwnd) {
    const int length = GetWindowTextLengthW(hwnd);
    std::wstring text(static_cast<size_t>(length) + 1, L'\0');
    const int copied = GetWindowTextW(hwnd, text.data(), length + 1);
    text.resize(static_cast<size_t>(std::max(0, copied)));
    return text;
}

constexpr wchar_t kRunKeyPath[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunValueName[] = L"FluentDisplay";
constexpr wchar_t kSettingsKeyPath[] = L"Software\\FluentDisplay";

std::wstring HostKey(const DiscoveredHost& host) {
    return Utf8ToWide(host.ip) + L":" + std::to_wstring(host.port);
}

std::wstring HostKey(const std::string& ip, int port) {
    return Utf8ToWide(ip) + L":" + std::to_wstring(port);
}

bool ReadRegistryString(HKEY root, const wchar_t* subKey, const wchar_t* valueName, std::wstring& out) {
    out.clear();
    DWORD type = 0;
    DWORD size = 0;
    LONG result = RegGetValueW(root, subKey, valueName, RRF_RT_REG_SZ, &type, nullptr, &size);
    if (result != ERROR_SUCCESS || size == 0) {
        return false;
    }
    std::vector<wchar_t> buffer(size / sizeof(wchar_t) + 2, L'\0');
    result = RegGetValueW(root, subKey, valueName, RRF_RT_REG_SZ, &type, buffer.data(), &size);
    if (result != ERROR_SUCCESS) {
        return false;
    }
    out = buffer.data();
    return true;
}

bool WriteRegistryString(HKEY root, const wchar_t* subKey, const wchar_t* valueName, const std::wstring& value) {
    HKEY key = nullptr;
    LONG result = RegCreateKeyExW(root, subKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr);
    if (result != ERROR_SUCCESS) {
        return false;
    }
    const DWORD bytes = static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t));
    result = RegSetValueExW(key, valueName, 0, REG_SZ, reinterpret_cast<const BYTE*>(value.c_str()), bytes);
    RegCloseKey(key);
    return result == ERROR_SUCCESS;
}

bool DeleteRegistryValueIfExists(HKEY root, const wchar_t* subKey, const wchar_t* valueName) {
    HKEY key = nullptr;
    LONG result = RegOpenKeyExW(root, subKey, 0, KEY_SET_VALUE, &key);
    if (result != ERROR_SUCCESS) {
        return result == ERROR_FILE_NOT_FOUND;
    }
    result = RegDeleteValueW(key, valueName);
    RegCloseKey(key);
    return result == ERROR_SUCCESS || result == ERROR_FILE_NOT_FOUND;
}

bool IsStartWithWindowsEnabled() {
    std::wstring value;
    return ReadRegistryString(HKEY_CURRENT_USER, kRunKeyPath, kRunValueName, value) && !value.empty();
}

bool SetStartWithWindows(bool enabled, std::wstring& error) {
    if (!enabled) {
        if (!DeleteRegistryValueIfExists(HKEY_CURRENT_USER, kRunKeyPath, kRunValueName)) {
            error = L"kon Run-waarde niet verwijderen (foutcode " + std::to_wstring(GetLastError()) + L")";
            return false;
        }
        return true;
    }
    wchar_t exePath[MAX_PATH] = {};
    const DWORD length = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        error = L"kon pad naar fluent-display.exe niet bepalen";
        return false;
    }
    const std::wstring command = L"\"" + std::wstring(exePath, length) + L"\" --connect --fullscreen";
    if (!WriteRegistryString(HKEY_CURRENT_USER, kRunKeyPath, kRunValueName, command)) {
        error = L"kon HKCU\\...\\Run\\FluentDisplay niet schrijven (foutcode " + std::to_wstring(GetLastError()) + L")";
        return false;
    }
    return true;
}

std::wstring LoadPreferredHostId() {
    std::wstring value;
    ReadRegistryString(HKEY_CURRENT_USER, kSettingsKeyPath, L"LastHostId", value);
    return value;
}

void SavePreferredHostId(const std::wstring& hostId) {
    if (!hostId.empty()) {
        WriteRegistryString(HKEY_CURRENT_USER, kSettingsKeyPath, L"LastHostId", hostId);
    }
}

// --- Modale PIN-dialoog voor pairing -------------------------------------------------

constexpr int kIdPinEdit = 301;

struct PinDialogState {
    HINSTANCE instance = nullptr;
    HWND dialog = nullptr;
    HWND edit = nullptr;
    HWND info = nullptr;
    HFONT font = nullptr;
    bool accepted = false;
    std::wstring pin;
};

LRESULT CALLBACK PinDialogProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* state = reinterpret_cast<PinDialogState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        state = static_cast<PinDialogState*>(create->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));
        return TRUE;
    }
    if (state == nullptr) {
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    switch (msg) {
        case WM_CTLCOLORSTATIC: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            SetBkMode(hdc, TRANSPARENT);
            SetTextColor(hdc, reinterpret_cast<HWND>(lParam) == state->info ? RGB(160, 30, 30) : RGB(27, 27, 27));
            return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_BTNFACE));
        }
        case WM_COMMAND: {
            const int id = LOWORD(wParam);
            if (id == IDOK) {
                const std::wstring text = Utf8ToWide(TrimAscii(WideToUtf8(GetWindowTextString(state->edit))));
                bool valid = text.size() == 6;
                for (wchar_t c : text) {
                    if (c < L'0' || c > L'9') {
                        valid = false;
                    }
                }
                if (!valid) {
                    SetWindowTextW(state->info, L"PIN moet bestaan uit precies 6 cijfers. Probeer het opnieuw:");
                    SendMessageW(state->edit, EM_SETSEL, 0, -1);
                    SetFocus(state->edit);
                    return 0;
                }
                state->pin = text;
                state->accepted = true;
                DestroyWindow(hwnd);
                return 0;
            }
            if (id == IDCANCEL) {
                state->accepted = false;
                DestroyWindow(hwnd);
                return 0;
            }
            break;
        }
        case WM_CLOSE:
            state->accepted = false;
            DestroyWindow(hwnd);
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool ShowPairingPinDialog(HWND owner, HINSTANCE instance, bool invalidPrevious, std::wstring& pinOut) {
    const wchar_t* className = L"FluentDisplayPinDialog";
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = PinDialogProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    wc.lpszClassName = className;
    RegisterClassExW(&wc);  // fout bij bestaande klasse is onschadelijk

    PinDialogState state;
    state.instance = instance;
    state.font = CreateFontW(-15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                             CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");

    RECT ownerRect = {0, 0, 1280, 800};
    if (owner != nullptr && IsWindow(owner)) {
        GetWindowRect(owner, &ownerRect);
    }
    const int width = 480;
    const int height = 220;
    const int x = ownerRect.left + ((ownerRect.right - ownerRect.left) - width) / 2;
    const int y = ownerRect.top + ((ownerRect.bottom - ownerRect.top) - height) / 2;

    HWND dialog = CreateWindowExW(WS_EX_DLGMODALFRAME | WS_EX_CONTROLPARENT | WS_EX_TOPMOST, className,
                                  L"Fluent Display - Paring", WS_POPUP | WS_CAPTION | WS_SYSMENU,
                                  x, y, width, height, owner, nullptr, instance, &state);
    if (dialog == nullptr) {
        if (state.font != nullptr) DeleteObject(state.font);
        return false;
    }
    state.dialog = dialog;

    HWND info = CreateWindowExW(0, L"STATIC",
                                invalidPrevious
                                    ? L"Vorige PIN was ongeldig. Voer de 6-cijferige PIN opnieuw in:"
                                    : L"De Mac-host vereist pairing. Voer de 6-cijferige PIN in die op de host wordt getoond:",
                                WS_CHILD | WS_VISIBLE | SS_LEFT, 24, 18, width - 48, 44, dialog, nullptr, instance, nullptr);
    state.info = info;
    state.edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                                 WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_NUMBER | ES_CENTER | ES_AUTOHSCROLL,
                                 (width - 180) / 2, 78, 180, 32, dialog,
                                 reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdPinEdit)), instance, nullptr);
    SendMessageW(state.edit, EM_SETLIMITTEXT, 6, 0);
    HWND okButton = CreateWindowExW(0, L"BUTTON", L"OK", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                                    200, 136, 110, 32, dialog, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDOK)), instance, nullptr);
    HWND cancelButton = CreateWindowExW(0, L"BUTTON", L"Annuleer", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                        320, 136, 110, 32, dialog, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDCANCEL)), instance, nullptr);
    for (HWND control : {info, state.edit, okButton, cancelButton}) {
        SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(state.font), TRUE);
    }

    if (owner != nullptr && IsWindow(owner)) {
        EnableWindow(owner, FALSE);
    }
    ShowWindow(dialog, SW_SHOW);
    UpdateWindow(dialog);
    SetForegroundWindow(dialog);
    SetFocus(state.edit);

    MSG msg = {};
    while (IsWindow(dialog) && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_TIMER) {
            continue;  // UI-timer van het hoofdvenster pauzeren zolang de modale dialoog open is
        }
        if (!IsDialogMessageW(dialog, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    if (owner != nullptr && IsWindow(owner)) {
        EnableWindow(owner, TRUE);
        SetForegroundWindow(owner);
    }
    if (state.font != nullptr) DeleteObject(state.font);
    if (state.accepted) {
        pinOut = state.pin;
        return true;
    }
    return false;
}

class App {
public:
    App(HINSTANCE instance, const LaunchOptions& options);
    ~App();

    int Run();

private:
    friend LRESULT CALLBACK MainWndProc(HWND, UINT, WPARAM, LPARAM);
    friend LRESULT CALLBACK PreviewWndProc(HWND, UINT, WPARAM, LPARAM);
    friend LRESULT CALLBACK OverlayWndProc(HWND, UINT, WPARAM, LPARAM);

    bool RegisterWindowClasses();
    bool CreateMainWindow();
    void OnCreate();
    void CreateControls();
    HWND CreateControl(DWORD exStyle, const wchar_t* className, const wchar_t* text, DWORD style,
                       int x, int y, int w, int h, int id, HFONT font);
    void OnDestroy();
    void OnPaintMain(HDC hdc);
    void OnPaintPreview(HDC hdc);
    void PaintOverlay(HDC hdc);
    void DrawOwnerButton(const DRAWITEMSTRUCT* draw);
    void OnCommand(int id, int notification);
    void OnTimer();
    void UpdateUi();
    void UpdateOverlayText();
    void OnPreviewSize();
    void UpdateOverlayPosition();
    void SetOverlayVisible(bool visible);
    void ShowOverlayTemporarily();
    void ToggleOverlay();
    void ToggleFullscreen();
    void EnterFullscreen();
    void ExitFullscreen();
    void OnPreviewMouseMove();

    StreamConfig BuildConfigFromUi() const;
    void PopulateResolutionCombo();
    void OnConnect();
    void OnDisconnect();
    void OnSelectionChanged(int changedId);
    void OnDiscoveryChanged();
    void PopulateHostListCombo();
    void OnHostListChanged();
    void RunAutoConnect();
    void ConnectToHost(const std::string& hostIp, int port, const DiscoveredHost* discovered, const wchar_t* source);
    const DiscoveredHost* FindDiscoveredByIpPort(const std::string& ip, int port) const;
    void OnStartWithWindowsChanged();
    void SendWindowsClipboardToMac();
    void RequestMacClipboard();
    void OnPreviewDoubleClick();
    void RequestClose();
    void WriteSummary();

    HINSTANCE instance_ = nullptr;
    LaunchOptions options_;
    Metrics metrics_;
    FrameQueue frameQueue_;
    RtpSession rtp_;
    UdpReceiver udp_;
    MediaEngine media_;
    ServiceDiscovery discovery_;
    std::unique_ptr<ControlClient> control_;

    HWND mainHwnd_ = nullptr;
    HWND previewHwnd_ = nullptr;
    HWND overlayHwnd_ = nullptr;
    HWND hostEdit_ = nullptr;
    HWND portEdit_ = nullptr;
    HWND connectBtn_ = nullptr;
    HWND disconnectBtn_ = nullptr;
    HWND profileCombo_ = nullptr;
    HWND codecCombo_ = nullptr;
    HWND resolutionCombo_ = nullptr;
    HWND fullscreenBtn_ = nullptr;
    HWND vsyncCheck_ = nullptr;
    HWND overlayCheck_ = nullptr;
    HWND startWindowsCheck_ = nullptr;
    HWND hostListCombo_ = nullptr;
    HWND clipToMacBtn_ = nullptr;
    HWND clipFromMacBtn_ = nullptr;
    HWND stateText_ = nullptr;
    HWND statusText_ = nullptr;
    HWND statValues_[kStatCount] = {};

    HFONT fontTitle_ = nullptr;
    HFONT fontSubtitle_ = nullptr;
    HFONT fontSection_ = nullptr;
    HFONT fontUi_ = nullptr;
    HFONT fontSmall_ = nullptr;
    HFONT fontButton_ = nullptr;
    HFONT fontOverlay_ = nullptr;
    HBRUSH bgBrush_ = nullptr;
    HBRUSH cardBrush_ = nullptr;
    HPEN cardPen_ = nullptr;

    int profileIndex_ = 1;
    VideoCodec uiCodec_ = VideoCodec::H264;
    // 0 = profiel volgen (standaard 720p60), 1 = 1280x720, 2 = 1920x1080,
    // 3 = 2560x1440, 4 = aangepast (CLI --width/--height/--fps).
    int resolutionChoice_ = 0;
    int customWidth_ = 1280;
    int customHeight_ = 720;
    int customFps_ = 60;
    bool applyCliBitrate_ = false;
    StreamConfig currentConfig_;

    uint16_t udpPort_ = 0;
    bool udpStarted_ = false;
    bool fullscreen_ = false;
    RECT windowedRect_ = {};
    bool overlayVisible_ = true;
    bool overlayAutoShowOnMouse_ = true;  // bij --no-overlay blijft de overlay ook bij muisbeweging uit (F1 werkt wel)
    bool overlayAutoHideActive_ = false;
    int64_t overlayShownAtMs_ = 0;
    std::vector<std::wstring> overlayLines_;
    std::wstring overlayCache_;

    // mDNS/DNS-SD-discovery en automatische koppeling
    std::vector<DiscoveredHost> discoveredHosts_;
    bool discoveryStarted_ = false;
    bool autoConnectPending_ = false;
    int64_t autoConnectDeadlineMs_ = 0;
    bool hostExplicit_ = false;
    std::wstring preferredHostId_;
    std::wstring selectedHostKey_;
    std::string activeHostIp_;
    int activeHostPort_ = 0;
    std::wstring activeDiscoveredHostId_;
    bool activeFromDiscovery_ = false;
    bool autoFallbackActive_ = false;  // auto-connect gebruikt tijdelijk het fallbackadres; mDNS-host mag dit overnemen
    bool suppressHostListEvents_ = false;

    // Pairing (CLI-PIN/token worden eenmalig gebruikt; PIN wordt nooit opgeslagen)
    bool cliPairingConsumed_ = false;
    bool cliTokenConsumed_ = false;
    bool pairingDialogOpen_ = false;
    int pairingDialogAttempts_ = 0;
    bool videoShown_ = false;  // er is minstens één streamframe getoond; bij disconnect direct wissen

    bool exitRequested_ = false;
    int64_t sessionStartMs_ = 0;
    bool summaryWritten_ = false;
    bool mediaReady_ = false;
    int64_t lastMediaErrorLogMs_ = 0;
};

App* g_app = nullptr;

LRESULT CALLBACK MainWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    App* app = reinterpret_cast<App*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        app = static_cast<App*>(create->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
        if (app != nullptr) {
            app->mainHwnd_ = hwnd;
        }
    }
    if (app == nullptr) {
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    switch (msg) {
        case WM_CREATE:
            app->OnCreate();
            return 0;
        case WM_DESTROY:
            app->OnDestroy();
            PostQuitMessage(0);
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);
            app->OnPaintMain(hdc);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            SetBkMode(hdc, TRANSPARENT);
            SetBkColor(hdc, RGB(255, 255, 255));
            if (reinterpret_cast<HWND>(lParam) == app->stateText_) {
                SetTextColor(hdc, RGB(0, 103, 192));
            } else if (reinterpret_cast<HWND>(lParam) == app->statusText_) {
                SetTextColor(hdc, RGB(96, 96, 96));
            } else {
                SetTextColor(hdc, RGB(27, 27, 27));
            }
            return reinterpret_cast<LRESULT>(app->cardBrush_);
        }
        case WM_DRAWITEM:
            app->DrawOwnerButton(reinterpret_cast<const DRAWITEMSTRUCT*>(lParam));
            return TRUE;
        case WM_COMMAND:
            app->OnCommand(LOWORD(wParam), HIWORD(wParam));
            return 0;
        case WM_TIMER:
            if (wParam == kTimerUi) {
                app->OnTimer();
            }
            return 0;
        case WM_MOVE:
            app->UpdateOverlayPosition();
            return 0;
        case WM_HOTKEY:
            if (wParam == kHotkeyClipToMac) {
                app->SendWindowsClipboardToMac();
            } else if (wParam == kHotkeyClipFromMac) {
                app->RequestMacClipboard();
            }
            return 0;
        case kMsgDiscoveryChanged:
            app->OnDiscoveryChanged();
            return 0;
        case WM_KEYDOWN:
            if (wParam == VK_F1) {
                app->ToggleOverlay();
            } else if (wParam == VK_F11) {
                app->ToggleFullscreen();
            } else if (wParam == VK_ESCAPE && app->fullscreen_) {
                app->ExitFullscreen();
            }
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

LRESULT CALLBACK PreviewWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    App* app = reinterpret_cast<App*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        app = static_cast<App*>(create->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
    }
    if (app == nullptr) {
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);
            app->OnPaintPreview(hdc);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_SIZE:
            app->OnPreviewSize();
            return 0;
        case WM_MOUSEMOVE:
            app->OnPreviewMouseMove();
            return 0;
        case WM_LBUTTONDBLCLK:
            app->OnPreviewDoubleClick();
            return 0;
        case WM_KEYDOWN:
            if (wParam == VK_F1) {
                app->ToggleOverlay();
            } else if (wParam == VK_F11) {
                app->ToggleFullscreen();
            } else if (wParam == VK_ESCAPE && app->fullscreen_) {
                app->ExitFullscreen();
            }
            return 0;
        case WM_CLOSE:
            app->RequestClose();
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    App* app = reinterpret_cast<App*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        app = static_cast<App*>(create->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
    }
    if (app == nullptr) {
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_NCHITTEST:
            return HTTRANSPARENT;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);
            app->PaintOverlay(hdc);
            EndPaint(hwnd, &ps);
            return 0;
        }
        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

App::App(HINSTANCE instance, const LaunchOptions& options)
    : instance_(instance),
      options_(options),
      frameQueue_(metrics_, 2),
      rtp_(metrics_, frameQueue_),
      udp_(metrics_, rtp_),
      media_(metrics_, frameQueue_, rtp_) {
    g_app = this;
    profileIndex_ = std::clamp(options_.profileIndex, 0, 3);
    uiCodec_ = options_.codec;
    applyCliBitrate_ = options_.bitrateKbps.has_value() || options_.maxBitrateKbps.has_value();
    if (options_.width.has_value() || options_.height.has_value() || options_.fps.has_value()) {
        const QualityProfile* profile = FindProfileByIndex(profileIndex_);
        const int w = options_.width.value_or(profile->width);
        const int h = options_.height.value_or(profile->height);
        const int fps = options_.fps.value_or(profile->fps);
        if (w == 1280 && h == 720 && fps == profile->fps) {
            resolutionChoice_ = 1;
        } else if (w == 1920 && h == 1080 && fps == 60) {
            resolutionChoice_ = 2;
        } else if (w == 2560 && h == 1440 && fps == 60) {
            resolutionChoice_ = 3;
        } else {
            resolutionChoice_ = 4;
            customWidth_ = w;
            customHeight_ = h;
            customFps_ = fps;
        }
    }
    currentConfig_ = BuildConfigFromUi();
    overlayVisible_ = options_.showOverlay;
    overlayAutoShowOnMouse_ = options_.showOverlay;
    metrics_.state = static_cast<int>(ConnectionState::Disconnected);
}

App::~App() {
    media_.Stop();
    if (udpStarted_) {
        udp_.Stop();
        udpStarted_ = false;
    }
    if (g_app == this) {
        g_app = nullptr;
    }
}

StreamConfig App::BuildConfigFromUi() const {
    const QualityProfile* profile = FindProfileByIndex(profileIndex_);
    if (profile == nullptr) {
        profile = FindProfileByIndex(1);
    }
    StreamConfig config;
    config.width = profile->width;
    config.height = profile->height;
    config.fps = profile->fps;
    config.codec = uiCodec_;
    config.bitrateKbps = profile->bitrateKbps;
    config.maxBitrateKbps = profile->maxBitrateKbps;
    switch (resolutionChoice_) {
        case 1:
            config.width = 1280;
            config.height = 720;
            break;
        case 2:
            config.width = 1920;
            config.height = 1080;
            break;
        case 3:
            config.width = 2560;
            config.height = 1440;
            break;
        case 4:
            config.width = customWidth_;
            config.height = customHeight_;
            if (customFps_ > 0) {
                config.fps = customFps_;
            }
            break;
        default:
            break;  // profiel volgen (Low Latency/Balanced = 720p60)
    }
    if (applyCliBitrate_) {
        if (options_.bitrateKbps.has_value()) config.bitrateKbps = *options_.bitrateKbps;
        if (options_.maxBitrateKbps.has_value()) config.maxBitrateKbps = *options_.maxBitrateKbps;
    }
    return config;
}

bool App::RegisterWindowClasses() {
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.hInstance = instance_;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = static_cast<HICON>(LoadImageW(instance_, MAKEINTRESOURCEW(101), IMAGE_ICON,
                                            GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));
    if (!wc.hIcon) wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.hIconSm = static_cast<HICON>(LoadImageW(instance_, MAKEINTRESOURCEW(101), IMAGE_ICON,
                                              GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
    wc.hbrBackground = nullptr;
    wc.lpfnWndProc = MainWndProc;
    wc.lpszClassName = kMainClass;
    wc.style = CS_HREDRAW | CS_VREDRAW;
    if (RegisterClassExW(&wc) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }
    wc.lpfnWndProc = PreviewWndProc;
    wc.lpszClassName = kPreviewClass;
    wc.style = CS_DBLCLKS;
    if (RegisterClassExW(&wc) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }
    wc.lpfnWndProc = OverlayWndProc;
    wc.lpszClassName = kOverlayClass;
    wc.style = 0;
    if (RegisterClassExW(&wc) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }
    return true;
}

bool App::CreateMainWindow() {
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
    RECT rect = {0, 0, kClientWidth, kClientHeight};
    AdjustWindowRectEx(&rect, style, FALSE, 0);
    const int windowW = rect.right - rect.left;
    const int windowH = rect.bottom - rect.top;

    RECT workArea = {};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0);
    int x = workArea.left + std::max<LONG>(0, ((workArea.right - workArea.left) - windowW) / 2);
    int y = workArea.top + std::max<LONG>(0, ((workArea.bottom - workArea.top) - windowH) / 2);

    mainHwnd_ = CreateWindowExW(0, kMainClass, L"Fluent Display", style, x, y, windowW, windowH,
                                nullptr, nullptr, instance_, this);
    return mainHwnd_ != nullptr;
}

HWND App::CreateControl(DWORD exStyle, const wchar_t* className, const wchar_t* text, DWORD style,
                        int x, int y, int w, int h, int id, HFONT font) {
    HWND hwnd = CreateWindowExW(exStyle, className, text, style | WS_CHILD | WS_VISIBLE, x, y, w, h,
                                mainHwnd_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), instance_, nullptr);
    if (hwnd != nullptr && font != nullptr) {
        SendMessageW(hwnd, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
    }
    return hwnd;
}

void App::CreateControls() {
    fontTitle_ = CreateFontW(-30, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                             CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    fontSubtitle_ = CreateFontW(-13, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    fontSection_ = CreateFontW(-15, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                               CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    fontUi_ = CreateFontW(-15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                          CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    fontSmall_ = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                             CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    fontButton_ = CreateFontW(-15, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                              CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    fontOverlay_ = CreateFontW(-15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                               CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas");
    bgBrush_ = CreateSolidBrush(RGB(243, 243, 243));
    cardBrush_ = CreateSolidBrush(RGB(255, 255, 255));
    cardPen_ = CreatePen(PS_SOLID, 1, RGB(224, 224, 224));

    hostEdit_ = CreateControl(WS_EX_CLIENTEDGE, L"EDIT", options_.host.c_str(), ES_AUTOHSCROLL | WS_TABSTOP,
                              kLabelX, 116, 208, 26, IDC_HOST, fontUi_);
    portEdit_ = CreateControl(WS_EX_CLIENTEDGE, L"EDIT", std::to_wstring(options_.port).c_str(), ES_AUTOHSCROLL | ES_NUMBER | WS_TABSTOP,
                              258, 116, 102, 26, IDC_PORT, fontUi_);
    connectBtn_ = CreateControl(0, L"BUTTON", L"Connect", BS_OWNERDRAW | WS_TABSTOP, kLabelX, 158, 148, 34, IDC_CONNECT, fontButton_);
    disconnectBtn_ = CreateControl(0, L"BUTTON", L"Disconnect", BS_OWNERDRAW | WS_TABSTOP, 198, 158, 162, 34, IDC_DISCONNECT, fontButton_);

    profileCombo_ = CreateControl(0, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, kLabelX, 330, 320, 200, IDC_PROFILE, fontUi_);
    size_t profileCount = 0;
    const QualityProfile* profiles = GetQualityProfiles(profileCount);
    for (size_t i = 0; i < profileCount; ++i) {
        SendMessageW(profileCombo_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(profiles[i].displayName));
    }
    SendMessageW(profileCombo_, CB_SETCURSEL, static_cast<WPARAM>(profileIndex_), 0);

    codecCombo_ = CreateControl(0, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, kLabelX, 384, 130, 160, IDC_CODEC, fontUi_);
    SendMessageW(codecCombo_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"H.264 (AVC)"));
    SendMessageW(codecCombo_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"HEVC (H.265)"));
    SendMessageW(codecCombo_, CB_SETCURSEL, uiCodec_ == VideoCodec::HEVC ? 1 : 0, 0);

    resolutionCombo_ = CreateControl(0, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 180, 384, 110, 180, IDC_RESOLUTION, fontSmall_);
    PopulateResolutionCombo();
    fullscreenBtn_ = CreateControl(0, L"BUTTON", L"Fullscreen", BS_OWNERDRAW | WS_TABSTOP, 272, 425, 88, 27, IDC_FULLSCREEN, fontButton_);

    vsyncCheck_ = CreateControl(0, L"BUTTON", L"VSync", BS_AUTOCHECKBOX | WS_TABSTOP, kLabelX, 428, 96, 22, IDC_VSYNC, fontSmall_);
    SendMessageW(vsyncCheck_, BM_SETCHECK, options_.vsync ? BST_CHECKED : BST_UNCHECKED, 0);
    overlayCheck_ = CreateControl(0, L"BUTTON", L"Overlay (F1)", BS_AUTOCHECKBOX | WS_TABSTOP, 142, 428, 126, 22, IDC_OVERLAY, fontSmall_);
    SendMessageW(overlayCheck_, BM_SETCHECK, overlayVisible_ ? BST_CHECKED : BST_UNCHECKED, 0);
    startWindowsCheck_ = CreateControl(0, L"BUTTON", L"Start met Windows (fullscreen)", BS_AUTOCHECKBOX | WS_TABSTOP, kLabelX, 456, 260, 22, IDC_STARTWINDOWS, fontSmall_);
    SendMessageW(startWindowsCheck_, BM_SETCHECK, IsStartWithWindowsEnabled() ? BST_CHECKED : BST_UNCHECKED, 0);
    clipToMacBtn_ = CreateControl(0, L"BUTTON", L"Windows \u2192 Mac", BS_OWNERDRAW | WS_TABSTOP, kLabelX, 482, 157, 25, IDC_CLIP_TO_MAC, fontSmall_);
    clipFromMacBtn_ = CreateControl(0, L"BUTTON", L"Mac \u2192 Windows", BS_OWNERDRAW | WS_TABSTOP, 205, 482, 155, 25, IDC_CLIP_FROM_MAC, fontSmall_);

    hostListCombo_ = CreateControl(0, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, kLabelX, 208, 320, 150, IDC_HOSTLIST, fontSmall_);
    SendMessageW(hostListCombo_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Geen Macs gevonden (mDNS zoeken...)"));
    SendMessageW(hostListCombo_, CB_SETCURSEL, 0, 0);
    SendMessageW(hostListCombo_, CB_SETDROPPEDWIDTH, 460, 0);

    stateText_ = CreateControl(0, L"STATIC", L"Niet verbonden", SS_LEFT | SS_ENDELLIPSIS, kLabelX, 238, 320, 20, 0, fontSection_);
    statusText_ = CreateControl(0, L"STATIC", L"Klaar om te verbinden.", SS_LEFT | SS_ENDELLIPSIS, kLabelX, 258, 320, 18, 0, fontSmall_);

    for (int i = 0; i < kStatCount; ++i) {
        statValues_[i] = CreateControl(0, L"STATIC", L"-", SS_LEFT | SS_ENDELLIPSIS,
                                       kValueX, kStatsFirstRowY + i * kStatsRowH, kValueW, kStatsRowH, 0, fontSmall_);
    }

    previewHwnd_ = CreateWindowExW(0, kPreviewClass, L"", WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN,
                                   kPreviewX, kPreviewY, kPreviewW, kPreviewH, mainHwnd_, nullptr, instance_, this);
    if (previewHwnd_ != nullptr) {
        // De overlay is een aparte top-level layered popup boven de preview (en eigendom
        // van het hoofdvenster). Een top-level layered venster wordt door DWM betrouwbaar
        // boven een DXGI-swapchain getekend; een layered kindvenster verdwijnt daarachter.
        overlayHwnd_ = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                                       kOverlayClass, L"", WS_POPUP, 0, 0, 736, 150, mainHwnd_, nullptr, instance_, this);
        if (overlayHwnd_ != nullptr) {
            SetLayeredWindowAttributes(overlayHwnd_, 0, 232, LWA_ALPHA);
            UpdateOverlayPosition();
            ShowWindow(overlayHwnd_, overlayVisible_ ? SW_SHOWNA : SW_HIDE);
        }
    }
}

void App::OnCreate() {
    CreateControls();
    preferredHostId_ = LoadPreferredHostId();
    hostExplicit_ = options_.hostExplicit;
    LogInfo(Format("Start met Windows: HKCU\\...\\Run\\FluentDisplay is %s; vorige host-ID=%s",
                   IsStartWithWindowsEnabled() ? "ingeschakeld" : "uitgeschakeld",
                   preferredHostId_.empty() ? "(geen)" : WideToUtf8(preferredHostId_).c_str()));

    // mDNS/DNS-SD-discovery starten (eigen achtergrondthread, Windows DNS-SD API).
    discovery_.SetOnChanged([this] {
        if (mainHwnd_ != nullptr) {
            PostMessageW(mainHwnd_, kMsgDiscoveryChanged, 0, 0);
        }
    });
    discoveryStarted_ = discovery_.Start();
    LogInfo(discoveryStarted_ ? "mDNS-discovery gestart voor _fluentdisplay._tcp.local" : "mDNS-discovery kon niet worden gestart");

    const BOOL clipToMacHotkey = RegisterHotKey(mainHwnd_, kHotkeyClipToMac, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'C');
    const BOOL clipFromMacHotkey = RegisterHotKey(mainHwnd_, kHotkeyClipFromMac, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'V');
    LogInfo(Format("sneltoetsen klembord: Ctrl+Alt+C (Windows -> Mac) %s; Ctrl+Alt+V (Mac -> Windows) %s",
                   clipToMacHotkey ? "OK" : "niet geregistreerd", clipFromMacHotkey ? "OK" : "niet geregistreerd"));

    media_.SetVSync(options_.vsync);
    if (previewHwnd_ != nullptr) {
        std::wstring error;
        if (media_.Start(previewHwnd_, error)) {
            mediaReady_ = true;
            LogInfo("media-engine gestart vanaf UI-thread");
        } else {
            mediaReady_ = false;
            metrics_.SetText(metrics_.lastError, L"Media-engine: " + error);
            LogError("media-engine kon niet starten: " + WideToUtf8(error));
        }
    }
    SetTimer(mainHwnd_, kTimerUi, 100, nullptr);
    UpdateOverlayText();
    if (overlayHwnd_ != nullptr) {
        InvalidateRect(overlayHwnd_, nullptr, FALSE);
    }
    InvalidateRect(mainHwnd_, nullptr, TRUE);

    if (options_.autoConnect) {
        autoConnectPending_ = true;
        autoConnectDeadlineMs_ = NowMs() + (hostExplicit_ ? 250 : kDiscoveryWaitMs);
        if (sessionStartMs_ == 0) {
            sessionStartMs_ = NowMs();
        }
        LogInfo(Format("auto-connect: aan (%s; wachttijd %d ms)",
                       hostExplicit_ ? "handmatige --host override" : "mDNS-discovery, standaard 720p60 Balanced",
                       hostExplicit_ ? 250 : static_cast<int>(kDiscoveryWaitMs)));
    } else {
        autoConnectPending_ = false;
        LogInfo("auto-connect: uit (--no-auto-connect); mDNS-lijst wordt wel gevuld");
    }
}

void App::OnDestroy() {
    UnregisterHotKey(mainHwnd_, kHotkeyClipToMac);
    UnregisterHotKey(mainHwnd_, kHotkeyClipFromMac);
    KillTimer(mainHwnd_, kTimerUi);
    if (discoveryStarted_) {
        discovery_.Stop();
        discoveryStarted_ = false;
    }
    OnDisconnect();
    media_.Stop();
    if (udpStarted_) {
        udp_.Stop();
        udpStarted_ = false;
    }
    if (!summaryWritten_) {
        WriteSummary();
    }
    // In volledig scherm is de preview een top-level venster geworden (en de overlay
    // eigendom daarvan); ruim beide expliciet op voordat de berichtenlus stopt.
    if (overlayHwnd_ != nullptr && IsWindow(overlayHwnd_)) {
        DestroyWindow(overlayHwnd_);
    }
    if (previewHwnd_ != nullptr && IsWindow(previewHwnd_)) {
        DestroyWindow(previewHwnd_);
    }
    for (int i = 0; i < kStatCount; ++i) {
        statValues_[i] = nullptr;
    }
    hostEdit_ = portEdit_ = connectBtn_ = disconnectBtn_ = profileCombo_ = codecCombo_ = resolutionCombo_ = nullptr;
    fullscreenBtn_ = vsyncCheck_ = overlayCheck_ = startWindowsCheck_ = hostListCombo_ = nullptr;
    clipToMacBtn_ = clipFromMacBtn_ = stateText_ = statusText_ = nullptr;
    previewHwnd_ = nullptr;
    overlayHwnd_ = nullptr;
    const HFONT fonts[] = {fontTitle_, fontSubtitle_, fontSection_, fontUi_, fontSmall_, fontButton_, fontOverlay_};
    for (HFONT font : fonts) {
        if (font != nullptr) DeleteObject(font);
    }
    fontTitle_ = fontSubtitle_ = fontSection_ = fontUi_ = fontSmall_ = fontButton_ = fontOverlay_ = nullptr;
    if (cardPen_ != nullptr) { DeleteObject(cardPen_); cardPen_ = nullptr; }
    if (cardBrush_ != nullptr) { DeleteObject(cardBrush_); cardBrush_ = nullptr; }
    if (bgBrush_ != nullptr) { DeleteObject(bgBrush_); bgBrush_ = nullptr; }
}

void App::OnPaintMain(HDC hdc) {
    RECT client = {};
    GetClientRect(mainHwnd_, &client);
    FillRect(hdc, &client, bgBrush_);
    SetBkMode(hdc, TRANSPARENT);

    // Kop
    HFONT oldFont = reinterpret_cast<HFONT>(SelectObject(hdc, fontTitle_));
    SetTextColor(hdc, RGB(27, 27, 27));
    RECT titleRect = {kLabelX, 16, 360, 54};
    DrawTextW(hdc, L"Fluent Display", -1, &titleRect, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(hdc, fontSubtitle_);
    SetTextColor(hdc, RGB(96, 96, 96));
    RECT subRect = {kLabelX + 1, 54, 360, 74};
    DrawTextW(hdc, L"Windows-client  \u00B7  low-latency schermstreaming", -1, &subRect, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    // Kaarten
    HPEN oldPen = reinterpret_cast<HPEN>(SelectObject(hdc, cardPen_));
    HBRUSH oldBrush = reinterpret_cast<HBRUSH>(SelectObject(hdc, cardBrush_));
    RoundRect(hdc, kCardX, kCard1Y, kCardX + kCardW, kCard1Y + kCardH1, 14, 14);
    RoundRect(hdc, kCardX, kCard2Y, kCardX + kCardW, kCard2Y + kCardH2, 14, 14);
    RoundRect(hdc, kCardX, kCard3Y, kCardX + kCardW, kCard3Y + kCardH3, 14, 14);
    SelectObject(hdc, oldBrush);
    SelectObject(hdc, oldPen);

    SetTextColor(hdc, RGB(96, 96, 96));
    SelectObject(hdc, fontSmall_);
    RECT hostLabel = {kLabelX, 94, 200, 112};
    DrawTextW(hdc, L"Host-IP", -1, &hostLabel, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    RECT portLabel = {258, 94, 360, 112};
    DrawTextW(hdc, L"Poort", -1, &portLabel, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    SetTextColor(hdc, RGB(96, 96, 96));
    RECT hostListLabel = {kLabelX, 194, 364, 209};
    DrawTextW(hdc, L"Beschikbare Macs (mDNS)", -1, &hostListLabel, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    SetTextColor(hdc, RGB(96, 96, 96));
    RECT profileLabel = {kLabelX, 308, 360, 326};
    DrawTextW(hdc, L"Kwaliteitsprofiel", -1, &profileLabel, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    RECT codecLabel = {kLabelX, 364, 176, 382};
    DrawTextW(hdc, L"Codec", -1, &codecLabel, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    RECT resolutionLabel = {180, 364, 360, 382};
    DrawTextW(hdc, L"Resolutie", -1, &resolutionLabel, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    SelectObject(hdc, fontSection_);
    SetTextColor(hdc, RGB(27, 27, 27));
    RECT statsHeader = {kLabelX, kCard3Y + 10, 360, kCard3Y + 30};
    DrawTextW(hdc, L"Streamstatistieken (live)", -1, &statsHeader, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    SelectObject(hdc, fontSmall_);
    for (int i = 0; i < kStatCount; ++i) {
        SetTextColor(hdc, RGB(96, 96, 96));
        RECT r = {kLabelX, kStatsFirstRowY + i * kStatsRowH, kValueX - 6, kStatsFirstRowY + (i + 1) * kStatsRowH};
        DrawTextW(hdc, kStatLabels[i], -1, &r, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    }
    SelectObject(hdc, oldFont);
}

void App::OnPaintPreview(HDC hdc) {
    RECT rc = {};
    GetClientRect(previewHwnd_, &rc);
    HBRUSH black = CreateSolidBrush(RGB(18, 18, 18));
    FillRect(hdc, &rc, black);
    DeleteObject(black);

    const auto state = static_cast<ConnectionState>(metrics_.state.load());
    if (state != ConnectionState::Streaming) {
        SetBkMode(hdc, TRANSPARENT);
        HFONT oldFont = reinterpret_cast<HFONT>(SelectObject(hdc, fontTitle_));
        SetTextColor(hdc, RGB(235, 235, 235));
        const wchar_t* title = L"Fluent Display";
        const wchar_t* subtitle = L"Niet verbonden";
        if (state == ConnectionState::Connecting || state == ConnectionState::Handshaking || state == ConnectionState::Reconnecting) {
            subtitle = L"Verbinden met host...";
        } else if (state == ConnectionState::Connected) {
            subtitle = L"Verbonden - wachten op videostream...";
        } else if (!mediaReady_) {
            subtitle = L"Media-engine niet beschikbaar - zie logboek";
        }
        RECT r1 = {0, rc.bottom / 2 - 44, rc.right, rc.bottom / 2 - 6};
        DrawTextW(hdc, title, -1, &r1, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(hdc, fontSubtitle_);
        SetTextColor(hdc, RGB(170, 170, 170));
        RECT r2 = {0, rc.bottom / 2, rc.right, rc.bottom / 2 + 24};
        DrawTextW(hdc, subtitle, -1, &r2, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(hdc, oldFont);
    }
}

void App::PaintOverlay(HDC hdc) {
    RECT rc = {};
    GetClientRect(overlayHwnd_, &rc);
    HBRUSH bg = CreateSolidBrush(RGB(14, 14, 14));
    FillRect(hdc, &rc, bg);
    DeleteObject(bg);
    // Dunne accentlijn bovenin.
    RECT accent = {0, 0, rc.right, 2};
    HBRUSH accentBrush = CreateSolidBrush(RGB(0, 120, 212));
    FillRect(hdc, &accent, accentBrush);
    DeleteObject(accentBrush);

    SetBkMode(hdc, TRANSPARENT);
    HFONT oldFont = reinterpret_cast<HFONT>(SelectObject(hdc, fontOverlay_));
    for (size_t i = 0; i < overlayLines_.size(); ++i) {
        if (i == 0) {
            SetTextColor(hdc, RGB(140, 205, 255));
        } else {
            SetTextColor(hdc, RGB(244, 244, 244));
        }
        RECT line = {14, 9 + static_cast<int>(i) * 21, rc.right - 12, 9 + static_cast<int>(i + 1) * 21};
        DrawTextW(hdc, overlayLines_[i].c_str(), -1, &line, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    }
    SelectObject(hdc, oldFont);
}

void App::DrawOwnerButton(const DRAWITEMSTRUCT* draw) {
    if (draw == nullptr || draw->CtlType != ODT_BUTTON) {
        return;
    }
    const bool accent = draw->CtlID == IDC_CONNECT;
    const bool textOnly = draw->CtlID == IDC_FULLSCREEN;
    const bool pressed = (draw->itemState & ODS_SELECTED) != 0;
    const bool disabled = (draw->itemState & ODS_DISABLED) != 0;
    RECT rc = draw->rcItem;
    HDC hdc = draw->hDC;
    COLORREF fill = RGB(255, 255, 255);
    COLORREF border = RGB(209, 209, 209);
    COLORREF text = RGB(27, 27, 27);
    if (accent) {
        fill = pressed ? RGB(0, 80, 155) : RGB(0, 103, 192);
        border = fill;
        text = RGB(255, 255, 255);
    } else if (textOnly) {
        fill = pressed ? RGB(230, 230, 230) : RGB(249, 249, 249);
        border = RGB(209, 209, 209);
    } else if (pressed) {
        fill = RGB(235, 235, 235);
    }
    if (disabled) {
        fill = accent ? RGB(170, 195, 220) : RGB(245, 245, 245);
        border = accent ? fill : RGB(225, 225, 225);
        text = accent ? RGB(250, 250, 250) : RGB(160, 160, 160);
    }
    HBRUSH brush = CreateSolidBrush(fill);
    HPEN pen = CreatePen(PS_SOLID, 1, border);
    HBRUSH oldBrush = reinterpret_cast<HBRUSH>(SelectObject(hdc, brush));
    HPEN oldPen = reinterpret_cast<HPEN>(SelectObject(hdc, pen));
    RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, 10, 10);
    SelectObject(hdc, oldPen);
    SelectObject(hdc, oldBrush);
    DeleteObject(pen);
    DeleteObject(brush);

    wchar_t label[64] = {};
    GetWindowTextW(draw->hwndItem, label, static_cast<int>(_countof(label)));
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, text);
    HFONT oldFont = reinterpret_cast<HFONT>(SelectObject(hdc, fontButton_));
    DrawTextW(hdc, label, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(hdc, oldFont);
    if ((draw->itemState & ODS_FOCUS) != 0 && !disabled) {
        RECT focus = rc;
        InflateRect(&focus, -3, -3);
        DrawFocusRect(hdc, &focus);
    }
}

void App::OnPreviewSize() {
    if (overlayHwnd_ == nullptr || previewHwnd_ == nullptr) {
        return;
    }
    UpdateOverlayPosition();
    // De preview (en de swapchain) moet na het resizen opnieuw getekend worden.
    InvalidateRect(previewHwnd_, nullptr, FALSE);
}

void App::UpdateOverlayPosition() {
    if (overlayHwnd_ == nullptr || previewHwnd_ == nullptr) {
        return;
    }
    if (!IsWindowVisible(previewHwnd_) && !fullscreen_) {
        return;
    }
    RECT previewClient = {};
    GetClientRect(previewHwnd_, &previewClient);
    POINT origin = {0, 0};
    ClientToScreen(previewHwnd_, &origin);
    const int lineCount = std::max<int>(1, static_cast<int>(overlayLines_.size()));
    const int width = std::max(300, std::min<int>(static_cast<int>(previewClient.right) - 28, 920));
    const int height = 14 + lineCount * 21 + 8;
    const int x = origin.x + 14;
    const int y = origin.y + 14;
    SetWindowPos(overlayHwnd_, fullscreen_ ? HWND_TOPMOST : HWND_TOP, x, y, width, height, SWP_NOACTIVATE);
}

void App::SetOverlayVisible(bool visible) {
    overlayVisible_ = visible;
    if (overlayHwnd_ != nullptr) {
        if (visible) {
            UpdateOverlayPosition();
        }
        ShowWindow(overlayHwnd_, visible ? SW_SHOWNA : SW_HIDE);
        if (visible) {
            InvalidateRect(overlayHwnd_, nullptr, FALSE);
        }
    }
    if (overlayCheck_ != nullptr) {
        SendMessageW(overlayCheck_, BM_SETCHECK, visible ? BST_CHECKED : BST_UNCHECKED, 0);
    }
    if (!visible) {
        overlayAutoHideActive_ = false;
    }
}

void App::ShowOverlayTemporarily() {
    if (!overlayVisible_) {
        SetOverlayVisible(true);
    }
    overlayAutoHideActive_ = fullscreen_;
    overlayShownAtMs_ = NowMs();
}

void App::ToggleOverlay() {
    const bool next = !overlayVisible_;
    SetOverlayVisible(next);
    if (next && fullscreen_) {
        overlayAutoHideActive_ = true;
        overlayShownAtMs_ = NowMs();
    }
}

void App::OnPreviewMouseMove() {
    if (fullscreen_ && overlayAutoShowOnMouse_) {
        ShowOverlayTemporarily();
    }
}

void App::EnterFullscreen() {
    if (fullscreen_ || previewHwnd_ == nullptr || mainHwnd_ == nullptr) {
        return;
    }
    GetWindowRect(mainHwnd_, &windowedRect_);
    MONITORINFO monitorInfo = {};
    monitorInfo.cbSize = sizeof(monitorInfo);
    GetMonitorInfoW(MonitorFromWindow(mainHwnd_, MONITOR_DEFAULTTONEAREST), &monitorInfo);

    fullscreen_ = true;
    // Preview eerst losmaken van het hoofdvenster en als topmost popup positioneren.
    SetWindowLongPtrW(previewHwnd_, GWL_STYLE, WS_POPUP | WS_VISIBLE | WS_CLIPCHILDREN);
    SetWindowLongPtrW(previewHwnd_, GWL_EXSTYLE, 0);
    SetParent(previewHwnd_, nullptr);
    SetWindowPos(previewHwnd_, HWND_TOPMOST, monitorInfo.rcMonitor.left, monitorInfo.rcMonitor.top,
                 monitorInfo.rcMonitor.right - monitorInfo.rcMonitor.left,
                 monitorInfo.rcMonitor.bottom - monitorInfo.rcMonitor.top,
                 SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    // Overlay verhuist mee: eigenaar wordt de fullscreen-preview en topmost.
    if (overlayHwnd_ != nullptr) {
        SetWindowLongPtrW(overlayHwnd_, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(previewHwnd_));
    }
    ShowWindow(mainHwnd_, SW_HIDE);
    SetForegroundWindow(previewHwnd_);
    SetFocus(previewHwnd_);
    OnPreviewSize();
    if (overlayVisible_) {
        // Alleen als de overlay aan stond (standaard of via de UI-checkbox) tijdelijke
        // overlay tonen; bij --no-overlay blijft hij ook in fullscreen verborgen.
        SetOverlayVisible(true);
        overlayAutoHideActive_ = true;
        overlayShownAtMs_ = NowMs();
    } else {
        overlayAutoHideActive_ = false;
        SetOverlayVisible(false);
    }
    LogInfo("volledig scherm geactiveerd (borderless popup op monitormaat)");
}

void App::ExitFullscreen() {
    if (!fullscreen_ || previewHwnd_ == nullptr || mainHwnd_ == nullptr) {
        return;
    }
    fullscreen_ = false;
    overlayAutoHideActive_ = false;
    ShowWindow(previewHwnd_, SW_HIDE);
    SetWindowLongPtrW(previewHwnd_, GWL_STYLE, WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN);
    SetWindowLongPtrW(previewHwnd_, GWL_EXSTYLE, 0);
    SetParent(previewHwnd_, mainHwnd_);
    SetWindowPos(previewHwnd_, nullptr, kPreviewX, kPreviewY, kPreviewW, kPreviewH,
                 SWP_FRAMECHANGED | SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    if (overlayHwnd_ != nullptr) {
        SetWindowLongPtrW(overlayHwnd_, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(mainHwnd_));
    }
    ShowWindow(mainHwnd_, SW_SHOWNORMAL);
    SetWindowPos(mainHwnd_, nullptr, windowedRect_.left, windowedRect_.top,
                 windowedRect_.right - windowedRect_.left, windowedRect_.bottom - windowedRect_.top,
                 SWP_NOZORDER | SWP_NOACTIVATE);
    SetForegroundWindow(mainHwnd_);
    OnPreviewSize();
    const bool wanted = overlayCheck_ != nullptr && SendMessageW(overlayCheck_, BM_GETCHECK, 0, 0) == BST_CHECKED;
    SetOverlayVisible(wanted);
    InvalidateRect(mainHwnd_, nullptr, TRUE);
    LogInfo("volledig scherm verlaten");
}

void App::ToggleFullscreen() {
    if (fullscreen_) {
        ExitFullscreen();
    } else {
        EnterFullscreen();
    }
}

void App::OnPreviewDoubleClick() {
    ToggleFullscreen();
}

void App::RequestClose() {
    if (!exitRequested_) {
        exitRequested_ = true;
    }
    if (mainHwnd_ != nullptr) {
        PostMessageW(mainHwnd_, WM_CLOSE, 0, 0);
    }
}

void App::PopulateResolutionCombo() {
    if (resolutionCombo_ == nullptr) {
        return;
    }
    SendMessageW(resolutionCombo_, CB_RESETCONTENT, 0, 0);
    SendMessageW(resolutionCombo_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Profiel (auto)"));
    SendMessageW(resolutionCombo_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"1280 x 720"));
    SendMessageW(resolutionCombo_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"1920 x 1080"));
    SendMessageW(resolutionCombo_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"2560 x 1440"));
    if (resolutionChoice_ == 4) {
        const std::wstring custom = FormatW(L"Aangepast %dx%d@%d", customWidth_, customHeight_, customFps_);
        SendMessageW(resolutionCombo_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(custom.c_str()));
    }
    SendMessageW(resolutionCombo_, CB_SETCURSEL, static_cast<WPARAM>(std::clamp(resolutionChoice_, 0, 4)), 0);
}

void App::OnSelectionChanged(int changedId) {
    if (changedId == IDC_PROFILE) {
        const int newProfile = static_cast<int>(SendMessageW(profileCombo_, CB_GETCURSEL, 0, 0));
        if (newProfile >= 0) {
            profileIndex_ = std::clamp(newProfile, 0, 3);
        }
        // Profielkeuze is leidend: terug naar de profielresolutie (720p60 voor Low Latency/Balanced).
        resolutionChoice_ = 0;
        applyCliBitrate_ = false;
        PopulateResolutionCombo();
    } else if (changedId == IDC_CODEC) {
        const int newCodec = static_cast<int>(SendMessageW(codecCombo_, CB_GETCURSEL, 0, 0));
        uiCodec_ = newCodec == 1 ? VideoCodec::HEVC : VideoCodec::H264;
    } else if (changedId == IDC_RESOLUTION) {
        const int newResolution = static_cast<int>(SendMessageW(resolutionCombo_, CB_GETCURSEL, 0, 0));
        if (newResolution >= 0 && newResolution <= 4) {
            resolutionChoice_ = newResolution;
        }
    }
    currentConfig_ = BuildConfigFromUi();
    LogInfo(Format("UI: profiel=%s codec=%s resolutiekeuze=%d -> %dx%d@%d bitrate=%d/%d", FindProfileByIndex(profileIndex_)->cliName,
                   CodecProtocolName(uiCodec_), resolutionChoice_, currentConfig_.width, currentConfig_.height, currentConfig_.fps,
                   currentConfig_.bitrateKbps, currentConfig_.maxBitrateKbps));
    if (control_ != nullptr && control_->IsRunning()) {
        control_->UpdateConfig(currentConfig_);
    }
    UpdateUi();
}

void App::OnCommand(int id, int notification) {
    if (id == IDC_CONNECT && notification == BN_CLICKED) {
        autoConnectPending_ = false;
        autoFallbackActive_ = false;
        OnConnect();
    } else if (id == IDC_DISCONNECT && notification == BN_CLICKED) {
        autoConnectPending_ = false;
        OnDisconnect();
    } else if (id == IDC_HOSTLIST && notification == CBN_SELCHANGE) {
        OnHostListChanged();
    } else if (id == IDC_STARTWINDOWS && notification == BN_CLICKED) {
        OnStartWithWindowsChanged();
    } else if (id == IDC_CLIP_TO_MAC && notification == BN_CLICKED) {
        SendWindowsClipboardToMac();
    } else if (id == IDC_CLIP_FROM_MAC && notification == BN_CLICKED) {
        RequestMacClipboard();
    } else if (id == IDC_FULLSCREEN && notification == BN_CLICKED) {
        ToggleFullscreen();
    } else if (id == IDC_VSYNC && notification == BN_CLICKED) {
        const bool enabled = SendMessageW(vsyncCheck_, BM_GETCHECK, 0, 0) == BST_CHECKED;
        media_.SetVSync(enabled);
        LogInfo(Format("VSync %s", enabled ? "aan" : "uit"));
    } else if (id == IDC_OVERLAY && notification == BN_CLICKED) {
        const bool enabled = SendMessageW(overlayCheck_, BM_GETCHECK, 0, 0) == BST_CHECKED;
        SetOverlayVisible(enabled);
        if (enabled && fullscreen_) {
            overlayAutoHideActive_ = true;
            overlayShownAtMs_ = NowMs();
        }
    } else if ((id == IDC_PROFILE || id == IDC_CODEC || id == IDC_RESOLUTION) && notification == CBN_SELCHANGE) {
        OnSelectionChanged(id);
    }
}

const DiscoveredHost* App::FindDiscoveredByIpPort(const std::string& ip, int port) const {
    for (const auto& host : discoveredHosts_) {
        if (host.ip == ip && static_cast<int>(host.port) == port) {
            return &host;
        }
    }
    return nullptr;
}

void App::PopulateHostListCombo() {
    if (hostListCombo_ == nullptr) {
        return;
    }
    suppressHostListEvents_ = true;
    SendMessageW(hostListCombo_, CB_RESETCONTENT, 0, 0);
    if (discoveredHosts_.empty()) {
        SendMessageW(hostListCombo_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Geen Macs gevonden (mDNS zoekt...)"));
        SendMessageW(hostListCombo_, CB_SETCURSEL, 0, 0);
        suppressHostListEvents_ = false;
        return;
    }
    for (const auto& host : discoveredHosts_) {
        const std::wstring item = host.displayName + L" \u2014 " + Utf8ToWide(host.ip) + L":" + std::to_wstring(host.port);
        SendMessageW(hostListCombo_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(item.c_str()));
    }
    int selection = -1;
    const std::wstring activeKey = activeHostIp_.empty() ? std::wstring() : HostKey(activeHostIp_, activeHostPort_);
    for (size_t i = 0; i < discoveredHosts_.size() && selection < 0; ++i) {
        if (!activeKey.empty() && HostKey(discoveredHosts_[i]) == activeKey) {
            selection = static_cast<int>(i);
        }
    }
    for (size_t i = 0; i < discoveredHosts_.size() && selection < 0; ++i) {
        if (!selectedHostKey_.empty() && HostKey(discoveredHosts_[i]) == selectedHostKey_) {
            selection = static_cast<int>(i);
        }
    }
    for (size_t i = 0; i < discoveredHosts_.size() && selection < 0; ++i) {
        if (!preferredHostId_.empty() && !discoveredHosts_[i].hostId.empty() &&
            _wcsicmp(discoveredHosts_[i].hostId.c_str(), preferredHostId_.c_str()) == 0) {
            selection = static_cast<int>(i);
        }
    }
    const auto state = static_cast<ConnectionState>(metrics_.state.load());
    if (selection < 0 && state == ConnectionState::Disconnected) {
        selection = 0;
    }
    SendMessageW(hostListCombo_, CB_SETCURSEL, static_cast<WPARAM>(selection), 0);
    suppressHostListEvents_ = false;
}

void App::OnHostListChanged() {
    if (suppressHostListEvents_ || discoveredHosts_.empty()) {
        return;
    }
    const int index = static_cast<int>(SendMessageW(hostListCombo_, CB_GETCURSEL, 0, 0));
    if (index < 0 || static_cast<size_t>(index) >= discoveredHosts_.size()) {
        return;
    }
    const DiscoveredHost host = discoveredHosts_[static_cast<size_t>(index)];
    selectedHostKey_ = HostKey(host);
    autoConnectPending_ = false;
    SetWindowTextW(hostEdit_, Utf8ToWide(host.ip).c_str());
    SetWindowTextW(portEdit_, std::to_wstring(host.port).c_str());
    LogInfo(Format("UI: mDNS-host gekozen: '%s' (%s:%u, hostId=%s, TXT: %s)", WideToUtf8(host.displayName).c_str(),
                   host.ip.c_str(), host.port, WideToUtf8(host.hostId).c_str(), WideToUtf8(host.txtSummary).c_str()));
    if (control_ != nullptr && control_->IsRunning()) {
        control_->Stop();
        control_.reset();
        rtp_.EndStream();
        metrics_.state = static_cast<int>(ConnectionState::Disconnected);
    }
    ConnectToHost(host.ip, host.port, &host, L"mDNS UI-selectie");
}

void App::OnDiscoveryChanged() {
    std::vector<DiscoveredHost> hosts = discovery_.Snapshot();
    bool changed = hosts.size() != discoveredHosts_.size();
    if (!changed) {
        for (size_t i = 0; i < hosts.size(); ++i) {
            const auto& a = discoveredHosts_[i];
            const auto& b = hosts[i];
            if (a.instanceName != b.instanceName || a.ip != b.ip || a.port != b.port || a.hostId != b.hostId ||
                a.txtSummary != b.txtSummary) {
                changed = true;
                break;
            }
        }
    }
    if (!changed) {
        return;
    }
    discoveredHosts_ = std::move(hosts);
    LogInfo(Format("mDNS-lijst bijgewerkt: %zu Mac(s) gevonden", discoveredHosts_.size()));
    PopulateHostListCombo();

    // Tijdens een reconnect (of een vastgelopen fallback-verbindingspoging):
    // - als de huidige via mDNS gekozen host offline is of van adres is gewisseld, probeer
    //   dan direct de opnieuw gevonden host;
    // - als auto-connect eerder op het fallbackadres terugviel en er verschijnt nu een
    //   mDNS-host, schakel dan over naar die mDNS-host.
    const auto state = static_cast<ConnectionState>(metrics_.state.load());
    const bool tryingToConnect = state == ConnectionState::Connecting || state == ConnectionState::Handshaking ||
                                 state == ConnectionState::Reconnecting;
    if (tryingToConnect && !options_.hostExplicit && !discoveredHosts_.empty() &&
        (activeFromDiscovery_ || autoFallbackActive_)) {
        const DiscoveredHost* replacement = nullptr;
        bool currentStillPresent = false;
        if (activeFromDiscovery_) {
            for (const auto& host : discoveredHosts_) {
                const bool sameIdentity = !activeDiscoveredHostId_.empty() && !host.hostId.empty() &&
                                          _wcsicmp(host.hostId.c_str(), activeDiscoveredHostId_.c_str()) == 0;
                const bool sameAddress = host.ip == activeHostIp_ && static_cast<int>(host.port) == activeHostPort_;
                if (sameAddress) {
                    currentStillPresent = true;
                    break;
                }
                if (sameIdentity && replacement == nullptr) {
                    replacement = &host;
                }
            }
        } else {
            // Fallback actief en er is nu een mDNS-host: kies voorkeurs-ID, selectie of eerste.
            if (!preferredHostId_.empty()) {
                for (const auto& host : discoveredHosts_) {
                    if (!host.hostId.empty() && _wcsicmp(host.hostId.c_str(), preferredHostId_.c_str()) == 0) {
                        replacement = &host;
                        break;
                    }
                }
            }
            if (replacement == nullptr && !selectedHostKey_.empty()) {
                for (const auto& host : discoveredHosts_) {
                    if (HostKey(host) == selectedHostKey_) {
                        replacement = &host;
                        break;
                    }
                }
            }
            if (replacement == nullptr) {
                replacement = &discoveredHosts_.front();
            }
            LogInfo(Format("mDNS: host verschenen tijdens fallback/reconnect; overschakelen van %s:%d naar '%s' (%s:%u)",
                           activeHostIp_.c_str(), activeHostPort_, WideToUtf8(replacement->displayName).c_str(),
                           replacement->ip.c_str(), replacement->port));
        }
        if (replacement != nullptr && (!activeFromDiscovery_ || !currentStillPresent)) {
            if (activeFromDiscovery_) {
                LogInfo(Format("mDNS: huidige host is offline/gewijzigd; opnieuw verbinden met '%s' (%s:%u)",
                               WideToUtf8(replacement->displayName).c_str(), replacement->ip.c_str(), replacement->port));
            }
            if (control_ != nullptr) {
                control_->Stop();
                control_.reset();
            }
            rtp_.EndStream();
            selectedHostKey_ = HostKey(*replacement);
            SetWindowTextW(hostEdit_, Utf8ToWide(replacement->ip).c_str());
            SetWindowTextW(portEdit_, std::to_wstring(replacement->port).c_str());
            ConnectToHost(replacement->ip, replacement->port, replacement, L"mDNS herontdekking");
        }
    }
    UpdateUi();
}

void App::RunAutoConnect() {
    if (exitRequested_ || (control_ != nullptr && control_->IsRunning())) {
        return;
    }
    if (hostExplicit_) {
        LogInfo("auto-connect: handmatige host/--host override gebruiken");
        OnConnect();
        return;
    }
    if (discoveredHosts_.empty()) {
        const std::string hostUtf8 = TrimAscii(WideToUtf8(GetWindowTextString(hostEdit_)));
        const std::string portUtf8 = TrimAscii(WideToUtf8(GetWindowTextString(portEdit_)));
        LogInfo(Format("auto-connect: geen mDNS-host gevonden binnen %lld ms; fallback naar handmatig adres %s:%s (blijft periodiek mDNS ontdekken)",
                       static_cast<long long>(kDiscoveryWaitMs), hostUtf8.c_str(), portUtf8.c_str()));
        OnConnect();
        if (!options_.hostExplicit && control_ != nullptr && control_->IsRunning()) {
            autoFallbackActive_ = true;
        }
        return;
    }
    const DiscoveredHost* chosen = nullptr;
    if (!preferredHostId_.empty()) {
        for (const auto& host : discoveredHosts_) {
            if (!host.hostId.empty() && _wcsicmp(host.hostId.c_str(), preferredHostId_.c_str()) == 0) {
                chosen = &host;
                break;
            }
        }
    }
    if (chosen == nullptr && !selectedHostKey_.empty()) {
        for (const auto& host : discoveredHosts_) {
            if (HostKey(host) == selectedHostKey_) {
                chosen = &host;
                break;
            }
        }
    }
    if (chosen == nullptr) {
        chosen = &discoveredHosts_.front();  // eerste host (gesorteerd op naam)
    }
    selectedHostKey_ = HostKey(*chosen);
    SetWindowTextW(hostEdit_, Utf8ToWide(chosen->ip).c_str());
    SetWindowTextW(portEdit_, std::to_wstring(chosen->port).c_str());
    std::wstring reason = L"enige/eerste host";
    if (!preferredHostId_.empty() && !chosen->hostId.empty() &&
        _wcsicmp(chosen->hostId.c_str(), preferredHostId_.c_str()) == 0) {
        reason = L"eerder verbonden host-ID";
    }
    LogInfo(Format("auto-connect: mDNS-host gekozen (%s): '%s' -> %s:%u, hostId=%s, TXT{%s}, %zu host(s) gevonden",
                   WideToUtf8(reason).c_str(), WideToUtf8(chosen->displayName).c_str(), chosen->ip.c_str(), chosen->port,
                   WideToUtf8(chosen->hostId).c_str(), WideToUtf8(chosen->txtSummary).c_str(), discoveredHosts_.size()));
    ConnectToHost(chosen->ip, chosen->port, chosen, L"mDNS auto-connect");
}

void App::OnStartWithWindowsChanged() {
    const bool desired = SendMessageW(startWindowsCheck_, BM_GETCHECK, 0, 0) == BST_CHECKED;
    std::wstring error;
    if (!SetStartWithWindows(desired, error)) {
        SendMessageW(startWindowsCheck_, BM_SETCHECK, desired ? BST_UNCHECKED : BST_CHECKED, 0);
        metrics_.SetText(metrics_.lastError, L"Start met Windows: " + error);
        LogError("Start met Windows: " + WideToUtf8(error));
    } else if (desired) {
        std::wstring command;
        ReadRegistryString(HKEY_CURRENT_USER, kRunKeyPath, kRunValueName, command);
        metrics_.SetText(metrics_.lastError, L"");
        LogInfo("Start met Windows ingeschakeld: HKCU\\" + WideToUtf8(kRunKeyPath) + "\\FluentDisplay = " + WideToUtf8(command));
    } else {
        metrics_.SetText(metrics_.lastError, L"");
        LogInfo("Start met Windows uitgeschakeld: HKCU\\...\\Run\\FluentDisplay verwijderd");
    }
    UpdateUi();
}

void App::SendWindowsClipboardToMac() {
    LogInfo("klembord: Windows -> Mac gestart (knop of Ctrl+Alt+C)");
    const int state = metrics_.state.load();
    if (control_ == nullptr || !control_->IsRunning() ||
        (state != static_cast<int>(ConnectionState::Connected) && state != static_cast<int>(ConnectionState::Streaming))) {
        metrics_.SetText(metrics_.lastStatus, L"");
        metrics_.SetText(metrics_.lastError, L"Klembord: geen actieve verbinding met de Mac.");
        LogWarn("klembord: geen actieve verbinding; Windows-klembord niet verstuurd");
        UpdateUi();
        return;
    }
    std::wstring text;
    std::wstring error;
    if (!GetWindowsClipboardText(text, error)) {
        metrics_.SetText(metrics_.lastStatus, L"");
        metrics_.SetText(metrics_.lastError, L"Klembord: " + error);
        LogWarn("klembord: " + WideToUtf8(error));
        UpdateUi();
        return;
    }
    const std::string utf8 = WideToUtf8(text);
    if (utf8.size() > 256u * 1024u) {
        metrics_.SetText(metrics_.lastStatus, L"");
        metrics_.SetText(metrics_.lastError, L"Klembord: Windows-klembordtekst is te groot (max. 256 KiB UTF-8).");
        LogWarn("klembord: Windows-tekst te groot voor clipboardSet");
        UpdateUi();
        return;
    }
    if (!control_->SendClipboardSet(utf8)) {
        metrics_.SetText(metrics_.lastStatus, L"");
        metrics_.SetText(metrics_.lastError, L"Klembord: geen actieve verbinding met de Mac.");
        LogWarn("klembord: clipboardSet kon niet worden ingepland (geen verbinding)");
        UpdateUi();
        return;
    }
    metrics_.SetText(metrics_.lastError, L"");
    metrics_.SetText(metrics_.lastStatus, FormatW(L"Windows-klembord (%zu tekens) naar Mac gestuurd.", text.size()));
    LogInfo(Format("klembord: Windows-tekst (%zu tekens, %zu UTF-8-bytes) klaargezet voor verzending naar Mac",
                   text.size(), utf8.size()));
    UpdateUi();
}

void App::RequestMacClipboard() {
    LogInfo("klembord: Mac -> Windows opgevraagd (knop of Ctrl+Alt+V)");
    const int state = metrics_.state.load();
    if (control_ == nullptr || !control_->IsRunning() ||
        (state != static_cast<int>(ConnectionState::Connected) && state != static_cast<int>(ConnectionState::Streaming))) {
        metrics_.SetText(metrics_.lastStatus, L"");
        metrics_.SetText(metrics_.lastError, L"Klembord: geen actieve verbinding met de Mac.");
        LogWarn("klembord: geen actieve verbinding; Mac-klembord niet opgevraagd");
        UpdateUi();
        return;
    }
    if (!control_->RequestClipboard()) {
        metrics_.SetText(metrics_.lastStatus, L"");
        metrics_.SetText(metrics_.lastError, L"Klembord: geen actieve verbinding met de Mac.");
        LogWarn("klembord: clipboardGet kon niet worden ingepland (geen verbinding)");
        UpdateUi();
        return;
    }
    metrics_.SetText(metrics_.lastError, L"");
    metrics_.SetText(metrics_.lastStatus, L"Mac-klembord opgevraagd...");
    LogInfo("klembord: clipboardGet klaargezet voor verzending naar Mac");
    UpdateUi();
}

void App::OnConnect() {
    if (exitRequested_) {
        return;
    }
    if (control_ != nullptr && control_->IsRunning()) {
        return;
    }
    autoConnectPending_ = false;
    const std::string hostUtf8 = TrimAscii(WideToUtf8(GetWindowTextString(hostEdit_)));
    const std::string portUtf8 = TrimAscii(WideToUtf8(GetWindowTextString(portEdit_)));
    int port = 0;
    try {
        port = std::stoi(portUtf8);
    } catch (...) {
        port = 0;
    }
    if (hostUtf8.empty() || port < 1 || port > 65535) {
        metrics_.SetText(metrics_.lastError, L"Ongeldige host of poort (gebruik IP/hostname en poort 1-65535).");
        UpdateUi();
        return;
    }
    ConnectToHost(hostUtf8, port, nullptr, L"handmatig");
}

void App::ConnectToHost(const std::string& hostIp, int port, const DiscoveredHost* discovered, const wchar_t* source) {
    if (exitRequested_) {
        return;
    }
    const bool manualSource = source != nullptr &&
                              (std::wcscmp(source, L"handmatig") == 0 || std::wcscmp(source, L"fallback") == 0);
    if (manualSource) {
        discovered = nullptr;
    }
    if (control_ != nullptr) {
        control_->Stop();
        control_.reset();
    }
    if (!mediaReady_) {
        metrics_.SetText(metrics_.lastError, L"Media-engine is niet gestart; zie logboek.");
        UpdateUi();
        return;
    }
    if (!udpStarted_) {
        std::string error;
        if (!udp_.Start(udpPort_, error)) {
            metrics_.SetText(metrics_.lastError, L"UDP-ontvanger starten mislukt: " + Utf8ToWide(error));
            LogError("UDP-ontvanger starten mislukt: " + error);
            UpdateUi();
            return;
        }
        udpStarted_ = true;
    }
    currentConfig_ = BuildConfigFromUi();
    metrics_.SetText(metrics_.lastStatus, L"Verbinden...");
    metrics_.SetText(metrics_.lastError, L"");
    const std::string cliPin = cliPairingConsumed_ ? std::string() : TrimAscii(WideToUtf8(options_.pairingPin));
    const std::string cliToken = cliTokenConsumed_ ? std::string() : TrimAscii(WideToUtf8(options_.token));
    control_ = std::make_unique<ControlClient>(metrics_, rtp_);
    if (!control_->Start(hostIp, port, currentConfig_, udpPort_, cliPin, cliToken)) {
        metrics_.SetText(metrics_.lastError, L"Controlclient kon niet worden gestart.");
        control_.reset();
        UpdateUi();
        return;
    }
    if (!cliPin.empty()) {
        cliPairingConsumed_ = true;
    }
    if (!cliToken.empty()) {
        cliTokenConsumed_ = true;
    }
    pairingDialogAttempts_ = 0;
    hostExplicit_ = manualSource;
    autoFallbackActive_ = false;
    activeHostIp_ = hostIp;
    activeHostPort_ = port;
    activeFromDiscovery_ = discovered != nullptr;
    activeDiscoveredHostId_ = discovered != nullptr ? discovered->hostId : L"";
    if (discovered != nullptr) {
        selectedHostKey_ = HostKey(*discovered);
        SetWindowTextW(hostEdit_, Utf8ToWide(discovered->ip).c_str());
        SetWindowTextW(portEdit_, std::to_wstring(discovered->port).c_str());
        if (!discovered->hostId.empty()) {
            preferredHostId_ = discovered->hostId;
            SavePreferredHostId(preferredHostId_);
        }
    } else {
        selectedHostKey_.clear();
    }
    if (sessionStartMs_ == 0) {
        sessionStartMs_ = NowMs();
    }
    exitRequested_ = false;

    std::string sourceInfo;
    if (discovered != nullptr) {
        sourceInfo = Format("bron=%s, mDNS-naam='%s', hostId=%s, TXT{%s}", WideToUtf8(source != nullptr ? source : L"mDNS").c_str(),
                            WideToUtf8(discovered->displayName).c_str(), WideToUtf8(discovered->hostId).c_str(),
                            WideToUtf8(discovered->txtSummary).c_str());
    } else {
        sourceInfo = Format("bron=%s (handmatig adres)", WideToUtf8(source != nullptr ? source : L"handmatig").c_str());
    }
    LogInfo(Format("UI: Connect gestart naar %s:%d [%s], profiel=%s, codec=%s, gevraagd=%dx%d@%d bitrate=%d/%d, udpPort=%u, vsync=%s, overlay=%s",
                   hostIp.c_str(), port, sourceInfo.c_str(), FindProfileByIndex(profileIndex_)->cliName, CodecProtocolName(currentConfig_.codec),
                   currentConfig_.width, currentConfig_.height, currentConfig_.fps, currentConfig_.bitrateKbps,
                   currentConfig_.maxBitrateKbps, udpPort_, options_.vsync ? "aan" : "uit", overlayVisible_ ? "aan" : "uit"));
    PopulateHostListCombo();
    UpdateUi();
}

void App::OnDisconnect() {
    // Eerst videoweergave direct leegmaken en stream buffers stoppen; daarna pas de
    // controlthread joinen, zodat het laatste frame geen moment blijft hangen.
    rtp_.EndStream();
    media_.ClearVideo(L"Verbinding verbroken \u2014 opnieuw verbinden\u2026");
    videoShown_ = false;
    if (control_ != nullptr) {
        control_->Stop();
        control_.reset();
    }
    metrics_.state = static_cast<int>(ConnectionState::Disconnected);
    activeFromDiscovery_ = false;
    autoFallbackActive_ = false;
    activeHostIp_.clear();
    activeHostPort_ = 0;
    activeDiscoveredHostId_.clear();
    if (previewHwnd_ != nullptr) {
        InvalidateRect(previewHwnd_, nullptr, TRUE);
    }
}

void App::OnTimer() {
    // Pairing: vraagt de host om een PIN, toon een modale dialoog en verbind opnieuw met de PIN.
    const int currentState = metrics_.state.load();
    if (currentState == static_cast<int>(ConnectionState::Streaming) ||
        currentState == static_cast<int>(ConnectionState::Connected)) {
        pairingDialogAttempts_ = 0;
    }
    if (control_ != nullptr && control_->IsRunning() && !exitRequested_ && !pairingDialogOpen_ &&
        currentState == static_cast<int>(ConnectionState::PairingRequired)) {
        pairingDialogOpen_ = true;
        std::wstring pin;
        HWND owner = (fullscreen_ && previewHwnd_ != nullptr) ? previewHwnd_ : mainHwnd_;
        const bool accepted = ShowPairingPinDialog(owner, instance_, pairingDialogAttempts_ > 0, pin);
        pairingDialogOpen_ = false;
        if (accepted) {
            ++pairingDialogAttempts_;
            LogInfo(Format("pairing: PIN via dialoog ingevoerd (poging %d); opnieuw verbinden", pairingDialogAttempts_));
            metrics_.SetText(metrics_.lastStatus, L"Paring...");
            metrics_.SetText(metrics_.lastError, L"");
            control_->SubmitPairingPin(WideToUtf8(pin));
        } else {
            LogInfo("pairing: geannuleerd door gebruiker; status 'Niet gepaired'");
            if (control_ != nullptr) {
                control_->Stop();
                control_.reset();
            }
            rtp_.EndStream();
            metrics_.state = static_cast<int>(ConnectionState::Disconnected);
            metrics_.SetText(metrics_.lastError, L"");
            metrics_.SetText(metrics_.lastStatus, L"Niet gepaired");
            pairingDialogAttempts_ = 0;
            activeFromDiscovery_ = false;
            autoFallbackActive_ = false;
            activeHostIp_.clear();
            activeHostPort_ = 0;
            activeDiscoveredHostId_.clear();
            if (previewHwnd_ != nullptr) {
                InvalidateRect(previewHwnd_, nullptr, TRUE);
            }
        }
        UpdateUi();
    }

    // Auto-connect: na de discovery-wachttijd de gevonden (of handmatige fallback-)host kiezen.
    if (autoConnectPending_ && NowMs() >= autoConnectDeadlineMs_) {
        autoConnectPending_ = false;
        RunAutoConnect();
    }
    // Auto-verdwijnende overlay in volledig scherm.
    if (fullscreen_ && overlayVisible_ && overlayAutoHideActive_ && NowMs() - overlayShownAtMs_ >= 4000) {
        overlayAutoHideActive_ = false;
        SetOverlayVisible(false);
    }
    // Optionele automatische afsluiting na --duration seconden (voor tests/CLI).
    if (options_.durationSec > 0 && sessionStartMs_ > 0 && !exitRequested_ &&
        NowMs() - sessionStartMs_ >= static_cast<int64_t>(options_.durationSec) * 1000) {
        exitRequested_ = true;
        LogInfo(Format("--duration %d s bereikt; verbinding verbreken en applicatie afsluiten", options_.durationSec));
        OnDisconnect();
        PostMessageW(mainHwnd_, WM_CLOSE, 0, 0);
        return;
    }
    UpdateUi();
}

void App::UpdateOverlayText() {
    const auto state = static_cast<ConnectionState>(metrics_.state.load());
    const VideoCodec codec = static_cast<VideoCodec>(metrics_.codec.load());
    const std::wstring hostName = metrics_.GetText(metrics_.hostName);
    const std::wstring connection = metrics_.GetText(metrics_.connectionType);
    const std::wstring decoderMft = metrics_.GetText(metrics_.decoderMft);
    const std::wstring decoderMode = metrics_.GetText(metrics_.decoderMode);
    const int width = metrics_.streamWidth.load();
    const int height = metrics_.streamHeight.load();

    std::vector<std::wstring> lines;
    lines.push_back(FormatW(L"Fluent Display  |  %s%s%s  |  %s",
                            ConnectionStateDisplayName(state), hostName.empty() ? L"" : L"  |  ", hostName.c_str(),
                            connection.empty() ? L"geen verbinding" : connection.c_str()));
    if (width > 0 && height > 0) {
        lines.push_back(FormatW(L"%dx%d @ %d fps  |  %s  |  %d kbps (gemeten %.0f kbps)  |  ssrc 0x%08X",
                                width, height, metrics_.streamFps.load(), CodecDisplayName(codec), metrics_.bitrateKbps.load(),
                                metrics_.recvBitrateKbps.load(), metrics_.ssrc.load()));
    } else {
        lines.push_back(FormatW(L"Geen actieve stream  |  gekozen codec %s  |  gevraagd %dx%d@%d", CodecDisplayName(currentConfig_.codec),
                                currentConfig_.width, currentConfig_.height, currentConfig_.fps));
    }
    lines.push_back(FormatW(L"decode fps %.1f  render fps %.1f  receive fps %.1f  |  input-to-photon (schatting) %.1f ms",
                            metrics_.decodedFps.load(), metrics_.renderedFps.load(), metrics_.recvFps.load(),
                            metrics_.inputToPhotonMs.load()));
    lines.push_back(FormatW(L"dec %.2f ms  rend %.2f ms  queue %.1f ms  load %.1f%%  |  loss %.2f%%  jitter %.2f ms  RTT %.1f ms",
                            metrics_.decodeMs.load(), metrics_.renderMs.load(), metrics_.queueLatencyMs.load(),
                            metrics_.decoderLoadPercent.load(), metrics_.lossPercent.load(), metrics_.jitterMs.load(),
                            metrics_.rttMs.load()));
    lines.push_back(FormatW(L"frames  rx %llu (key %llu)  dec %llu  rend %llu  gedropt %llu (corrupt %llu, overig %llu)",
                            static_cast<unsigned long long>(metrics_.framesReceived.load()),
                            static_cast<unsigned long long>(metrics_.keyFramesReceived.load()),
                            static_cast<unsigned long long>(metrics_.framesDecoded.load()),
                            static_cast<unsigned long long>(metrics_.framesRendered.load()),
                            static_cast<unsigned long long>(metrics_.TotalDropped()),
                            static_cast<unsigned long long>(metrics_.corruptFramesDropped.load()),
                            static_cast<unsigned long long>(metrics_.framesDropped.load())));
    lines.push_back(FormatW(L"decoder: %s — %s", decoderMode.empty() ? L"-" : decoderMode.c_str(),
                            decoderMft.empty() ? L"-" : decoderMft.c_str()));
    const size_t previousLineCount = overlayLines_.size();
    overlayLines_ = std::move(lines);

    std::wstring joined;
    for (const auto& line : overlayLines_) {
        joined += line;
        joined.push_back(L'\n');
    }
    if (joined != overlayCache_) {
        overlayCache_ = joined;
        if (overlayHwnd_ != nullptr) {
            if (previousLineCount != overlayLines_.size()) {
                UpdateOverlayPosition();
            }
            if (overlayVisible_) {
                InvalidateRect(overlayHwnd_, nullptr, FALSE);
            }
        }
    }
}

void App::UpdateUi() {
    if (mainHwnd_ == nullptr) {
        return;
    }
    const auto state = static_cast<ConnectionState>(metrics_.state.load());
    const std::wstring hostName = metrics_.GetText(metrics_.hostName);
    const std::wstring hostAddress = metrics_.GetText(metrics_.hostAddress);
    const std::wstring connection = metrics_.GetText(metrics_.connectionType);
    const std::wstring lastError = metrics_.GetText(metrics_.lastError);
    const std::wstring lastStatus = metrics_.GetText(metrics_.lastStatus);
    const std::wstring decoderMft = metrics_.GetText(metrics_.decoderMft);
    const std::wstring decoderMode = metrics_.GetText(metrics_.decoderMode);

    // Liveness: zodra de stream niet meer actief is (disconnect, 3s-heartbeat-time-out,
    // 'stopped' of verbindingsfout) verdwijnt het laatste frame onmiddellijk en komt er
    // een zwart scherm met statusmelding voor in de plaats.
    if (state == ConnectionState::Streaming) {
        videoShown_ = true;
    } else if (videoShown_) {
        std::wstring message = L"Verbinding verbroken \u2014 opnieuw verbinden\u2026";
        if (state == ConnectionState::Connected && lastStatus.find(L"Host heeft stream gestopt") != std::wstring::npos) {
            message = lastStatus;
        }
        LogInfo("UI: videoweergave wissen: " + WideToUtf8(message));
        media_.ClearVideo(message);
        videoShown_ = false;
    }

    const bool active = state != ConnectionState::Disconnected;

    if (stateText_ != nullptr) {
        std::wstring stateLine = ConnectionStateDisplayName(state);
        if (!hostName.empty() && active) {
            stateLine += L"  \u00B7  " + hostName;
        }
        if (GetWindowTextString(stateText_) != stateLine) {
            SetWindowTextW(stateText_, stateLine.c_str());
        }
    }
    if (statusText_ != nullptr) {
        std::wstring status;
        if (!lastError.empty()) {
            status = lastError;
        } else if (!lastStatus.empty()) {
            status = lastStatus;
        } else if (active && !hostAddress.empty()) {
            status = L"Host " + hostAddress + L":" + std::to_wstring(options_.port);
        } else {
            status = L"Klaar om te verbinden.";
        }
        if (GetWindowTextString(statusText_) != status) {
            SetWindowTextW(statusText_, status.c_str());
        }
    }
    if (connectBtn_ != nullptr) {
        EnableWindow(connectBtn_, (!active && mediaReady_ && !exitRequested_) ? TRUE : FALSE);
    }
    if (disconnectBtn_ != nullptr) {
        EnableWindow(disconnectBtn_, active ? TRUE : FALSE);
    }
    if (hostEdit_ != nullptr && portEdit_ != nullptr) {
        EnableWindow(hostEdit_, active ? FALSE : TRUE);
        EnableWindow(portEdit_, active ? FALSE : TRUE);
    }

    const VideoCodec codec = static_cast<VideoCodec>(metrics_.codec.load());
    const int width = metrics_.streamWidth.load();
    const int height = metrics_.streamHeight.load();
    const int encW = metrics_.encodedWidth.load();
    const int encH = metrics_.encodedHeight.load();
    const uint64_t droppedTotal = metrics_.TotalDropped();
    const uint64_t corrupt = metrics_.corruptFramesDropped.load();
    const uint64_t otherDropped = metrics_.framesDropped.load();

    std::wstring values[kStatCount];
    if (width > 0 && height > 0) {
        values[0] = FormatW(L"%dx%d @ %d (enc %dx%d)", width, height, metrics_.streamFps.load(), encW, encH);
    } else {
        values[0] = L"-";
    }
    values[1] = FormatW(L"%.1f / %.1f / %.1f", metrics_.recvFps.load(), metrics_.decodedFps.load(), metrics_.renderedFps.load());
    values[2] = (state == ConnectionState::Streaming || width > 0) ? CodecDisplayName(codec) : L"-";
    values[3] = FormatW(L"%d / %.0f kbps", metrics_.bitrateKbps.load(), metrics_.recvBitrateKbps.load());
    values[4] = FormatW(L"%.2f ms", metrics_.decodeMs.load());
    values[5] = FormatW(L"%.2f ms", metrics_.renderMs.load());
    values[6] = FormatW(L"%.1f / %.1f ms", metrics_.queueLatencyMs.load(), metrics_.inputToPhotonMs.load());
    values[7] = FormatW(L"%.2f %% / %.2f ms", metrics_.lossPercent.load(), metrics_.jitterMs.load());
    values[8] = FormatW(L"%llu (corrupt %llu, overig %llu)", static_cast<unsigned long long>(droppedTotal),
                        static_cast<unsigned long long>(corrupt), static_cast<unsigned long long>(otherDropped));
    values[9] = FormatW(L"%.1f ms", metrics_.rttMs.load());
    values[10] = FormatW(L"%.1f %%", metrics_.decoderLoadPercent.load());
    values[11] = active && !connection.empty() ? connection : L"Niet verbonden";
    values[12] = decoderMft.empty() ? L"-" : (decoderMode.empty() ? decoderMft : decoderMft + L"  [" + decoderMode + L"]");

    for (int i = 0; i < kStatCount; ++i) {
        if (statValues_[i] != nullptr && GetWindowTextString(statValues_[i]) != values[i]) {
            SetWindowTextW(statValues_[i], values[i].c_str());
        }
    }

    UpdateOverlayText();
}

void App::WriteSummary() {
    if (summaryWritten_) {
        return;
    }
    summaryWritten_ = true;
    SYSTEMTIME st = {};
    GetLocalTime(&st);
    const VideoCodec reqCodec = currentConfig_.codec;
    const VideoCodec actCodec = static_cast<VideoCodec>(metrics_.codec.load());
    const std::wstring mode = metrics_.GetText(metrics_.decoderMode);
    const bool hw = metrics_.dxvaConfirmed.load() || mode.find(L"GPU-textuuroutput") != std::wstring::npos;
    const double sessionSeconds = sessionStartMs_ > 0 ? static_cast<double>(NowMs() - sessionStartMs_) / 1000.0 : 0.0;
    const double activeSeconds = metrics_.decodeActiveSeconds.load();
    const double activeDecodedFps = activeSeconds > 0.0 ? static_cast<double>(metrics_.framesDecoded.load()) / activeSeconds : 0.0;
    const double activeRenderedFps = activeSeconds > 0.0 ? static_cast<double>(metrics_.framesRendered.load()) / activeSeconds : 0.0;
    const std::wstring connection = metrics_.GetText(metrics_.connectionType);
    const std::wstring hostName = metrics_.GetText(metrics_.hostName);
    const std::wstring hostId = metrics_.GetText(metrics_.hostId);
    const std::wstring mft = metrics_.GetText(metrics_.decoderMft);
    const std::wstring detail = metrics_.GetText(metrics_.decoderModeDetail);
    const std::wstring lastError = metrics_.GetText(metrics_.lastError);

    std::string out;
    out += "Fluent Display Windows client - eindrapport\n";
    out += Format("timestamp=%04u-%02u-%02uT%02u:%02u:%02u\n", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    out += Format("host=%s:%d\n", TrimAscii(WideToUtf8(metrics_.GetText(metrics_.hostAddress))).c_str(), options_.port);
    out += Format("requested_resolution=%dx%d@%d\n", currentConfig_.width, currentConfig_.height, currentConfig_.fps);
    out += Format("requested_codec=%s\n", CodecProtocolName(reqCodec));
    out += Format("requested_bitrate_kbps=%d\n", currentConfig_.bitrateKbps);
    out += Format("requested_max_bitrate_kbps=%d\n", currentConfig_.maxBitrateKbps);
    out += Format("negotiated_resolution=%dx%d@%d\n", metrics_.streamWidth.load(), metrics_.streamHeight.load(), metrics_.streamFps.load());
    out += Format("negotiated_encoded_resolution=%dx%d\n", metrics_.encodedWidth.load(), metrics_.encodedHeight.load());
    out += Format("negotiated_codec=%s\n", CodecProtocolName(actCodec));
    out += Format("negotiated_bitrate_kbps=%d\n", metrics_.bitrateKbps.load());
    out += Format("host_name=%s\n", WideToUtf8(hostName).c_str());
    out += Format("host_id=%s\n", WideToUtf8(hostId).c_str());
    out += Format("connection_type=%s\n", WideToUtf8(connection).c_str());
    out += Format("udp_port=%u\n", udpPort_);
    out += Format("decoder_mft=%s\n", WideToUtf8(mft).c_str());
    out += Format("decoder_mode=%s\n", WideToUtf8(mode).c_str());
    out += Format("decoder_detail=%s\n", WideToUtf8(detail).c_str());
    out += Format("hardware_decoding=%s\n", hw ? "ja" : "nee");
    out += Format("last_error=%s\n", WideToUtf8(lastError).c_str());
    out += "\n";
    out += Format("rtp_packets_received=%llu\n", static_cast<unsigned long long>(metrics_.rtpPacketsReceived.load()));
    out += Format("rtp_packets_lost=%llu\n", static_cast<unsigned long long>(metrics_.rtpPacketsLost.load()));
    out += Format("rtp_duplicates=%llu\n", static_cast<unsigned long long>(metrics_.rtpDuplicates.load()));
    out += Format("rtp_invalid_packets=%llu\n", static_cast<unsigned long long>(metrics_.rtpInvalidPackets.load()));
    out += Format("rtp_bytes_received=%llu\n", static_cast<unsigned long long>(metrics_.rtpBytesReceived.load()));
    out += Format("packet_loss_percent_last_interval=%.3f\n", metrics_.lossPercent.load());
    out += Format("jitter_ms=%.3f\n", metrics_.jitterMs.load());
    out += Format("rtt_ms=%.3f\n", metrics_.rttMs.load());
    out += Format("recv_fps=%.3f\n", metrics_.recvFps.load());
    out += Format("recv_bitrate_kbps=%.3f\n", metrics_.recvBitrateKbps.load());
    out += Format("pings_sent=%llu\n", static_cast<unsigned long long>(metrics_.pingsSent.load()));
    out += Format("pongs_received=%llu\n", static_cast<unsigned long long>(metrics_.pongsReceived.load()));
    out += Format("heartbeats_received=%llu\n", static_cast<unsigned long long>(metrics_.heartbeatsReceived.load()));
    out += Format("reconnects=%llu\n", static_cast<unsigned long long>(metrics_.reconnects.load()));
    out += Format("keyframe_requests=%llu\n", static_cast<unsigned long long>(metrics_.keyframeRequests.load()));
    out += "\n";
    out += Format("frames_received=%llu\n", static_cast<unsigned long long>(metrics_.framesReceived.load()));
    out += Format("keyframes_received=%llu\n", static_cast<unsigned long long>(metrics_.keyFramesReceived.load()));
    out += Format("frames_decoded=%llu\n", static_cast<unsigned long long>(metrics_.framesDecoded.load()));
    out += Format("frames_rendered=%llu\n", static_cast<unsigned long long>(metrics_.framesRendered.load()));
    out += Format("frames_dropped_total=%llu\n", static_cast<unsigned long long>(metrics_.TotalDropped()));
    out += Format("frames_corrupt_dropped=%llu\n", static_cast<unsigned long long>(metrics_.corruptFramesDropped.load()));
    out += Format("frames_discarded_pre_keyframe=%llu\n", static_cast<unsigned long long>(metrics_.framesDiscardedPreKeyframe.load()));
    out += Format("frames_queue_or_stale_dropped=%llu\n", static_cast<unsigned long long>(metrics_.framesDropped.load()));
    out += Format("decoded_superseded=%llu\n", static_cast<unsigned long long>(metrics_.decodedSuperseded.load()));
    out += Format("decode_errors=%llu\n", static_cast<unsigned long long>(metrics_.decodeErrors.load()));
    out += Format("decoded_fps=%.3f\n", metrics_.decodedFps.load());
    out += Format("rendered_fps=%.3f\n", metrics_.renderedFps.load());
    out += Format("decoded_fps_peak=%.3f\n", metrics_.decodedFpsPeak.load());
    out += Format("rendered_fps_peak=%.3f\n", metrics_.renderedFpsPeak.load());
    out += Format("recv_fps_peak=%.3f\n", metrics_.recvFpsPeak.load());
    out += Format("decode_active_seconds=%.3f\n", activeSeconds);
    out += Format("decode_active_avg_fps=%.3f\n", activeDecodedFps);
    out += Format("render_active_avg_fps=%.3f\n", activeRenderedFps);
    out += Format("session_seconds=%.3f\n", sessionSeconds);
    out += Format("overall_decoded_fps=%.3f\n", sessionSeconds > 0.0 ? static_cast<double>(metrics_.framesDecoded.load()) / sessionSeconds : 0.0);
    out += Format("overall_rendered_fps=%.3f\n", sessionSeconds > 0.0 ? static_cast<double>(metrics_.framesRendered.load()) / sessionSeconds : 0.0);
    out += Format("decode_ms=%.4f\n", metrics_.decodeMs.load());
    out += Format("render_ms=%.4f\n", metrics_.renderMs.load());
    out += Format("queue_latency_ms=%.4f\n", metrics_.queueLatencyMs.load());
    out += Format("input_to_photon_ms=%.4f\n", metrics_.inputToPhotonMs.load());
    out += Format("input_to_photon_sum_queue_decode_render_ms=%.4f\n",
                  metrics_.queueLatencyMs.load() + metrics_.decodeMs.load() + metrics_.renderMs.load());
    out += Format("decoder_load_percent=%.3f\n", metrics_.decoderLoadPercent.load());
    {
        std::lock_guard<std::mutex> lock(metrics_.textMutex);
        out += Format("last_host_stats_json=%s\n", metrics_.lastHostStatsJson.c_str());
    }

    LogInfo("SAMENVATTING:\n" + out);
    if (!options_.statsPath.empty()) {
        std::error_code ec;
        const auto parent = std::filesystem::path(options_.statsPath).parent_path();
        if (!parent.empty()) {
            std::filesystem::create_directories(parent, ec);
        }
        FILE* file = nullptr;
        if (_wfopen_s(&file, options_.statsPath.c_str(), L"wb") == 0 && file != nullptr) {
            std::fwrite(out.data(), 1, out.size(), file);
            std::fclose(file);
            LogInfo("eindrapport geschreven naar " + WideToUtf8(options_.statsPath));
        } else {
            LogError("kon eindrapport niet schrijven naar " + WideToUtf8(options_.statsPath));
        }
    }
}

int App::Run() {
    if (!RegisterWindowClasses()) {
        LogError("RegisterClassExW mislukt: " + Format("GetLastError=%lu", GetLastError()));
        return 1;
    }
    if (!CreateMainWindow()) {
        LogError("hoofdvenster aanmaken mislukt: " + Format("GetLastError=%lu", GetLastError()));
        return 1;
    }
    ShowWindow(mainHwnd_, SW_SHOWNORMAL);
    UpdateWindow(mainHwnd_);

    if (options_.fullscreen) {
        EnterFullscreen();
    }
    UpdateUi();

    MSG msg = {};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}

}  // namespace

int RunApplication(HINSTANCE instance, const LaunchOptions& options) {
    SetProcessDPIAware();
    // 1 ms systeemtimerresolutie zolang de client draait (o.a. voor select-timeouts,
    // keyframe-aanvragen en het UI-timer/nachtelijkse autohide-gedrag). Alle tijdmetingen
    // zelf lopen via QPC (NowUs/NowMs).
    const TIMECAPS timeCaps = [] {
        TIMECAPS caps = {};
        timeGetDevCaps(&caps, sizeof(caps));
        return caps;
    }();
    const UINT timerPeriod = std::clamp<UINT>(1, timeCaps.wPeriodMin, timeCaps.wPeriodMax);
    const MMRESULT timerResult = timeBeginPeriod(timerPeriod);
    LogInfo(Format("timerresolutie: timeBeginPeriod(%u) -> %s (QPC voor alle metingen)", timerPeriod,
                   timerResult == TIMERR_NOERROR ? "OK" : "mislukt"));
    WSADATA wsa = {};
    const int wsaResult = WSAStartup(MAKEWORD(2, 2), &wsa);
    if (wsaResult != 0) {
        LogError(Format("WSAStartup mislukt: %d", wsaResult));
        timeEndPeriod(timerPeriod);
        return 1;
    }
    App app(instance, options);
    const int result = app.Run();
    WSACleanup();
    timeEndPeriod(timerPeriod);
    return result;
}

}  // namespace fd
