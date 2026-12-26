@echo off
chcp 65001 >nul
setlocal
set VER=%~1
if "%VER%"=="" set VER=1.2
set SRC=%~dp0%VER%
set MINGW=C:\mingw_full\bin
if not exist "%SRC%\webui_main.cpp" (
  echo [ERROR] 找不到源码目录: %SRC%
  exit /b 1
)
if not exist "%MINGW%\g++.exe" (
  echo [ERROR] 未找到 MinGW: %MINGW%
  echo 请修改本脚本中的 MINGW 变量为实际路径
  exit /b 1
)
cd /d "%SRC%"
if not exist "FeigeSuperClicker.ico" if exist "FeigeSuperClicker.ico.b64" (
  echo [1/4] 还原图标...
  certutil -decode FeigeSuperClicker.ico.b64 FeigeSuperClicker.ico >nul || goto :err
)
echo [2/4] 编译资源...
"%MINGW%\windres" -O coff -i app.rc -o app.res || goto :err
echo [3/4] 编译主程序...
"%MINGW%\g++" -std=c++14 -O2 -mwindows webui_main.cpp app.res -o FeigeSuperClicker.exe -lwinhttp -lpsapi -lversion -lcomdlg32 -ldwmapi -lwinmm -lshell32 -luser32 -lgdi32 -lole32 -lshlwapi -ladvapi32 -static-libgcc -static-libstdc++ || goto :err
echo [4/4] 编译单元测试...
"%MINGW%\g++" -std=c++14 -O2 parse_test.cpp -o parse_test.exe -lwinhttp -lpsapi -lversion -lcomdlg32 -ldwmapi -lwinmm -lshell32 -luser32 -lgdi32 -lole32 -lshlwapi -ladvapi32 -static-libgcc -static-libstdc++ || goto :err
echo [OK] 编译完成: %SRC%\FeigeSuperClicker.exe
exit /b 0
:err
echo [ERROR] 编译失败
exit /b 1
