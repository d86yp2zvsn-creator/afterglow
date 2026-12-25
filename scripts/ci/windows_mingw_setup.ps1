# Pinned inputs for the Windows llvm-mingw cross-build. Repository Actions
# variables of the same name override these defaults; the sysroot has none.
$ErrorActionPreference = "Stop"

$pinnedDefaults = @{
    "WIN_LLVM_MINGW_URL" = "https://github.com/mstorsjo/llvm-mingw/releases/download/20261117/llvm-mingw-20261117-ucrt-x86_64.zip"
    "WIN_LLVM_MINGW_SHA256" = "4d002e330a0f703625aa5ccbc37e96f8f824413e163bfc7336774aabd2c3a412"
    "WIN_VULKAN_HEADERS_URL" = "https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/v1.4.345.tar.gz"
    "WIN_VULKAN_HEADERS_SHA256" = "99e19205df172c33229f18b5574c9258bc73ea229ec7d6b04daa357b2430f6c8"
    "WIN_SPIRV_HEADERS_URL" = "https://github.com/KhronosGroup/SPIRV-Headers/archive/refs/tags/vulkan-sdk-1.4.341.0.tar.gz"
    "WIN_SPIRV_HEADERS_SHA256" = "cab0a654c4917e16367483296b44cdb1d614e3120c721beafcd37e3a8580486c"
    "WIN_VMA_URL" = "https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator/archive/refs/tags/v3.3.0.tar.gz"
    "WIN_VMA_SHA256" = "c4f6bbe6b5a45c2eb610ca9d231158e313086d5b1a40c9922cb42b597419b14e"
    "WIN_LZ4_SRC_URL" = "https://github.com/lz4/lz4/archive/refs/tags/v1.11.1.tar.gz"
    "WIN_LZ4_SRC_SHA256" = "683fed08a844ad012196381e40badf80c0bbe4962959761416d41c9e67d77ec7"
    "WIN_ZSTD_SRC_URL" = "https://github.com/facebook/zstd/archive/refs/tags/v1.5.7.tar.gz"
    "WIN_ZSTD_SRC_SHA256" = "37d7284556b20954e56e1ca85b80226768902e2edabd3b649e9e72c0c9012ee3"
}

function Get-ArchiveInput([string]$Name) {
    $value = [Environment]::GetEnvironmentVariable($Name)
    if ([string]::IsNullOrWhiteSpace($value) -and $pinnedDefaults.ContainsKey($Name)) {
        return $pinnedDefaults[$Name]
    }
    if ([string]::IsNullOrWhiteSpace($value)) {
        throw "$Name is not set. Configure repository Actions variable $Name; WIN_SYSROOT_URL and WIN_SYSROOT_SHA256 are required and must name one project-hosted .tar.gz or .zip archive with one top-level folder containing include/, lib/, bin/, LICENSE.txt and share/licenses/."
    }
    return $value
}

function Get-Archive([string]$UrlName, [string]$ShaName, [string]$Destination) {
    $url = Get-ArchiveInput $UrlName
    $expected = (Get-ArchiveInput $ShaName).ToLowerInvariant()
    New-Item -ItemType Directory -Force -Path $Destination | Out-Null
    $isZip = $url -match '\.zip($|\?)'
    $archiveName = if ($isZip) { "download.zip" } else { "download.bin" }
    $archive = Join-Path $Destination $archiveName
    Invoke-WebRequest -Uri $url -OutFile $archive -UseBasicParsing
    $actual = (Get-FileHash -Algorithm SHA256 -LiteralPath $archive).Hash.ToLowerInvariant()
    if ($actual -ne $expected) {
        throw "$UrlName SHA256 mismatch: expected $expected, got $actual"
    }
    if ($isZip) {
        Expand-Archive -LiteralPath $archive -DestinationPath $Destination -Force
    } else {
        tar -xf $archive -C $Destination
        if ($LASTEXITCODE -ne 0) { throw "$UrlName could not be extracted" }
    }
    Remove-Item -LiteralPath $archive
}

function Find-Dir([string]$Root, [string]$RelativeFile) {
    if (Test-Path -LiteralPath (Join-Path $Root $RelativeFile)) {
        return $Root
    }
    $hit = Get-ChildItem -LiteralPath $Root -Directory -Recurse -ErrorAction SilentlyContinue |
        Where-Object { Test-Path -LiteralPath (Join-Path $_.FullName $RelativeFile) } |
        Select-Object -First 1
    if (-not $hit) { throw "archive has no directory containing $RelativeFile" }
    return $hit.FullName
}

function Set-BuildEnv([string]$Name, [string]$Value) {
    Add-Content -LiteralPath $env:GITHUB_ENV -Value "$Name=$Value"
    Set-Item -Path "Env:$Name" -Value $Value
}

$root = Join-Path $env:RUNNER_TEMP "afterglow-win-deps"
New-Item -ItemType Directory -Force -Path $root | Out-Null

$mingwRoot = Join-Path $root "llvm-mingw"
$sysrootRoot = Join-Path $root "sysroot"
$vkRoot = Join-Path $root "vulkan-headers"
$spirvRoot = Join-Path $root "spirv-headers"
$vmaRoot = Join-Path $root "vma"
$lz4Root = Join-Path $root "lz4"
$zstdRoot = Join-Path $root "zstd"

Get-Archive "WIN_LLVM_MINGW_URL" "WIN_LLVM_MINGW_SHA256" $mingwRoot
Get-Archive "WIN_SYSROOT_URL" "WIN_SYSROOT_SHA256" $sysrootRoot
Get-Archive "WIN_VULKAN_HEADERS_URL" "WIN_VULKAN_HEADERS_SHA256" $vkRoot
Get-Archive "WIN_SPIRV_HEADERS_URL" "WIN_SPIRV_HEADERS_SHA256" $spirvRoot
Get-Archive "WIN_VMA_URL" "WIN_VMA_SHA256" $vmaRoot
Get-Archive "WIN_LZ4_SRC_URL" "WIN_LZ4_SRC_SHA256" $lz4Root
Get-Archive "WIN_ZSTD_SRC_URL" "WIN_ZSTD_SRC_SHA256" $zstdRoot

$mingw = Find-Dir $mingwRoot "bin\clang.exe"
$sysroot = Find-Dir $sysrootRoot "include"
$vulkan = Find-Dir $vkRoot "include\vulkan\vulkan.h"
$spirv = Find-Dir $spirvRoot "include\spirv\unified1\spirv.h"
$vma = Find-Dir $vmaRoot "include\vk_mem_alloc.h"
$lz4 = Find-Dir $lz4Root "lib\lz4.c"
$zstd = Find-Dir $zstdRoot "lib\zstd.h"

Set-BuildEnv "AFTERGLOW_MINGW" $mingw
Set-BuildEnv "RX_WIN_SYSROOT" $sysroot
Set-BuildEnv "VULKAN_HEADERS_DIR" $vulkan
Set-BuildEnv "SPIRV_HEADERS_DIR" $spirv
Set-BuildEnv "VMA_DIR" $vma
Set-BuildEnv "AG_LZ4_SRC" $lz4
Set-BuildEnv "AG_ZSTD_SRC" $zstd
Set-BuildEnv "RX_TARGET" "windows"

$workDir = [Environment]::GetEnvironmentVariable("WORK_DIR")
if ([string]::IsNullOrWhiteSpace($workDir)) {
    $workDir = Join-Path $env:GITHUB_WORKSPACE "work"
}
Set-BuildEnv "WORK_DIR" $workDir

$mingwBin = Join-Path $mingw "bin"
$sysrootBin = Join-Path $sysroot "bin"
if (-not (Test-Path -LiteralPath $sysrootBin)) {
    throw "Windows sysroot has no bin\: it must hold the runtime DLLs (SDL2, FFmpeg, OpenSSL, opus)"
}
Add-Content -LiteralPath $env:GITHUB_PATH -Value $sysrootBin
Add-Content -LiteralPath $env:GITHUB_PATH -Value $mingwBin
$env:PATH = "$mingwBin;$sysrootBin;$env:PATH"

# gnullvm needs the target-prefixed llvm-mingw tools; CXXSTDLIB_STATIC makes cc-rs link libc++ statically.
Set-BuildEnv "CC_x86_64_pc_windows_gnullvm" (Join-Path $mingwBin "x86_64-w64-mingw32-clang.exe")
Set-BuildEnv "CXX_x86_64_pc_windows_gnullvm" (Join-Path $mingwBin "x86_64-w64-mingw32-clang++.exe")
Set-BuildEnv "AR_x86_64_pc_windows_gnullvm" (Join-Path $mingwBin "x86_64-w64-mingw32-ar.exe")
Set-BuildEnv "CARGO_TARGET_X86_64_PC_WINDOWS_GNULLVM_LINKER" (Join-Path $mingwBin "x86_64-w64-mingw32-clang.exe")
Set-BuildEnv "CXXSTDLIB_STATIC_x86_64_pc_windows_gnullvm" "1"
$mingwLib = (Join-Path $mingw "x86_64-w64-mingw32\lib").Replace('\', '/')
Set-BuildEnv "RUSTFLAGS" "-L native=$mingwLib"

Write-Host "llvm-mingw: $mingw"
Write-Host "Windows sysroot: $sysroot"
