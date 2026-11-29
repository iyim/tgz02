# run_t9_40_llm_intent_test.ps1 -- host unit test for the T9-40 LLM intent front stage.
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File run_t9_40_llm_intent_test.ps1
#
# Compiles llm_intent.c + the registry it validates against (the same sources that go into
# the ARM32 worker) with TDM-GCC and runs the assertions on the desktop. ASCII-only source:
# PowerShell 5.1 reads a BOM-less file as ANSI and would mangle non-ASCII text.
param(
    [string]$Gcc = "C:\TDM-GCC-64\bin\gcc.exe",
    [string]$LogFile = ""
)
$ErrorActionPreference = "Stop"
$here = Split-Path -Parent $MyInvocation.MyCommand.Path          # android\tests
$root = Split-Path -Parent $here                                  # android
if ($LogFile -eq "") {
    $LogFile = Join-Path (Split-Path -Parent $root) "evidence\t9-40_host_unit_test.log"
}
if (-not (Test-Path $Gcc)) { throw "missing $Gcc" }

$exe = Join-Path $env:TEMP "t940_llm_intent_test.exe"
$src = @(
    "tests\t9_40_llm_intent_unit_test.c",
    "llm_intent.c", "skill_registry.c", "intent_route.c", "echo_filter.c",
    "skill_dispatch.c", "worker_util.c"
) | ForEach-Object { Join-Path $root $_ }

$lines = New-Object System.Collections.Generic.List[string]
$lines.Add("# T9-40 host unit test -- llm_intent (the same code the ARM worker links)")
$lines.Add("# gcc: $Gcc")

$cb = & $Gcc -O2 -Wall -Wextra -std=gnu99 -I $root @src -o $exe 2>&1 | Out-String
$lines.Add("== gcc ==")
$lines.Add($cb.TrimEnd())
if ($LASTEXITCODE -ne 0) { $lines | Out-File -FilePath $LogFile -Encoding utf8; throw "gcc failed" }

$rb = & $exe 2>&1 | Out-String
$rc = $LASTEXITCODE
$lines.Add("== run ==")
$lines.Add($rb.TrimEnd())
$lines.Add("exit: $rc")
$lines | Out-File -FilePath $LogFile -Encoding utf8
Write-Host ($rb.TrimEnd())
Write-Host ("log: " + $LogFile)
if ($rc -ne 0) { throw "unit test FAILED (exit $rc)" }
