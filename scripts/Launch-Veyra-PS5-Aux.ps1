param(
    [Parameter(Mandatory = $false)]
    [string]$RuntimeDir = $env:VEYRA_RUNTIME_DIR,
    [Parameter(Mandatory = $false)]
    [string]$BridgeDir = (Join-Path (Split-Path -Parent $PSScriptRoot) 'pc-bridge'),
    [Parameter(Mandatory = $false)]
    [string]$LogDir = (Join-Path (Split-Path -Parent $PSScriptRoot) 'logs'),
    [Parameter(Mandatory = $false)]
    [string]$BindIp = '0.0.0.0',
    [Parameter(Mandatory = $false)]
    [string]$PeerIp = '192.168.137.220',
    [Parameter(Mandatory = $false)]
    [int]$Port = 45941,
    [ValidateSet('hybrid', 'native', 'raw')]
    [string]$AuxMode = 'hybrid',
    [switch]$DisableNrGuidance
)
$ErrorActionPreference = 'Stop'

if (-not $RuntimeDir) {
    throw 'Specify -RuntimeDir or set VEYRA_RUNTIME_DIR to the folder containing your patched Veyra portable runtime.'
}
# v2.2.4 portable uses root Veyra.exe + app\veyra_qml_ui.exe; v2.2.3 uses root veyra_qml_ui.exe.
$v224Launcher = Join-Path $RuntimeDir 'Veyra.exe'
$v223Exe      = Join-Path $RuntimeDir 'veyra_qml_ui.exe'
if (Test-Path -LiteralPath $v224Launcher -PathType Leaf) {
    $launchTarget = $v224Launcher
} elseif (Test-Path -LiteralPath $v223Exe -PathType Leaf) {
    $launchTarget = $v223Exe
} else {
    throw "Missing Veyra.exe or veyra_qml_ui.exe in $RuntimeDir"
}

if (Get-Process -Name 'veyra_qml_ui' -ErrorAction SilentlyContinue) {
    throw 'Another veyra_qml_ui.exe instance is already running. Close it first to avoid capture-card contention.'
}

$bridgePy = Join-Path $BridgeDir 'bridge.py'
if (-not (Test-Path -LiteralPath $bridgePy -PathType Leaf)) { throw "Missing bridge.py at $bridgePy" }

New-Item -ItemType Directory -Force -Path $LogDir | Out-Null

# Replace stale bridge.py receivers older than bridge.py on disk.
$bridgeVersion = (Get-Item -LiteralPath $bridgePy).LastWriteTimeUtc
$bridgeArg = [regex]::Escape($bridgePy)
$receiverPattern = '(?i)(?:^|\s)(?:"{0}"|{0})\s+receive(?:\s|$)' -f $bridgeArg
$existingBridge = @(Get-CimInstance Win32_Process -ErrorAction SilentlyContinue |
    Where-Object { $_.Name -match '^(pythonw?|py)\.exe$' -and $_.CommandLine -match $receiverPattern })
foreach ($receiver in $existingBridge) {
    if (!$receiver.CreationDate -or $receiver.CreationDate.ToUniversalTime() -ge $bridgeVersion) { continue }
    $process = Get-Process -Id $receiver.ProcessId -ErrorAction SilentlyContinue
    if (!$process) { continue }
    if ([Math]::Abs(($process.StartTime.ToUniversalTime() - $receiver.CreationDate.ToUniversalTime()).TotalMilliseconds) -ge 1) { continue }
    try { Stop-Process -InputObject $process } catch { if (!$process.HasExited) { throw } }
    if (!$process.WaitForExit(3000)) { throw "Stale receiver $($receiver.ProcessId) did not exit" }
}
$existingBridge = @($existingBridge | Where-Object { !$_.CreationDate -or $_.CreationDate.ToUniversalTime() -ge $bridgeVersion })

if (-not $existingBridge) {
    $py = (Get-Command python -ErrorAction SilentlyContinue).Source
    if (-not $py) { $py = (Get-Command py -ErrorAction SilentlyContinue).Source }
    if (-not $py) { throw 'Python 3 not found in PATH.' }
    $bridgeArgs = @('-u', '-B', $bridgePy, 'receive', '--bind', $BindIp, '--port', "$Port")
    if ($PeerIp) { $bridgeArgs += @('--peer', $PeerIp) }
    Start-Process -FilePath $py `
        -ArgumentList $bridgeArgs `
        -WorkingDirectory $BridgeDir `
        -WindowStyle Hidden `
        -RedirectStandardOutput (Join-Path $LogDir 'bridge_live.log') `
        -RedirectStandardError (Join-Path $LogDir 'bridge_live.err.log') | Out-Null
}

$env:VEYRA_AUX_GUIDANCE = '1'
$env:VEYRA_AUX_MODE = $AuxMode
$env:VEYRA_AUX_NR = if ($DisableNrGuidance) { '0' } else { '1' }
Start-Process -FilePath $launchTarget -WorkingDirectory $RuntimeDir -WindowStyle Normal