param(
    [string]$Version = "1.24.4",
    [string]$Proxy = "http://127.0.0.1:7890"
)

$ErrorActionPreference = "Stop"
$ProgressPreference = "SilentlyContinue"

$env:http_proxy = $Proxy
$env:https_proxy = $Proxy
$env:all_proxy = $Proxy

$root = Split-Path -Parent $PSScriptRoot
$dependencies = Join-Path $root ".deps"
$archive = Join-Path $dependencies "onnxruntime-directml-$Version.nupkg"
$destination = Join-Path $dependencies "onnxruntime-directml-$Version"
$url = "https://api.nuget.org/v3-flatcontainer/microsoft.ml.onnxruntime.directml/" +
       "$Version/microsoft.ml.onnxruntime.directml.$Version.nupkg"

New-Item -ItemType Directory -Force $dependencies | Out-Null
if (-not (Test-Path $archive)) {
    Invoke-WebRequest -Uri $url -OutFile $archive
}
if (-not (Test-Path (Join-Path $destination "build\native\include\onnxruntime_c_api.h"))) {
    New-Item -ItemType Directory -Force $destination | Out-Null
    Expand-Archive -Path $archive -DestinationPath $destination -Force
}

Write-Host "ONNX Runtime DirectML $Version is available at $destination"

