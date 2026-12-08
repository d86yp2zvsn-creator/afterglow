@echo off
rem Boot I/O bench without the game (notes/afterglow/BOOT_IO.md): the host's nn::fs cost per call for the Wwise bank
rem loader's pattern against plain Win32 reads, on the romfs bank files (read only; timings only are printed).
rem   tests\win\boot_io_bench.cmd [--rounds N] [rel path under romfs ...]    (romfs: %GAME_DIR%\romfs, or AG_ROMFS)
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
if not defined AG_ROMFS set "AG_ROMFS=%GAME_DIR%\romfs"
if not exist "%AG_ROMFS%\sound\" (echo boot_io_bench: no sound folder in AG_ROMFS ^(set AG_ROMFS or GAME_DIR^) & exit /b 2)
set "OUT=%WORK_DIR%\boot_io"
if not exist "%OUT%" mkdir "%OUT%"
clang -O2 -o "%OUT%\boot_io_bench.exe" "%~dp0boot_io_bench.c" || exit /b 1
"%OUT%\boot_io_bench.exe" "%AG_ROMFS%" --log "%OUT%\bench_trace.log" %*
