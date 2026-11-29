param(
  [Parameter(Mandatory = $true)]
  [string]$Installer
)

$ErrorActionPreference = 'Stop'

# This test installs software and opens/locks installed files on a disposable
# GitHub Actions runner. Never run it on a working machine.
if ($env:GITHUB_ACTIONS -ne 'true') {
  throw 'Run this test only on a disposable GitHub Actions runner.'
}

$registryPath = 'HKLM:\SOFTWARE\WOW6432Node\Rime\Weasel'
$uninstallKey = 'HKLM:\SOFTWARE\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall\Weasel'
$isX64 = [Environment]::Is64BitOperatingSystem

$criticalNames = @(
  'WeaselServer.exe',
  'WeaselDeployer.exe',
  'rime.dll',
  'WinSparkle.dll',
  'weasel.dll'
)
if ($isX64) {
  $criticalNames += 'weaselx64.dll'
}

function Invoke-Setup {
  param(
    [string]$Path,
    [string]$Arguments,
    [switch]$ExpectFailure,
    [int]$TimeoutMs = 180000
  )
  Write-Output ('Running: ' + $Path + ' ' + $Arguments)
  $process = [Diagnostics.Process]::Start($Path, $Arguments)
  if (-not $process.WaitForExit($TimeoutMs)) {
    $process.Kill()
    throw ('Setup timed out after ' + $TimeoutMs + ' ms.')
  }
  $code = $process.ExitCode
  Write-Output ('Exit code: ' + $code)
  if ($ExpectFailure) {
    if ($code -eq 0) {
      throw 'Setup reported success although a critical file was locked.'
    }
  } elseif ($code -ne 0) {
    throw ('Setup failed with exit code ' + $code)
  }
}

function Get-PeTimestamp {
  param([string]$Path)
  $bytes = [IO.File]::ReadAllBytes($Path)
  if ($bytes.Length -lt 0x40 -or $bytes[0] -ne 0x4D -or $bytes[1] -ne 0x5A) {
    throw ('Not a PE file: ' + $Path)
  }
  $peOffset = [BitConverter]::ToInt32($bytes, 0x3C)
  if ($bytes[$peOffset] -ne 0x50 -or $bytes[$peOffset + 1] -ne 0x45) {
    throw ('Not a PE file: ' + $Path)
  }
  return [BitConverter]::ToUInt32($bytes, $peOffset + 8)
}

function Get-BinaryState {
  param([string]$Root)
  $state = @{}
  foreach ($name in $criticalNames) {
    $path = Join-Path $Root $name
    if (-not (Test-Path -LiteralPath $path)) {
      $state[$name] = 'missing'
      continue
    }
    $state[$name] = [string](Get-PeTimestamp $path) + '/' +
      [string](Get-Item -LiteralPath $path).Length
  }
  return $state
}

function Compare-BinaryState {
  param($Expected, $Actual, [string]$Context)
  foreach ($name in $criticalNames) {
    if ($Expected[$name] -ne $Actual[$name]) {
      throw ($Context + ': ' + $name + ' expected ' + $Expected[$name] +
        ' but found ' + $Actual[$name])
    }
  }
  Write-Output ($Context + ': all critical binaries match the fresh install.')
}

function Get-DisplayVersion {
  if (-not (Test-Path -LiteralPath $uninstallKey)) {
    return $null
  }
  return (Get-ItemProperty -LiteralPath $uninstallKey).DisplayVersion
}

# The installer starts a server when it finishes; that server holds the very
# files this test rewrites, so stop it (by image path) between phases.
function Stop-WeaselServers {
  param([string]$Root)
  $serverPath = Join-Path $Root 'WeaselServer.exe'
  Get-Process -Name 'WeaselServer' -ErrorAction SilentlyContinue |
    Where-Object { $_.Path -ieq $serverPath } |
    ForEach-Object { Stop-Process -Id $_.Id -Force -ErrorAction SilentlyContinue }
  Start-Sleep -Seconds 1
}

# Start from a known state: this test may run after other installer tests.
if (Test-Path -LiteralPath $registryPath) {
  $existingRoot = (Get-ItemProperty -LiteralPath $registryPath).WeaselRoot
  $existingUninstaller = Join-Path $existingRoot 'uninstall.exe'
  if (Test-Path -LiteralPath $existingUninstaller) {
    Write-Output 'Removing the previous test installation first.'
    Invoke-Setup $existingUninstaller '/S'
  }
}

# --- 1. Fresh install, record what the package actually wrote -----------------
Invoke-Setup $Installer '/S'
$installRoot = (Get-ItemProperty -LiteralPath $registryPath).WeaselRoot
if (-not $installRoot) {
  throw 'WeaselRoot was not written by the installer.'
}
$expected = Get-BinaryState $installRoot
foreach ($name in $criticalNames) {
  if ($expected[$name] -eq 'missing') {
    throw ('A critical binary is missing after a fresh install: ' + $name)
  }
}
Write-Output ('Fresh install recorded: ' + ($expected | Out-String))

# --- 2. Stale binaries must be replaced again ---------------------------------
# Overwrite three of the files named in the PR evidence with a different
# binary: an installer that silently skips locked files would leave these.
Stop-WeaselServers -Root $installRoot
$staleSource = Join-Path $installRoot '7z.exe'
if (-not (Test-Path -LiteralPath $staleSource)) {
  throw '7z.exe is missing from the installation; cannot build stale fixtures.'
}
foreach ($name in @('WeaselServer.exe', 'rime.dll', 'WinSparkle.dll')) {
  Copy-Item -LiteralPath $staleSource -Destination (Join-Path $installRoot $name) -Force
}
# Verify the sabotage took: the fixtures must DIFFER from the fresh install
# (an installer that silently skips locked files would leave them as-is).
$stale = Get-BinaryState $installRoot
foreach ($name in @('WeaselServer.exe', 'rime.dll', 'WinSparkle.dll')) {
  if ($stale[$name] -eq $expected[$name]) {
    throw ('The stale fixture for ' + $name + ' is indistinguishable from the real binary.')
  }
}
Write-Output 'Stale fixtures installed and verified as different from the fresh install.'

Invoke-Setup $Installer '/S'
$replaced = Get-BinaryState $installRoot
Compare-BinaryState -Expected $expected -Actual $replaced -Context 'Reinstall over stale binaries'

# --- 3. A locked critical binary must abort the install -----------------------
Stop-WeaselServers -Root $installRoot
$lockedPath = Join-Path $installRoot 'rime.dll'
$handle = [IO.File]::Open($lockedPath, [IO.FileMode]::Open,
  [IO.FileAccess]::ReadWrite, [IO.FileShare]::None)
try {
  Invoke-Setup $Installer '/S' -ExpectFailure
} finally {
  $handle.Dispose()
}
# The upgrade path uninstalls the previous version first, so the registry
# holds no DisplayVersion while the installer aborted; the meaningful
# guarantee is that nothing was written back afterwards.
if (Test-Path -LiteralPath $uninstallKey) {
  $versionAfter = Get-DisplayVersion
  if ($versionAfter) {
    throw ('A failed install wrote a DisplayVersion anyway: ' + $versionAfter)
  }
}
Write-Output 'Locked-file install aborted without writing DisplayVersion.'

# The next install must still work once the lock is gone.
Invoke-Setup $Installer '/S'
$afterLock = Get-BinaryState $installRoot
Compare-BinaryState -Expected $expected -Actual $afterLock -Context 'Reinstall after the lock was released'

# --- 4. A running server must be stopped before the binaries are replaced ----
Stop-WeaselServers -Root $installRoot
$serverPath = Join-Path $installRoot 'WeaselServer.exe'
Start-Process -FilePath $serverPath | Out-Null
$oldPids = @()
$deadline = (Get-Date).AddSeconds(30)
while ((Get-Date) -lt $deadline -and $oldPids.Count -eq 0) {
  Start-Sleep -Seconds 1
  $oldPids = @(Get-Process -Name 'WeaselServer' -ErrorAction SilentlyContinue |
      Where-Object { $_.Path -ieq $serverPath } |
      ForEach-Object { $_.Id })
}
if ($oldPids.Count -eq 0) {
  throw 'Could not start WeaselServer for the stop test.'
}
Write-Output ('Running server before install: ' + ($oldPids -join ','))

Invoke-Setup $Installer '/S'
foreach ($oldPid in $oldPids) {
  if (Get-Process -Id $oldPid -ErrorAction SilentlyContinue) {
    throw ('The installer left the previous server running (pid ' + $oldPid + ').')
  }
}
$afterServer = Get-BinaryState $installRoot
Compare-BinaryState -Expected $expected -Actual $afterServer -Context 'Reinstall with a running server'

# --- 5. A /quit client that never returns must not block the installer -------
# WeaselServer.exe /quit is a synchronous named-pipe client: PipeChannel's
# _Connect() loops in WaitNamedPipe() with no overall deadline. If the server's
# pipe is stuck, a real /quit process hangs forever. An installer that used
# ExecWait would then hang behind it and its force-kill would never run.
#
# Simulate both halves with a stub named WeaselServer.exe that sleeps forever
# whether started with no arguments (the "server") or with /quit (the stuck
# client). The installer uses Exec fire-and-forget, so the helper still gets
# its 10s graceful window, force-kills by image path, and finishes.
Write-Output '--- Phase 5: unresponsive /quit client ---'
$cscPath = Join-Path $env:WINDIR 'Microsoft.NET\Framework64\v4.0.30319\csc.exe'
if (-not (Test-Path -LiteralPath $cscPath)) {
  throw ('Cannot find C# compiler at ' + $cscPath + '; needed to build the hanging /quit stub.')
}
$stubSource = Join-Path ([IO.Path]::GetTempPath()) ('weasel-quit-stub-' + $PID + '.cs')
$stubPath = Join-Path ([IO.Path]::GetTempPath()) ('weasel-quit-stub-' + $PID + '.exe')
@'
using System;
using System.Threading;
public class HangingWeaselServer {
  public static void Main(string[] args) { Thread.Sleep(Timeout.Infinite); }
}
'@ | Set-Content -LiteralPath $stubSource -Encoding ASCII
& $cscPath -nologo -target:exe -out:$stubPath $stubSource | Out-Null
if (-not (Test-Path -LiteralPath $stubPath)) {
  throw 'Failed to compile the hanging /quit stub.'
}

$realServerPath = Join-Path $installRoot 'WeaselServer.exe'
$backupPath = Join-Path ([IO.Path]::GetTempPath()) ('weasel-server-real-' + $PID + '.exe')
Copy-Item -LiteralPath $realServerPath -Destination $backupPath -Force
try {
  Stop-WeaselServers -Root $installRoot
  Copy-Item -LiteralPath $stubPath -Destination $realServerPath -Force
  $stubServer = Start-Process -FilePath $realServerPath -PassThru
  Start-Sleep -Seconds 1
  if ($stubServer.HasExited) {
    throw 'The hanging /quit stub exited unexpectedly; the test fixture is invalid.'
  }
  Write-Output ('Hanging server stub started: pid ' + $stubServer.Id)

  # 45s: generous over the expected ~13s, far below an unbounded ExecWait.
  # If the installer ever waits on the /quit process, this times out and fails.
  Invoke-Setup $Installer '/S' -TimeoutMs 45000

  if (-not $stubServer.HasExited) {
    throw ('The hanging server stub (pid ' + $stubServer.Id + ') survived the installer; force-kill never ran.')
  }
  Write-Output 'Hanging /quit stub was force-killed by the installer.'
  $afterHang = Get-BinaryState $installRoot
  Compare-BinaryState -Expected $expected -Actual $afterHang -Context 'Reinstall after unresponsive /quit'
} finally {
  Stop-WeaselServers -Root $installRoot
  Copy-Item -LiteralPath $backupPath -Destination $realServerPath -Force
  Remove-Item -LiteralPath $stubSource, $stubPath, $backupPath -Force -ErrorAction SilentlyContinue
}

# --- 6. Old-version residue: shipped DLL residue is replaced, obsolete files ---
# ---    are removed ----------------------------------------------------------
# The x64 package ships weasel.dll + weaselx64.dll but never weaselx86.dll,
# so a file of that name models residue from an older x86+x64 package. The
# upgrade deletes "$R1\*.*" after stopping the server, so residue must be
# gone; the shipped weaselx64.dll (the DLL every host process loads) must be
# replaced even though only the server files were exercised before.
Write-Output '--- Phase 6: old-version residue ---'
Stop-WeaselServers -Root $installRoot
$obsoleteResidue = Join-Path $installRoot 'weaselx86.dll'
Copy-Item -LiteralPath $staleSource -Destination $obsoleteResidue -Force
Copy-Item -LiteralPath $staleSource -Destination (Join-Path $installRoot 'weaselx64.dll') -Force

Invoke-Setup $Installer '/S'
$afterResidue = Get-BinaryState $installRoot
Compare-BinaryState -Expected $expected -Actual $afterResidue -Context 'Upgrade over x64-DLL residue'
if (Test-Path -LiteralPath $obsoleteResidue) {
  throw 'The obsolete residue file weaselx86.dll was not cleaned by the upgrade.'
}
Write-Output 'Obsolete residue file removed by the upgrade.'

# --- 7. An interrupted install is recoverable ----------------------------------
# Simulate a setup that died mid-copy: two critical binaries missing and the
# uninstall registry key gone. The next install must fully restore the binary
# set and write the version back.
Write-Output '--- Phase 7: interrupted install recovery ---'
Stop-WeaselServers -Root $installRoot
Remove-Item -LiteralPath (Join-Path $installRoot 'WeaselServer.exe'),
  (Join-Path $installRoot 'rime.dll') -Force
if (Test-Path -LiteralPath $uninstallKey) {
  Remove-Item -LiteralPath $uninstallKey -Recurse -Force
}

Invoke-Setup $Installer '/S'
$afterInterrupt = Get-BinaryState $installRoot
Compare-BinaryState -Expected $expected -Actual $afterInterrupt -Context 'Reinstall after simulated interruption'
if (-not (Get-DisplayVersion)) {
  throw 'A recovered install wrote no DisplayVersion.'
}
Write-Output 'Interrupted-install state fully recovered.'

# --- 9. Uninstall while the server is running -----------------------------------
# The uninstaller runs the same StopWeaselServer machinery (un. copy) before
# deleting anything, so a running server must be stopped and the install
# must not survive as a half-removed state.
Write-Output '--- Phase 9: uninstall with a running server ---'
Stop-WeaselServers -Root $installRoot
Start-Process -FilePath $serverPath | Out-Null
$unPids = @()
$deadline = (Get-Date).AddSeconds(30)
while ((Get-Date) -lt $deadline -and $unPids.Count -eq 0) {
  Start-Sleep -Seconds 1
  $unPids = @(Get-Process -Name 'WeaselServer' -ErrorAction SilentlyContinue |
      Where-Object { $_.Path -ieq $serverPath } |
      ForEach-Object { $_.Id })
}
if ($unPids.Count -eq 0) {
  throw 'Could not start WeaselServer for the uninstall test.'
}
Write-Output ('Running server before uninstall: ' + ($unPids -join ','))

$uninstaller = Join-Path $installRoot 'uninstall.exe'
Invoke-Setup $uninstaller '/S'
# A silent NSIS uninstaller copies itself to %TEMP% and re-executes, so the
# first process can exit while the real uninstall is still running. The
# registry key disappearing is the completion signal; poll for it instead of
# trusting the exit of the first process.
$unDeadline = (Get-Date).AddSeconds(60)
while ((Get-Date) -lt $unDeadline -and (Test-Path -LiteralPath $uninstallKey)) {
  Start-Sleep -Seconds 1
}
foreach ($unPid in $unPids) {
  if (Get-Process -Id $unPid -ErrorAction SilentlyContinue) {
    throw ('The uninstaller left the server running (pid ' + $unPid + ').')
  }
}
if (Test-Path -LiteralPath $uninstallKey) {
  throw 'The uninstall registry key survived the uninstall.'
}
if (Test-Path -LiteralPath $serverPath) {
  throw 'A critical binary survived the uninstall.'
}
if (Test-Path -LiteralPath $installRoot) {
  throw ('The install directory survived the uninstall: ' + $installRoot)
}
Write-Output 'Uninstall stopped the server and removed the installation.'

Write-Output 'Half-install protection verified: stale files replaced, locked files abort, running server stopped, hung /quit force-killed, residue cleaned, interrupted installs recover, uninstall handles a running server.'