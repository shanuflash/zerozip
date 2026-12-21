<#
.SYNOPSIS
  Signs ZeroZip release setups for the self-updater. Windows PowerShell 5.1, no extra modules.

.EXAMPLES
  .\tools\sign-release.ps1 -NewKey $env:USERPROFILE\.zerozip\release-key   # makes the key, prints the public key
  .\tools\sign-release.ps1 -ShowPublic                  # prints the public key of the key file again
  .\tools\sign-release.ps1 -Sign ZeroZip-2.0.0-setup.exe  # writes ZeroZip-2.0.0-setup.exe.sig
  .\tools\sign-release.ps1 -Sign x.exe -Key D:\keys\other   # sign with a key kept elsewhere

  The key defaults to %USERPROFILE%\.zerozip\release-key.

  The .sig holds one line of base64: an ECDSA P-256 signature over the SHA-256 of the file, in
  IEEE P1363 form (r then s, 64 bytes). The key file is a raw BCRYPT_ECCPRIVATE_BLOB. Keep it out of
  the repo and back it up: a lost key means every installed copy needs a new build to trust a new one.
#>
[CmdletBinding(DefaultParameterSetName = 'Sign')]
param(
    [Parameter(ParameterSetName = 'New')]
    [string]$NewKey,
    [Parameter(ParameterSetName = 'Public')]
    [switch]$ShowPublic,
    [Parameter(ParameterSetName = 'Sign', Mandatory = $true)]
    [string]$Sign,
    [string]$Key = (Join-Path $env:USERPROFILE '.zerozip\release-key')
)

$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Core

function Show-PublicKey([byte[]]$blob) {
    # BCRYPT_ECCPUBLIC_BLOB: magic, key length, X, Y (72 bytes for P-256)
    $hex = @($blob | ForEach-Object { '0x{0:x2}' -f $_ })
    Write-Host ''
    Write-Host 'Public key, to paste into src/update.cpp (kPublicKey):'
    Write-Host ''
    for ($i = 0; $i -lt $hex.Count; $i += 12) {
        $last = [Math]::Min($i + 11, $hex.Count - 1)
        Write-Host ('    ' + ($hex[$i..$last] -join ', ') + ',')
    }
    Write-Host ''
}

function Load-Key([string]$path) {
    if (-not (Test-Path -LiteralPath $path)) { throw "No key file at $path. Make one with -NewKey." }
    $bytes = [IO.File]::ReadAllBytes($path)
    return [Security.Cryptography.CngKey]::Import($bytes, [Security.Cryptography.CngKeyBlobFormat]::EccPrivateBlob)
}

if ($PSCmdlet.ParameterSetName -eq 'New') {
    $path = if ($NewKey) { $NewKey } else { $Key }
    if (Test-Path -LiteralPath $path) { throw "$path already exists; not overwriting it." }
    $dir = Split-Path -Parent $path
    if ($dir -and -not (Test-Path -LiteralPath $dir)) { New-Item -ItemType Directory -Path $dir | Out-Null }
    $p = New-Object Security.Cryptography.CngKeyCreationParameters
    $p.ExportPolicy = [Security.Cryptography.CngExportPolicies]::AllowPlaintextExport
    $ck = [Security.Cryptography.CngKey]::Create([Security.Cryptography.CngAlgorithm]::ECDsaP256, [NullString]::Value, $p)
    [IO.File]::WriteAllBytes($path, $ck.Export([Security.Cryptography.CngKeyBlobFormat]::EccPrivateBlob))
    # only the current user, with no inherited access, may read it
    $sid = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
    & icacls.exe $path /inheritance:r /grant:r "*${sid}:(R,W)" | Out-Null
    Write-Host "Private key written to $path. Never commit it; back it up somewhere safe."
    Show-PublicKey $ck.Export([Security.Cryptography.CngKeyBlobFormat]::EccPublicBlob)
    $ck.Dispose()
    return
}

if ($ShowPublic) {
    $ck = Load-Key $Key
    Show-PublicKey $ck.Export([Security.Cryptography.CngKeyBlobFormat]::EccPublicBlob)
    $ck.Dispose()
    return
}

$file = (Resolve-Path -LiteralPath $Sign).Path
$cng = Load-Key $Key
$ecdsa = New-Object Security.Cryptography.ECDsaCng($cng)
$ecdsa.HashAlgorithm = [Security.Cryptography.CngAlgorithm]::Sha256
$stream = [IO.File]::OpenRead($file)
try { $sig = $ecdsa.SignData($stream) } finally { $stream.Dispose() }
if ($sig.Length -ne 64) { throw "Unexpected signature length $($sig.Length)." }
[IO.File]::WriteAllText("$file.sig", [Convert]::ToBase64String($sig), (New-Object Text.ASCIIEncoding))
Write-Host "Wrote $file.sig"
$ecdsa.Dispose()
