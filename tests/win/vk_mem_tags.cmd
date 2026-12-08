@echo off
rem The renderer's buffer names in HOS_MEM_REPORT without the game or a GPU (tests\win\vk_mem_tags.py: two small test exes, a syntax check).
rem Usage: tests\win\vk_mem_tags.cmd [--keep] [--no-syntax]. The Vulkan header folders default as in scripts\build_vk_win.cmd.
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
if not defined VULKAN_HEADERS_DIR set "VULKAN_HEADERS_DIR=C:\dusk\cpm\vulkanheaders\v1.4.345"
if not defined SPIRV_HEADERS_DIR set "SPIRV_HEADERS_DIR=C:\dusk\cpm\spirv-headers\vulkan-sdk-1.4.341.0"
if not defined VMA_DIR set "VMA_DIR=C:\dusk\cpm\vulkanmemoryallocator\v3.3.0"
set "PYTHONIOENCODING=utf-8"
python -u "%~dp0vk_mem_tags.py" %*
