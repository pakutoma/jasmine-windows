<#
.SYNOPSIS
  Builds all Windows x64/x86 release binaries for side-by-side Jasmine
  and stages them into dist\Jasmine\.
#>
$ErrorActionPreference = "Stop"

$repoRoot = Resolve-Path (Join-Path $PSScriptRoot "..\..")
$bazeliskPkg = Get-ChildItem "$env:LOCALAPPDATA\Microsoft\WinGet\Packages\Bazel.Bazelisk_*" -Directory -ErrorAction SilentlyContinue | Select-Object -First 1
if ($bazeliskPkg) {
    $env:PATH = "$($bazeliskPkg.FullName);$env:PATH"
}
if (-not $env:BAZEL_VC) {
    $vc = Get-ChildItem "C:\Program Files\Microsoft Visual Studio\2022\*\VC" -Directory -ErrorAction SilentlyContinue | Select-Object -First 1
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

$distDir = Join-Path $repoRoot "dist\Jasmine"
New-Item -ItemType Directory -Force -Path $distDir | Out-Null

$targets = @(
    @{ Target = "//server:mozc_server_win";           OutName = "jasmine_server.exe" },
    @{ Target = "//renderer/win32:win32_renderer_main"; OutName = "jasmine_renderer.exe" },
    @{ Target = "//win32/tip:mozc_tip64";             OutName = "jasmine_tip64.dll" },
    @{ Target = "//win32/tip:mozc_tip32";             OutName = "jasmine_tip32.dll" },
    @{ Target = "//win32/broker:mozc_broker_main";    OutName = "jasmine_broker.exe" },
    @{ Target = "//win32/base:jasmine_tsf_register";  OutName = "jasmine_tsf_register.exe" }
)
$qtDir = Join-Path $repoRoot "src\third_party\qt"
$hasQt = Test-Path (Join-Path $qtDir "bin\Qt6Core.dll")
if ($hasQt) {
    $targets += @{ Target = "//gui/tool:mozc_tool_win"; OutName = "jasmine_tool.exe" }
}

$extraFlags = @()
if ($env:JASMINE_GIT_COMMIT) {
    $extraFlags += "--//base:jasmine_git_commit=$($env:JASMINE_GIT_COMMIT)"
}
if ($env:JASMINE_BUILD_REVISION) {
    $extraFlags += "--//base:jasmine_build_revision=$($env:JASMINE_BUILD_REVISION)"
}

Push-Location (Join-Path $repoRoot "src")
try {
    $targetList = $targets | ForEach-Object { $_.Target }
    bazelisk --nowindows_enable_symlinks build --config oss_windows --config release_build --noenable_runfiles @extraFlags @targetList
    if ($LASTEXITCODE -ne 0) { throw "Bazel build failed ($LASTEXITCODE)" }

    $flagStr = ($extraFlags -join " ")
    foreach ($entry in $targets) {
        $prevEap = $ErrorActionPreference
        $ErrorActionPreference = "Continue"
        $files = & cmd /c "bazelisk --nowindows_enable_symlinks cquery --config oss_windows --config release_build --noenable_runfiles $flagStr --output=files $($entry.Target) 2>nul"
        $ErrorActionPreference = $prevEap
        foreach ($f in $files) {
            $f = $f.Trim()
            if ($f -match "\.(exe|dll)$" -and (Test-Path $f)) {
                Copy-Item -Force $f (Join-Path $distDir $entry.OutName)
                Write-Host "Staged: $($entry.OutName) ($((Get-Item $f).Length) bytes)"
            }
        }
    }
} finally {
    Pop-Location
}

Copy-Item -Force (Join-Path $repoRoot "NOTICE.jasmine") (Join-Path $distDir "NOTICE.jasmine")
Copy-Item -Force (Join-Path $repoRoot "LICENSE") (Join-Path $distDir "LICENSE")

if ($hasQt) {
    foreach ($dll in @("Qt6Core.dll", "Qt6Gui.dll", "Qt6Widgets.dll")) {
        $srcDll = Join-Path $qtDir "bin\$dll"
        if (Test-Path $srcDll) {
            Copy-Item -Force $srcDll (Join-Path $distDir $dll)
        }
    }
    $platSrc = Join-Path $qtDir "plugins\platforms\qwindows.dll"
    if (Test-Path $platSrc) {
        $platDst = Join-Path $distDir "platforms"
        New-Item -ItemType Directory -Force -Path $platDst | Out-Null
        Copy-Item -Force $platSrc (Join-Path $platDst "qwindows.dll")
    }
    $styleSrc = Join-Path $qtDir "plugins\styles\qmodernwindowsstyle.dll"
    if (Test-Path $styleSrc) {
        $styleDst = Join-Path $distDir "styles"
        New-Item -ItemType Directory -Force -Path $styleDst | Out-Null
        Copy-Item -Force $styleSrc (Join-Path $styleDst "qmodernwindowsstyle.dll")
    }
    $creditsSrc = Join-Path $repoRoot "src\data\installer\credits_en.html"
    if (Test-Path $creditsSrc) {
        $docDst = Join-Path $distDir "documents"
        New-Item -ItemType Directory -Force -Path $docDst | Out-Null
        Copy-Item -Force $creditsSrc (Join-Path $docDst "credits_en.html")
    }
}
Write-Host "Done. Staged binaries in: $distDir"
