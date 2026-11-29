# t9_31_play.ps1 -- play one Chinese utterance from the PC speakers (SAPI) to drive the
# device's KWS/ASR. The device has no AEC, so speaker -> mic works like a real person.
#
#   powershell -File t9_31_play.ps1 -Text "..." [-Gap 800] [-Volume 100]
#
# ASCII-only source on purpose: PowerShell 5.1 reads a BOM-less file as ANSI and would
# mangle the Chinese literals. The wake word is therefore built from code points.
param(
    [Parameter(Mandatory=$true)][string]$Text,
    [int]$Gap = 800,
    [int]$Volume = 100
)
$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Speech

# "tiān māo jīng líng"
$wake = [string]([char]0x5929) + [char]0x732B + [char]0x7CBE + [char]0x7075
$cmd = $Text
if ($Text.Length -gt $wake.Length -and $Text.StartsWith($wake)) {
    $cmd = $Text.Substring($wake.Length)
    $cmd = $cmd.TrimStart([char]0xFF0C, [char]0x3001, [char]0x2C, ' ')
}
if ($cmd.Length -eq 0) { $cmd = $Text }

$syn = New-Object System.Speech.Synthesis.SpeechSynthesizer
$syn.SelectVoice("Microsoft Huihui Desktop")
$syn.Volume = $Volume
$syn.Rate = -1

$w = Join-Path $env:TEMP "tg_wake.wav"
$c = Join-Path $env:TEMP "tg_cmd.wav"
$syn.SetOutputToWaveFile($w); $syn.Speak($wake)
if ($cmd -ne $wake) { $syn.SetOutputToWaveFile($c); $syn.Speak($cmd) }
$syn.Dispose()

$p1 = New-Object Media.SoundPlayer $w
$p1.PlaySync()
if ($cmd -ne $wake) {
    Start-Sleep -Milliseconds $Gap
    $p2 = New-Object Media.SoundPlayer $c
    $p2.PlaySync()
}
Write-Host ("played: cmd_bytes={0} gap={1}ms vol={2}" -f $cmd.Length, $Gap, $Volume)
