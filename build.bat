@echo off
setlocal

if not exist build mkdir build

if /i "%~1"=="release" (
    set "MODE=RELEASE"
    set "OPT=-O3 -DNDEBUG -s"
) else (
    set "MODE=DEBUG"
    set "OPT=-O0 -g"
)

echo [BUILD] Mode: %MODE%

g++ -std=c++20 -Wall -Wextra %OPT% -Iinclude src\main_cli.cpp -o build\autocorrect_cli.exe
if errorlevel 1 (
    echo [BUILD] FAILED: autocorrect_cli.exe
    exit /b 1
)
echo [BUILD] OK -^> build\autocorrect_cli.exe

g++ -std=c++20 -Wall -Wextra %OPT% -mwindows -municode -DUNICODE -D_UNICODE -Iinclude src\main_win32.cpp -o build\autocorrect_daemon.exe -luser32 -lshell32 -lgdi32
if errorlevel 1 (
    echo [BUILD] FAILED: autocorrect_daemon.exe
    exit /b 1
)
echo [BUILD] OK -^> build\autocorrect_daemon.exe
