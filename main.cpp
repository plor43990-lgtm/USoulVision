
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define _SILENCE_EXPERIMENTAL_COROUTINE_DEPRECATION_WARNINGS

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>

#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include <string>
#include <cstring>
#include <algorithm>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "windowsapp.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")

namespace WGC = winrt::Windows::Graphics::Capture;
namespace WDX = winrt::Windows::Graphics::DirectX;
namespace WDXD = winrt::Windows::Graphics::DirectX::Direct3D11;

static HWND g_status = nullptr;
static HWND g_target = nullptr;

static ID3D11Device* g_d3dDevice = nullptr;
static ID3D11DeviceContext* g_d3dContext = nullptr;
static ID3D11Texture2D* g_staging = nullptr;

static WGC::GraphicsCaptureItem g_item{ nullptr };
static WGC::Direct3D11CaptureFramePool g_framePool{ nullptr };
static WGC::GraphicsCaptureSession g_session{ nullptr };

static HBITMAP g_previewBitmap = nullptr;
static void* g_previewBits = nullptr;

static int g_width = 0;
static int g_height = 0;

static bool g_captureStarted = false;
static bool g_frameReady = false;

static void SetStatus(const wchar_t* text) {
    if (g_status)
        SetWindowTextW(g_status, text);
}

static void ReleasePreview() {
    if (g_previewBitmap)
        DeleteObject(g_previewBitmap);

    g_previewBitmap = nullptr;
    g_previewBits = nullptr;
    g_width = 0;
    g_height = 0;
}

static void StopCapture() {
    try {
        if (g_session)
            g_session.Close();
    }
    catch (...) {}

    try {
        if (g_framePool)
            g_framePool.Close();
    }
    catch (...) {}

    g_session = nullptr;
    g_framePool = nullptr;
    g_item = nullptr;

    if (g_staging) {
        g_staging->Release();
        g_staging = nullptr;
    }

    g_captureStarted = false;
    g_frameReady = false;

    ReleasePreview();
}

BOOL CALLBACK FindRobloxCallback(HWND hwnd, LPARAM data) {
    if (!IsWindowVisible(hwnd) || GetWindow(hwnd, GW_OWNER) != nullptr)
        return TRUE;

    wchar_t title[512]{};
    GetWindowTextW(hwnd, title, 512);

    if (std::wstring(title).find(L"Roblox") != std::wstring::npos) {
        *reinterpret_cast<HWND*>(data) = hwnd;
        return FALSE;
    }

    return TRUE;
}

static HWND FindRobloxWindow() {
    HWND found = nullptr;

    EnumWindows(
        FindRobloxCallback,
        reinterpret_cast<LPARAM>(&found)
    );

    return found;
}

static bool CreateCaptureDevice() {
    if (g_d3dDevice)
        return true;

    D3D_FEATURE_LEVEL level{};

    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0
    };

    HRESULT hr = D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        levels,
        ARRAYSIZE(levels),
        D3D11_SDK_VERSION,
        &g_d3dDevice,
        &level,
        &g_d3dContext
    );

    if (FAILED(hr)) {
        hr = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_WARP,
            nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            levels + 1,
            ARRAYSIZE(levels) - 1,
            D3D11_SDK_VERSION,
            &g_d3dDevice,
            &level,
            &g_d3dContext
        );
    }

    return SUCCEEDED(hr);
}

static bool StartCapture(HWND hwnd) {
    StopCapture();

    if (!IsWindow(hwnd) || IsIconic(hwnd)) {
        SetStatus(L"Roblox not found or minimized. Keep the game visible.");
        return false;
    }

    try {
        if (!CreateCaptureDevice()) {
            SetStatus(L"Could not create Direct3D device.");
            return false;
        }

        RECT rc{};
        GetClientRect(hwnd, &rc);

        int w = rc.right - rc.left;
        int h = rc.bottom - rc.top;

        if (w < 80 || h < 80) {
            SetStatus(L"Roblox window is too small.");
            return false;
        }

        auto dxgiDevice = winrt::com_ptr<IDXGIDevice>{};

        winrt::check_hresult(
            g_d3dDevice->QueryInterface(
                __uuidof(IDXGIDevice),
                dxgiDevice.put_void()
            )
        );

        winrt::com_ptr<IInspectable> inspectable;

        winrt::check_hresult(
            CreateDirect3D11DeviceFromDXGIDevice(
                dxgiDevice.get(),
                inspectable.put()
            )
        );

        auto winrtDevice =
            inspectable.as<WDXD::IDirect3DDevice>();

        auto factory =
            winrt::get_activation_factory<
                WGC::GraphicsCaptureItem,
                IGraphicsCaptureItemInterop
            >();

        winrt::check_hresult(
            factory->CreateForWindow(
                hwnd,
                winrt::guid_of<WGC::GraphicsCaptureItem>(),
                winrt::put_abi(g_item)
            )
        );

        auto size = g_item.Size();

        if (size.Width <= 0 || size.Height <= 0) {
            SetStatus(L"Windows returned an invalid capture size.");
            StopCapture();
            return false;
        }

        g_framePool =
            WGC::Direct3D11CaptureFramePool::CreateFreeThreaded(
                winrtDevice,
                WDX::DirectXPixelFormat::B8G8R8A8UIntNormalized,
                2,
                size
            );

        g_session = g_framePool.CreateCaptureSession(g_item);

        g_session.StartCapture();

        g_target = hwnd;
        g_captureStarted = true;

        SetStatus(L"Windows Graphics Capture active - waiting for first frame...");

        return true;
    }
    catch (winrt::hresult_error const& e) {
        std::wstring message = L"Windows Graphics Capture error: ";
        message += e.message().c_str();

        SetStatus(message.c_str());
        StopCapture();

        return false;
    }
    catch (...) {
        SetStatus(L"Unexpected error while starting Windows Graphics Capture.");
        StopCapture();

        return false;
    }
}

static bool EnsureStagingTexture(
    ID3D11Texture2D* source,
    D3D11_TEXTURE2D_DESC const& desc
) {
    if (g_staging) {
        D3D11_TEXTURE2D_DESC old{};
        g_staging->GetDesc(&old);

        if (
            old.Width == desc.Width &&
            old.Height == desc.Height &&
            old.Format == desc.Format
        ) {
            return true;
        }

        g_staging->Release();
        g_staging = nullptr;
    }

    D3D11_TEXTURE2D_DESC stagingDesc = desc;

    stagingDesc.BindFlags = 0;
    stagingDesc.MiscFlags = 0;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    return SUCCEEDED(
        g_d3dDevice->CreateTexture2D(
            &stagingDesc,
            nullptr,
            &g_staging
        )
    );
}

static bool EnsurePreviewBitmap(int w, int h) {
    if (g_previewBitmap && w == g_width && h == g_height)
        return true;

    ReleasePreview();

    BITMAPINFO bmi{};

    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    HDC screen = GetDC(nullptr);

    g_previewBitmap = CreateDIBSection(
        screen,
        &bmi,
        DIB_RGB_COLORS,
        &g_previewBits,
        nullptr,
        0
    );

    ReleaseDC(nullptr, screen);

    if (!g_previewBitmap || !g_previewBits) {
        ReleasePreview();
        return false;
    }

    g_width = w;
    g_height = h;

    return true;
}

static void PollCapture(HWND window) {
    if (!g_captureStarted || !g_framePool) {
        if (!g_target || !IsWindow(g_target)) {
            HWND found = FindRobloxWindow();

            if (found)
                StartCapture(found);
            else
                SetStatus(L"Roblox not found. Open the game.");
        }

        return;
    }

    try {
        auto frame = g_framePool.TryGetNextFrame();

        if (!frame)
            return;

        auto size = frame.ContentSize();

        if (size.Width <= 0 || size.Height <= 0)
            return;

        auto access =
            frame.Surface().as<
                ::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess
            >();

        winrt::com_ptr<ID3D11Texture2D> texture;

        winrt::check_hresult(
            access->GetInterface(
                __uuidof(ID3D11Texture2D),
                texture.put_void()
            )
        );

        D3D11_TEXTURE2D_DESC desc{};
        texture->GetDesc(&desc);

        if (
            !EnsureStagingTexture(texture.get(), desc) ||
            !EnsurePreviewBitmap(
                (int)desc.Width,
                (int)desc.Height
            )
        ) {
            SetStatus(L"Could not allocate frame buffer.");
            return;
        }

        g_d3dContext->CopyResource(
            g_staging,
            texture.get()
        );

        D3D11_MAPPED_SUBRESOURCE mapped{};

        HRESULT hr = g_d3dContext->Map(
            g_staging,
            0,
            D3D11_MAP_READ,
            0,
            &mapped
        );

        if (FAILED(hr))
            return;

        auto* dst =
            static_cast<unsigned char*>(g_previewBits);

        auto* src =
            static_cast<unsigned char*>(mapped.pData);

        const size_t rowBytes =
            (size_t)desc.Width * 4;

        for (UINT y = 0; y < desc.Height; ++y) {
            std::memcpy(
                dst + (size_t)y * rowBytes,
                src + (size_t)y * mapped.RowPitch,
                rowBytes
            );
        }

        g_d3dContext->Unmap(g_staging, 0);

        g_frameReady = true;

        SetStatus(L"Live capture active - Windows Graphics Capture.");

        InvalidateRect(window, nullptr, FALSE);
    }
    catch (winrt::hresult_error const& e) {
        std::wstring message = L"Frame capture error: ";
        message += e.message().c_str();

        SetStatus(message.c_str());
    }
    catch (...) {
        SetStatus(L"Could not read the captured frame.");
    }
}

static void PaintPreview(HWND hwnd, HDC hdc) {
    RECT client{};
    GetClientRect(hwnd, &client);

    RECT area{
        18,
        68,
        client.right - 18,
        client.bottom - 18
    };

    HBRUSH bg = CreateSolidBrush(RGB(22, 25, 31));

    FillRect(hdc, &area, bg);

    DeleteObject(bg);

    if (
        g_frameReady &&
        g_previewBitmap &&
        g_width > 0 &&
        g_height > 0
    ) {
        int boxW = area.right - area.left;
        int boxH = area.bottom - area.top;

        double scale = std::min(
            (double)boxW / g_width,
            (double)boxH / g_height
        );

        int drawW = (int)(g_width * scale);
        int drawH = (int)(g_height * scale);

        int x = area.left + (boxW - drawW) / 2;
        int y = area.top + (boxH - drawH) / 2;

        HDC mem = CreateCompatibleDC(hdc);

        HBITMAP old =
            (HBITMAP)SelectObject(mem, g_previewBitmap);

        SetStretchBltMode(hdc, HALFTONE);

        StretchBlt(
            hdc,
            x, y,
            drawW, drawH,
            mem,
            0, 0,
            g_width, g_height,
            SRCCOPY
        );

        SelectObject(mem, old);
        DeleteDC(mem);
    }
    else {
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, RGB(225, 228, 235));

        DrawTextW(
            hdc,
            L"Waiting for a Roblox frame...",
            -1,
            &area,
            DT_CENTER | DT_VCENTER | DT_SINGLELINE
        );
    }
}

LRESULT CALLBACK WindowProc(
    HWND hwnd,
    UINT msg,
    WPARAM wp,
    LPARAM lp
) {
    switch (msg) {
    case WM_CREATE:
        g_status = CreateWindowW(
            L"STATIC",
            L"Searching for Roblox...",
            WS_CHILD | WS_VISIBLE,
            18, 18,
            900, 28,
            hwnd,
            nullptr,
            nullptr,
            nullptr
        );

        SetTimer(hwnd, 1, 33, nullptr);

        return 0;

    case WM_TIMER:
        if (!g_captureStarted) {
            HWND found = FindRobloxWindow();

            if (found)
                StartCapture(found);
            else
                SetStatus(L"Roblox not found. Open the game.");
        }

        PollCapture(hwnd);

        return 0;

    case WM_PAINT: {
        PAINTSTRUCT ps{};

        HDC hdc = BeginPaint(hwnd, &ps);

        PaintPreview(hwnd, hdc);

        EndPaint(hwnd, &ps);

        return 0;
    }

    case WM_SIZE:
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;

    case WM_DESTROY:
        KillTimer(hwnd, 1);

        StopCapture();

        if (g_d3dContext) {
            g_d3dContext->Release();
            g_d3dContext = nullptr;
        }

        if (g_d3dDevice) {
            g_d3dDevice->Release();
            g_d3dDevice = nullptr;
        }

        try {
            winrt::uninit_apartment();
        }
        catch (...) {}

        PostQuitMessage(0);

        return 0;
    }

    return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI wWinMain(
    HINSTANCE instance,
    HINSTANCE,
    PWSTR,
    int show
) {
    try {
        winrt::init_apartment(
            winrt::apartment_type::multi_threaded
        );
    }
    catch (...) {
        MessageBoxW(
            nullptr,
            L"Could not initialize Windows Runtime.",
            L"USoul Vision",
            MB_ICONERROR
        );

        return 1;
    }

    WNDCLASSW wc{};

    wc.lpfnWndProc = WindowProc;
    wc.hInstance = instance;
    wc.lpszClassName = L"USoulVisionStage2";
    wc.hCursor = LoadCursorW(
        nullptr,
        MAKEINTRESOURCEW(32512)
    );
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);

    RegisterClassW(&wc);

    HWND hwnd = CreateWindowW(
        L"USoulVisionStage2",
        L"USoul Vision - Stage 2",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        1100,
        760,
        nullptr,
        nullptr,
        instance,
        nullptr
    );

    if (!hwnd) {
        winrt::uninit_apartment();
        return 1;
    }

    ShowWindow(hwnd, show);
    UpdateWindow(hwnd);

    MSG msg{};

    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    return (int)msg.wParam;
}
