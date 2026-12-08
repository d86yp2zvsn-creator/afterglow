@echo off
rem (windows) Builds afterglow_vk.dll: VS 2022 vcvars (MSVC 14.51 headers and libraries), clang 22 for the MSVC target, lld-link.
rem Usage: scripts\build_vk_win.cmd [build_vk.py arguments, e.g. -j 6 --force]. Any variable below that is already set wins.
setlocal
if not defined AG_VCVARS set "AG_VCVARS=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
if not defined AG_OLDVC set "AG_OLDVC=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Tools\MSVC\14.44.35207"
if not defined AG_NEWVC set "AG_NEWVC=C:\dusk\msvc\14.51.36231"
if not defined AG_LLVM_BIN set "AG_LLVM_BIN=C:\dusk\toolchain\clang+llvm-22.1.8-x86_64-pc-windows-msvc\bin"
if not defined VULKAN_HEADERS_DIR set "VULKAN_HEADERS_DIR=C:\dusk\cpm\vulkanheaders\v1.4.345"
if not defined SPIRV_HEADERS_DIR set "SPIRV_HEADERS_DIR=C:\dusk\cpm\spirv-headers\vulkan-sdk-1.4.341.0"
if not defined VMA_DIR set "VMA_DIR=C:\dusk\cpm\vulkanmemoryallocator\v3.3.0"
rem (not linked on Windows: vk_main.cpp loads vulkan-1.dll at run time; set so build_vk.py never looks for nix-build)
if not defined VULKAN_LOADER_DIR set "VULKAN_LOADER_DIR=C:\dusk\VulkanSDK"
if not defined WORK_DIR set "WORK_DIR=C:\dusk\afterglow-work"

rem (vcvars asks vswhere, which the Visual Studio Installer keeps off PATH)
set "PATH=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer;%PATH%"
call "%AG_VCVARS%" >nul || exit /b 1
rem (as C:\dusk\build_v33.cmd: MSVC 14.51's headers and libraries in place of VS 2022's 14.44, when that copy exists)
if exist "%AG_NEWVC%\include" (
    call set "INCLUDE=%%INCLUDE:%AG_OLDVC%=%AG_NEWVC%%%"
    call set "LIB=%%LIB:%AG_OLDVC%=%AG_NEWVC%%%"
    call set "LIBPATH=%%LIBPATH:%AG_OLDVC%=%AG_NEWVC%%%"
    set "VCToolsInstallDir=%AG_NEWVC%\"
)
set "PATH=%AG_LLVM_BIN%;%PATH%"

python "%~dp0build_vk.py" %*
exit /b %ERRORLEVEL%
