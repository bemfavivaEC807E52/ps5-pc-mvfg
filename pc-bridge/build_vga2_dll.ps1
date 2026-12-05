param(
    [string]$ClangPath = 'clang',
    [string]$OutputPath = (Join-Path $PSScriptRoot 'vga2_decode.dll')
)
$ErrorActionPreference = 'Stop'
$lz4Path = Join-Path (Split-Path -Parent $PSScriptRoot) 'ps5-mvexport\lz4.c'
$lz4Inc  = Join-Path (Split-Path -Parent $PSScriptRoot) 'ps5-mvexport'

& $ClangPath -std=c17 -O3 -Wall -Wextra -Werror -shared -static '-Wl,--exclude-all-symbols' `
    "-I$lz4Inc" (Join-Path $PSScriptRoot 'vga2_decode.c') $lz4Path -o $OutputPath
if ($LASTEXITCODE -ne 0) { throw "clang exited with code $LASTEXITCODE" }
$dll = Get-Item -LiteralPath $OutputPath
Write-Output "Built $($dll.FullName) ($($dll.Length) bytes)"