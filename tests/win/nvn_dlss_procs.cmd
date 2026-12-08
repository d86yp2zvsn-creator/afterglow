@echo off
rem host\nvn_native.c's DLSS procs (the "not available" stub, and HOS_DLSS_STANDIN=1's stand-in) and its init-failure lines,
rem without the game (tests\win\nvn_dlss_procs_test.c). Usage: tests\win\nvn_dlss_procs.cmd [FOLDER] (FOLDER for the build,
rem default %%WORK_DIR%%\tests; the lift's headers come from %%WORK_DIR%%\sa\gen).
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
set "OUT=%~1"
if not defined OUT set "OUT=%WORK_DIR%\tests"
if not exist "%OUT%" mkdir "%OUT%" || exit /b 1
set "CF=--target=x86_64-pc-windows-msvc -fms-extensions -D_CRT_SECURE_NO_WARNINGS -D_GNU_SOURCE -DA64_WRITE_TRACK -mcx16 -O1 -g0"
set "INC=-I"%WORK_DIR%\sa\gen" -I"%WORK_DIR%\sa\build" -I"%~dp0..\..\host" -I"%~dp0..\..\gpu\render""
clang %CF% -Wall %INC% -c "%~dp0..\..\host\nvn_native.c" -o "%OUT%\nvn_dlss_procs_native.o" || exit /b 1
clang %CF% %INC% -c "%~dp0nvn_dlss_procs_test.c" -o "%OUT%\nvn_dlss_procs_test.o" || exit /b 1
rem (/FORCE:UNRESOLVED: the rest of the host is not linked; the test calls none of it)
clang --target=x86_64-pc-windows-msvc -fuse-ld=lld "%OUT%\nvn_dlss_procs_test.o" "%OUT%\nvn_dlss_procs_native.o" ^
  -o "%OUT%\nvn_dlss_procs_test.exe" -Wl,/FORCE:UNRESOLVED -lkernel32 2> "%OUT%\nvn_dlss_procs_link.txt"
if not exist "%OUT%\nvn_dlss_procs_test.exe" (type "%OUT%\nvn_dlss_procs_link.txt" & exit /b 1)
set HOS_DLSS_STANDIN=
"%OUT%\nvn_dlss_procs_test.exe" || exit /b 1
echo ==== HOS_DLSS_STANDIN=1
set HOS_DLSS_STANDIN=1
"%OUT%\nvn_dlss_procs_test.exe" standin
