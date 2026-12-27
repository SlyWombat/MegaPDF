# Leftover check for davebook-5, run by tools/release-readiness.sh --machines (#853).
# Read-only. One "OK<TAB>text" or "ATTENTION<TAB>text" line per finding.
#
# The readiness script copies this file into the scratch folder under a name that starts
# with ".readiness-", runs it with Windows PowerShell 5.1 and deletes it, so that name
# is never reported. C:\temp is Dave's own and is not looked at.
#
# Keep this file ASCII-only: Windows PowerShell reads a .ps1 with no BOM as ANSI.
param([string]$Scratch = 'C:\megapdf-qa')
$ErrorActionPreference = 'Continue'
# The standing workspace (CLAUDE.md, "Machines"): a clone, fixtures and the build scripts.
$standing = 'MegaPDF', 'fixtures', 'out', 'build.ps1', 'selftest.ps1', 'rebuild.ps1', 'gui.sh'
$logs = 'build.log', 'selftest.log', 'gui-run.log'

if (Test-Path -LiteralPath $Scratch) {
    $extra = @(Get-ChildItem -LiteralPath $Scratch -Force -ErrorAction SilentlyContinue |
        Where-Object { $standing -notcontains $_.Name -and $logs -notcontains $_.Name -and $_.Name -notlike '.readiness-*' } |
        ForEach-Object { $_.Name })
    if ($extra.Count) { "ATTENTION`t$Scratch has scratch beyond the standing workspace: $($extra -join ' ')" }
    else { "OK`t$Scratch holds only the standing workspace" }
    if (Test-Path -LiteralPath (Join-Path $Scratch 'gui.lock')) { "ATTENTION`t$Scratch\gui.lock is held: a GUI run is in progress or was abandoned" }
} else {
    "OK`t$Scratch does not exist"
}

$tasks = @(Get-ScheduledTask -ErrorAction SilentlyContinue | Where-Object { $_.TaskName -like 'MegaPDF*' } | ForEach-Object { $_.TaskName })
if ($tasks.Count) { "ATTENTION`tscheduled task(s): $($tasks -join ', ')" } else { "OK`tno MegaPDF scheduled task" }

$pkgs = @(Get-AppxPackage ElectricRV.MegaPDF -ErrorAction SilentlyContinue)
if (-not $pkgs.Count) { "OK`tno ElectricRV.MegaPDF package installed" }
foreach ($p in $pkgs) {
    if ($p.SignatureKind -eq 'Store') {
        "OK`t$($p.Name) $($p.Version) is the Store install, Dave's own"
    } else {
        "ATTENTION`t$($p.Name) $($p.Version) is a test build (SignatureKind $($p.SignatureKind)): replace it with the Store version once that version is live (#853)"
    }
}
