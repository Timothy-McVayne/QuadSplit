# Builds QuadSplit and packs a release zip with the Virtual Display Driver bundled.
# Used by the GitHub release workflow; also runs locally: .\package.ps1 -Version v1.0.0
param([string]$Version = 'dev')
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'

# Pinned driver release. Bump both together after checking the new zip.
$vddTag = '26.12.3'
$vddSha = '9238068C6288E05445381E7BFB111D71E1A554D44F5F9293D5156D181C83C066'

$root = $PSScriptRoot
cmd /c "`"$root\build.cmd`""
if ($LASTEXITCODE) { throw 'Build failed.' }

$dist = Join-Path $root 'dist'
$stage = Join-Path $dist 'QuadSplit'
Remove-Item $dist -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory $stage | Out-Null

$vddZip = Join-Path $dist 'vdd.zip'
Invoke-WebRequest "https://github.com/VirtualDrivers/Virtual-Display-Driver/releases/download/$vddTag/VirtualDisplayDriver-x64.Driver.Only.zip" -OutFile $vddZip -UseBasicParsing
if ((Get-FileHash $vddZip).Hash -ne $vddSha) { throw 'Driver zip does not match the pinned hash.' }
Expand-Archive $vddZip (Join-Path $stage 'driver')
Remove-Item $vddZip
foreach ($f in 'MttVDD.cat', 'MttVDD.dll') {
    if ((Get-AuthenticodeSignature (Join-Path $stage "driver\$f")).Status -ne 'Valid') { throw "Driver file $f is not validly signed." }
}
Invoke-WebRequest "https://raw.githubusercontent.com/VirtualDrivers/Virtual-Display-Driver/$vddTag/LICENSE" -OutFile (Join-Path $stage 'driver\LICENSE.txt') -UseBasicParsing

Copy-Item (Join-Path $root 'QuadSplit.exe'), (Join-Path $root 'README.md'), (Join-Path $root 'LICENSE') $stage
$out = Join-Path $dist "QuadSplit-$Version.zip"
Compress-Archive $stage $out
"Packaged $out"
