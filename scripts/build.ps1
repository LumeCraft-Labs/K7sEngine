param(
    [ValidateSet("debug", "debugoptimized", "release", "minsize")]
    [string]$BuildType = "release",
    [switch]$FetchDependencies
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$dependencyRoot = Join-Path $root ".deps\onnxruntime-v1.32.0"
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

$compiler = $null
$compilerxx = $null
$ninja = $null
$toolchainDirectory = $null
foreach ($candidate in @(
    [pscustomobject]@{
        Directory = "C:\msys64\clang64\bin"
        C = "clang.exe"
        Cxx = "clang++.exe"
    },
    [pscustomobject]@{
        Directory = "C:\msys64\ucrt64\bin"
        C = "gcc.exe"
        Cxx = "g++.exe"
    }
)) {
    $candidateCompiler =
        Join-Path $candidate.Directory $candidate.C
    $candidateCompilerxx =
        Join-Path $candidate.Directory $candidate.Cxx
    $candidateNinja =
        Join-Path $candidate.Directory "ninja.exe"
    if ((Test-Path $candidateCompiler) -and
        (Test-Path $candidateCompilerxx) -and
        (Test-Path $candidateNinja))
    {
        $compiler = $candidateCompiler
        $compilerxx = $candidateCompilerxx
        $ninja = $candidateNinja
        $toolchainDirectory = $candidate.Directory
        break
    }
}
if (-not $compiler) {
    throw "未找到支持 C23/C++23 的 Clang 或 GCC toolchain"
}

$mesonCoreData = Join-Path $buildRoot "meson-private\coredata.dat"
if ((Test-Path $buildRoot) -and -not (Test-Path $mesonCoreData)) {
    Remove-Item $buildRoot -Recurse -Force
}

$env:CC = $compiler
$env:CXX = $compilerxx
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

