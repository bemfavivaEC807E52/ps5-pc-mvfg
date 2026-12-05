[CmdletBinding()]
param(
    [string]$DepsRoot = (Join-Path $PSScriptRoot '..\veyra-deps'),
    [string]$BuildDir = (Join-Path $PSScriptRoot 'out\aux-app'),
    [string]$VsRoot = 'C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools',
    [string]$OfficialRoot = (Join-Path $PSScriptRoot '..\veyra-official-v2.2.3'),
    [string]$RuntimeDir = (Join-Path $PSScriptRoot '..\veyra-aux-runtime'),
    [ValidateRange(1, 2)][int]$Jobs = 2,
    [switch]$Stage,
    [switch]$StageOnly,
    [string]$TempDir = (Join-Path $DepsRoot '_scratch\aux-build')
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$DepsRoot = [IO.Path]::GetFullPath($DepsRoot)
$BuildDir = [IO.Path]::GetFullPath($BuildDir)
$RuntimeDir = [IO.Path]::GetFullPath($RuntimeDir)
$OfficialRoot = [IO.Path]::GetFullPath($OfficialRoot)
$qt = Join-Path $DepsRoot 'Qt\6.8.3\msvc2022_64'
$ffmpeg = Join-Path $DepsRoot 'ffmpeg'
$openssl = Join-Path $DepsRoot 'openssl'
$dlss = Join-Path $DepsRoot 'DLSS'
$nvof = Join-Path $DepsRoot 'Optical_Flow_SDK_5.0.7'
$fidelityfx = Join-Path $DepsRoot 'FidelityFX-SDK-2.4.0\Kits\FidelityFX'
$nvenc = Join-Path $DepsRoot 'nv-codec-headers-13.0'
$cuda = Join-Path $DepsRoot 'cuda-hdr\nvidia\cuda_runtime\include'
$xess = Join-Path $DepsRoot 'xess-3.0.2'
$amf = Join-Path $DepsRoot 'AMF-SDK-1.5.3\amf\public'
$ass = Join-Path $DepsRoot 'vcpkg\installed\x64-windows-static'
$ort = Join-Path $DepsRoot 'ort-dml'
$cmake = Join-Path $VsRoot 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
$ninja = Join-Path $VsRoot 'Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe'
$vcvars = Join-Path $VsRoot 'VC\Auxiliary\Build\vcvars64.bat'

function Invoke-Checked {
    param([string]$Exe, [string[]]$Arguments)
    & $Exe @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$Exe failed with exit code $LASTEXITCODE" }
}

function Copy-Tree([string]$Source, [string]$Destination) {
    New-Item -ItemType Directory -Force -Path $Destination | Out-Null
    Copy-Item -Path (Join-Path $Source '*') -Destination $Destination -Recurse -Force
}

function Stage-App {
    $portable = Join-Path $OfficialRoot 'Veyra-2.2.3-NVIDIA-win64-portable\versions\2.2.3'
    $ffmpegRecord = Get-Content -LiteralPath (Join-Path $portable 'licenses\FFMPEG-VEYRA-BUILD.json') -Raw |
        ConvertFrom-Json
    New-Item -ItemType Directory -Force -Path $RuntimeDir | Out-Null
    foreach ($file in 'veyra_qml_ui.exe', 'veyra_frame_analyzer.exe') {
        Copy-Item -LiteralPath (Join-Path $BuildDir $file) -Destination $RuntimeDir -Force
    }
    Copy-Tree (Join-Path $BuildDir 'qml\Veyra') (Join-Path $RuntimeDir 'qml\Veyra')
    Copy-Tree (Join-Path $BuildDir 'shaders') (Join-Path $RuntimeDir 'shaders')
    $virtualcam = Join-Path $RuntimeDir 'virtualcam'
    New-Item -ItemType Directory -Force -Path $virtualcam | Out-Null
    foreach ($file in 'virtualcam\veyra-virtualcam64.dll', 'virtualcam\veyra-camera-setup.exe',
                      'virtualcam-x86\virtualcam\veyra-virtualcam32.dll') {
        Copy-Item -LiteralPath (Join-Path $BuildDir $file) -Destination $virtualcam -Force
    }
    foreach ($record in $ffmpegRecord.files) {
        $source = Join-Path $portable $record.name
        if ((Get-FileHash -LiteralPath $source -Algorithm SHA256).Hash -ne $record.sha256) {
            throw "Official FFmpeg runtime hash mismatch for $($record.name)"
        }
        Copy-Item -LiteralPath $source -Destination $RuntimeDir -Force
    }
    # The official portable program links Crypto statically. This build uses the
    # vcpkg OpenSSL import library, so stage its matching DLLs and license.
    Get-ChildItem -LiteralPath (Join-Path $openssl 'bin') -Filter '*.dll' -File |
        Copy-Item -Destination $RuntimeDir -Force
    foreach ($folder in 'runtime', 'runtime_local', 'assets', 'media', 'licenses') {
        Copy-Tree (Join-Path $portable $folder) (Join-Path $RuntimeDir $folder)
    }
    Copy-Tree (Join-Path $openssl 'share\openssl') (Join-Path $RuntimeDir 'licenses\aux-openssl')
    foreach ($file in 'msvcp140.dll', 'vcruntime140.dll', 'vcruntime140_1.dll', 'qt.conf',
                      'release-runtime-manifest.json', 'vfg-runtime-manifest.json', 'LICENSE', 'THIRD_PARTY_NOTICES.md') {
        Copy-Item -LiteralPath (Join-Path $portable $file) -Destination $RuntimeDir -Force
    }

    $savedPath = $env:PATH
    try {
        $env:PATH = "$(Join-Path $qt 'bin');$env:SystemRoot\System32;$env:SystemRoot"
        Invoke-Checked (Join-Path $qt 'bin\windeployqt.exe') @(
            '--release', '--qmldir', (Join-Path $PSScriptRoot 'qml'),
            '--no-compiler-runtime', '--no-translations', '--no-patchqt', '--no-opengl-sw',
            '--no-system-d3d-compiler', '--no-system-dxc-compiler',
            '--skip-plugin-types', 'qmltooling,generic', (Join-Path $RuntimeDir 'veyra_qml_ui.exe')
        )
    } finally {
        $env:PATH = $savedPath
    }
    foreach ($file in 'platforms\qwindows.dll', 'qml\QtCore\qtqmlcoreplugin.dll',
                      'qml\QtQuick\Dialogs\qtquickdialogsplugin.dll') {
        if (!(Test-Path -LiteralPath (Join-Path $RuntimeDir $file) -PathType Leaf)) {
            throw "Qt deployment is missing $file"
        }
    }
    $from = Join-Path $BuildDir 'shaders'
    $shaders = @(Get-ChildItem -LiteralPath $from -Recurse -Filter '*.dxil' -File)
    foreach ($shader in $shaders) {
        $target = Join-Path (Join-Path $RuntimeDir 'shaders') $shader.FullName.Substring($from.Length + 1)
        if ((Get-FileHash -LiteralPath $target).Hash -ne (Get-FileHash -LiteralPath $shader.FullName).Hash) {
            throw "Staged shader differs from build: $target"
        }
    }
    Write-Host "Staged $($shaders.Count) verified shaders in $RuntimeDir"
}

if ($StageOnly) {
    Stage-App
    return
}

$required = @(
    $vcvars, $cmake, $ninja,
    (Join-Path $qt 'lib\cmake\Qt6\Qt6Config.cmake'),
    (Join-Path $ffmpeg 'include\libavfilter\avfilter.h'),
    (Join-Path $ffmpeg 'share\ffmpeg\FindFFMPEG.cmake'),
    (Join-Path $openssl 'lib\libcrypto.lib'),
    (Join-Path $dlss 'lib\Windows_x86_64\x64\nvsdk_ngx_s.lib'),
    (Join-Path $nvof 'NvOFInterface\nvOpticalFlowD3D12.h'),
    (Join-Path $fidelityfx 'api\include\ffx_api_loader.h'),
    (Join-Path $nvenc 'include\ffnvcodec\nvEncodeAPI.h'),
    (Join-Path $cuda 'cuda.h'),
    (Join-Path $xess 'inc\xess\xess_d3d12.h'),
    (Join-Path $amf 'include\components\FRC.h'),
    (Join-Path $ort 'ort\build\native\include\dml_provider_factory.h'),
    (Join-Path $ort 'dml\include\DirectML.h'),
    (Join-Path $ass 'lib\ass.lib')
)
foreach ($file in $required) {
    if (!(Test-Path -LiteralPath $file -PathType Leaf)) { throw "Missing build input $file" }
}

$installer = Join-Path (Split-Path -Parent (Split-Path -Parent $VsRoot)) 'Installer'
$pathBeforeVcvars = $env:PATH
try {
    $env:PATH = "$installer;$env:PATH"
    $vcEnv = & $env:ComSpec /d /c ('call "{0}" 10.0.26100.0 -vcvars_ver=14.44 > nul && set' -f $vcvars)
    if ($LASTEXITCODE -ne 0) { throw "vcvars64.bat failed with exit code $LASTEXITCODE" }
} finally {
    $env:PATH = $pathBeforeVcvars
}
foreach ($line in $vcEnv) {
    if ($line -match '^([^=]+)=(.*)$') {
        [Environment]::SetEnvironmentVariable($Matches[1], $Matches[2], 'Process')
    }
}
$tempDir = [IO.Path]::GetFullPath($TempDir)
New-Item -ItemType Directory -Force -Path $tempDir | Out-Null
$savedTemp = $env:TEMP
$savedTmp = $env:TMP
$env:TMP = $env:TEMP = $tempDir
Write-Host "MSVC $env:VCToolsVersion Windows SDK $env:WindowsSDKVersion"

$options = @(
    '--preset', 'x64-release', '-B', $BuildDir,
    "-DCMAKE_MAKE_PROGRAM=$ninja",
    "-DCMAKE_PREFIX_PATH=$qt;$ffmpeg;$openssl",
    '-DVEYRA_BUILD_QML_UI=ON',
    '-DVEYRA_ENABLE_EXPERIMENTAL_DLSSNR=ON',
    '-DVEYRA_ENABLE_DLSS_SR=ON', '-DVEYRA_ENABLE_DLSS_FG=ON', '-DVEYRA_ENABLE_NVOF=ON',
    '-DVEYRA_ENABLE_DEINTERLACE=ON',
    '-DVEYRA_ENABLE_LIBDOVI=OFF', '-DVEYRA_ENABLE_REMOTEPLAY=OFF',
    '-DVEYRA_ENABLE_MOONLIGHT=OFF', '-DVEYRA_ENABLE_XBOX=OFF',
    '-DOPENSSL_USE_STATIC_LIBS=FALSE', "-DOPENSSL_ROOT_DIR=$openssl",
    "-DVEYRA_FFMPEG_ROOT=$ffmpeg", "-DVEYRA_DLSS_SDK_ROOT=$dlss",
    "-DVEYRA_NVOF_SDK_ROOT=$nvof", "-DVEYRA_FIDELITYFX2_ROOT=$fidelityfx",
    "-DVEYRA_NVENC_HEADERS_ROOT=$nvenc", "-DVEYRA_CUDA_DRIVER_INCLUDE_DIR=$cuda",
    "-DVEYRA_XESS_ROOT=$xess", "-DVEYRA_AMF_SDK_ROOT=$amf", "-DVEYRA_LIBASS_ROOT=$ass",
    "-DVEYRA_ORT_DML_ROOT=$ort"
)
Push-Location $PSScriptRoot
try {
    Invoke-Checked $cmake $options
    Invoke-Checked $cmake @('--build', $BuildDir, '--parallel', "$Jobs", '--target',
        'veyra_qml_ui', 'veyra_guidance_tests', 'veyra_runtime_probe', 'veyra_dlssg_unlock_probe',
        'veyra_fg_harness', 'veyra_fsr_upscale_probe')
    if ($Stage) {
        $targetList = & $ninja -C $BuildDir -t targets all
        if ($LASTEXITCODE -ne 0) { throw 'Unable to list shader targets' }
        $shaders = @($targetList | ForEach-Object { ($_ -split ':', 2)[0] } |
            Where-Object { $_ -match '^veyra_shader_' } | Sort-Object -Unique)
        if ($shaders.Count -gt 0) {
            Invoke-Checked $cmake (@('--build', $BuildDir, '--parallel', "$Jobs", '--target') + $shaders)
        }
        Stage-App
    }
} finally {
    Pop-Location
    $env:TEMP = $savedTemp
    $env:TMP = $savedTmp
}
