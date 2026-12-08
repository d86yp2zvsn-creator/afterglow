@echo off
rem H3 relay-pair build for the STAND-IN only (never installed anywhere): dusk-relay 582fec2 (stubend) + Host core
rem b4cc7a1 (medalfix) + the opt-in rules line `virtue finish exit [<s>]` (patch_finish_exit.py). Same toolchain as
rem host\build_relay_win.cmd of the relay, but only the dusk-relay target and one compile job (shared RAM).
setlocal
set "W=%~dp0"
set "SRC=%W%relay"
set "BUILD=%W%build"
set "EGL=%W%core/src"
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set "OLDVC=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Tools\MSVC\14.44.35207"
set "NEWVC=C:\dusk\msvc\14.51.36231"
call set "INCLUDE=%%INCLUDE:%OLDVC%=%NEWVC%%%"
call set "LIB=%%LIB:%OLDVC%=%NEWVC%%%"
call set "LIBPATH=%%LIBPATH:%OLDVC%=%NEWVC%%%"
set "VCToolsInstallDir=%NEWVC%\"
set "LLVM_ROOT=C:/dusk/toolchain/clang+llvm-22.1.8-x86_64-pc-windows-msvc"
set "PATH=%LLVM_ROOT%\bin;%PATH%"
cmake -S "%SRC%" -B "%BUILD%" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreadedDLL ^
 "-DCMAKE_C_COMPILER=%LLVM_ROOT%/bin/clang-cl.exe" "-DCMAKE_CXX_COMPILER=%LLVM_ROOT%/bin/clang-cl.exe" ^
 "-DCMAKE_LINKER=%LLVM_ROOT%/bin/lld-link.exe" "-DCMAKE_AR=%LLVM_ROOT%/bin/llvm-lib.exe" ^
 "-DCMAKE_CXX_FLAGS=-EHsc -DWIN32 -D_WINDOWS -DNOMINMAX" -DGNS_SPIKE_INSTALL=C:/dusk/gns_auth/install ^
 -DDUSK_RELAY_HOST=ON "-DDUSK_SHARE_SRC=%EGL%" "-DDUSK_EGLANTINE_SRC=%EGL%" || exit /b 1
cmake --build "%BUILD%" --target dusk-relay -j 1 || exit /b 1
echo === BUILD OK
