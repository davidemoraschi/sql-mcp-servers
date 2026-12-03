@echo off
rem Thin wrapper: CMakeLists.txt is the single list of sources and compiler flags.
rem Builds with CMake into build\ and copies the executables to bin\, which CI expects.

where cmake >nul 2>nul
if %ERRORLEVEL% NEQ 0 (
    echo [ERROR] cmake not found in PATH.
    echo [INFO] Run this script from Developer Command Prompt for Visual Studio.
    exit /b 1
)

echo [INFO] Configuring CMake in build\ ...
cmake -S . -B build
if %ERRORLEVEL% NEQ 0 (echo [ERROR] CMake configuration failed. & exit /b 1)

cmake --build build --config Release
if %ERRORLEVEL% NEQ 0 (echo [ERROR] Build failed. & exit /b 1)

rem Visual Studio generators put the executables in build\Release\; single-config generators (Ninja, NMake) in build\.
set "OUTDIR=build\Release"
if not exist "%OUTDIR%\sqlite-mcp-server.exe" set "OUTDIR=build"

if not exist bin mkdir bin
copy /Y "%OUTDIR%\*-mcp-server.exe" bin\ >nul
if %ERRORLEVEL% NEQ 0 (echo [ERROR] No server executables found in %OUTDIR%\. & exit /b 1)
copy /Y "%OUTDIR%\mcp_test_runner_*.exe" bin\ >nul
if %ERRORLEVEL% NEQ 0 (echo [ERROR] No test runner executables found in %OUTDIR%\. & exit /b 1)
echo [SUCCESS] Executables copied from %OUTDIR%\ to bin\
exit /b 0
