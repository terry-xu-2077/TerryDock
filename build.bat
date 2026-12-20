@echo off
setlocal EnableExtensions

set "NO_PAUSE=0"
set "BUILD_ONLY=0"
:parse_args
if /i "%~1"=="--no-pause" (
    set "NO_PAUSE=1"
    shift
    goto :parse_args
)
if /i "%~1"=="--build-only" (
    set "BUILD_ONLY=1"
    shift
    goto :parse_args
)

rem Build LightDock with the bundled MinGW toolchain used by this project.
set "PROJECT_DIR=%~dp0"
set "PROJECT_ROOT=%PROJECT_DIR:~0,-1%"
set "TOOLCHAIN_DIR=%PROJECT_ROOT%\_toolchain\mingw\mingw64"
set "CMAKE=%TOOLCHAIN_DIR%\bin\cmake.exe"
set "GXX=%TOOLCHAIN_DIR%\bin\g++.exe"
set "BUILD_DIR=%PROJECT_ROOT%\build_mingw"
set "OUTPUT_EXE=%BUILD_DIR%\LightDock.exe"
set "BUILD_LOG=%BUILD_DIR%\build-output.log"

if not exist "%CMAKE%" (
    echo [!] Bundled CMake was not found:
    echo     %CMAKE%
    echo.
    echo Run setup-toolchain.bat first.
    goto :fail
)

if not exist "%GXX%" (
    echo [!] Bundled g++ was not found:
    echo     %GXX%
    echo.
    echo Run setup-toolchain.bat first.
    goto :fail
)

if "%BUILD_ONLY%"=="1" goto :configure

echo Stopping running LightDock...
tasklist /FI "IMAGENAME eq LightDock.exe" /NH 2>nul | find /I "LightDock.exe" >nul
if errorlevel 1 (
    echo       LightDock is not running.
    goto :dock_stopped
)

rem Request a normal WM_CLOSE before replacing the executable. Using /F
rem immediately skips LightDock's ABM_REMOVE and can leave Explorer's
rem reserved work area stuck after RDP sessions or display changes.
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
echo [!] Normal shutdown timed out. Forcing LightDock to stop.
taskkill /F /IM LightDock.exe >nul 2>nul
if errorlevel 1 (
    echo [X] Could not stop the running LightDock.exe.
    goto :fail
)
rem Give Explorer a moment to discard any stale AppBar registration.
timeout /t 2 /nobreak >nul

:dock_stopped
echo       Stopped.

echo.
:configure
set "PATH=%TOOLCHAIN_DIR%\bin;%PATH%"

rem MinGW-w64 auto-links default-manifest.o. LightDock already embeds its own
rem app.manifest (Common Controls v6 + PerMonitorV2 DPI), so having both
rem resources produces: ".rsrc merge failure: multiple non-default manifests".
rem Normalize the bundled toolchain here as well as in setup-toolchain.bat so
rem existing installations are repaired automatically on the next build.
for /r "%TOOLCHAIN_DIR%" %%F in (default-manifest.o) do (
    if exist "%%~fF" (
        ren "%%~fF" default-manifest.o.disabled >nul 2>nul
    )
)

rem CMake caches absolute paths and the generator. Regenerate its metadata
rem when either directory changes or the cache came from another generator.
set "CMAKE_FRESH="
set "CACHE_FILE=%BUILD_DIR%\CMakeCache.txt"
if not exist "%CACHE_FILE%" goto :configure_cmake

findstr /l /x /c:"CMAKE_GENERATOR:INTERNAL=MinGW Makefiles" "%CACHE_FILE%" >nul
if errorlevel 1 goto :refresh_cache
findstr /i /l /x /c:"CMAKE_HOME_DIRECTORY:INTERNAL=%PROJECT_ROOT:\=/%" "%CACHE_FILE%" >nul
if errorlevel 1 goto :refresh_cache
findstr /i /l /x /c:"CMAKE_CACHEFILE_DIR:INTERNAL=%BUILD_DIR:\=/%" "%CACHE_FILE%" >nul
if not errorlevel 1 goto :configure_cmake

:refresh_cache
echo [INFO] CMake cache paths or generator changed. Regenerating CMake metadata...
set "CMAKE_FRESH=--fresh"

:configure_cmake
echo [1/3] Configuring LightDock...
"%CMAKE%" %CMAKE_FRESH% ^
    -G "MinGW Makefiles" ^
    -S "%PROJECT_ROOT%" ^
    -B "%BUILD_DIR%" ^
    -DCMAKE_BUILD_TYPE=Release ^
    "-DCMAKE_RUNTIME_OUTPUT_DIRECTORY=%BUILD_DIR%"
if errorlevel 1 goto :fail

echo.
echo [2/3] Building LightDock...
if exist "%BUILD_LOG%" del /f /q "%BUILD_LOG%" >nul 2>nul
"%CMAKE%" --build "%BUILD_DIR%" --target LightDock --parallel 4 > "%BUILD_LOG%" 2>&1
set "BUILD_RESULT=%ERRORLEVEL%"
type "%BUILD_LOG%"
if not "%BUILD_RESULT%"=="0" (
    echo.
    echo [INFO] Full compiler output was saved to:
    echo        %BUILD_LOG%
    goto :fail
)

echo.
echo [3/3] Verifying output...
if not exist "%OUTPUT_EXE%" (
    rem Be defensive in case an older CMake cache or target property placed the
    rem executable in a configuration subdirectory. Recover it to the documented
    rem location instead of claiming success with no visible EXE.
    set "FOUND_EXE="
    for /r "%BUILD_DIR%" %%F in (LightDock.exe) do (
        if not defined FOUND_EXE set "FOUND_EXE=%%~fF"
    )

    if defined FOUND_EXE (
        echo [INFO] Executable was emitted at:
        echo        %FOUND_EXE%
        echo [INFO] Copying it to the documented output path...
        copy /y "%FOUND_EXE%" "%OUTPUT_EXE%" >nul
        if errorlevel 1 goto :missing_output
    )
)

if not exist "%OUTPUT_EXE%" goto :missing_output

echo.
echo [OK] Build completed:
echo      %OUTPUT_EXE%
for %%F in ("%OUTPUT_EXE%") do echo      Size: %%~zF bytes
echo.
if "%BUILD_ONLY%"=="1" exit /b 0

echo Launching LightDock...
start "" /D "%BUILD_DIR%" "%OUTPUT_EXE%"
if errorlevel 1 goto :launch_failed
exit /b 0

:launch_failed
echo [X] Build completed, but LightDock could not be launched:
echo     %OUTPUT_EXE%
if "%NO_PAUSE%"=="0" pause
exit /b 1

:missing_output
echo.
echo [X] CMake reported a successful build, but LightDock.exe was not found.
echo     Expected:
echo     %OUTPUT_EXE%
echo.
echo     If this happens again, send me:
echo       1. build_mingw\build-output.log
echo       2. build_mingw\CMakeCache.txt
goto :fail

:fail
echo.
echo [X] Build failed.
echo.
if "%NO_PAUSE%"=="0" pause
exit /b 1
