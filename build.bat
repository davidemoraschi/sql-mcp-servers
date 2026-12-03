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

if not exist bin mkdir bin
copy /Y build\Release\*-mcp-server.exe bin\ >nul
copy /Y build\Release\mcp_test_runner_*.exe bin\ >nul
echo [SUCCESS] Executables copied to bin\
exit /b 0
