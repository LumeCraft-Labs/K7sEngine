param(
    [ValidateSet("debug", "debugoptimized", "release", "minsize")]
    [string]$BuildType = "release",
    [switch]$FetchDependencies
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$dependencyRoot = Join-Path $root ".deps\onnxruntime-directml-1.24.4"
$dependencyHeader =
    Join-Path $dependencyRoot "build\native\include\onnxruntime_c_api.h"
$buildRoot = Join-Path $root "build"
$installRoot = Join-Path $buildRoot "install"

if ($FetchDependencies -or -not (Test-Path $dependencyHeader)) {
    & (Join-Path $PSScriptRoot "fetch_onnxruntime_dml.ps1")
}

$meson = (Get-Command meson -ErrorAction SilentlyContinue).Source
if (-not $meson) {
    foreach ($candidate in @(
        "C:\msys64\clang64\bin\meson.exe",
        "C:\msys64\ucrt64\bin\meson.exe"
    )) {
        if (Test-Path $candidate) {
            $meson = $candidate
            break
        }
    }
}
if (-not $meson) {
    throw "未找到 Meson；请安装 Meson 1.3 或更高版本"
}

$toolchainDirectory = "C:\msys64\clang64\bin"
$clang = Join-Path $toolchainDirectory "clang.exe"
$clangxx = Join-Path $toolchainDirectory "clang++.exe"
$ninja = Join-Path $toolchainDirectory "ninja.exe"
if (-not ((Test-Path $clang) -and
          (Test-Path $clangxx) -and
          (Test-Path $ninja))) {
    $clang = (Get-Command clang -ErrorAction SilentlyContinue).Source
    $clangxx = (Get-Command clang++ -ErrorAction SilentlyContinue).Source
    $ninja = (Get-Command ninja -ErrorAction SilentlyContinue).Source
    $toolchainDirectory = Split-Path $clang -Parent
}
if (-not ((Test-Path $clang) -and
          (Test-Path $clangxx) -and
          (Test-Path $ninja))) {
    throw "未找到支持 C23/C++23 的 Clang 与 Ninja"
}

$mesonCoreData = Join-Path $buildRoot "meson-private\coredata.dat"
if ((Test-Path $buildRoot) -and -not (Test-Path $mesonCoreData)) {
    Remove-Item $buildRoot -Recurse -Force
}

$env:CC = $clang
$env:CXX = $clangxx
$env:PATH = "$toolchainDirectory;$env:PATH"

$setupArguments = @(
    "setup",
    $buildRoot,
    $root,
    "--backend=ninja",
    "--buildtype=$BuildType",
    "--prefix=$installRoot",
    "-Dort-root=$dependencyRoot",
    "-Dtoolchain-runtime-dir=$toolchainDirectory"
)
if (Test-Path $mesonCoreData) {
    $setupArguments += "--reconfigure"
}

& $meson @setupArguments
if ($LASTEXITCODE -ne 0) {
    throw "Meson 配置失败"
}
& $meson compile -C $buildRoot
if ($LASTEXITCODE -ne 0) {
    throw "Meson 编译失败"
}
& $meson test -C $buildRoot --print-errorlogs
if ($LASTEXITCODE -ne 0) {
    throw "Meson 测试失败"
}
& $meson install -C $buildRoot
if ($LASTEXITCODE -ne 0) {
    throw "Meson 安装失败"
}

