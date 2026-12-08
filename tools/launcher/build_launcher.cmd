@echo off
rem Windows only: the port's launcher with Bot Match, into %WORK_DIR%\launcher:
rem   "Duskbloods PC.exe" = the window (the converter bundle's top), ag_launcher.exe = the same as a console program
rem   (--simulate, --build-mod, --play print to the console). Static C runtime: no DLL beside them.
rem Sources: tools\launcher (online_package.cpp: --online-package; standin.cpp: --standin), zlib (AG_ZLIB_SRC, zlib licence) and ooz's Kraken decoder, unmodified (AG_OOZ_SRC,
rem GPL-3.0-or-later: its source goes with the launcher). One compile at a time.
setlocal enabledelayedexpansion
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
if not exist "%AG_ZLIB_SRC%\zlib.h" ( echo zlib source not found: %AG_ZLIB_SRC% & exit /b 1 )
if not exist "%AG_OOZ_SRC%\kraken.cpp" ( echo ooz source not found: %AG_OOZ_SRC% & exit /b 1 )
set "OUT=%WORK_DIR%\launcher"
set "OBJ=%WORK_DIR%\launcher\obj"
if not exist "%OBJ%" mkdir "%OBJ%"
set "T=--target=x86_64-pc-windows-msvc -O2 -fms-runtime-lib=static -D_CRT_SECURE_NO_WARNINGS"
set "LIBOBJ="
for %%f in (adler32 compress crc32 deflate inffast inflate inftrees trees uncompr zutil) do (
  clang %T% -w -I"%AG_ZLIB_SRC%" -c "%AG_ZLIB_SRC%\%%f.c" -o "%OBJ%\zlib_%%f.o" || exit /b 1
  set "LIBOBJ=!LIBOBJ! "%OBJ%\zlib_%%f.o""
)
for %%f in (bitknit lzna) do (
  clang++ %T% -w -I"%AG_OOZ_SRC%" -c "%AG_OOZ_SRC%\%%f.cpp" -o "%OBJ%\ooz_%%f.o" || exit /b 1
  set "LIBOBJ=!LIBOBJ! "%OBJ%\ooz_%%f.o""
)
clang++ %T% -std=c++17 -Wall -Wextra -I"%AG_OOZ_SRC%" -I"%AG_ZLIB_SRC%" -c "%~dp0botmatch_text.cpp" -o "%OBJ%\botmatch_text.o" || exit /b 1
clang++ %T% -std=c++17 -Wall -Wextra -c "%~dp0convert.cpp" -o "%OBJ%\convert.o" || exit /b 1
clang++ %T% -std=c++17 -w "%~dp0..\..\scripts\win\svg_icon.cpp" -ld2d1 -lwindowscodecs -lole32 -lshlwapi -o "%OBJ%\svg_icon.exe" || exit /b 1
"%OBJ%\svg_icon.exe" "%~dp0..\..\branding\afterglow-sigil.svg" "%OBJ%\afterglow.ico" || exit /b 1
pushd "%~dp0"
llvm-rc /nologo /I "%OBJ%" /fo "%OBJ%\launcher.res" launcher.rc
set "RC=%ERRORLEVEL%"
popd
if not "%RC%"=="0" exit /b 1
clang++ %T% -std=c++17 -Wall -Wextra -c "%~dp0online_package.cpp" -o "%OBJ%\online_package.o" || exit /b 1
clang++ %T% -std=c++17 -Wall -Wextra -c "%~dp0standin.cpp" -o "%OBJ%\standin.o" || exit /b 1
clang++ %T% -std=c++17 -Wall -Wextra -c "%~dp0game_log.cpp" -o "%OBJ%\game_log.o" || exit /b 1
clang++ %T% -std=c++17 -Wall -Wextra -I"%AG_ZLIB_SRC%" -c "%~dp0collect_logs.cpp" -o "%OBJ%\collect_logs.o" || exit /b 1
rem ("Test my controller", pad_check.cpp: the game's own SDL reading, host\pad_sdl.c and host\hos_sdl.c built as the game
rem builds them; what they take from the game's host comes from pad_shim.h)
clang %T% -Wall -DHOS_H -include "%~dp0pad_shim.h" -c "%~dp0..\..\host\hos_sdl.c" -o "%OBJ%\hos_sdl.o" || exit /b 1
clang %T% -Wall -DHOS_H -include "%~dp0pad_shim.h" -c "%~dp0..\..\host\pad_sdl.c" -o "%OBJ%\pad_sdl.o" || exit /b 1
clang++ %T% -std=c++17 -Wall -Wextra -c "%~dp0pad_check.cpp" -o "%OBJ%\pad_check.o" || exit /b 1
set "INPUTS=%OBJ%\botmatch_text.o %OBJ%\convert.o "%OBJ%\online_package.o" "%OBJ%\standin.o" "%OBJ%\game_log.o" "%OBJ%\collect_logs.o" "%OBJ%\pad_check.o" "%OBJ%\pad_sdl.o" "%OBJ%\hos_sdl.o" %LIBOBJ% "%OBJ%\launcher.res" -luser32 -lgdi32 -lshell32 -lole32 -lbcrypt -ladvapi32 -liphlpapi"
clang++ %T% -std=c++17 -Wall -Wextra "%~dp0launcher.cpp" %INPUTS% -Wl,/subsystem:windows -o "%OUT%\Duskbloods PC.exe" || exit /b 1
clang++ %T% -std=c++17 -Wall -Wextra -DAG_LAUNCHER_CONSOLE "%~dp0launcher.cpp" %INPUTS% -o "%OUT%\ag_launcher.exe" || exit /b 1
rem (the bundle's "Collect my logs.cmd": scripts\converter\make_bundle.py copies it beside "Duskbloods PC.exe")
copy /y "%~dp0collect_logs.cmd" "%OUT%\Collect my logs.cmd" >nul || exit /b 1
echo built "%OUT%\Duskbloods PC.exe", "%OUT%\ag_launcher.exe" and "%OUT%\Collect my logs.cmd"
exit /b 0
