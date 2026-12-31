param([string]$tag = 'dark', [int]$walkMax = 20, [int]$step = 350, [int]$watch = 45, [string]$rig = '', [int]$armFrom = 0, [int]$tries = 8, [int]$pressAfter = 700)
# For a dialog that begins when the character walks up to someone and "E" is pressed (28 Dec 2026:
# the right eye very dark in the dialog's first view, Quick Save 4). With the game running
# and that save loaded (run.ps1 -listOnly, then run.ps1 -fromList -rowY <y> -anyPlace -walkW 0
# -walkA 0 -keep): walks forward in short steps (-step ms of W), pressing E after each, until the
# log shows the dialog (the game works out a new rectangle for its UI with no menu up); then starts
# a test-rig script at once (-rig; the default is dialog_dark.rig) and keeps a picture of the
# window every few seconds for -watch seconds. The log is kept and the game closed.
#   %TEMP%\anvilvr_runs\<tag>.log, <tag>-w<seconds>.png; vr_capture\dark_*.bmp, twincmp<n>_*
# -armFrom N: for the dialog's FIRST view, which is over in about a second (the rig looks for its
#   trigger only every 30 frames, so the way above comes too late): the first N-1 steps are walked
#   without E; from step N on the rig script (default dialog_dark_first.rig, which asks for the
#   comparison at once: it is made 45 frames later) is started first, and E is pressed -pressAfter
#   ms after the log shows it running. A try in which no dialog began is waited out and its
#   comparison's files are deleted; at most -tries. (28 Dec, Quick Save 4: the dialog
#   began at step 16.)
# Before starting the game for this: copy the save folder aside. Talking to someone can start a
# quest, and the game may write an autosave at that moment.
$s = Split-Path -Parent $MyInvocation.MyCommand.Path
$drv = Join-Path $s 'drive.ps1'
$out = Join-Path $env:TEMP 'anvilvr_runs'; New-Item -ItemType Directory -Force $out | Out-Null
$d = 'C:\Program Files (x86)\Steam\steamapps\common\Assassins Creed Odyssey'
$log = Join-Path $d 'vrframework.log'
$game = Get-Process ACOdyssey -ErrorAction SilentlyContinue | Select-Object -First 1
if (-not $game) { 'the game is not running'; exit 1 }
function Place {
    $m = Get-Content $log -Tail 80 | Select-String -Pattern "camera's place in the game's world: ([-0-9., ]+);" | Select-Object -Last 1
    if ($m) { $m.Matches[0].Groups[1].Value } else { '' }
}
# (A dialog: "UI viewport (call N, engine frame F, flat false, menu false): x 0 y 638 w 2624 h 1476".)
function Dialogs { @(Select-String -Path $log -Pattern '\[ACOdyssey\] UI viewport \(call \d+, engine frame \d+, flat false, menu false\)').Count }
# What the log has gained since it was $from bytes long (quick: only that part is read).
function New-Text([long]$from) {
    $fs = [IO.File]::Open($log, 'Open', 'Read', 'ReadWrite')
    try { [void]$fs.Seek($from, 'Begin'); (New-Object IO.StreamReader($fs)).ReadToEnd() } finally { $fs.Close() }
}
function Wait-Text($pattern, [long]$from, $seconds) {
    $t = Get-Date
    while (((Get-Date) - $t).TotalSeconds -lt $seconds) {
        if ((New-Text $from) -match $pattern) { return $true }
        Start-Sleep -Milliseconds 30
    }
    $false
}
if ($rig -eq '') { $rig = Join-Path $s $(if ($armFrom -gt 0) { 'dialog_dark_first.rig' } else { 'dialog_dark.rig' }) }
Copy-Item $rig (Join-Path $d 'vr_rig.txt') -Force
& $drv focus
"before the walk: the camera $(Place)"
$dialogs = Dialogs
$seen = $false
$t0 = Get-Date
if ($armFrom -gt 0) {
    for ($i = 1; $i -lt $armFrom; $i++) { & $drv key w $step 1 | Out-Null }
    for ($try = 1; $try -le $tries -and -not $seen; $try++) {
        & $drv key w $step 1 | Out-Null
        $from = (Get-Item $log).Length
        $sets = @(Get-ChildItem (Join-Path $d 'vr_capture') -Filter 'twincmp*' -ErrorAction SilentlyContinue | ForEach-Object { if ($_.Name -match '^twincmp(\d+)_') { [int]$Matches[1] } } | Sort-Object -Unique)
        Copy-Item $rig (Join-Path $d 'vr_rig.txt') -Force
        Set-Content -Path (Join-Path $d 'vr_rig_go.txt') -Value "go-$([DateTime]::Now.Ticks)" -Encoding ascii
        if (-not (Wait-Text '\[Rig\] script started' $from 4)) { "try ${try}: the rig script did not start"; continue }
        Start-Sleep -Milliseconds $pressAfter
        & $drv key e 80 1 | Out-Null
        Start-Sleep -Milliseconds 700
        $seen = (New-Text $from) -match 'UI viewport \(call \d+, engine frame \d+, flat false, menu false\)'
        "try ${try}: the dialog began: $seen"
        # (The comparison takes some seconds; the script's end is waited for either way.)
        [void](Wait-Text 'compare: the finished picture' $from 40)
        [void](Wait-Text '\[Rig\] script finished' $from 8)
        if (-not $seen) {
            # (That comparison was of ordinary play: its files are not wanted.)
            Get-ChildItem (Join-Path $d 'vr_capture') -Filter 'twincmp*' | Where-Object { $_.Name -match '^twincmp(\d+)_' -and $sets -notcontains [int]$Matches[1] } | Remove-Item -Confirm:$false
            Remove-Item (Join-Path $d 'vr_capture\first_L.bmp'), (Join-Path $d 'vr_capture\first_R.bmp') -Confirm:$false -ErrorAction SilentlyContinue
        }
    }
} else {
    while (((Get-Date) - $t0).TotalSeconds -lt $walkMax) {
        & $drv key w $step 1 | Out-Null
        & $drv key e 80 1 | Out-Null
        if ((Dialogs) -ne $dialogs) { $seen = $true; break }
    }
    # (The rig script is started whether or not the dialog was seen: its pictures then say where the walk ended.)
    Set-Content -Path (Join-Path $d 'vr_rig_go.txt') -Value "go-$([DateTime]::Now.Ticks)" -Encoding ascii
}
"walked {0:N1} s; the dialog seen in the log: {1}; the camera {2}" -f ((Get-Date) - $t0).TotalSeconds, $seen, (Place)
$t1 = Get-Date
$next = 0
while (((Get-Date) - $t1).TotalSeconds -lt $watch) {
    $at = [int]((Get-Date) - $t1).TotalSeconds
    if ($at -ge $next) {
        & $drv win (Join-Path $out ("{0}-w{1:D2}.png" -f $tag, $at)) 0.3 | Out-Null
        $next = $at + $(if ($at -lt 12) { 3 } else { 8 })
    }
    Start-Sleep -Milliseconds 300
    if (-not (Get-Process -Id $game.Id -ErrorAction SilentlyContinue)) { break }
}
"after {0} s: the camera {1}" -f $watch, (Place)
Copy-Item $log (Join-Path $out "$tag.log") -Force
# (Only the game this script found running at its start, by its id.)
Stop-Process -Id $game.Id -Force -Confirm:$false -ErrorAction SilentlyContinue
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
