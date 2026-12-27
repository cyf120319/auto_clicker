// 飞哥·超级连点器 — 正式版 1.2（WebView2 宿主）
// 需要 Vista+ 的进程名查询接口（QueryFullProcessImageNameW）→ 先把 WINVER 抬上去
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#ifndef WINVER
#define WINVER 0x0600
#endif
// 界面：app_ui.html (嵌入为 RCDATA 资源 IDR_HTML)
// 核心：按键捕获(等松开+去抖动+支持Alt)、连点(SendInput)、配置(configs\*.fcfg)、CPU/内存
#include "webview.h"
#include <windows.h>
#include <commdlg.h>   // GetSaveFileNameW（「另存为」对话框）
#include <tlhelp32.h>  // 清理卡死的残留实例
#include <dwmapi.h>
#include <mmsystem.h>
#include <winhttp.h>   // 感谢名单：从 GitHub 拉取
#include <psapi.h>     // GetProcessMemoryInfo / EnumProcesses / EmptyWorkingSet（内存优化）
#include <shellapi.h>  // ShellExecuteExW（PCL2 式提权命令行内存优化）
#include <ctime>
#include <string>
#include <vector>
#include <thread>
#include <atomic>
#include <algorithm>
#include <sstream>
#include <cstring>   // memcpy

#define IDR_HTML 100

using namespace webview;

static webview::webview *g_w = nullptr;
static HWND g_hwnd = nullptr;

#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif
#ifndef DWMWCP_ROUND
#define DWMWCP_ROUND 2
#endif

// ---------------- 工具 ----------------
static std::wstring Utf8ToW(const std::string &s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(n, 0); MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
    if (!w.empty()) w.pop_back(); return w;
}
static std::string WToUtf8(const std::wstring &w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string s(n, 0); WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &s[0], n, nullptr, nullptr);
    if (!s.empty()) s.pop_back(); return s;
}
static std::string firstArg(const std::string &args) {
    size_t a = args.find('"'); if (a == std::string::npos) return "";
    size_t b = args.find('"', a + 1); if (b == std::string::npos) return args.substr(a + 1);
    return args.substr(a + 1, b - a - 1);
}
static std::vector<std::string> extractStrings(const std::string &args) {
    std::vector<std::string> out; size_t i = 0;
    while ((i = args.find('"', i)) != std::string::npos) {
        size_t j = args.find('"', i + 1); if (j == std::string::npos) break;
        out.push_back(args.substr(i + 1, j - i - 1)); i = j + 1;
    }
    return out;
}
// 解析 webview 传入的 JSON 数组参数（args 形如 ["方案名","{...内容...}"]）。
// 用「数引号」的 extractStrings 会把参数内部的引号（如方案 JSON 内容）切碎，
// 导致 saveConfig 永远写不出正确的 .fcfg。这里做真正的 JSON 解析并反转义 " \ \n \uXXXX。
static std::vector<std::string> parseJsonArgs(const std::string &args) {
    std::vector<std::string> out; size_t i = 0, n = args.size();
    auto skip = [&](){ while (i < n && (args[i]==' '||args[i]=='\t'||args[i]=='\n'||args[i]=='\r')) i++; };
    auto readStr = [&]() -> std::string {
        i++; std::string r;
        while (i < n) {
            char c = args[i++];
            if (c == '\\') {
                if (i >= n) break; char e = args[i++];
                switch (e) {
                    case '"': r += '"'; break;  case '\\': r += '\\'; break; case '/': r += '/'; break;
                    case 'b': r += '\b'; break; case 'f': r += '\f'; break; case 'n': r += '\n'; break;
                    case 'r': r += '\r'; break; case 't': r += '\t'; break;
                    case 'u': {
                        if (i + 4 <= n) {
                            unsigned int cp = 0;
                            for (int k=0;k<4;k++){ char h=args[i++]; cp<<=4;
                                if(h>='0'&&h<='9') cp|=h-'0';
                                else if(h>='a'&&h<='f') cp|=h-'a'+10;
                                else if(h>='A'&&h<='F') cp|=h-'A'+10; }
                            if (cp < 0x80) r += (char)cp;
                            else if (cp < 0x800){ r += (char)(0xC0|(cp>>6)); r += (char)(0x80|(cp&0x3F)); }
                            else { r += (char)(0xE0|(cp>>12)); r += (char)(0x80|((cp>>6)&0x3F)); r += (char)(0x80|(cp&0x3F)); }
                        }
                        break;
                    }
                    default: r += e; break;
                }
            } else if (c == '"') return r;
            else r += c;
        }
        return r;
    };
    auto readRaw = [&]() -> std::string {
        size_t st = i;
        while (i < n && args[i]!=',' && args[i]!=']' && args[i]!='}' && args[i]!=' ' && args[i]!='\t' && args[i]!='\n') i++;
        return args.substr(st, i - st);
    };
    skip(); if (i < n && args[i]=='[') i++; skip();
    while (i < n && args[i] != ']') {
        skip(); if (i >= n) break;
        if (args[i] == '"') out.push_back(readStr());
        else if (args[i]=='{' || args[i]=='[') {
            int depth=0; size_t st=i;
            while (i < n) { char c=args[i];
                if(c=='{'||c=='['){ depth++; i++; }   // 必须前进 i，否则嵌套数组会死循环挂死 UI 线程
                else if(c=='}'||c==']'){ depth--; i++; if(depth==0) break; continue; }
                else if(c=='"'){ i++; while(i<n){ char d=args[i++]; if(d=='\\'){ if(i<n) i++; } else if(d=='"') break; } }
                else i++; }
            out.push_back(args.substr(st, i - st));
        } else out.push_back(readRaw());
        skip(); if (i < n && args[i]==',') i++; skip();
    }
    return out;
}

static std::string stripQuotes(std::string s) {
    s.erase(std::remove(s.begin(), s.end(), '"'), s.end());
    return s;
}

// 判断「停止连点」的参数：前端发的是数字 0，webview.h 给回来的是 JSON 数组原文，
// 形如 "[0]"（数字不带引号）—— 所以不能只从引号里取内容，那样永远取到空字符串，
// 「暂停」就根本没传到 C++（表现：点了暂停/切了方案，连点还在跑）。
static bool ArgsMeanStop(const std::string &args) {
    return args.find('0') != std::string::npos;
}

// 取「第一个参数」原文：同时兼容 ["abc"]（字符串）和 [1] / [true]（标量，没有引号）。
// 只从引号里取内容的话，标量参数会永远取到空串。
static std::string ArgToken(const std::string &args) {
    std::string o;
    for (char c : args) {
        if (c == '[' || c == ']' || c == '"' || c == ' ' || c == '\n' || c == '\r' || c == '\t') continue;
        o += c;
    }
    size_t c = o.find(',');
    return (c == std::string::npos) ? o : o.substr(0, c);
}
static bool ArgIsOn(const std::string &args) {
    std::string t = ArgToken(args);
    return t == "1" || t == "true" || t == "on";
}

// 同步绑定的返回值会被 webview.h 直接拼进 JS：
//   window._rpc[seq].resolve(<返回值>);
// 所以返回的字符串必须是合法的 JS 字面量（整体加引号并转义），
// 否则 "12.3,4567" 会被当成逗号表达式、"方案1,方案2" 会直接语法错误。
static std::string JsStr(const std::string &s) {
    std::string o = "\"";
    for (size_t i = 0; i < s.size(); i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
            case '"':  o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n";  break;
            case '\r': o += "\\r";  break;
            case '\t': o += "\\t";  break;
            default:
                if (c < 0x20) { char b[8]; snprintf(b, sizeof(b), "\\u%04x", c); o += b; }
                else o += (char)c;
        }
    }
    o += "\"";
    return o;
}

// ---------------- 按键名 ----------------
static bool IsModifier(WORD v) {
    return v == VK_CONTROL || v == VK_MENU || v == VK_SHIFT ||
           v == VK_LCONTROL || v == VK_RCONTROL || v == VK_LMENU || v == VK_RMENU ||
           v == VK_LSHIFT || v == VK_RSHIFT;
}
static WORD NormalizeMod(WORD v) {
    if (v == VK_LCONTROL || v == VK_RCONTROL) return VK_CONTROL;
    if (v == VK_LMENU || v == VK_RMENU) return VK_MENU;
    if (v == VK_LSHIFT || v == VK_RSHIFT) return VK_SHIFT;
    return v;
}
static std::wstring GetKeyName(WORD vk) {
    switch (vk) {
        case VK_LBUTTON: return L"鼠标左键"; case VK_RBUTTON: return L"鼠标右键";
        case VK_MBUTTON: return L"鼠标中键"; case VK_XBUTTON1: return L"鼠标键4";
        case VK_XBUTTON2: return L"鼠标键5";
        case VK_CONTROL: case VK_LCONTROL: return L"Ctrl";
        case VK_RCONTROL: return L"右Ctrl";
        case VK_MENU: case VK_LMENU: return L"Alt";
        case VK_RMENU: return L"右Alt";
        case VK_SHIFT: case VK_LSHIFT: return L"Shift";
        case VK_RSHIFT: return L"右Shift";
    }
    LONG sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    WCHAR buf[128] = {0};
    if (GetKeyNameTextW(sc << 16, buf, 128) && buf[0]) return buf;
    WCHAR b[16]; swprintf(b, L"键%d", vk); return b;
}

// ---------------- 全局状态 ----------------
static volatile bool g_capturing = false;
static volatile bool g_running = false;
static bool g_loop = true;
static int g_loopCount = 1;          // 关闭循环执行后，整份任务列表重复运行的轮数
static HANDLE g_workerThread = NULL;

static int g_hotkeyVk = VK_F8, g_hotkeyCtrl = 0, g_hotkeyAlt = 0, g_hotkeyShift = 0;
static std::wstring g_hotkeyName = L"F8";   // 悬浮窗上显示的热键名

// 由 vk + 修饰键拼出和界面一致的热键显示名
static std::wstring BuildHotkeyName() {
    std::wstring s;
    if (g_hotkeyCtrl)  s += L"Ctrl+";
    if (g_hotkeyAlt)   s += L"Alt+";
    if (g_hotkeyShift) s += L"Shift+";
    s += GetKeyName((WORD)g_hotkeyVk);
    return s;
}

// 悬浮窗相关（定义在后面，这里先声明，ParseSegment 里要用来刷新显示）
static void RefreshOverlay();
static void UpdateMarkers();   // 定点标记刷新（定义在绘制小节）

struct Task { int vk = 0, ctrl = 0, alt = 0, shift = 0, itv = 100, cnt = 1, hold = 10;
              int fixed = 0, fx = 0, fy = 0; int back = 0;   // fixed=1→定点点击；back=1→点完把鼠标移回原位；hold=按住时长ms
              std::wstring disp; };               // 按键显示名（前端传来的），列表悬浮窗直接用它画，避免乱码
static std::vector<Task> g_tasks;   // 由 g_taskCs 保护：UI 线程写入、工作线程读取
static CRITICAL_SECTION g_taskCs;
static void LockTasks()   { EnterCriticalSection(&g_taskCs); }
static void UnlockTasks() { LeaveCriticalSection(&g_taskCs); }
static bool HasTasks()   { LockTasks(); bool e = !g_tasks.empty(); UnlockTasks(); return e; }

// ---------------- 按键发送 ----------------
static void SendKeyPress(WORD vk, bool ctrl, bool alt, bool shift, int hold = 10) {
    std::vector<INPUT> dn, up;
    auto addKD = [&](WORD v, DWORD f) { INPUT ip = {0}; ip.type = INPUT_KEYBOARD; ip.ki.wVk = v; ip.ki.dwFlags = f; dn.push_back(ip); };
    auto addKU = [&](WORD v, DWORD f) { INPUT ip = {0}; ip.type = INPUT_KEYBOARD; ip.ki.wVk = v; ip.ki.dwFlags = f; up.push_back(ip); };
    auto addMD = [&](DWORD f) { INPUT ip = {0}; ip.type = INPUT_MOUSE; ip.mi.dwFlags = f; dn.push_back(ip); };
    auto addMU = [&](DWORD f) { INPUT ip = {0}; ip.type = INPUT_MOUSE; ip.mi.dwFlags = f; up.push_back(ip); };
    bool mouse = (vk == VK_LBUTTON || vk == VK_RBUTTON || vk == VK_MBUTTON || vk == VK_XBUTTON1 || vk == VK_XBUTTON2);
    if (ctrl) addKD(VK_CONTROL, 0);
    if (alt)  addKD(VK_MENU, 0);
    if (shift) addKD(VK_SHIFT, 0);
    if (mouse) {
        DWORD d = (vk == VK_LBUTTON) ? MOUSEEVENTF_LEFTDOWN : (vk == VK_RBUTTON) ? MOUSEEVENTF_RIGHTDOWN :
                  (vk == VK_MBUTTON) ? MOUSEEVENTF_MIDDLEDOWN : (vk == VK_XBUTTON1) ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XDOWN;
        DWORD u = (vk == VK_LBUTTON) ? MOUSEEVENTF_LEFTUP : (vk == VK_RBUTTON) ? MOUSEEVENTF_RIGHTUP :
                  (vk == VK_MBUTTON) ? MOUSEEVENTF_MIDDLEUP : (vk == VK_XBUTTON1) ? MOUSEEVENTF_XUP : MOUSEEVENTF_XUP;
        addMD(d); addMU(u);
    } else {
        addKD(vk, 0); addKU(vk, KEYEVENTF_KEYUP);
    }
    if (shift) addKU(VK_SHIFT, KEYEVENTF_KEYUP);
    if (alt)  addKU(VK_MENU, KEYEVENTF_KEYUP);
    if (ctrl) addKU(VK_CONTROL, KEYEVENTF_KEYUP);
    if (hold > 0) {
        SendInput((UINT)dn.size(), dn.data(), sizeof(INPUT));
        if (hold > 1) Sleep(hold);          // 按住 hold ms 再松开
        SendInput((UINT)up.size(), up.data(), sizeof(INPUT));
    } else {
        dn.insert(dn.end(), up.begin(), up.end());
        SendInput((UINT)dn.size(), dn.data(), sizeof(INPUT));
    }
}

// 后台投递点击事件：直接把鼠标消息发给坐标所在窗口，【不移动物理鼠标】
// 返回 false 表示没找到目标窗口（调用方退回移动鼠标的 SendMouseClickAt）
// 后台投递：把 WM_MOUSEMOVE / 按下 / 抬起 依次发给坐标处的窗口，不移动物理鼠标。
// 只发「最深的子窗口」是不够的：很多程序（尤其是游戏）只处理顶层窗口的消息，
// 所以这里从最深子窗口一路往父窗口发，直到顶层，命中概率最大。
static bool SendClickPostMsg(WORD vk, int fx, int fy) {
    POINT pt = { fx, fy };
    HWND hit = WindowFromPoint(pt);
    if (!hit) return false;
    HWND root = GetAncestor(hit, GA_ROOT);
    if (!root) root = hit;

    // 先下钻到被点中的最深子窗口
    HWND deepest = hit;
    for (int i = 0; i < 8; i++) {
        POINT p2 = pt; ScreenToClient(deepest, &p2);
        HWND c = ChildWindowFromPoint(deepest, p2);
        if (!c || c == deepest) break;
        deepest = c;
    }

    UINT dn, up; WPARAM wdn;
    switch (vk) {
        case VK_RBUTTON: dn = WM_RBUTTONDOWN; up = WM_RBUTTONUP; wdn = MK_RBUTTON; break;
        case VK_MBUTTON: dn = WM_MBUTTONDOWN; up = WM_MBUTTONUP; wdn = MK_MBUTTON; break;
        default:         dn = WM_LBUTTONDOWN; up = WM_LBUTTONUP; wdn = MK_LBUTTON; break;
    }

    // 收集「最深子窗口 → … → 顶层」整条链，逐个投递
    HWND chain[10]; int n = 0;
    HWND cur = deepest;
    while (cur && n < 10) { chain[n++] = cur; if (cur == root) break; cur = GetParent(cur); }
    if (n == 0 || chain[n - 1] != root) { if (n < 10) chain[n++] = root; }

    for (int i = 0; i < n; i++) {
        HWND w = chain[i];
        POINT cp = pt; ScreenToClient(w, &cp);
        LPARAM lp = MAKELPARAM(cp.x, cp.y);
        PostMessageW(w, WM_MOUSEMOVE, 0, lp);
        PostMessageW(w, dn, wdn, lp);
        PostMessageW(w, up, 0, lp);
    }
    return true;
}

// 诊断：返回坐标处窗口的「类名 / 标题 / 进程名」，界面上直接显示，方便判断后台投递能不能用
static std::string ProbeWindowAt(int fx, int fy) {
    POINT pt = { fx, fy };
    HWND hit = WindowFromPoint(pt);
    if (!hit) return "no-window";
    WCHAR cls[128] = {0}, ttl[256] = {0};
    GetClassNameW(hit, cls, 128);
    GetWindowTextW(hit, ttl, 256);
    DWORD pid = 0; GetWindowThreadProcessId(hit, &pid);
    std::string proc;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (h) {
        WCHAR pn[MAX_PATH] = {0}; DWORD sz = MAX_PATH;
        if (QueryFullProcessImageNameW(h, 0, pn, &sz)) {
            std::wstring w(pn); size_t k = w.find_last_of(L"\\/");
            proc = WToUtf8(k == std::wstring::npos ? w : w.substr(k + 1));
        }
        CloseHandle(h);
    }
    return WToUtf8(cls) + " | " + WToUtf8(ttl[0] ? ttl : L"(无标题)") + " | " + (proc.empty() ? "?" : proc);
}
// 同步把物理光标移到绝对坐标，并补发一条 SendInput 移动事件给游戏/程序。
// 只用 SendInput(MOVE|ABSOLUTE) 时移动是异步入队的：间隔短时下一条 GetCursorPos
// 可能还读到旧坐标，导致「原处」被污染、弹回失效；SetCursorPos 让光标立刻到位。
static void MoveCursorAbs(int x, int y) {
    int cx = GetSystemMetrics(SM_CXSCREEN), cy = GetSystemMetrics(SM_CYSCREEN);
    if (cx < 2) cx = 2; if (cy < 2) cy = 2;
    if (x < 0) x = 0; if (x > cx - 1) x = cx - 1;
    if (y < 0) y = 0; if (y > cy - 1) y = cy - 1;
    INPUT mv = {0}; mv.type = INPUT_MOUSE;
    mv.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE;
    mv.mi.dx = (DWORD)(((long long)x * 65535) / (cx - 1));
    mv.mi.dy = (DWORD)(((long long)y * 65535) / (cy - 1));
    SendInput(1, &mv, sizeof(INPUT));
    // 绝对坐标归一化在高分辨率下会有几像素往返误差，最后用 SetCursorPos 精确落位
    SetCursorPos(x, y);
}
// 物理移动鼠标到绝对坐标再点（兼容不吃后台消息的程序）
static void SendMouseClickAt(WORD vk, int fx, int fy, int ox = -1, int oy = -1, bool restore = false, int hold = 10) {
    DWORD dn = (vk == VK_LBUTTON) ? MOUSEEVENTF_LEFTDOWN : (vk == VK_RBUTTON) ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_MIDDLEDOWN;
    DWORD up = (vk == VK_LBUTTON) ? MOUSEEVENTF_LEFTUP   : (vk == VK_RBUTTON) ? MOUSEEVENTF_RIGHTUP   : MOUSEEVENTF_MIDDLEUP;
    INPUT dIn = {0}; dIn.type = INPUT_MOUSE; dIn.mi.dwFlags = dn;
    INPUT uIn = {0}; uIn.type = INPUT_MOUSE; uIn.mi.dwFlags = up;
    MoveCursorAbs(fx, fy);
    if (hold > 0) {
        SendInput(1, &dIn, sizeof(INPUT));
        if (hold > 1) Sleep(hold);          // 按住 hold ms 再松开
        SendInput(1, &uIn, sizeof(INPUT));
    } else {
        INPUT du[2] = {dIn, uIn};
        SendInput(2, du, sizeof(INPUT));
    }
    if (restore && ox >= 0 && oy >= 0) {   // 点完立刻回到原来的位置，物理鼠标不会被钉在定点上
        MoveCursorAbs(ox, oy);
        // 输入队列积压时再校正一次，确保确实回到原处
        POINT now = {0, 0}; GetCursorPos(&now);
        if (abs(now.x - ox) > 2 || abs(now.y - oy) > 2) SetCursorPos(ox, oy);
    }
}

// ---------------- 连点工作线程 ----------------
static DWORD WINAPI WorkerThread(LPVOID) {
    // 循环执行开启：无限轮；关闭：只跑 g_loopCount 轮整份任务列表
    const int maxRounds = g_loop ? -1 : (g_loopCount > 0 ? g_loopCount : 1);
    // 启动瞬间记录一次「原处」：整段连点都回到这个基准点，
    // 不再每次点击前 GetCursorPos（回弹一旦有延迟就会把定点误当成原处，越跑越不回）
    POINT origin = {0, 0}; GetCursorPos(&origin);
    int round = 0;
    while (g_running && (maxRounds < 0 || round < maxRounds)) {
        // 取一份快照再遍历，避免与 UI 线程改写 g_tasks 冲突
        std::vector<Task> snapshot;
        LockTasks(); snapshot = g_tasks; UnlockTasks();
        for (auto &t : snapshot) {
            if (!g_running) break;
            // 固定坐标还没设定（fx/fy 都是 0）时别往屏幕左上角 (0,0) 点，
            // 安全降级成在当前鼠标位置点击，等用户在「设置位置」里设定定点后再生效
            bool fixedMouse = t.fixed && (t.vk == VK_LBUTTON || t.vk == VK_RBUTTON || t.vk == VK_MBUTTON)
                              && (t.fx > 0 || t.fy > 0);
            for (int i = 0; i < t.cnt && g_running; i++) {
                if (fixedMouse) {
                    SendMouseClickAt((WORD)t.vk, t.fx, t.fy, origin.x, origin.y, t.back != 0, t.hold);   // back=1 点完弹回原处
                }
                else            SendKeyPress((WORD)t.vk, t.ctrl != 0, t.alt != 0, t.shift != 0, t.hold);
                Sleep(t.itv > t.hold ? t.itv - t.hold : 1);   // 按住时长算在间隔内，周期仍约 = itv
            }
        }
        round++;
        // 只有任务表为空时才让步，避免空转。
        // 有任务时不能再 Sleep，否则每轮会白多等这么久，实际间隔会变成 itv+60ms。
        if (snapshot.empty()) Sleep(100);
    }
    g_running = false;
    if (g_w) g_w->dispatch([] { g_w->eval("window.__setRunState(false)"); });
    g_workerThread = NULL;
    RefreshOverlay();
    return 0;
}
static void StartEngine() {
    g_running = true;
    if (!g_workerThread) g_workerThread = CreateThread(nullptr, 0, WorkerThread, nullptr, 0, nullptr);
    RefreshOverlay();
}

// ---------------- 热键监听线程 ----------------
static DWORD WINAPI HotkeyThread(LPVOID) {
    bool prev = false;
    while (true) {
        Sleep(40);
        if (g_hotkeyVk == 0) { prev = false; continue; }
        bool mods = (!g_hotkeyCtrl || (GetAsyncKeyState(VK_CONTROL) & 0x8000)) &&
                    (!g_hotkeyAlt  || (GetAsyncKeyState(VK_MENU) & 0x8000)) &&
                    (!g_hotkeyShift|| (GetAsyncKeyState(VK_SHIFT) & 0x8000));
        bool down = (GetAsyncKeyState((WORD)g_hotkeyVk) & 0x8000) != 0;
        bool pressed = down && mods;
        if (pressed && !prev) {
            if (g_running) {
                g_running = false;
                RefreshOverlay();
                if (g_w) g_w->dispatch([] { g_w->eval("window.__setRunState(false); window.__notify&&window.__notify('stop')"); });
            } else if (HasTasks()) {
                StartEngine();
                if (g_w) g_w->dispatch([] { g_w->eval("window.__setRunState(true); window.__notify&&window.__notify('start')"); });
            } else {
                // 没有可用任务：按热键也要像点界面按钮一样给个底部提示
                if (g_w) g_w->dispatch([] { g_w->eval("window.__notify&&window.__notify('empty')"); });
            }
        }
        prev = pressed;
    }
}

// ---------------- 捕获线程 ----------------
static void CaptureWorker(std::string target) {
    Sleep(250);
    // 捕获开始时就已按下的键记为基线并全部忽略，避免粘键（例如系统里卡住的 Shift）
    // 被误当成用户本次按下的键。
    bool baseDown[256] = {false};
    for (int v = 0; v < 256; v++) baseDown[v] = (GetAsyncKeyState(v) & 0x8000) != 0;

    WORD mainKey = 0, soloMod = 0;
    int C = 0, A = 0, S = 0;
    DWORD tStart = GetTickCount();
    while (g_capturing && mainKey == 0 && soloMod == 0) {
        // 等待按下阶段必须有超时，否则一旦用户放弃（或按键没被识别）会永久卡在“捕获中”
        if (GetTickCount() - tStart > 20000) {
            g_capturing = false;
            if (g_w) g_w->dispatch([] { g_w->eval("window.__onCaptureCancel && window.__onCaptureCancel()"); });
            return;
        }
        for (WORD v = 1; v < 256; v++) {
            if (baseDown[v]) continue;                       // 忽略捕获前就已按下的键
            if (!(GetAsyncKeyState(v) & 0x8000)) continue;   // 当前没按下
            if (IsModifier(v)) { if (!soloMod) soloMod = NormalizeMod(v); continue; }
            mainKey = v;
            // 修饰键取“主键按下的那一刻”的状态，而不是松手之后的状态
            C = (GetAsyncKeyState(VK_CONTROL) & 0x8000) ? 1 : 0;
            A = (GetAsyncKeyState(VK_MENU) & 0x8000) ? 1 : 0;
            S = (GetAsyncKeyState(VK_SHIFT) & 0x8000) ? 1 : 0;
            break;
        }
        Sleep(8);
    }
    if (!g_capturing) {
        g_capturing = false;
        if (g_w) g_w->dispatch([] { g_w->eval("window.__onCaptureCancel && window.__onCaptureCancel()"); });
        return;
    }
    WORD vk = mainKey ? mainKey : soloMod;
    if (vk == 0) { g_capturing = false; return; }
    if (mainKey == 0) { C = A = S = 0; }   // 单独绑定修饰键，不带修饰位
    if (vk == VK_CONTROL) C = 0;
    if (vk == VK_MENU)    A = 0;
    if (vk == VK_SHIFT)   S = 0;

    if (g_w) g_w->dispatch([] { g_w->eval("var s=document.getElementById('statusText'); if(s) s.textContent='请松开按键…';"); });
    int rel = 0; DWORD t0 = GetTickCount();
    while (g_capturing) {
        bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
        if (!down) { if (++rel >= 4) break; } else rel = 0;
        Sleep(3);
        if (GetTickCount() - t0 > 15000) { g_capturing = false; return; }
    }
    Sleep(30);

    std::wstring nm = GetKeyName(vk);
    std::wstring disp;
    if (C) disp += L"Ctrl+"; if (A) disp += L"Alt+"; if (S) disp += L"Shift+";
    disp += nm;
    std::string js = "window.__onCaptured('" + target + "'," + std::to_string((int)vk) + "," +
                     std::to_string(C) + "," + std::to_string(A) + "," + std::to_string(S) + ",'" +
                     WToUtf8(disp) + "')";
    if (target == "hotkey") { g_hotkeyVk = vk; g_hotkeyCtrl = C; g_hotkeyAlt = A; g_hotkeyShift = S; }
    g_capturing = false;
    if (g_w) g_w->dispatch([js] { g_w->eval(js); });
}
static void BeginCapture(std::string target) {
    if (g_capturing) return;
    g_capturing = true;
    std::thread(CaptureWorker, target).detach();
}

// ---------------- 配置 ----------------
static std::wstring ExeDir() {
    WCHAR p[MAX_PATH]; GetModuleFileNameW(nullptr, p, MAX_PATH);
    std::wstring s(p); size_t pos = s.find_last_of(L'\\');
    return (pos == std::wstring::npos) ? L"" : s.substr(0, pos + 1);
}
// 所有数据统一收进 exe 同目录的 data\，程序目录不再被摊一堆东西：
//   data\config.json     悬浮窗开关 / 坐标
//   data\configs\*.fcfg  用户方案
//   data\webview2\       浏览器运行时缓存（WebView2 自动生成，几百个小文件属正常）
static std::wstring DataDir() { return ExeDir() + L"data\\"; }
static std::wstring CfgDir() { return DataDir() + L"configs\\"; }
static void EnsureCfgDir() {
    CreateDirectoryW(DataDir().c_str(), nullptr);
    CreateDirectoryW(CfgDir().c_str(), nullptr);
}
static std::wstring CfgPath(const std::string &name) { return CfgDir() + Utf8ToW(name) + L".fcfg"; }

// 老版本把 configs\ / config.json / wv2data\ 直接放在程序目录，这里一次性搬到 data\ 里
static void MigrateDataLayout() {
    EnsureCfgDir();
    std::wstring oldCfg = ExeDir() + L"config.json";
    std::wstring newCfg = DataDir() + L"config.json";
    if (GetFileAttributesW(newCfg.c_str()) == INVALID_FILE_ATTRIBUTES &&
        GetFileAttributesW(oldCfg.c_str()) != INVALID_FILE_ATTRIBUTES) {
        MoveFileW(oldCfg.c_str(), newCfg.c_str());
    }
    std::wstring oldPlans = ExeDir() + L"configs";
    std::wstring newPlans = CfgDir();
    if (GetFileAttributesW(oldPlans.c_str()) != INVALID_FILE_ATTRIBUTES) {
        // 目录整体改名（同盘瞬间完成）；不行就逐个 .fcfg 搬
        if (!MoveFileW(oldPlans.c_str(), (newPlans.substr(0, newPlans.size() - 1)).c_str())) {
            WIN32_FIND_DATAW fd;
            HANDLE h = FindFirstFileW((oldPlans + L"\\*").c_str(), &fd);
            if (h != INVALID_HANDLE_VALUE) {
                do {
                    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                    MoveFileW((oldPlans + L"\\" + fd.cFileName).c_str(),
                              (newPlans + fd.cFileName).c_str());
                } while (FindNextFileW(h, &fd));
                FindClose(h);
            }
        }
        RemoveDirectoryW(oldPlans.c_str());   // 空了就顺手删掉
    }
    std::wstring oldWv = ExeDir() + L"wv2data";
    std::wstring newWv = DataDir() + L"webview2";
    if (GetFileAttributesW(oldWv.c_str()) != INVALID_FILE_ATTRIBUTES &&
        GetFileAttributesW(newWv.c_str()) == INVALID_FILE_ATTRIBUTES) {
        MoveFileW(oldWv.c_str(), newWv.c_str());   // 挪不动就算了，下面会新建一个
    }
}

static std::string ReadFileUtf8(const std::wstring &path) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return "";
    DWORD sz = GetFileSize(h, nullptr); if (sz == INVALID_FILE_SIZE || sz == 0) { CloseHandle(h); return ""; }
    std::string buf(sz, 0); DWORD rd = 0; ReadFile(h, &buf[0], sz, &rd, nullptr); CloseHandle(h);
    return buf;
}
static bool WriteFileUtf8(const std::wstring &path, const std::string &content) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD wr = 0; WriteFile(h, content.c_str(), (DWORD)content.size(), &wr, nullptr); CloseHandle(h);
    return true;
}
static std::wstring OrderPath() { return CfgDir() + L"_order.txt"; }
static std::vector<std::string> ReadOrder() {
    std::vector<std::string> v;
    std::string raw = ReadFileUtf8(OrderPath());
    std::string cur;
    for (size_t i = 0; i <= raw.size(); i++) {
        char c = (i < raw.size()) ? raw[i] : '\n';
        if (c == '\n' || c == '\r') { if (!cur.empty()) { v.push_back(cur); cur.clear(); } }
        else cur += c;
    }
    return v;
}
static std::string ListConfigs() {
    // 1) 扫出磁盘上所有方案
    std::vector<std::string> names;
    WIN32_FIND_DATAW fd; HANDLE h = FindFirstFileW((CfgDir() + L"*.fcfg").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            std::wstring fn = fd.cFileName;
            if (fn.size() > 5 && fn.substr(fn.size() - 5) == L".fcfg")
                names.push_back(WToUtf8(fn.substr(0, fn.size() - 5)));
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    // 2) 按 _order.txt 里记录的顺序排（用户拖动排序的结果），没记录的排后面
    std::vector<std::string> order = ReadOrder();
    std::vector<std::string> out;
    for (size_t i = 0; i < order.size(); i++)
        for (size_t j = 0; j < names.size(); j++)
            if (names[j] == order[i]) { out.push_back(names[j]); break; }
    for (size_t j = 0; j < names.size(); j++) {
        bool seen = false;
        for (size_t k = 0; k < out.size(); k++) if (out[k] == names[j]) { seen = true; break; }
        if (!seen) out.push_back(names[j]);
    }
    std::string res;
    for (size_t i = 0; i < out.size(); i++) { if (i) res += ","; res += out[i]; }
    return res;
}

// ---------------- 方案名相关（抽成自由函数，便于自测） ----------------
// 生成不重名的默认方案名：方案1、方案2 ……（以磁盘上是否已有该 .fcfg 为准跳过）
static std::string NextPlanName(const std::string &prefix) {
    for (int n = 1; n <= 9999; n++) {
        std::string nm = prefix + std::to_string(n);
        if (GetFileAttributesW(CfgPath(nm).c_str()) == INVALID_FILE_ATTRIBUTES) return nm;
    }
    return prefix + "1";
}
// 方案改名：改 .fcfg 文件名，并同步 _order.txt 里的旧名字
static std::string RenameConfig(const std::string &oldN, const std::string &newN) {
    if (oldN.empty() || newN.empty() || oldN == newN) return "fail";
    if (GetFileAttributesW(CfgPath(newN).c_str()) != INVALID_FILE_ATTRIBUTES) return "exists";
    if (!MoveFileW(CfgPath(oldN).c_str(), CfgPath(newN).c_str())) return "fail";
    std::vector<std::string> order = ReadOrder();
    if (!order.empty()) {
        std::string data;
        for (size_t i = 0; i < order.size(); i++) {
            data += (order[i] == oldN ? newN : order[i]);
            data += "\n";
        }
        WriteFileUtf8(OrderPath(), data);
    }
    return "ok";
}

// ---------------- 系统信息 ----------------
static std::string GetSysInfo() {
    static ULARGE_INTEGER pIdle = {0}, pKern = {0}, pUser = {0}; static bool init = false;
    FILETIME idle, kern, user; GetSystemTimes(&idle, &kern, &user);
    ULARGE_INTEGER i, k, u;
    i.LowPart = idle.dwLowDateTime; i.HighPart = idle.dwHighDateTime;
    k.LowPart = kern.dwLowDateTime; k.HighPart = kern.dwHighDateTime;
    u.LowPart = user.dwLowDateTime; u.HighPart = user.dwHighDateTime;
    double pct = 0;
    if (init) {
        ULONGLONG dI = i.QuadPart - pIdle.QuadPart, dK = k.QuadPart - pKern.QuadPart, dU = u.QuadPart - pUser.QuadPart;
        ULONGLONG total = dK + dU;
        if (total) pct = (double)(total - dI) * 100.0 / (double)total;
    }
    pIdle = i; pKern = k; pUser = u; init = true;
    MEMORYSTATUSEX ms; ms.dwLength = sizeof(ms); GlobalMemoryStatusEx(&ms);
    ULONGLONG used = (ms.ullTotalPhys - ms.ullAvailPhys) / (1024 * 1024);
    ULONGLONG total = ms.ullTotalPhys / (1024 * 1024);
    char buf[64]; snprintf(buf, sizeof(buf), "%.1f,%llu,%llu", pct, used, total);
    return buf;
}

// ---------------- 1.2：内存优化 / 感谢名单（网络拉取 + 本地缓存） ----------------
// 内存优化按 PCL2 启动器的做法：SeProfileSingleProcessPrivilege 提权 →
// NtSetSystemInformation(SystemMemoryListInformation) 清待机列表 → 清空各进程工作集 →
// 用 GlobalMemoryStatusEx 计算可用内存变化。无管理员权限时按 PCL2 的 --memory 方式提权重试。
static size_t ProcessWorkingSetBytes() {
    PROCESS_MEMORY_COUNTERS pmc = {};
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc)))
        return pmc.WorkingSetSize;
    return 0;
}
typedef LONG (NTAPI *NtSetSystemInformationFn)(ULONG, PVOID, ULONG);
static bool EnableMemoryOptimizePrivilege() {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) return false;
    TOKEN_PRIVILEGES tp = {}; LUID luid = {}; bool ok = false;
    if (LookupPrivilegeValueW(nullptr, L"SeProfileSingleProcessPrivilege", &luid)) {
        tp.PrivilegeCount = 1;
        tp.Privileges[0].Luid = luid;
        tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        ok = AdjustTokenPrivileges(tok, FALSE, &tp, sizeof(tp), nullptr, nullptr)
             && GetLastError() == ERROR_SUCCESS;
    }
    CloseHandle(tok);
    return ok;
}
// 返回成功的操作数；-1 表示拿不到 ntdll 接口
static int PurgeStandbyLists() {
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (!ntdll) return -1;
    auto fn = (NtSetSystemInformationFn)GetProcAddress(ntdll, "NtSetSystemInformation");
    if (!fn) return -1;
    const ULONG SystemMemoryListInformation = 80;   // SYSTEM_MEMORY_LIST_INFORMATION
    int cmds[] = { 4, 5 };   // MemoryPurgeStandbyList / MemoryPurgeLowPriorityStandbyList
    int ok = 0;
    for (int i = 0; i < 2; i++) {
        int c = cmds[i];
        if (fn(SystemMemoryListInformation, &c, sizeof(c)) >= 0) ok++;
    }
    return ok;
}
static void EmptyAllWorkingSets() {
    DWORD pids[4096] = {}, need = 0;
    if (!EnumProcesses(pids, sizeof(pids), &need)) return;
    for (DWORD i = 0; i < need / sizeof(DWORD); i++) {
        if (!pids[i]) continue;
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_SET_QUOTA, FALSE, pids[i]);
        if (!h) continue;   // 系统/受保护进程打不开，跳过即可
        EmptyWorkingSet(h);
        SetProcessWorkingSetSize(h, (SIZE_T)-1, (SIZE_T)-1);
        CloseHandle(h);
    }
}
static bool RequestElevatedMemoryOptimize() {
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    SHELLEXECUTEINFOW si = {};
    si.cbSize = sizeof(si);
    si.fMask = SEE_MASK_NOASYNC;
    si.lpVerb = L"runas";
    si.lpFile = exe;
    si.lpParameters = L"--memory";
    si.nShow = SW_HIDE;
    return ShellExecuteExW(&si) == TRUE;
}
static std::string OptimizeMemory(bool allowElevate = true) {
    MEMORYSTATUSEX a = {}, b = {};
    a.dwLength = b.dwLength = sizeof(MEMORYSTATUSEX);
    GlobalMemoryStatusEx(&a);
    size_t ownBefore = ProcessWorkingSetBytes();

    bool priv = EnableMemoryOptimizePrivilege();
    int purged = PurgeStandbyLists();          // 系统级：清待机列表（PCL2 核心）
    EmptyAllWorkingSets();                     // 各进程工作集交还系统
    SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);

    GlobalMemoryStatusEx(&b);
    size_t ownAfter = ProcessWorkingSetBytes();
    double ownFreed = (ownBefore > ownAfter) ? (double)(ownBefore - ownAfter) / 1048576.0 : 0.0;
    long long delta = ((long long)b.ullAvailPhys - (long long)a.ullAvailPhys) / (1024 * 1024);
    long long avail = (long long)b.ullAvailPhys / (1024 * 1024);
    char buf[200];
    if (purged > 0) {
        if (delta > 0)
            snprintf(buf, sizeof(buf), "内存优化完成 · 可用内存增加 %lld MB · 目前剩余 %lld MB", delta, avail);
        else
            snprintf(buf, sizeof(buf), "内存优化完成 · 已清理待机列表与工作集 · 剩余 %lld MB", avail);
    } else {
        // 没有 SeProfileSingleProcessPrivilege（未以管理员运行）：学 PCL2 用命令行提权重试
        if (allowElevate && RequestElevatedMemoryOptimize())
            snprintf(buf, sizeof(buf), "正在以管理员权限进行内存优化（请允许 UAC 提示）");
        else
            snprintf(buf, sizeof(buf), "需管理员权限进行系统级优化 · 已清理工作集 %.1f MB", ownFreed);
    }
    return buf;
}

static const wchar_t *THANKS_PATH = L"/cyf120319/auto_clicker/main/THANKS.md";
static std::wstring ThanksCachePath() { return DataDir() + L"thanks_cache.txt"; }
static std::wstring ThanksTimePath()  { return DataDir() + L"thanks_time.txt"; }

// 依次尝试 GitHub raw 与可用镜像，任一成功即返回名单正文
static std::string FetchThanksFromGitHub() {
    struct Host { const wchar_t *host; const wchar_t *path; };
    Host hosts[] = {
        { L"raw.githubusercontent.com", THANKS_PATH },
        { L"gh-proxy.org", L"/https://raw.githubusercontent.com/cyf120319/auto_clicker/main/THANKS.md" },
        { L"ghfast.top",   L"/https://raw.githubusercontent.com/cyf120319/auto_clicker/main/THANKS.md" },
    };
    for (const auto &h : hosts) {
        std::string out;
        HINTERNET sess = WinHttpOpen(L"FeigeSuperClicker/1.2", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!sess) continue;
        WinHttpSetTimeouts(sess, 3000, 3000, 3000, 3000);
        HINTERNET conn = WinHttpConnect(sess, h.host, INTERNET_DEFAULT_HTTPS_PORT, 0);
        if (conn) {
            // 加时间戳 + 强制回源，绕开 raw.githubusercontent / 镜像的 CDN 缓存，
            // 保证「每次进入软件刷新」真的拿到 GitHub 上的最新名单
            std::wstring qpath = std::wstring(h.path) + L"?t=" +
                                 std::to_wstring((long long)time(nullptr));
            HINTERNET req = WinHttpOpenRequest(conn, L"GET", qpath.c_str(), nullptr,
                                               WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                               WINHTTP_FLAG_SECURE | WINHTTP_FLAG_REFRESH);
            if (req) {
                WinHttpAddRequestHeaders(req, L"Cache-Control: no-cache", (ULONG)-1,
                                         WINHTTP_ADDREQ_FLAG_ADD);
                if (WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                       WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                    WinHttpReceiveResponse(req, nullptr)) {
                    DWORD status = 0, sz = sizeof(status);
                    WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                        WINHTTP_NO_HEADER_INDEX, &status, &sz, nullptr);
                    if (status == 200) {
                        DWORD avail = 0;
                        while (WinHttpQueryDataAvailable(req, &avail) && avail > 0 && out.size() < 262144) {
                            std::string chunk(avail, 0);
                            DWORD got = 0;
                            if (!WinHttpReadData(req, &chunk[0], avail, &got)) break;
                            chunk.resize(got); out += chunk;
                        }
                    }
                }
                WinHttpCloseHandle(req);
            }
            WinHttpCloseHandle(conn);
        }
        WinHttpCloseHandle(sess);
        // 去掉可能的 BOM
        if (out.size() >= 3 && (unsigned char)out[0] == 0xEF &&
            (unsigned char)out[1] == 0xBB && (unsigned char)out[2] == 0xBF)
            out.erase(0, 3);
        if (!out.empty()) return out;
    }
    return "";
}

// 刷新并写入缓存；返回最新正文（失败时返回空串，保留旧缓存）
static std::string RefreshThanksCache() {
    std::string txt = FetchThanksFromGitHub();
    if (txt.empty()) return "";
    EnsureCfgDir();
    WriteFileUtf8(ThanksCachePath(), txt);
    time_t now = time(nullptr);
    struct tm *tmv = localtime(&now);
    char ts[32] = "";
    if (tmv) strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M", tmv);
    WriteFileUtf8(ThanksTimePath(), ts);
    return txt;
}
static void RefreshThanksWorker() { RefreshThanksCache(); }

// 固定坐标任务默认落在屏幕正中间（而不是左上角 0,0）
static void DefaultFixCoord(int &x, int &y) {
    int cx = GetSystemMetrics(SM_CXSCREEN), cy = GetSystemMetrics(SM_CYSCREEN);
    if (cx < 2) cx = 2; if (cy < 2) cy = 2;
    x = cx / 2; y = cy / 2;
}

// ---------------- 解析 payload ----------------
// 前端用 ';' 分隔条目（不是换行！），早期版本按 getline 逐行解析，
// 结果整串被当成一条 HOTKEY，TASK 一条都读不到 → 连点器起来后什么都不点。
static void ParseSegment(const std::string &seg) {
    size_t bar = seg.find('|'); if (bar == std::string::npos) return;
    std::string type = seg.substr(0, bar);
    std::string rest = seg.substr(bar + 1);
    std::vector<std::string> f; std::string cur;
    for (char c : rest) { if (c == '|') { f.push_back(cur); cur.clear(); } else cur += c; }
    f.push_back(cur);
    // HOTKEY|vk|ctrl|alt|shift|loop|display|loopCount
    if (type == "HOTKEY" && f.size() >= 5) {
        g_hotkeyVk = atoi(f[0].c_str()); g_hotkeyCtrl = atoi(f[1].c_str());
        g_hotkeyAlt = atoi(f[2].c_str()); g_hotkeyShift = atoi(f[3].c_str()); g_loop = atoi(f[4].c_str()) != 0;
        // 第 6 段是界面上显示的热键名（如「鼠标键5」），悬浮窗要跟着一起变
        if (f.size() >= 6 && !f[5].empty()) g_hotkeyName = Utf8ToW(f[5]);
        else g_hotkeyName = BuildHotkeyName();
        // 第 7 段：关闭循环执行时整份任务列表跑几轮
        g_loopCount = (f.size() >= 7) ? atoi(f[6].c_str()) : 1;
        if (g_loopCount < 1) g_loopCount = 1;
        if (g_loopCount > 99999) g_loopCount = 99999;
        RefreshOverlay();
    } else if (type == "TASK" && f.size() >= 8) {
        // TASK|key|name|vk|ctrl|alt|shift|itv|cnt[|fixed|fx|fy]
        Task t; t.vk = atoi(f[2].c_str()); t.ctrl = atoi(f[3].c_str()); t.alt = atoi(f[4].c_str());
        t.shift = atoi(f[5].c_str()); t.itv = atoi(f[6].c_str()); t.cnt = atoi(f[7].c_str());
        if (f.size() >= 11) {   // v11 起带「固定位置点击」：fixed / fx / fy [ / post ]
            t.fixed = atoi(f[8].c_str()) ? 1 : 0;
            t.fx = atoi(f[9].c_str()); t.fy = atoi(f[10].c_str());
            t.back = (f.size() >= 12 && atoi(f[11].c_str()) == 1) ? 1 : 0;   // 点完弹回原处
            t.hold = (f.size() >= 13) ? atoi(f[12].c_str()) : 10;             // 点击时长（按住 ms）
            if (t.hold < 0) t.hold = 0; if (t.hold > 10000) t.hold = 10000;
            // 新建固定坐标任务还没设点时 fx/fy 都是 0，默认放到屏幕中间
            if (t.fixed && t.fx == 0 && t.fy == 0) DefaultFixCoord(t.fx, t.fy);
        }
        if (!f[0].empty()) t.disp = Utf8ToW(f[0]);   // 按键显示名（浏览器里已验证的字符串）
        if (t.vk != 0) g_tasks.push_back(t);
    } else if (type == "TASK" && f.size() >= 7) {
        // 兼容旧格式 TASK|name|vk|ctrl|alt|shift|itv|cnt
        Task t; t.vk = atoi(f[1].c_str()); t.ctrl = atoi(f[2].c_str()); t.alt = atoi(f[3].c_str());
        t.shift = atoi(f[4].c_str()); t.itv = atoi(f[5].c_str()); t.cnt = atoi(f[6].c_str());
        if (t.vk != 0) g_tasks.push_back(t);
    }
}
static void ParsePayload(const std::string &payload) {
    LockTasks();
    g_tasks.clear();
    UnlockTasks();
    std::string seg;
    for (size_t i = 0; i <= payload.size(); i++) {
        char c = (i < payload.size()) ? payload[i] : ';';
        if (c != ';' && c != '\n' && c != '\r') { seg += c; continue; }
        if (!seg.empty()) { LockTasks(); ParseSegment(seg); UnlockTasks(); }
        seg.clear();
    }
    RefreshOverlay();   // 任务数变了，悬浮窗上的「N 个任务」要跟着变
    UpdateMarkers();    // 定点标记也跟着任务走（切方案 / 增删任务都不丢、不残留）
}

// ---------------- 加载 HTML 资源 ----------------
static std::string LoadHtml() {
    HMODULE h = GetModuleHandle(nullptr);
    // 先按数字 ID 查找；若 rc 把它编译成了“命名资源”，再按名字兜底
    LPCWSTR kRcData = MAKEINTRESOURCEW(10); // RT_RCDATA 的宽字符形式
    HRSRC r = FindResourceW(h, MAKEINTRESOURCEW(IDR_HTML), kRcData);
    if (!r) r = FindResourceW(h, L"IDR_HTML", kRcData);
    if (!r) {
        std::string msg = "<h1 style='color:#fff;background:#111;padding:40px'>资源加载失败</h1>";
        return msg;
    }
    HGLOBAL g = LoadResource(h, r); DWORD sz = SizeofResource(h, r);
    const char *p = (const char *)LockResource(g);
    return std::string(p, sz);
}

// ---------------- 悬浮窗（始终置顶 · 显示连点状态 + 热键） ----------------
// 关键行为：
//   1) 始终置顶（WS_EX_TOPMOST + 每次刷新重新断言）
//   2) 平时「点击穿透」（WS_EX_TRANSPARENT）：鼠标点上去会落到下面的窗口/游戏里，
//      绝不挡点击；只有点了界面上的「📍 位置」进入调整模式，才可拖动、可接收鼠标
//   3) 开关状态与坐标存到 exe 同目录的 config.json
static HWND  g_overlay = nullptr;
static bool  g_overlayOn = false;
static bool  g_overlayEdit = false;      // 调整位置模式（主悬浮窗）
static int   g_ovX = -1, g_ovY = -1;     // -1 = 未设置，用默认位置
static int   g_ovDpi = 96;
static HFONT g_ovFontBig = nullptr, g_ovFontSmall = nullptr;
static const UINT WM_OV_REFRESH = WM_APP + 60;

// ---- v11 新增：悬浮窗配色 / 背景不透明度 / 连点列表悬浮窗（第二个窗） ----
static std::string g_lastPlan;               // 上一次使用的方案名（下次启动自动选中）
// 定点标记：每个「固定坐标」任务在那个坐标上画一个圆圈+序号，一眼看出点哪里
static HWND  g_marks[8] = {nullptr};
static bool  g_markerOn = false;      // 定点标记默认关闭（设置里可开）
static bool  g_marksMade = false;
static int   OvPx(int v);          // 前置声明（定义在下面悬浮窗小节）
static void  OvPush(HWND h, HDC mdc, int W, int H);
// 用奇数边长，保证圆心落在整数像素上，和定点坐标零偏差
static int   MarkW() { return OvPx(26) | 1; }
static COLORREF g_ovColor = RGB(249, 115, 22);  // 配色（文字/描边/状态灯）
static int      g_ovOpacity = 0;                // 背景板不透明度 %（默认 0 = 全透明，只有文字）
static HWND     g_listOv = nullptr;             // 连点列表悬浮窗
static bool     g_listOn = false;               // 用户开关（显示仍需主悬浮窗开着）
static bool     g_listEdit = false;             // 调整位置模式（列表窗）
static int      g_ov2X = -1, g_ov2Y = -1;
static HFONT    g_lfTitle = nullptr, g_lfItem = nullptr, g_lfEmpty = nullptr;

static std::wstring AppCfgPath() { return DataDir() + L"config.json"; }
static int  OvPx(int v) { return MulDiv(v, g_ovDpi, 96); }
static int  OvW() { return OvPx(238); }
static int  OvH() { return OvPx(86); }
// 列表悬浮窗高度随任务数变化（标题 + 最多 8 行 + 内边距）
static int  OvLW() { return OvPx(268); }
static int  OvLH() {
    LockTasks(); int n = (int)g_tasks.size(); UnlockTasks();
    if (n > 8) n = 8;
    if (n == 0) n = 1;                       // 空列表也画一行提示
    return OvPx(46 + n * 22 + 12);
}

static UINT SystemDpiNow() {
    typedef UINT (WINAPI *PFN)();
    static PFN fn = (PFN)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForSystem");
    if (fn) return fn();
    HDC dc = GetDC(nullptr);
    int d = GetDeviceCaps(dc, LOGPIXELSX);
    ReleaseDC(nullptr, dc);
    return (UINT)(d > 0 ? d : 96);
}

static void WorkArea(RECT &r) {
    r.left = 0; r.top = 0; r.right = GetSystemMetrics(SM_CXSCREEN); r.bottom = GetSystemMetrics(SM_CYSCREEN);
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &r, 0);
}
static void OverlayDefaultPos(int &x, int &y) {
    RECT wa; WorkArea(wa);
    x = wa.right - OvW() - OvPx(16);
    y = wa.top + OvPx(16);
}
static void ListDefaultPos(int &x, int &y) {
    RECT wa; WorkArea(wa);
    x = wa.right - OvW() - OvLW() - OvPx(28);
    y = wa.top + OvPx(16);
    if (x < wa.left) x = wa.left + OvPx(16);
}

// ---- config.json（自己手写解析，不引第三方库） ----
static bool JsonFindInt(const std::string &s, const char *key, int &out) {
    size_t k = s.find(std::string("\"") + key + "\"");
    if (k == std::string::npos) return false;
    size_t c = s.find(':', k); if (c == std::string::npos) return false;
    size_t i = c + 1;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) i++;
    size_t j = i;
    while (j < s.size() && (isdigit((unsigned char)s[j]) || s[j] == '-')) j++;
    if (j == i) return false;
    out = atoi(s.substr(i, j - i).c_str());
    return true;
}
static bool JsonFindBool(const std::string &s, const char *key, bool &out) {
    size_t k = s.find(std::string("\"") + key + "\"");
    if (k == std::string::npos) return false;
    size_t c = s.find(':', k); if (c == std::string::npos) return false;
    size_t i = c + 1;
    while (i < s.size() && isspace((unsigned char)s[i])) i++;
    if (s.compare(i, 4, "true") == 0) { out = true; return true; }
    if (s.compare(i, 5, "false") == 0) { out = false; return true; }
    return false;
}
static bool JsonFindStr(const std::string &s, const char *key, std::string &out) {
    size_t k = s.find(std::string("\"") + key + "\"");
    if (k == std::string::npos) return false;
    size_t c = s.find(':', k); if (c == std::string::npos) return false;
    size_t q1 = s.find('"', c); if (q1 == std::string::npos) return false;
    size_t q2 = s.find('"', q1 + 1); if (q2 == std::string::npos) return false;
    out = s.substr(q1 + 1, q2 - q1 - 1);
    return true;
}
// "R,G,B" → COLORREF；解析失败返回 false（保留默认色）
static bool ParseColorStr(const std::string &s, COLORREF &out) {
    int r = 0, g = 0, b = 0;
    if (sscanf(s.c_str(), "%d,%d,%d", &r, &g, &b) != 3) return false;
    if (r < 0 || r > 255 || g < 0 || g > 255 || b < 0 || b > 255) return false;
    out = RGB(r, g, b);
    return true;
}
static std::string ColorToStr(COLORREF c) {
    return std::to_string((int)GetRValue(c)) + "," + std::to_string((int)GetGValue(c)) + "," + std::to_string((int)GetBValue(c));
}
static void SaveOverlayCfg() {
    std::string j = "{\n";
    if (!g_lastPlan.empty()) j += "  \"plan\": \"" + g_lastPlan + "\",\n";
    j += "  \"overlay\": {\n";
    j += std::string("    \"on\": ") + (g_overlayOn ? "true" : "false") + ",\n";
    j += "    \"x\": " + std::to_string(g_ovX) + ",\n";
    j += "    \"y\": " + std::to_string(g_ovY) + ",\n";
    j += "    \"color\": \"" + ColorToStr(g_ovColor) + "\",\n";
    j += "    \"opacity\": " + std::to_string(g_ovOpacity) + ",\n";
    j += std::string("    \"marker\": ") + (g_markerOn ? "true" : "false") + "\n";
    j += "  },\n  \"list\": {\n";
    j += std::string("    \"on\": ") + (g_listOn ? "true" : "false") + ",\n";
    j += "    \"x\": " + std::to_string(g_ov2X) + ",\n";
    j += "    \"y\": " + std::to_string(g_ov2Y) + "\n";
    j += "  }\n}\n";
    WriteFileUtf8(AppCfgPath(), j);
}
static void LoadOverlayCfg() {
    std::string raw = ReadFileUtf8(AppCfgPath());
    if (raw.empty()) return;
    JsonFindStr(raw, "plan", g_lastPlan);   // 上次用的方案
    // 两个小节里都有 on/x/y，先按 "overlay2" 切开再各自解析，避免键名撞车
    std::string sec1 = raw, sec2;
    size_t p2 = raw.find("\"list\"");
    if (p2 == std::string::npos) p2 = raw.find("\"overlay2\"");   // 兼容旧字段名
    if (p2 != std::string::npos) { sec1 = raw.substr(0, p2); sec2 = raw.substr(p2); }
    JsonFindBool(sec1, "on", g_overlayOn);
    JsonFindInt(sec1, "x", g_ovX);
    JsonFindInt(sec1, "y", g_ovY);
    std::string col;
    if (JsonFindStr(sec1, "color", col)) ParseColorStr(col, g_ovColor);
    JsonFindInt(sec1, "opacity", g_ovOpacity);
    JsonFindBool(sec1, "marker", g_markerOn);
    if (g_ovOpacity < 0) g_ovOpacity = 0; if (g_ovOpacity > 100) g_ovOpacity = 100;
    JsonFindBool(sec2, "on", g_listOn);
    JsonFindInt(sec2, "x", g_ov2X);
    JsonFindInt(sec2, "y", g_ov2Y);
}

// ---- 定点标记（圆圈 + 序号，点击穿透，纯展示）----
static void MarkRender(HWND h, int num) {
    int W = MarkW(), H = MarkW();
    HDC screen = GetDC(nullptr);
    HDC mdc = CreateCompatibleDC(screen);
    BITMAPINFO bi; ZeroMemory(&bi, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = W; bi.bmiHeader.biHeight = -H;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    void *bits = nullptr;
    HBITMAP bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp || !bits) { DeleteDC(mdc); ReleaseDC(nullptr, screen); return; }
    HGDIOBJ oldBmp = SelectObject(mdc, bmp);
    SetBkMode(mdc, TRANSPARENT);
    // 中间底色画在前面，alpha 阶段把「纯底色像素」压到半透明，环和数字保持不透明
    const COLORREF FILL = RGB(20, 20, 26);
    COLORREF COL = g_ovColor;
    HBRUSH fb = CreateSolidBrush(FILL);
    HPEN   rp = CreatePen(PS_SOLID, OvPx(2), COL);
    HGDIOBJ o1 = SelectObject(mdc, fb), o2 = SelectObject(mdc, rp);
    Ellipse(mdc, OvPx(2), OvPx(2), W - OvPx(2) - 1, H - OvPx(2) - 1);
    SelectObject(mdc, o1); SelectObject(mdc, o2);
    DeleteObject(fb); DeleteObject(rp);
    HFONT f = CreateFontW(-OvPx(13), 0, 0, 0, FW_BOLD, FALSE, 0, 0, DEFAULT_CHARSET,
                          0, 0, CLEARTYPE_QUALITY, 0, L"Microsoft YaHei UI");
    HGDIOBJ of = SelectObject(mdc, f);
    wchar_t t[8]; swprintf(t, 8, L"%d", num);
    RECT r = { 0, 0, W, H }, rs = r;
    OffsetRect(&rs, OvPx(1), OvPx(1));
    SetTextColor(mdc, RGB(14, 14, 16));
    DrawTextW(mdc, t, -1, &rs, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SetTextColor(mdc, COL);                       // 数字颜色 = 配色
    DrawTextW(mdc, t, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(mdc, of); DeleteObject(f);
    unsigned char *p = (unsigned char *)bits;
    for (size_t i = 0; i < (size_t)W * H; i++, p += 4) {
        if (!p[0] && !p[1] && !p[2]) { p[3] = 0; continue; }
        // 底色像素（中间）半透明；圆环 / 数字 / 描边不透明
        p[3] = (p[0] == GetBValue(FILL) && p[1] == GetGValue(FILL) && p[2] == GetRValue(FILL)) ? 130 : 235;
    }
    OvPush(h, mdc, W, H);
    SelectObject(mdc, oldBmp); DeleteObject(bmp); DeleteDC(mdc); ReleaseDC(nullptr, screen);
}
static bool  g_markerDragOn = false;   // 「设置位置」开启时，小圆圈可拖动
static int   g_markerDragging = -1;    // 正在拖动的圆圈序号（0..7）
static int   g_markerDragTask = -1;    // 对应的任务下标
static int   g_markerDragDX = 0, g_markerDragDY = 0;
static int   g_markerTaskIdx[8] = {0}; // 圆圈序号 → 任务下标
// WS_EX_TRANSPARENT 会让鼠标消息直接穿透（平时要的就是穿透，不挡游戏点击），
// 「设置位置」开启时临时去掉它并强制刷新框架样式，小圆圈才能真正被抓起来拖。
static void SetMarksHit(bool hit) {
    for (int i = 0; i < 8; i++) if (g_marks[i]) {
        LONG_PTR ex = GetWindowLongPtrW(g_marks[i], GWL_EXSTYLE);
        LONG_PTR nx = hit ? (ex & ~WS_EX_TRANSPARENT) : (ex | WS_EX_TRANSPARENT);
        if (nx != ex) {
            SetWindowLongPtrW(g_marks[i], GWL_EXSTYLE, nx);
            SetWindowPos(g_marks[i], nullptr, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        }
    }
}
static void NotifyMarkerEvent(const char *fn, int taskIdx, int x, int y) {
    if (!g_w) return;
    char buf[160];
    snprintf(buf, sizeof(buf), "window.%s(%d,%d,%d)", fn, taskIdx, x, y);
    std::string js(buf);
    g_w->dispatch([js] { g_w->eval(js); });
}
static LRESULT CALLBACK MarkWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_PAINT: { PAINTSTRUCT ps; BeginPaint(h, &ps); EndPaint(h, &ps); return 0; }
        case WM_ERASEBKGND: return 1;
        case WM_NCHITTEST: return g_markerDragOn ? HTCLIENT : HTTRANSPARENT;
        case WM_CAPTURECHANGED:
            g_markerDragging = -1; g_markerDragTask = -1;
            return 0;
        case WM_LBUTTONDOWN:
            if (g_markerDragOn) {
                for (int i = 0; i < 8; i++) if (g_marks[i] == h) {
                    g_markerDragging = i; g_markerDragTask = g_markerTaskIdx[i];
                    POINT pt; GetCursorPos(&pt);
                    RECT rc; GetWindowRect(h, &rc);
                    g_markerDragDX = pt.x - rc.left; g_markerDragDY = pt.y - rc.top;
                    SetCapture(h);
                    // 立刻通知前端：已抓住小圆圈，停掉「拖屏落点」判定，避免松手瞬间误改别的任务
                    NotifyMarkerEvent("__onMarkerGrab", g_markerDragTask, pt.x, pt.y);
                    return 0;
                }
            }
            break;
        case WM_MOUSEMOVE:
            if (g_markerDragging >= 0 && GetCapture() == h) {
                POINT pt; GetCursorPos(&pt);
                int w = MarkW();
                SetWindowPos(h, HWND_TOPMOST, pt.x - g_markerDragDX, pt.y - g_markerDragDY,
                             0, 0, SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
                static DWORD lastTick = 0; DWORD now = GetTickCount();
                if (now - lastTick > 50) {
                    lastTick = now;
                    NotifyMarkerEvent("__onMarkerLive", g_markerDragTask,
                                      pt.x - g_markerDragDX + w / 2, pt.y - g_markerDragDY + w / 2);
                }
                return 0;
            }
            break;
        case WM_LBUTTONUP:
            if (g_markerDragging >= 0 && GetCapture() == h) {
                int ti = g_markerDragTask;   // 先取出来：ReleaseCapture 会同步触发 WM_CAPTURECHANGED 清状态
                RECT rc; GetWindowRect(h, &rc);
                ReleaseCapture();
                g_markerDragging = -1; g_markerDragTask = -1;
                int w = MarkW();
                NotifyMarkerEvent("__onMarkerMoved", ti, rc.left + w / 2, rc.top + w / 2);
                return 0;
            }
            break;
    }
    return DefWindowProcW(h, m, w, l);
}
// 按任务顺序给「固定坐标」任务摆标记（序号 = 任务在列表里的序号，和列表悬浮窗一致）
static void UpdateMarkers() {
    if (!g_marksMade) return;
    if (!g_markerOn && !g_markerDragOn) {   // 开关关掉且不在设置位置时全部隐藏
        for (int i = 0; i < 8; i++) if (g_marks[i]) ShowWindow(g_marks[i], SW_HIDE);
        return;
    }
    std::vector<Task> snap;
    LockTasks(); snap = g_tasks; UnlockTasks();
    int n = 0;
    for (size_t i = 0; i < snap.size() && n < 8; i++) {
        const Task &t = snap[i];
        if (!t.fixed) continue;
        int w = MarkW();
        int x = t.fx - w / 2, y = t.fy - w / 2;
        g_markerTaskIdx[n] = (int)i;
        SetWindowPos(g_marks[n], HWND_TOPMOST, x, y, w, w, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        MarkRender(g_marks[n], (int)i + 1);
        n++;
    }
    for (int i = n; i < 8; i++)
        if (g_marks[i]) ShowWindow(g_marks[i], SW_HIDE);
}

// ---- 绘制 ----
// 样式：深色圆角背景板（不透明度可调，默认 100%）+「小球 + 斜体彩色文字」。
//   配色 = 用户在设置里选的颜色（文字 / 描边 / 状态灯），状态灯：未运行灰 → 运行中变色。
// 用 UpdateLayeredWindow 逐像素 alpha，才能真正做到半透明背景。
// 判断点 (x,y) 是否在圆角矩形内（手绘背景板 / 命中区域用）
static bool InRound(int x, int y, int W, int H, int r) {
    if (x < 0 || y < 0 || x >= W || y >= H) return false;
    if (r < 1) return true;
    int cx = x, cy = y;
    if (cx < r) cx = r; if (cx > W - 1 - r) cx = W - 1 - r;
    if (cy < r) cy = r; if (cy > H - 1 - r) cy = H - 1 - r;
    int dx = x - cx, dy = y - cy;
    return dx * dx + dy * dy <= r * r;
}
// 背景板颜色：接近黑的底色 + 15% 配色调性（和主界面深色卡片一个感觉）
static COLORREF OvPanelColor() {
    int r = GetRValue(g_ovColor), g = GetGValue(g_ovColor), b = GetBValue(g_ovColor);
    return RGB(12 + r * 0.15, 12 + g * 0.15, 14 + b * 0.15);
}
static int OvPanelAlpha(bool edit) {
    int a = g_ovOpacity * 255 / 100;
    if (edit && a < 70) a = 70;   // 调整位置模式：保证整块区域都能被鼠标抓到
    return a;
}
// 在内容位图上合成背景板：圆角矩形内、还没被文字/小球占用的像素填背景色
static void OvBlendPanel(void *bits, int W, int H, bool edit) {
    int pa = OvPanelAlpha(edit);
    if (pa <= 0) return;
    COLORREF pc = OvPanelColor();
    BYTE pb = GetBValue(pc), pg = GetGValue(pc), pr = GetRValue(pc);
    int rad = OvPx(14);
    unsigned char *p = (unsigned char *)bits;
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++, p += 4) {
            if (p[3] != 0) continue;              // 内容像素（文字/描边/小球）不动
            if (!InRound(x, y, W, H, rad)) continue;
            p[0] = pb; p[1] = pg; p[2] = pr; p[3] = (BYTE)pa;
        }
    }
}
// 内容层：描边 + 小球 + 文字（先描深色再画本色，浅背景上也看得清）
static void OvDrawContent(HDC mdc, int W, int H, bool edit) {
    COLORREF COL   = g_ovColor;
    COLORREF COL2  = RGB(GetRValue(COL) * 0.72, GetGValue(COL) * 0.72, GetBValue(COL) * 0.72);
    const COLORREF BALL_OFF = RGB(140, 140, 152);   // 未运行：灰色小球
    const COLORREF SHADOW   = RGB(14, 14, 16);      // 细描边，保证浅色背景上也看得清

    // 描边：只在「📍 位置」调整模式画虚线框，平时完全无边框
    if (edit) {
        HPEN bp = CreatePen(PS_DOT, OvPx(2), COL);
        HGDIOBJ oa = SelectObject(mdc, bp);
        HGDIOBJ ob = SelectObject(mdc, GetStockObject(NULL_BRUSH));
        RoundRect(mdc, OvPx(1), OvPx(1), W - OvPx(1), H - OvPx(1), OvPx(16), OvPx(16));
        SelectObject(mdc, oa); SelectObject(mdc, ob);
        DeleteObject(bp);
    }

    // ---- 小球：状态灯 ----
    bool run = g_running;
    int padX = OvPx(12);
    int r1Top = OvPx(10), r1H = OvPx(40);
    int dot = OvPx(17);
    int dotX = padX, dotY = r1Top + (r1H - dot) / 2;
    COLORREF ball = run ? COL : BALL_OFF;
    HBRUSH dotB = CreateSolidBrush(ball);
    HPEN dotP = CreatePen(PS_SOLID, 1, ball);
    HGDIOBJ o5 = SelectObject(mdc, dotB), o6 = SelectObject(mdc, dotP);
    Ellipse(mdc, dotX, dotY, dotX + dot, dotY + dot);
    SelectObject(mdc, o5); SelectObject(mdc, o6);
    DeleteObject(dotB); DeleteObject(dotP);

    auto shadowText = [&](const std::wstring &s, RECT r, UINT fmt, COLORREF col) {
        RECT rs = r;
        OffsetRect(&rs, OvPx(1), OvPx(1));
        SetTextColor(mdc, SHADOW);
        DrawTextW(mdc, s.c_str(), -1, &rs, fmt);
        SetTextColor(mdc, col);
        DrawTextW(mdc, s.c_str(), -1, &r, fmt);
    };

    // ---- 主文字（斜体，字号加大）----
    int tx = dotX + dot + OvPx(9);
    HGDIOBJ of = SelectObject(mdc, g_ovFontBig);
    RECT r1 = { tx, r1Top, W - padX, r1Top + r1H };
    shadowText(run ? L"连点中" : L"已暂停", r1,
               DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX, COL);

    // ---- 次文字：热键 + 任务数 ----
    SelectObject(mdc, g_ovFontSmall);
    RECT r2 = { padX, OvPx(54), W - padX, OvPx(78) };
    if (edit) {
        shadowText(L"拖动我 · 再点「✓ 完成」", r2,
                   DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS, COL);
    } else {
        LockTasks(); int n = (int)g_tasks.size(); UnlockTasks();
        std::wstring sub = L"热键 " + (g_hotkeyName.empty() ? BuildHotkeyName() : g_hotkeyName)
                         + L" · " + std::to_wstring(n) + L" 个任务";
        shadowText(sub, r2, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS, COL2);
    }
    SelectObject(mdc, of);
}

static void OvPush(HWND h, HDC mdc, int W, int H) {
    POINT ptSrc = { 0, 0 }, ptDst = { 0, 0 };
    SIZE sz = { W, H };
    BLENDFUNCTION bf = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
    RECT wr;
    if (GetWindowRect(h, &wr)) { ptDst.x = wr.left; ptDst.y = wr.top; }
    HDC wdc = GetDC(h);
    UpdateLayeredWindow(h, wdc, &ptDst, &sz, mdc, &ptSrc, 0, &bf, ULW_ALPHA);
    ReleaseDC(h, wdc);
}

static void OvRender(HWND h) {
    int W = OvW(), H = OvH();
    HDC screen = GetDC(nullptr);
    HDC mdc = CreateCompatibleDC(screen);
    BITMAPINFO bi;
    ZeroMemory(&bi, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = W;
    bi.bmiHeader.biHeight = -H;          // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void *bits = nullptr;
    HBITMAP bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp || !bits) { DeleteDC(mdc); ReleaseDC(nullptr, screen); return; }
    HGDIOBJ oldBmp = SelectObject(mdc, bmp);
    SetBkMode(mdc, TRANSPARENT);

    OvDrawContent(mdc, W, H, g_overlayEdit);

    // ---- alpha：内容不透明；圆角矩形内其余像素 = 背景板（可调不透明度） ----
    unsigned char *p = (unsigned char *)bits;
    for (size_t i = 0; i < (size_t)W * H; i++, p += 4)
        p[3] = (p[0] || p[1] || p[2]) ? 255 : 0;
    OvBlendPanel(bits, W, H, g_overlayEdit);

    OvPush(h, mdc, W, H);

    SelectObject(mdc, oldBmp);
    DeleteObject(bmp);
    DeleteDC(mdc);
    ReleaseDC(nullptr, screen);
}

// ---- 连点列表悬浮窗：把当前任务列表原样摆在桌面上 ----
static void OvListRender(HWND h) {
    int W = OvLW(), H = OvLH();
    HDC screen = GetDC(nullptr);
    HDC mdc = CreateCompatibleDC(screen);
    BITMAPINFO bi;
    ZeroMemory(&bi, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = W;
    bi.bmiHeader.biHeight = -H;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void *bits = nullptr;
    HBITMAP bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp || !bits) { DeleteDC(mdc); ReleaseDC(nullptr, screen); return; }
    HGDIOBJ oldBmp = SelectObject(mdc, bmp);
    SetBkMode(mdc, TRANSPARENT);

    COLORREF COL  = g_ovColor;
    COLORREF TXT  = RGB(235, 235, 240);
    COLORREF DIMC = RGB(160, 160, 172);
    const COLORREF SHADOW = RGB(14, 14, 16);

    // 描边：只在「📍 位置」调整模式画虚线框
    if (g_listEdit) {
        HPEN bp = CreatePen(PS_DOT, OvPx(2), COL);
        HGDIOBJ oa = SelectObject(mdc, bp);
        HGDIOBJ ob = SelectObject(mdc, GetStockObject(NULL_BRUSH));
        RoundRect(mdc, OvPx(1), OvPx(1), W - OvPx(1), H - OvPx(1), OvPx(16), OvPx(16));
        SelectObject(mdc, oa); SelectObject(mdc, ob);
        DeleteObject(bp);
    }

    auto shadowText = [&](const std::wstring &s, RECT r, UINT fmt, COLORREF col, HFONT f) {
        HGDIOBJ of0 = SelectObject(mdc, f);
        RECT rs = r;
        OffsetRect(&rs, OvPx(1), OvPx(1));
        SetTextColor(mdc, SHADOW);
        DrawTextW(mdc, s.c_str(), -1, &rs, fmt);
        SetTextColor(mdc, col);
        DrawTextW(mdc, s.c_str(), -1, &r, fmt);
        SelectObject(mdc, of0);
    };

    // 标题行
    {
        std::wstring ttl = g_running ? L"连点列表 · 运行中" : L"连点列表";
        RECT rt = { OvPx(14), OvPx(10), W - OvPx(14), OvPx(32) };
        shadowText(ttl, rt, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX, COL, g_lfTitle);
    }
    // 任务行
    std::vector<Task> snap;
    LockTasks(); snap = g_tasks; UnlockTasks();
    if (snap.empty()) {
        RECT rl = { OvPx(14), OvPx(36), W - OvPx(14), H - OvPx(8) };
        shadowText(L"暂无任务 · 在主界面添加", rl,
                   DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS, DIMC, g_lfEmpty);
    } else {
        int y = OvPx(36);
        int max = (int)snap.size(); if (max > 8) max = 8;
        for (int i = 0; i < max; i++) {
            const Task &t = snap[i];
            // 优先用前端传来的按键显示名（和主界面完全一致，避免 GDI 侧名字对不上出乱码）
            std::wstring key = t.disp.empty() ? GetKeyName((WORD)t.vk) : t.disp;
            wchar_t line[160];
            if (t.fixed)
                swprintf(line, 160, L"%d. %ls @%d,%d%s · %dms×%d", i + 1, key.c_str(), t.fx, t.fy,
                        t.back ? L" 回原位" : L"", t.itv, t.cnt);
            else
                swprintf(line, 160, L"%d. %ls · %dms ×%d", i + 1, key.c_str(), t.itv, t.cnt);
            RECT rl = { OvPx(14), y, W - OvPx(14), y + OvPx(20) };
            shadowText(line, rl, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS,
                       g_running ? TXT : DIMC, g_lfItem);
            y += OvPx(22);
        }
        if ((int)snap.size() > 8) {
            RECT rl = { OvPx(14), y, W - OvPx(14), y + OvPx(18) };
            shadowText(L"…", rl, DT_LEFT | DT_VCENTER | DT_SINGLELINE, DIMC, g_lfItem);
        }
    }

    unsigned char *p = (unsigned char *)bits;
    for (size_t i = 0; i < (size_t)W * H; i++, p += 4)
        p[3] = (p[0] || p[1] || p[2]) ? 255 : 0;
    OvBlendPanel(bits, W, H, g_listEdit);

    OvPush(h, mdc, W, H);

    SelectObject(mdc, oldBmp);
    DeleteObject(bmp);
    DeleteDC(mdc);
    ReleaseDC(nullptr, screen);
}

static void OvApplyMouseMode() {
    auto apply = [](HWND h, bool edit) {
        if (!h) return;
        LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
        if (edit) ex &= ~WS_EX_TRANSPARENT;   // 调整模式：能接收鼠标
        else      ex |= WS_EX_TRANSPARENT;    // 平时：点击穿透
        ex |= WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED;
        SetWindowLongPtrW(h, GWL_EXSTYLE, ex);
        SetWindowPos(h, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    };
    apply(g_overlay, g_overlayEdit);
    apply(g_listOv, g_listEdit);
}

static LRESULT CALLBACK OvWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    bool isList = (h == g_listOv);
    bool edit = isList ? g_listEdit : g_overlayEdit;
    switch (m) {
        case WM_PAINT: {
            PAINTSTRUCT ps;
            BeginPaint(h, &ps);      // 只为验证更新区，画面由 UpdateLayeredWindow 直接推送
            EndPaint(h, &ps);
            if (isList) OvListRender(h); else OvRender(h);
            return 0;
        }
        case WM_ERASEBKGND: return 1;
        case WM_OV_REFRESH:
            SetWindowPos(h, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            if (isList) OvListRender(h); else OvRender(h);
            return 0;
        case WM_NCHITTEST:
            return edit ? HTCAPTION : HTTRANSPARENT;
        case WM_MOVING: {
            RECT *r = (RECT *)l, wa;
            WorkArea(wa);
            int ww = r->right - r->left, hh = r->bottom - r->top;
            if (r->left < wa.left)   { r->left = wa.left;      r->right = r->left + ww; }
            if (r->top < wa.top)     { r->top = wa.top;         r->bottom = r->top + hh; }
            if (r->right > wa.right) { r->right = wa.right;     r->left = r->right - ww; }
            if (r->bottom > wa.bottom) { r->bottom = wa.bottom; r->top = r->bottom - hh; }
            return TRUE;
        }
        case WM_EXITSIZEMOVE: {
            RECT r;
            if (GetWindowRect(h, &r)) {
                if (isList) { g_ov2X = r.left; g_ov2Y = r.top; }
                else        { g_ovX  = r.left; g_ovY  = r.top; }
                SaveOverlayCfg();
            }
            return 0;
        }
    }
    return DefWindowProcW(h, m, w, l);
}

static void RefreshOverlay() {
    if (g_overlay && (g_overlayOn || g_overlayEdit))
        PostMessageW(g_overlay, WM_OV_REFRESH, 0, 0);
    if (g_listOv && ((g_overlayOn && g_listOn) || g_listEdit)) {
        // 任务数变了 → 列表窗高度跟着变
        SetWindowPos(g_listOv, HWND_TOPMOST, 0, 0, OvLW(), OvLH(),
                     SWP_NOMOVE | SWP_NOACTIVATE);
        PostMessageW(g_listOv, WM_OV_REFRESH, 0, 0);
    }
}

// 统一摆放/显示两个悬浮窗：
//   主悬浮窗   = 开着 或 正在调整位置 → 显示（没开过也有默认坐标）
//   列表悬浮窗 = （主悬浮窗开着 且 用户开了列表）或 正在调整位置 → 显示
// 「调整位置」对没打开的悬浮窗同样有效：临时显示出来供拖动，松手/完成后按开关状态收回。
static void ApplyOverlayWindows() {
    auto placeOne = [&](HWND h, bool show, int &sx, int &sy,
                        int w, int hgt, void (*defPos)(int &, int &)) {
        if (!h) return;
        if (show) {
            int x = sx, y = sy;
            if (x < 0 || y < 0) defPos(x, y);
            RECT wa; WorkArea(wa);
            if (x < wa.left) x = wa.left;
            if (y < wa.top)  y = wa.top;
            if (x + w > wa.right)  x = wa.right - w;
            if (y + hgt > wa.bottom) y = wa.bottom - hgt;
            sx = x; sy = y;
            SetWindowPos(h, HWND_TOPMOST, x, y, w, hgt, SWP_NOACTIVATE | SWP_SHOWWINDOW);
            PostMessageW(h, WM_OV_REFRESH, 0, 0);
        } else {
            ShowWindow(h, SW_HIDE);
        }
    };
    placeOne(g_overlay, g_overlayOn || g_overlayEdit, g_ovX, g_ovY, OvW(), OvH(), OverlayDefaultPos);
    placeOne(g_listOv, (g_overlayOn && g_listOn) || g_listEdit, g_ov2X, g_ov2Y, OvLW(), OvLH(), ListDefaultPos);
    OvApplyMouseMode();
}

static void ShowOverlay(bool on) {
    g_overlayOn = on;
    if (!on) g_overlayEdit = false;   // 关掉主悬浮窗时退出调整模式
    ApplyOverlayWindows();
    SaveOverlayCfg();
}

// 📍 位置：一次调整两个悬浮窗（没打开的也会临时显示出来供拖动，✓ 完成后收回）
static void SetOverlayEdit(bool on) {
    g_overlayEdit = on;
    g_listEdit = on;
    ApplyOverlayWindows();
    if (g_overlay)   InvalidateRect(g_overlay, nullptr, FALSE);
    if (g_listOv)    InvalidateRect(g_listOv, nullptr, FALSE);
}

static void CreateOverlay() {
    g_ovDpi = (int)SystemDpiNow();
    WNDCLASSEXW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = OvWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"FeigeOverlayClass";
    wc.hCursor = LoadCursor(nullptr, IDC_SIZEALL);
    RegisterClassExW(&wc);

    // 斜体（第 6 个参数 TRUE）—— 悬浮窗的字要倾斜，字号往大走
    g_ovFontBig   = CreateFontW(-OvPx(26), 0, 0, 0, FW_BOLD, TRUE, 0, 0, DEFAULT_CHARSET,
                                0, 0, CLEARTYPE_QUALITY, 0, L"Microsoft YaHei UI");
    g_ovFontSmall = CreateFontW(-OvPx(15), 0, 0, 0, FW_NORMAL, TRUE, 0, 0, DEFAULT_CHARSET,
                                0, 0, CLEARTYPE_QUALITY, 0, L"Microsoft YaHei UI");
    // 列表悬浮窗字体
    g_lfTitle = CreateFontW(-OvPx(15), 0, 0, 0, FW_BOLD, TRUE, 0, 0, DEFAULT_CHARSET,
                            0, 0, CLEARTYPE_QUALITY, 0, L"Microsoft YaHei UI");
    g_lfItem  = CreateFontW(-OvPx(13), 0, 0, 0, FW_NORMAL, FALSE, 0, 0, DEFAULT_CHARSET,
                            0, 0, CLEARTYPE_QUALITY, 0, L"Microsoft YaHei UI");
    g_lfEmpty = CreateFontW(-OvPx(13), 0, 0, 0, FW_NORMAL, TRUE, 0, 0, DEFAULT_CHARSET,
                            0, 0, CLEARTYPE_QUALITY, 0, L"Microsoft YaHei UI");

    DWORD ovEx = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT;
    g_overlay = CreateWindowExW(ovEx, L"FeigeOverlayClass", L"连点器状态", WS_POPUP,
                                0, 0, OvW(), OvH(), nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    g_listOv = CreateWindowExW(ovEx, L"FeigeOverlayClass", L"连点器任务列表", WS_POPUP,
                               0, 0, OvLW(), OvLH(), nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    // 背景半透明靠逐像素 alpha（UpdateLayeredWindow），不需要 SetLayeredWindowAttributes；
    // 也不再设窗口 region —— 圆角由 alpha 直接体现，否则会把 1px 描边裁掉。
    OvRender(g_overlay);
    OvListRender(g_listOv);

    // 定点标记窗口：8 个小圆圈窗口，平时隐藏
    WNDCLASSEXW mc; ZeroMemory(&mc, sizeof(mc));
    mc.cbSize = sizeof(mc);
    mc.lpfnWndProc = MarkWndProc;
    mc.hInstance = GetModuleHandleW(nullptr);
    mc.lpszClassName = L"FeigeMarkClass";
    RegisterClassExW(&mc);
    for (int i = 0; i < 8; i++) {
        // 注意：不能带 WS_EX_TRANSPARENT（它会让鼠标消息直接穿透、圆圈根本收不到按下）；
        // 平时穿透由 WM_NCHITTEST 返回 HTTRANSPARENT 实现，「设置位置」开启时改为 HTCLIENT 即可拖动
        g_marks[i] = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT,
            L"FeigeMarkClass", L"", WS_POPUP,
            0, 0, MarkW(), MarkW(), nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    }
    g_marksMade = true;
}

// ---------------- 取点：拦截下一次鼠标点击，记录坐标（这次点击不再传下去） ----------------
// 用 WH_MOUSE_LL 低级钩子：在左/中/右键「按下」时拿到坐标并 return 1，
// 这样这次点击不会真的点到游戏 / 界面里，只是被我们用来选位置。
static HHOOK g_mouseHook = nullptr;
static volatile bool g_pickActive = false;

static LRESULT CALLBACK PickMouseProc(int nCode, WPARAM w, LPARAM l) {
    if (nCode >= 0 && g_pickActive &&
        (w == WM_LBUTTONDOWN || w == WM_RBUTTONDOWN || w == WM_MBUTTONDOWN)) {
        MSLLHOOKSTRUCT *s = (MSLLHOOKSTRUCT *)l;
        int x = s->pt.x, y = s->pt.y;
        g_pickActive = false;                     // 只取一次
        std::string js = "window.__onPosPicked&&window.__onPosPicked(" +
                         std::to_string(x) + "," + std::to_string(y) + ")";
        if (g_w) g_w->dispatch([js] { g_w->eval(js); });
        return 1;                                 // 拦截：这次点击到此为止
    }
    return CallNextHookEx(g_mouseHook, nCode, w, l);
}
static DWORD WINAPI PickThread(LPVOID) {
    Sleep(250);     // 等「设置位置」按钮那只手完全松开，避免把自己那一下也吃掉
    g_mouseHook = SetWindowsHookExW(WH_MOUSE_LL, PickMouseProc, GetModuleHandleW(nullptr), 0);
    if (!g_mouseHook) {
        g_pickActive = false;
        std::string js = "window.__onPosCancel&&window.__onPosCancel()";
        if (g_w) g_w->dispatch([js] { g_w->eval(js); });
        return 0;
    }
    MSG msg;
    DWORD t0 = GetTickCount();
    while (g_pickActive) {
        if (GetTickCount() - t0 > 60000) break;       // 60 秒没点就自动取消
        if (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessage(&msg); }
        else Sleep(10);
    }
    UnhookWindowsHookEx(g_mouseHook);
    g_mouseHook = nullptr;
    if (g_pickActive) {                                // 超时退出 → 通知界面
        g_pickActive = false;
        std::string js = "window.__onPosCancel&&window.__onPosCancel()";
        if (g_w) g_w->dispatch([js] { g_w->eval(js); });
    }
    return 0;
}

// ---------------- 关闭 ----------------
// 自己接管 WM_CLOSE / WM_DESTROY：
// webview.h 的窗口过程在某些情况下不会投递 WM_QUIT，消息循环就永远等下去，
// 结果是「窗口没了但进程还在」——占内存、占着 wv2data 锁，还会让下次启动被单实例锁挡住。
static WNDPROC g_origProc = nullptr;
static LRESULT CALLBACK AppWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    LRESULT r = g_origProc ? CallWindowProcW(g_origProc, h, m, w, l)
                           : DefWindowProcW(h, m, w, l);
    if (m == WM_CLOSE || m == WM_DESTROY) PostQuitMessage(0);
    return r;
}

static void CloseApp() {
    if (g_hwnd) DestroyWindow(g_hwnd);
    PostQuitMessage(0);
}

// 结束其他同名进程（只在「上一个实例卡死成没有窗口的后台进程」时调用）。
// 那种进程会一直占着 wv2data，导致新实例初始化卡住 → 必须把它清掉。
static void KillOtherInstances() {
    DWORD me = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    PROCESSENTRY32W pe;
    ZeroMemory(&pe, sizeof(pe));
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (pe.th32ProcessID == me) continue;
            if (_wcsicmp(pe.szExeFile, L"FeigeSuperClicker.exe") != 0) continue;
            HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, pe.th32ProcessID);
            if (h) { TerminateProcess(h, 0); CloseHandle(h); }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    Sleep(800);   // 等它把 WebView2 用户数据目录放掉
}

int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int) {
    // PCL2 式命令行内存优化：以管理员权限带 --memory 启动的实例只清理一次就退出
    LPWSTR cmdline = GetCommandLineW();
    if (cmdline && wcsstr(cmdline, L"--memory")) {
        OptimizeMemory(false);
        return 0;
    }

    // 把系统定时器精度提到 1ms：默认 Sleep 粒度约 15.6ms，
    // 会让「按键间隔 100ms」实际变成 115ms 左右（连点明显偏慢）。
    timeBeginPeriod(1);

    InitializeCriticalSection(&g_taskCs);   // 必须在任何 LockTasks / 建线程之前

    // 单实例：第二个实例拿不到同一 WebView2 用户数据目录，只会变成没窗口的残留进程。
    // 但只有当“上一个实例确实还有窗口”时才激活它并退出自己；
    // 找不到窗口（上一个已经是残留空壳）就照常启动，否则双击会像没反应。
    CreateMutexW(nullptr, TRUE, L"FeigeSuperClicker_SingleInstance_v1");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND prev = FindWindowW(nullptr, L"连点器 飞哥-超级优化");
        if (prev) {
            ShowWindow(prev, SW_RESTORE);
            SetForegroundWindow(prev);
            return 0;
        }
        // mutex 在、窗口却不在 → 上一个实例卡死了（占着 wv2data），清掉它再自己起
        KillOtherInstances();
    }

    // 先把老版本的散落数据（configs\ / config.json / wv2data\）搬进 data\，再设用户数据目录
    MigrateDataLayout();

    // 专属 WebView2 用户数据目录（放在 data\webview2），避免与其他 WebView2 程序/残留实例抢锁导致白屏
    SetEnvironmentVariableW(L"WEBVIEW2_USER_DATA_FOLDER", (DataDir() + L"webview2").c_str());

    webview::webview w(false);
    g_w = &w;
    g_hwnd = (HWND)w.window();
    // 无边框：去掉原生标题栏/边框/系统菜单，标题栏由 HTML 渲染
    if (g_hwnd) {
        LONG st = GetWindowLong(g_hwnd, GWL_STYLE);
        st &= ~(WS_CAPTION | WS_THICKFRAME | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX);
        SetWindowLong(g_hwnd, GWL_STYLE, st);
        SetWindowPos(g_hwnd, NULL, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
        int cp = DWMWCP_ROUND; // 圆角（Win11）
        DwmSetWindowAttribute(g_hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &cp, sizeof(int));
        // 接管窗口过程，保证关闭时一定退出进程（见 AppWndProc）
        g_origProc = (WNDPROC)SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, (LONG_PTR)AppWndProc);
    }
    w.set_title("连点器 飞哥-超级优化");
    w.set_size(1060, 900, WEBVIEW_HINT_FIXED);

    // 悬浮窗：先读 config.json 里的开关/坐标，再建窗口（和主窗口同一线程 → 同一个消息循环）
    LoadOverlayCfg();
    CreateOverlay();
    ShowOverlay(g_overlayOn);

    w.bind("capture", [](std::string args) -> std::string {
        BeginCapture(firstArg(args)); return "";
    });
    // 界面上的任务 / 热键一有变化就同步给 C++，
    // 这样“热键直接启动”才有效（否则 g_tasks 一直是空的）
    w.bind("syncState", [](std::string args) -> std::string {
        ParsePayload(firstArg(args)); return "null";
    });
    w.bind("startClicking", [](std::string args) -> std::string {
        ParsePayload(firstArg(args));
        if (!HasTasks()) return JsStr("empty");   // 没有可用任务就不空转
        StartEngine();
        return JsStr("ok");
    });
    w.bind("setRunning", [](std::string args) -> std::string {
        if (ArgsMeanStop(args)) { g_running = false; RefreshOverlay(); }
        return "null";
    });
    // 悬浮窗：开关 / 是否处于「调整位置」模式 / 当前状态（界面初始化时读）
    w.bind("setOverlay", [](std::string args) -> std::string {
        ShowOverlay(ArgIsOn(args));
        return "null";
    });
    w.bind("setOverlayEdit", [](std::string args) -> std::string {
        SetOverlayEdit(ArgIsOn(args));
        return "null";
    });
    w.bind("overlayState", [](std::string) -> std::string {
        return JsStr(g_overlayOn ? "1" : "0");
    });
    // 诊断：坐标处是哪个窗口（类名 | 标题 | 进程），用来判断后台投递能不能生效
    w.bind("probeWindow", [](std::string args) -> std::string {
        auto v = extractStrings(args);
        int x = v.size() >= 1 ? atoi(v[0].c_str()) : 0;
        int y = v.size() >= 2 ? atoi(v[1].c_str()) : 0;
        return JsStr(ProbeWindowAt(x, y));
    });
    // 记住/读取上一次使用的方案名（下次启动自动选中它）
    w.bind("setLastPlan", [](std::string args) -> std::string {
        g_lastPlan = stripQuotes(firstArg(args));
        SaveOverlayCfg();
        return "null";
    });
    w.bind("getLastPlan", [](std::string) -> std::string { return JsStr(g_lastPlan); });
    // 悬浮窗设置弹窗：读当前配色 / 背景不透明度 / 列表悬浮窗开关 → "R,G,B,opacity,listOn,mainOn"
    w.bind("getOverlayCfg", [](std::string) -> std::string {
        std::string s = ColorToStr(g_ovColor);
        s += "," + std::to_string(g_ovOpacity);
        s += g_listOn ? ",1" : ",0";
        s += g_overlayOn ? ",1" : ",0";
        s += g_markerOn ? ",1" : ",0";
        return JsStr(s);
    });
    // 设置弹窗：定点标记（圆圈+序号）开关
    w.bind("setMarker", [](std::string args) -> std::string {
        g_markerOn = ArgIsOn(args);
        SaveOverlayCfg();
        UpdateMarkers();
        return "null";
    });
    // 「设置位置」打开时让屏幕上的小圆圈可拖动（不写盘、默认关）
    w.bind("setMarkerDrag", [](std::string args) -> std::string {
        g_markerDragOn = ArgIsOn(args);
        if (!g_markerDragOn) { g_markerDragging = -1; g_markerDragTask = -1; }
        SetMarksHit(g_markerDragOn);
        UpdateMarkers();
        return "null";
    });
    // 拖动取色器/滑条时的高频路径：只改内存并重绘，绝不写盘（写盘由前端防抖后调 setOverlayStyle）
    w.bind("setOverlayStyleLive", [](std::string args) -> std::string {
        auto v = extractStrings(args);
        if (v.size() >= 1 && !v[0].empty()) ParseColorStr(v[0], g_ovColor);
        if (v.size() >= 2 && !v[1].empty()) {
            int op = atoi(v[1].c_str());
            if (op < 0) op = 0; if (op > 100) op = 100;
            g_ovOpacity = op;
        }
        RefreshOverlay();
        return "null";
    });
    // 设置弹窗：改配色 / 背景不透明度（停下来之后真正落盘）
    w.bind("setOverlayStyle", [](std::string args) -> std::string {
        auto v = extractStrings(args);
        if (v.size() >= 1 && !v[0].empty()) ParseColorStr(v[0], g_ovColor);
        if (v.size() >= 2 && !v[1].empty()) {
            int op = atoi(v[1].c_str());
            if (op < 0) op = 0; if (op > 100) op = 100;
            g_ovOpacity = op;
        }
        SaveOverlayCfg();
        RefreshOverlay();
        UpdateMarkers();          // 颜色定下来了，标记跟着换成新配色
        return "null";
    });
    // 设置弹窗：连点列表悬浮窗开关（显示还要求主悬浮窗开着，见 ApplyOverlayWindows）
    w.bind("setListOverlay", [](std::string args) -> std::string {
        g_listOn = ArgIsOn(args);
        ApplyOverlayWindows();
        SaveOverlayCfg();
        return "null";
    });
    // 「设置位置」：装钩子，等下一次鼠标点击 → 取坐标并拦截这次点击
    w.bind("pickMousePos", [](std::string) -> std::string {
        if (g_pickActive) return JsStr("busy");
        g_pickActive = true;
        CreateThread(nullptr, 0, PickThread, nullptr, 0, nullptr);
        return JsStr("ok");
    });
    w.bind("cancelPickPos", [](std::string) -> std::string {
        g_pickActive = false;
        return "null";
    });
    // 「设置位置」倒计时结束 → 取当前鼠标坐标（只读，不碰鼠标，备用方式）
    w.bind("getMousePos", [](std::string) -> std::string {
        POINT p; GetCursorPos(&p);
        return JsStr(std::to_string(p.x) + "," + std::to_string(p.y));
    });
    // 全局鼠标位置 + 左键状态：用于「设置位置」时跨窗口拖动设定定点坐标
    w.bind("getMouseState", [](std::string) -> std::string {
        POINT p; GetCursorPos(&p);
        int down = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) ? 1 : 0;
        return JsStr(std::to_string(p.x) + "," + std::to_string(p.y) + "," + std::to_string(down));
    });
    w.bind("getSysInfo", [](std::string) -> std::string { return JsStr(GetSysInfo()); });
    w.bind("getScreenSize", [](std::string) -> std::string {
        return JsStr(std::to_string(GetSystemMetrics(SM_CXSCREEN)) + "," +
                     std::to_string(GetSystemMetrics(SM_CYSCREEN)));
    });
    // 1.2：内存优化（后台执行，完成后回 UI 线程提示，避免卡界面）
    w.bind("optimizeMemory", [](std::string) -> std::string {
        std::thread([]() {
            std::string res = OptimizeMemory();
            if (g_w) g_w->dispatch([res]() {
                if (g_w) g_w->eval("window.__onMemOptDone && window.__onMemOptDone(" + JsStr(res) + ");");
            });
        }).detach();
        return JsStr("");
    });
    // 1.2：感谢名单（读缓存 / 手动刷新，缓存 data\thanks_cache.txt）
    w.bind("getThanks", [](std::string) -> std::string {
        std::string cache = ReadFileUtf8(ThanksCachePath());
        if (cache.empty()) return JsStr("暂无缓存的感谢名单，可点「刷新」从网络获取。");
        return JsStr(cache);
    });
    w.bind("getThanksTime", [](std::string) -> std::string {
        return JsStr(ReadFileUtf8(ThanksTimePath()));
    });
    // 后台拉取，绝不能让 WinHTTP 阻塞 WebView2 的 UI 线程（否则点刷新就卡住）
    w.bind("refreshThanks", [](std::string) -> std::string {
        std::thread([]() {
            std::string fresh = RefreshThanksCache();
            std::string res = fresh;
            if (res.empty()) {
                res = ReadFileUtf8(ThanksCachePath());
                if (res.empty()) res = "网络获取失败，暂无缓存名单。";
            }
            if (g_w) g_w->dispatch([res]() {
                if (g_w) g_w->eval("window.__onThanksRefreshed && window.__onThanksRefreshed(" + JsStr(res) + ");");
            });
        }).detach();
        return JsStr("");
    });
    w.bind("listConfigs", [](std::string) -> std::string { return JsStr(ListConfigs()); });
    w.bind("saveConfig", [](std::string args) -> std::string {
        EnsureCfgDir();
        auto v = parseJsonArgs(args);
        if (v.size() < 2) return "";
        std::string name = v[0];
        std::string payload = v[1];   // 完整的方案 JSON（已反转义）
        WriteFileUtf8(CfgPath(name), payload);
        return "";
    });
    w.bind("loadConfig", [](std::string args) -> std::string {
        std::string name = stripQuotes(firstArg(args));
        return JsStr(ReadFileUtf8(CfgPath(name)));
    });
    w.bind("deleteConfig", [](std::string args) -> std::string {
        std::string name = stripQuotes(firstArg(args));
        DeleteFileW(CfgPath(name).c_str());
        return "";
    });
    // 保存方案列表的显示顺序（方案行拖动排序后调用）
    w.bind("savePlanOrder", [](std::string args) -> std::string {
        EnsureCfgDir();
        auto v = parseJsonArgs(args);
        // params 是 [names]，json_parse 取出后仍带一层数组括号 → 再解一层
        if (v.size() == 1 && !v[0].empty() && v[0][0] == '[')
            v = parseJsonArgs(v[0]);
        std::string data;
        for (size_t i = 0; i < v.size(); i++) { data += v[i]; data += "\n"; }
        WriteFileUtf8(OrderPath(), data);
        return "null";
    });
    // 生成一个不重名的默认方案名：方案1、方案2 ……（以磁盘上是否已有该 .fcfg 为准跳过）
    w.bind("nextPlanName", [](std::string args) -> std::string {
        std::string prefix = stripQuotes(firstArg(args));
        if (prefix.empty()) prefix = "方案";
        for (int n = 1; n <= 9999; n++) {
            std::string nm = prefix + std::to_string(n);
            if (GetFileAttributesW(CfgPath(nm).c_str()) == INVALID_FILE_ATTRIBUTES)
                return JsStr(nm);
        }
        return JsStr(prefix + "1");
    });
    // 另存为：弹出系统「另存为」对话框，把当前方案内容复制一份到你选的位置（用于发给朋友）。
    // 对话框必须在工作线程里弹：同步绑定跑在 WebView2 的 UI 线程上，
    // 在那里弹模态框会把浏览器线程堵死。
    w.bind("exportConfig", [](std::string args) -> std::string {
        auto v = parseJsonArgs(args);
        std::string defName = v.size() ? v[0] : std::string("配置");
        std::string payload = v.size() > 1 ? v[1] : std::string();
        std::thread([defName, payload]() {
            wchar_t file[MAX_PATH] = {0};
            std::wstring def = Utf8ToW(defName) + L".fcfg";
            wcsncpy(file, def.c_str(), MAX_PATH - 1);
            OPENFILENAMEW ofn = {0};
            ofn.lStructSize = sizeof(ofn);
            ofn.hwndOwner   = g_hwnd;
            ofn.lpstrFilter = L"连点方案 (*.fcfg)\0*.fcfg\0所有文件 (*.*)\0*.*\0";
            ofn.lpstrFile   = file;
            ofn.nMaxFile    = MAX_PATH;
            ofn.lpstrDefExt = L"fcfg";
            ofn.lpstrTitle  = L"另存为（可直接发给朋友）";
            ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_EXPLORER;
            bool ok = GetSaveFileNameW(&ofn) != 0;
            std::string note = "cancel";
            if (ok) {
                if (WriteFileUtf8(std::wstring(file), payload)) note = "ok";
                else note = "fail";
            }
            std::string js = "window.__onExported && window.__onExported('" + note + "')";
            if (g_w) g_w->dispatch([js] { g_w->eval(js); });
        }).detach();
        return JsStr("async");   // 立刻返回，UI 线程不被阻塞
    });
    // 方案文件是否已存在（新建方案时防止覆盖同名方案）
    w.bind("planExists", [](std::string args) -> std::string {
        std::string nm = stripQuotes(firstArg(args));
        if (nm.empty()) return JsStr("no");
        return JsStr(GetFileAttributesW(CfgPath(nm).c_str()) != INVALID_FILE_ATTRIBUTES ? "yes" : "no");
    });
    // 新建方案用的默认名：方案1、方案2 ……
    w.bind("nextPlanName", [](std::string args) -> std::string {
        std::string prefix = stripQuotes(firstArg(args));
        if (prefix.empty()) prefix = "方案";
        return JsStr(NextPlanName(prefix));
    });
    // 方案改名（「方案命名」= 当前方案名，改名后 .fcfg 文件也跟着改）
    w.bind("renameConfig", [](std::string args) -> std::string {
        auto v = parseJsonArgs(args);
        if (v.size() < 2) return JsStr("fail");
        return JsStr(RenameConfig(v[0], v[1]));
    });
    // 读取某个方案文件里保存的「启动 / 暂停按键」显示名（用于方案列表那一列）
    w.bind("planHotkey", [](std::string args) -> std::string {
        std::string name = stripQuotes(firstArg(args));
        std::string data = ReadFileUtf8(CfgPath(name));
        int vk = 0, c = 0, a = 0, s = 0;
        size_t nb = data.find_first_not_of(" \t\r\n");
        if (nb != std::string::npos && data[nb] == '{') {
            // v16 起方案文件是 JSON：{"hotkey":{...},"tasks":[...]} —— 只取 hotkey 那一段，
            // 不能全文找 "vk"，否则会读到 tasks 里任务的 vk。
            std::string seg = data;
            size_t hk = data.find("\"hotkey\"");
            if (hk != std::string::npos) {
                size_t to = data.find("\"tasks\"", hk);
                seg = (to == std::string::npos) ? data.substr(hk) : data.substr(hk, to - hk);
            }
            std::string dispS;
            JsonFindInt(seg, "vk", vk);
            JsonFindInt(seg, "ctrl", c);
            JsonFindInt(seg, "alt",  a);
            JsonFindInt(seg, "shift", s);
            if (JsonFindStr(seg, "display", dispS) && !dispS.empty() && vk != 0)
                return JsStr(dispS);                 // 界面上显示的就是这个名字，直接用
        } else {
            size_t p = data.find("HOTKEY|");
            if (p != std::string::npos) {
                std::string rest = data.substr(p + 7);
                std::string f[5]; int idx = 0;
                for (size_t i = 0; i < rest.size(); i++) {
                    char ch = rest[i];
                    if (ch == ';') break;
                    if (ch == '|') { if (++idx > 4) break; continue; }
                    f[idx] += ch;
                }
                vk = atoi(f[0].c_str()); c = atoi(f[1].c_str());
                a = atoi(f[2].c_str()); s = atoi(f[3].c_str());
            }
        }
        if (vk == 0) return JsStr(std::string("-"));
        std::wstring disp;
        if (c) disp += L"Ctrl+";
        if (a) disp += L"Alt+";
        if (s) disp += L"Shift+";
        disp += GetKeyName((WORD)vk);
        return JsStr(WToUtf8(disp));
    });
    w.bind("closeApp", [](std::string) -> std::string { CloseApp(); return ""; });
    w.bind("startDrag", [](std::string) -> std::string {
        if (g_hwnd) { ReleaseCapture(); SendMessage(g_hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0); }
        return "";
    });
    w.bind("minimize", [](std::string) -> std::string {
        if (g_hwnd) ShowWindow(g_hwnd, SW_MINIMIZE);
        return "";
    });

    // 所有绑定必须在导航之前注册：bind 会把 JS 垫片加入 document_start 注入队列，
    // 若先 set_html 再 bind，页面可能已经加载完，window.capture 等函数会未定义。
    w.set_html(LoadHtml());

    CreateThread(nullptr, 0, HotkeyThread, nullptr, 0, nullptr);
    // 启动看门狗：15 秒还没把窗口显示出来（多半是 wv2data 被别的实例占着），
    // 就明确提示并退出 —— 不要变成一个「没有窗口的后台进程」让人一脸问号。
    std::thread([]() {
        Sleep(15000);
        if (g_hwnd && !IsWindowVisible(g_hwnd)) {
            MessageBoxW(nullptr,
                L"界面初始化失败：WebView2 数据目录被占用。\n\n"
                L"请先在任务管理器里结束所有 FeigeSuperClicker.exe，再重新打开。",
                L"连点器 飞哥-超级优化", MB_ICONWARNING | MB_OK);
            ExitProcess(1);
        }
    }).detach();

    // 1.2：每次启动后台刷新一次网络感谢名单并缓存（失败保留上次缓存，不阻塞界面）
    std::thread(RefreshThanksWorker).detach();

    w.run();
    timeEndPeriod(1);
    // 消息循环一结束就立刻结束进程。
    // 不能让 ~webview() 去慢慢收尾：它要 Close() WebView2 控制器，那步实测会卡住，
    // 结果就是「窗口没了、进程还在」的后台残留（占内存、占 wv2data 锁、
    // 还会让下次启动卡在初始化里）。进程结束后系统会释放它持有的锁。
    ExitProcess(0);
}
