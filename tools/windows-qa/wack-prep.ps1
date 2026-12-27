# Stage a test-signed copy of a Store package for the App Certification Kit.
#
# RELEASING.md 2.6 says this must be the *CI* x64 package, never a local
# rebuild, so -Msix defaults to the newest artifacts/store/rc-<x.y.z.0>/ x64
# package - which is where `gh run download -n MegaPDF-store-packages` puts it,
# beside the SHA256SUMS naming the CI run. This script used to carry a hardcoded
# path to a local 2.0.0.0 build directory, which is the thing 2.6 forbids.
#
# The signing certificate is the one whose subject is the manifest's Publisher
# (wack-cert.ps1 makes it), or -Thumbprint. Its public half is exported beside
# the package as wack-test.cer, for wack-run.ps1 to trust during the run (#853).
#
# Keep this file ASCII-only: Windows PowerShell reads a .ps1 with no BOM as ANSI,
# so a stray em dash breaks string parsing with a misleading "Missing closing }".
param(
    [string]$Msix,
    [string]$Thumbprint
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'qa-safety.ps1')
$repo = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$store = Join-Path $repo 'artifacts\store'
$cert = Get-QaSigningCert (Get-QaPublisher $repo) $Thumbprint

if (-not $Msix) {
    $rc = Get-ChildItem $store -Directory -Filter 'rc-*' | Sort-Object Name -Descending | Select-Object -First 1
    if (-not $rc) { throw "no rc-<x.y.z.0> folder under $store - download MegaPDF-store-packages from the release commit's CI run first" }
    $cand = Get-ChildItem $rc.FullName -Filter '*_x64.msix' | Select-Object -First 1
    if (-not $cand) { throw "no *_x64.msix in $($rc.FullName)" }
    $Msix = $cand.FullName
}
if (-not (Test-Path $Msix)) { throw "no such package: $Msix" }

# The report and the done-marker are refused over rather than overwritten:
# appcert exits -1 AFTER the elevated round-trip if a report is in the way,
# which wastes the one interactive click this whole gate needs.
Remove-Item "$store\wack-done.marker", "$store\wack-report.xml", "$store\wack-run.log" -ErrorAction SilentlyContinue

Copy-Item $Msix "$store\wack-test.msix" -Force
$signtool = 'C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64\signtool.exe'
& $signtool sign /fd SHA256 /sha1 $cert.Thumbprint "$store\wack-test.msix" 2>&1 | Select-Object -Last 2
if ($LASTEXITCODE -ne 0) { throw "signtool failed ($LASTEXITCODE)" }
$null = Export-Certificate -Cert $cert -FilePath "$store\wack-test.cer" -Type CERT

$size = [math]::Round((Get-Item "$store\wack-test.msix").Length / 1MB, 1)
Write-Host "wack-test.msix ready: $size MB, signed by $($cert.Thumbprint)"
Write-Host "  from: $Msix"
