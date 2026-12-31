param([string]$op = 'start', [string]$tag = 'menu', [int]$x = 0, [int]$y = 0)
# Pictures of the mod's own options menu (F11), with nobody at the PC:
#   menu_shots.ps1 start <tag>          start the game with the simulated headset, wait for the first
#                                       screens, open the menu, save <tag>_closed.png; the game stays up
#   menu_shots.ps1 click <tag> <x> <y>  click at a place of the last picture (the picture's own pixels;
#                                       it is the game's window at 0.55 size), then save <tag>.png
#   menu_shots.ps1 stop                 close the game
# The pictures are in %TEMP%\anvilvr_runs. vr_rig_mode.txt is put back to "off" once the game is up.
$s = Split-Path -Parent $MyInvocation.MyCommand.Path
$drv = Join-Path $s 'drive.ps1'
$out = Join-Path $env:TEMP 'anvilvr_runs'; New-Item -ItemType Directory -Force $out | Out-Null
$d = 'C:\Program Files (x86)\Steam\steamapps\common\Assassins Creed Odyssey'
switch ($op) {
    'start' {
        if (Get-Process ACOdyssey -ErrorAction SilentlyContinue) { 'the game is running: not started'; break }
        Set-Content -Path (Join-Path $d 'vr_rig_mode.txt') -Value 'on' -Encoding ascii
        Start-Process 'steam://rungameid/812140'
        for ($i = 0; $i -lt 40; $i++) { Start-Sleep -Seconds 2; $p = Get-Process ACOdyssey -ErrorAction SilentlyContinue | Where-Object { $_.MainWindowHandle -ne 0 }; if ($p) { break } }
        if (-not $p) { Set-Content -Path (Join-Path $d 'vr_rig_mode.txt') -Value 'off' -Encoding ascii; 'the game did not start'; break }
        Start-Sleep -Seconds 40
        Set-Content -Path (Join-Path $d 'vr_rig_mode.txt') -Value 'off' -Encoding ascii
        & $drv focus
        & $drv key f11 80 1 | Out-Null
        Start-Sleep -Seconds 2
        & $drv win (Join-Path $out "${tag}_closed.png")
    }
    'click' {
        $p = Get-Process ACOdyssey -ErrorAction SilentlyContinue | Where-Object { $_.MainWindowHandle -ne 0 } | Select-Object -First 1
        if (-not $p) { 'no game window'; break }
        $where = (& $drv focus) -join ' '
        if ($where -notmatch 'rect=(-?\d+),(-?\d+),') { "no window rectangle: $where"; break }
        $sx = [int]$Matches[1] + [int]($x / 0.55); $sy = [int]$Matches[2] + [int]($y / 0.55)
        & $drv click $sx $sy | Out-Null
        Start-Sleep -Milliseconds 900
        & $drv win (Join-Path $out "$tag.png")
    }
    'stop' {
        Get-Process ACOdyssey -ErrorAction SilentlyContinue | Stop-Process -Force -Confirm:$false
        Start-Sleep -Seconds 3
        "game running: $([bool](Get-Process ACOdyssey -ErrorAction SilentlyContinue)); vr_rig_mode.txt: $(Get-Content (Join-Path $d 'vr_rig_mode.txt'))"
    }
}
