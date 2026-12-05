# SPDX-License-Identifier: GPL-2.0-or-later
#
# Downloads a pinned archive and checks its SHA-256. If the download fails it
# tries the fallback, which has to match the same hash.

param(
    [Parameter(Mandatory = $true)][string]$Uri,
    [Parameter(Mandatory = $true)][string]$OutFile,
    [Parameter(Mandatory = $true)][string]$Sha256,
    [string]$FallbackUri
)

$ErrorActionPreference = "Stop"
try {
    $null = Invoke-WebRequest -Uri $Uri -OutFile $OutFile
} catch {
    if (!$FallbackUri) { throw }
    Write-Warning "Download failed for $Uri. Trying $FallbackUri"
    $null = Invoke-WebRequest -Uri $FallbackUri -OutFile $OutFile
}
$Actual = (Get-FileHash -Algorithm SHA256 -LiteralPath $OutFile).Hash
if ($Actual -ne $Sha256) {
    Remove-Item -LiteralPath $OutFile -Force
    throw "Hash mismatch for $OutFile. Expected $Sha256, got $Actual"
}
