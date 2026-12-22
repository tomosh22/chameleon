<#
.SYNOPSIS
  Starts the packaged cml_ui.exe on a real desktop, lets it start its own broker, connects a program, reloads, and takes screenshots.

.DESCRIPTION
  -App is the smoke_app.exe that smoke.ps1 built, -Source its source folder. The screenshots are for people to look at; what is
  checked here: the window appears and answers, the UI started a broker, the program registers, a reload works, nothing has crashed.
  Prints  CML-UI <what>=ok ; a failure prints CML-UI FAIL and exits 1.
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$Root,
    [Parameter(Mandatory = $true)][string]$App,
    [Parameter(Mandatory = $true)][string]$Source,
    [Parameter(Mandatory = $true)][string]$Shots
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 3.0
New-Item -ItemType Directory -Force -Path $Shots | Out-Null
$Shots = (Resolve-Path $Shots).Path
$ui = $null; $program = $null  # not $app: names ignore case, and that is the parameter -App
function Stop-All {
    foreach ($p in @($script:program, $script:ui)) { if ($p -and -not $p.HasExited) { $p.Kill(); $p.WaitForExit() } }
    Get-Process -Name cml_broker -ErrorAction SilentlyContinue | Where-Object { $_.Path -and $_.Path.StartsWith($Root, [StringComparison]::OrdinalIgnoreCase) } | ForEach-Object { try { $_.Kill() } catch { } }
}
function Fail([string]$what) { Write-Host "CML-UI FAIL $what"; try { Save-Shot 'failure' } catch { Write-Host "  (no screenshot: $($_.Exception.Message))" }; Stop-All; exit 1 }
function Note([string]$what) { Write-Host "CML-UI $what=ok" }

Add-Type -AssemblyName System.Drawing
Add-Type @'
using System;
using System.Runtime.InteropServices;
public static class CmlUiWindow {
    [StructLayout(LayoutKind.Sequential)] public struct Rect { public int Left, Top, Right, Bottom; }
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern IntPtr FindWindowW(string cls, string title);
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr w, out Rect r);
    [DllImport("dwmapi.dll")] public static extern int DwmGetWindowAttribute(IntPtr w, uint attribute, out Rect r, uint size);
    [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr w);
    [DllImport("user32.dll")] public static extern bool MoveWindow(IntPtr w, int x, int y, int width, int height, bool repaint);
    [DllImport("user32.dll")] public static extern IntPtr SendMessageTimeoutW(IntPtr w, uint m, IntPtr a, IntPtr b, uint flags, uint ms, out IntPtr result);
}
'@
function Save-Shot([string]$name) {
    $r = New-Object CmlUiWindow+Rect
    if (-not [CmlUiWindow]::GetWindowRect($script:window, [ref]$r)) { throw 'no window' }
    # The rectangle above has invisible borders, through which the desktop shows; DWMWA_EXTENDED_FRAME_BOUNDS (9) is what one sees.
    $seen = New-Object CmlUiWindow+Rect
    if ([CmlUiWindow]::DwmGetWindowAttribute($script:window, 9, [ref]$seen, 16) -eq 0 -and $seen.Right -gt $seen.Left) { $r = $seen }
    $bitmap = New-Object System.Drawing.Bitmap(($r.Right - $r.Left), ($r.Bottom - $r.Top))
    $g = [System.Drawing.Graphics]::FromImage($bitmap)
    try { $g.CopyFromScreen($r.Left, $r.Top, 0, 0, $bitmap.Size) } finally { $g.Dispose() }
    $bitmap.Save((Join-Path $Shots "$name.png"), [System.Drawing.Imaging.ImageFormat]::Png)
    # Every pixel the same means that nothing was drawn.
    $colours = New-Object 'System.Collections.Generic.HashSet[int]'
    for ($y = 40; $y -lt $bitmap.Height - 10; $y += 7) { for ($x = 10; $x -lt $bitmap.Width - 10; $x += 7) { [void]$colours.Add($bitmap.GetPixel($x, $y).ToArgb()) } }
    $bitmap.Dispose()
    Write-Host "CML-UI shot=$name colours=$($colours.Count)"
    return $colours.Count
}
function Control([string]$command) {
    $text = (& (Join-Path $Root 'scripts\cml-reload.ps1') -Command $command -TimeoutMs 120000 6>&1 | Out-String)
    return @{ Exit = $LASTEXITCODE; Text = $text }
}

$script:window = [IntPtr]::Zero
$ui = Start-Process -FilePath (Join-Path $Root 'bin\cml_ui.exe') -PassThru -ArgumentList @('--settings', (Join-Path $Shots 'ui.json'))
for ($i = 0; $i -lt 100 -and $script:window -eq [IntPtr]::Zero; $i++) {
    if ($ui.HasExited) { Fail "cml_ui exited with code $($ui.ExitCode)" }
    $script:window = [CmlUiWindow]::FindWindowW('ChameleonUiWindow', [NullString]::Value)
    Start-Sleep -Milliseconds 200
}
if ($script:window -eq [IntPtr]::Zero) { Fail 'no Chameleon window after 20 s' }
[void][CmlUiWindow]::MoveWindow($script:window, 0, 0, 1020, 720, $true)
[void][CmlUiWindow]::SetForegroundWindow($script:window)
Note 'window'

$status = @{ Exit = 2; Text = '' }
for ($i = 0; $i -lt 40 -and $status.Exit -ne 0; $i++) { $status = Control 'status'; if ($status.Exit -ne 0) { Start-Sleep -Milliseconds 500 } }
if ($status.Exit -ne 0) { Fail "the UI started no broker: $($status.Text)" }
Note 'broker-started-by-ui'

$out = Join-Path $Shots 'app.out'
$program = Start-Process -FilePath $App -PassThru -WindowStyle Hidden -WorkingDirectory (Split-Path $App) -RedirectStandardOutput $out -ArgumentList @('--agent-dir', (Join-Path $Root 'bin'), '--seconds', '300')
for ($i = 0; $i -lt 100 -and -not ((Test-Path $out) -and (Select-String -Path $out -Pattern 'SMOKE enabled=1' -Quiet)); $i++) { Start-Sleep -Milliseconds 300 }
if ($program.HasExited) { Fail "the program exited with code $($program.ExitCode)" }
$wait = Control 'wait'
if ($wait.Exit -ne 0) { Fail "wait: $($wait.Text)" }
$logic = Join-Path $Source 'logic.cpp'
$text = Get-Content -Raw $logic
if ($text -notmatch 'return \d+;') { Fail 'logic.cpp has nothing to edit' }
Set-Content -NoNewline -Path $logic -Value ($text -replace 'return \d+;', 'return 42;')
$reload = Control 'reload'
if ($reload.Exit -ne 0) { Fail "reload: $($reload.Text)" }
Start-Sleep -Seconds 3
if (-not (Select-String -Path $out -Pattern 'SMOKE tick=\d+ value=42' -Quiet)) { Fail 'the program does not print the new value' }
Note 'reload'

$answer = [IntPtr]::Zero
if ([CmlUiWindow]::SendMessageTimeoutW($script:window, 0, [IntPtr]::Zero, [IntPtr]::Zero, 2, 5000, [ref]$answer) -eq [IntPtr]::Zero) { Fail 'the window does not answer' }
[void][CmlUiWindow]::SetForegroundWindow($script:window)
Start-Sleep -Milliseconds 500
if ((Save-Shot 'after-reload') -lt 8) { Fail 'the window is blank' }
if ($ui.HasExited) { Fail "cml_ui exited with code $($ui.ExitCode)" }
Note 'drawn'
Stop-All
Write-Host 'CML-UI RESULT=PASS'
exit 0
