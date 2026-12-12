# runas_task.ps1 -- run an exe as a specific local user WITHOUT admin LSA hacks.
#
# Uses Start-Process -Credential, which on Windows uses CreateProcessWithLogonW.
# Per MS docs that API needs only the "Log On Locally" right (granted to all
# users on workstations/servers) and DOES NOT require SeTcbPrivilege or an
# SeBatchLogonRight grant. The GitHub runner is elevated but we still launch the
# child with the target user's real, non-elevated token.
#
# Emits machine-parseable lines CI greps:
#   RUNAS_EXIT=<code>
#   RUNAS_DONE
# Child stdout/stderr -> $OutFile (redirected via cmd /c so we can capture both
# and also drop the exit code into $OutFile.exit).
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$User,     # e.g. "NcalrpcPocUserA" (no .\).
    [Parameter(Mandatory = $true)][string]$Password,
    [Parameter(Mandatory = $true)][string]$Exe,
    [string]$Arguments = "",
    [Parameter(Mandatory = $true)][string]$WorkDir,
    [Parameter(Mandatory = $true)][string]$OutFile,
    [int]$TimeoutSec = 240
)
$ErrorActionPreference = 'Stop'

$sp = ConvertTo-SecureString $Password -AsPlainText -Force
$cred = New-Object System.Management.Automation.PSCredential($User, $sp)

$exitFile = "$OutFile.exit"
Remove-Item $exitFile -ErrorAction SilentlyContinue
Remove-Item $OutFile -ErrorAction SilentlyContinue
# Use a wrapper .cmd (written with CRLF) so no nested cmd-quote ambiguity:
# the child's stdout/stderr go to $OutFile, its exit code to $OutFile.exit.
$wrapper = Join-Path $WorkDir ("runas-" + [guid]::NewGuid().ToString("N").Substring(0,8) + ".cmd")
$lines = @(
  '@echo off',
  'call "' + $Exe + '" ' + $Arguments,
  'echo %ERRORLEVEL% > "' + $exitFile + '"'
)
[System.IO.File]::WriteAllText($wrapper, ($lines -join "`r`n") + "`r`n", [System.Text.Encoding]::ASCII)

# CreateProcessWithLogonW (used by -Credential) needs a real EXE: a bare .cmd
# path is not directly executable. Launch cmd.exe /c <wrapper> instead.
$p = Start-Process -FilePath "$env:SystemRoot\System32\cmd.exe" `
                   -ArgumentList @('/c', $wrapper) `
                   -WorkingDirectory $WorkDir `
                   -Credential $cred `
                   -WindowStyle Hidden `
                   -PassThru
if (-not $p) { throw "Start-Process returned no process for $User" }
Write-Host "RUNAS_PID=$($p.Id)"

$deadline = (Get-Date).AddSeconds($TimeoutSec)
$exitCode = $null
while ((Get-Date) -lt $deadline) {
    if (Test-Path $exitFile) {
        Start-Sleep -Milliseconds 300
        $txt = (Get-Content $exitFile -Raw -ErrorAction SilentlyContinue)
        if ($txt -and $txt.Trim().Length -gt 0) { $exitCode = [int]($txt.Trim()); break }
    }
    Start-Sleep -Milliseconds 400
}
if ($null -eq $exitCode) {
    try { $p.Kill($true) } catch {}
    Remove-Item $wrapper -ErrorAction SilentlyContinue
    Write-Host "RUNAS_EXIT=9002`nRUNAS_DONE"
    throw "process as $User did not finish within ${TimeoutSec}s"
}
Remove-Item $wrapper -ErrorAction SilentlyContinue
Write-Host "RUNAS_EXIT=$exitCode"
Write-Host "RUNAS_DONE"
exit $exitCode
