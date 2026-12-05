param(
  [string]$OutDir = ""
)

$ErrorActionPreference = "Stop"
$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$bridgeDir = Split-Path -Parent $scriptDir
if (-not $OutDir) {
  $OutDir = Join-Path $scriptDir "dist\ALGOm"
}
if (Test-Path $OutDir) {
  throw "Output already exists: $OutDir. Choose a different output path."
}

$cargoTarget = if ($env:CARGO_TARGET_DIR) { $env:CARGO_TARGET_DIR } else { Join-Path $bridgeDir "target" }
# Ensure target/release/deps and target/release/build/deps both exist for llama-cpp-sys-2 hard links
New-Item -ItemType Directory -Path (Join-Path $cargoTarget "release\deps") -Force | Out-Null
New-Item -ItemType Directory -Path (Join-Path $cargoTarget "release\build\deps") -Force | Out-Null

cargo build --release --manifest-path (Join-Path $bridgeDir "Cargo.toml") --features portable-desktop
$bridgeExe = Join-Path $cargoTarget "release\algo-nanos-bridge.exe"
if (-not (Test-Path $bridgeExe)) {
  throw "Missing compiled bridge binary at $bridgeExe"
}

New-Item -ItemType Directory -Path $OutDir | Out-Null
Copy-Item $bridgeExe (Join-Path $OutDir "algo-nanos-bridge.exe")

# Copy shared llama/ggml DLLs and dynamic CPU-variant / Vulkan backend DLLs
foreach ($dllDir in @((Join-Path $cargoTarget "release"), (Join-Path $cargoTarget "release\build"))) {
  Get-ChildItem -Path $dllDir -Filter "*.dll" -File -ErrorAction SilentlyContinue | ForEach-Object {
    Copy-Item $_.FullName -Destination (Join-Path $OutDir $_.Name) -Force
  }
}
$llamaOuts = Get-ChildItem -Path (Join-Path $cargoTarget "release\build") -Directory -Recurse -Filter "out" -ErrorAction SilentlyContinue |
  Where-Object { $_.FullName -like "*llama-cpp-sys-2*" }
foreach ($outEntry in $llamaOuts) {
  foreach ($sub in @("bin", "lib", "backends")) {
    $subDir = Join-Path $outEntry.FullName $sub
    if (Test-Path $subDir) {
      Get-ChildItem -Path $subDir -Filter "*.dll" -File -ErrorAction SilentlyContinue | ForEach-Object {
        Copy-Item $_.FullName -Destination (Join-Path $OutDir $_.Name) -Force
      }
    }
  }
}
if (-not (Test-Path (Join-Path $OutDir "ggml-vulkan.dll")) -or -not (Get-ChildItem -Path $OutDir -Filter "ggml-cpu-*.dll" -File | Select-Object -First 1)) {
  throw "Expected dynamic CPU/Vulkan backend DLLs were not copied into $OutDir"
}

$srcC = Join-Path $scriptDir "ALGOm.c"
$srcRc = Join-Path $scriptDir "ALGOm.rc"
$outExe = Join-Path $OutDir "ALGOm.exe"

if (Get-Command cl.exe -ErrorAction SilentlyContinue) {
  $resFile = Join-Path $OutDir "ALGOm.res"
  & rc.exe /nologo /fo $resFile $srcRc
  & cl.exe /nologo /O2 /W3 $srcC $resFile /Fe:$outExe /link /SUBSYSTEM:WINDOWS user32.lib gdi32.lib comctl32.lib wininet.lib bcrypt.lib ws2_32.lib
  Remove-Item $resFile -ErrorAction SilentlyContinue
} elseif (Get-Command gcc.exe -ErrorAction SilentlyContinue) {
  $resObj = Join-Path $OutDir "ALGOm.res.o"
  & windres.exe $srcRc -O coff -o $resObj
  & gcc.exe -O2 -Wall -Wextra -municode -mwindows $srcC $resObj -o $outExe -lcomctl32 -lwininet -lbcrypt -lws2_32
  Remove-Item $resObj -ErrorAction SilentlyContinue
} else {
  throw "Neither MSVC (cl.exe + rc.exe) nor MinGW (gcc.exe + windres.exe) was found on PATH."
}

Write-Host "Built $outExe"
