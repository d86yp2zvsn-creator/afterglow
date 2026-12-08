@echo off
rem host\nvn_native.c's answers against the Switch 2 NVN driver's own (tests\win\nvn_driver_answers_test.c; the audit in
rem dusk-recomp notes\afterglow\NVN_DRIVER_ANSWERS.md). Usage: tests\win\nvn_driver_answers.cmd [FOLDER] (FOLDER for the
rem build, default %%WORK_DIR%%\tests; the lift's headers come from %%WORK_DIR%%\sa\gen). Runs it with the default storage
rem classes and with HOS_NVN_STORAGE_CLASS=driver-nocomp.
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
set "OUT=%~1"
if not defined OUT set "OUT=%WORK_DIR%\tests"
if not exist "%OUT%" mkdir "%OUT%" || exit /b 1
set "CF=--target=x86_64-pc-windows-msvc -fms-extensions -D_CRT_SECURE_NO_WARNINGS -D_GNU_SOURCE -DA64_WRITE_TRACK -mcx16 -O1 -g0"
set "INC=-I"%WORK_DIR%\sa\gen" -I"%WORK_DIR%\sa\build" -I"%~dp0..\..\host" -I"%~dp0..\..\gpu\render""
clang %CF% -Wall %INC% -c "%~dp0..\..\host\nvn_native.c" -o "%OUT%\nvn_driver_answers_native.o" || exit /b 1
clang %CF% -Wall %INC% -c "%~dp0..\..\host\nvn_layout.c" -o "%OUT%\nvn_driver_answers_layout.o" || exit /b 1
clang %CF% -Wall %INC% -c "%~dp0nvn_driver_answers_test.c" -o "%OUT%\nvn_driver_answers_test.o" || exit /b 1
rem (/FORCE:UNRESOLVED: the rest of the host is not linked; the test calls none of it)
clang --target=x86_64-pc-windows-msvc -fuse-ld=lld "%OUT%\nvn_driver_answers_test.o" "%OUT%\nvn_driver_answers_native.o" ^
  "%OUT%\nvn_driver_answers_layout.o" -o "%OUT%\nvn_driver_answers_test.exe" -Wl,/FORCE:UNRESOLVED -lkernel32 ^
  2> "%OUT%\nvn_driver_answers_link.txt"
if not exist "%OUT%\nvn_driver_answers_test.exe" (type "%OUT%\nvn_driver_answers_link.txt" & exit /b 1)
set HOS_NVN_STORAGE_CLASS=
"%OUT%\nvn_driver_answers_test.exe" || exit /b 1
echo ==== HOS_NVN_STORAGE_CLASS=driver-nocomp
set HOS_NVN_STORAGE_CLASS=driver-nocomp
"%OUT%\nvn_driver_answers_test.exe"
