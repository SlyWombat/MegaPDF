# Raises the UAC prompt for the WACK run and then simply waits on it. Started by the
# scheduled task "MegaPDF WACK" in Dave's interactive session, which has no execution
# time limit, so nothing on the WSL side (a tool call ending, a shell exiting) can
# cancel the pending prompt. Approving it starts wack-run.ps1 elevated, with the same
# switches (#853: -ReplaceStoreInstall -LeaveInstalled on davebook-5).
param(
    [string]$Thumbprint,
    [switch]$ReplaceStoreInstall,
    [switch]$LeaveInstalled
)
. (Join-Path $PSScriptRoot 'qa-safety.ps1')
$log = Join-Path $global:QaScratch 'wack-launch.log'
# Create the folder rather than assuming it: the scratch folder may have been cleaned
# between releases. When it was missing this script threw on its first line and the UAC
# prompt never appeared at all - a silent failure that looks exactly like "nothing happened".
New-Item -ItemType Directory -Force -Path (Split-Path $log) | Out-Null
"$(Get-Date -Format s) raising UAC for wack-run.ps1" | Out-File $log -Append
$extra = @()
if ($Thumbprint) { $extra += @('-Thumbprint', $Thumbprint) }
if ($ReplaceStoreInstall) { $extra += '-ReplaceStoreInstall' }
if ($LeaveInstalled) { $extra += '-LeaveInstalled' }
$runArgs = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', (Join-Path $PSScriptRoot 'wack-run.ps1')) + $extra
try {
    Start-Process -FilePath 'powershell.exe' -Verb RunAs -ArgumentList $runArgs -ErrorAction Stop
    "$(Get-Date -Format s) approved; wack-run.ps1 started elevated ($($extra -join ' '))" | Out-File $log -Append
}
catch {
    "$(Get-Date -Format s) UAC not approved: $($_.Exception.Message)" | Out-File $log -Append
}
