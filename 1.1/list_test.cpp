// 连点列表悬浮窗渲染自测：塞入「鼠标左键 / B / 定点任务」，显示 6 秒供 PrintWindow 截图。
// 纯窗口测试：不建 WebView2、不抢单实例锁、不碰鼠标。
#include "webui_main.cpp"
#include <cstdio>

int WINAPI FeigeWinMain_unused(HINSTANCE, HINSTANCE, LPSTR, int);

int main() {
    setbuf(stdout, NULL);
    InitializeCriticalSection(&g_taskCs);
    timeBeginPeriod(1);

    g_ovDpi = (int)SystemDpiNow();
    CreateOverlay();
    if (!g_listOv) { printf("NO_LIST_OVERLAY\n"); return 1; }

    // 模拟前端同步过来的任务（disp 就是浏览器里显示的按键名）
    Task a; a.vk = 1;  a.itv = 1; a.cnt = 1; a.disp = L"鼠标左键";
    Task b; b.vk = 66; b.itv = 1; b.cnt = 1; a.fixed = 0; b.disp = L"B";
    Task c; c.vk = 2;  c.itv = 50; c.cnt = 3; c.fixed = 1; c.fx = 880; c.fy = 440; c.disp = L"鼠标右键";
    LockTasks(); g_tasks = { a, b, c }; UnlockTasks();

    g_listOn = true; g_overlayOn = true;
    ApplyOverlayWindows();
    printf("LIST SHOWN at %d,%d size %dx%d\n", g_ov2X, g_ov2Y, OvLW(), OvLH());

    DWORD t0 = GetTickCount();
    MSG msg;
    while (GetTickCount() - t0 < 6000) {
        while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessage(&msg); }
        Sleep(20);
    }
    timeEndPeriod(1);
    printf("DONE\n");
    return 0;
}
