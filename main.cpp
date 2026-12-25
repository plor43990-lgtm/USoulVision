
#define UNICODE
#define _UNICODE
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <string>

static HWND statusLabel = nullptr;

BOOL CALLBACK FindRoblox(HWND hwnd, LPARAM data) {
    if (!IsWindowVisible(hwnd)) return TRUE;

    wchar_t title[512]{};
    GetWindowTextW(hwnd, title, 512);

    if (std::wstring(title).find(L"Roblox") != std::wstring::npos) {
        *reinterpret_cast<HWND*>(data) = hwnd;
        return FALSE;
    }
    return TRUE;
}

void Refresh() {
    HWND game = nullptr;
    EnumWindows(FindRoblox, reinterpret_cast<LPARAM>(&game));

    if (game) {
        SetWindowTextW(statusLabel, L"Roblox detected!");
    } else {
        SetWindowTextW(statusLabel, L"Roblox not found. Open the game.");
    }
}

LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE:
        statusLabel = CreateWindowW(
            L"STATIC", L"Checking...",
            WS_CHILD | WS_VISIBLE,
            20, 25, 400, 40,
            hwnd, nullptr, nullptr, nullptr
        );

        CreateWindowW(
            L"BUTTON", L"Refresh",
            WS_CHILD | WS_VISIBLE,
            20, 90, 120, 35,
            hwnd, (HMENU)1001, nullptr, nullptr
        );

        Refresh();
        return 0;

    case WM_COMMAND:
        if (LOWORD(wp) == 1001) Refresh();
        return 0;

    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = WindowProc;
    wc.hInstance = instance;
    wc.lpszClassName = L"USoulVision";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);

    RegisterClassW(&wc);

    HWND hwnd = CreateWindowW(
        L"USoulVision", L"USoul Vision",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT,
        480, 200,
        nullptr, nullptr, instance, nullptr
    );

    if (!hwnd) return 1;

    ShowWindow(hwnd, show);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    return 0;
}
