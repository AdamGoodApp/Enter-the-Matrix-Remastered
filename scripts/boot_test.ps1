# Self-test boot: windowed, muted, timed. Screenshots the game window, then stops only the process it started.
# Usage: powershell -File boot_test.ps1 [-Seconds 45] [-Shots 3] [-Tag name]
param([int]$Seconds = 45, [int]$Shots = 3, [string]$Tag = "boot", [switch]$F3, [int]$Width = 1280, [int]$Height = 720, [switch]$Borderless, [int[]]$F2At = @())  # -F3: capture + stacks (stalls seconds)
if (Get-Process EnterTheMatrix -ErrorAction SilentlyContinue) { throw 'EnterTheMatrix is already running (the player?); not starting a test.' }
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$bin = Join-Path $root "game\out\build\release"
$out = Join-Path $root ("research\runs\" + (Get-Date -Format "yyyyMMdd_HHmmss") + "_" + $Tag)
New-Item -ItemType Directory -Force $out | Out-Null

# test settings: windowed 1280x720 (the real settings file is put back afterwards)
$settings = Join-Path $bin "settings.toml"
$backup = "$settings.user_bak"
if (Test-Path $backup) { "a previous test was cut short: keeping its backup of the user settings" } elseif (Test-Path $settings) { Copy-Item $settings $backup -Force }  # never overwrite the real settings with test ones
Set-Content -Encoding utf8 $settings ("display_mode = `"" + $(if ($Borderless) { "borderless" } else { "windowed" }) + "`"`nwidth = $Width`nheight = $Height`n")

Add-Type -AssemblyName System.Drawing
Add-Type @"
using System; using System.Runtime.InteropServices;
public static class W { [DllImport("user32.dll")] public static extern bool IsIconic(IntPtr h); [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int c);
 [StructLayout(LayoutKind.Sequential)] public struct R { public int L, T, Ri, B; }
 [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out R r);
 [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
 [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
 [DllImport("user32.dll")] public static extern bool PostMessage(IntPtr h, uint m, IntPtr w, IntPtr l); }
"@
[W]::SetProcessDPIAware() | Out-Null

$env:ETM_NO_LAUNCHER = "1"  # straight into the game
$env:XBE_MUTE = "1"
$env:XBE_BACKGROUND = "1"  # LOCAL (ETM): window opens behind everything, never activated (the user may be playing something full screen)
$env:XBE_PERF = "1"
$env:XBE_VERBOSE = "1"
$env:XBE_CAPTURE_DIR = (Join-Path $out "captures")  # F3 frame captures (the renderer's own picture) go here
$p = Start-Process -FilePath (Join-Path $bin "EnterTheMatrix.exe") -WorkingDirectory $bin -PassThru
$start = Get-Date
$interval = [math]::Max(1, [int]($Seconds / [math]::Max(1, $Shots)))
$done = 0
for ($i = 1; $i -le $Shots; $i++) {
    Start-Sleep -Seconds $interval
    if ($p.HasExited) { break }
    $p.Refresh()
    $h = $p.MainWindowHandle
    if ($h -eq [IntPtr]::Zero) { continue }
    if ([W]::IsIconic($h)) { "window was minimised, restoring"; [W]::ShowWindow($h, 4) | Out-Null; Start-Sleep -Milliseconds 700 }  # 4 = no activate
    $r = New-Object W+R
    [W]::GetWindowRect($h, [ref]$r) | Out-Null
    $w = $r.Ri - $r.L; $hh = $r.B - $r.T
    if ($w -le 0 -or $hh -le 0) { continue }
    $bmp = New-Object System.Drawing.Bitmap $w, $hh
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $hdc = $g.GetHdc(); [W]::PrintWindow($h, $hdc, 2) | Out-Null; $g.ReleaseHdc($hdc)  # window contents only, even if covered
    $bmp.Save((Join-Path $out ("shot{0}_{1}s.png" -f $i, [int]((Get-Date) - $start).TotalSeconds)))
    $g.Dispose(); $bmp.Dispose()
    if ($F2At.Count -and $done -lt $F2At.Count -and ((Get-Date) - $start).TotalSeconds -ge $F2At[$done]) {
        [W]::PostMessage($h, 0x100, [IntPtr]0x71, [IntPtr]0) | Out-Null; [W]::PostMessage($h, 0x101, [IntPtr]0x71, [IntPtr]0) | Out-Null; $done++  # F2
    }
    if ($F3) {
        [W]::PostMessage($h, 0x100, [IntPtr]0x72, [IntPtr]0) | Out-Null  # WM_KEYDOWN F3: frame capture + guest thread stacks
        [W]::PostMessage($h, 0x101, [IntPtr]0x72, [IntPtr]0) | Out-Null
    }
}
$exited = $p.HasExited
if (-not $exited) {
    $p.CloseMainWindow() | Out-Null  # a normal close writes the buffered log
    if (-not $p.WaitForExit(5000)) { Stop-Process -Id $p.Id -Force }
}
Start-Sleep -Milliseconds 500
if (Test-Path $backup) { Move-Item $backup $settings -Force } else { Remove-Item $settings -Force }
Get-ChildItem (Join-Path $bin "logs") -Filter "etm*.log" | Sort-Object LastWriteTime | Select-Object -Last 1 | Copy-Item -Destination $out
Get-ChildItem (Join-Path $bin "CrashDumps") -ErrorAction SilentlyContinue | Where-Object { $_.LastWriteTime -gt $start } | Copy-Item -Destination $out
"exited by itself: $exited (code $(if ($exited) { $p.ExitCode } else { 'n/a' }))"
"run folder: $out"
Get-ChildItem $out | Select-Object Name, Length | Format-Table -AutoSize | Out-String
