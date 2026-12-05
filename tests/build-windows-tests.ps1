# SPDX-License-Identifier: GPL-2.0-or-later

# Runs the real build script as far as its first download, with the network
# replaced, to check where a pinned archive comes from and that a wrong one is
# rejected.

$ErrorActionPreference = "Stop"
$RepoRoot = Split-Path $PSScriptRoot
$TestRoot = Join-Path ([System.IO.Path]::GetTempPath()) ("dpdfnet-build-" + [guid]::NewGuid().ToString("N"))

try {
    New-Item -ItemType Directory -Path (Join-Path $TestRoot "scripts") | Out-Null
    foreach ($Name in @("build-windows-msvc.ps1", "dependency-versions.ps1", "download-archive.ps1")) {
        Copy-Item -LiteralPath (Join-Path $RepoRoot "scripts\$Name") -Destination (Join-Path $TestRoot "scripts\$Name")
    }
    Copy-Item -LiteralPath (Join-Path $RepoRoot "VERSION") -Destination $TestRoot
    . (Join-Path $TestRoot "scripts\dependency-versions.ps1")

    $Requests = [System.Collections.Generic.List[string]]::new()
    $PinnedAsset = "v$DpdfnetDefaultOnnxRuntimeVersion/onnxruntime-win-x64-$DpdfnetDefaultOnnxRuntimeVersion.zip"
    $PinnedUri = "https://github.com/microsoft/onnxruntime/releases/download/$PinnedAsset"
    $MirrorUri = "https://registry.npmmirror.com/-/binary/onnxruntime/$PinnedAsset"
    function Invoke-WebRequest {
        param([string]$Uri, [string]$OutFile)
        $Requests.Add($Uri)
        if ($Uri -eq $PinnedUri -and $UpstreamUnavailable) { throw "HTTP 404" }
        if ($Uri -in @($PinnedUri, $MirrorUri)) {
            Set-Content $OutFile "incorrect archive"
            return
        }
        throw "Unexpected download request: $Uri"
    }

    foreach ($UpstreamUnavailable in @($true, $false)) {
        $Requests.Clear()
        try {
            & (Join-Path $TestRoot "scripts\build-windows-msvc.ps1")
            throw "Expected a checksum failure"
        } catch {
            if ($_.Exception.Message -notlike "Hash mismatch for*") { throw }
        }
        $ExpectedUris = @($PinnedUri)
        if ($UpstreamUnavailable) { $ExpectedUris += $MirrorUri }
        if (($Requests -join ',') -cne ($ExpectedUris -join ',')) {
            throw "Unexpected archive sources: $Requests"
        }
    }
    Write-Host "PASS pinned downloads use the mirror only on download failure and reject a bad checksum from either source"
} finally {
    if (Test-Path -LiteralPath $TestRoot) {
        Remove-Item -LiteralPath $TestRoot -Recurse -Force
    }
}
