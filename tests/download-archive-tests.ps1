# SPDX-License-Identifier: GPL-2.0-or-later

# Runs the download script with the network replaced, to check where a pinned
# archive comes from and that a wrong one is rejected.

$ErrorActionPreference = "Stop"
$Download = Join-Path (Split-Path $PSScriptRoot) "scripts\download-archive.ps1"
$OutFile = Join-Path ([System.IO.Path]::GetTempPath()) ("dpdfnet-download-" + [guid]::NewGuid().ToString("N"))
$PinnedUri = "https://upstream.invalid/archive.zip"
$MirrorUri = "https://mirror.invalid/archive.zip"

try {
    Set-Content -LiteralPath $OutFile -Value "pinned archive"
    $Sha256 = (Get-FileHash -Algorithm SHA256 -LiteralPath $OutFile).Hash
    Remove-Item -LiteralPath $OutFile

    $Requests = [System.Collections.Generic.List[string]]::new()
    function Invoke-WebRequest {
        param([string]$Uri, [string]$OutFile)
        $Requests.Add($Uri)
        if ($Uri -eq $PinnedUri -and $UpstreamUnavailable) { throw "HTTP 404" }
        if ($WrongArchive) {
            Set-Content -LiteralPath $OutFile -Value "another archive"
        } else {
            Set-Content -LiteralPath $OutFile -Value "pinned archive"
        }
    }

    foreach ($UpstreamUnavailable in @($true, $false)) {
        foreach ($WrongArchive in @($true, $false)) {
            $Requests.Clear()
            $Failure = $null
            try {
                & $Download -Uri $PinnedUri -OutFile $OutFile -Sha256 $Sha256 -FallbackUri $MirrorUri
            } catch {
                $Failure = $_.Exception.Message
            }
            $ExpectedUris = @($PinnedUri)
            if ($UpstreamUnavailable) { $ExpectedUris += $MirrorUri }
            if (($Requests -join ',') -cne ($ExpectedUris -join ',')) {
                throw "Unexpected archive sources: $Requests"
            }
            $Kept = Test-Path -LiteralPath $OutFile
            if ($WrongArchive -and ($Failure -notlike "Hash mismatch for*" -or $Kept)) {
                throw "A wrong archive was not rejected: $Failure"
            }
            if (!$WrongArchive -and ($Failure -or !$Kept)) {
                throw "The pinned archive was not accepted: $Failure"
            }
        }
    }
    Write-Host "PASS pinned downloads use the mirror only on download failure and reject a bad checksum from either source"
} finally {
    if (Test-Path -LiteralPath $OutFile) {
        Remove-Item -LiteralPath $OutFile -Force
    }
}
