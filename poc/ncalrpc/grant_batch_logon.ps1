# grant_batch_logon.ps1 -- grant a user the "log on as a batch job"
# (SeBatchLogonRight) privilege so schtasks /ru can launch them. This is a LOCAL,
# ephemeral, non-UAC, non-firewall change; the account (and thus the right) is
# deleted at job end. Uses advapi32 LSA policy APIs.
#
# SID is resolved via Get-LocalUser (NOT NTAccount(".\user") -- that constructor
# treats the whole string as a name and Translate() fails on a local account).
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$User
)
$ErrorActionPreference = 'Stop'

Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class LsaRights {
    [StructLayout(LayoutKind.Sequential)]
    struct LSA_UNICODE_STRING { public ushort Length; public ushort MaximumLength; public IntPtr Buffer; }

    [DllImport("advapi32.dll", SetLastError = true)]
    static extern int LsaOpenPolicy(IntPtr SystemName, ref LSA_UNICODE_STRING ObjectAttributes, int Access, out IntPtr PolicyHandle);

    [DllImport("advapi32.dll", SetLastError = true)]
    static extern int LsaAddAccountRights(IntPtr PolicyHandle, IntPtr AccountSid, LSA_UNICODE_STRING[] UserRights, int Count);

    [DllImport("advapi32.dll", SetLastError = true)]
    static extern int LsaClose(IntPtr PolicyHandle);

    static LSA_UNICODE_STRING ToUS(string s) {
        var u = new LSA_UNICODE_STRING();
        u.Length = (ushort)(s.Length * 2);
        u.MaximumLength = (ushort)(s.Length * 2 + 2);
        u.Buffer = Marshal.StringToHGlobalUni(s);
        return u;
    }

    public static int AddBatchLogon(byte[] sidBytes) {
        IntPtr hPolicy = IntPtr.Zero;
        var attr = new LSA_UNICODE_STRING();
        // POLICY_CREATE_ACCOUNT (0x00000010)
        int rc = LsaOpenPolicy(IntPtr.Zero, ref attr, 0x00000010, out hPolicy);
        if (rc != 0) return rc;
        IntPtr pSid = Marshal.AllocHGlobal(sidBytes.Length);
        try {
            Marshal.Copy(sidBytes, 0, pSid, sidBytes.Length);
            var rights = new LSA_UNICODE_STRING[] { ToUS("SeBatchLogonRight") };
            rc = LsaAddAccountRights(hPolicy, pSid, rights, 1);
        } finally {
            Marshal.FreeHGlobal(pSid);
            LsaClose(hPolicy);
        }
        return rc;
    }
}
'@

# Get-LocalUser resolves the SID reliably; NTAccount(".\name") does not.
$userObj = Get-LocalUser -Name $User -ErrorAction Stop
$sid = $userObj.SID
$sidBytes = New-Object byte[] $sid.BinaryLength
$sid.GetBinaryForm($sidBytes, 0)   # GetBinaryForm(byte[] buffer, int offset)
$rc = [LsaRights]::AddBatchLogon($sidBytes)
if ($rc -eq 0) {
    Write-Host "BATCHLOGON_GRANTED user=$User"
} else {
    # LSA returns an NTSTATUS; low word is the Win32 code. Surface but don't
    # necessarily fail: many runners already grant batch logon via policy.
    Write-Host "BATCHLOGON_WARN user=$User ntstatus=0x$($rc.ToString('X8'))"
}
