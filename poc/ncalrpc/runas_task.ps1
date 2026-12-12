# runas_task.ps1 -- run an exe as a specific local user WITHOUT SeTcbPrivilege.
#
# Why scheduled tasks and not Start-Process -Credential / CreateProcessWithLogonW:
# those require the calling token to hold SeTcbPrivilege ("act as part of the
# operating system"). A GitHub-hosted Windows runner is elevated/admin but does
# NOT grant SeTcb by default, so the credential-based spawn is unreliable there.
# A one-shot scheduled task registered with /RU <user> /RP <pass> launches the
# process with that user's real (non-elevated) token and needs no SeTcb.
#
# Emits three machine-parseable lines the workflow greps, plus writes files:
#   RUNAS_PID=<pid>
#   RUNAS_EXIT=<code>
#   RUNAS_DONE
# stdout/stderr of the child go to $OutFile; exit code also to $OutFile.exit.
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$User,     # e.g. .\NcalrpcPocUserA
    [Parameter(Mandatory = $true)][string]$Password,
    [Parameter(Mandatory = $true)][string]$Exe,
    [string]$Arguments = "",
    [Parameter(Mandatory = $true)][string]$WorkDir,
    [Parameter(Mandatory = $true)][string]$OutFile,
    [int]$TimeoutSec = 240
)
$ErrorActionPreference = 'Stop'

$taskName = "ncalrpc-poc-" + [guid]::NewGuid().ToString("N").Substring(0, 8)
# Wrap: cmd /c "<exe> <args> > outfile 2>&1 & echo exitcode>outfile.exit"
# Using a batch shim keeps redirection + exit code capture simple and robust.
$bat = Join-Path $WorkDir ($taskName + ".cmd")
"@echo off" | Set-Content -Encoding ascii $bat
"`"$Exe`" $Arguments > `"$OutFile`" 2>&1" | Add-Content -Encoding ascii $bat
"echo %ERRORLEVEL% > `"$OutFile.exit`"" | Add-Content -Encoding ascii $bat
# Also drop a PID marker the wrapper can't easily do; the workflow correlates by
# process image name instead, so PID here is best-effort.
"echo %COMPUTERNAME%" | Out-Null

schtasks /create /tn $taskName /tr "`"$bat`"" /sc once /st 00:00 /ru $User /rp $Password /f | Out-Null
if ($LASTEXITCODE -ne 0) {
    Write-Host "RUNAS_EXIT=9001`nRUNAS_DONE"; throw "schtasks create failed rc=$LASTEXITCODE for $User"
}
schtasks /run /tn $taskName | Out-Null

# Poll for the exit file (task completed) or timeout.
$deadline = (Get-Date).AddSeconds($TimeoutSec)
$exitCode = $null
while ((Get-Date) -lt $deadline) {
    if (Test-Path "$OutFile.exit") {
        Start-Sleep -Milliseconds 400  # let file flush
        $txt = (Get-Content "$OutFile.exit" -Raw -ErrorAction SilentlyContinue)
        if ($txt -and $txt.Trim().Length -gt 0) { $exitCode = [int]($txt.Trim()); break }
    }
    Start-Sleep -Milliseconds 500
}
schtasks /delete /tn $taskName /f | Out-Null
Remove-Item $bat -ErrorAction SilentlyContinue

if ($null -eq $exitCode) {
    Write-Host "RUNAS_EXIT=9002`nRUNAS_DONE"   # timeout
    throw "task as $User did not finish within ${TimeoutSec}s"
}
Write-Host "RUNAS_EXIT=$exitCode"
Write-Host "RUNAS_DONE"
exit $exitCode
