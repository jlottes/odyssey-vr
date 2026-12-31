param([string]$tag = 'scene', [int]$steps = 14, [int]$tries = 6, [int]$step = 350, [int]$watch = 18)
# "Show dialogs and cut-scenes on that screen too" (28 Dec 2026): walks up to someone and talks to
# them, and keeps pictures of the game's window and the log's lines about the change to the flat
# screen. With the game running and the save loaded (Quick Save 4: run.ps1 -listOnly, then
# -fromList ... -keep; the box ticked beforehand with "ACOdyssey_ScenesOnScreen = true" in
# vr_config.txt). The game is LEFT RUNNING, so that the dialog can be gone on with (drive.ps1).
# Under a minute: -steps steps of W, then up to -tries steps with "E" after each.
#   %TEMP%\anvilvr_runs\<tag>-NN.png (NN: seconds after the dialog began)
# Copy the save folder aside first: a talk can start a quest, and the game may autosave.
$s = Split-Path -Parent $MyInvocation.MyCommand.Path
$drv = Join-Path $s 'drive.ps1'
$out = Join-Path $env:TEMP 'anvilvr_runs'
$log = 'C:\Program Files (x86)\Steam\steamapps\common\Assassins Creed Odyssey\vrframework.log'
if (-not (Get-Process ACOdyssey -ErrorAction SilentlyContinue)) { 'the game is not running'; exit 1 }
# (Only what the log has gained since it was $from bytes long.)
function New-Text([long]$from) {
    $fs = [IO.File]::Open($log, 'Open', 'Read', 'ReadWrite')
    try { [void]$fs.Seek($from, 'Begin'); (New-Object IO.StreamReader($fs)).ReadToEnd() } finally { $fs.Close() }
}
$from = (Get-Item $log).Length
& $drv focus | Out-Null
for ($i = 0; $i -lt $steps; $i++) { & $drv key w $step 1 | Out-Null }
$seen = $false
for ($i = 1; $i -le $tries -and -not $seen; $i++) {
    & $drv key w $step 1 | Out-Null
    & $drv key e 80 1 | Out-Null
    Start-Sleep -Milliseconds 700
    $seen = (New-Text $from) -match 'UI viewport \(call'
}
"the dialog began: $seen (try $($i - 1))"
$t = Get-Date
while ($seen -and ((Get-Date) - $t).TotalSeconds -lt $watch) {
    & $drv win (Join-Path $out ('{0}-{1:D2}.png' -f $tag, [int]((Get-Date) - $t).TotalSeconds)) 0.3 | Out-Null
    Start-Sleep -Milliseconds 1500
}
(New-Text $from) -split "`r?`n" | Where-Object { $_ -match 'UI viewport \(call|a dialog or cut-scene|flat screen shows the part|HUD settle|\[error\]|a video the game' } |
    ForEach-Object { $_.Substring(0, [Math]::Min(230, $_.Length)) } | Select-Object -Last 30
