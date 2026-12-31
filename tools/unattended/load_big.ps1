param([string]$headset = 'quest', [switch]$latest)
# Start the game with the simulated headset at the LARGE window (tools\window.ps1 quest,
# 2272 x 2112) and load Manual Save 8 (Mount Ainos): what run.ps1 does at the small window, with
# the clicks and the save list's pictures (manual8_big.png, time8_big.png) for this size. Leaves
# the game running, loaded and in front. The window lines of the game's settings file are NOT
# put back by this script: run tools\window.ps1 rift (or quest) afterwards, with the game closed.
# -latest: "Continue" on the title screen instead (the most recent save, wherever that is; no
#   check of the place). Nothing is saved by these runs, but the game may write an autosave of its own.
$s = Split-Path -Parent $MyInvocation.MyCommand.Path
$drv = Join-Path $s 'drive.ps1'
$d = 'C:\Program Files (x86)\Steam\steamapps\common\Assassins Creed Odyssey'
$log = Join-Path $d 'vrframework.log'
function Place {
    $m = Get-Content $log -Tail 80 | Select-String -Pattern "camera's place in the game's world: ([-0-9., ]+);" | Select-Object -Last 1
    if ($m) { $m.Matches[0].Groups[1].Value } else { '' }
}
if (Get-Process ACOdyssey -ErrorAction SilentlyContinue) { 'game already running: stopping it'; Get-Process ACOdyssey | Stop-Process -Force -Confirm:$false; Start-Sleep -Seconds 5 }
# The mod's "picture as large as the headset asks for" (VR_NativePicture) is switched off for
# this run: the clicks and the save list's pictures here are for a window of a known size. What
# it was is put back when the run ends (native_picture.ps1 restore; the callers of a script that
# leaves the game running do that).
& (Join-Path $s 'native_picture.ps1') off | Out-Null
& (Join-Path (Split-Path -Parent $s) 'window.ps1') quest | Out-Null
Set-Content -Path (Join-Path $d 'vr_rig_mode.txt') -Value $(if ($headset -eq 'rift') { 'on rift' } else { 'on' }) -Encoding ascii
Start-Process 'steam://rungameid/812140'
for ($i = 0; $i -lt 40; $i++) { Start-Sleep -Seconds 2; $p = Get-Process ACOdyssey -ErrorAction SilentlyContinue | Where-Object { $_.MainWindowHandle -ne 0 }; if ($p) { break } }
if (-not $p) { Set-Content -Path (Join-Path $d 'vr_rig_mode.txt') -Value 'off' -Encoding ascii; 'the game did not start'; exit 1 }
Start-Sleep -Seconds 40
Set-Content -Path (Join-Path $d 'vr_rig_mode.txt') -Value 'off' -Encoding ascii
& $drv focus | Out-Null
& $drv key space 80 2 | Out-Null; Start-Sleep -Seconds 9
& $drv key space 80 2 | Out-Null; Start-Sleep -Seconds 11
& $drv key space 80 1 | Out-Null; Start-Sleep -Seconds 14
& $drv key space 80 1 | Out-Null; Start-Sleep -Seconds 22      # (the title screen comes later at this size)
if ($latest) {
    & $drv click 370 627 | Out-Null                              # "Continue"
    $place = ''
    for ($i = 0; $i -lt 40; $i++) { Start-Sleep -Seconds 4; $place = Place; if ($place -ne '' -and $place -ne '0.0, 0.0, 0.0') { break } }
    "loaded the latest save after $(($i + 1) * 4) s; the camera: $place"
    Start-Sleep -Seconds 8
    & $drv focus | Out-Null
    exit 0
}
& $drv click 392 905 | Out-Null; Start-Sleep -Seconds 7        # "Load Game"
$row = 0
for ($try = 0; $try -lt 2 -and -not $row; $try++) {
    & $drv park 1560 2060 | Out-Null
    & $drv key up 80 40 | Out-Null
    for ($i = 0; $i -lt 60 -and -not $row; $i++) {
        Start-Sleep -Milliseconds 500
        $tm = & $drv tfind (Join-Path $s 'manual8_big.png') 975
        $tt = & $drv tfind (Join-Path $s 'time8_big.png') 1040
        if ($tm -match '^(\d+) score (\d+)$') { $ym = [int]$Matches[1]; $sm = [int]$Matches[2] } else { $sm = 99 }
        if ($tt -match '^(\d+) score (\d+)$') { $yt = [int]$Matches[1]; $st = [int]$Matches[2] } else { $st = 99 }
        if ($sm -le 6 -and $st -le 3 -and [math]::Abs(($yt - $ym) - 90) -le 4) { $row = $ym + 31 } else { & $drv key down 80 1 | Out-Null }
    }
    if (-not $row) { 'save row not found; trying again'; & $drv click 392 905 | Out-Null; Start-Sleep -Seconds 7 }
}
if (-not $row) { 'the save list could not be read: stopping here (game left running)'; exit 3 }
& $drv click 586 $row 2500 | Out-Null
$place = ''
for ($i = 0; $i -lt 30; $i++) { Start-Sleep -Seconds 4; $place = Place; if ($place -ne '' -and $place -ne '0.0, 0.0, 0.0') { break } }
"loaded after $(($i + 1) * 4) s; the camera: $place"
$xy = $place.Split(',') | ForEach-Object { [double]$_.Trim() }
if ($xy.Count -lt 2 -or [math]::Abs($xy[0] + 7205.9) -gt 1.0 -or [math]::Abs($xy[1] - 3507.2) -gt 1.0) { 'NOT the expected save or place: stopping here (game left running)'; exit 2 }
Start-Sleep -Seconds 8
& $drv focus | Out-Null
