# runas_cplw.ps1 -- run an exe as another local user via CreateProcessWithLogonW
# with EXPLICIT inherited stdout/stderr handles.
#
# Why this exists: Start-Process -Credential and schtasks both produced no
# observable child output on the GitHub runner. Calling CreateProcessWithLogonW
# ourselves lets us open the transcript file and pass its handle via
# STARTF_USESTDHANDLES, so the child's stdout/stderr land in a known file
# regardless of console/window-station quirks. Per MS docs this API needs no
# SeTcbPrivilege (only "Log On Locally", granted to all users on workstations).
#
# Emits: RUNAS_EXIT / RUNAS_DONE.
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$User,
    [Parameter(Mandatory = $true)][string]$Password,
    [Parameter(Mandatory = $true)][string]$Exe,
    [string]$Arguments = "",
    [Parameter(Mandatory = $true)][string]$WorkDir,
    [Parameter(Mandatory = $true)][string]$OutFile,
    [int]$TimeoutSec = 240
)
$ErrorActionPreference = 'Stop'

# pwsh -File passes a parameter value beginning with '-' as a new parameter, so
# callers pass the child command line via this env var instead of -Arguments.
if (-not $Arguments -and $env:RUNAS_CHILD_ARGS) {
    $Arguments = $env:RUNAS_CHILD_ARGS
}

Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;

public static class Cplw {
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    public struct STARTUPINFO {
        public int cb;
        public string lpReserved;
        public string lpDesktop;
        public string lpTitle;
        public int dwX, dwY, dwXSize, dwYSize, dwXCountChars, dwYCountChars;
        public int dwFillAttribute, dwFlags;
        public short wShowWindow, cbReserved2;
        public IntPtr lpReserved2, hStdInput, hStdOutput, hStdError;
    }
    [StructLayout(LayoutKind.Sequential)]
    public struct PROCESS_INFORMATION {
        public IntPtr hProcess, hThread;
        public int dwProcessId, dwThreadId;
    }
    [DllImport("advapi32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    public static extern bool CreateProcessWithLogonW(
        string user, string domain, string password, int logonFlags,
        string applicationName, string commandLine, int creationFlags,
        IntPtr environment, string currentDirectory,
        ref STARTUPINFO si, out PROCESS_INFORMATION pi);
    [DllImport("advapi32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    public static extern bool LogonUserW(string user, string domain, string password,
        int logonType, int logonProvider, out IntPtr token);
    [DllImport("advapi32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    public static extern bool CreateProcessWithTokenW(IntPtr token, int logonFlags,
        string applicationName, string commandLine, int creationFlags,
        IntPtr environment, string currentDirectory,
        ref STARTUPINFO si, out PROCESS_INFORMATION pi);
    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern uint WaitForSingleObject(IntPtr h, uint ms);
    [DllImport("kernel32.dll", SetLastError = true)]
    public static extern bool GetExitCodeProcess(IntPtr h, out int code);
    [DllImport("kernel32.dll")]
    public static extern bool CloseHandle(IntPtr h);
}
'@

$outDir = Split-Path -Parent $OutFile
if (-not (Test-Path $outDir)) { New-Item -ItemType Directory -Path $outDir | Out-Null }
Remove-Item $OutFile -ErrorAction SilentlyContinue

# No handle inheritance: the child re-opens its own stdout via --out (freopen),
# which proved far more reliable than STARTF_USESTDHANDLES under another token.
Remove-Item $OutFile -ErrorAction SilentlyContinue

$si = New-Object Cplw+STARTUPINFO
$si.cb = [System.Runtime.InteropServices.Marshal]::SizeOf($si)
$si.dwFlags = 0
$si.hStdOutput = [IntPtr]::Zero
$si.hStdError = [IntPtr]::Zero
$si.hStdInput = [IntPtr]::Zero

$cmdLine = '"' + $Exe + '"'
if ($Arguments -and $Arguments.Trim().Length -gt 0) { $cmdLine += ' ' + $Arguments }

$pi = New-Object Cplw+PROCESS_INFORMATION
$userOnly = $User
$domain = $env:COMPUTERNAME
# CreateProcessWithLogonW kept returning ERROR_PATH_NOT_FOUND (win32=3) for a
# freshly-created local user on this runner. The documented fallback is
# LogonUser + CreateProcessWithTokenW (assumes SeImpersonatePrivilege, which an
# elevated admin runner holds). No profile load is required.
$token = [IntPtr]::Zero
$errL = 0
$launched = $false
# 2 = LOGON32_LOGON_INTERACTIVE, 0 = LOGON32_PROVIDER_DEFAULT
$okLogon = [Cplw]::LogonUserW($userOnly, $domain, $Password, 2, 0, [ref]$token)
$err = 0
if ($okLogon) {
    $ok = [Cplw]::CreateProcessWithTokenW($token, 0, $null, $cmdLine, 0x08000000,
        [IntPtr]::Zero, $WorkDir, [ref]$si, [ref]$pi)
    $err = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
    [Cplw]::CloseHandle($token) | Out-Null
    if ($ok) {
        $launched = $true
        Write-Host "RUNAS_PID=$($pi.dwProcessId)"
        $wait = [Cplw]::WaitForSingleObject($pi.hProcess, [uint32]($TimeoutSec * 1000))
    }
} else {
    $errL = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
    $err = $errL
}
if (-not $launched) {
    # Fallback: Start-Process -Credential (CreateProcessWithLogonW under the
    # hood). The child self-redirects stdout via --out, so only the exit code is
    # needed here.
    Write-Host "RUNAS_FALLBACK=start-process win32=$err logonuser=$errL"
    $cred = New-Object System.Management.Automation.PSCredential($User,
        (ConvertTo-SecureString $Password -AsPlainText -Force))
    $child = Start-Process -FilePath $Exe -ArgumentList $Arguments `
        -WorkingDirectory $WorkDir -Credential $cred -WindowStyle Hidden -PassThru
    if (-not $child) {
        Write-Host "RUNAS_EXIT=9001`nRUNAS_DONE"
        throw "all launch mechanisms failed (win32=$err; LogonUser=$errL)"
    }
    Write-Host "RUNAS_PID=$($child.Id)"
    $wait = [Cplw]::WaitForSingleObject($child.Handle, [uint32]($TimeoutSec * 1000))
    $pi.hProcess = $child.Handle
}
$exitCode = -1
if ($wait -eq 0x102) {
    # WAIT_TIMEOUT
    Write-Host "RUNAS_EXIT=9002`nRUNAS_DONE"
    [Cplw]::CloseHandle($pi.hThread) | Out-Null
    [Cplw]::CloseHandle($pi.hProcess) | Out-Null
    exit 9002
}
[Cplw]::GetExitCodeProcess($pi.hProcess, [ref]$exitCode) | Out-Null
[Cplw]::CloseHandle($pi.hThread) | Out-Null
[Cplw]::CloseHandle($pi.hProcess) | Out-Null
Write-Host "RUNAS_EXIT=$exitCode"
Write-Host "RUNAS_DONE"
exit $exitCode