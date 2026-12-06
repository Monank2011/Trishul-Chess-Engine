param(
    [int]$Jobs = 2,
    [string]$ArchFlags = "-march=native"
)
$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
$Src = Join-Path $Root "Trishul/src"
$Make = Get-Command mingw32-make -ErrorAction SilentlyContinue
if (-not $Make) { $Make = Get-Command make -ErrorAction SilentlyContinue }
if (-not $Make) { throw "GNU Make was not found. Install MinGW-w64/MSYS2 make and add it to PATH." }

Get-ChildItem -Path $Src -Filter "*.o" -File -ErrorAction SilentlyContinue | Remove-Item -Force
foreach ($name in @("build", "trishul", "trishul.exe", "perft_test", "perft_test.exe")) {
    $path = Join-Path $Src $name
    if (Test-Path $path) { Remove-Item -Path $path -Recurse -Force }
}
& $Make.Source -C $Src "-j$Jobs" "GUI=1" "ARCHFLAGS=$ArchFlags"
if ($LASTEXITCODE -ne 0) { throw "Trishul build failed ($LASTEXITCODE)" }
Write-Host "Build complete: $(Join-Path $Src 'trishul.exe')"
