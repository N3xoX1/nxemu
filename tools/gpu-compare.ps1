# Replays every GPU capture of a corpus with two video modules and compares the frames.
# See docs/gpu-capture.md.
#
#   .\tools\gpu-compare.ps1 -A <nxemu-video.dll> -B <nxemu-video.dll> [-Corpus dir] [-Out dir]
#
# -A is the reference build, -B the build under test. Each module is copied under -Out first,
# so the build folders can change while the script runs. Exit code 0 when every capture
# matches within the tolerance, 1 otherwise.
#
# <capture>.noise next to a capture lists frame numbers known to differ between two replays of
# the same build (one per line, # starts a comment). Those frames are reported, not failed.
param(
    [Parameter(Mandatory = $true)][string]$A,
    [Parameter(Mandatory = $true)][string]$B,
    [string]$Corpus = 'D:\nxcapture\corpus',
    [string]$Out = '',
    [string]$Replayer = 'D:\nxcapture\nxgpureplay.exe',
    [int]$PixelTolerance = 8,
    [int]$MaxPixels = 64,
    [string]$Filter = '*'
)
$ErrorActionPreference = 'Stop'
$drive = (Get-Item $Corpus).PSDrive
if ($drive.Free -lt 4GB) { throw "only $([int]($drive.Free / 1MB)) MiB free on $($drive.Name): (frames need up to ~1 GB per capture)" }
if ($Out -eq '') { $Out = Join-Path $Corpus ('compare-' + (Get-Date -Format 'yyyyMMdd-HHmmss')) }
New-Item -ItemType Directory -Force $Out | Out-Null
$dllA = Join-Path $Out 'video-A.dll'
$dllB = Join-Path $Out 'video-B.dll'
Copy-Item $A $dllA -Force
Copy-Item $B $dllB -Force

$captures = @(Get-ChildItem $Corpus -Filter "$Filter.nxgcap" | Sort-Object Name)
if ($captures.Count -eq 0) { throw "no capture in $Corpus" }
$failed = @()
foreach ($capture in $captures) {
    $name = $capture.BaseName
    $result = [ordered]@{ capture = $name }
    $replayFailed = $false
    foreach ($side in 'A', 'B') {
        $dir = Join-Path $Out "$name\$side"
        if (Test-Path -LiteralPath $dir) { throw "replay output already exists: $dir" }
        $dll = if ($side -eq 'A') { $dllA } else { $dllB }
        $line = & $Replayer $capture.FullName --out $dir --video $dll --hidden 2>&1 | Out-String
        $result[$side] = $line.Trim()
        if ($LASTEXITCODE -ne 0) {
            $result[$side] += " (exit $LASTEXITCODE)"
            $replayFailed = $true
        }
    }
    "== $name"
    "  A: $($result['A'])"
    "  B: $($result['B'])"
    if ($replayFailed) {
        $failed += $name
        continue
    }
    $compare = & $Replayer --compare (Join-Path $Out "$name\A") (Join-Path $Out "$name\B") `
        --report (Join-Path $Out "$name\diff") --pixel-tolerance $PixelTolerance --max-pixels $MaxPixels 2>&1 | Out-String
    $code = $LASTEXITCODE
    if ($code -eq 3) {
        $noiseFile = [System.IO.Path]::ChangeExtension($capture.FullName, '.noise')
        $noise = @()
        if (Test-Path $noiseFile) {
            $noise = @(Get-Content $noiseFile | ForEach-Object { ($_ -split '#')[0].Trim() } |
                Where-Object { $_ -ne '' } | ForEach-Object { [int]$_ })
        }
        $over = @([regex]::Matches($compare, 'frame (\d+): \d+ pixels over') |
            ForEach-Object { [int]$_.Groups[1].Value })
        $missing = $compare -match '[1-9]\d* missing|no comparable images'
        if ($noise.Count -gt 0 -and $over.Count -gt 0 -and -not $missing -and
            @($over | Where-Object { $noise -notcontains $_ }).Count -eq 0) {
            $compare += "known noise only (frames $($over -join ', ') listed in $([System.IO.Path]::GetFileName($noiseFile)))"
            $code = 0
        }
    }
    ($compare.Trim() -split "`r?`n") | ForEach-Object { "  $_" }
    if ($code -ne 0) {
        $failed += $name
    } else {
        # Frames are 3.6 MB each: keep them only for captures to look at
        foreach ($side in 'A', 'B') { Remove-Item (Join-Path $Out "$name\$side\frame_*.tga") -ErrorAction SilentlyContinue }
    }
}
""
if ($failed.Count -eq 0) {
    "PASS: $($captures.Count) captures match (results in $Out)"
    exit 0
}
"FAIL: $($failed -join ', ') (diff images in $Out\<capture>\diff)"
exit 1
