# build.ps1 -- authoritative build for the ncalrpc PoC (MIDL -> cl -> link).
#
# Why an explicit script instead of a .vcxproj Midl rule: it prints every
# midl/cl/link invocation and its exit code, so a CI red is immediately
# diagnosable. It reuses the SAME toolchain as ci.yml (VS2022 v143 + Windows SDK
# 10.0.19041) via the Developer environment, not MSBuild's implicit MIDL wiring.
#
# Usage (from an x64 Native Tools / Developer PowerShell):
#   pwsh -File poc/ncalrpc/build.ps1 [-OutDir poc/ncalrpc/build]
#
# Requires midl.exe, cl.exe, link.exe on PATH (MSVC + Windows SDK).
[CmdletBinding()]
param(
    [string]$OutDir = "build",
    [string]$WinVer = "0x0603"   # Windows 8.1 = real Weasel floor (see README)
)
$ErrorActionPreference = 'Stop'
$here = (Resolve-Path (Split-Path -Parent $MyInvocation.MyCommand.Path)).Path

function Step($name, $exe, $argv) {
    Write-Host "==> [$name] $exe $($argv -join ' ')" -ForegroundColor Cyan
    & $exe @argv
    if ($LASTEXITCODE -ne 0) { throw "STEP $name failed with exit code $LASTEXITCODE" }
    Write-Host "    OK [$name]" -ForegroundColor Green
}

if (-not (Test-Path $OutDir)) { New-Item -ItemType Directory -Path $OutDir -Force | Out-Null }
$OutAbs = (Resolve-Path $OutDir).Path
if (-not $OutAbs.EndsWith('\')) { $OutAbs += '\' }

foreach ($t in 'midl.exe','cl.exe','link.exe') {
    if (-not (Get-Command $t -ErrorAction SilentlyContinue)) {
        throw "$t not found on PATH; run from an x64 Developer PowerShell"
    }
}

# --- 1. MIDL: typed stubs (client + server), NDR64 via /target NT62 ---------
Step "midl-v1" "midl.exe" @(
    "/nologo", "/target", "NT62", "/notlb",
    "/acf", (Join-Path $here "WeaselRpcPoc.acf"),
    "/out", $OutAbs, (Join-Path $here "WeaselRpcPoc.idl")
)
Step "midl-v2" "midl.exe" @(
    "/nologo", "/target", "NT62", "/notlb", "/out", $OutAbs,
    (Join-Path $here "WeaselRpcPocV2.idl")
)

$inc = @("/I$here", "/I$OutAbs")
$defs = @("/DUNICODE", "/D_UNICODE", "/D_WIN32_WINNT=$WinVer", "/DWIN32")
$cBase = @("/nologo", "/c", "/EHsc", "/MT", "/W3", "/utf-8", "/O2") + $inc + $defs
# MIDL-generated C needs relaxed warnings (MIDL headers trip /W3 on C4100 etc.)
$cGen = @("/nologo", "/c", "/MT", "/W1", "/utf-8", "/O2", "/wd4100", "/wd4189",
          "/wd4267", "/wd4244") + $inc + $defs

function CompileGen($name, $src) {
    Step $name "cl.exe" ($cGen + @("/Fo$OutAbs", $src))
}
function CompileCpp($name, $src) {
    Step $name "cl.exe" ($cBase + @("/Fo$OutAbs", $src))
}

# --- 2. MIDL-generated stubs (compiled as C) --------------------------------
CompileGen "cl-stub-client"   (Join-Path $OutAbs "WeaselRpcPoc_c.c")
CompileGen "cl-stub-server"   (Join-Path $OutAbs "WeaselRpcPoc_s.c")
CompileGen "cl-stub-v2-server" (Join-Path $OutAbs "WeaselRpcPocV2_s.c")

# --- 3. our translation units ------------------------------------------------
CompileCpp "cl-client-lib" (Join-Path $here "client_lib.cpp")
CompileCpp "cl-server"     (Join-Path $here "server_poc.cpp")
CompileCpp "cl-client"     (Join-Path $here "client_poc.cpp")
CompileCpp "cl-tests"      (Join-Path $here "tests_poc.cpp")

$stubC   = Join-Path $OutAbs "WeaselRpcPoc_c.obj"
$stubS   = Join-Path $OutAbs "WeaselRpcPoc_s.obj"
$stubV2  = Join-Path $OutAbs "WeaselRpcPocV2_s.obj"
$cliLib  = Join-Path $OutAbs "client_lib.obj"
$serverO = Join-Path $OutAbs "server_poc.obj"
$clientO = Join-Path $OutAbs "client_poc.obj"
$testsO  = Join-Path $OutAbs "tests_poc.obj"

$rpcLibs = @("rpcrt4.lib", "advapi32.lib", "shell32.lib", "user32.lib",
             "ole32.lib", "uuid.lib")
$ldBase = @("/nologo", "/SUBSYSTEM:CONSOLE", "/MACHINE:X64")

Step "link-server" "link.exe" ($ldBase + @("/OUT:${OutAbs}server_poc.exe",
    $serverO, $stubS, $stubV2) + $rpcLibs)
Step "link-client" "link.exe" ($ldBase + @("/OUT:${OutAbs}client_poc.exe",
    $clientO, $cliLib, $stubC) + $rpcLibs)
Step "link-tests"  "link.exe" ($ldBase + @("/OUT:${OutAbs}tests_poc.exe",
    $testsO, $cliLib, $stubC) + $rpcLibs)

Write-Host "`nBUILD OK: server_poc.exe, client_poc.exe, tests_poc.exe in $OutAbs" -ForegroundColor Green
