<#
.SYNOPSIS
    Dumps Wwise (AK::*) PE exports from EliteDangerous64.exe and diffs them against
    docs/wwise_exports_baseline.txt to detect SDK/ABI changes after game updates for EDMP.

.EXAMPLE
    .\scripts\dump_wwise_exports.ps1 -GameDir "F:\Program Files (x86)\Steam\steamapps\common\Elite Dangerous\Products\elite-dangerous-odyssey-64" -UpdateBaseline
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string]$GameDir,

    [string]$BaselinePath = (Join-Path $PSScriptRoot "..\docs\wwise_exports_baseline.txt"),

    [switch]$UpdateBaseline
)

$ErrorActionPreference = "Stop"

$exePath = Join-Path $GameDir "EliteDangerous64.exe"
if (-not (Test-Path $exePath)) {
    throw "EliteDangerous64.exe not found at: $exePath"
}

$dumpbin = Get-Command dumpbin.exe -ErrorAction SilentlyContinue
if (-not $dumpbin) {
    throw "dumpbin.exe not found in PATH. Run this script from VS 2022 Developer PowerShell (Launch-VsDevShell.ps1 -Arch amd64)."
}

Write-Host "Inspecting exports of $exePath ..." -ForegroundColor Cyan
$raw = & $dumpbin.Source /exports $exePath

# Extract only mangled symbol names (strip ordinal/hint/RVA so diffs ignore RVA shifts!)
$symbols = New-Object System.Collections.Generic.List[string]
foreach ($line in $raw) {
    if ($line -match '^\s+\d+\s+[0-9A-Fa-f]+\s+[0-9A-Fa-f]+\s+(\S+)$') {
        $name = $Matches[1]
        if ($name -match 'AK@@|AudioInput|Wwise') {
            $symbols.Add($name)
        }
    }
}

$sorted = $symbols | Sort-Object -Unique
Write-Host ("Found {0} unique Wwise exports." -f $sorted.Count) -ForegroundColor Green

# Verify critical exports required by EDMP
$required = @(
    "?RegisterPlugin@SoundEngine@AK@@",
    "?PlaySourcePlugin@SoundEngine@AK@@",
    "?StopSourcePlugin@SoundEngine@AK@@",
    "?LoadBankMemoryCopy@SoundEngine@AK@@",
    "?PostEvent@SoundEngine@AK@@",
    "?GetIDFromString@SoundEngine@AK@@",
    "?SetRTPCValue@SoundEngine@AK@@",
    "?SetState@SoundEngine@AK@@"
)

$missingRequired = @()
foreach ($req in $required) {
    if (-not ($sorted | Where-Object { $_.StartsWith($req) })) {
        $missingRequired += $req
    }
}
if ($missingRequired.Count -gt 0) {
    Write-Warning ("Missing critical Wwise exports: " + ($missingRequired -join ", "))
}

if ($UpdateBaseline) {
    $parent = Split-Path -Parent $BaselinePath
    if (-not (Test-Path $parent)) { New-Item -ItemType Directory -Path $parent | Out-Null }
    $sorted | Set-Content -Path $BaselinePath -Encoding UTF8
    Write-Host "Updated baseline at: $BaselinePath" -ForegroundColor Yellow
    exit 0
}

if (-not (Test-Path $BaselinePath)) {
    Write-Warning "No baseline file found at $BaselinePath. Re-run with -UpdateBaseline to create one."
    exit 0
}

$baseline = Get-Content -Path $BaselinePath -Encoding UTF8 | Where-Object { $_ -ne "" }
$diff = Compare-Object -ReferenceObject $baseline -DifferenceObject $sorted

if (-not $diff) {
    Write-Host "PASS: All Wwise export signatures match baseline (0 changes)." -ForegroundColor Green
    exit 0
}

Write-Host "DIFF DETECTED vs baseline ($BaselinePath):" -ForegroundColor Red
foreach ($entry in $diff) {
    $prefix = if ($entry.SideIndicator -eq "=>") { "[+] ADDED  " } else { "[-] REMOVED" }
    Write-Host "  $prefix $($entry.InputObject)"
}
exit 1
