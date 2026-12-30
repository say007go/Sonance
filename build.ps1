<#
.SYNOPSIS
  Sonance (声映) unified build, test, and smoke script (PowerShell 7).
  Toolchain and intermediate caches stay outside the project folder.
#>
param(
  [switch]$Test,
  [switch]$Smoke,
  [switch]$Package,
  [string]$Version = "v1.0.6",
  [switch]$Regression,
  [switch]$DeviceCheck,
  [string]$LlvmDir = "D:\Programs\llvm-mingw-20261215-ucrt-x86_64",
  [string]$RustDir = "D:\Programs\Rust",
  [string]$BuildRoot = "D:\Workspace\Antigravity\sonance-build"
)

$ErrorActionPreference = "Stop"
if ($Version -notmatch '^v[0-9]+(\.[0-9]+){1,3}$') { throw "Unexpected version" }
if ($DeviceCheck) { $Regression=$true }
if ($Regression -and $Package) { throw "Use separate builds for regression and release." }
if ($Package -or $Regression) { $Test=$true; $Smoke=$true }
$projDir = $PSScriptRoot
$srcDir  = Join-Path $projDir "src"
$objDir  = Join-Path $BuildRoot "obj"
$tinyDir = Join-Path $BuildRoot "tinyasr"
$tinyInc = Join-Path $tinyDir "include"
$ortInc  = Join-Path $BuildRoot "ort"
$tinyLib = Join-Path $tinyDir "target\release\libtinyasr.a"
$outExe  = Join-Path $projDir "Sonance.exe"

New-Item -ItemType Directory -Force -Path $objDir | Out-Null

if ($Regression) {
  $run = Join-Path $BuildRoot ("regression-" + [guid]::NewGuid().ToString("N"))
  $fixture=Join-Path $BuildRoot 'dialog_2spk.wav'
  if (!(Test-Path -LiteralPath $fixture)) { throw "Missing regression fixture: $fixture" }
  New-Item -ItemType Directory -Path $run | Out-Null
  Copy-Item -LiteralPath $fixture -Destination $run
  $qaModels=New-Item -ItemType Directory -Path (Join-Path $run "models")
  foreach ($asset in "zh.tzf","silero_vad.onnx","tinypar.tpar","onnxruntime.dll","3dspeaker_campplus_zh.onnx") {
    Copy-Item -LiteralPath (Join-Path $projDir "models\$asset") -Destination $qaModels.FullName
  }
  $outExe=Join-Path $run "QA.exe"
  Write-Host "Regression output $run"
}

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

$flags += ('-DSONANCE_VERSION=L"' + $Version + '"')
if ($Regression) { $flags += "-DSONANCE_QA" }
if ($DeviceCheck) { $flags += "-DSONANCE_DEVICE_CHECK" }
& $clang @flags
if ($LASTEXITCODE -ne 0) { throw "clang++ link failed" }

$info = Get-Item $outExe
Write-Host ("Built {0} ({1:N1} KB)" -f $info.FullName, ($info.Length / 1KB))

if ($Test) {
  Write-Host "[TEST] Running Sonance.exe --test..."
  $testModels = Join-Path (Split-Path $outExe) "models"
  $argsList = @("--test")
  if (!(Test-Path $testModels)) { throw "Missing model directory" }
  if (Test-Path $testModels) { $argsList += "--models=`"$testModels`"" }
  $p = Start-Process -FilePath $outExe -ArgumentList $argsList -Wait -PassThru -NoNewWindow
  if ($p.ExitCode -ne 0) { throw "Self-test failed with exit code $($p.ExitCode)" }
}

if ($Smoke) {
  Write-Host "[SMOKE] Running Sonance.exe --smoke..."
  $p = Start-Process -FilePath $outExe -ArgumentList "--smoke" -PassThru -WindowStyle Hidden
  if (!$p.WaitForExit(240000)) { throw "Window verification timed out: PID $($p.Id)" }
  if ($Regression -and $p.ExitCode -eq 0) { Get-Content (Join-Path $run "qa-result.txt") -ErrorAction Stop }
  if ($p.ExitCode -ne 0) { throw "Smoke test failed with exit code $($p.ExitCode)" }
  Write-Host "[PASS] Smoke window created and exited cleanly."
}

if ($Package) {
  Write-Host "[PACKAGE] Assembling clean portable release bundle ($Version)..."
  $relRoot = Join-Path $projDir "release"
  $revision=0
  do {
    $suffix=if ($revision) { "-r$revision" } else { "" }
    $pkgName="Sonance-$Version-win-x64$suffix"
    $pkgDir=Join-Path $relRoot $pkgName
    $zipPath=Join-Path $relRoot "$pkgName.zip"
    ++$revision
  } while ((Test-Path -LiteralPath $pkgDir) -or (Test-Path -LiteralPath $zipPath))
  New-Item -ItemType Directory -Force -Path $pkgDir | Out-Null

  Copy-Item $outExe (Join-Path $pkgDir "Sonance.exe") -Force
  Copy-Item (Join-Path $projDir "README.md") (Join-Path $pkgDir "README.md") -Force
  Copy-Item (Join-Path $projDir "LICENSE") (Join-Path $pkgDir "LICENSE") -Force

  $modelsSrc = Join-Path $projDir "models"
  $modelsDst = Join-Path $pkgDir "models"
  New-Item -ItemType Directory -Path $modelsDst | Out-Null
  $models = @("zh.tzf","tinypar.tpar","silero_vad.onnx","3dspeaker_campplus_zh.onnx","onnxruntime.dll")
  foreach ($name in $models) {
    $file=Get-Item -LiteralPath (Join-Path $modelsSrc $name)
    if ($file.PSIsContainer -or !$file.Length -or $file.LinkType) { throw "Invalid release file $name" }
    Copy-Item -LiteralPath $file.FullName -Destination $modelsDst
  }
  $allowed=@("README.md","LICENSE","Sonance.exe") + @($models | ForEach-Object { Join-Path "models" $_ })
  foreach ($item in Get-ChildItem -LiteralPath $pkgDir -File -Recurse -Force) {
    if ([IO.Path]::GetRelativePath($pkgDir,$item.FullName) -notin $allowed) { throw "Unexpected package file" }
  }

  Compress-Archive -Path "$pkgDir\*" -DestinationPath $zipPath -CompressionLevel Optimal
  $zInfo = Get-Item $zipPath
  Write-Host ("[PASS] Release bundle ready: {0} ({1:N2} MiB)" -f $zInfo.FullName, ($zInfo.Length / 1MB))
}

if ($Package) {
  $z=[IO.Compression.ZipFile]::OpenRead($zipPath)
  try {
    if ($z.Entries.Count -ne $allowed.Count) { throw "Unexpected archive size" }
    $remaining=@($allowed)
    foreach ($e in $z.Entries) {
      $key=$e.FullName.Replace('/','\')
      if ($key -notin $remaining) { throw "Unexpected or duplicate archive entry: $key" }
      $remaining=@($remaining | Where-Object {$_ -ne $key})
      $stream=$e.Open()
      try {
        if ((Get-FileHash -InputStream $stream).Hash -ne (Get-FileHash -LiteralPath (Join-Path $projDir $key)).Hash) {
          throw "Archive mismatch: $key"
        }
      } finally { $stream.Dispose() }
    }
  } finally { $z.Dispose() }
  $hash=(Get-FileHash -LiteralPath $zipPath).Hash
  "$hash  $pkgName.zip" | Set-Content -LiteralPath "$zipPath.sha256" -Encoding ascii
  Write-Host "[PASS] Archive checked against project files: $hash"
}
