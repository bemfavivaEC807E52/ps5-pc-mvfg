[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$OutputDirectory,
    [switch]$IncludeHeaders
)
$ErrorActionPreference = "Stop"
$base = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutputDirectory)
$official = "https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK"
$runtimeRev = "60f4ea81909200d8542eca14dccb2628b763a9a3"
$headerRev = "7539ae8b6568ad29ed78a753404351daf3b5cca7"
function Get-OfficialFile([string[]]$urls,[string]$target) {
    foreach ($url in $urls) {
        & curl.exe --fail --silent --show-error --location --retry 1 --connect-timeout 10 --max-time 110 --output $target $url
        if ($LASTEXITCODE -eq 0) { return }
    }
    throw "Could not fetch the official file: $target"
}
$destination = Join-Path $base "runtime_local/amd/fidelityfx"
[void][IO.Directory]::CreateDirectory($destination)
$runtime = @{
    "amd_fidelityfx_loader_dx12.dll" = "E2D85AA05A9BD9ED8B38935FDF5199372CCA6F74C12015143BB6F945EE1608AA"
    "amd_fidelityfx_framegeneration_dx12.dll" = "02297BEEDD285E822D3A64F314CF00FAF378DCEC0EDC47FF0C4DD71B3A8C2F18"
}
foreach ($name in $runtime.Keys) {
    $target = Join-Path $destination $name
    if (Test-Path -LiteralPath $target) {
        if ((Get-FileHash -LiteralPath $target).Hash -ne $runtime[$name]) { throw "Existing file differs: $target" }
        continue
    }
    $staged = $target + ".download"
    $path = "Kits/FidelityFX/signedbin/$name"
    Get-OfficialFile @("$official/v2.3.0/$path","$official/$runtimeRev/$path") $staged
    if ((Get-FileHash -LiteralPath $staged).Hash -ne $runtime[$name]) { throw "Hash mismatch: $name" }
    Move-Item -LiteralPath $staged -Destination $target
}
if ($IncludeHeaders) {
    $prefix="Kits/FidelityFX/"
    $tree=Invoke-RestMethod "https://api.github.com/repos/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/git/trees/$($headerRev)?recursive=1"
    foreach ($item in $tree.tree) {
        if ($item.type -ne "blob" -or $item.path -notmatch "^Kits/FidelityFX/(api|framegeneration)/include/") { continue }
        $target = Join-Path (Join-Path $base "fsr-sdk") $item.path.Substring($prefix.Length)
        [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($target))
        if (Test-Path -LiteralPath $target) {
            if ((git hash-object --no-filters $target) -ne $item.sha) { throw "Existing SDK header differs: $target" }
            continue
        }
        Get-OfficialFile @("$official/$headerRev/$($item.path)","$official/v2.4.0/$($item.path)") ($target+".download")
        if ((git hash-object --no-filters ($target+".download")) -ne $item.sha) { throw "SDK header mismatch: $target" }
        Move-Item -LiteralPath ($target+".download") -Destination $target
    }
}
Write-Output "AMD SDK files staged under $base"
