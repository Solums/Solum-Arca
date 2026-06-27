@echo off
setlocal enabledelayedexpansion

chcp 65001
cls

:: 目标安装目录
set "INSTALLDIR=%ProgramFiles%\Solum\Arca"

:: 检查管理员权限
net session >nul 2>&1
if %errorlevel% neq 0 (
    echo 请以管理员身份运行此脚本。
    pause
    exit /b 1
)

:: 创建安装目录
if not exist "%INSTALLDIR%" mkdir "%INSTALLDIR%"

:: 复制 Arca.exe（假设脚本与 Arca.exe 在同一目录）
if not exist "%~dp0Arca.exe" (
    echo 错误：未找到 Arca.exe，请将其与本脚本放在同一目录。
    pause
    exit /b 1
)
copy /y "%~dp0Arca.exe" "%INSTALLDIR%\Arca.exe"

:: ------------------ 注册文件类型 ------------------
:: .app 后缀关联到 Solum.Arca.App
reg add "HKCR\.app" /ve /t REG_SZ /d "Solum.Arca.App" /f

:: ProgID 的描述信息
reg add "HKCR\Solum.Arca.App" /ve /t REG_SZ /d "Solum Arca Universal Application" /f

:: 双击打开命令
reg add "HKCR\Solum.Arca.App\shell\open\command" /ve /t REG_SZ /d "\"%INSTALLDIR%\Arca.exe\" \"%%1\"" /f

echo.
echo ✅ Solum-Arca 安装完成。
echo    .app 文件类型: Solum Arca Universal Application
echo    启动器路径:   %INSTALLDIR%\Arca.exe
echo.
echo 双击任意 .app 文件即可启动。
pause