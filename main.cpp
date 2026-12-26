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
#include <vector>
#include <cmath>
#include <cstdint>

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

// Tracking state
static bool g_selecting = false;
static bool g_tracking = false;
static bool g_trackValid = false;

static int g_selectStartX = 0;
static int g_selectStartY = 0;
static int g_selectEndX = 0;
static int g_selectEndY = 0;

static int g_trackX = 0;
static int g_trackY = 0;

static int g_templateW = 0;
static int g_templateH = 0;

static std::vector<uint8_t> g_template;

static constexpr int SEARCH_RADIUS = 110;
static constexpr int SEARCH_STEP = 4;
static constexpr int TEMPLATE_SAMPLE_STEP = 3;

static constexpr int MAX_TEMPLATE_WIDTH = 240;
static constexpr int MAX_TEMPLATE_HEIGHT = 300;


static constexpr double MAX_TRACK_ERROR = 58.0;

// Automatic scene landmarks. This scan is deliberately diagnostic-only:
// it labels color regions but never moves the player based on an unverified guess.
struct LandmarkBox {
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;
    int kind = 0; // 1=yellow, 2=blue, 3=green
    int area = 0;
};

static std::vector<LandmarkBox> g_landmarks;
static ULONGLONG g_lastSceneScan = 0;
static DWORD g_sceneScanMs = 0;
static bool g_showLandmarks = true;
static constexpr int SCENE_SCAN_STEP = 4;

// A self-avatar proposal is generated automatically from the expected
// third-person camera region. It is diagnostic until validated on real frames.
struct PlayerCandidate {
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;
    double score = 0.0;
    bool valid = false;
};

static PlayerCandidate g_playerCandidate{};
static ULONGLONG g_lastPlayerScan = 0;
static DWORD g_playerScanMs = 0;
static int g_playerCandidateStableFrames = 0;
static bool g_showPlayerCandidate = true;
static constexpr int PLAYER_SCAN_INTERVAL_MS = 350;

struct PreviewRect {
    int left;
    int top;
    int right;
    int bottom;
};

// Extract signed mouse coordinates without GET_X_LPARAM / GET_Y_LPARAM.
static int MouseX(LPARAM value) noexcept {
    return static_cast<int>(
        static_cast<short>(
            LOWORD(static_cast<ULONG_PTR>(value))
        )
    );
}

static int MouseY(LPARAM value) noexcept {
    return static_cast<int>(
        static_cast<short>(
            HIWORD(static_cast<ULONG_PTR>(value))
        )
    );
}

static void SetStatus(const wchar_t* text) {
    if (g_status) {
        SetWindowTextW(g_status, text);
    }
}

static void SetTrackingStatus() {
    if (!g_trackValid) {
        SetStatus(
            L"Tracking lost. Move the camera or select the player again."
        );
        return;
    }

    wchar_t text[256]{};

    swprintf_s(
        text,
        L"Tracking player | Center: X=%d Y=%d | Template: %dx%d",
        g_trackX + g_templateW / 2,
        g_trackY + g_templateH / 2,
        g_templateW,
        g_templateH
    );

    SetStatus(text);
}

static void ReleasePreview() {
    if (g_previewBitmap) {
        DeleteObject(g_previewBitmap);
    }

    g_previewBitmap = nullptr;
    g_previewBits = nullptr;

    g_width = 0;
    g_height = 0;
}

static void ClearTracking() {
    g_selecting = false;
    g_tracking = false;
    g_trackValid = false;

    g_template.clear();

    g_templateW = 0;
    g_templateH = 0;

    g_trackX = 0;
    g_trackY = 0;
}

static void StopCapture() {
    try {
        if (g_session) {
            g_session.Close();
        }
    }
    catch (...) {
    }

    try {
        if (g_framePool) {
            g_framePool.Close();
        }
    }
    catch (...) {
    }

    g_session = nullptr;
    g_framePool = nullptr;
    g_item = nullptr;

    if (g_staging) {
        g_staging->Release();
        g_staging = nullptr;
    }

    g_captureStarted = false;
    g_frameReady = false;

    ClearTracking();
    ReleasePreview();
}

BOOL CALLBACK FindRobloxCallback(HWND hwnd, LPARAM data) {
    if (!IsWindowVisible(hwnd) || GetWindow(hwnd, GW_OWNER) != nullptr) {
        return TRUE;
    }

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
    if (g_d3dDevice) {
        return true;
    }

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
        SetStatus(
            L"Roblox not found or minimized. Keep the game visible."
        );
        return false;
    }

    try {
        if (!CreateCaptureDevice()) {
            SetStatus(L"Could not create Direct3D device.");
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
            SetStatus(
                L"Windows returned an invalid capture size."
            );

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

        SetStatus(
            L"Capture active. Drag a rectangle around your Roblox character."
        );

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
        SetStatus(
            L"Unexpected error while starting capture."
        );

        StopCapture();
        return false;
    }
}

static bool EnsureStagingTexture(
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
    if (
        g_previewBitmap &&
        w == g_width &&
        h == g_height
    ) {
        return true;
    }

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

static uint8_t GrayAt(int x, int y) {
    if (
        !g_previewBits ||
        x < 0 ||
        y < 0 ||
        x >= g_width ||
        y >= g_height
    ) {
        return 0;
    }

    const auto* pixels =
        static_cast<const uint8_t*>(g_previewBits);

    const size_t index =
        (static_cast<size_t>(y) * g_width + x) * 4;

    const int b = pixels[index + 0];
    const int g = pixels[index + 1];
    const int r = pixels[index + 2];

    return static_cast<uint8_t>(
        (r * 77 + g * 150 + b * 29) >> 8
    );
}

struct EdgeStats {
    double mean = 0.0;
    double density = 0.0;
};

static EdgeStats MeasureEdges(int left, int top, int width, int height, int step) {
    EdgeStats stats{};
    if (width < 8 || height < 8) {
        return stats;
    }

    uint64_t magnitudeSum = 0;
    uint64_t edgeCount = 0;
    uint64_t sampleCount = 0;

    const int right = std::min(g_width - 4, left + width);
    const int bottom = std::min(g_height - 4, top + height);

    for (int y = std::max(4, top + 3); y < bottom - 3; y += step) {
        for (int x = std::max(4, left + 3); x < right - 3; x += step) {
            const int gx = std::abs(
                static_cast<int>(GrayAt(x + 3, y)) -
                static_cast<int>(GrayAt(x - 3, y))
            );
            const int gy = std::abs(
                static_cast<int>(GrayAt(x, y + 3)) -
                static_cast<int>(GrayAt(x, y - 3))
            );

            const int magnitude = (gx + gy) / 2;
            magnitudeSum += static_cast<uint64_t>(magnitude);

            if (magnitude >= 22) {
                ++edgeCount;
            }

            ++sampleCount;
        }
    }

    if (sampleCount != 0) {
        stats.mean = static_cast<double>(magnitudeSum) /
            static_cast<double>(sampleCount);
        stats.density = static_cast<double>(edgeCount) /
            static_cast<double>(sampleCount);
    }

    return stats;
}

static double Clamp01(double value) noexcept {
    return std::clamp(value, 0.0, 1.0);
}

static void ScanPlayerCandidate() {
    if (!g_frameReady || !g_previewBits || g_width < 160 || g_height < 160) {
        g_playerCandidate.valid = false;
        g_playerCandidateStableFrames = 0;
        return;
    }

    const ULONGLONG started = GetTickCount64();

    PlayerCandidate best{};
    double bestScore = 0.0;

    // Roblox third-person view normally places the local avatar near the
    // horizontal center and below the vertical midpoint. Search a bounded
    // region rather than scanning the whole frame.
    const double heightFractions[] = { 0.13, 0.17, 0.21, 0.25 };
    const int scanLeft = static_cast<int>(g_width * 0.34);
    const int scanRight = static_cast<int>(g_width * 0.66);
    const int scanTop = static_cast<int>(g_height * 0.34);
    const int scanBottom = static_cast<int>(g_height * 0.78);

    for (double fraction : heightFractions) {
        const int h = std::clamp(
            static_cast<int>(g_height * fraction),
            64,
            std::max(64, static_cast<int>(g_height * 0.30))
        );
        const int w = std::clamp(static_cast<int>(h * 0.42), 28, 120);

        const int stepX = std::max(10, w / 4);
        const int stepY = std::max(10, h / 5);

        for (int centerY = scanTop; centerY <= scanBottom; centerY += stepY) {
            const int top = centerY - h / 2;
            if (top < 4 || top + h >= g_height - 4) {
                continue;
            }

            for (int centerX = scanLeft; centerX <= scanRight; centerX += stepX) {
                const int left = centerX - w / 2;
                if (left < 4 || left + w >= g_width - 4) {
                    continue;
                }

                const EdgeStats inside = MeasureEdges(left, top, w, h, 6);

                // Measure a thin outside ring to reject windows that simply
                // cover a uniformly detailed part of the background.
                const int margin = 8;
                const EdgeStats topRing = MeasureEdges(
                    left - margin, top - margin, w + margin * 2, margin + 4, 6
                );
                const EdgeStats bottomRing = MeasureEdges(
                    left - margin, top + h - 4, w + margin * 2, margin + 4, 6
                );
                const EdgeStats leftRing = MeasureEdges(
                    left - margin, top, margin + 4, h, 6
                );
                const EdgeStats rightRing = MeasureEdges(
                    left + w - 4, top, margin + 4, h, 6
                );

                const double ringMean = (
                    topRing.mean + bottomRing.mean +
                    leftRing.mean + rightRing.mean
                ) * 0.25;

                const double edgeScore = Clamp01(inside.mean / 38.0);
                const double contrastScore = Clamp01(
                    (inside.mean - ringMean + 5.0) / 24.0
                );
                const double densityScore = Clamp01(inside.density / 0.42);

                const double normalizedX =
                    (static_cast<double>(centerX) / g_width - 0.5) / 0.20;
                const double normalizedY =
                    (static_cast<double>(centerY) / g_height - 0.61) / 0.24;

                const double centerScore = std::exp(
                    -0.5 * (
                        normalizedX * normalizedX +
                        normalizedY * normalizedY
                    )
                );

                const double score =
                    0.38 * edgeScore +
                    0.20 * contrastScore +
                    0.17 * densityScore +
                    0.25 * centerScore;

                if (score > bestScore) {
                    bestScore = score;
                    best.left = left;
                    best.top = top;
                    best.right = left + w;
                    best.bottom = top + h;
                    best.score = score;
                    best.valid = true;
                }
            }
        }
    }

    // Require temporal consistency before drawing a candidate. This prevents
    // one-frame noise from looking like a confirmed player detection.
    if (best.valid && best.score >= 0.50) {
        if (g_playerCandidate.valid) {
            const int oldX = (g_playerCandidate.left + g_playerCandidate.right) / 2;
            const int oldY = (g_playerCandidate.top + g_playerCandidate.bottom) / 2;
            const int newX = (best.left + best.right) / 2;
            const int newY = (best.top + best.bottom) / 2;

            const int dx = newX - oldX;
            const int dy = newY - oldY;
            const double distance = std::sqrt(
                static_cast<double>(dx * dx + dy * dy)
            );

            const int tolerance = std::max(
                24,
                (g_playerCandidate.bottom - g_playerCandidate.top) / 3
            );

            if (distance <= tolerance) {
                g_playerCandidate.left =
                    (g_playerCandidate.left * 2 + best.left) / 3;
                g_playerCandidate.top =
                    (g_playerCandidate.top * 2 + best.top) / 3;
                g_playerCandidate.right =
                    (g_playerCandidate.right * 2 + best.right) / 3;
                g_playerCandidate.bottom =
                    (g_playerCandidate.bottom * 2 + best.bottom) / 3;
                g_playerCandidate.score =
                    g_playerCandidate.score * 0.55 + best.score * 0.45;
                ++g_playerCandidateStableFrames;
            }
            else {
                g_playerCandidate = best;
                g_playerCandidateStableFrames = 1;
            }
        }
        else {
            g_playerCandidate = best;
            g_playerCandidateStableFrames = 1;
        }
    }
    else {
        g_playerCandidate.valid = false;
        g_playerCandidateStableFrames = 0;
    }

    g_playerScanMs = static_cast<DWORD>(GetTickCount64() - started);
    g_lastPlayerScan = GetTickCount64();

    if (!g_tracking) {
        wchar_t status[256]{};

        if (g_playerCandidate.valid && g_playerCandidateStableFrames >= 2) {
            swprintf_s(
                status,
                L"Player candidate (heuristic) | score %.2f | stable %d | scan %lu ms | F2: toggle",
                g_playerCandidate.score,
                g_playerCandidateStableFrames,
                static_cast<unsigned long>(g_playerScanMs)
            );
        }
        else {
            swprintf_s(
                status,
                L"Searching player region | candidate not confirmed | scan %lu ms | F2: toggle",
                static_cast<unsigned long>(g_playerScanMs)
            );
        }

        SetStatus(status);
    }
}

static bool CreateTemplate(
    int x1,
    int y1,
    int x2,
    int y2
) {
    int left = std::min(x1, x2);
    int top = std::min(y1, y2);
    int right = std::max(x1, x2);
    int bottom = std::max(y1, y2);

    left = std::clamp(left, 0, g_width);
    top = std::clamp(top, 0, g_height);
    right = std::clamp(right, 0, g_width);
    bottom = std::clamp(bottom, 0, g_height);

    const int w = right - left;
    const int h = bottom - top;

    if (w < 12 || h < 12) {
        SetStatus(
            L"Selection too small. Select the whole character."
        );
        return false;
    }

    if (
        w > MAX_TEMPLATE_WIDTH ||
        h > MAX_TEMPLATE_HEIGHT
    ) {
        SetStatus(
            L"Selection too large. Select a tighter area around the character."
        );
        return false;
    }

    g_template.resize(
        static_cast<size_t>(w) * h
    );

    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            g_template[
                static_cast<size_t>(y) * w + x
            ] = GrayAt(left + x, top + y);
        }
    }

    g_templateW = w;
    g_templateH = h;

    g_trackX = left;
    g_trackY = top;

    g_tracking = true;
    g_trackValid = true;

    SetTrackingStatus();

    return true;
}

static void TrackPlayer() {
    if (
        !g_tracking ||
        !g_trackValid ||
        g_template.empty() ||
        !g_frameReady
    ) {
        return;
    }

    const int minX =
        std::max(0, g_trackX - SEARCH_RADIUS);

    const int minY =
        std::max(0, g_trackY - SEARCH_RADIUS);

    const int maxX =
        std::min(
            g_width - g_templateW,
            g_trackX + SEARCH_RADIUS
        );

    const int maxY =
        std::min(
            g_height - g_templateH,
            g_trackY + SEARCH_RADIUS
        );

    if (maxX < minX || maxY < minY) {
        g_trackValid = false;
        SetTrackingStatus();
        return;
    }

    double bestScore = 1e9;

    int bestX = g_trackX;
    int bestY = g_trackY;

    for (
        int y = minY;
        y <= maxY;
        y += SEARCH_STEP
    ) {
        for (
            int x = minX;
            x <= maxX;
            x += SEARCH_STEP
        ) {
            uint64_t difference = 0;
            uint64_t samples = 0;

            for (
                int ty = 0;
                ty < g_templateH;
                ty += TEMPLATE_SAMPLE_STEP
            ) {
                for (
                    int tx = 0;
                    tx < g_templateW;
                    tx += TEMPLATE_SAMPLE_STEP
                ) {
                    const uint8_t current =
                        GrayAt(x + tx, y + ty);

                    const uint8_t original =
                        g_template[
                            static_cast<size_t>(ty) *
                            g_templateW + tx
                        ];

                    difference += static_cast<uint64_t>(
                        std::abs(
                            static_cast<int>(current) -
                            static_cast<int>(original)
                        )
                    );

                    ++samples;
                }
            }

            if (samples == 0) {
                continue;
            }

            const double score =
                static_cast<double>(difference) /
                static_cast<double>(samples);

            if (score < bestScore) {
                bestScore = score;
                bestX = x;
                bestY = y;
            }
        }
    }

    if (bestScore <= MAX_TRACK_ERROR) {
        g_trackX = bestX;
        g_trackY = bestY;
        g_trackValid = true;
    }
    else {
        g_trackValid = false;
    }

    SetTrackingStatus();
}

static uint8_t ClassifyScenePixel(int x, int y) noexcept {
    if (!g_previewBits || x < 0 || y < 0 || x >= g_width || y >= g_height) {
        return 0;
    }

    const auto* pixels = static_cast<const uint8_t*>(g_previewBits);
    const size_t index = (static_cast<size_t>(y) * g_width + x) * 4;

    const double b = pixels[index + 0] / 255.0;
    const double g = pixels[index + 1] / 255.0;
    const double r = pixels[index + 2] / 255.0;

    const double maximum = std::max({ r, g, b });
    const double minimum = std::min({ r, g, b });
    const double delta = maximum - minimum;

    if (maximum < 0.30 || delta < 0.12) {
        return 0;
    }

    double hue = 0.0;
    if (delta > 0.0001) {
        if (maximum == r) {
            hue = 60.0 * std::fmod((g - b) / delta, 6.0);
        }
        else if (maximum == g) {
            hue = 60.0 * (((b - r) / delta) + 2.0);
        }
        else {
            hue = 60.0 * (((r - g) / delta) + 4.0);
        }
    }

    if (hue < 0.0) {
        hue += 360.0;
    }

    const double saturation = maximum <= 0.0001 ? 0.0 : delta / maximum;

    if (saturation < 0.36) {
        return 0;
    }

    // Broad color families, not exact object recognition:
    // yellow flowers / yellow objects, blue platforms, green vegetation.
    if (hue >= 28.0 && hue <= 70.0 && maximum > 0.38) {
        return 1;
    }
    if (hue >= 190.0 && hue <= 260.0 && maximum > 0.25) {
        return 2;
    }
    if (hue >= 75.0 && hue <= 165.0 && maximum > 0.25) {
        return 3;
    }

    return 0;
}

static void ScanSceneLandmarks() {
    if (!g_frameReady || !g_previewBits || g_width <= 0 || g_height <= 0) {
        return;
    }

    const ULONGLONG started = GetTickCount64();
    const int columns = (g_width + SCENE_SCAN_STEP - 1) / SCENE_SCAN_STEP;
    const int rows = (g_height + SCENE_SCAN_STEP - 1) / SCENE_SCAN_STEP;

    if (columns <= 0 || rows <= 0) {
        return;
    }

    const size_t cellCount = static_cast<size_t>(columns) * rows;
    std::vector<uint8_t> labels(cellCount, 0);
    std::vector<uint8_t> visited(cellCount, 0);

    for (int gy = 0; gy < rows; ++gy) {
        const int py = std::min(g_height - 1, gy * SCENE_SCAN_STEP + SCENE_SCAN_STEP / 2);
        for (int gx = 0; gx < columns; ++gx) {
            const int px = std::min(g_width - 1, gx * SCENE_SCAN_STEP + SCENE_SCAN_STEP / 2);
            labels[static_cast<size_t>(gy) * columns + gx] = ClassifyScenePixel(px, py);
        }
    }

    std::vector<int> pending;
    pending.reserve(2048);

    std::vector<LandmarkBox> found;
    found.reserve(32);

    const int minimumArea[4] = { 0, 3, 7, 10 };
    const int maximumArea = static_cast<int>(cellCount * 0.35);

    for (int gy = 0; gy < rows; ++gy) {
        for (int gx = 0; gx < columns; ++gx) {
            const size_t seed = static_cast<size_t>(gy) * columns + gx;
            const uint8_t kind = labels[seed];

            if (kind == 0 || visited[seed]) {
                continue;
            }

            pending.clear();
            pending.push_back(static_cast<int>(seed));
            visited[seed] = 1;

            int area = 0;
            int minX = gx;
            int minY = gy;
            int maxX = gx;
            int maxY = gy;

            while (!pending.empty()) {
                const int current = pending.back();
                pending.pop_back();

                const int cx = current % columns;
                const int cy = current / columns;

                ++area;
                minX = std::min(minX, cx);
                minY = std::min(minY, cy);
                maxX = std::max(maxX, cx);
                maxY = std::max(maxY, cy);

                const int neighbors[4] = {
                    cx > 0 ? current - 1 : -1,
                    cx + 1 < columns ? current + 1 : -1,
                    cy > 0 ? current - columns : -1,
                    cy + 1 < rows ? current + columns : -1
                };

                for (int next : neighbors) {
                    if (next < 0) {
                        continue;
                    }

                    const size_t nextIndex = static_cast<size_t>(next);
                    if (!visited[nextIndex] && labels[nextIndex] == kind) {
                        visited[nextIndex] = 1;
                        pending.push_back(next);
                    }
                }
            }

            if (area < minimumArea[kind] || area > maximumArea) {
                continue;
            }

            LandmarkBox box{};
            box.left = minX * SCENE_SCAN_STEP;
            box.top = minY * SCENE_SCAN_STEP;
            box.right = std::min(g_width, (maxX + 1) * SCENE_SCAN_STEP);
            box.bottom = std::min(g_height, (maxY + 1) * SCENE_SCAN_STEP);
            box.kind = kind;
            box.area = area;
            found.push_back(box);
        }
    }

    // Keep only a few largest regions per color to avoid clutter from HUD pixels.
    std::stable_sort(found.begin(), found.end(),
        [](const LandmarkBox& a, const LandmarkBox& b) {
            if (a.kind != b.kind) {
                return a.kind < b.kind;
            }
            return a.area > b.area;
        });

    g_landmarks.clear();
    int kept[4] = { 0, 0, 0, 0 };

    for (const auto& box : found) {
        if (box.kind < 1 || box.kind > 3 || kept[box.kind] >= 6) {
            continue;
        }

        g_landmarks.push_back(box);
        ++kept[box.kind];
    }

    g_sceneScanMs = static_cast<DWORD>(GetTickCount64() - started);
    g_lastSceneScan = GetTickCount64();

    if (!g_tracking) {
        wchar_t status[256]{};
        swprintf_s(
            status,
            L"Auto scene scan | yellow: %d | blue: %d | green: %d | %lu ms | F1: boxes",
            kept[1], kept[2], kept[3], static_cast<unsigned long>(g_sceneScanMs)
        );
        SetStatus(status);
    }
}

static PreviewRect GetPreviewRect(HWND hwnd) {
    RECT client{};
    GetClientRect(hwnd, &client);

    PreviewRect area{
        18,
        68,
        client.right - 18,
        client.bottom - 18
    };

    if (g_width <= 0 || g_height <= 0) {
        return area;
    }

    const int boxW = area.right - area.left;
    const int boxH = area.bottom - area.top;

    const double scale = std::min(
        static_cast<double>(boxW) / g_width,
        static_cast<double>(boxH) / g_height
    );

    const int drawW = static_cast<int>(g_width * scale);
    const int drawH = static_cast<int>(g_height * scale);

    const int x = area.left + (boxW - drawW) / 2;
    const int y = area.top + (boxH - drawH) / 2;

    return {
        x,
        y,
        x + drawW,
        y + drawH
    };
}

static bool ClientToImage(
    HWND hwnd,
    int clientX,
    int clientY,
    int& imageX,
    int& imageY
) {
    if (
        !g_frameReady ||
        g_width <= 0 ||
        g_height <= 0
    ) {
        return false;
    }

    const PreviewRect rect = GetPreviewRect(hwnd);

    if (
        clientX < rect.left ||
        clientX >= rect.right ||
        clientY < rect.top ||
        clientY >= rect.bottom
    ) {
        return false;
    }

    const double scaleX =
        static_cast<double>(g_width) /
        (rect.right - rect.left);

    const double scaleY =
        static_cast<double>(g_height) /
        (rect.bottom - rect.top);

    imageX = static_cast<int>(
        (clientX - rect.left) * scaleX
    );

    imageY = static_cast<int>(
        (clientY - rect.top) * scaleY
    );

    imageX = std::clamp(imageX, 0, g_width - 1);
    imageY = std::clamp(imageY, 0, g_height - 1);

    return true;
}

static void ImageToClient(
    HWND hwnd,
    int imageX,
    int imageY,
    int& clientX,
    int& clientY
) {
    const PreviewRect rect = GetPreviewRect(hwnd);

    const double scaleX =
        static_cast<double>(rect.right - rect.left) /
        g_width;

    const double scaleY =
        static_cast<double>(rect.bottom - rect.top) /
        g_height;

    clientX = rect.left + static_cast<int>(imageX * scaleX);
    clientY = rect.top + static_cast<int>(imageY * scaleY);
}

static void PollCapture(HWND window) {
    if (!g_captureStarted || !g_framePool) {
        if (!g_target || !IsWindow(g_target)) {
            HWND found = FindRobloxWindow();

            if (found) {
                StartCapture(found);
            }
            else {
                SetStatus(L"Roblox not found. Open the game.");
            }
        }

        return;
    }

    try {
        auto frame = g_framePool.TryGetNextFrame();

        if (!frame) {
            return;
        }

        auto size = frame.ContentSize();

        if (size.Width <= 0 || size.Height <= 0) {
            return;
        }

        auto access =
            frame.Surface().as<
                ::Windows::Graphics::DirectX::Direct3D11::
                IDirect3DDxgiInterfaceAccess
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
            !EnsureStagingTexture(desc) ||
            !EnsurePreviewBitmap(
                static_cast<int>(desc.Width),
                static_cast<int>(desc.Height)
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

        if (FAILED(hr)) {
            return;
        }

        auto* dst =
            static_cast<unsigned char*>(g_previewBits);

        auto* src =
            static_cast<unsigned char*>(mapped.pData);

        const size_t rowBytes =
            static_cast<size_t>(desc.Width) * 4;

        for (UINT y = 0; y < desc.Height; ++y) {
            std::memcpy(
                dst + static_cast<size_t>(y) * rowBytes,
                src + static_cast<size_t>(y) * mapped.RowPitch,
                rowBytes
            );
        }

        g_d3dContext->Unmap(g_staging, 0);

        g_frameReady = true;

        if (GetTickCount64() - g_lastSceneScan >= 150) {
            ScanSceneLandmarks();
        }

        if (GetTickCount64() - g_lastPlayerScan >= PLAYER_SCAN_INTERVAL_MS) {
            ScanPlayerCandidate();
        }

        if (g_tracking && !g_selecting) {
            TrackPlayer();
        }

        if (!g_tracking && !g_selecting) {
            SetStatus(
                L"Automatic scene scan active. F1: landmarks, F2: player candidate, drag: optional manual tracker."
            );
        }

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

static void DrawTrackingOverlay(
    HWND hwnd,
    HDC hdc
) {
    if (!g_frameReady) {
        return;
    }

    if (g_tracking && g_trackValid) {
        int x1 = 0;
        int y1 = 0;
        int x2 = 0;
        int y2 = 0;

        ImageToClient(
            hwnd,
            g_trackX,
            g_trackY,
            x1,
            y1
        );

        ImageToClient(
            hwnd,
            g_trackX + g_templateW,
            g_trackY + g_templateH,
            x2,
            y2
        );

        HPEN pen = CreatePen(
            PS_SOLID,
            3,
            RGB(40, 240, 90)
        );

        HGDIOBJ oldPen = SelectObject(hdc, pen);

        HGDIOBJ oldBrush = SelectObject(
            hdc,
            GetStockObject(HOLLOW_BRUSH)
        );

        Rectangle(hdc, x1, y1, x2, y2);

        SelectObject(hdc, oldBrush);
        SelectObject(hdc, oldPen);

        DeleteObject(pen);

        const int centerX = (x1 + x2) / 2;
        const int centerY = (y1 + y2) / 2;

        HPEN crossPen = CreatePen(
            PS_SOLID,
            2,
            RGB(255, 220, 40)
        );

        oldPen = SelectObject(hdc, crossPen);

        MoveToEx(
            hdc,
            centerX - 10,
            centerY,
            nullptr
        );

        LineTo(
            hdc,
            centerX + 10,
            centerY
        );

        MoveToEx(
            hdc,
            centerX,
            centerY - 10,
            nullptr
        );

        LineTo(
            hdc,
            centerX,
            centerY + 10
        );

        SelectObject(hdc, oldPen);
        DeleteObject(crossPen);
    }

    if (g_selecting) {
        int x1 = 0;
        int y1 = 0;
        int x2 = 0;
        int y2 = 0;

        ImageToClient(
            hwnd,
            g_selectStartX,
            g_selectStartY,
            x1,
            y1
        );

        ImageToClient(
            hwnd,
            g_selectEndX,
            g_selectEndY,
            x2,
            y2
        );

        HPEN pen = CreatePen(
            PS_DASH,
            2,
            RGB(255, 220, 40)
        );

        HGDIOBJ oldPen = SelectObject(hdc, pen);

        HGDIOBJ oldBrush = SelectObject(
            hdc,
            GetStockObject(HOLLOW_BRUSH)
        );

        Rectangle(hdc, x1, y1, x2, y2);

        SelectObject(hdc, oldBrush);
        SelectObject(hdc, oldPen);

        DeleteObject(pen);
    }
}

static void DrawLandmarkOverlay(HWND hwnd, HDC hdc) {
    if (!g_showLandmarks) {
        return;
    }

    const int colors[4] = {
        RGB(255, 255, 255),
        RGB(255, 215, 40),
        RGB(70, 160, 255),
        RGB(70, 220, 120)
    };

    const wchar_t* labels[4] = {
        L"",
        L"YELLOW",
        L"BLUE",
        L"GREEN"
    };

    const int oldMode = SetBkMode(hdc, TRANSPARENT);

    for (const auto& box : g_landmarks) {
        if (box.kind < 1 || box.kind > 3) {
            continue;
        }

        int x1 = 0, y1 = 0, x2 = 0, y2 = 0;
        ImageToClient(hwnd, box.left, box.top, x1, y1);
        ImageToClient(hwnd, box.right, box.bottom, x2, y2);

        HPEN pen = CreatePen(PS_SOLID, 2, colors[box.kind]);
        HGDIOBJ oldPen = SelectObject(hdc, pen);
        HGDIOBJ oldBrush = SelectObject(hdc, GetStockObject(HOLLOW_BRUSH));

        Rectangle(hdc, x1, y1, x2, y2);

        SelectObject(hdc, oldBrush);
        SelectObject(hdc, oldPen);
        DeleteObject(pen);

        SetTextColor(hdc, colors[box.kind]);
        TextOutW(hdc, x1 + 2, std::max(0, y1 - 16), labels[box.kind],
            static_cast<int>(wcslen(labels[box.kind])));
    }

    SetBkMode(hdc, oldMode);
}

static void DrawPlayerCandidateOverlay(HWND hwnd, HDC hdc) {
    if (!g_showPlayerCandidate ||
        !g_playerCandidate.valid ||
        g_playerCandidateStableFrames < 2 ||
        g_playerCandidate.score < 0.50) {
        return;
    }

    int x1 = 0, y1 = 0, x2 = 0, y2 = 0;
    ImageToClient(hwnd, g_playerCandidate.left, g_playerCandidate.top, x1, y1);
    ImageToClient(hwnd, g_playerCandidate.right, g_playerCandidate.bottom, x2, y2);

    HPEN pen = CreatePen(PS_SOLID, 3, RGB(255, 150, 35));
    HGDIOBJ oldPen = SelectObject(hdc, pen);
    HGDIOBJ oldBrush = SelectObject(hdc, GetStockObject(HOLLOW_BRUSH));

    Rectangle(hdc, x1, y1, x2, y2);

    SelectObject(hdc, oldBrush);
    SelectObject(hdc, oldPen);
    DeleteObject(pen);

    wchar_t label[128]{};
    swprintf_s(label, L"PLAYER CANDIDATE? %.2f", g_playerCandidate.score);

    const int oldMode = SetBkMode(hdc, TRANSPARENT);
    const COLORREF oldColor = SetTextColor(hdc, RGB(255, 170, 70));
    TextOutW(hdc, x1 + 2, std::max(0, y1 - 18), label,
        static_cast<int>(wcslen(label)));
    SetTextColor(hdc, oldColor);
    SetBkMode(hdc, oldMode);
}

static void PaintPreview(
    HWND hwnd,
    HDC hdc
) {
    RECT client{};
    GetClientRect(hwnd, &client);

    RECT area{
        18,
        68,
        client.right - 18,
        client.bottom - 18
    };

    HBRUSH bg = CreateSolidBrush(
        RGB(22, 25, 31)
    );

    FillRect(hdc, &area, bg);

    DeleteObject(bg);

    if (
        g_frameReady &&
        g_previewBitmap &&
        g_width > 0 &&
        g_height > 0
    ) {
        const PreviewRect rect = GetPreviewRect(hwnd);

        HDC mem = CreateCompatibleDC(hdc);

        HBITMAP old =
            static_cast<HBITMAP>(
                SelectObject(mem, g_previewBitmap)
            );

        SetStretchBltMode(hdc, HALFTONE);

        StretchBlt(
            hdc,
            rect.left,
            rect.top,
            rect.right - rect.left,
            rect.bottom - rect.top,
            mem,
            0,
            0,
            g_width,
            g_height,
            SRCCOPY
        );

        SelectObject(mem, old);
        DeleteDC(mem);

        DrawTrackingOverlay(hwnd, hdc);
        DrawLandmarkOverlay(hwnd, hdc);
        DrawPlayerCandidateOverlay(hwnd, hdc);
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
            18,
            18,
            1000,
            28,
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

            if (found) {
                StartCapture(found);
            }
            else {
                SetStatus(L"Roblox not found. Open the game.");
            }
        }

        PollCapture(hwnd);

        return 0;

    case WM_LBUTTONDOWN: {
        int x = 0;
        int y = 0;

        if (
            ClientToImage(
                hwnd,
                MouseX(lp),
                MouseY(lp),
                x,
                y
            )
        ) {
            g_selecting = true;

            g_selectStartX = x;
            g_selectStartY = y;

            g_selectEndX = x;
            g_selectEndY = y;

            SetCapture(hwnd);

            SetStatus(
                L"Drag around the whole character, then release the mouse."
            );

            InvalidateRect(hwnd, nullptr, FALSE);
        }

        return 0;
    }

    case WM_MOUSEMOVE:
        if (g_selecting) {
            int x = 0;
            int y = 0;

            if (
                ClientToImage(
                    hwnd,
                    MouseX(lp),
                    MouseY(lp),
                    x,
                    y
                )
            ) {
                g_selectEndX = x;
                g_selectEndY = y;

                InvalidateRect(hwnd, nullptr, FALSE);
            }
        }

        return 0;

    case WM_LBUTTONUP:
        if (g_selecting) {
            int x = 0;
            int y = 0;

            if (
                ClientToImage(
                    hwnd,
                    MouseX(lp),
                    MouseY(lp),
                    x,
                    y
                )
            ) {
                g_selectEndX = x;
                g_selectEndY = y;
            }

            g_selecting = false;

            ReleaseCapture();

            if (
                CreateTemplate(
                    g_selectStartX,
                    g_selectStartY,
                    g_selectEndX,
                    g_selectEndY
                )
            ) {
                SetStatus(
                    L"Player selected. Tracking started."
                );
            }

            InvalidateRect(hwnd, nullptr, FALSE);
        }

        return 0;

    case WM_KEYDOWN:
        if (wp == VK_F2) {
            g_showPlayerCandidate = !g_showPlayerCandidate;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }

        if (wp == VK_F1) {
            g_showLandmarks = !g_showLandmarks;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }

        if (wp == VK_ESCAPE) {
            ClearTracking();

            SetStatus(
                L"Tracking stopped. Drag around the character to select again."
            );

            InvalidateRect(hwnd, nullptr, FALSE);
        }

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
        catch (...) {
        }

        PostQuitMessage(0);
        return 0;
    }

    return DefWindowProcW(
        hwnd,
        msg,
        wp,
        lp
    );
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
    wc.lpszClassName = L"USoulVisionStage4";

    wc.hCursor = LoadCursorW(
        nullptr,
        MAKEINTRESOURCEW(32512)
    );

    wc.hbrBackground =
        reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);

    if (!RegisterClassW(&wc)) {
        winrt::uninit_apartment();
        return 1;
    }

    HWND hwnd = CreateWindowW(
        L"USoulVisionStage4",
        L"USoul Vision - Stage 4 Automatic Landmark Vision",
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

    return static_cast<int>(msg.wParam);
}
