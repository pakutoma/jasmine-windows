<#
.SYNOPSIS
  Unregisters and removes side-by-side Jasmine installation without
  touching any existing Mozc or Google Japanese Input installation.
  Run from an elevated (Administrator) PowerShell.
#>
param(
    [string]$InstallDir = "C:\Program Files (x86)\Jasmine"
)

$ErrorActionPreference = "Stop"

$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator
)
if (-not $isAdmin) {
    throw "Please run this script from an Administrator PowerShell."
}

$regExe = Join-Path $InstallDir "jasmine_tsf_register.exe"
if (Test-Path $regExe) {
    & $regExe --unregister
}

Get-Process -Name "jasmine_server", "jasmine_renderer", "jasmine_broker", "jasmine_tool" -ErrorAction SilentlyContinue | Stop-Process -Force

if (Test-Path $InstallDir) {
    Remove-Item -Recurse -Force $InstallDir -ErrorAction SilentlyContinue
}

Write-Host "Jasmine unregistered. (User data under %LOCALAPPDATA%\Jasmine was preserved.)"
