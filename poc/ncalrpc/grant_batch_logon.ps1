# grant_batch_logon.ps1 -- grant a user the "log on as a batch job"
# (SeBatchLogonRight) privilege so schtasks /ru can launch them. This is a LOCAL,
# ephemeral, non-UAC, non-firewall change; the account (and thus the right) is
# deleted at job end. Uses advapi32 LSA policy APIs.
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
    static extern int LsaOpenRegion(IntPtr Name, string Policy, int Access, out IntPtr Handle);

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

    public static int AddBatchLogon(IntPtr psid) {
        IntPtr hPolicy = IntPtr.Zero;
        var attr = new LSA_UNICODE_STRING();
        // POLICY_CREATE_ACCOUNT (0x00000010)
        int rc = LsaOpenPolicy(IntPtr.Zero, ref attr, 0x00000010, out hPolicy);
        if (rc != 0) return rc;
        var rights = new LSA_UNICODE_STRING[] { ToUS("SeBatchLogonRight") };
        rc = LsaAddAccountRights(hPolicy, psid, rights, 1);
        LsaClose(hPolicy);
        return rc;
    }
}
'@

$acct = New-Object System.Security.Principal.NTAccount(".\$User")
$sid = $acct.Translate([System.Security.Principal.SecurityIdentifier])
$psid = [IntPtr]::Zero
try {
    $byteSid = $sid.GetBinaryForm()
    $psid = [Runtime.InteropServices.Marshal]::AllocHGlobal($byteSid.Length)
    [Runtime.InteropServices.Marshal]::Copy($byteSid, 0, $psid, $byteSid.Length)
    $rc = [LsaRights]::AddBatchLogon($psid)
    # LSA returns an NTSTATUS; low word is a Win32 code. 0 = success.
    if ($rc -eq 0) {
        Write-Host "BATCHLOGON_GRANTED user=$User"
    } else {
        Write-Host "BATCHLOGON_WARN user=$User ntstatus=0x$($rc.ToString('X8'))"
    }
} finally {
    if ($psid -ne [IntPtr]::Zero) { [Runtime.InteropServices.Marshal]::FreeHGlobal($psid) }
}
