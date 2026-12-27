// 直接包含被测源码（把 WinMain 改名让 main 生效），验证 ParsePayload 真的能解析出任务。
// 纯控制台程序：不创建窗口、不碰鼠标、不发按键。
#include "webui_main.cpp"
#include <cstdio>

static int fails = 0;
static void check(bool ok, const char *what) {
    printf("%s  %s\n", ok ? "[OK]  " : "[FAIL]", what);
    if (!ok) fails++;
}

int main() {
    setbuf(stdout, NULL);   // 不缓冲，边跑边出结果
    InitializeCriticalSection(&g_taskCs);

    // 这是前端 buildPayload() 真实生成的格式：';' 分隔条目、'|' 分隔字段、没有换行
    const char *payload =
        "HOTKEY|121|0|0|0|1|F10;"
        "TASK|F13|\xE6\x89\x93\xE6\x80\xAA|124|0|0|0|100|3;"
        "TASK|Shift+A|\xE6\x8D\xA2\xE8\xA3\x85|65|0|0|1|250|2;"
        "TASK|\xE9\xBC\xA0\xE6\xA0\x87\xE5\x8F\xB3\xE9\x94\xAE||2|0|0|0|50|1;";

    ParsePayload(payload);

    printf("g_hotkeyVk=%d ctrl=%d alt=%d shift=%d loop=%d\ntasks=%d\n",
           g_hotkeyVk, g_hotkeyCtrl, g_hotkeyAlt, g_hotkeyShift, (int)g_loop,
           (int)g_tasks.size());

    check(g_tasks.size() == 3, "解析出 3 个任务（修复前恒为 0）");
    check(g_hotkeyVk == 121, "热键 vk = F10 (121)");
    check(g_loop == true, "循环执行 = 1");

    if (g_tasks.size() == 3) {
        check(g_tasks[0].vk == 124 && g_tasks[0].itv == 100 && g_tasks[0].cnt == 3, "任务1 = F13 / 100ms / 3次");
        check(g_tasks[1].vk == 65 && g_tasks[1].shift == 1 && g_tasks[1].itv == 250 && g_tasks[1].cnt == 2,
              "任务2 = Shift+A / 250ms / 2次");
        check(g_tasks[2].vk == 2 && g_tasks[2].itv == 50 && g_tasks[2].cnt == 1, "任务3 = 鼠标右键 / 50ms / 1次");
    }

    // 空任务表不应产生任务
    ParsePayload("HOTKEY|121|0|0|0|1|F10;");
    check(g_tasks.empty(), "没有 TASK 行时任务表为空");

    // 每个任务 vk 合法才收；vk=0 的行要丢掉
    ParsePayload("TASK|坏行||0|0|0|0|100|1;");
    check(g_tasks.empty(), "vk=0 的脏数据被丢弃");

    // ---- v11：TASK 带「固定位置点击」字段 fixed|fx|fy ----
    ParsePayload("TASK|\xE9\xBC\xA0\xE6\xA0\x87\xE5\xB7\xA6\xE9\x94\xAE||1|0|0|0|80|2|1|500|300;");
    check(g_tasks.size() == 1 && g_tasks[0].fixed == 1 && g_tasks[0].fx == 500 && g_tasks[0].fy == 300,
          "v11 定点字段 fixed=1 fx=500 fy=300 正确解析");
    // v15：第 12 段 back=1 → 点完弹回原处；省略 → 默认停在定点(0)
    ParsePayload("TASK|\\xE9\\xBC\\xA0\\xE6\\xA0\\x87\\xE5\\xB7\\xA6\\xE9\\x94\\xAE||1|0|0|0|80|2|1|500|300|1;");
    check(g_tasks.size() == 1 && g_tasks[0].back == 1, "back=1 → 点完弹回原处");
    // v1.1：第 13 段 hold（点击时长 ms）；省略时默认 10ms
    ParsePayload("TASK|hold||65|0|0|0|100|1|0|0|0|0|45;");
    check(g_tasks.size() == 1 && g_tasks[0].hold == 45, "点击时长 hold=45ms 正确解析");
    ParsePayload("TASK|old||65|0|0|0|100|1;");
    check(g_tasks.size() == 1 && g_tasks[0].hold == 10, "省略点击时长时默认 10ms");
    // v1.1：HOTKEY 第 7 段 loopCount（关闭循环执行后跑几轮）
    ParsePayload("HOTKEY|119|0|0|0|0|F8|7;");
    check(g_hotkeyVk == 119 && g_loop == false && g_loopCount == 7, "关闭循环 + 循环次数 7 轮正确解析");
    ParsePayload("HOTKEY|119|0|0|0|1|F8|3;");
    check(g_loop == true && g_loopCount == 3, "循环执行开启时 loopCount 同步保存");

    // 旧格式（不带定点字段）仍兼容，fixed 默认 0
    ParsePayload("TASK|A||65|0|0|0|100|1;");
    check(g_tasks.size() == 1 && g_tasks[0].fixed == 0, "旧格式 TASK 兼容，fixed 默认 0");

    // ---- v11：config.json 悬浮窗配色/透明度/列表悬浮窗读写 ----
    EnsureCfgDir();
    WriteFileUtf8(AppCfgPath(),
        "{\n  \"overlay\": {\n    \"on\": true,\n    \"x\": 120,\n    \"y\": 240,\n"
        "    \"color\": \"61,214,140\",\n    \"opacity\": 45\n  },\n"
        "  \"overlay2\": {\n    \"on\": true,\n    \"x\": 30,\n    \"y\": 60\n  }\n}\n");
    g_overlayOn = false; g_ovX = -1; g_ovY = -1; g_ovColor = RGB(249,115,22); g_ovOpacity = 100;
    g_listOn = false; g_ov2X = -1; g_ov2Y = -1;
    LoadOverlayCfg();
    check(g_overlayOn == true && g_ovX == 120 && g_ovY == 240, "overlay 开关/坐标读取");
    check(g_ovColor == RGB(61,214,140), "overlay 配色读取（绿）");
    check(g_ovOpacity == 45, "overlay 背景不透明度读取 45%");
    check(g_listOn == true && g_ov2X == 30 && g_ov2Y == 60, "overlay2（列表悬浮窗）开关/坐标读取");
    SaveOverlayCfg();
    LoadOverlayCfg();
    check(g_ovColor == RGB(61,214,140) && g_ovOpacity == 45 && g_ov2X == 30,
          "Save→Load 往返后配色/透明度/overlay2 坐标不丢");
    g_markerOn = true; SaveOverlayCfg(); g_markerOn = false; LoadOverlayCfg();
    check(g_markerOn == true, "定点标记开关写进 config.json 后能读回");
    g_markerOn = false; SaveOverlayCfg();
    // v17：记住上次使用的方案（config.json 顶层 "plan"），Save→Load 往返不丢
    g_lastPlan = "\xE6\x96\xB9\xE6\xA1\x88\xE7\x94\xB2";
    SaveOverlayCfg();
    g_lastPlan.clear();
    LoadOverlayCfg();
    check(g_lastPlan == "\xE6\x96\xB9\xE6\xA1\x88\xE7\x94\xB2", "上次使用的方案名写进 config.json 后能读回");
    g_lastPlan.clear(); SaveOverlayCfg();

    DeleteFileW(AppCfgPath().c_str());
    RemoveDirectoryW(CfgDir().c_str());
    RemoveDirectoryW(DataDir().c_str());

    // ---- v16：方案文件改 JSON，planHotkey 要能从 JSON 里读热键（且不能读成任务的 vk）----
    EnsureCfgDir();
    WriteFileUtf8(CfgPath("\xE6\x96\xB9\xE6\xA1\x881"), std::string(
        "{\n  \"hotkey\": {\n    \"vk\": 66,\n    \"ctrl\": 1,\n    \"alt\": 0,\n    \"shift\": 0,\n"
        "    \"loop\": 1,\n    \"display\": \"Ctrl+B\"\n  },\n  \"tasks\": [\n"
        "    { \"key\": \"\\u9f20\\u6807\\u5de6\\u952e\", \"vk\": 1, \"interval\": 80, \"count\": 2,\n"
        "      \"fixed\": 1, \"x\": 500, \"y\": 300, \"post\": 1 }\n  ],\n  \"version\": 16\n}\n"));
    {
        // 直接复刻 planHotkey 里那段解析逻辑做验证
        std::string data = ReadFileUtf8(CfgPath("\xE6\x96\xB9\xE6\xA1\x881"));
        std::string seg = data;
        size_t hk = data.find("\"hotkey\"");
        if (hk != std::string::npos) {
            size_t to = data.find("\"tasks\"", hk);
            seg = (to == std::string::npos) ? data.substr(hk) : data.substr(hk, to - hk);
        }
        int v16 = 0, c16 = 0; std::string disp16;
        JsonFindInt(seg, "vk", v16);
        JsonFindInt(seg, "ctrl", c16);
        JsonFindStr(seg, "display", disp16);
        check(v16 == 66, "JSON 方案里取到的是热键 vk=66（不是任务的 vk=1）");
        check(c16 == 1, "JSON 方案里热键 ctrl=1");
        check(disp16 == "Ctrl+B", "JSON 方案里热键显示名 = Ctrl+B");
    }
    DeleteFileW(CfgPath("\xE6\x96\xB9\xE6\xA1\x881").c_str());
    RemoveDirectoryW(CfgDir().c_str());
    RemoveDirectoryW(DataDir().c_str());

    // ---- 方案列表顺序（方案行拖动排序后存 _order.txt，listConfigs 要按它返回）----
    EnsureCfgDir();
    const char *plans[3] = {"\xE7\x94\xB2", "\xE4\xB9\x99", "\xE4\xB8\x99"};  // 甲 乙 丙
    for (int i = 0; i < 3; i++)
        WriteFileUtf8(CfgPath(plans[i]), "HOTKEY|121|0|0|0|1|F10;");
    // 记录顺序：丙、甲（乙没被记录 → 应排到最后）
    WriteFileUtf8(OrderPath(), std::string("\xE4\xB8\x99\n\xE7\x94\xB2\n"));
    std::string listed = ListConfigs();
    printf("listConfigs = %s\n", listed.c_str());
    check(listed == std::string("\xE4\xB8\x99,\xE7\x94\xB2,\xE4\xB9\x99"),
          "方案顺序按 _order.txt 生效，未记录的排最后");

    // 没有顺序记录时，至少要把所有方案都列出来
    DeleteFileW(OrderPath().c_str());
    std::string l2 = ListConfigs();
    check(l2.find(plans[0]) != std::string::npos && l2.find(plans[1]) != std::string::npos &&
          l2.find(plans[2]) != std::string::npos, "没有 _order.txt 时仍能列出全部方案");

    for (int i = 0; i < 3; i++) DeleteFileW(CfgPath(plans[i]).c_str());
    RemoveDirectoryW(CfgDir().c_str());
    RemoveDirectoryW(DataDir().c_str());

    // ---- 新建方案的默认名：方案1 / 方案2 …… 已存在的要跳过 ----
    EnsureCfgDir();
    const char *blank = "HOTKEY|121|0|0|0|1|F10;";
    const std::string P = "\xE6\x96\xB9\xE6\xA1\x88";   // 方案
    printf("NextPlanName(empty dir) = %s\n", NextPlanName(P).c_str());
    check(NextPlanName(P) == P + "1", "没有任何方案时默认名 = 方案1");
    WriteFileUtf8(CfgPath(P + "1"), blank);
    printf("NextPlanName(有方案1) = %s\n", NextPlanName(P).c_str());
    check(NextPlanName(P) == P + "2", "方案1 已存在 → 默认名 = 方案2");
    WriteFileUtf8(CfgPath(P + "3"), blank);
    printf("NextPlanName(有方案1、方案3) = %s\n", NextPlanName(P).c_str());
    check(NextPlanName(P) == P + "2", "方案1、方案3 存在 → 补空位 = 方案2（不是方案4）");

    // ---- 方案改名 ----
    check(RenameConfig(P + "1", P + "9") == "ok", "改名 方案1 → 方案9 成功");
    check(GetFileAttributesW(CfgPath(P + "1").c_str()) == INVALID_FILE_ATTRIBUTES &&
          GetFileAttributesW(CfgPath(P + "9").c_str()) != INVALID_FILE_ATTRIBUTES,
          "老文件消失、新文件存在");
    check(RenameConfig(P + "9", P + "3") == "exists", "改成已存在的名字会被拒绝");

    DeleteFileW(CfgPath(P + "9").c_str());
    DeleteFileW(CfgPath(P + "3").c_str());
    RemoveDirectoryW(CfgDir().c_str());
    RemoveDirectoryW(DataDir().c_str());

    // ---- 新建固定坐标任务默认落在屏幕中央 ----
    ParsePayload("HOTKEY|119|0|0|0|1|F8|1;"
                 "TASK|\xE9\xBC\xA0\xE6\xA0\x87\xE5\x8F\xB3\xE9\x94\xAE||2|0|0|0|100|1|1|0|0|0|10;");
    int cx = GetSystemMetrics(SM_CXSCREEN) / 2, cy = GetSystemMetrics(SM_CYSCREEN) / 2;
    check(g_tasks.size() == 1 && g_tasks[0].fixed == 1 &&
          g_tasks[0].fx == cx && g_tasks[0].fy == cy,
          "固定坐标未设定时默认屏幕中央（不是左上角 0,0）");

    printf("\n%s (fails=%d)\n", fails == 0 ? "=== 全部通过 ===" : "=== 有失败 ===", fails);
    return fails;
}
