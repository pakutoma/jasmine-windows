<#
.SYNOPSIS
  Builds the side-by-side Windows x64 MSI installer: dist\JasmineWindows64.msi
  Uses WiX 5.0.2 on top of the .NET 8 Runtime (no .NET SDK required).
#>
$ErrorActionPreference = "Stop"

$repoRoot = Resolve-Path (Join-Path $PSScriptRoot "..\..")
$bazeliskPkg = Get-ChildItem "$env:LOCALAPPDATA\Microsoft\WinGet\Packages\Bazel.Bazelisk_*" -Directory -ErrorAction SilentlyContinue | Select-Object -First 1
if ($bazeliskPkg) {
    $env:PATH = "$($bazeliskPkg.FullName);$env:PATH"
}
if (-not $env:BAZEL_VC) {
    $vc = Get-ChildItem "C:\Program Files\Microsoft Visual Studio\2022\*\VC" -Directory -ErrorAction SilentlyContinue | Select-Object -First 1
    if (-not $vc) {
        $vc = Get-ChildItem "C:\Program Files\Microsoft Visual Studio\*\*\VC" -Directory -ErrorAction SilentlyContinue | Select-Object -First 1
    }
    if ($vc) { $env:BAZEL_VC = $vc.FullName }
}
if (-not $env:JASMINE_GIT_COMMIT) {
    try {
        $rev = (& git -C $repoRoot rev-parse --short HEAD 2>$null).Trim()
        if ($rev) {
            $env:JASMINE_GIT_COMMIT = $rev
        }
    } catch {}
}

# Ensure WiX 5.0.2 is unpacked
$wixDir = Join-Path $repoRoot "src\third_party\wix"
$wixDll = Get-ChildItem -Path $wixDir -Recurse -Filter "wix.dll" -ErrorAction SilentlyContinue | Select-Object -First 1
if (-not $wixDll) {
    $nupkg = Join-Path $repoRoot "src\third_party_cache\wix.5.0.2.nupkg"
    New-Item -ItemType Directory -Force -Path $wixDir, (Split-Path $nupkg) | Out-Null
    if (-not (Test-Path $nupkg)) {
        Invoke-WebRequest -Uri "https://www.nuget.org/api/v2/package/wix/5.0.2" -OutFile $nupkg
    }
    Expand-Archive -Force -Path $nupkg -DestinationPath $wixDir
    $wixDll = Get-ChildItem -Path $wixDir -Recurse -Filter "wix.dll" | Select-Object -First 1
}
if (-not $wixDll) { throw "wix.dll not found under $wixDir" }

# Build all required release targets via Bazel
$targets = @(
    "//server:mozc_server_win",
    "//renderer/win32:win32_renderer_main",
    "//win32/tip:mozc_tip64",
    "//win32/tip:mozc_tip32",
    "//win32/broker:mozc_broker_main",
    "//win32/cache_service:mozc_cache_service",
    "//win32/custom_action",
    "//gui/tool:mozc_tool_win",
    "//base:mozc_version_txt"
)

$extraFlags = @()
if ($env:JASMINE_GIT_COMMIT) {
    $extraFlags += "--//base:jasmine_git_commit=$($env:JASMINE_GIT_COMMIT)"
}
if ($env:JASMINE_BUILD_REVISION) {
    $extraFlags += "--//base:jasmine_build_revision=$($env:JASMINE_BUILD_REVISION)"
}
$buildOnlyFlags = @()
if ($env:BAZEL_DISK_CACHE) {
    New-Item -ItemType Directory -Force -Path $env:BAZEL_DISK_CACHE | Out-Null
    $buildOnlyFlags += "--disk_cache=$($env:BAZEL_DISK_CACHE)"
}

$resolved = @{}
Push-Location (Join-Path $repoRoot "src")
try {
    bazelisk --nowindows_enable_symlinks build --config oss_windows --config release_build --noenable_runfiles @extraFlags @buildOnlyFlags @targets
    if ($LASTEXITCODE -ne 0) { throw "Bazel build failed ($LASTEXITCODE)" }

    $flagStr = ($extraFlags -join " ")
    foreach ($t in $targets) {
        $prevEap = $ErrorActionPreference
        $ErrorActionPreference = "Continue"
        $files = & cmd /c "bazelisk --nowindows_enable_symlinks cquery --config oss_windows --config release_build --noenable_runfiles $flagStr --output=files $t 2>nul"
        $ErrorActionPreference = $prevEap
        foreach ($f in $files) {
            $f = $f.Trim()
            if ($f -match "\.(exe|dll|txt)$" -and (Test-Path $f)) {
                $resolved[$t] = (Resolve-Path $f).Path
                break
            }
        }
        if (-not $resolved.ContainsKey($t)) {
            throw "Failed to resolve output for $t"
        }
    }
} finally {
    Pop-Location
}

# Parse version string from mozc_version_txt (Semantic Version: MAJOR.MINOR.PATCH)
$verMap = @{}
foreach ($line in Get-Content $resolved["//base:mozc_version_txt"]) {
    if ($line -match "^([A-Z_]+)=(.+)$") { $verMap[$Matches[1]] = $Matches[2].Trim() }
}
$mozcVersion = "$($verMap['MAJOR']).$($verMap['MINOR']).$($verMap['BUILD'])"
$fileVersion = "$mozcVersion.$($verMap['REVISION'])"
$gitCommit = if ($verMap.ContainsKey('GIT_COMMIT')) { $verMap['GIT_COMMIT'] } else { "unknown" }

# Locate VC++ CRT redistributable directory
$redistDir = Get-ChildItem "$($env:BAZEL_VC)\Redist\MSVC\*\x64\Microsoft.VC143.CRT" -Directory -ErrorAction SilentlyContinue | Select-Object -First 1
if (-not $redistDir) {
    $redistDir = Get-ChildItem "$($env:BAZEL_VC)\Redist\MSVC\*\x64\Microsoft.VC145.CRT" -Directory -ErrorAction SilentlyContinue | Select-Object -First 1
}
if (-not $redistDir) { throw "VC++ Redist CRT x64 directory not found under $($env:BAZEL_VC)\Redist\MSVC" }

$outMsi = Join-Path $repoRoot "dist\JasmineWindows64.msi"
New-Item -ItemType Directory -Force -Path (Split-Path $outMsi) | Out-Null

$wixArgs = @(
    $wixDll.FullName, "build", "-nologo",
    "-arch", "x64",
    "-define", "MozcVersion=$mozcVersion",
    "-define", "UpgradeCode=F120F94A-ED70-4EEC-BEE4-0EB21561FC9B",
    "-define", "VSConfigurationName=Release",
    "-define", "ReleaseRedistCrt64Dir=$($redistDir.FullName)",
    "-define", "AddRemoveProgramIconPath=$(Join-Path $repoRoot 'src\data\images\win\product_icon.ico')",
    "-define", "MozcTIP32Path=$($resolved['//win32/tip:mozc_tip32'])",
    "-define", "MozcTIP64Path=$($resolved['//win32/tip:mozc_tip64'])",
    "-define", "MozcBroker64Path=$($resolved['//win32/broker:mozc_broker_main'])",
    "-define", "MozcServer64Path=$($resolved['//server:mozc_server_win'])",
    "-define", "MozcCacheService64Path=$($resolved['//win32/cache_service:mozc_cache_service'])",
    "-define", "MozcRenderer64Path=$($resolved['//renderer/win32:win32_renderer_main'])",
    "-define", "MozcToolPath=$($resolved['//gui/tool:mozc_tool_win'])",
    "-define", "CustomActions64Path=$($resolved['//win32/custom_action'])",
    "-define", "DocumentsDir=$(Join-Path $repoRoot 'src\data\installer')",
    "-define", "QtDir=$(Join-Path $repoRoot 'src\third_party\qt')",
    "-define", "QtVer=6",
    "-define", "JasmineNoticePath=$(Join-Path $repoRoot 'NOTICE.jasmine')",
    "-define", "JasmineLicensePath=$(Join-Path $repoRoot 'LICENSE')",
    "-out", $outMsi,
    "-src", (Join-Path $repoRoot "src\win32\installer\installer_jasmine_64bit.wxs")
)

Write-Host "Building JasmineWindows64.msi (version $mozcVersion, file version $fileVersion, commit $gitCommit)..."
& dotnet @wixArgs
if ($LASTEXITCODE -ne 0) { throw "WiX build failed ($LASTEXITCODE)" }

$info = Get-Item $outMsi
Write-Host ""
Write-Host "SUCCESS! Built MSI installer:"
Write-Host "  Path:         $($info.FullName)"
Write-Host "  Version:      $mozcVersion ($gitCommit)"
Write-Host "  FileVersion:  $fileVersion"
Write-Host "  Size:         $([math]::Round($info.Length / 1MB, 2)) MB"
