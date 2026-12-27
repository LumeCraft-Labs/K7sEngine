param(
    [string]$Proxy = "http://127.0.0.1:7890",
    [ValidateRange(1, 128)]
    [int]$Parallel = [Math]::Max(
        1, [int]([Environment]::ProcessorCount / 2)),
    [switch]$EnableCuda,
    [switch]$EnableTensorRt
)

$ErrorActionPreference = "Stop"
$ProgressPreference = "SilentlyContinue"

$Version = "1.32.0"
$Tag = "v$Version"
$Commit = "fab30a46491a40f5e4c968b80e8a59acbbb91b53"
$DirectMLVersion = "1.15.4"
$CppWinRTVersion = "2.0.201201.7"
$ProtobufToolsVersion = "3.33.6"
$CudaVersion = "13.5.0"
$CudaRedistribBase =
    "https://developer.download.nvidia.com/compute/cuda/redist/"
$CudnnVersion = "9.29.0.40"
$CudnnRelease = "9.29.0"
$CudnnRedistribBase =
    "https://developer.download.nvidia.com/compute/cudnn/redist/"
$TensorRtVersion = "11.5.0.63"
$TensorRtTag = "v11.5"
$TensorRtCommit =
    "7fe18f085276e1e1dd1f872c5b6568143b31b57d"
$TensorRtRuntimeNames = @(
    "nvinfer_11.dll",
    "nvinfer_plugin_11.dll",
    "nvonnxparser_11.dll",
    "nvinfer_builder_resource_ptx_11.dll",
    "nvinfer_builder_resource_sm75_11.dll",
    "nvinfer_builder_resource_sm86_11.dll",
    "nvinfer_builder_resource_sm89_11.dll",
    "nvinfer_builder_resource_sm120_11.dll"
)

$env:http_proxy = $Proxy
$env:https_proxy = $Proxy
$env:all_proxy = $Proxy
$env:HTTP_PROXY = $Proxy
$env:HTTPS_PROXY = $Proxy
$env:ALL_PROXY = $Proxy

$root = Split-Path -Parent $PSScriptRoot
$dependencies = Join-Path $root ".deps"
$enableCudaBackend =
    [bool]$EnableCuda -or [bool]$EnableTensorRt
$sourceRoot = Join-Path $dependencies "onnxruntime-v$Version"
$buildDirectoryName =
    if ($enableCudaBackend) {
        "ort-cuda-v$Version"
    } else {
        "onnxruntime-v$Version-build"
    }
$buildRoot = Join-Path $dependencies $buildDirectoryName
$packageRoot = Join-Path $buildRoot "packages"
$dmlSdkRoot = Join-Path $dependencies "DirectML-$DirectMLVersion-sdk"
$cudaRoot = Join-Path $dependencies "cuda-v$CudaVersion"
$cudnnPackageRoot =
    Join-Path $dependencies "cudnn-cu13-$CudnnVersion"
$cudaArchiveRoot = Join-Path $cudaRoot "archives"
$cudnnHome =
    Join-Path $cudnnPackageRoot "nvidia\cudnn"
$tensorrtPackageRoot = Join-Path $dependencies `
    "tensorrt-cu13-$TensorRtVersion-runtime"
$tensorrtSourceRoot = Join-Path $dependencies `
    "TensorRT-v11.5-source"
$tensorrtSdkRoot = Join-Path $dependencies `
    "TensorRT-v11.5.0-sdk"
$entryScript = Join-Path $PSScriptRoot "ort_build_entry.py"
New-Item -ItemType Directory -Force $dependencies | Out-Null

$git = (Get-Command git -ErrorAction SilentlyContinue).Source
$uv = (Get-Command uv -ErrorAction SilentlyContinue).Source
if (-not $git) {
    throw "missing Git"
}
if (-not $uv) {
    throw "missing uv; install uv and retry"
}

function Get-VerifiedDownload(
    [string]$Uri,
    [string]$Destination,
    [string]$Sha256
) {
    New-Item -ItemType Directory -Force `
        (Split-Path -Parent $Destination) | Out-Null
    if (Test-Path $Destination) {
        $actual = (Get-FileHash `
            -LiteralPath $Destination -Algorithm SHA256).Hash
        if ($actual.Equals(
                $Sha256, [StringComparison]::OrdinalIgnoreCase)) {
            return
        }
        Remove-Item -LiteralPath $Destination -Force
    }
    Invoke-WebRequest -UseBasicParsing `
        -Uri $Uri -OutFile $Destination
    $actual = (Get-FileHash `
        -LiteralPath $Destination -Algorithm SHA256).Hash
    if (-not $actual.Equals(
            $Sha256, [StringComparison]::OrdinalIgnoreCase)) {
        throw "SHA256 mismatch for $Destination"
    }
}

function Expand-RedistributableArchive(
    [string]$Archive,
    [string]$Destination,
    [string]$Component
) {
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $zip = [IO.Compression.ZipFile]::OpenRead($Archive)
    try {
        foreach ($entry in $zip.Entries) {
            $separator = $entry.FullName.IndexOf("/")
            if ($separator -lt 0 -or
                $separator -eq $entry.FullName.Length - 1) {
                continue
            }
            $relative = $entry.FullName.Substring(
                $separator + 1).Replace("/", "\")
            if ($relative.Equals("LICENSE",
                    [StringComparison]::OrdinalIgnoreCase)) {
                $target = Join-Path $Destination `
                    "licenses\$Component.txt"
            } else {
                $target = Join-Path $Destination $relative
            }
            if ($entry.FullName.EndsWith("/")) {
                New-Item -ItemType Directory -Force `
                    $target | Out-Null
                continue
            }
            New-Item -ItemType Directory -Force `
                (Split-Path -Parent $target) | Out-Null
            $input = $entry.Open()
            try {
                $output = [IO.File]::Open(
                    $target, [IO.FileMode]::Create,
                    [IO.FileAccess]::Write,
                    [IO.FileShare]::None)
                try {
                    $input.CopyTo($output)
                } finally {
                    $output.Dispose()
                }
            } finally {
                $input.Dispose()
            }
        }
    } finally {
        $zip.Dispose()
    }
}

function Install-CudaToolkit {
    param(
        [psobject]$Manifest,
        [string]$Platform
    )
    foreach ($directory in @($cudaRoot, $cudaArchiveRoot)) {
        New-Item -ItemType Directory -Force `
            $directory | Out-Null
    }
    $components = @(
        "cccl",
        "cuda_crt",
        "cuda_cudart",
        "cuda_cuobjdump",
        "cuda_cuxxfilt",
        "cuda_nvcc",
        "cuda_nvdisasm",
        "cuda_nvml_dev",
        "cuda_nvprune",
        "cuda_nvrtc",
        "cuda_nvtx",
        "cuda_opencl",
        "cuda_profiler_api",
        "cuda_tileiras",
        "libcublas",
        "libcufft",
        "libcurand",
        "libcusolver",
        "libcusparse",
        "libnvfatbin",
        "libnvjitlink",
        "libnvptxcompiler",
        "libnvvm"
    )
    foreach ($component in $components) {
        $metadata = $Manifest.$component
        $archive = $metadata.$Platform
        if (-not $archive) {
            throw "CUDA component $component has no $Platform archive"
        }
        $marker = Join-Path $cudaRoot `
            ".installed\$component-$($metadata.version).txt"
        if (Test-Path $marker) {
            continue
        }
        $download = Join-Path $cudaArchiveRoot `
            (Split-Path -Leaf $archive.relative_path)
        Get-VerifiedDownload `
            -Uri ($CudaRedistribBase + $archive.relative_path) `
            -Destination $download -Sha256 $archive.sha256
        Expand-RedistributableArchive `
            -Archive $download -Destination $cudaRoot `
            -Component $component
        New-Item -ItemType Directory -Force `
            (Split-Path -Parent $marker) | Out-Null
        Set-Content -LiteralPath $marker `
            -Value $archive.sha256 -Encoding ascii
    }
    $versionFile = Join-Path $cudaRoot "version.json"
    @{
        cuda = @{
            name = "CUDA SDK"
            version = $CudaVersion
        }
    } | ConvertTo-Json -Depth 4 |
        Set-Content -LiteralPath $versionFile -Encoding utf8
    $nvccExe = Join-Path $cudaRoot "bin\nvcc.exe"
    $nvccExtensionless = Join-Path $cudaRoot "bin\nvcc"
    if (-not (Test-Path $nvccExe)) {
        throw "CUDA redistributable did not contain bin\nvcc.exe"
    }
    if (-not (Test-Path $nvccExtensionless)) {
        Copy-Item -Force $nvccExe $nvccExtensionless
    }
}

function Install-Cudnn {
    $cudnnHeader =
        Join-Path $cudnnHome "include\cudnn_version.h"
    $cudnnRuntime =
        Join-Path $cudnnHome "bin\cudnn64_9.dll"
    $cudnnLibrary =
        Join-Path $cudnnHome "lib\x64\cudnn.lib"
    if (-not (Test-Path $cudnnHeader) -or
        -not (Test-Path $cudnnRuntime)) {
        & $uv pip install --target $cudnnPackageRoot `
            --no-deps "nvidia-cudnn-cu13==$CudnnVersion"
        if ($LASTEXITCODE -ne 0) {
            throw "failed to install cuDNN $CudnnVersion"
        }
    }
    if (Test-Path $cudnnLibrary) {
        return
    }

    $manifestUri =
        $CudnnRedistribBase + "redistrib_$CudnnRelease.json"
    $manifest = Invoke-RestMethod $manifestUri
    if ($manifest.cudnn.version -ne $CudnnVersion) {
        throw "cuDNN manifest version does not match $CudnnVersion"
    }
    $archive = $manifest.cudnn."windows-x86_64".cuda13
    $download = Join-Path $cudaArchiveRoot `
        (Split-Path -Leaf $archive.relative_path)
    Get-VerifiedDownload `
        -Uri ($CudnnRedistribBase + $archive.relative_path) `
        -Destination $download -Sha256 $archive.sha256

    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $zip = [IO.Compression.ZipFile]::OpenRead($download)
    try {
        $libraryEntry = $zip.Entries |
            Where-Object {
                $_.FullName -match
                    '/lib/(?:[^/]+/)?x64/cudnn\.lib$'
            } |
            Select-Object -First 1
        if (-not $libraryEntry) {
            throw "cuDNN archive does not contain lib/x64/cudnn.lib"
        }
        New-Item -ItemType Directory -Force `
            (Split-Path -Parent $cudnnLibrary) | Out-Null
        $input = $libraryEntry.Open()
        try {
            $output = [IO.File]::Open(
                $cudnnLibrary, [IO.FileMode]::Create,
                [IO.FileAccess]::Write,
                [IO.FileShare]::None)
            try {
                $input.CopyTo($output)
            } finally {
                $output.Dispose()
            }
        } finally {
            $input.Dispose()
        }
    } finally {
        $zip.Dispose()
    }
}

function Install-TensorRtRuntime {
    $runtimeDirectory =
        Join-Path $tensorrtPackageRoot "tensorrt_libs"
    $metadataPath = Join-Path $tensorrtPackageRoot `
        "tensorrt_cu13_libs-$TensorRtVersion.dist-info\METADATA"
    $runtimeReady =
        (Test-Path $metadataPath) -and
        (Select-String -Quiet -LiteralPath $metadataPath `
            -SimpleMatch -Pattern "Version: $TensorRtVersion")
    foreach ($name in $TensorRtRuntimeNames) {
        if (-not (Test-Path (Join-Path $runtimeDirectory $name))) {
            $runtimeReady = $false
            break
        }
    }
    if ($runtimeReady) {
        return
    }
    New-Item -ItemType Directory -Force `
        $tensorrtPackageRoot | Out-Null
    & $uv pip install --target $tensorrtPackageRoot `
        --no-deps "tensorrt_cu13_libs==$TensorRtVersion"
    if ($LASTEXITCODE -ne 0) {
        throw "failed to install TensorRT $TensorRtVersion runtime"
    }
    if (-not (Select-String -Quiet -LiteralPath $metadataPath `
            -SimpleMatch -Pattern "Version: $TensorRtVersion")) {
        throw "TensorRT runtime version does not match $TensorRtVersion"
    }
    foreach ($name in $TensorRtRuntimeNames) {
        if (-not (Test-Path (Join-Path $runtimeDirectory $name))) {
            throw "TensorRT runtime DLL is missing: $name"
        }
    }
}

function New-MsvcImportLibrary {
    param(
        [string]$DllPath,
        [string]$LibraryPath,
        [string]$VsDevCmd
    )
    $dumpCommand =
        'call "{0}" -arch=x64 -host_arch=x64 >nul && ' +
        'dumpbin /exports "{1}"'
    $dumpCommand = $dumpCommand -f $VsDevCmd, $DllPath
    $dumpOutput = & $env:ComSpec /d /s /c $dumpCommand
    if ($LASTEXITCODE -ne 0) {
        throw "failed to inspect exports for $DllPath"
    }
    $exports = @(
        foreach ($line in $dumpOutput) {
            if ($line -match
                '^\s*\d+\s+[0-9A-Fa-f]+\s+[0-9A-Fa-f]+\s+(\S+)\s*$') {
                $Matches[1]
            }
        }
    )
    if ($exports.Count -eq 0) {
        throw "TensorRT DLL has no named exports: $DllPath"
    }
    $definitionPath =
        [IO.Path]::ChangeExtension($LibraryPath, ".def")
    @(
        "LIBRARY $(Split-Path -Leaf $DllPath)"
        "EXPORTS"
        $exports
    ) | Set-Content -LiteralPath $definitionPath `
        -Encoding ascii
    $libraryCommand =
        'call "{0}" -arch=x64 -host_arch=x64 >nul && ' +
        'lib /nologo /machine:x64 /def:"{1}" /out:"{2}"'
    $libraryCommand = $libraryCommand -f `
        $VsDevCmd, $definitionPath, $LibraryPath
    & $env:ComSpec /d /s /c $libraryCommand
    if ($LASTEXITCODE -ne 0 -or
        -not (Test-Path $LibraryPath)) {
        throw "failed to create MSVC import library for $DllPath"
    }
}

function Install-TensorRtSdk {
    param([string]$VsDevCmd)
    $versionHeader =
        Join-Path $tensorrtSourceRoot "include\NvInferVersion.h"
    $versionContent = Get-Content -Raw $versionHeader
    foreach ($entry in @(
        @{ Macro = "TRT_MAJOR_ENTERPRISE"; Value = "11" },
        @{ Macro = "TRT_MINOR_ENTERPRISE"; Value = "5" },
        @{ Macro = "TRT_PATCH_ENTERPRISE"; Value = "0" },
        @{ Macro = "TRT_BUILD_ENTERPRISE"; Value = "63" }
    )) {
        $pattern =
            "(?m)^#define $($entry.Macro)\s+" +
            "$($entry.Value)\s*$"
        if ($versionContent -notmatch $pattern) {
            throw (
                "TensorRT source version does not match " +
                "$TensorRtVersion at $($entry.Macro)")
        }
    }

    foreach ($directory in @(
        (Join-Path $tensorrtSdkRoot "include"),
        (Join-Path $tensorrtSdkRoot "lib"),
        (Join-Path $tensorrtSdkRoot "bin")
    )) {
        if (Test-Path $directory) {
            Remove-Item -LiteralPath $directory `
                -Recurse -Force
        }
        New-Item -ItemType Directory -Force `
            $directory | Out-Null
    }
    Copy-Item -Force -Recurse `
        (Join-Path $tensorrtSourceRoot "include\*") `
        (Join-Path $tensorrtSdkRoot "include")
    $packageRuntimeDirectory =
        Join-Path $tensorrtPackageRoot "tensorrt_libs"
    foreach ($name in $TensorRtRuntimeNames) {
        Copy-Item -Force `
            (Join-Path $packageRuntimeDirectory $name) `
            (Join-Path $tensorrtSdkRoot "bin")
    }
    $sdkLibraryDirectory =
        Join-Path $tensorrtSdkRoot "lib"
    New-MsvcImportLibrary `
        -DllPath (Join-Path $tensorrtSdkRoot "bin\nvinfer_11.dll") `
        -LibraryPath (Join-Path $sdkLibraryDirectory "nvinfer_11.lib") `
        -VsDevCmd $VsDevCmd
    New-MsvcImportLibrary `
        -DllPath (Join-Path $tensorrtSdkRoot "bin\nvonnxparser_11.dll") `
        -LibraryPath (Join-Path $sdkLibraryDirectory "nvonnxparser_11.lib") `
        -VsDevCmd $VsDevCmd
}

if (-not (Test-Path (Join-Path $sourceRoot ".git"))) {
    & $git clone --branch $Tag --depth 1 `
        "https://github.com/microsoft/onnxruntime.git" $sourceRoot
    if ($LASTEXITCODE -ne 0) {
        throw "failed to clone ONNX Runtime $Tag"
    }
} else {
    & $git -C $sourceRoot fetch --depth 1 origin "tag" $Tag
    if ($LASTEXITCODE -ne 0) {
        throw "failed to fetch ONNX Runtime $Tag"
    }
}
& $git -C $sourceRoot checkout --detach $Commit
if ($LASTEXITCODE -ne 0) {
    throw "failed to checkout ONNX Runtime $Tag"
}
if ((& $git -C $sourceRoot rev-parse HEAD).Trim() -ne $Commit) {
    throw "ONNX Runtime source is not the pinned $Tag commit"
}

if ($EnableTensorRt) {
    if (-not (Test-Path (Join-Path $tensorrtSourceRoot ".git"))) {
        & $git clone --branch $TensorRtTag --depth 1 `
            "https://github.com/NVIDIA/TensorRT.git" `
            $tensorrtSourceRoot
        if ($LASTEXITCODE -ne 0) {
            throw "failed to clone TensorRT $TensorRtTag"
        }
    } else {
        & $git -C $tensorrtSourceRoot fetch --depth 1 `
            origin "tag" $TensorRtTag
        if ($LASTEXITCODE -ne 0) {
            throw "failed to fetch TensorRT $TensorRtTag"
        }
    }
    & $git -C $tensorrtSourceRoot checkout --detach `
        $TensorRtCommit
    if ($LASTEXITCODE -ne 0) {
        throw "failed to checkout TensorRT $TensorRtTag"
    }
    if ((& $git -C $tensorrtSourceRoot rev-parse HEAD).Trim() -ne
        $TensorRtCommit) {
        throw "TensorRT source is not pinned to $TensorRtVersion"
    }
    Install-TensorRtRuntime
}

function Restore-NugetPackage(
    [string]$Id,
    [string]$PackageVersion
) {
    $lowerId = $Id.ToLowerInvariant()
    $packageName = "$Id.$PackageVersion"
    $archive = Join-Path $packageRoot "$packageName.nupkg"
    $destination = Join-Path $packageRoot $packageName
    New-Item -ItemType Directory -Force $packageRoot | Out-Null
    if (-not (Test-Path $archive)) {
        $url =
            "https://api.nuget.org/v3-flatcontainer/" +
            "$lowerId/$PackageVersion/$lowerId.$PackageVersion.nupkg"
        Invoke-WebRequest -UseBasicParsing -Uri $url -OutFile $archive
    }
    Remove-Item $destination -Recurse -Force `
        -ErrorAction SilentlyContinue
    Expand-Archive -LiteralPath $archive `
        -DestinationPath $destination -Force
    return $destination
}

$dmlPackage = Restore-NugetPackage `
    "Microsoft.AI.DirectML" $DirectMLVersion
[void](Restore-NugetPackage `
    "Microsoft.Windows.CppWinRT" $CppWinRTVersion)
[void](Restore-NugetPackage `
    "google.protobuf.tools" $ProtobufToolsVersion)

if ($enableCudaBackend) {
    $cudaManifestUri =
        $CudaRedistribBase + "redistrib_$CudaVersion.json"
    $cudaManifest = Invoke-RestMethod $cudaManifestUri
    if ($cudaManifest.release_label -ne $CudaVersion) {
        throw "CUDA manifest version does not match $CudaVersion"
    }
    Install-CudaToolkit `
        -Manifest $cudaManifest -Platform "windows-x86_64"
    Install-Cudnn
}

foreach ($directory in @(
    (Join-Path $dmlSdkRoot "bin"),
    (Join-Path $dmlSdkRoot "lib"),
    (Join-Path $dmlSdkRoot "include")
)) {
    New-Item -ItemType Directory -Force $directory | Out-Null
}
Copy-Item -Force `
    (Join-Path $dmlPackage "bin\x64-win\DirectML.dll") `
    (Join-Path $dmlSdkRoot "bin\DirectML.dll")
Copy-Item -Force `
    (Join-Path $dmlPackage "bin\x64-win\DirectML.lib") `
    (Join-Path $dmlSdkRoot "lib\DirectML.lib")
Copy-Item -Force `
    (Join-Path $dmlPackage "include\DirectML.h") `
    (Join-Path $dmlSdkRoot "include\DirectML.h")

$vsDevCmd =
    "C:\Program Files\Microsoft Visual Studio\2022\Community" +
    "\Common7\Tools\VsDevCmd.bat"
if (-not (Test-Path $vsDevCmd)) {
    throw "Visual Studio 2022 Community is required"
}
if ($EnableTensorRt) {
    Install-TensorRtSdk -VsDevCmd $vsDevCmd
}

$cudaBuildArguments = ""
$cmakeGenerator = "Visual Studio 17 2022"
$targetArguments = "--target onnxruntime"
if ($enableCudaBackend) {
    $cmakeGenerator = "Ninja"
    $targetArguments =
        "--targets onnxruntime " +
        "onnxruntime_providers_shared " +
        "onnxruntime_providers_cuda"
    $cudaBuildArguments =
        ' --use_cuda --cuda_version "{0}" ' +
        '--cuda_home "{1}" --cudnn_home "{2}" ' +
        '--nvcc_threads 1 --flash_nvcc_threads 1'
    $cudaBuildArguments = $cudaBuildArguments -f `
        $CudaVersion, $cudaRoot, $cudnnHome
    if ($EnableTensorRt) {
        $targetArguments +=
            " onnxruntime_providers_tensorrt"
        $cudaBuildArguments +=
            ' --use_tensorrt --tensorrt_home "{0}"'
        $cudaBuildArguments = $cudaBuildArguments -f `
            $tensorrtSdkRoot
    }
}

$buildCommand =
    'call "{0}" -arch=x64 -host_arch=x64 >nul && ' +
    'set "http_proxy={1}" && ' +
    'set "https_proxy={1}" && ' +
    'set "all_proxy={1}" && ' +
    '"{2}" run --no-project python "{3}" "{4}" ' +
    '--build_dir "{5}" --config Release --update --build ' +
    '--parallel {6} --build_shared_lib --use_dml ' +
    '--dml_path "{7}"{8} ' +
    '--cmake_generator "{9}" ' +
    '{10}'
$buildCommand = $buildCommand -f `
    $vsDevCmd, $Proxy, $uv, $entryScript, $sourceRoot,
    $buildRoot, $Parallel, $dmlSdkRoot, $cudaBuildArguments,
    $cmakeGenerator, $targetArguments

& $env:ComSpec /d /s /c $buildCommand
if ($LASTEXITCODE -ne 0) {
    throw "ONNX Runtime $Version build failed"
}

$ortDll = Get-ChildItem $buildRoot -Recurse -File `
    -Filter "onnxruntime.dll" |
    Sort-Object LastWriteTime -Descending |
    Select-Object -First 1
$providerDll = Get-ChildItem $buildRoot -Recurse -File `
    -Filter "onnxruntime_providers_shared.dll" |
    Sort-Object LastWriteTime -Descending |
    Select-Object -First 1
$cudaProviderDll = $null
$tensorrtProviderDll = $null
if ($enableCudaBackend) {
    $cudaProviderDll = Get-ChildItem $buildRoot -Recurse -File `
        -Filter "onnxruntime_providers_cuda.dll" |
        Sort-Object LastWriteTime -Descending |
        Select-Object -First 1
}
if ($EnableTensorRt) {
    $tensorrtProviderDll =
        Get-ChildItem $buildRoot -Recurse -File `
            -Filter "onnxruntime_providers_tensorrt.dll" |
        Sort-Object LastWriteTime -Descending |
        Select-Object -First 1
}
if (-not $ortDll -or -not $providerDll) {
    throw "ONNX Runtime build outputs were not found"
}
if ($enableCudaBackend -and -not $cudaProviderDll) {
    throw "ONNX Runtime CUDA provider output was not found"
}
if ($EnableTensorRt -and -not $tensorrtProviderDll) {
    throw "ONNX Runtime TensorRT provider output was not found"
}

$includeDestination =
    Join-Path $sourceRoot "build\native\include"
$runtimeDestination =
    Join-Path $sourceRoot "runtimes\win-x64\native"
$licenseDestination =
    Join-Path $runtimeDestination "licenses"
foreach ($directory in @(
    $includeDestination,
    $runtimeDestination,
    $licenseDestination
)) {
    New-Item -ItemType Directory -Force $directory | Out-Null
}
Remove-Item -LiteralPath $licenseDestination `
    -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force `
    $licenseDestination | Out-Null

Get-ChildItem `
    (Join-Path $sourceRoot "include\onnxruntime\core\session") `
    -Filter "*.h" -File |
    Copy-Item -Force -Destination $includeDestination
foreach ($relativePath in @(
    "include\onnxruntime\core\providers\dml\dml_provider_factory.h"
)) {
    Copy-Item -Force (Join-Path $sourceRoot $relativePath) `
        $includeDestination
}
Copy-Item -Force `
    (Join-Path $dmlSdkRoot "include\DirectML.h") `
    $includeDestination
Copy-Item -Force $ortDll.FullName $runtimeDestination
Copy-Item -Force $providerDll.FullName $runtimeDestination
Copy-Item -Force `
    (Join-Path $dmlSdkRoot "bin\DirectML.dll") `
    $runtimeDestination
Copy-Item -Force `
    (Join-Path $root "LICENSE") `
    (Join-Path $licenseDestination `
        "K7sEngine-LICENSE.txt")
Copy-Item -Force `
    (Join-Path $sourceRoot "LICENSE") `
    (Join-Path $licenseDestination `
        "onnxruntime-1.32.0-LICENSE.txt")
Copy-Item -Force `
    (Join-Path $dmlPackage "LICENSE.txt") `
    (Join-Path $licenseDestination `
        "DirectML-1.15.4-LICENSE.txt")
$cudaRuntimeManifest =
    Join-Path $runtimeDestination "cuda-runtime.txt"
if (Test-Path $cudaRuntimeManifest) {
    foreach ($name in Get-Content $cudaRuntimeManifest) {
        if ($name) {
            Remove-Item -LiteralPath `
                (Join-Path $runtimeDestination $name) `
                -Force -ErrorAction SilentlyContinue
        }
    }
    Remove-Item -LiteralPath $cudaRuntimeManifest -Force
}
Remove-Item -LiteralPath `
    (Join-Path $runtimeDestination `
        "onnxruntime_providers_cuda.dll") `
    -Force -ErrorAction SilentlyContinue
$tensorrtRuntimeManifest =
    Join-Path $runtimeDestination "tensorrt-runtime.txt"
if (Test-Path $tensorrtRuntimeManifest) {
    foreach ($name in Get-Content $tensorrtRuntimeManifest) {
        if ($name) {
            Remove-Item -LiteralPath `
                (Join-Path $runtimeDestination $name) `
                -Force -ErrorAction SilentlyContinue
        }
    }
    Remove-Item -LiteralPath $tensorrtRuntimeManifest -Force
}
Remove-Item -LiteralPath `
    (Join-Path $runtimeDestination `
        "onnxruntime_providers_tensorrt.dll") `
    -Force -ErrorAction SilentlyContinue

if ($enableCudaBackend) {
    Copy-Item -Force `
        $cudaProviderDll.FullName $runtimeDestination
    $cudaRuntimeFiles = @()
    # This is the minimal runtime set used by the current K7sEngine CUDA
    # super-resolution path. Re-audit it after changing/upgrading the CUDA
    # backend or adding a TensorRT backend; those paths may need more DLLs.
    $cudaRuntimeNames = @(
        "cudart64_13.dll",
        "cublas64_13.dll",
        "cublasLt64_13.dll"
    )
    $cudnnRuntimeNames = @(
        "cudnn64_9.dll",
        "cudnn_graph64_9.dll",
        "cudnn_heuristic64_9.dll",
        "cudnn_ops64_9.dll",
        "cudnn_engines_precompiled64_9.dll",
        "cudnn_engines_runtime_compiled64_9.dll",
        "cudnn_engines_tensor_ir64_9.dll"
    )
    foreach ($name in $cudaRuntimeNames) {
        $matches = @(
            Get-ChildItem $cudaRoot -Recurse -File `
                -Filter $name
        )
        if ($matches.Count -ne 1) {
            throw (
                "expected one CUDA runtime file named " +
                "$name, found $($matches.Count)")
        }
        $cudaRuntimeFiles += $matches[0]
    }
    foreach ($name in $cudnnRuntimeNames) {
        $path = Join-Path $cudnnHome "bin\$name"
        if (-not (Test-Path $path)) {
            throw "required cuDNN runtime file is missing: $name"
        }
        $cudaRuntimeFiles += Get-Item $path
    }
    $cudaRuntimeFiles =
        $cudaRuntimeFiles |
        Sort-Object Name -Unique
    if ($cudaRuntimeFiles.Count -eq 0) {
        throw "CUDA runtime DLLs were not found"
    }
    foreach ($runtimeFile in $cudaRuntimeFiles) {
        Copy-Item -Force `
            $runtimeFile.FullName $runtimeDestination
    }
    Set-Content -LiteralPath $cudaRuntimeManifest `
        -Value ($cudaRuntimeFiles.Name) -Encoding ascii
    Copy-Item -Force `
        (Join-Path $cudaRoot "licenses\cuda_cudart.txt") `
        (Join-Path $licenseDestination `
            "NVIDIA-CUDA-13.5.0-LICENSE.txt")
    Copy-Item -Force `
        (Join-Path $cudaRoot "licenses\libcufft.txt") `
        (Join-Path $licenseDestination `
            "NVIDIA-CUDA-13.5.0-MATH-LIBRARIES-LICENSE.txt")
    Copy-Item -Force `
        (Join-Path $cudnnPackageRoot `
            "nvidia_cudnn_cu13-$CudnnVersion.dist-info\licenses\LICENSE") `
        (Join-Path $licenseDestination `
            "cuDNN-9.29.0.40-LICENSE.txt")
}

if ($EnableTensorRt) {
    Copy-Item -Force `
        $tensorrtProviderDll.FullName $runtimeDestination
    $tensorrtRuntimeFiles = @()
    # Keep PTX and every GeForce RTX architecture resource. TensorRT selects the
    # device-matching DLL during a cold engine build; PTX cannot substitute for
    # the selected SM resource. The mappings are sm75 (RTX 20), sm86 (RTX 30),
    # sm89 (RTX 40), and sm120 (RTX 50). Do not add data-center resources such
    # as sm80, sm90, or sm100 to the GeForce package. Re-audit this list after
    # changing the supported GPU families or TensorRT target.
    foreach ($name in $TensorRtRuntimeNames) {
        $path = Join-Path $tensorrtSdkRoot "bin\$name"
        if (-not (Test-Path $path)) {
            throw "required TensorRT runtime file is missing: $name"
        }
        $tensorrtRuntimeFiles += Get-Item $path
    }
    foreach ($runtimeFile in $tensorrtRuntimeFiles) {
        Copy-Item -Force `
            $runtimeFile.FullName $runtimeDestination
    }
    Set-Content -LiteralPath $tensorrtRuntimeManifest `
        -Value ($tensorrtRuntimeFiles.Name) -Encoding ascii
    Copy-Item -Force `
        (Join-Path $tensorrtPackageRoot `
            "tensorrt_cu13_libs-$TensorRtVersion.dist-info\LICENSE.txt") `
        (Join-Path $licenseDestination `
            "NVIDIA-TensorRT-11.5.0.63-LICENSE.txt")
}

$notice = @"
K7sEngine runtime distribution notices
=======================================

This directory contains the license texts for the GPU runtime components
distributed with K7sEngine. The component licenses below control their
respective binaries; this manifest is a mapping and does not replace them.

K7sEngine 0.1.0
  K7sEngine-LICENSE.txt
  MIT License

ONNX Runtime $Version
  onnxruntime-1.32.0-LICENSE.txt
  MIT License

Microsoft DirectML $DirectMLVersion
  DirectML-1.15.4-LICENSE.txt
  Microsoft DirectX Machine Learning license
"@
if ($enableCudaBackend) {
    $notice += @"

CUDA runtime libraries $CudaVersion
  NVIDIA-CUDA-13.5.0-LICENSE.txt
  NVIDIA-CUDA-13.5.0-MATH-LIBRARIES-LICENSE.txt
  NVIDIA CUDA license terms and third-party notices

NVIDIA cuDNN $CudnnVersion
  cuDNN-9.29.0.40-LICENSE.txt
  NVIDIA SDK license with cuDNN supplement
"@
}
if ($EnableTensorRt) {
    $notice += @"

NVIDIA TensorRT $TensorRtVersion
  NVIDIA-TensorRT-11.5.0.63-LICENSE.txt
  NVIDIA TensorRT Software License Agreement
"@
}
$notice += @"

CUDA, cuDNN and TensorRT files are included only when the build is configured
with their respective ONNX Runtime provider. CUDA/cudnn files contain the
runtime subset used by the supported ONNX super-resolution operator set, not
the complete CUDA Toolkit. TensorRT files are the pinned $TensorRtVersion
runtime required by ONNX Runtime TensorRT EP, not the complete TensorRT Toolkit.
The NVIDIA display driver remains a system requirement.
"@
Set-Content -LiteralPath `
    (Join-Path $licenseDestination `
        "THIRD-PARTY-NOTICES.txt") `
    -Value $notice -Encoding utf8

if ($EnableTensorRt) {
    Write-Host (
        "ONNX Runtime DirectML/CUDA/TensorRT $Version is pinned and " +
        "staged with CUDA $CudaVersion, cuDNN $CudnnVersion, and " +
        "TensorRT $TensorRtVersion at $sourceRoot")
} elseif ($enableCudaBackend) {
    Write-Host (
        "ONNX Runtime DirectML/CUDA $Version is pinned and " +
        "staged with bundled CUDA $CudaVersion and " +
        "cuDNN $CudnnVersion at $sourceRoot")
} else {
    Write-Host "ONNX Runtime DirectML $Version is pinned and staged at $sourceRoot"
}

