# SPDX-License-Identifier: GPL-2.0-or-later
#
# On a clean Windows runner, point the OBS registry key at each real OBS
# distribution in turn. Exercise the same installer published with the ZIP.

$ErrorActionPreference = "Stop"
$Version = (Get-Content -Raw VERSION).Trim()
$Setup = "$PWD\build\obs-dpdfnet-$Version-windows-x64-setup.exe"
$ObsKey = "HKLM:\SOFTWARE\OBS Studio"
$UninstallKey = "HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\obs-dpdfnet_is1"
$Plugin = "$env:ProgramData\obs-studio\plugins\obs-dpdfnet"
$OriginalPath = $env:PATH

function Invoke-Setup {
    param([string]$File, [switch]$ExpectFailure)

    $process = Start-Process -FilePath $File -Wait -PassThru -ArgumentList "/VERYSILENT /SUPPRESSMSGBOXES /NORESTART"
    if (($process.ExitCode -ne 0) -ne $ExpectFailure.IsPresent) {
        throw "Unexpected exit code $($process.ExitCode) from $File"
    }
}

function Test-BlockedWhileRunning {
    param([string]$File)

    $mutex = [System.Threading.Mutex]::new($false, "OBSStudioCore")
    try {
        Invoke-Setup $File -ExpectFailure
    } finally {
        $mutex.Dispose()
    }
}

function Test-DllsRemoved {
    param([string]$DllDir)

    foreach ($dll in Get-ChildItem unpacked\obs-dpdfnet\bin\64bit -Filter *.dll) {
        if (Test-Path -LiteralPath "$DllDir\$($dll.Name)") { throw "Left a copy of $dll in $DllDir" }
    }
}

function Test-Install {
    param([string]$ObsRoot, [string]$DllDir)

    Set-Item -LiteralPath $ObsKey -Value $ObsRoot
    Invoke-Setup $Setup
    foreach ($file in Get-ChildItem unpacked\obs-dpdfnet -Recurse -File) {
        $relative = [IO.Path]::GetRelativePath("$PWD\unpacked\obs-dpdfnet", $file.FullName)
        $destination = Join-Path $Plugin $relative
        if ($file.Extension -eq ".dll") { $destination = Join-Path $DllDir $file.Name }
        if ((Get-FileHash $destination).Hash -ne (Get-FileHash $file.FullName).Hash) {
            throw "Installed file differs from ZIP: $relative"
        }
    }

    $env:PATH = "$ObsRoot\bin\64bit;$OriginalPath"
    ./build/module-test/Release/dpdfnet-module-test.exe "$DllDir\obs-dpdfnet.dll" "$Plugin\data"
    if ($LASTEXITCODE -ne 0) { throw "The installed filter failed on $ObsRoot" }
    $installed = Get-ItemProperty -LiteralPath $UninstallKey
    if ($installed.DisplayVersion -cne $Version) { throw "Wrong version in Windows Settings" }
}

foreach ($path in @($ObsKey, $UninstallKey, $Plugin, "$env:ProgramFiles\obs-dpdfnet")) {
    if (Test-Path -LiteralPath $path) { throw "Installer test needs a clean runner, found $path" }
}
Invoke-Setup $Setup -ExpectFailure
if (Test-Path -LiteralPath $Plugin) { throw "Setup installed files without OBS" }

New-Item -Path $ObsKey | Out-Null
try {
    Set-Item -LiteralPath $ObsKey -Value $env:OBS_MINIMUM_DIR
    Test-BlockedWhileRunning $Setup
    if (Test-Path -LiteralPath $Plugin) { throw "Setup installed files while OBS was running" }

    # Go back from OBS 33 to 32, then upgrade again.
    $legacy = "$Plugin\bin\64bit"
    Test-Install $env:OBS_CURRENT_DIR $Plugin
    Test-Install $env:OBS_MINIMUM_DIR $legacy
    Test-DllsRemoved $Plugin
    Set-Content -LiteralPath "$legacy\extra.dll" -Value "unrelated"
    Set-Content -LiteralPath "$Plugin\data\models\custom.onnx" -Value "custom"
    Test-Install $env:OBS_CURRENT_DIR $Plugin
    Test-DllsRemoved $legacy

    $uninstall = (Get-ItemPropertyValue -LiteralPath $UninstallKey -Name UninstallString).Trim('"')
    Test-BlockedWhileRunning $uninstall
    Invoke-Setup $uninstall
    if (Test-Path -LiteralPath $UninstallKey) { throw "Uninstall left its registration behind" }
    $remaining = Get-ChildItem -LiteralPath $Plugin -File -Recurse
    $expected = @("$legacy\extra.dll", "$Plugin\data\models\custom.onnx")
    if (Compare-Object $expected $remaining.FullName) { throw "Uninstall left unexpected files or removed user files" }
} finally {
    Remove-Item -LiteralPath $ObsKey
    $env:PATH = $OriginalPath
}
