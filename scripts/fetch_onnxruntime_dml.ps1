param(
    [string]$Proxy = "http://127.0.0.1:7890",
    [ValidateRange(1, 128)]
    [int]$Parallel = 8
)

$ErrorActionPreference = "Stop"
$ProgressPreference = "SilentlyContinue"

$Version = "1.32.0"
$Tag = "v$Version"
$Commit = "fab30a46491a40f5e4c968b80e8a59acbbb91b53"
$DirectMLVersion = "1.15.4"
$CppWinRTVersion = "2.0.201201.7"
$ProtobufToolsVersion = "3.33.6"

$env:http_proxy = $Proxy
$env:https_proxy = $Proxy
$env:all_proxy = $Proxy
$env:HTTP_PROXY = $Proxy
$env:HTTPS_PROXY = $Proxy
$env:ALL_PROXY = $Proxy

$root = Split-Path -Parent $PSScriptRoot
$dependencies = Join-Path $root ".deps"
$sourceRoot = Join-Path $dependencies "onnxruntime-v$Version"
$buildRoot = Join-Path $dependencies "onnxruntime-v$Version-build"
$packageRoot = Join-Path $buildRoot "packages"
$dmlSdkRoot = Join-Path $dependencies "DirectML-$DirectMLVersion-sdk"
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

New-Item -ItemType Directory -Force `
    (Join-Path $dmlSdkRoot "bin") `
    (Join-Path $dmlSdkRoot "lib") `
    (Join-Path $dmlSdkRoot "include") | Out-Null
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

$buildCommand =
    'call "{0}" -arch=x64 -host_arch=x64 >nul && ' +
    'set "http_proxy={1}" && ' +
    'set "https_proxy={1}" && ' +
    'set "all_proxy={1}" && ' +
    '"{2}" run --no-project python "{3}" "{4}" ' +
    '--build_dir "{5}" --config Release --update --build ' +
    '--parallel {6} --build_shared_lib --use_dml ' +
    '--dml_path "{7}" --cmake_generator "Visual Studio 17 2022" ' +
    '--target onnxruntime'
$buildCommand = $buildCommand -f `
    $vsDevCmd, $Proxy, $uv, $entryScript, $sourceRoot,
    $buildRoot, $Parallel, $dmlSdkRoot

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
if (-not $ortDll -or -not $providerDll) {
    throw "ONNX Runtime build outputs were not found"
}

$includeDestination =
    Join-Path $sourceRoot "build\native\include"
$runtimeDestination =
    Join-Path $sourceRoot "runtimes\win-x64\native"
New-Item -ItemType Directory -Force `
    $includeDestination $runtimeDestination | Out-Null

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

Write-Host "ONNX Runtime DirectML $Version is pinned and staged at $sourceRoot"

