# run_t9_38_focus_resume.ps1 -- host unit test for the T9-38 auto-resume policy.
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File run_t9_38_focus_resume.ps1 `
#              [-LogFile ..\..\evidence\t9-38_02_host_unit_test.log]
#
# Compiles the SAME FocusResume.java that ships inside the ARM APK together with its test and
# runs it on the desktop JVM (no Android jar, no device). ASCII-only source on purpose: PowerShell
# 5.1 reads a BOM-less file as ANSI and would mangle non-ASCII text.
param(
    [string]$Jdk = "C:\Program Files\Java\jdk-21",
    [string]$LogFile = ""
)
$ErrorActionPreference = "Stop"
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$ui = Split-Path -Parent $here
$src = Join-Path $ui "src\com\tgz02\voice\FocusResume.java"
$tst = Join-Path $here "T9_38_FocusResumeTest.java"
if (-not (Test-Path $src)) { throw "missing $src" }
if (-not (Test-Path $tst)) { throw "missing $tst" }
if ($LogFile -eq "") { $LogFile = Join-Path (Split-Path -Parent (Split-Path -Parent $ui)) "evidence\t9-38_02_host_unit_test.log" }

$javac = Join-Path $Jdk "bin\javac.exe"
$java = Join-Path $Jdk "bin\java.exe"
foreach ($p in @($javac, $java)) { if (-not (Test-Path $p)) { throw "missing $p" } }

$out = Join-Path $env:TEMP ("t938_jvm_" + [guid]::NewGuid().ToString("N"))
New-Item -ItemType Directory -Force $out | Out-Null

$lines = New-Object System.Collections.Generic.List[string]
$lines.Add("# T9-38 host unit test -- FocusResume (the class shipped in the APK)")
$lines.Add("# src: $src")
$lines.Add("# javac: $javac")

$cb = & $javac -encoding UTF-8 -d $out $src $tst 2>&1 | Out-String
$lines.Add("== javac ==")
$lines.Add($cb.TrimEnd())
if ($LASTEXITCODE -ne 0) {
    $lines | Out-File -FilePath $LogFile -Encoding utf8
    throw "javac failed"
}

$rb = & $java -cp $out com.tgz02.voice.T9_38_FocusResumeTest 2>&1 | Out-String
$rc = $LASTEXITCODE
$lines.Add("== java ==")
$lines.Add($rb.TrimEnd())
$lines.Add("exit: $rc")
$lines | Out-File -FilePath $LogFile -Encoding utf8
Write-Host $rb
Write-Host ("log: " + $LogFile)
if ($rc -ne 0) { throw "unit test FAILED (exit $rc)" }
