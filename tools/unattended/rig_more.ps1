param([string]$rig, [string]$shot = '', [int]$wait = 240)
# Runs one test-rig script in the game that is already up, waits for it to finish, keeps a picture of the window.
$d = 'C:\Program Files (x86)\Steam\steamapps\common\Assassins Creed Odyssey'
$log = Join-Path $d 'vrframework.log'
$drv = Join-Path (Split-Path -Parent $MyInvocation.MyCommand.Path) 'drive.ps1'
$out = Join-Path $env:TEMP 'anvilvr_runs'
if (-not (Get-Process ACOdyssey -ErrorAction SilentlyContinue)) { 'the game is not running'; exit 1 }
$had = @(Select-String -Path $log -Pattern '\[Rig\] script finished').Count
& $drv focus | Out-Null
Copy-Item $rig (Join-Path $d 'vr_rig.txt') -Force
Set-Content -Path (Join-Path $d 'vr_rig_go.txt') -Value "go-$([DateTime]::Now.Ticks)" -Encoding ascii
$done = $false
for ($i = 0; $i -lt $wait; $i++) {
    if (-not (Get-Process ACOdyssey -ErrorAction SilentlyContinue)) { break }
    if (@(Select-String -Path $log -Pattern '\[Rig\] script finished').Count -gt $had) { $done = $true; break }
    Start-Sleep -Seconds 1
}
"finished: $done after $i s"
if ($shot -ne '') { & $drv win (Join-Path $out $shot) | Out-Null }
$m = Get-Content $log -Tail 80 | Select-String -Pattern "camera's place in the game's world: ([-0-9., ]+);" | Select-Object -Last 1
if ($m) { "camera: $($m.Matches[0].Groups[1].Value)" }
