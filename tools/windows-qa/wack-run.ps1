# Elevated WACK run for MegaPDF Store prep. Trusts the test certificate and enables
# sideloading only for the duration of the run, then puts them back exactly as it found
# them, and leaves the installed MegaPDF as asked.
#
# Started by wack-launch.ps1 (the "MegaPDF WACK" scheduled task) once the UAC prompt is
# approved; RELEASING.md 2.6 and tools/Store-Submission.md have the whole recipe. It used
# to live untracked in artifacts\store\, where no review ever saw it (#717).
#
# #717: it used to begin with Get-AppxPackage ElectricRV.MegaPDF | Remove-AppxPackage --
# whatever was installed, the Store install included. Removing a package deletes its data
# folder, and the Store install shares the test build's identity, so its folder too. Now:
#   * the person's data is copied aside before anything else and compared at the end
#     (Start-/Stop-QaUserDataWatch);
#   * a Store-signed package stops the run before anything changes: appcert installs the
#     package under test over that identity, which would replace the person's app;
#   * a test build is removed only when this tooling installed it, and reinstalled after.
#
# #853, for davebook-5 only (Dave, 2026-12-27: a dev machine; MegaPDF may be uninstalled
# there, and the version under test is left installed). Two switches, both off by default:
#   -ReplaceStoreInstall  a Store install no longer stops the run. The backup is checked
#                         first (Test-QaBackupComplete) and the run stops if it is not
#                         whole; only then is the Store package removed. Needs
#                         -LeaveInstalled, so the person is never left without the app.
#   -LeaveInstalled       after the test, install the package under test (wack-test.msix)
#                         and, if the Store install was replaced, copy its data back
#                         (Restore-QaPackageData). Stop-QaUserDataWatch then reports
#                         differences, which are expected: open MegaPDF, check the saved
#                         signatures and recent files, then delete the backup by hand.
# Remove-QaTestPackage still refuses a Store package for every caller; this script
# removes it itself, and only under -ReplaceStoreInstall.
#
# No timeout anywhere: this script only starts once the UAC prompt is approved, and it
# runs appcert to completion.
#
# Keep this file ASCII-only: Windows PowerShell reads a .ps1 with no BOM as ANSI, so a
# stray em dash breaks parsing with a misleading "Missing closing }".
param(
    [string]$Thumbprint,
    [switch]$ReplaceStoreInstall,
    [switch]$LeaveInstalled
)
$ErrorActionPreference = 'Continue'
$repo = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$dir = Join-Path $repo 'artifacts\store'
Start-Transcript "$dir\wack-run.log" -Force
. (Join-Path $PSScriptRoot 'qa-safety.ps1')
$qaPackage = Join-Path $global:QaScratch 'pkg2\MegaPDF-signed.msix'
$watch = Start-QaUserDataWatch 'wack-run'

function Stop-Refused([string]$Why) {
    $null = Stop-QaUserDataWatch $watch
    Set-Content "$dir\wack-done.marker" "refused: $Why"
    Stop-Transcript
    exit 1
}

if ($ReplaceStoreInstall -and -not $LeaveInstalled) {
    Write-Host 'STOP: -ReplaceStoreInstall needs -LeaveInstalled, or the person is left without MegaPDF. Nothing was changed.' -ForegroundColor Red
    Stop-Refused '-ReplaceStoreInstall without -LeaveInstalled'
}
try { $thumb = (Get-QaSigningCert (Get-QaPublisher $repo) $Thumbprint).Thumbprint }
catch { Write-Host "STOP: $($_.Exception.Message). Nothing was changed." -ForegroundColor Red; Stop-Refused 'no signing certificate' }
if (-not (Test-Path "$dir\wack-test.msix") -or -not (Test-Path "$dir\wack-test.cer")) {
    Write-Host "STOP: run wack-prep.ps1 first: $dir needs wack-test.msix and wack-test.cer. Nothing was changed." -ForegroundColor Red
    Stop-Refused 'not prepared'
}

$before = Get-QaPackage
$replacingStore = $false
if ($before -and $before.SignatureKind -eq 'Store') {
    if (-not $ReplaceStoreInstall) {
        Write-Host "STOP: $($before.PackageFullName) is the Microsoft Store install, the person's own MegaPDF." -ForegroundColor Red
        Write-Host 'appcert installs the package under test over the same identity and removes it after, which would' -ForegroundColor Red
        Write-Host 'replace the app and delete its data. Run WACK on another account or machine, or on davebook-5 with' -ForegroundColor Red
        Write-Host '-ReplaceStoreInstall -LeaveInstalled (#853). Nothing was changed.' -ForegroundColor Red
        Stop-Refused 'Store install present'
    }
    if (Get-Process MegaPDF -ErrorAction SilentlyContinue) {
        Write-Host 'STOP: MegaPDF is running. Close it, so its data is copied whole. Nothing was changed.' -ForegroundColor Red
        Stop-Refused 'MegaPDF running'
    }
    if (-not (Test-QaBackupComplete $watch)) {
        Write-Host "STOP: the copy of the person's data is not whole, so the Store install is not removed. Nothing was changed." -ForegroundColor Red
        Stop-Refused 'backup incomplete'
    }
    $replacingStore = $true
}
elseif ($before -and -not (Test-QaPackageIsOurs $before)) {
    Write-Host "STOP: $($before.PackageFullName) (SignatureKind $($before.SignatureKind)) was not installed by the QA tooling, so this run will not remove it. Nothing was changed." -ForegroundColor Red
    Stop-Refused 'unrecorded package present'
}
$wasInstalled = [bool]$before -and -not $replacingStore

# Restore whatever this machine had, not a hard 0: sideloading and the cert trust may be
# on for the QA installs, and removing either would break the next one.
$reg = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\AppModelUnlock'
$sideloadWasOn = 0
try { $sideloadWasOn = (Get-ItemProperty $reg -ErrorAction Stop).AllowAllTrustedApps } catch { }
$certWasTrusted = [bool](Get-ChildItem Cert:\LocalMachine\TrustedPeople | Where-Object { $_.Thumbprint -eq $thumb })
Write-Host "before: sideloading=$sideloadWasOn certTrusted=$certWasTrusted testPackageInstalled=$wasInstalled replacingStore=$replacingStore leaveInstalled=$LeaveInstalled"
try {
    if (-not $certWasTrusted) {
        Import-Certificate -FilePath "$dir\wack-test.cer" -CertStoreLocation Cert:\LocalMachine\TrustedPeople | Out-Null
        Write-Host 'Cert trusted (LocalMachine\TrustedPeople).'
    }
    Set-ItemProperty $reg -Name AllowAllTrustedApps -Value 1
    Write-Host 'Sideloading enabled.'

    # WACK installs the package under test itself; start it from a clean slate.
    if ($replacingStore) {
        Remove-AppxPackage -Package $before.PackageFullName -ErrorAction Stop
        Write-Host "removed the Store install $($before.PackageFullName) (-ReplaceStoreInstall; its data is in $($watch.Backup))"
    } else {
        Remove-QaTestPackage
    }

    # appcert refuses to write over an existing report ("Please specify a unique report
    # file name") and exits -1 without running a single test, after the cert and
    # sideloading have already been switched on. Clear it first.
    if (Test-Path "$dir\wack-report.xml") {
        Remove-Item "$dir\wack-report.xml" -Force
        Write-Host 'Removed previous wack-report.xml.'
    }

    $appcert = 'C:\Program Files (x86)\Windows Kits\10\App Certification Kit\appcert.exe'
    & $appcert reset
    Write-Host "appcert reset exit: $LASTEXITCODE"
    & $appcert test -appxpackagepath "$dir\wack-test.msix" -reportoutputpath "$dir\wack-report.xml"
    Write-Host "appcert test exit: $LASTEXITCODE"
}
finally {
    # Anything installed now was installed during this run, by appcert: the slate was clean
    # before it started. Recorded as the tooling's, then removed -- never a Store package.
    $after = Get-QaPackage
    if ($after -and $after.SignatureKind -in 'Developer', 'None') {
        Register-QaTestPackage
        Remove-QaTestPackage
    } elseif ($after) {
        Write-Host "left installed: $($after.PackageFullName) is signed '$($after.SignatureKind)', not a test build" -ForegroundColor Red
    }
    $restored = $true
    if ($LeaveInstalled -and -not (Get-QaPackage)) {
        try {
            Install-QaTestPackage "$dir\wack-test.msix"
            $now = Get-QaPackage
            if ($now.PackageFamilyName -ne $global:QaPackageFamily) {
                Write-Host "!! the package under test has family $($now.PackageFamilyName), not $($global:QaPackageFamily): its data folder is another one, so nothing is restored. The backup is kept." -ForegroundColor Red
                $restored = $false
            } elseif ($replacingStore) {
                $restored = Restore-QaPackageData $watch
            }
        }
        catch { Write-Host "!! installing the package under test failed: $_" -ForegroundColor Red; $restored = $false }
    } elseif ($wasInstalled -and (Test-Path $qaPackage)) {
        try { Install-QaTestPackage $qaPackage; Write-Host 'QA package reinstalled.' }
        catch { Write-Host "QA package reinstall failed: $_" }
    }
    if (-not $certWasTrusted) {
        Get-ChildItem Cert:\LocalMachine\TrustedPeople | Where-Object { $_.Thumbprint -eq $thumb } | Remove-Item
        Write-Host 'Reverted cert trust.'
    }
    Set-ItemProperty $reg -Name AllowAllTrustedApps -Value $sideloadWasOn
    Write-Host "Sideloading back to $sideloadWasOn."
    $same = Stop-QaUserDataWatch $watch
    if ($replacingStore -and -not $same) {
        Write-Host ''
        Write-Host 'The differences above are expected on a run that replaced the Store install: the package was' -ForegroundColor Yellow
        Write-Host 'removed and reinstalled, and its data copied back. Now open MegaPDF once, check that the saved' -ForegroundColor Yellow
        Write-Host "signatures and recent files are there, and only then delete $($watch.Backup)." -ForegroundColor Yellow
        if (-not $restored) { Write-Host '!! the restore did not complete: restore from that backup by hand.' -ForegroundColor Red }
    }
    Set-Content "$dir\wack-done.marker" 'done'
    Stop-Transcript
}
