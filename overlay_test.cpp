// 悬浮窗外观自测：只建悬浮窗（不建 WebView2、不抢单实例锁、不碰鼠标），
// 依次展示「未运行(灰球)」→「运行中(绿球)」各 3 秒，方便外部截图核对样式。
// 编译：g++ -o overlay_test.exe overlay_test.cpp -I. -std=c++14 -O0 -DWinMain=FeigeWinMain_unused ...
#include "webui_main.cpp"

#include <cstdio>

int WINAPI FeigeWinMain_unused(HINSTANCE, HINSTANCE, LPSTR, int);   // 占位，避免重复定义

int main() {
    setbuf(stdout, NULL);
    InitializeCriticalSection(&g_taskCs);
    timeBeginPeriod(1);

    // 放屏幕右上角，和真实默认位置一致
    g_ovDpi = (int)SystemDpiNow();
    LoadOverlayCfg();
    g_ovX = -1; g_ovY = -1;          // 强制用默认位置，别被本机 config 影响
    g_overlayOn = true;
    CreateOverlay();
    if (!g_overlay) { printf("NO_OVERLAY\n"); return 1; }

    g_running = false;
    ShowOverlay(true);
    printf("SHOWN idle at %d,%d size %dx%d\n", g_ovX, g_ovY, OvW(), OvH());

    // 处理 3 秒消息（保持窗口能响应 WM_PAINT / WM_OV_REFRESH）
    DWORD t0 = GetTickCount();
    MSG msg;
    while (GetTickCount() - t0 < 3000) {
        while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessage(&msg); }
        Sleep(20);
    }

    g_running = true;                 // 切成「运行中」→ 小球应变绿
    RefreshOverlay();
    printf("STATE running\n");
    t0 = GetTickCount();
    while (GetTickCount() - t0 < 3000) {
        while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessage(&msg); }
        Sleep(20);
    }

    DestroyWindow(g_overlay);
    timeEndPeriod(1);
    printf("DONE\n");
    return 0;
}
