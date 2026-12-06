param(
    [int]$Depth = 6,
    [int]$Threads = 1,
    [ValidateSet("HCE")][string]$Mode = "HCE"
)
$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
$Python = Get-Command python -ErrorAction SilentlyContinue
if (-not $Python) { $Python = Get-Command py -ErrorAction SilentlyContinue }
if (-not $Python) { throw "Python 3 was not found on PATH." }
& $Python.Source (Join-Path $Root "bench_runner.py") --depth $Depth --threads $Threads --mode $Mode
if ($LASTEXITCODE -ne 0) { throw "Benchmark failed ($LASTEXITCODE)" }
