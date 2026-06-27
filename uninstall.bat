@echo off
setlocal

chcp 65001
cls

set "INSTALLDIR=%ProgramFiles%\Solum\Arca"

:: 检查管理员权限
net session >nul 2>&1
if %errorlevel% neq 0 (
    echo 请以管理员身份运行此脚本。
    pause
    exit /b 1
)

:: 删除注册表项
reg delete "HKCR\.app" /f >nul 2>&1
reg delete "HKCR\Solum.Arca.App" /f >nul 2>&1

:: 删除安装目录
if exist "%INSTALLDIR%" rmdir /s /q "%INSTALLDIR%"

:: 刷新图标缓存
ie4uinit.exe -show

echo.
echo ✅ Solum-Arca 已卸载。
pause