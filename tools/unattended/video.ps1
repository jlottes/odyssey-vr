param([string]$tag = 'video', [int]$walkMax = 60, [int]$watch = 45, [string]$rig = '')
# For a video the game splices in (3 Dec 2026): with the game running and a save loaded just before
# one (run.ps1 -listOnly, then run.ps1 -fromList -rowY <y> -anyPlace -walkW 0 -walkA 0 -keep),
# holds W until the log shows the video (the game works out a new UI rectangle, or the mod's
# "cameras in the last frame" record changes), then lets go, starts a test-rig script (-rig; the
# default records the drawing steps of two frames and saves each eye's picture) and keeps a picture
# of the window every few seconds for -watch seconds. The log is kept and the game closed.
#   %TEMP%\anvilvr_runs\<tag>.log, <tag>-w<seconds>.png; vr_capture\video_L.bmp, video_R.bmp,
#   frame_steps_<n>.txt
$s = Split-Path -Parent $MyInvocation.MyCommand.Path
$drv = Join-Path $s 'drive.ps1'
$out = Join-Path $env:TEMP 'anvilvr_runs'; New-Item -ItemType Directory -Force $out | Out-Null
$d = 'C:\Program Files (x86)\Steam\steamapps\common\Assassins Creed Odyssey'
$log = Join-Path $d 'vrframework.log'
if (-not (Get-Process ACOdyssey -ErrorAction SilentlyContinue)) { 'the game is not running'; exit 1 }
function Place {
    $m = Get-Content $log -Tail 80 | Select-String -Pattern "camera's place in the game's world: ([-0-9., ]+);" | Select-Object -Last 1
    if ($m) { $m.Matches[0].Groups[1].Value } else { '' }
}
function Marks { @(Select-String -Path $log -Pattern '\[ACOdyssey\] (UI viewport \(call|cameras in the last frame|the game''s main camera|the game''s drawing:)').Count }
if ($rig -eq '') {
    $rig = Join-Path $out 'video.rig'
    Set-Content -Path $rig -Encoding ascii -Value @('log video: seen from outside', 'steps', 'wait 12', 'twin 0', 'wait 3', 'shot video_L', 'twin 1', 'wait 3', 'shot video_R', 'twin 0', 'wait 3', 'log video: done')
}
Copy-Item $rig (Join-Path $d 'vr_rig.txt') -Force
& $drv focus
"before the walk: the camera $(Place)"
$marks = Marks
$seen = $false
$t0 = Get-Date
[Drv]::Key(0x11, $false, $false)   # W down
try {
    while (((Get-Date) - $t0).TotalSeconds -lt $walkMax) {
        Start-Sleep -Milliseconds 250
        if ((Marks) -ne $marks) { $seen = $true; break }
    }
} finally {
    [Drv]::Key(0x11, $true, $false)  # W up
}
$walked = ((Get-Date) - $t0).TotalSeconds
"walked {0:N1} s; the log changed: {1}; the camera {2}" -f $walked, $seen, (Place)
Set-Content -Path (Join-Path $d 'vr_rig_go.txt') -Value "go-$([DateTime]::Now.Ticks)" -Encoding ascii
$t1 = Get-Date
$next = 0
while (((Get-Date) - $t1).TotalSeconds -lt $watch) {
    $at = [int]((Get-Date) - $t1).TotalSeconds
    if ($at -ge $next) {
        & $drv win (Join-Path $out ("{0}-w{1:D2}.png" -f $tag, $at)) | Out-Null
        $next = $at + $(if ($at -lt 12) { 3 } else { 8 })
    }
    Start-Sleep -Milliseconds 300
    if (-not (Get-Process ACOdyssey -ErrorAction SilentlyContinue)) { break }
}
"after {0} s: the camera {1}" -f $watch, (Place)
Copy-Item $log (Join-Path $out "$tag.log") -Force
Get-Process ACOdyssey -ErrorAction SilentlyContinue | Stop-Process -Force -Confirm:$false
Start-Sleep -Seconds 2
# The window lines the run changed (run.ps1 keeps them), and the picture size setting.
$ini = Join-Path $env:USERPROFILE "Documents\Assassin's Creed Odyssey\ACOdyssey.ini"
$wasFile = Join-Path $out 'window_was.txt'
if (Test-Path $wasFile) {
    $was = @{}; foreach ($l in (Get-Content $wasFile)) { $k, $v = $l.Split('='); $was[$k] = $v }
    $lines = Get-Content $ini | ForEach-Object { if ($_ -match '^(WindowedWidth|WindowedHeight|WindowPosX|WindowPosY)=' -and $was.ContainsKey($Matches[1])) { "$($Matches[1])=$($was[$Matches[1]])" } else { $_ } }
    Set-Content -Path $ini -Value $lines -Encoding ascii
}
& (Join-Path $s 'native_picture.ps1') restore | Out-Null
"log kept as $(Join-Path $out "$tag.log")"
