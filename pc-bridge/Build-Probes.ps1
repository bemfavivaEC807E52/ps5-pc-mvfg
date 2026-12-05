[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$OutputDirectory,
    [string]$Compiler = "cl.exe",
    [string]$FsrSdkRoot
)
$ErrorActionPreference = "Stop"
$repo = (Resolve-Path (Join-Path $PSScriptRoot "../..")).Path
$out = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutputDirectory)
[void][IO.Directory]::CreateDirectory($out)
$cc = (Get-Command $Compiler -ErrorAction Stop).Source
$msvc = [IO.Path]::GetFileName($cc) -ieq "cl.exe"
$include = Join-Path $repo "include"
$aux = Join-Path $repo "src/pipeline/AuxGuidance.cpp"
$reader = Join-Path $PSScriptRoot "pc_check.cpp"
function Build-Probe([string]$name, [string[]]$sources, [string[]]$libs, [string[]]$defines, [string[]]$headers) {
    $exe = Join-Path $out ($name + ".exe")
    $defs = @("NOMINMAX","WIN32_LEAN_AND_MEAN","_WINDOWS","UNICODE","_UNICODE") + $defines
    if ($msvc) {
        $options = @("/nologo","/std:c++20","/EHsc","/utf-8","/O2","/MT",("/Fe:" + $exe))
        $options += $defs | ForEach-Object { "/D$_" }
        $options += $headers | ForEach-Object { "/I$_" }
        $links = $libs | ForEach-Object { "$_.lib" }
    } else {
        $options = @("-std=c++20","-O2","-static","-o",$exe)
        $options += $defs | ForEach-Object { "-D$_" }
        $options += $headers | ForEach-Object { "-I$_" }
        $links = $libs | ForEach-Object { "-l$_" }
    }
    & $cc @options @sources @links
    if ($LASTEXITCODE -ne 0) { throw "Failed to build $name" }
}
if ($FsrSdkRoot) { $FsrSdkRoot = (Resolve-Path $FsrSdkRoot).Path }
Push-Location $out
try {
    Build-Probe "owned_capture" @((Join-Path $PSScriptRoot "owned_capture.cpp")) @("d3d11","d3dcompiler","dxgi","dxguid") @() @($include)
    Build-Probe "pc_check" @($reader,$aux) @("d3d12","d3dcompiler","dxgi","dxguid") @() @($include)
    if ($FsrSdkRoot) {
        $sources = @($reader,$aux,(Join-Path $repo "src/gfx/FsrFgPresenter.cpp"),(Join-Path $repo "src/base/RuntimePaths.cpp"))
        $headers = @($include,(Join-Path $FsrSdkRoot "api/include"),(Join-Path $FsrSdkRoot "framegeneration/include"))
        Build-Probe "fsr_check" $sources @("d3d12","d3dcompiler","dxgi","dxguid") @("VEYRA_HAS_FSR=1","AUX_FSR_CHECK=1") $headers
    }
} finally { Pop-Location }
