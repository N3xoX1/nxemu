# Train the PGO profiles of an instrumented (NXEMU_PGO=GENERATE) Release build, once per game.
#
# Usage:
#   ./src/script/pgo_train.ps1 -Game <game file> [-Seconds 900] [-Weight 1]
#       [-NxemuDir bin/x64/Release] [-ProfileDir build/windows-x64-ninja/pgo]
#       [-Keys "90:65,105:65"] [-Inputs <recorded inputs>] [-UserDir <folder>]
#
# -Seconds 0 waits until nxemu is closed, for a game played by hand.
# -Keys presses keys in the nxemu window: "seconds:virtual key[:hold ms]".
# -Inputs plays inputs that were recorded with --record-inputs, then stops; -Seconds is the longest
# time it may take (docs/input-movies.md).
# -UserDir is a user data folder to start from. The run gets a copy, so that every one has the same saves.
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$Game,
    [ValidateRange(0, 86400)][int]$Seconds = 900,
    [ValidateRange(1, 1000)][int]$Weight = 1,
    [string]$NxemuDir = '',
    [string]$ProfileDir = '',
    [string[]]$Modules = @('nxemu-cpu', 'nxemu-video', 'nxemu-os'),
    [string]$Keys = '',
    [string]$Inputs = '',
    [string]$UserDir = ''
)
$ErrorActionPreference = 'Stop'

$repo = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
if (-not $NxemuDir) { $NxemuDir = Join-Path $repo 'bin/x64/Release' }
if (-not $ProfileDir) { $ProfileDir = Join-Path $repo 'build/windows-x64-ninja/pgo' }
$NxemuDir = (Resolve-Path -LiteralPath $NxemuDir).Path
$ProfileDir = (Resolve-Path -LiteralPath $ProfileDir).Path
$exe = Join-Path $NxemuDir 'nxemu.exe'
if (-not (Test-Path -LiteralPath $exe -PathType Leaf)) { throw "nxemu.exe not found in $NxemuDir" }
if (-not (Test-Path -LiteralPath $Game -PathType Leaf)) { throw "Game not found: $Game" }
if ($Inputs) {
    if ($Keys) { throw '-Keys and -Inputs cannot be used together.' }
    if (-not (Test-Path -LiteralPath $Inputs -PathType Leaf)) { throw "Recorded inputs not found: $Inputs" }
    $Inputs = (Resolve-Path -LiteralPath $Inputs).Path
}
if ($UserDir -and -not (Test-Path -LiteralPath $UserDir -PathType Container)) { throw "User data folder not found: $UserDir" }
foreach ($module in $Modules) {
    if (-not (Test-Path -LiteralPath (Join-Path $ProfileDir "$module.pgd") -PathType Leaf)) {
        throw "No $module.pgd in $ProfileDir. Build with -DNXEMU_PGO=GENERATE first."
    }
}
# Never touch an nxemu the user is running.
if (Get-Process -Name nxemu -ErrorAction SilentlyContinue) { throw 'nxemu is already running; close it first.' }

# pgosweep, pgomgr and the pgort140.dll runtime of the instrumented modules.
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio/Installer/vswhere.exe'
$vs = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if ($LASTEXITCODE -ne 0 -or -not $vs) { throw 'Visual Studio C++ tools were not found.' }
$toolsVersion = (Get-Content (Join-Path $vs 'VC/Auxiliary/Build/Microsoft.VCToolsVersion.default.txt') -Raw).Trim()
$tools = Join-Path $vs "VC/Tools/MSVC/$toolsVersion/bin/Hostx64/x64"
$pgosweep = Join-Path $tools 'pgosweep.exe'
$pgomgr = Join-Path $tools 'pgomgr.exe'
foreach ($tool in $pgosweep, $pgomgr, (Join-Path $tools 'pgort140.dll')) {
    if (-not (Test-Path $tool -PathType Leaf)) { throw "PGO tool not found: $tool" }
}

Add-Type @'
using System; using System.Runtime.InteropServices;
public static class NxemuPgoInput {
  [DllImport("user32.dll")] static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] static extern bool ShowWindow(IntPtr h, int c);
  [DllImport("user32.dll")] static extern bool BringWindowToTop(IntPtr h);
  [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
  [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr h, IntPtr pid);
  [DllImport("kernel32.dll")] static extern uint GetCurrentThreadId();
  [DllImport("user32.dll")] static extern bool AttachThreadInput(uint a, uint b, bool attach);
  [DllImport("user32.dll")] static extern void keybd_event(byte vk, byte scan, uint flags, UIntPtr extra);
  [DllImport("user32.dll")] static extern uint MapVirtualKey(uint code, uint type);
  public static bool Focus(IntPtr h) {
    IntPtr fg = GetForegroundWindow();
    if (fg == h) return true;
    uint me = GetCurrentThreadId(), fgThread = GetWindowThreadProcessId(fg, IntPtr.Zero), target = GetWindowThreadProcessId(h, IntPtr.Zero);
    AttachThreadInput(me, fgThread, true); AttachThreadInput(target, fgThread, true);
    keybd_event(0x12, 0, 0, UIntPtr.Zero); keybd_event(0x12, 0, 2, UIntPtr.Zero);
    ShowWindow(h, 9); BringWindowToTop(h); SetForegroundWindow(h);
    AttachThreadInput(target, fgThread, false); AttachThreadInput(me, fgThread, false);
    return GetForegroundWindow() == h;
  }
  public static void Press(byte vk, int holdMs) {
    byte scan = (byte)MapVirtualKey(vk, 0);
    keybd_event(vk, scan, 0, UIntPtr.Zero);
    System.Threading.Thread.Sleep(holdMs);
    keybd_event(vk, scan, 2, UIntPtr.Zero);
  }
}
'@

$events = @()
foreach ($key in ($Keys -split ',' | Where-Object { $_ })) {
    $fields = $key -split ':'
    $events += [pscustomobject]@{ Time = [double]$fields[0]; Vk = [byte]$fields[1]; Hold = $(if ($fields.Count -gt 2) { [int]$fields[2] } else { 120 }); Done = $false }
}

# The counters of this run go to their own folder, merged at the end.
# Game names have brackets, which PowerShell paths read as wildcards.
$runName = [IO.Path]::GetFileNameWithoutExtension($Game) -replace '[^A-Za-z0-9_.-]+', '_'
$run = Join-Path $ProfileDir ("runs/{0}-{1:yyyyMMdd-HHmmss}" -f $runName, (Get-Date))
New-Item -ItemType Directory -Force -Path $run | Out-Null
$arguments = @()
if ($Inputs) { $arguments += @('--replay-inputs', ('"{0}"' -f $Inputs), '--stop-after-replay', '--exit-on-stop', '--exit-on-error') }
if ($UserDir) {
    $userCopy = Join-Path $run 'user'
    Copy-Item -LiteralPath $UserDir -Destination $userCopy -Recurse
    $arguments += @('--user-dir', ('"{0}"' -f $userCopy))
}
$arguments += @('--', ('"{0}"' -f $Game))
$oldPath = $env:PATH
$oldProfilePath = $env:VCPROFILE_PATH
$env:PATH = "$tools;$env:PATH"
$env:VCPROFILE_PATH = $run
try {
    $process = Start-Process -FilePath $exe -WorkingDirectory $NxemuDir -ArgumentList $arguments -PassThru
    $null = $process.Handle # without it, the exit code is lost
} finally {
    $env:PATH = $oldPath
    $env:VCPROFILE_PATH = $oldProfilePath
}
if ($Seconds -gt 0) {
    Write-Host "Training on $Game for $Seconds s (pid $($process.Id))"
} else {
    Write-Host "Training on $Game until nxemu is closed (pid $($process.Id))"
}

$clock = [Diagnostics.Stopwatch]::StartNew()
while (($Seconds -eq 0 -or $clock.Elapsed.TotalSeconds -lt $Seconds) -and -not $process.HasExited) {
    foreach ($event in $events) {
        if ($event.Done -or $clock.Elapsed.TotalSeconds -lt $event.Time) { continue }
        $event.Done = $true
        $process.Refresh()
        $window = $process.MainWindowHandle
        if ($window -ne [IntPtr]::Zero -and [NxemuPgoInput]::Focus($window)) {
            Start-Sleep -Milliseconds 200
            [NxemuPgoInput]::Press($event.Vk, $event.Hold)
        } else {
            Write-Warning ("{0:F0} s: key {1} skipped, the nxemu window is not in front" -f $clock.Elapsed.TotalSeconds, $event.Vk)
        }
    }
    Start-Sleep -Milliseconds 200
}
if ($process.HasExited -and $Inputs) {
    # Another part of the game would train the wrong code.
    if ($process.ExitCode -ne 0) { throw "The replay of $Inputs failed with code $($process.ExitCode). Its counters are in $run, not merged." }
    Write-Host "Replay finished after $([int]$clock.Elapsed.TotalSeconds) s"
} elseif ($process.HasExited -and $Seconds -eq 0) {
    # The counters were written when nxemu unloaded the modules.
    Write-Host "nxemu closed after $([int]$clock.Elapsed.TotalSeconds) s"
} elseif ($process.HasExited) {
    Write-Warning "nxemu exited after $([int]$clock.Elapsed.TotalSeconds) s with code $($process.ExitCode)"
} else {
    # Write the counters now: a forced stop would lose them. Those of a part of a replay are not used.
    $tooLate = [bool]$Inputs
    foreach ($module in $Modules | Where-Object { -not $tooLate }) {
        $dll = $process.Modules | Where-Object { $_.ModuleName -eq "$module.dll" }
        if (-not $dll) { Write-Warning "nxemu has not loaded $module.dll"; continue }
        & $pgosweep $dll.FileName (Join-Path $run "$module!sweep.pgc") | Out-Host
        if ($LASTEXITCODE -ne 0) { Write-Warning "pgosweep failed for $module ($LASTEXITCODE)" }
    }
    $process.CloseMainWindow() | Out-Null
    if (-not $process.WaitForExit(60000)) {
        Write-Warning 'nxemu did not close within 60 s; stopping it'
        Stop-Process -Id $process.Id -Force
        $process.WaitForExit(10000) | Out-Null
    }
}

if ($UserDir) { Remove-Item -LiteralPath $userCopy -Recurse -Force }
if ($tooLate) { throw "The replay of $Inputs was not over after $Seconds s. Its counters are not merged: give it more time with -Seconds." }

$merged = 0
foreach ($module in $Modules) {
    $pgd = Join-Path $ProfileDir "$module.pgd"
    $counts = @(Get-ChildItem -Path $run -Filter "$module!*.pgc")
    if ($counts.Count -eq 0) {
        Write-Warning "No counters for $module"
        continue
    }
    foreach ($count in $counts) {
        & $pgomgr "/merge:$Weight" $count.FullName $pgd | Out-Host
        if ($LASTEXITCODE -ne 0) { throw "pgomgr could not merge $($count.Name) into $pgd ($LASTEXITCODE)" }
        $merged++
    }
}
if ($merged -eq 0) { throw "No counters were collected in $run" }
Write-Host "Merged $merged counter files into $ProfileDir with weight $Weight"
