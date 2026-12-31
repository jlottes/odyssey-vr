param([string]$tag = 'run', [int]$walkW = 12000, [int]$walkA = 10000, [int]$waitAfter = 40, [switch]$fromList, [string]$rig = '', [int]$rigWait = 300, [string]$holdKey = '', [int]$holdMs = 1500, [string]$headset = 'quest', [switch]$keep, [switch]$listOnly, [int]$rowY = 0, [switch]$anyPlace, [switch]$native)
# One whole test with nobody at the PC: start the game with the simulated headset, load the
# Mount Ainos save (Manual Save 8), walk (W, then A), then either wait for the graphics card to
# stop (-waitAfter seconds) or run a test-rig script (-rig <file>, see TestRig.cpp for its
# commands) until it logs "script finished". The log is kept and the game closed.
$s = Split-Path -Parent $MyInvocation.MyCommand.Path
$drv = Join-Path $s 'drive.ps1'
$out = Join-Path $env:TEMP 'anvilvr_runs'; New-Item -ItemType Directory -Force $out | Out-Null
$d = 'C:\Program Files (x86)\Steam\steamapps\common\Assassins Creed Odyssey'
$log = Join-Path $d 'vrframework.log'
# The window: the clicks and the pictures of the save list below are for the 1904 x 1762 window
# (the Rift's size, tools\window.ps1). The game's settings file is given that size for this run
# and gets back the four window lines it had, whatever they were, when the run ends.
# -headset: whose figures the simulated headset has (quest, the default, or rift), or WxH: the
#   Quest's field of view with that picture suggested for one eye (2112x2304 is what Virtual
#   Desktop gives a Quest 3: with -native the picture is then 2624 x 2752).
# -keep: stop after the save is loaded (and the walk), leaving the game running and in front, for
#   another script to go on with (menu_loop.ps1); the window lines are put back at once (the game
#   has read them already).
# Another save than "Manual Save 8", in two calls: -listOnly stops at the save list and keeps a
#   picture of it (<tag>-list.png; the game is left running); look at the picture, then
#   -fromList -rowY <the row's place down the screen, in real pixels> -anyPlace loads that row.
# -native: the picture as large as the mod makes it for the headset (VR_NativePicture left as it
#   is, the window lines too), as in play. The clicks below, and -rowY, stay
#   written for the 1904 x 1762 window and are carried over to the window the game has (At).
$ini = Join-Path $env:USERPROFILE "Documents\Assassin's Creed Odyssey\ACOdyssey.ini"
$windowWas = @(Get-Content $ini | Select-String -Pattern '^(WindowedWidth|WindowedHeight|WindowPosX|WindowPosY)=' | ForEach-Object { $_.Line })
# (A call that goes on from the list finds the run's window lines in the settings file: the ones
# to put back are those the call that started the game kept.)
$wasFile = Join-Path $out 'window_was.txt'
if ($fromList -and (Test-Path $wasFile)) { $windowWas = @(Get-Content $wasFile) }
function Restore-Window {
    $was = @{}; foreach ($l in $windowWas) { $k, $v = $l.Split('='); $was[$k] = $v }
    $lines = Get-Content $ini | ForEach-Object { if ($_ -match '^(WindowedWidth|WindowedHeight|WindowPosX|WindowPosY)=' -and $was.ContainsKey($Matches[1])) { "$($Matches[1])=$($was[$Matches[1]])" } else { $_ } }
    Set-Content -Path $ini -Value $lines -Encoding ascii
}
function At([int]$x, [int]$y) {
    if (-not $native) { return @($x, $y) }
    $f = (& $drv focus) -join ' '
    if ($f -notmatch 'rect=(-?\d+),(-?\d+),(-?\d+),(-?\d+)') { return @($x, $y) }
    # (The window's frame: 8 at the sides and below, 31 above. The menus are in the 16:10 part in the middle.)
    $cl = [int]$Matches[1] + 8; $ct = [int]$Matches[2] + 31; $cw = [int]$Matches[3] - [int]$Matches[1] - 16; $ch = [int]$Matches[4] - [int]$Matches[2] - 39
    $fh = $cw / 1.6
    @([int][math]::Round($cl + ($x - 49) * $cw / 1904.0), [int][math]::Round($ct + ($ch - $fh) / 2 + ($y - 590) * $fh / 1190.0))
}
function Place {
    $m = Get-Content $log -Tail 80 | Select-String -Pattern "camera's place in the game's world: ([-0-9., ]+);" | Select-Object -Last 1
    if ($m) { $m.Matches[0].Groups[1].Value } else { '' }
}
if (-not $listOnly -and -not $rowY -and -not (Test-Path (Join-Path $s 'manual8.png'))) {
    'No pictures here of a save to look for in the list (manual8.png, time8.png). Use two calls: run.ps1 -listOnly, look at the picture it keeps, then run.ps1 -fromList -rowY <the row> -anyPlace. The game was not started.'; exit 4
}
if (-not $fromList) {
    if (Get-Process ACOdyssey -ErrorAction SilentlyContinue) { 'game already running: stopping it'; Get-Process ACOdyssey | Stop-Process -Force -Confirm:$false; Start-Sleep -Seconds 5 }
    # The simulated headset: the mod reads this file once, in its first frame; it is put back to
    # "off" as soon as the game is up, so a later start by hand is a normal one.
    # The mod's "picture as large as the headset asks for" (VR_NativePicture) is switched off for
    # this run: the clicks and the save list's pictures here are for a window of a known size. What
    # it was is put back when the run ends (native_picture.ps1 restore; the callers of a script that
    # leaves the game running do that).
    if (-not $native) {
        & (Join-Path $s 'native_picture.ps1') off | Out-Null
        & (Join-Path (Split-Path -Parent $s) 'window.ps1') rift | Out-Null
    }
    Set-Content -Path (Join-Path $d 'vr_rig_mode.txt') -Value $(if ($headset -eq 'rift') { 'on rift' } elseif ($headset -match '^(\d+)x(\d+)$') { "on $($Matches[1]) $($Matches[2])" } else { 'on' }) -Encoding ascii
    Start-Process 'steam://rungameid/812140'
    for ($i = 0; $i -lt 40; $i++) { Start-Sleep -Seconds 2; $p = Get-Process ACOdyssey -ErrorAction SilentlyContinue | Where-Object { $_.MainWindowHandle -ne 0 }; if ($p) { break } }
    if (-not $p) { Set-Content -Path (Join-Path $d 'vr_rig_mode.txt') -Value 'off' -Encoding ascii; Restore-Window; 'the game did not start'; exit 1 }
    Start-Sleep -Seconds 40
    Set-Content -Path (Join-Path $d 'vr_rig_mode.txt') -Value 'off' -Encoding ascii
    & $drv focus | Out-Null
    & $drv key space 80 2 | Out-Null; Start-Sleep -Seconds 9
    & $drv key space 80 2 | Out-Null; Start-Sleep -Seconds 11
    & $drv key space 80 1 | Out-Null; Start-Sleep -Seconds 20
    $at = At 336 1032; & $drv click $at[0] $at[1] | Out-Null; Start-Sleep -Seconds 6
    if ($listOnly) {
        Set-Content -Path $wasFile -Value $windowWas -Encoding ascii
        $at = At 1314 1818; & $drv park $at[0] $at[1] | Out-Null
        & $drv key up 80 40 | Out-Null; Start-Sleep -Milliseconds 800
        & $drv focus
        & $drv win (Join-Path $out "$tag-list.png")
        'at the save list (game left running; afterwards: -fromList, and native_picture.ps1 restore when the game is closed)'; exit 0
    }
}
# The save list: "Manual Save 8" (Mount Ainos, 4h 16m 28s). Its place in the list changes as the author
# plays (newer saves come above it), so with the mouse out of the way the list is gone through
# from the top, a row at a time, until a row shows both that label (manual8.png) and that play
# time (time8.png, 77 pixels below the label's middle). The label alone also fits "Manual Save 7"
# or "9", the time alone other times; together only this save.
& $drv focus | Out-Null
$row = $rowY
for ($try = 0; $try -lt 2 -and -not $row; $try++) {
    & $drv park 1314 1818 | Out-Null
    & $drv key up 80 40 | Out-Null
    for ($i = 0; $i -lt 60 -and -not $row; $i++) {
        Start-Sleep -Milliseconds 500
        $tm = & $drv tfind (Join-Path $s 'manual8.png') 812
        $tt = & $drv tfind (Join-Path $s 'time8.png') 850
        if ($tm -match '^(\d+) score (\d+)$') { $ym = [int]$Matches[1]; $sm = [int]$Matches[2] } else { $sm = 99 }
        if ($tt -match '^(\d+) score (\d+)$') { $yt = [int]$Matches[1]; $st = [int]$Matches[2] } else { $st = 99 }
        if ($sm -le 8 -and $st -le 2 -and [math]::Abs(($yt - $ym) - 77) -le 4 -and $ym -gt 800 -and $ym -lt 1480) { $row = $ym } else { & $drv key down 80 1 | Out-Null }
    }
    if (-not $row) { "save row not found; trying again"; & $drv click 336 1032 | Out-Null; Start-Sleep -Seconds 6 }
}
if (-not $row) { & $drv win (Join-Path $out "$tag-list.png") | Out-Null; 'the save list could not be read: stopping here (game left running; its window lines are put back when it is closed: tools\window.ps1)'; exit 3 }
$at = At 568 $row; & $drv click $at[0] $at[1] 2500 | Out-Null
$place = ''
for ($i = 0; $i -lt 30; $i++) { Start-Sleep -Seconds 4; $place = Place; if ($place -ne '' -and $place -ne '0.0, 0.0, 0.0') { break } }
"loaded after $(($i + 1) * 4) s; the camera: $place"
# (The place is the eye's, so it is a few centimetres off the save's -7205.9, 3507.2 depending on the eye.)
$xy = $place.Split(',') | ForEach-Object { [double]$_.Trim() }
if (-not $anyPlace -and ($xy.Count -lt 2 -or [math]::Abs($xy[0] + 7205.9) -gt 1.0 -or [math]::Abs($xy[1] - 3507.2) -gt 1.0)) { 'NOT the expected save or place: stopping here (game left running)'; exit 2 }
Start-Sleep -Seconds 6
& $drv focus | Out-Null
if ($walkW -gt 0) { & $drv key w $walkW 1 | Out-Null }
if ($walkA -gt 0) { & $drv key a $walkA 1 | Out-Null }
# A key held once after the walk (-holdKey t: the torch is taken out by holding T).
if ($holdKey -ne '') { Start-Sleep -Seconds 1; & $drv key $holdKey $holdMs 1 | Out-Null; Start-Sleep -Seconds 2 }
if ($keep) { Restore-Window; 'left running (afterwards: native_picture.ps1 restore)'; exit 0 }
if ($rig -ne '') {
    # A test-rig script: the mod runs it when the "go" file changes.
    Copy-Item $rig (Join-Path $d 'vr_rig.txt') -Force
    Set-Content -Path (Join-Path $d 'vr_rig_go.txt') -Value "go-$([DateTime]::Now.Ticks)" -Encoding ascii
    $done = $false
    for ($i = 0; $i -lt $rigWait; $i++) {
        if (-not (Get-Process ACOdyssey -ErrorAction SilentlyContinue)) { break }
        if (Select-String -Path $log -Pattern '\[Rig\] script finished' -Quiet) { $done = $true; break }
        Start-Sleep -Seconds 1
    }
    "the rig script finished: $done; the camera: $(Place)"
} else {
    $stopped = $false
    for ($i = 0; $i -lt $waitAfter; $i++) {
        if (-not (Get-Process ACOdyssey -ErrorAction SilentlyContinue)) { break }
        if (Get-Content $log -Tail 300 | Select-String -Pattern 'FIND: the graphics card has been busy|STUCK: no present' -Quiet) { $stopped = $true; break }
        Start-Sleep -Seconds 1
    }
    "the card stopped: $stopped; the camera: $(Place)"
    if ($stopped) { Start-Sleep -Seconds 14 }
}
& $drv win (Join-Path $out "$tag-end.png") | Out-Null
Copy-Item $log (Join-Path $out "$tag.log") -Force
Get-Process ACOdyssey -ErrorAction SilentlyContinue | Stop-Process -Force -Confirm:$false
Start-Sleep -Seconds 2
Restore-Window
& (Join-Path $s 'native_picture.ps1') restore | Out-Null
"log kept as $(Join-Path $out "$tag.log")"
