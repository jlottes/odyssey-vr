param([string]$density = '1.00000', [string]$tag = 'big100', [string]$rig = 'bench_plain.rig')
# Frame time at the LARGE window (2272 x 2112, simulated Quest) with the game's resolution modifier
# at -density (ACOdyssey.ini PixelDensity: 1.00000, 0.80000, 0.50000 ...), at the usual test place
# (Manual Save 8, W 12 s, A 10 s). The log is kept as %TEMP%\anvilvr_runs\<tag>.log and the table
# printed. The game's settings file is left with this density and the large window: put back what
# is wanted afterwards (tools\window.ps1, and PixelDensity).
$s = Split-Path -Parent $MyInvocation.MyCommand.Path
$drv = Join-Path $s 'drive.ps1'
$d = 'C:\Program Files (x86)\Steam\steamapps\common\Assassins Creed Odyssey'
$log = Join-Path $d 'vrframework.log'
$out = Join-Path $env:TEMP 'anvilvr_runs'
$ini = Join-Path $env:USERPROFILE "Documents\Assassin's Creed Odyssey\ACOdyssey.ini"
Get-Process ACOdyssey -ErrorAction SilentlyContinue | Stop-Process -Force -Confirm:$false; Start-Sleep -Seconds 4
$lines = Get-Content $ini | ForEach-Object { if ($_ -match '^PixelDensity=') { "PixelDensity=$density" } else { $_ } }
Set-Content -Path $ini -Value $lines -Encoding ascii
& (Join-Path $s 'load_big.ps1') | Select-Object -Last 1
if ($LASTEXITCODE -ne 0 -and $LASTEXITCODE -ne $null) { 'the save was not loaded: stopping'; exit 1 }
& $drv key w 12000 1 | Out-Null
& $drv key a 10000 1 | Out-Null
Copy-Item (Join-Path $s $rig) (Join-Path $d 'vr_rig.txt') -Force
Set-Content -Path (Join-Path $d 'vr_rig_go.txt') -Value "go-$([DateTime]::Now.Ticks)" -Encoding ascii
$done = $false
for ($i = 0; $i -lt 300; $i++) {
    if (-not (Get-Process ACOdyssey -ErrorAction SilentlyContinue)) { break }
    if (Select-String -Path $log -Pattern '\[Rig\] script finished' -Quiet) { $done = $true; break }
    Start-Sleep -Seconds 1
}
Copy-Item $log (Join-Path $out "$tag.log") -Force
Get-Process ACOdyssey -ErrorAction SilentlyContinue | Stop-Process -Force -Confirm:$false
Start-Sleep -Seconds 2
& (Join-Path $s 'native_picture.ps1') restore | Out-Null
"finished: $done"
Select-String -Path (Join-Path $out "$tag.log") -Pattern 'render size' | Select-Object -Last 1 | ForEach-Object { $_.Line.Substring(15) }
& 'python' (Join-Path $s 'bench_table.py') (Join-Path $out "$tag.log")
