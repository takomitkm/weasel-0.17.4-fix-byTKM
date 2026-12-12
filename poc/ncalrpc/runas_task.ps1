# runas_task.ps1 -- run an exe as a specific local user via a one-shot task.
#
# Uses schtasks /create /ru <user> /rp <pass> /sc once, which gives the child a
# real non-elevated token for that user. Unlike CreateProcessWithLogonW this
# needs no SeTcbPrivilege, and Windows Task Scheduler handles the batch-logon
# right when an admin creates a task with stored credentials.
#
# The task runs a small CRLF wrapper .cmd that invokes the target exe and drops
# its exit code in $OutFile.exit. stdout/stderr of the exe go to $OutFile.
#
# Emits: RUNAS_PID / RUNAS_EXIT / RUNAS_DONE (machine-parseable by CI).
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$User,     # plain local username
    [Parameter(Mandatory = $true)][string]$Password,
    [Parameter(Mandatory = $true)][string]$Exe,
    [string]$Arguments = "",
    [Parameter(Mandatory = $true)][string]$WorkDir,
    [Parameter(Mandatory = $true)][string]$OutFile,
    [int]$TimeoutSec = 240
)
$ErrorActionPreference = 'Stop'

$taskName = "ncalrpc-poc-" + [guid]::NewGuid().ToString("N").Substring(0, 12)
$exitFile = "$OutFile.exit"
Remove-Item $exitFile -ErrorAction SilentlyContinue
Remove-Item $OutFile -ErrorAction SilentlyContinue

# Wrapper written as ASCII + CRLF: .cmd parsed incorrectly with LF endings.
$wrapper = Join-Path $WorkDir ($taskName + ".cmd")
$lines = @(
  '@echo off',
  ('call "' + $Exe + '" ' + $Arguments + ' > "' + $OutFile + '" 2>&1'),
  ('echo %ERRORLEVEL% > "' + $exitFile + '"')
)
[System.IO.File]::WriteAllText($wrapper, ($lines -join "`r`n") + "`r`n", [System.Text.Encoding]::ASCII)

$tr = '"' + "$env:SystemRoot\System32\cmd.exe" + '" /c "' + $wrapper + '"'
& schtasks /create /tn $taskName /tr $tr /sc once /st 00:00 /ru $User /rp $Password /f | Out-Null
if ($LASTEXITCODE -ne 0) {
    Remove-Item $wrapper -ErrorAction SilentlyContinue
    Write-Host "RUNAS_EXIT=9001`nRUNAS_DONE"
    throw "schtasks create failed rc=$LASTEXITCODE for $User"
}
& schtasks /run /tn $taskName | Out-Null
Write-Host "RUNAS_PID=task:$taskName"

$deadline = (Get-Date).AddSeconds($TimeoutSec)
$exitCode = $null
while ((Get-Date) -lt $deadline) {
    if (Test-Path $exitFile) {
        Start-Sleep -Milliseconds 300
        $txt = (Get-Content $exitFile -Raw -ErrorAction SilentlyContinue)
        if ($txt -and $txt.Trim().Length -gt 0) { $exitCode = [int]($txt.Trim()); break }
    }
    Start-Sleep -Milliseconds 500
}
& schtasks /delete /tn $taskName /f | Out-Null
Remove-Item $wrapper -ErrorAction SilentlyContinue

if ($null -eq $exitCode) {
    Write-Host "RUNAS_EXIT=9002`nRUNAS_DONE"
    throw "task as $User did not finish within ${TimeoutSec}s"
}
Write-Host "RUNAS_EXIT=$exitCode"
Write-Host "RUNAS_DONE"
exit $exitCode
