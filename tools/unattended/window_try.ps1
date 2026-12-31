param([string]$tag = 'win', [int]$iniW = 0, [int]$iniH = 0, [string]$lab = 'probe', [int]$seconds = 50)
# One try of the window experiments (extern\vrframework\src\hooks\WindowLab.cpp): start the game
# with the simulated headset, with vr_window.txt holding the lines of -lab (separated by ';',
# e.g. "probe;desktop 4096 3072;client 2624 2752") and, if -iniW/-iniH are given, that window
# size asked for in the game's settings file. Nothing is pressed. After -seconds with the window
# up: what size the game's picture came out, the "[Window]" lines of the log, a picture of the
# window; then the game is closed, vr_window.txt removed and the settings file's window lines
# put back as they were. The log is kept as %TEMP%\anvilvr_runs\<tag>.log.
$s = Split-Path -Parent $MyInvocation.MyCommand.Path
$drv = Join-Path $s 'drive.ps1'
$out = Join-Path $env:TEMP 'anvilvr_runs'; New-Item -ItemType Directory -Force $out | Out-Null
$d = 'C:\Program Files (x86)\Steam\steamapps\common\Assassins Creed Odyssey'
$log = Join-Path $d 'vrframework.log'
$ini = Join-Path $env:USERPROFILE "Documents\Assassin's Creed Odyssey\ACOdyssey.ini"
if (Get-Process ACOdyssey -ErrorAction SilentlyContinue) { 'the game is running: not started'; exit 1 }
$was = @(Get-Content $ini | Select-String -Pattern '^(WindowedWidth|WindowedHeight|WindowPosX|WindowPosY)=' | ForEach-Object { $_.Line })
function Set-Lines($lines) {
    $want = @{}; foreach ($l in $lines) { $k, $v = $l.Split('='); $want[$k] = $v }
    $new = Get-Content $ini | ForEach-Object { if ($_ -match '^(WindowedWidth|WindowedHeight|WindowPosX|WindowPosY)=' -and $want.ContainsKey($Matches[1])) { "$($Matches[1])=$($want[$Matches[1]])" } else { $_ } }
    Set-Content -Path $ini -Value $new -Encoding ascii
}
if ($iniW -gt 0 -and $iniH -gt 0) { Set-Lines @("WindowedWidth=$iniW", "WindowedHeight=$iniH", 'WindowPosX=49', 'WindowPosY=31') }
Set-Content -Path (Join-Path $d 'vr_window.txt') -Value ($lab.Split(';') | ForEach-Object { $_.Trim() }) -Encoding ascii
Set-Content -Path (Join-Path $d 'vr_rig_mode.txt') -Value 'on' -Encoding ascii
Start-Process 'steam://rungameid/812140'
for ($i = 0; $i -lt 40; $i++) { Start-Sleep -Seconds 2; $p = Get-Process ACOdyssey -ErrorAction SilentlyContinue | Where-Object { $_.MainWindowHandle -ne 0 }; if ($p) { break } }
Start-Sleep -Seconds $seconds
Set-Content -Path (Join-Path $d 'vr_rig_mode.txt') -Value 'off' -Encoding ascii
& $drv win (Join-Path $out "$tag.png")
Copy-Item $log (Join-Path $out "$tag.log") -Force
Get-Process ACOdyssey -ErrorAction SilentlyContinue | Stop-Process -Force -Confirm:$false
Start-Sleep -Seconds 3
Remove-Item (Join-Path $d 'vr_window.txt') -Confirm:$false -ErrorAction SilentlyContinue
"the settings file after the run: $((Get-Content $ini | Select-String -Pattern '^(WindowedWidth|WindowedHeight)=' | ForEach-Object { $_.Line }) -join ', ')"
Set-Lines $was
"the game's picture: $((Select-String -Path (Join-Path $out "$tag.log") -Pattern 'backbuffer (\d+x\d+)' | Select-Object -First 1).Matches[0].Groups[1].Value); picture sizes asked of Direct3D later: $((Select-String -Path (Join-Path $out "$tag.log") -Pattern 'ResizeBuffers (\d+x\d+)' | ForEach-Object { $_.Matches[0].Groups[1].Value }) -join ', ')"
Select-String -Path (Join-Path $out "$tag.log") -Pattern '\[Window\]' | ForEach-Object { $_.Line.Substring(15) -replace '\[info\] \[Window\] ', '' } | Select-Object -First 70
