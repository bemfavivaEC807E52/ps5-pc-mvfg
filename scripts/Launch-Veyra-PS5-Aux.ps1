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
    [switch]$DisableNrGuidance,
    [switch]$LegacyBridge
)
$ErrorActionPreference = 'Stop'

if (-not $RuntimeDir) {
    throw 'Specify -RuntimeDir or set VEYRA_RUNTIME_DIR to the folder containing your patched Veyra portable runtime.'
}
# v2.2.4 / v2.2.5 portable uses root Veyra.exe + app\veyra_qml_ui.exe; v2.2.3 uses root veyra_qml_ui.exe.
$portableLauncher = Join-Path $RuntimeDir 'Veyra.exe'
$legacyExe        = Join-Path $RuntimeDir 'veyra_qml_ui.exe'
if (Test-Path -LiteralPath $portableLauncher -PathType Leaf) {
    $launchTarget = $portableLauncher
} elseif (Test-Path -LiteralPath $legacyExe -PathType Leaf) {
    $launchTarget = $legacyExe
} else {
    throw "Missing Veyra.exe or veyra_qml_ui.exe in $RuntimeDir"
}

if (Get-Process -Name 'veyra_qml_ui' -ErrorAction SilentlyContinue) {
    throw 'Another veyra_qml_ui.exe instance is already running. Close it first to avoid capture-card contention.'
}

$useLegacy = $LegacyBridge -or $env:VEYRA_AUX_LEGACY_BRIDGE -eq '1'
$bridgePy = Join-Path $BridgeDir 'bridge.py'
if ($useLegacy -and -not (Test-Path -LiteralPath $bridgePy -PathType Leaf)) {
    throw "Missing bridge.py at $bridgePy"
}

# Stop stale bridge.py receivers (or any bridge.py holding the same UDP port when using v2.2.5 embedded UDP).
$bridgeVersion = if ($useLegacy) { (Get-Item -LiteralPath $bridgePy).LastWriteTimeUtc } else { $null }
$receiverPattern = if ($useLegacy) { '(?i)(?:^|\s)"?{0}"?\s+receive(?:\s|$)' -f [regex]::Escape($bridgePy) } else { $null }
$allReceivers = @(Get-CimInstance Win32_Process -Filter "Name='python.exe' OR Name='pythonw.exe' OR Name='py.exe'" -ErrorAction SilentlyContinue |
    Where-Object {
        $_.CommandLine -match '(?i)(?:^|[\\/"\s])bridge\.py"?\s+receive(?:\s|$)' -and
            ($_.CommandLine -notmatch '(?:^|\s)--port(?:=|\s+)"?(\d+)' -or $Matches[1] -eq "$Port")
    })
$receiverActive = $false
foreach ($receiver in $allReceivers) {
    $isCurrent = $useLegacy -and ($receiver.CommandLine -match $receiverPattern)
    $isFresh = $useLegacy -and $receiver.CreationDate -and ($receiver.CreationDate.ToUniversalTime() -ge $bridgeVersion)
    if ($isCurrent -and $isFresh) {
        $receiverActive = $true
        continue
    }
    $process = Get-Process -Id $receiver.ProcessId -ErrorAction SilentlyContinue
    if (!$process) { continue }
    if ($receiver.CreationDate -and [Math]::Abs(($process.StartTime.ToUniversalTime() - $receiver.CreationDate.ToUniversalTime()).TotalMilliseconds) -ge 1000) { continue }
    try { Stop-Process -InputObject $process } catch { if (!$process.HasExited) { throw } }
    if (!$process.WaitForExit(3000)) { throw "Stale receiver $($receiver.ProcessId) did not exit" }
}

if ($useLegacy -and -not $receiverActive) {
    New-Item -ItemType Directory -Force -Path $LogDir | Out-Null
    $py = (Get-Command python -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1).Source
    if (-not $py) { $py = (Get-Command py -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1).Source }
    if (-not $py) { throw 'Python 3 not found in PATH.' }
    $bridgeArgs = @('-u', '-B', ('"{0}"' -f $bridgePy), 'receive', '--bind', $BindIp, '--port', "$Port")
    if ($PeerIp) { $bridgeArgs += @('--peer', $PeerIp) }
    $bridgeProcess = Start-Process -FilePath $py `
        -ArgumentList $bridgeArgs `
        -WorkingDirectory $BridgeDir `
        -WindowStyle Hidden -PassThru `
        -RedirectStandardOutput (Join-Path $LogDir 'bridge_live.log') `
        -RedirectStandardError (Join-Path $LogDir 'bridge_live.err.log')
    if ($bridgeProcess.WaitForExit(1000)) {
        throw "Auxiliary receiver exited with code $($bridgeProcess.ExitCode). See $LogDir\bridge_live.err.log."
    }
}

if ($useLegacy) {
    $env:VEYRA_AUX_UDP_BIND = $null
    $env:VEYRA_AUX_UDP_PEER = $null
} else {
    $env:VEYRA_AUX_UDP_BIND = "${BindIp}:$Port"
    $env:VEYRA_AUX_UDP_PEER = $PeerIp
}
$env:VEYRA_AUX_GUIDANCE = '1'
$env:VEYRA_AUX_MODE = $AuxMode
$env:VEYRA_AUX_NR = if ($DisableNrGuidance) { '0' } else { '1' }
Start-Process -FilePath $launchTarget -WorkingDirectory $RuntimeDir -WindowStyle Normal
