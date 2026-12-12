# ps1parsecheck.ps1 -- parse-validate each PoC PowerShell file with the pwsh
# language parser (no execution). Reports errors per file. $ErrorActionPreference
# per AGENTS.md; explicit UTF-8 not needed here (files are ASCII-ish ps1, parser
# reads bytes itself).
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string[]]$Files
)
$ErrorActionPreference = 'Stop'
$bad = 0
foreach ($f in $Files) {
    $tokens = $null
    $errors = $null
    [System.Management.Automation.Language.Parser]::ParseFile(
        (Resolve-Path $f).Path, [ref]$tokens, [ref]$errors) | Out-Null
    if ($errors.Count -gt 0) {
        Write-Host "PARSE FAIL $f"
        foreach ($e in $errors) { Write-Host ("  " + $e.Extent.StartLineNumber + ": " + $e.Message) }
        $bad++
    } else {
        Write-Host "PARSE OK $f"
    }
}
exit $bad
