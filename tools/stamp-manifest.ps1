<#
.SYNOPSIS
  Writes the right-click menu package's version into a copy of AppxManifest.xml, so src\resource.h
  (ZEROZIP_PACKAGE_VERSION) is the only place the version is raised. Used by build.bat.
.EXAMPLE
  tools\stamp-manifest.ps1 -Header src\resource.h -Manifest build\package\AppxManifest.xml
#>
param(
    [Parameter(Mandatory)][string]$Header,
    [Parameter(Mandatory)][string]$Manifest
)
$ErrorActionPreference = 'Stop'
$h = [IO.File]::ReadAllText((Resolve-Path -LiteralPath $Header))
if ($h -notmatch '#define\s+ZEROZIP_PACKAGE_VERSION\s+L"([0-9]+\.[0-9]+\.[0-9]+\.[0-9]+)"') {
    throw "ZEROZIP_PACKAGE_VERSION (four numbers) not found in $Header"
}
$ver = $Matches[1]
$path = (Resolve-Path -LiteralPath $Manifest).Path
$xml = [IO.File]::ReadAllText($path)
$re = '(<Identity\b[^>]*?\bVersion=")[^"]*(")'
if ($xml -notmatch $re) { throw "No Identity Version in $Manifest" }
$xml = [regex]::Replace($xml, $re, ('${1}' + $ver + '${2}'), 1)
[IO.File]::WriteAllText($path, $xml, (New-Object Text.UTF8Encoding($false)))
Write-Host "Package version $ver"
