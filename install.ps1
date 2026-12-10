# Installs the latest CopperLang release on Windows (x64), from PowerShell:
#
#     irm https://raw.githubusercontent.com/Gubir34/CopperLang/main/install.ps1 | iex
#
# $env:COPPER_VERSION = "v0.1.0" picks a release, $env:COPPER_INSTALL the folder that gets
# copper.exe (default: %LOCALAPPDATA%\Programs\copper, added to your PATH). The archive is
# checked against the release's SHA256SUMS before anything is installed.
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'   # Invoke-WebRequest is much faster without the bar

$repo = 'Gubir34/CopperLang'
$version = if ($env:COPPER_VERSION) { $env:COPPER_VERSION } else { 'latest' }
$base = if ($env:COPPER_BASE_URL) { $env:COPPER_BASE_URL } else { "https://github.com/$repo/releases" }
$url = if ($version -eq 'latest') { "$base/latest/download" } else { "$base/download/$version" }
$dest = if ($env:COPPER_INSTALL) { $env:COPPER_INSTALL } else { Join-Path $env:LOCALAPPDATA 'Programs\copper' }
$name = 'copper-windows-x64.zip'

$tmp = Join-Path ([IO.Path]::GetTempPath()) ('copper-' + [guid]::NewGuid())
New-Item -ItemType Directory -Path $tmp | Out-Null
try {
    Write-Host "downloading $name ($version)"
    Invoke-WebRequest "$url/$name" -OutFile (Join-Path $tmp $name) -UseBasicParsing
    Invoke-WebRequest "$url/SHA256SUMS" -OutFile (Join-Path $tmp 'SHA256SUMS') -UseBasicParsing
    $line = Get-Content (Join-Path $tmp 'SHA256SUMS') | Where-Object { $_ -match " $([regex]::Escape($name))$" }
    if (-not $line) { throw "$name is not in SHA256SUMS" }
    $expected = ($line -split ' ')[0]
    $actual = (Get-FileHash (Join-Path $tmp $name) -Algorithm SHA256).Hash.ToLower()
    if ($expected -ne $actual) { throw "checksum mismatch for ${name}: the download is damaged or not the release" }

    Expand-Archive (Join-Path $tmp $name) -DestinationPath $tmp -Force
    New-Item -ItemType Directory -Path $dest -Force | Out-Null
    Copy-Item (Join-Path $tmp 'copper\copper.exe') $dest -Force
} finally {
    Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
}

$userPath = [Environment]::GetEnvironmentVariable('Path', 'User')
$parts = if ($userPath) { $userPath -split ';' } else { @() }
if ($parts -notcontains $dest) {
    [Environment]::SetEnvironmentVariable('Path', (($parts + $dest) -join ';').Trim(';'), 'User')
    $env:Path = "$env:Path;$dest"
    Write-Host "added $dest to your PATH (new terminals see it)"
}
$installed = & (Join-Path $dest 'copper.exe') version
Write-Host "installed $installed in $dest"
