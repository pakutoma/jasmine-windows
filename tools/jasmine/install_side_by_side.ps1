<#
.SYNOPSIS
  Installs Jasmine side-by-side into C:\Program Files (x86)\Jasmine
  without touching any existing Mozc or Google Japanese Input installation.
  Run from an elevated (Administrator) PowerShell.
#>
param(
    [string]$InstallDir = "C:\Program Files (x86)\Jasmine",
    [string]$DataDir = "",
    [string]$ModelPath = "",
    [switch]$SkipDataSetup
)

$ErrorActionPreference = "Stop"

$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator
)
if (-not $isAdmin) {
    throw "Please run this script from an Administrator PowerShell."
}

$repoRoot = Resolve-Path (Join-Path $PSScriptRoot "..\..")
$distDir = Join-Path $repoRoot "dist\Jasmine"

$files = @(
    @{ Src = Join-Path $distDir "jasmine_server.exe"; Dst = "jasmine_server.exe" },
    @{ Src = Join-Path $distDir "jasmine_renderer.exe"; Dst = "jasmine_renderer.exe" },
    @{ Src = Join-Path $distDir "jasmine_tip64.dll"; Dst = "jasmine_tip64.dll" },
    @{ Src = Join-Path $distDir "jasmine_tip32.dll"; Dst = "jasmine_tip32.dll" },
    @{ Src = Join-Path $distDir "jasmine_broker.exe"; Dst = "jasmine_broker.exe" },
    @{ Src = Join-Path $distDir "jasmine_tsf_register.exe"; Dst = "jasmine_tsf_register.exe" },
    @{ Src = Join-Path $repoRoot "NOTICE.jasmine"; Dst = "NOTICE.jasmine" },
    @{ Src = Join-Path $repoRoot "LICENSE"; Dst = "LICENSE" }
)

foreach ($f in $files) {
    if (-not (Test-Path $f.Src)) {
        throw "Built binary not found: $($f.Src)`nPlease build with bazelisk first."
    }
}

# Stop any running Jasmine processes first (never touches vanilla mozc_server)
Get-Process -Name "jasmine_server", "jasmine_renderer", "jasmine_broker", "jasmine_tool" -ErrorAction SilentlyContinue | Stop-Process -Force

New-Item -ItemType Directory -Force -Path $InstallDir | Out-Null
# Clean up leftover .old files from previous in-use upgrades if possible
Get-ChildItem -Path $InstallDir -Filter "*.old" -ErrorAction SilentlyContinue | Remove-Item -Force -ErrorAction SilentlyContinue

foreach ($f in $files) {
    $dstPath = Join-Path $InstallDir $f.Dst
    try {
        Copy-Item -Force -Path $f.Src -Destination $dstPath -ErrorAction Stop
    } catch {
        # Loaded TSF DLLs can be renamed in-place on Windows even while in use
        $oldPath = "$dstPath.$(Get-Date -Format 'yyyyMMddHHmmss').old"
        Move-Item -Force -Path $dstPath -Destination $oldPath
        Copy-Item -Force -Path $f.Src -Destination $dstPath
        Write-Host "Replaced in-use file (take effect on newly launched apps / re-login): $($f.Dst)"
    }
}

# Copy optional GUI tool (Properties / Dictionary Tool / Word Register) and Qt6 runtime
foreach ($opt in @("jasmine_tool.exe", "Qt6Core.dll", "Qt6Gui.dll", "Qt6Widgets.dll")) {
    $srcOpt = Join-Path $distDir $opt
    if (Test-Path $srcOpt) {
        Copy-Item -Force -Path $srcOpt -Destination (Join-Path $InstallDir $opt)
    }
}
foreach ($sub in @("platforms", "styles", "documents")) {
    $srcSub = Join-Path $distDir $sub
    if (Test-Path $srcSub) {
        Copy-Item -Recurse -Force -Path $srcSub -Destination $InstallDir
    }
}

# Copy VC++ redistributable runtime DLLs next to executables if available
$vcRedist = Get-ChildItem "C:\Program Files\Microsoft Visual Studio\2022\*\VC\Redist\MSVC\*\x64\Microsoft.VC143.CRT" -ErrorAction SilentlyContinue | Select-Object -First 1
if ($vcRedist) {
    foreach ($dll in @("msvcp140.dll", "msvcp140_1.dll", "msvcp140_2.dll", "vcruntime140.dll", "vcruntime140_1.dll")) {
        $p = Join-Path $vcRedist.FullName $dll
        if (Test-Path $p) {
            Copy-Item -Force -Path $p -Destination (Join-Path $InstallDir $dll)
        }
    }
}

# Register TSF COM servers, language profile, and categories
$regExe = Join-Path $InstallDir "jasmine_tsf_register.exe"
& $regExe --register $InstallDir
if ($LASTEXITCODE -ne 0) {
    throw "jasmine_tsf_register.exe --register failed with exit code $LASTEXITCODE"
}

if (-not $SkipDataSetup) {
    if ([string]::IsNullOrWhiteSpace($DataDir)) {
        Write-Host "No -DataDir specified; skipping runtime data setup."
        Write-Host "  To configure later, run setup_win_data.ps1 -DataDir <pack_dir> or run `"$InstallDir\jasmine_tool.exe`" --mode=jasmine_data_dialog."
    } else {
        $setupArgs = @{ DataDir = $DataDir }
        if (-not [string]::IsNullOrWhiteSpace($ModelPath)) {
            $setupArgs.ModelPath = $ModelPath
        }
        & (Join-Path $PSScriptRoot "setup_win_data.ps1") @setupArgs
    }
}

Write-Host ""
Write-Host "Jasmine side-by-side installation completed!"
Write-Host "  InstallDir: $InstallDir"
Write-Host "  Switch IME with Win+Space (or Alt+Shift) and select 'Jasmine'."
Write-Host "  Note: If you ran this script under a different admin account, run:"
Write-Host "    `"$regExe`" --enable-user"
Write-Host "    `"$(Join-Path $PSScriptRoot 'setup_win_data.ps1')`" -DataDir <pack_dir>"
Write-Host "  from your regular user PowerShell."
