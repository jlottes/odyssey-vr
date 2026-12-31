param([int]$times = 10, [int]$play = 12, [int]$optionsX = 465, [int]$optionsY = 811, [int]$turn = 0, [int]$menuWait = 2300, [int]$look = 6, [int]$back = 1500)
# The freeze of 1 Dec (the graphics card stops answering in the frame the game cuts to the
# camera of its Options screen, with the large window). With the game loaded and in front, do
# what was done in play, again and again: play for a while, Esc (the pause menu), about 2.5 s later click
# Options (the cut: "field of view 0.7854" or "0.8755" in the log), look, and go back to the game.
# After each round: whether the cut was seen, the graphics card's memory, whether the card stopped.
#   -optionsX/-optionsY  where "Options" is on the screen (465, 811 with the 2272 x 2112 window;
#                        about 380, 955 with the 1904 x 1762 one)
#   -menuWait/-look/-back  ms from Esc to the click, s in Options, ms after each Esc back (longer with
#                        "Find the freeze" on: the game runs at a few frames a second then)
#   -turn                move the mouse this far sideways while playing (so the view is not the same each time)
$drv = Join-Path (Split-Path -Parent $MyInvocation.MyCommand.Path) 'drive.ps1'
$log = 'C:\Program Files (x86)\Steam\steamapps\common\Assassins Creed Odyssey\vrframework.log'
function Count($pattern) { @(Select-String -Path $log -Pattern $pattern).Count }
function Card { $m = Get-Content $log -Tail 300 | Select-String -Pattern 'memory: this process' | Select-Object -Last 1; if ($m -and $m.Line -match 'its memory (\d+) of') { $Matches[1] } else { '?' } }
& $drv focus | Out-Null
for ($i = 1; $i -le $times; $i++) {
    if ($turn -ne 0) { for ($k = 0; $k -lt 10; $k++) { & $drv move $turn 0 | Out-Null; Start-Sleep -Milliseconds 60 } }
    Start-Sleep -Seconds $play
    $cuts = Count 'field of view 0\.[78]\d+ rad'
    & $drv key esc 80 1 | Out-Null
    Start-Sleep -Milliseconds $menuWait
    & $drv click $optionsX $optionsY | Out-Null
    Start-Sleep -Seconds $look
    $stuck = Count 'STUCK: no present'
    $alive = [bool](Get-Process ACOdyssey -ErrorAction SilentlyContinue)
    "{0,2}: cut seen {1}; card memory {2} MB; stuck reports {3}; game alive {4}" -f $i, ((Count 'field of view 0\.[78]\d+ rad') -gt $cuts), (Card), $stuck, $alive
    if ($stuck -gt 0 -or -not $alive) { 'STOPPED: the card stopped answering (or the game is gone)'; break }
    & $drv key esc 80 1 | Out-Null; Start-Sleep -Milliseconds $back
    & $drv key esc 80 1 | Out-Null; Start-Sleep -Milliseconds $back
}
