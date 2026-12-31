# Turns the game's camera by the mouse in small steps and keeps a picture of the game's window,
# point for point, after each: for a fault that shows only at some tilt (26 Dec 2026: a far wall
# black while only a few rows of it showed). The game must be running (run.ps1 -keep).
#   tilt_sweep.ps1 -tag sw -steps 44 -dy -8      (dy below 0: the camera goes up)
# Pictures: %TEMP%\anvilvr_runs\<tag>-NN.png; tools\analysis\dark_runs.py finds the black in them.
param([string]$tag = 'sw', [int]$steps = 44, [int]$dx = 0, [int]$dy = -8)
$drv = Join-Path $PSScriptRoot 'drive.ps1'
$out = Join-Path $env:TEMP 'anvilvr_runs'
New-Item -ItemType Directory -Force $out | Out-Null
& $drv focus | Out-Null
for ($i = 1; $i -le $steps; $i++) {
    & $drv move $dx $dy | Out-Null
    Start-Sleep -Milliseconds 1300
    & $drv win (Join-Path $out ("{0}-{1:00}.png" -f $tag, $i)) 1 | Out-Null
}
"done: $steps pictures, $out\$tag-NN.png"
