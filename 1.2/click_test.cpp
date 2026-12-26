// 连点引擎端到端自测：直接包含真实源码，跑 ParsePayload -> StartEngine -> WorkerThread -> SendKeyPress
// 全链路，并用低级键盘钩子统计真实发出的按键数。
// 纯控制台：不创建窗口、不动鼠标、不抢焦点。
#include "webui_main.cpp"
#include <cstdio>

static volatile LONG g_down = 0;
static volatile LONG g_up = 0;
static HHOOK g_hook = NULL;
static int fails = 0;

static void check(bool ok, const char *what) {
    printf("%s  %s\n", ok ? "[OK]  " : "[FAIL]", what);
    if (!ok) fails++;
}

static LRESULT CALLBACK KbProc(int nCode, WPARAM w, LPARAM l) {
    if (nCode == HC_ACTION) {
        KBDLLHOOKSTRUCT *kb = (KBDLLHOOKSTRUCT *)l;
        if (kb->vkCode == 0x7C) {   // F13
            if (w == WM_KEYDOWN || w == WM_SYSKEYDOWN) InterlockedIncrement(&g_down);
            if (w == WM_KEYUP || w == WM_SYSKEYUP)     InterlockedIncrement(&g_up);
        }
    }
    return CallNextHookEx(NULL, nCode, w, l);
}

static void pumpFor(DWORD ms) {
    MSG msg; DWORD t0 = GetTickCount();
    while (GetTickCount() - t0 < ms) {
        while (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessage(&msg); }
        Sleep(5);
    }
}

int main() {
    setbuf(stdout, NULL);
    timeBeginPeriod(1);          // 与正式程序一致，保证间隔测量准确
    InitializeCriticalSection(&g_taskCs);

    g_hook = SetWindowsHookExW(WH_KEYBOARD_LL, KbProc, NULL, 0);
    printf("键盘钩子 = %s\n", g_hook ? "已安装" : "安装失败");
    pumpFor(300);

    // 与前端 buildPayload() 完全一致的格式：';' 分隔条目，TASK|key|name|vk|ctrl|alt|shift|itv|cnt
    ParsePayload(
        "HOTKEY|121|0|0|0|1|F10;"
        "TASK|F13|\xE6\xB5\x8B\xE8\xAF\x95|124|0|0|0|100|1;");

    printf("解析出任务数 = %d\n", (int)g_tasks.size());
    check(!g_tasks.empty(), "payload 能解析出任务");
    if (g_tasks.empty()) { printf("\n=== 有失败 === (fails=1)\n"); return 1; }

    printf("\n启动引擎，跑 1.5 秒（间隔 100ms、循环执行）...\n");
    StartEngine();
    pumpFor(1500);
    LONG during = g_down;
    printf("运行期间发出 F13 = %ld 次\n", during);
    check(during >= 5, "连点引擎确实在持续发按键");

    // 「暂停」走的就是 setRunning 绑定里那条判断。
    // 前端发的是数字 0，webview.h 回传的是 "[0]"，以前用 firstArg 取引号内容会取到空串，
    // 结果暂停根本没传到 C++ —— 这里就是防它回归。
    bool stop = ArgsMeanStop("[0]");
    printf("暂停指令 ArgsMeanStop(\"[0]\") = %d\n", (int)stop);
    check(stop, "「[0]」能被识别成暂停指令");
    check(!ArgsMeanStop("[]"), "空参数不会被误判成暂停");
    if (stop) g_running = false;

    LONG before = g_down;
    pumpFor(1200);
    LONG after = g_down - before;
    printf("暂停后 1.2 秒内又发出 = %ld 次\n", after);
    check(after == 0, "暂停后引擎真的停了（修复前这里会继续发）");

    check(!g_running, "g_running 已归位");

    UnhookWindowsHookEx(g_hook);
    printf("\n%s (fails=%d)\n", fails == 0 ? "=== 连点引擎验证通过 ===" : "=== 有问题 ===", fails);
    return fails;
}
