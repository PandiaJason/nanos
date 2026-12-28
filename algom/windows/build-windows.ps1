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

cargo build --release --manifest-path (Join-Path $bridgeDir "Cargo.toml")
$cargoTarget = if ($env:CARGO_TARGET_DIR) { $env:CARGO_TARGET_DIR } else { Join-Path $bridgeDir "target" }
$bridgeExe = Join-Path $cargoTarget "release\algo-nanos-bridge.exe"
if (-not (Test-Path $bridgeExe)) {
  throw "Missing compiled bridge binary at $bridgeExe"
}

New-Item -ItemType Directory -Path $OutDir | Out-Null
Copy-Item $bridgeExe (Join-Path $OutDir "algo-nanos-bridge.exe")

$srcC = Join-Path $scriptDir "ALGOm.c"
$srcRc = Join-Path $scriptDir "ALGOm.rc"
$outExe = Join-Path $OutDir "ALGOm.exe"

if (Get-Command cl.exe -ErrorAction SilentlyContinue) {
  $resFile = Join-Path $OutDir "ALGOm.res"
  & rc.exe /nologo /fo $resFile $srcRc
  & cl.exe /nologo /O2 /W3 $srcC $resFile /Fe:$outExe /link /SUBSYSTEM:WINDOWS user32.lib gdi32.lib comctl32.lib wininet.lib bcrypt.lib ws2_32.lib psapi.lib iphlpapi.lib
  Remove-Item $resFile -ErrorAction SilentlyContinue
} elseif (Get-Command gcc.exe -ErrorAction SilentlyContinue) {
  $resObj = Join-Path $OutDir "ALGOm.res.o"
  & windres.exe $srcRc -O coff -o $resObj
  & gcc.exe -O2 -Wall -Wextra -municode -mwindows $srcC $resObj -o $outExe -lcomctl32 -lwininet -lbcrypt -lws2_32 -lpsapi -liphlpapi
  Remove-Item $resObj -ErrorAction SilentlyContinue
} else {
  throw "Neither MSVC (cl.exe + rc.exe) nor MinGW (gcc.exe + windres.exe) was found on PATH."
}

Write-Host "Built $outExe"
