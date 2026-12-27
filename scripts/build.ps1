param(
    [ValidateSet("debug", "debugoptimized", "release", "minsize")]
    [string]$BuildType = "release",
    [switch]$FetchDependencies,
    [switch]$DmlOnly
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$dependencyRoot = Join-Path $root ".deps\onnxruntime-v1.32.0"
$dependencyHeader =
    Join-Path $dependencyRoot "build\native\include\onnxruntime_c_api.h"
$dependencyCudaProvider =
    Join-Path $dependencyRoot `
        "runtimes\win-x64\native\onnxruntime_providers_cuda.dll"
$dependencyCudaManifest =
    Join-Path $dependencyRoot `
        "runtimes\win-x64\native\cuda-runtime.txt"
$dependencyTensorRtProvider =
    Join-Path $dependencyRoot `
        "runtimes\win-x64\native\onnxruntime_providers_tensorrt.dll"
$dependencyTensorRtManifest =
    Join-Path $dependencyRoot `
        "runtimes\win-x64\native\tensorrt-runtime.txt"
$buildRoot = Join-Path $root "build"
$installRoot = Join-Path $buildRoot "install"

if ($FetchDependencies -or
    -not (Test-Path $dependencyHeader) -or
    (-not $DmlOnly -and
     (-not (Test-Path $dependencyCudaProvider) -or
      -not (Test-Path $dependencyCudaManifest) -or
      -not (Test-Path $dependencyTensorRtProvider) -or
      -not (Test-Path $dependencyTensorRtManifest)))) {
    $fetchArguments = @()
    if (-not $DmlOnly) {
        $fetchArguments += "-EnableCuda"
        $fetchArguments += "-EnableTensorRt"
    }
    & (Join-Path $PSScriptRoot "fetch_onnxruntime_dml.ps1") `
        @fetchArguments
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
$mesonOptions = Join-Path $root "meson.options"
if ((Test-Path $buildRoot) -and -not (Test-Path $mesonCoreData)) {
    Remove-Item $buildRoot -Recurse -Force
}

$env:CC = $compiler
$env:CXX = $compilerxx
$env:PATH = "$toolchainDirectory;$env:PATH"
$ortCudaEnabled = if ($DmlOnly) { "false" } else { "true" }
$ortTensorRtEnabled = $ortCudaEnabled

$setupArguments = @(
    "setup",
    $buildRoot,
    $root,
    "--backend=ninja",
    "--buildtype=$BuildType",
    "--prefix=$installRoot",
    "-Dort-root=$dependencyRoot",
    "-Dort-cuda=$ortCudaEnabled",
    "-Dort-trt=$ortTensorRtEnabled",
    "-Dtoolchain-runtime-dir=$toolchainDirectory"
)
if (Test-Path $mesonCoreData) {
    $optionsChanged =
        (Get-Item $mesonOptions).LastWriteTimeUtc -gt `
        (Get-Item $mesonCoreData).LastWriteTimeUtc
    $setupArguments += if ($optionsChanged) {
        "--wipe"
    } else {
        "--reconfigure"
    }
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

$installBin = Join-Path $installRoot "bin"
New-Item -ItemType Directory -Force $installBin | Out-Null
$currentCudaRuntimeNames = @()
$currentTensorRtRuntimeNames = @()
if (-not $DmlOnly) {
    $currentCudaRuntimeNames = @(
        Get-Content $dependencyCudaManifest
    )
    $currentCudaRuntimeNames +=
        "onnxruntime_providers_cuda.dll"
    $currentTensorRtRuntimeNames = @(
        Get-Content $dependencyTensorRtManifest
    )
    $currentTensorRtRuntimeNames +=
        "onnxruntime_providers_tensorrt.dll"
}
$knownCudaRuntimeNames = @(
    "onnxruntime_providers_cuda.dll",
    "cudart64_13.dll",
    "cublas64_13.dll",
    "cublasLt64_13.dll",
    "cudnn64_9.dll",
    "cudnn_graph64_9.dll",
    "cudnn_heuristic64_9.dll",
    "cudnn_ops64_9.dll",
    "cudnn_engines_precompiled64_9.dll",
    "cudnn_engines_runtime_compiled64_9.dll",
    "cudnn_engines_tensor_ir64_9.dll",
    "cudnn_adv64_9.dll",
    "cudnn_cnn64_9.dll",
    "cudnn_ext64_9.dll",
    "cufft64_12.dll",
    "curand64_10.dll",
    "cusolver64_12.dll",
    "cusparse64_12.dll",
    "nvfatbin_130_0.dll",
    "nvJitLink_130_0.dll",
    "nvrtc64_130_0.dll",
    "nvrtc-builtins64_135.dll",
    "nvvm64_40_0.dll"
)
foreach ($name in $knownCudaRuntimeNames) {
    if ($currentCudaRuntimeNames -notcontains $name) {
        Remove-Item -LiteralPath `
            (Join-Path $installBin $name) `
            -Force -ErrorAction SilentlyContinue
    }
}
$knownTensorRtRuntimeNames = @(
    # Include obsolete data-center resource names here so an older staged
    # package is cleaned when rebuilding the GeForce-only distribution.
    "onnxruntime_providers_tensorrt.dll",
    "nvinfer_11.dll",
    "nvinfer_plugin_11.dll",
    "nvonnxparser_11.dll",
    "nvinfer_builder_resource_ptx_11.dll",
    "nvinfer_builder_resource_sm75_11.dll",
    "nvinfer_builder_resource_sm80_11.dll",
    "nvinfer_builder_resource_sm86_11.dll",
    "nvinfer_builder_resource_sm89_11.dll",
    "nvinfer_builder_resource_sm90_11.dll",
    "nvinfer_builder_resource_sm100_11.dll",
    "nvinfer_builder_resource_sm120_11.dll"
)
foreach ($name in $knownTensorRtRuntimeNames) {
    if ($currentTensorRtRuntimeNames -notcontains $name) {
        Remove-Item -LiteralPath `
            (Join-Path $installBin $name) `
            -Force -ErrorAction SilentlyContinue
    }
}
if ($DmlOnly) {
    $installLicenses = Join-Path $installBin "licenses"
    foreach ($name in @(
        "NVIDIA-CUDA-13.5.0-LICENSE.txt",
        "NVIDIA-CUDA-13.5.0-MATH-LIBRARIES-LICENSE.txt",
        "cuDNN-9.29.0.40-LICENSE.txt",
        "NVIDIA-TensorRT-11.5.0.63-LICENSE.txt"
    )) {
        Remove-Item -LiteralPath `
            (Join-Path $installLicenses $name) `
            -Force -ErrorAction SilentlyContinue
    }
}

& $meson install -C $buildRoot
if ($LASTEXITCODE -ne 0) {
    throw "Meson 安装失败"
}

