#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include <windows.h>
#include <windowsx.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "imgui.h"
#include "imgui_impl_win32.h"
#include "imgui_impl_dx11.h"

#include "app.h"
#include "palette.h"
#include "ui.h"

using Microsoft::WRL::ComPtr;

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);

namespace {

using spotcord::CoverPalette;
using spotcord::coverPalette;

constexpr int kWindowWidth = 850;
constexpr int kWindowHeight = 550;
constexpr int kAppIconId = 101;
constexpr UINT kTrayMessage = WM_APP + 1;
constexpr int kTrayShow = 1;
constexpr int kTrayQuit = 2;

ID3D11Device* g_device = nullptr;
ID3D11DeviceContext* g_context = nullptr;
IDXGISwapChain1* g_swapChain = nullptr;
ID3D11RenderTargetView* g_renderTarget = nullptr;
HWND g_hwnd = nullptr;
bool g_running = true;
NOTIFYICONDATAW g_tray = {};
bool g_trayReady = false;
UINT g_taskbarCreated = 0;
bool g_hiddenToTray = false;
bool g_dragging = false;
UINT g_showInstanceMessage = 0;
POINT g_dragCursor = {};
RECT g_dragWindow = {};

std::string exeDirectory()
{
    char path[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, path, MAX_PATH);
    std::string file(path);
    const size_t slash = file.find_last_of("\\/");
    return slash == std::string::npos ? std::string(".") : file.substr(0, slash);
}

std::string findAsset(const char* name)
{
    const std::string dir = exeDirectory();
    const std::string candidates[] = {
        dir + "\\assets\\" + name,
        dir + "\\..\\assets\\" + name,
        dir + "\\..\\..\\assets\\" + name,
        std::string("assets\\") + name,
        std::string("native\\assets\\") + name,
    };

    for (const std::string& candidate : candidates)
    {
        if (GetFileAttributesA(candidate.c_str()) != INVALID_FILE_ATTRIBUTES) return candidate;
    }
    return std::string();
}

HICON applicationIcon()
{
    static HICON icon = nullptr;
    if (icon != nullptr) return icon;

    icon = static_cast<HICON>(LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(kAppIconId),
                                        IMAGE_ICON, 0, 0, LR_DEFAULTSIZE));
    if (icon == nullptr)
    {
        const std::string path = findAsset("spotcord.ico");
        if (!path.empty())
        {
            icon = static_cast<HICON>(LoadImageA(nullptr, path.c_str(), IMAGE_ICON, 0, 0,
                                                LR_LOADFROMFILE | LR_DEFAULTSIZE));
        }
    }

    return icon;
}

void showFromTray()
{
    g_hiddenToTray = false;
    ShowWindow(g_hwnd, SW_SHOW);
    SetForegroundWindow(g_hwnd);
}

void hideToTray()
{
    g_hiddenToTray = true;
    ShowWindow(g_hwnd, SW_HIDE);
}

void addTrayIcon()
{
    g_tray = {};
    g_tray.cbSize = sizeof(g_tray);
    g_tray.hWnd = g_hwnd;
    g_tray.uID = 1;
    g_tray.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    g_tray.uCallbackMessage = kTrayMessage;
    g_tray.hIcon = applicationIcon();
    lstrcpynW(g_tray.szTip, L"spotcord", ARRAYSIZE(g_tray.szTip));
    g_trayReady = Shell_NotifyIconW(NIM_ADD, &g_tray) != FALSE;
}

void removeTrayIcon()
{
    if (!g_trayReady) return;
    Shell_NotifyIconW(NIM_DELETE, &g_tray);
    g_trayReady = false;
}

void showTrayMenu()
{
    HMENU menu = CreatePopupMenu();
    if (menu == nullptr) return;

    AppendMenuW(menu, MF_STRING, kTrayShow, g_hiddenToTray ? L"Open spotcord" : L"Show spotcord");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kTrayQuit, L"Quit spotcord");

    POINT cursor = {};
    GetCursorPos(&cursor);
    SetForegroundWindow(g_hwnd);

    const int command = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY,
                                       cursor.x, cursor.y, 0, g_hwnd, nullptr);
    DestroyMenu(menu);
    PostMessageW(g_hwnd, WM_NULL, 0, 0);

    if (command == kTrayShow)
    {
        showFromTray();
    }
    else if (command == kTrayQuit)
    {
        g_running = false;
        DestroyWindow(g_hwnd);
    }
}

// The window follows the pointer itself instead of handing the move to the
// shell: every frame lands exactly where the cursor is, with no move loop and
// no lagging preview of the window.
void updateWindowDrag(HWND hwnd, bool modal)
{
    if (g_dragging)
    {
        if (!ImGui::IsMouseDown(ImGuiMouseButton_Left))
        {
            g_dragging = false;
            if (GetCapture() == hwnd) ReleaseCapture();
            return;
        }

        POINT cursor = {};
        GetCursorPos(&cursor);
        SetWindowPos(hwnd, nullptr,
                     g_dragWindow.left + (cursor.x - g_dragCursor.x),
                     g_dragWindow.top + (cursor.y - g_dragCursor.y),
                     0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        return;
    }

    if (modal || !ImGui::IsMouseClicked(ImGuiMouseButton_Left) || ImGui::IsAnyItemHovered()) return;

    g_dragging = true;
    GetCursorPos(&g_dragCursor);
    GetWindowRect(hwnd, &g_dragWindow);
    // without the capture a release outside the window would leave the drag on
    SetCapture(hwnd);
}

void loadFonts()
{
    ImGuiIO& io = ImGui::GetIO();

    static const ImWchar ranges[] = {
        0x0020, 0x00FF,
        0x2010, 0x2015,
        0x2018, 0x201E,
        0x2022, 0x2022,
        0x2026, 0x2026,
        0x2192, 0x2192,
        0x266A, 0x266B,
        0};

    const std::string regular = findAsset("Inter-Regular.ttf");
    const std::string medium = findAsset("Inter-Medium.ttf");
    const std::string semibold = findAsset("Inter-SemiBold.ttf");
    const std::string display = findAsset("Outfit-Bold.ttf");
    const std::string lyric = findAsset("PlusJakartaSans-SemiBold.ttf");
    const std::string lyricSoft = findAsset("PlusJakartaSans-Regular.ttf");

    ImFontConfig config;
    config.OversampleH = 2;
    config.OversampleV = 2;
    config.PixelSnapH = false;

    if (!regular.empty()) spotcord::ui::fontBody = io.Fonts->AddFontFromFileTTF(regular.c_str(), 16.0f, &config, ranges);
    if (!medium.empty()) spotcord::ui::fontSmall = io.Fonts->AddFontFromFileTTF(medium.c_str(), 13.0f, &config, ranges);
    if (!semibold.empty())
    {
        spotcord::ui::fontHeader = io.Fonts->AddFontFromFileTTF(semibold.c_str(), 22.0f, &config, ranges);
        spotcord::ui::fontLabel = io.Fonts->AddFontFromFileTTF(semibold.c_str(), 13.0f, &config, ranges);
    }

    if (!display.empty())
        spotcord::ui::fontDisplay = io.Fonts->AddFontFromFileTTF(display.c_str(), 24.0f, &config, ranges);
    if (!lyric.empty())
        spotcord::ui::fontLyric = io.Fonts->AddFontFromFileTTF(lyric.c_str(), 20.0f, &config, ranges);
    if (!lyricSoft.empty())
        spotcord::ui::fontLyricSmall = io.Fonts->AddFontFromFileTTF(lyricSoft.c_str(), 15.0f, &config, ranges);

    if (spotcord::ui::fontBody == nullptr) spotcord::ui::fontBody = io.Fonts->AddFontDefault();
    if (spotcord::ui::fontSmall == nullptr) spotcord::ui::fontSmall = spotcord::ui::fontBody;
    if (spotcord::ui::fontHeader == nullptr) spotcord::ui::fontHeader = spotcord::ui::fontBody;
    if (spotcord::ui::fontLabel == nullptr) spotcord::ui::fontLabel = spotcord::ui::fontSmall;
    if (spotcord::ui::fontDisplay == nullptr) spotcord::ui::fontDisplay = spotcord::ui::fontHeader;
    if (spotcord::ui::fontLyric == nullptr) spotcord::ui::fontLyric = spotcord::ui::fontHeader;
    if (spotcord::ui::fontLyricSmall == nullptr) spotcord::ui::fontLyricSmall = spotcord::ui::fontBody;

    io.FontDefault = spotcord::ui::fontBody;
}

void applyBackdrop(HWND hwnd)
{
    const BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd, 20, &dark, sizeof(dark));

    const int cornerPreference = 2;
    DwmSetWindowAttribute(hwnd, 33, &cornerPreference, sizeof(cornerPreference));

    const int backdropType = 3;
    DwmSetWindowAttribute(hwnd, 38, &backdropType, sizeof(backdropType));

    const int borderColor = 0xFFFFFFFE;
    DwmSetWindowAttribute(hwnd, 34, &borderColor, sizeof(borderColor));

    MARGINS margins{-1, -1, -1, -1};
    DwmExtendFrameIntoClientArea(hwnd, &margins);
}

bool createDevice()
{
    DXGI_SWAP_CHAIN_DESC1 desc = {};
    desc.Width = kWindowWidth;
    desc.Height = kWindowHeight;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;

    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1};

    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels, 3,
                                 D3D11_SDK_VERSION, &g_device, nullptr, &g_context)))
    {
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, levels, 3,
                                     D3D11_SDK_VERSION, &g_device, nullptr, &g_context)))
        {
            return false;
        }
    }

    ComPtr<IDXGIDevice> dxgiDevice;
    if (FAILED(g_device->QueryInterface(IID_PPV_ARGS(&dxgiDevice)))) return false;

    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(dxgiDevice->GetAdapter(&adapter))) return false;

    ComPtr<IDXGIFactory2> factory;
    if (FAILED(adapter->GetParent(IID_PPV_ARGS(&factory)))) return false;

    HRESULT hr = factory->CreateSwapChainForHwnd(g_device, g_hwnd, &desc, nullptr, nullptr, &g_swapChain);
    if (FAILED(hr))
    {
        desc.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
        hr = factory->CreateSwapChainForHwnd(g_device, g_hwnd, &desc, nullptr, nullptr, &g_swapChain);
        if (FAILED(hr)) return false;
    }

    factory->MakeWindowAssociation(g_hwnd, DXGI_MWA_NO_ALT_ENTER);

    ComPtr<ID3D11Texture2D> backBuffer;
    if (FAILED(g_swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer)))) return false;
    if (FAILED(g_device->CreateRenderTargetView(backBuffer.Get(), nullptr, &g_renderTarget))) return false;

    return true;
}

void destroyDevice()
{
    if (g_renderTarget) { g_renderTarget->Release(); g_renderTarget = nullptr; }
    if (g_swapChain) { g_swapChain->Release(); g_swapChain = nullptr; }
    if (g_context) { g_context->Release(); g_context = nullptr; }
    if (g_device) { g_device->Release(); g_device = nullptr; }
}

bool decodeImage(const std::vector<unsigned char>& data, std::vector<unsigned char>& pixels, UINT& width, UINT& height)
{
    ComPtr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))))
        return false;

    ComPtr<IWICStream> stream;
    if (FAILED(factory->CreateStream(&stream))) return false;
    if (FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(data.data()), static_cast<DWORD>(data.size())))) return false;

    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &decoder))) return false;

    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame))) return false;

    ComPtr<IWICFormatConverter> converter;
    if (FAILED(factory->CreateFormatConverter(&converter))) return false;
    if (FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone,
                                     nullptr, 0.0, WICBitmapPaletteTypeCustom)))
        return false;

    if (FAILED(converter->GetSize(&width, &height))) return false;
    if (width == 0 || height == 0) return false;

    pixels.resize(static_cast<size_t>(width) * height * 4);
    return SUCCEEDED(converter->CopyPixels(nullptr, width * 4, static_cast<UINT>(pixels.size()), pixels.data()));
}

void releaseArtwork(spotcord::App& app)
{
    if (app.artTexture != 0)
    {
        reinterpret_cast<ID3D11ShaderResourceView*>(static_cast<intptr_t>(app.artTexture))->Release();
        app.artTexture = 0;
    }
    app.artWidth = 0;
    app.artHeight = 0;
    app.artAccent = 0;
    app.artAccentAlt = 0;
    app.artAccentWarm = 0;
    // the CPU side copy has been consumed; free it so a bad image is not decoded every frame
    std::lock_guard<std::mutex> lock(app.artwork.mutex);
    app.artwork.bytes.clear();
}

void refreshArtwork(spotcord::App& app)
{
    const uint64_t version = app.artwork.version.load();
    if (version == app.artVersion) return;
    app.artVersion = version;

    std::vector<unsigned char> data;
    {
        std::lock_guard<std::mutex> lock(app.artwork.mutex);
        data = app.artwork.bytes;
    }

    releaseArtwork(app);
    if (data.empty()) return;

    std::vector<unsigned char> pixels;
    UINT width = 0;
    UINT height = 0;
    if (!decodeImage(data, pixels, width, height)) return;

    D3D11_TEXTURE2D_DESC textureDesc = {};
    textureDesc.Width = width;
    textureDesc.Height = height;
    textureDesc.MipLevels = 1;
    textureDesc.ArraySize = 1;
    textureDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    textureDesc.SampleDesc.Count = 1;
    textureDesc.Usage = D3D11_USAGE_DEFAULT;
    textureDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA initial = {};
    initial.pSysMem = pixels.data();
    initial.SysMemPitch = width * 4;

    ComPtr<ID3D11Texture2D> texture;
    if (FAILED(g_device->CreateTexture2D(&textureDesc, &initial, &texture))) return;

    D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc = {};
    viewDesc.Format = textureDesc.Format;
    viewDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    viewDesc.Texture2D.MipLevels = 1;

    ID3D11ShaderResourceView* view = nullptr;
    if (FAILED(g_device->CreateShaderResourceView(texture.Get(), &viewDesc, &view))) return;

    const CoverPalette palette = coverPalette(pixels, width, height);
    app.artAccent = palette.primary;
    app.artAccentAlt = palette.secondary;
    app.artAccentWarm = palette.tertiary;
    app.artTexture = static_cast<ImTextureID>(reinterpret_cast<intptr_t>(view));
    app.artWidth = static_cast<int>(width);
    app.artHeight = static_cast<int>(height);
}

void releaseAvatar(spotcord::App& app)
{
    if (app.avatarTexture != 0)
    {
        reinterpret_cast<ID3D11ShaderResourceView*>(static_cast<intptr_t>(app.avatarTexture))->Release();
        app.avatarTexture = 0;
    }
    std::lock_guard<std::mutex> lock(app.avatar.mutex);
    app.avatar.bytes.clear();
}

void refreshAvatar(spotcord::App& app)
{
    const uint64_t version = app.avatar.version.load();
    if (version == app.avatarVersion) return;
    app.avatarVersion = version;

    if (app.avatarTexture != 0)
    {
        reinterpret_cast<ID3D11ShaderResourceView*>(static_cast<intptr_t>(app.avatarTexture))->Release();
        app.avatarTexture = 0;
    }

    std::vector<unsigned char> data;
    {
        std::lock_guard<std::mutex> lock(app.avatar.mutex);
        data = app.avatar.bytes;
    }
    if (data.empty()) return;

    std::vector<unsigned char> pixels;
    UINT width = 0;
    UINT height = 0;
    if (!decodeImage(data, pixels, width, height)) return;

    D3D11_TEXTURE2D_DESC textureDesc = {};
    textureDesc.Width = width;
    textureDesc.Height = height;
    textureDesc.MipLevels = 1;
    textureDesc.ArraySize = 1;
    textureDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    textureDesc.SampleDesc.Count = 1;
    textureDesc.Usage = D3D11_USAGE_DEFAULT;
    textureDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA initial = {};
    initial.pSysMem = pixels.data();
    initial.SysMemPitch = width * 4;

    ComPtr<ID3D11Texture2D> texture;
    if (FAILED(g_device->CreateTexture2D(&textureDesc, &initial, &texture))) return;

    D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc = {};
    viewDesc.Format = textureDesc.Format;
    viewDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    viewDesc.Texture2D.MipLevels = 1;

    ID3D11ShaderResourceView* view = nullptr;
    if (FAILED(g_device->CreateShaderResourceView(texture.Get(), &viewDesc, &view))) return;

    app.avatarTexture = static_cast<ImTextureID>(reinterpret_cast<intptr_t>(view));
}

LRESULT CALLBACK windowProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
        if (ImGui_ImplWin32_WndProcHandler(hwnd, msg, wparam, lparam)) return true;

    if (g_showInstanceMessage != 0 && msg == g_showInstanceMessage)
    {
        // a second launch asks this window to come back to the front
        g_hiddenToTray = false;
        if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
        ShowWindow(hwnd, SW_SHOW);
        SetForegroundWindow(hwnd);
        return 0;
    }

    switch (msg)
    {
    case WM_GETMINMAXINFO:
    {
        MINMAXINFO* info = reinterpret_cast<MINMAXINFO*>(lparam);
        info->ptMinTrackSize.x = kWindowWidth;
        info->ptMinTrackSize.y = kWindowHeight;
        info->ptMaxTrackSize.x = kWindowWidth;
        info->ptMaxTrackSize.y = kWindowHeight;
        return 0;
    }
    case WM_SYSCOMMAND:
        if ((wparam & 0xFFF0) == SC_MAXIMIZE || (wparam & 0xFFF0) == SC_SIZE) return 0;
        break;
    case WM_NCHITTEST:
        // every pixel is a client pixel: the move is done by the app, not the
        // shell, so pressing anywhere empty starts a smooth drag
        return HTCLIENT;
    case kTrayMessage:
    {
        switch (LOWORD(lparam))
        {
        case WM_LBUTTONUP:
        case WM_LBUTTONDBLCLK:
            showFromTray();
            return 0;
        case WM_RBUTTONUP:
        case WM_CONTEXTMENU:
            showTrayMenu();
            return 0;
        default:
            break;
        }
        break;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_CLOSE:
        // the close button sends the app to the tray; quitting lives in the
        // tray menu so a stray click never stops the status updates
        hideToTray();
        return 0;
    case WM_DESTROY:
        removeTrayIcon();
        PostQuitMessage(0);
        return 0;
    default:
        break;
    }

    if (g_taskbarCreated != 0 && msg == g_taskbarCreated)
    {
        // explorer restarted and dropped every tray icon with it
        g_trayReady = false;
        addTrayIcon();
        return 0;
    }

    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

} // namespace

namespace spotcord {

void appSetAlwaysOnTop(bool enabled)
{
    if (g_hwnd == nullptr) return;
    SetWindowPos(g_hwnd, enabled ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

} // namespace spotcord

int APIENTRY wWinMain(HINSTANCE instance, HINSTANCE, LPWSTR, int)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    // one copy only: a second launch surfaces the window that is already open
    HANDLE instanceMutex = CreateMutexW(nullptr, FALSE, L"Local\\spotcord-single-instance");
    const bool alreadyRunning = instanceMutex != nullptr && GetLastError() == ERROR_ALREADY_EXISTS;
    g_showInstanceMessage = RegisterWindowMessageW(L"spotcord_show_instance");

    if (alreadyRunning)
    {
        // the first copy may still be creating its window: give it a moment
        HWND existing = nullptr;
        for (int attempt = 0; attempt < 20 && existing == nullptr; ++attempt)
        {
            existing = FindWindowW(L"spotcord_native", nullptr);
            if (existing == nullptr) Sleep(50);
        }

        if (existing != nullptr)
        {
            DWORD pid = 0;
            GetWindowThreadProcessId(existing, &pid);
            if (pid != 0) AllowSetForegroundWindow(pid);
            if (g_showInstanceMessage != 0) PostMessageW(existing, g_showInstanceMessage, 0, 0);
        }
        CoUninitialize();
        return 0;
    }

    WNDCLASSEXW windowClass = {};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.style = CS_HREDRAW | CS_VREDRAW;
    windowClass.lpfnWndProc = windowProc;
    windowClass.hInstance = instance;
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.hIcon = applicationIcon();
    windowClass.hIconSm = applicationIcon();
    windowClass.lpszClassName = L"spotcord_native";

    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    if (!RegisterClassExW(&windowClass)) return 1;

    RECT workArea = {};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0);
    const int width = kWindowWidth;
    const int height = kWindowHeight;
    const int x = workArea.left + ((workArea.right - workArea.left) - width) / 2;
    const int y = workArea.top + ((workArea.bottom - workArea.top) - height) / 2;

    g_hwnd = CreateWindowExW(WS_EX_APPWINDOW, L"spotcord_native", L"spotcord", WS_POPUP,
                             x, y, width, height, nullptr, nullptr, instance, nullptr);
    if (g_hwnd == nullptr) return 1;

    applyBackdrop(g_hwnd);

    if (!createDevice())
    {
        MessageBoxW(nullptr, L"Direct3D 11 could not be initialised.", L"spotcord", MB_ICONERROR | MB_OK);
        return 1;
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;

    ImGui_ImplWin32_Init(g_hwnd);
    ImGui_ImplDX11_Init(g_device, g_context);

    loadFonts();
    spotcord::ui::init();

    spotcord::App app;
    app.freshInstall = !spotcord::configFileExists();
    spotcord::loadConfig(app.cfg);
    if (app.freshInstall)
    {
        // a new install always walks the wizard, and the flag is written now so
        // closing it midway does not skip the rest on the next launch
        app.cfg.onboarded = false;
        spotcord::saveConfig(app.cfg);
    }
    spotcord::appVerifyAccounts(app);
    spotcord::appStartEngine(app);

    if (app.cfg.alwaysOnTop) spotcord::appSetAlwaysOnTop(true);

    addTrayIcon();

    ShowWindow(g_hwnd, SW_SHOW);
    UpdateWindow(g_hwnd);

    if (app.cfg.startup && app.cfg.hideOnStartup) hideToTray();

    while (g_running)
    {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) g_running = false;
        }

        if (!g_running) break;

        if (IsIconic(g_hwnd) || !IsWindowVisible(g_hwnd))
        {
            // minimised or sitting in the tray: the engine keeps the status
            // live, there is simply nothing to paint
            Sleep(16);
            continue;
        }

        refreshArtwork(app);
        refreshAvatar(app);

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        const spotcord::ui::Frame frame = spotcord::ui::draw(app);

        updateWindowDrag(g_hwnd, frame.modal);

        ImGui::Render();

        // opaque clear: a transparent one leaves black fringing wherever the
        // window is not painted, which reads as a black border
        const float clear[4] = {11.0f / 255.0f, 10.0f / 255.0f, 14.0f / 255.0f, 1.0f};
        g_context->OMSetRenderTargets(1, &g_renderTarget, nullptr);
        g_context->ClearRenderTargetView(g_renderTarget, clear);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

        if (FAILED(g_swapChain->Present(1, 0)))
        {
            g_running = false;
            break;
        }

        if (frame.minimize) ShowWindow(g_hwnd, SW_MINIMIZE);
        if (frame.close) hideToTray();
    }

    if (g_dragging && GetCapture() == g_hwnd) ReleaseCapture();
    removeTrayIcon();

    spotcord::appStopEngine(app);

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();

    releaseArtwork(app);
    releaseAvatar(app);
    destroyDevice();
    DestroyWindow(g_hwnd);
    CoUninitialize();
    return 0;
}
