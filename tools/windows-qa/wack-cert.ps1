# Makes the self-signed code-signing certificate that test packages for WACK are signed
# with, once per machine (#853). If one already exists, it prints it and changes nothing.
#
# Its subject is the app manifest's Publisher, so a test package has the same package
# family as the Store install, and so the same data folder. The private key is created
# non-exportable in the CurrentUser\My store and stays there: never in the repo, never
# copied. wack-prep.ps1 exports only the public half, to artifacts\store\wack-test.cer,
# which wack-run.ps1 trusts for the length of the run.
#
# Keep this file ASCII-only: Windows PowerShell reads a .ps1 with no BOM as ANSI.
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'qa-safety.ps1')
$repo = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$publisher = Get-QaPublisher $repo

$have = @(Get-ChildItem Cert:\CurrentUser\My -CodeSigningCert -ErrorAction SilentlyContinue |
    Where-Object { $_.Subject -eq $publisher -and $_.NotAfter -gt (Get-Date) })
if ($have.Count) {
    foreach ($c in $have) { Write-Host "already there: $($c.Thumbprint), subject $($c.Subject), expires $($c.NotAfter.ToString('yyyy-MM-dd'))" }
    return
}

# The documented recipe for an MSIX test certificate: code-signing EKU, not a CA.
$c = New-SelfSignedCertificate -Type Custom -Subject $publisher -KeyUsage DigitalSignature `
    -FriendlyName 'MegaPDF WACK test signing (#853)' -CertStoreLocation Cert:\CurrentUser\My `
    -KeyExportPolicy NonExportable -NotAfter (Get-Date).AddYears(2) `
    -TextExtension @('2.5.29.37={text}1.3.6.1.5.5.7.3.3', '2.5.29.19={text}')
Write-Host "made: $($c.Thumbprint), subject $($c.Subject), expires $($c.NotAfter.ToString('yyyy-MM-dd'))"
