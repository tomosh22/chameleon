<#
.SYNOPSIS
  Signs files with Authenticode (R-33). package.ps1 calls it for the shipped binaries, the installer and the uninstaller.

.DESCRIPTION
  The certificate comes from the environment; nothing secret is ever an argument. Exactly one of:

    CML_SIGN_THUMBPRINT   SHA-1 thumbprint of a certificate in the current user's store (a USB token or HSM shows up there too)
    CML_SIGN_PFX          path of a .pfx file, with CML_SIGN_PFX_PASSWORD
    CML_SIGN_AZURE_ENDPOINT, CML_SIGN_AZURE_ACCOUNT, CML_SIGN_AZURE_PROFILE
                          Azure Artifact Signing (formerly Trusted Signing). The login is DefaultAzureCredential's:
                          AZURE_TENANT_ID, AZURE_CLIENT_ID, AZURE_CLIENT_SECRET. CML_SIGN_AZURE_DLIB = path of
                          Azure.CodeSigning.Dlib.dll (x64), from the NuGet package Microsoft.Trusted.Signing.Client.

  CML_SIGN_TIMESTAMP      RFC 3161 server (default http://timestamp.digicert.com; Azure: http://timestamp.acs.microsoft.com).
                          'none' = no timestamp: for tests only, such a signature dies with the certificate.

  Prints  CML-SIGN ok <file>  per file; any failure prints CML-SIGN FAIL and exits 1. With -Probe: exit 0 when a certificate is
  configured, 3 when none is.
#>
[CmdletBinding()]
param(
    [Parameter(ValueFromRemainingArguments = $true)][string[]]$Files,
    [switch]$Probe
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 3.0
function Fail([string]$what) { Write-Host "CML-SIGN FAIL $what"; exit 1 }

$sources = @(@('CML_SIGN_THUMBPRINT', 'CML_SIGN_PFX', 'CML_SIGN_AZURE_ENDPOINT') | Where-Object { [Environment]::GetEnvironmentVariable($_) })
if ($Probe) { if ($sources.Count -eq 0) { exit 3 } else { exit 0 } }
if ($sources.Count -ne 1) { Fail "set exactly one of CML_SIGN_THUMBPRINT, CML_SIGN_PFX, CML_SIGN_AZURE_ENDPOINT (set: $($sources -join ', '))" }
if (-not $Files) { Fail 'no files given' }
foreach ($f in $Files) { if (-not (Test-Path -PathType Leaf $f)) { Fail "no such file: $f" } }

$signtool = $null
$onPath = Get-Command signtool.exe -ErrorAction SilentlyContinue
if ($onPath) { $signtool = $onPath.Source }
if (-not $signtool) {
    $kits = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10\bin'
    if (Test-Path $kits) {
        $signtool = Get-ChildItem -Path $kits -Directory | Where-Object { $_.Name -match '^10\.' } | Sort-Object { [version]$_.Name } -Descending |
            ForEach-Object { Join-Path $_.FullName 'x64\signtool.exe' } | Where-Object { Test-Path $_ } | Select-Object -First 1
    }
}
if (-not $signtool) { Fail 'signtool.exe was not found (install the Windows SDK)' }

$timestamp = $env:CML_SIGN_TIMESTAMP
$common = @('sign', '/fd', 'SHA256')
$metadata = $null
switch ($sources[0]) {
    'CML_SIGN_THUMBPRINT' { $common += @('/sha1', $env:CML_SIGN_THUMBPRINT) }
    'CML_SIGN_PFX' {
        if (-not (Test-Path $env:CML_SIGN_PFX)) { Fail 'CML_SIGN_PFX does not name a file' }
        $common += @('/f', $env:CML_SIGN_PFX)
        if ($env:CML_SIGN_PFX_PASSWORD) { $common += @('/p', $env:CML_SIGN_PFX_PASSWORD) }
    }
    'CML_SIGN_AZURE_ENDPOINT' {
        foreach ($n in 'CML_SIGN_AZURE_ACCOUNT', 'CML_SIGN_AZURE_PROFILE', 'CML_SIGN_AZURE_DLIB') {
            if (-not [Environment]::GetEnvironmentVariable($n)) { Fail "$n is not set" }
        }
        $metadata = [IO.Path]::GetTempFileName()
        @{ Endpoint = $env:CML_SIGN_AZURE_ENDPOINT; CodeSigningAccountName = $env:CML_SIGN_AZURE_ACCOUNT; CertificateProfileName = $env:CML_SIGN_AZURE_PROFILE } |
            ConvertTo-Json | Set-Content -Path $metadata -Encoding ascii
        $common += @('/dlib', $env:CML_SIGN_AZURE_DLIB, '/dmdf', $metadata)
        if (-not $timestamp) { $timestamp = 'http://timestamp.acs.microsoft.com' }
    }
}
if (-not $timestamp) { $timestamp = 'http://timestamp.digicert.com' }
if ($timestamp -ne 'none') { $common += @('/tr', $timestamp, '/td', 'SHA256') }

try {
    foreach ($f in $Files) {
        # Timestamp servers have bad minutes: three tries. The command line is never printed, it can hold a password.
        $ok = $false
        for ($try = 1; $try -le 3 -and -not $ok; $try++) {
            $text = (& $signtool @common $f 2>&1 | Out-String)
            $ok = $LASTEXITCODE -eq 0
            if (-not $ok -and $try -lt 3) { Start-Sleep -Seconds (5 * $try) }
        }
        if (-not $ok) { Write-Host $text; Fail "signtool could not sign $f" }
        $signature = Get-AuthenticodeSignature -FilePath $f
        if (-not $signature.SignerCertificate) { Fail "$f has no signature after signing" }
        if ($timestamp -ne 'none' -and -not $signature.TimeStamperCertificate) { Fail "$f has no timestamp" }
        Write-Host "CML-SIGN ok $f"
    }
} finally {
    if ($metadata) { Remove-Item -Force $metadata -ErrorAction SilentlyContinue }
}
exit 0
