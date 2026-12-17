@echo off
rem Windows only: build the Rust launcher with MSVC and put what the game needs in %WORK_DIR%\launcher:
rem   "Duskbloods PC.exe" = the window (the converter bundle's top), ag_launcher.exe = the same as a console program
rem   (--simulate, --build-mod, --play print to the console), "Collect my logs.cmd" = the log collector.
rem Static C runtime: no DLL beside them.
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
set "RUSTFLAGS=-C target-feature=+crt-static"
cd /d "%~dp0"
cargo build --release --target x86_64-pc-windows-msvc || exit /b 1
set "OUT=%WORK_DIR%\launcher"
if not exist "%OUT%" mkdir "%OUT%" || exit /b 1
copy /y "%~dp0target\x86_64-pc-windows-msvc\release\afterglow-launcher.exe" "%OUT%\Duskbloods PC.exe" >nul || exit /b 1
copy /y "%~dp0target\x86_64-pc-windows-msvc\release\ag_launcher.exe" "%OUT%\ag_launcher.exe" >nul || exit /b 1
copy /y "%~dp0collect_logs.cmd" "%OUT%\Collect my logs.cmd" >nul || exit /b 1
echo built "%OUT%\Duskbloods PC.exe", "%OUT%\ag_launcher.exe" and "%OUT%\Collect my logs.cmd"
exit /b 0
