<#
.SYNOPSIS
  Sonance (声映) unified build, test, and smoke script (PowerShell 7).
  Toolchain and intermediate caches stay outside the project folder.
#>
param(
  [switch]$Test,
  [switch]$Smoke,
  [switch]$Package,
  [string]$Version = "v1.0",
  [string]$LlvmDir = "D:\Programs\llvm-mingw-20261215-ucrt-x86_64",
  [string]$RustDir = "D:\Programs\Rust",
  [string]$BuildRoot = "D:\Workspace\Antigravity\sonance-build"
)

$ErrorActionPreference = "Stop"
$projDir = $PSScriptRoot
$srcDir  = Join-Path $projDir "src"
$objDir  = Join-Path $BuildRoot "obj"
$tinyDir = Join-Path $BuildRoot "tinyasr"
$tinyInc = Join-Path $tinyDir "include"
$ortInc  = Join-Path $BuildRoot "ort"
$tinyLib = Join-Path $tinyDir "target\release\libtinyasr.a"
$outExe  = Join-Path $projDir "Sonance.exe"

New-Item -ItemType Directory -Force -Path $objDir | Out-Null

$clang   = Join-Path $LlvmDir "bin\clang++.exe"
$windres = Join-Path $LlvmDir "bin\llvm-windres.exe"
if (-not (Test-Path $clang)) { throw "LLVM-MinGW clang++ not found at $clang" }

# Build libtinyasr.a if missing
if (-not (Test-Path $tinyLib)) {
  if (-not (Test-Path $tinyDir)) {
    throw "tinyasr source not found at $tinyDir"
  }
  Write-Host "[1/3] Building libtinyasr.a via portable Rust gnullvm..."
  $env:RUSTUP_HOME = Join-Path $RustDir "rustup"
  $env:CARGO_HOME  = Join-Path $RustDir "cargo"
  $env:PATH        = "$(Join-Path $RustDir 'cargo\bin');$(Join-Path $LlvmDir 'bin');$env:PATH"
  Push-Location $tinyDir
  try {
    cargo build --release --features c-api
    if ($LASTEXITCODE -ne 0) { throw "cargo build failed" }
  } finally {
    Pop-Location
  }
}

# Compile Win32 resources (icon + DPI V2 manifest)
Write-Host "[2/3] Compiling resources (app.rc -> app.res.o)..."
$resObj = Join-Path $objDir "app.res.o"
Push-Location $srcDir
try {
  & $windres "app.rc" -O coff -o $resObj
  if ($LASTEXITCODE -ne 0) { throw "llvm-windres failed" }
} finally {
  Pop-Location
}

# Compile & statically link Sonance.exe
Write-Host "[3/3] Compiling & linking Sonance.exe..."
$flags = @(
  "-std=c++17", "-Os", "-s", "-mwindows", "-municode", "-static",
  "-DUNICODE", "-D_UNICODE", "-D_WIN32_WINNT=0x0A00", "-DNTDDI_VERSION=0x0A000006",
  "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
  "-Wall", "-Wno-unused-parameter",
  "-I$srcDir", "-I$tinyInc", "-I$ortInc",
  (Join-Path $srcDir "app.cpp"),
  $resObj,
  $tinyLib,
  "-ld2d1", "-ldwrite", "-ldwmapi", "-luxtheme", "-lole32", "-luuid",
  "-lcomdlg32", "-lshell32", "-ladvapi32", "-luser32", "-lgdi32",
  "-lmfplat", "-lmfreadwrite", "-lmfuuid", "-lpropsys",
  "-lsynchronization", "-lws2_32", "-luserenv", "-lbcrypt", "-lntdll",
  "-o", $outExe
)

& $clang @flags
if ($LASTEXITCODE -ne 0) { throw "clang++ link failed" }

$info = Get-Item $outExe
Write-Host ("Built {0} ({1:N1} KB)" -f $info.FullName, ($info.Length / 1KB))

if ($Test) {
  Write-Host "[TEST] Running Sonance.exe --test..."
  $testModels = Join-Path $BuildRoot "models"
  $argsList = @("--test")
  if (Test-Path $testModels) { $argsList += "--models=$testModels" }
  $p = Start-Process -FilePath $outExe -ArgumentList $argsList -Wait -PassThru -NoNewWindow
  if ($p.ExitCode -ne 0) { throw "Self-test failed with exit code $($p.ExitCode)" }
}

if ($Smoke) {
  Write-Host "[SMOKE] Running Sonance.exe --smoke..."
  $p = Start-Process -FilePath $outExe -ArgumentList "--smoke" -Wait -PassThru
  if ($p.ExitCode -ne 0) { throw "Smoke test failed with exit code $($p.ExitCode)" }
  Write-Host "[PASS] Smoke window created and exited cleanly."
}

if ($Package) {
  Write-Host "[PACKAGE] Assembling clean portable release bundle ($Version)..."
  $relRoot = Join-Path $projDir "release"
  $pkgName = "Sonance-$Version-win-x64"
  $pkgDir  = Join-Path $relRoot $pkgName
  $zipPath = Join-Path $relRoot "$pkgName.zip"

  Remove-Item $pkgDir -Recurse -Force -ErrorAction SilentlyContinue
  Remove-Item $zipPath -Force -ErrorAction SilentlyContinue
  New-Item -ItemType Directory -Force -Path $pkgDir | Out-Null

  Copy-Item $outExe (Join-Path $pkgDir "Sonance.exe") -Force
  Copy-Item (Join-Path $projDir "README.md") (Join-Path $pkgDir "README.md") -Force
  Copy-Item (Join-Path $projDir "LICENSE") (Join-Path $pkgDir "LICENSE") -Force

  $modelsSrc = Join-Path $projDir "models"
  if (Test-Path $modelsSrc) {
    $modelsDst = Join-Path $pkgDir "models"
    New-Item -ItemType Directory -Force -Path $modelsDst | Out-Null
    Copy-Item (Join-Path $modelsSrc "*") $modelsDst -Force
  }

  # Safety check: ensure zero private/personal files leaked into release bundle
  foreach ($forbidden in @("SPEC.md", "HANDOFF.md", "AGENTS.md", "config.json", "recordings")) {
    if (Test-Path (Join-Path $pkgDir $forbidden)) {
      throw "Release audit failed: forbidden private item found: $forbidden"
    }
  }

  Compress-Archive -Path "$pkgDir\*" -DestinationPath $zipPath -CompressionLevel Optimal -Force
  $zInfo = Get-Item $zipPath
  Write-Host ("[PASS] Release bundle ready: {0} ({1:N2} MiB)" -f $zInfo.FullName, ($zInfo.Length / 1MB))
}
