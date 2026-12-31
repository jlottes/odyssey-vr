param([string]$tag = 'check', [string]$against = '', [switch]$noFiles, [int]$rowY = 0)
# The check that both eyes are drawn and look right, with nobody at the PC: starts the game with
# the simulated headset (run.ps1: it loads "Manual Save 8", a save of the author's, not shipped: use -rowY),
# runs check.rig, and prints what check_report.py reads from the log and the pictures.
#   check.ps1 <tag>                  one run; the log and the pictures are kept as %TEMP%\anvilvr_runs\<tag>*
#   check.ps1 <tag> -against <tag0>  ...and the figures of an earlier run beside them
#   -rowY <y>: another save than that one: first run.ps1 -listOnly, look at the picture of the save
#             list it keeps, then this with the row's place in it (use the same save for both of a pair)
#   -noFiles: for this run the mod's switch files in the game folder (vr_*.txt other than its
#             settings and the rig's own) are moved away, as on a PC that only has the two DLLs;
#             they are put back when the run ends.
# The run takes about five minutes and takes over the screen. The comparison of everything the two
# eyes draw into writes about 550 MB into vr_capture; that is deleted again here.
$s = Split-Path -Parent $MyInvocation.MyCommand.Path
$d = 'C:\Program Files (x86)\Steam\steamapps\common\Assassins Creed Odyssey'
$out = Join-Path $env:TEMP 'anvilvr_runs'; New-Item -ItemType Directory -Force $out | Out-Null
$cap = Join-Path $d 'vr_capture'
$py = 'python'
$aside = Join-Path $d 'vr_switches_aside'
$moved = @()
if ($noFiles) {
    New-Item -ItemType Directory -Force $aside | Out-Null
    $moved = @(Get-ChildItem $d -Filter 'vr_*.txt' | Where-Object { $_.Name -notmatch '^vr_(config|config\.original|rig|rig_go|rig_mode|camera_scan)\.txt$' })
    foreach ($f in $moved) { Move-Item $f.FullName (Join-Path $aside $f.Name) -Force }
    "switch files moved away for this run: $(($moved | ForEach-Object Name) -join ', ')"
}
$before = @(Get-ChildItem $cap -File -ErrorAction SilentlyContinue | ForEach-Object Name)
try {
    # (No walk: the character stays where the save puts it, so every run looks at the same scene.)
    $save = @{}; if ($rowY -gt 0) { $save = @{ fromList = $true; rowY = $rowY; anyPlace = $true } }
    & (Join-Path $s 'run.ps1') -tag $tag -rig (Join-Path $s 'check.rig') -rigWait 420 -walkW 0 -walkA 0 @save
} finally {
    foreach ($f in $moved) { Move-Item (Join-Path $aside $f.Name) $f.FullName -Force }
    if ($noFiles -and -not (Get-ChildItem $aside -ErrorAction SilentlyContinue)) { Remove-Item $aside -Force -Confirm:$false }
}
# This run's pictures out of the game folder; the large comparison files of this run deleted.
Get-ChildItem $cap -File -Filter 'check_*.bmp' -ErrorAction SilentlyContinue | ForEach-Object { Move-Item $_.FullName (Join-Path $out "$($tag)_$($_.Name)") -Force }
Get-ChildItem $cap -File -ErrorAction SilentlyContinue | Where-Object { $before -notcontains $_.Name -and $_.Name -match '^(twincmp|hud_last|twin_uses|depth_steps)' } | Remove-Item -Force -Confirm:$false
if ($against -ne '') { & $py (Join-Path $s 'check_report.py') $tag $against } else { & $py (Join-Path $s 'check_report.py') $tag }
