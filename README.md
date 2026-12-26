# 飞哥·连点器 源码
# 爱发电:https://afdian.com/a/cyf120319
Windows / WebView2 版连点器源码，按版本目录存放：

- `1.0/` — 正式版 1.0 全部源码
- `1.1/` — 正式版 1.1 全部源码（默认 F8 启动、点击时长 10ms、拖动小圆圈设置定点位置等）
- `1.2/` — 正式版 1.2 全部源码（内存优化、感谢名单在线拉取与缓存）
- `THANKS.md` — 爱发电感谢名单文件，软件每次启动自动读取并缓存

每个版本目录内：

| 文件 | 说明 |
|---|---|
| `webui_main.cpp` | 主程序（Win32 + WebView2 宿主、点击发送、定点标记、配置解析） |
| `app_ui.html` | 内嵌界面（HTML/CSS/JS，经 `app.rc` 编译进 exe） |
| `app.rc` | 资源脚本（含 `app_ui.html` 与图标） |
| `webview.h` | WebView2 单头库 |
| `WebView2.h` / `EventToken.h` | WebView2 SDK 头文件 |
| `*_test.cpp` | 解析 / 点击 / 列表 / 悬浮窗单元测试 |
| `FeigeSuperClicker.ico` | 程序图标 |

## 编译

在本仓库根目录运行 `build.bat`（Windows，需已安装 MinGW-w64，默认路径 `C:\mingw_full\bin`）：

```bat
build.bat 1.2
build.bat 1.1
build.bat 1.0
```

脚本执行 `windres` + `g++` 生成 `FeigeSuperClicker.exe` 与 `parse_test.exe`。exe 内置 WebView2Loader，
只需系统已安装 WebView2 Runtime。

EXE 编译产物与发行由仓库所有者自行管理，本仓库仅保存源码与编译脚本。
