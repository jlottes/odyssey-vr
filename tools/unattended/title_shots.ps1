param([string]$tag = 'title', [int]$before = 9, [int]$after = 4, [int]$burst = 1)
# The start-up screens, with nobody at the PC: start the game with the simulated headset (the
# picture's size as vr_config.txt has it), take a picture of the game's window every 4 s (-before
# of them) while nothing is pressed, then press space -after times, 5 s apart, with -burst
# pictures spread over each of those 5 s (the logos, the title, the main menu).
# The pictures are %TEMP%\anvilvr_runs\<tag>_<n>.png, the log <tag>.log. No save is loaded; the
# game is closed and vr_rig_mode.txt put back to "off".
$s = Split-Path -Parent $MyInvocation.MyCommand.Path
$drv = Join-Path $s 'drive.ps1'
$out = Join-Path $env:TEMP 'anvilvr_runs'; New-Item -ItemType Directory -Force $out | Out-Null
$d = 'C:\Program Files (x86)\Steam\steamapps\common\Assassins Creed Odyssey'
$log = Join-Path $d 'vrframework.log'
if (Get-Process ACOdyssey -ErrorAction SilentlyContinue) { 'the game is running: not started'; exit 1 }
Set-Content -Path (Join-Path $d 'vr_rig_mode.txt') -Value 'on' -Encoding ascii
Start-Process 'steam://rungameid/812140'
for ($i = 0; $i -lt 40; $i++) { Start-Sleep -Seconds 2; $p = Get-Process ACOdyssey -ErrorAction SilentlyContinue | Where-Object { $_.MainWindowHandle -ne 0 }; if ($p) { break } }
if (-not $p) { Set-Content -Path (Join-Path $d 'vr_rig_mode.txt') -Value 'off' -Encoding ascii; 'the game did not start'; exit 1 }
$n = 0
for ($i = 0; $i -lt $before; $i++) {
    Start-Sleep -Seconds 4
    $n++; & $drv win (Join-Path $out "${tag}_$n.png") 2>$null | Out-Null
    "picture $n at $(Get-Date -Format 'HH:mm:ss') (nothing pressed yet)"
}
Set-Content -Path (Join-Path $d 'vr_rig_mode.txt') -Value 'off' -Encoding ascii
& $drv focus | Out-Null
for ($i = 0; $i -lt $after; $i++) {
    & $drv key space 80 1 | Out-Null
    "space pressed at $(Get-Date -Format 'HH:mm:ss')"
    for ($j = 0; $j -lt $burst; $j++) {
        Start-Sleep -Milliseconds ([int](5000 / $burst))
        $n++; & $drv win (Join-Path $out "${tag}_$n.png") 2>$null | Out-Null
        "picture $n at $(Get-Date -Format 'HH:mm:ss.f')"
    }
}
Copy-Item $log (Join-Path $out "$tag.log") -Force
Get-Process ACOdyssey -ErrorAction SilentlyContinue | Stop-Process -Force -Confirm:$false
Start-Sleep -Seconds 3
Select-String -Path (Join-Path $out "$tag.log") -Pattern 'UI viewport|flat screen|the picture goes|ResizeBuffers|its inside was|simulated|menu true' | ForEach-Object { $l = $_.Line; if ($l.Length -gt 230) { $l.Substring(0, 230) } else { $l } } | Select-Object -First 30
