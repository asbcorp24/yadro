@echo off
setlocal EnableExtensions

rem Yadro Windows build: MSYS2 UCRT64 + CMake + Ninja.
rem Optional override: set MSYS2_ROOT=D:\msys64

set "PROJECT_DIR=%~dp0"
if "%MSYS2_ROOT%"=="" set "MSYS2_ROOT=C:\msys64"
set "BASH_EXE=%MSYS2_ROOT%\usr\bin\bash.exe"
set "UCRT_BIN=%MSYS2_ROOT%\ucrt64\bin"

echo.
echo ==========================================
echo   YADRO - Windows Release build
echo ==========================================
echo Project: %PROJECT_DIR%
echo MSYS2:   %MSYS2_ROOT%
echo.

if not exist "%BASH_EXE%" (
    echo [ERROR] MSYS2 not found: "%BASH_EXE%"
    echo Install MSYS2 from https://www.msys2.org/
    echo Or set MSYS2_ROOT to your MSYS2 installation folder.
    pause
    exit /b 1
)

echo [1/3] Checking / installing build tools...
"%BASH_EXE%" -lc "pacman -S --needed --noconfirm mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-cmake mingw-w64-ucrt-x86_64-ninja mingw-w64-ucrt-x86_64-python"
if errorlevel 1 (
    echo [ERROR] Could not install/check MSYS2 packages.
    pause
    exit /b 1
)

set "PATH=%UCRT_BIN%;%MSYS2_ROOT%\usr\bin;%PATH%"

where g++.exe >nul 2>nul
if errorlevel 1 (
    echo [ERROR] UCRT64 g++ compiler not found.
    pause
    exit /b 1
)
where cmake.exe >nul 2>nul
if errorlevel 1 (
    echo [ERROR] CMake not found.
    pause
    exit /b 1
)
where ninja.exe >nul 2>nul
if errorlevel 1 (
    echo [ERROR] Ninja not found.
    pause
    exit /b 1
)

rem Work from the project directory and use relative CMake paths.
rem This avoids the Windows trailing-backslash-before-quote parsing issue.
pushd "%PROJECT_DIR%"
if errorlevel 1 (
    echo [ERROR] Cannot enter project directory.
    pause
    exit /b 1
)

echo.
echo [2/3] Configuring Release build...
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DYADRO_FETCH_DEPS=ON -DYADRO_VENDOR_WEB_DEPS=ON
if errorlevel 1 (
    echo [ERROR] CMake configuration failed.
    popd
    pause
    exit /b 1
)

echo.
echo [3/3] Compiling Yadro...
cmake --build build --parallel
if errorlevel 1 (
    echo [ERROR] Compilation failed.
    popd
    pause
    exit /b 1
)

if not exist "build\yadro.exe" (
    echo [ERROR] Build completed but build\yadro.exe was not found.
    popd
    pause
    exit /b 1
)

popd

echo.
echo ==========================================
echo   BUILD SUCCESS
echo ==========================================
echo Executable: %PROJECT_DIR%build\yadro.exe
echo Web interface: http://127.0.0.1:8080/
echo.
echo Run build\yadro.exe to start in simulation mode.
echo PLC200 connection parameters can be configured in the UI.
echo.
pause
exit /b 0
