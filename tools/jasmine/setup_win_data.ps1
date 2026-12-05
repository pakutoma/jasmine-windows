<#
.SYNOPSIS
  Sets up Jasmine runtime data pointer (Pack v2 tables + model.txt)
  under %LOCALAPPDATA%\Jasmine\kkc_b without duplicating the table files.
#>
param(
    [Parameter(Mandatory = $true)]
    [string]$DataDir,
    [string]$ModelPath = "",
    [string]$TargetDir = "$env:LOCALAPPDATA\Jasmine\kkc_b"
)

$ErrorActionPreference = "Stop"

if ([string]::IsNullOrWhiteSpace($DataDir)) {
    throw "DataDir must be specified (directory containing meta.txt)."
}
if ([string]::IsNullOrWhiteSpace($ModelPath)) {
    $ModelPath = Join-Path $DataDir "model.txt"
}

if (-not (Test-Path (Join-Path $DataDir "meta.txt"))) {
    throw "meta.txt not found in DataDir: $DataDir"
}
if (-not (Test-Path $ModelPath)) {
    throw "ModelPath not found: $ModelPath"
}

New-Item -ItemType Directory -Force -Path $TargetDir | Out-Null
$pathsFile = Join-Path $TargetDir "jasmine_paths.txt"
$content = @(
    "data_dir=$DataDir"
    "model_path=$ModelPath"
) -join "`n"
[System.IO.File]::WriteAllText($pathsFile, $content + "`n", [System.Text.UTF8Encoding]::new($false))

Write-Host "Configured Jasmine data paths:"
Write-Host "  Config   : $pathsFile"
Write-Host "  DataDir  : $DataDir"
Write-Host "  ModelPath: $ModelPath"
