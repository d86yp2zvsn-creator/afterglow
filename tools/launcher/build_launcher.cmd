@echo off
rem Windows only: build the Rust launcher with MSVC and put it in %WORK_DIR%\launcher.
rem afterglow.exe is the window, the console program (--collect-logs, --convert, --play, ...) and the game loader.
rem Static C runtime: no DLL beside it.
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
set "RUSTFLAGS=-C target-feature=+crt-static"
cd /d "%~dp0"
cargo build --release --target x86_64-pc-windows-msvc || exit /b 1
set "OUT=%WORK_DIR%\launcher"
if not exist "%OUT%" mkdir "%OUT%" || exit /b 1
copy /y "%~dp0target\x86_64-pc-windows-msvc\release\afterglow.exe" "%OUT%\afterglow.exe" >nul || exit /b 1
echo built "%OUT%\afterglow.exe"
exit /b 0
