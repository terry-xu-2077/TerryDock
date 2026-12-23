@echo off
chcp 936 >nul
setlocal EnableExtensions

rem 启动器在拉取代码前会先将自身复制到 %%TEMP%%，
rem 以便 git 安全更新仓库中的脚本副本，同时不影响当前执行流程。
if /i "%~1"=="--worker" goto :worker

set "SELF_COPY=%TEMP%\LightDock-update-build-run-%RANDOM%-%RANDOM%.bat"
copy /y "%~f0" "%SELF_COPY%" >nul
if errorlevel 1 (
    echo [X] 无法创建临时启动脚本。
    pause
    exit /b 1
)

call "%SELF_COPY%" --worker "%~dp0"
set "RESULT=%ERRORLEVEL%"
del /q "%SELF_COPY%" >nul 2>nul
exit /b %RESULT%

:worker
set "PROJECT_DIR=%~2"
if not defined PROJECT_DIR goto :fail

pushd "%PROJECT_DIR%" >nul 2>nul
if errorlevel 1 (
    echo [X] 无法进入 LightDock 项目目录：
    echo     %PROJECT_DIR%
    goto :fail_no_pop
)

set "PROJECT_ROOT=%CD%"
set "OUTPUT_EXE=%PROJECT_ROOT%\build_mingw\LightDock.exe"

where git.exe >nul 2>nul
if errorlevel 1 (
    echo [X] 未在 PATH 中找到 git.exe。
    echo     请先安装 Git for Windows 或将 Git 加入系统环境变量 PATH。
    goto :fail
)

echo [1/4] 正在停止运行中的 LightDock...
tasklist /FI "IMAGENAME eq LightDock.exe" /NH 2>nul | find /I "LightDock.exe" >nul
if errorlevel 1 (
    echo       LightDock 当前未运行。
    goto :dock_stopped
)

rem 替换可执行文件前先发送正常的 WM_CLOSE 退出请求。
rem 直接使用 /F 强杀会跳过 LightDock 的 ABM_REMOVE 清理，
rem 可能导致远程桌面会话或显示器切换后资源管理器的保留工作区卡死。
taskkill /IM LightDock.exe >nul 2>nul
set /a "DOCK_STOP_WAIT=0"

:wait_for_dock
tasklist /FI "IMAGENAME eq LightDock.exe" /NH 2>nul | find /I "LightDock.exe" >nul
if errorlevel 1 goto :dock_stopped

if %DOCK_STOP_WAIT% GEQ 10 goto :force_stop_dock
set /a "DOCK_STOP_WAIT+=1" >nul
timeout /t 1 /nobreak >nul
goto :wait_for_dock

:force_stop_dock
echo [!] 正常退出超时，正在强制结束 LightDock 进程。
taskkill /F /IM LightDock.exe >nul 2>nul
if errorlevel 1 (
    echo [X] 无法结束正在运行的 LightDock.exe。
    goto :fail
)
rem 等待资源管理器清理残留的 AppBar 注册信息。
timeout /t 2 /nobreak >nul

:dock_stopped
echo       已停止。

echo.
echo [2/4] 正在拉取最新代码...
git pull --ff-only
if not errorlevel 1 goto :pull_done

echo.
echo [!] git pull 失败，可能是本地存在未提交的修改、文件冲突或分支分叉。
echo     当前本地变更状态：
git status -s
echo.
echo     是否直接忽略本地修改，强制与远程分支同步？
echo     [警告] 该操作会丢弃本地所有未提交的更改及未推送的本地提交！
set "FORCE_RESET="
set /p "FORCE_RESET=    输入 Y 强制忽略本地并覆盖更新，直接回车或输入其他内容取消 [y/N]: "
if defined FORCE_RESET set "FORCE_RESET=%FORCE_RESET:"=%"
if defined FORCE_RESET set "FORCE_RESET=%FORCE_RESET: =%"
if /i not "%FORCE_RESET%"=="Y" (
    echo.
    echo [X] 已取消更新。请先手动提交、暂存或解决本地冲突后再重试。
    goto :fail
)

echo.
echo [!] 正在获取远程最新代码并重置本地...
git fetch --all --prune
if errorlevel 1 (
    echo [X] git fetch 失败，请检查网络连接或远程仓库配置。
    goto :fail
)

set "UPSTREAM_REF="
for /f "delims=" %%I in ('git rev-parse --abbrev-ref --symbolic-full-name @{u} 2^>nul') do set "UPSTREAM_REF=%%I"
if not defined UPSTREAM_REF set "UPSTREAM_REF=origin/main"

echo     正在强制重置到 %UPSTREAM_REF% ...
git reset --hard "%UPSTREAM_REF%"
if errorlevel 1 (
    echo [X] 强制重置到 %UPSTREAM_REF% 失败。
    goto :fail
)
echo     已忽略本地修改并同步至 %UPSTREAM_REF%。

:pull_done

echo.
echo [3/4] 正在编译 LightDock...
call "%PROJECT_ROOT%\build.bat" --no-pause --build-only
if errorlevel 1 goto :fail

if not exist "%OUTPUT_EXE%" (
    echo.
    echo [X] 编译已完成，但未找到 LightDock.exe：
    echo     %OUTPUT_EXE%
    goto :fail
)

echo.
echo [4/4] 正在启动 LightDock...
start "" "%OUTPUT_EXE%"
if errorlevel 1 (
    echo [X] 启动失败：
    echo     %OUTPUT_EXE%
    goto :fail
)

echo.
echo [OK] LightDock 已完成更新、编译并启动。
popd
exit /b 0

:fail
popd >nul 2>nul

:fail_no_pop
echo.
echo [X] 更新 / 编译 / 启动流程未完成。
echo.
pause
exit /b 1