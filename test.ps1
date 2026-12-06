param(
    [int]$Jobs = 2,
    [string]$ArchFlags = "-march=native"
)
$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
$Make = Get-Command mingw32-make -ErrorAction SilentlyContinue
if (-not $Make) { $Make = Get-Command make -ErrorAction SilentlyContinue }
if (-not $Make) { throw "GNU Make was not found. Install MinGW-w64/MSYS2 make and add it to PATH." }
$Python = Get-Command python -ErrorAction SilentlyContinue
if (-not $Python) { $Python = Get-Command py -ErrorAction SilentlyContinue }
if (-not $Python) { throw "Python 3 was not found on PATH." }
$PythonCommand = Split-Path -Leaf $Python.Source
if ($PythonCommand -notin @("python", "python.exe", "python3", "python3.exe", "py", "py.exe")) {
    $PythonCommand = $Python.Source
}
& $Make.Source -C (Join-Path $Root "Trishul/src") clean
if ($LASTEXITCODE -ne 0) { throw "Clean failed ($LASTEXITCODE)" }
& $Make.Source -C (Join-Path $Root "Trishul/src") "-j$Jobs" "GUI=1" "PYTHON=$PythonCommand" "CMAKE_GENERATOR=MinGW Makefiles" "ARCHFLAGS=$ArchFlags" test
if ($LASTEXITCODE -ne 0) { throw "Test suite failed ($LASTEXITCODE)" }
