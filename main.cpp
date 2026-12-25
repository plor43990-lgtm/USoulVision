#define UNICODE
#define _UNICODE
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <string>
#include <vector>
#include <algorithm>

static HWND g_status = nullptr;
static HWND g_game = nullptr;
static HBITMAP g_bitmap = nullptr;
static HDC g_memDC = nullptr;
static int g_frameW = 0;
static int g_frameH = 0;
static bool g_captureOk = false;

static void ReleaseFrame() {
    if (g_memDC) {
        if (g_bitmap) DeleteObject(g_bitmap);
        DeleteDC(g_memDC);
    }
    g_memDC = nullptr;
    g_bitmap = nullptr;
    g_frameW = g_frameH = 0;
}

BOOL CALLBACK FindRobloxWindow(HWND hwnd, LPARAM data) {
    if (!IsWindowVisible(hwnd) || GetWindow(hwnd, GW_OWNER) != nullptr) return TRUE;
    wchar_t title[512]{};
    GetWindowTextW(hwnd, title, 512);
    std::wstring name(title);
    if (name.find(L"Roblox") != std::wstring::npos) {
        *reinterpret_cast<HWND*>(data) = hwnd;
        return FALSE;
    }
    return TRUE;
}

static HWND FindRoblox() {
    HWND found = nullptr;
    EnumWindows(FindRobloxWindow, reinterpret_cast<LPARAM>(&found));
    return found;
}

static bool CaptureRoblox() {
    if (!g_game || !IsWindow(g_game)) g_game = FindRoblox();
    if (!g_game) {
        g_captureOk = false;
        SetWindowTextW(g_status, L"Roblox window not found. Open Roblox.");
        return false;
    }

    RECT client{};
    if (!GetClientRect(g_game, &client)) return false;
    int w = client.right - client.left;
    int h = client.bottom - client.top;
    if (w < 80 || h < 80) {
        g_captureOk = false;
        SetWindowTextW(g_status, L"Roblox is minimized or its window is too small.");
        return false;
    }

    POINT origin{0, 0};
    ClientToScreen(g_game, &origin);

    HDC screenDC = GetDC(nullptr);
    if (!screenDC) return false;

    if (!g_memDC || w != g_frameW || h != g_frameH) {
        ReleaseFrame();
        g_memDC = CreateCompatibleDC(screenDC);
        g_bitmap = CreateCompatibleBitmap(screenDC, w, h);
        if (!g_memDC || !g_bitmap) {
            ReleaseDC(nullptr, screenDC);
            ReleaseFrame();
            return false;
        }
        SelectObject(g_memDC, g_bitmap);
        g_frameW = w;
        g_frameH = h;
    }

    // Captures the visible client area of the windowed game.
    bool ok = BitBlt(g_memDC, 0, 0, w, h, screenDC, origin.x, origin.y, SRCCOPY | CAPTUREBLT) != FALSE;
    ReleaseDC(nullptr, screenDC);
    g_captureOk = ok;
    if (ok) SetWindowTextW(g_status, L"Roblox detected - live preview (windowed mode).");
    else SetWindowTextW(g_status, L"Could not capture Roblox. Check that it is visible.");
    return ok;
}

static void PaintPreview(HWND hwnd, HDC hdc) {
    RECT rc{};
    GetClientRect(hwnd, &rc);
    RECT preview{20, 92, rc.right - 20, rc.bottom - 20};
    HBRUSH bg = CreateSolidBrush(RGB(24, 27, 33));
    FillRect(hdc, &preview, bg);
    DeleteObject(bg);

    if (g_captureOk && g_memDC && g_frameW > 0 && g_frameH > 0) {
        int boxW = preview.right - preview.left;
        int boxH = preview.bottom - preview.top;
        double scale = std::min((double)boxW / g_frameW, (double)boxH / g_frameH);
        int drawW = (int)(g_frameW * scale);
        int drawH = (int)(g_frameH * scale);
        int x = preview.left + (boxW - drawW) / 2;
        int y = preview.top + (boxH - drawH) / 2;

        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = g_frameW;
        bmi.bmiHeader.biHeight = -g_frameH;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        // Draw the captured bitmap into the preview area.
        HDC temp = CreateCompatibleDC(hdc);
        HBITMAP old = (HBITMAP)SelectObject(temp, g_bitmap);
        SetStretchBltMode(hdc, HALFTONE);
        StretchBlt(hdc, x, y, drawW, drawH, temp, 0, 0, g_frameW, g_frameH, SRCCOPY);
        SelectObject(temp, old);
        DeleteDC(temp);
    } else {
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, RGB(220, 225, 235));
        const wchar_t* msg = L"Waiting for Roblox image...";
        DrawTextW(hdc, msg, -1, &preview, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
}

LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE:
        g_status = CreateWindowW(L"STATIC", L"Searching for Roblox...",
            WS_CHILD | WS_VISIBLE, 20, 18, 650, 28, hwnd, nullptr, nullptr, nullptr);
        SetTimer(hwnd, 1, 100, nullptr);
        CaptureRoblox();
        return 0;

    case WM_TIMER:
        CaptureRoblox();
        InvalidateRect(hwnd, nullptr, FALSE);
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
        ReleaseFrame();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = WindowProc;
    wc.hInstance = instance;
    wc.lpszClassName = L"USoulVisionStage1";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    RegisterClassW(&wc);

    HWND hwnd = CreateWindowW(L"USoulVisionStage1", L"USoul Vision - Stage 1",
        WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 1000, 700,
        nullptr, nullptr, instance, nullptr);
    if (!hwnd) return 1;

    ShowWindow(hwnd, show);
    UpdateWindow(hwnd);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return (int)msg.wParam;
}
