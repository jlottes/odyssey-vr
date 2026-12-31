param([string]$key, [string]$value)
# Set one setting in the mod's settings file (the game must not be running: it writes the file itself).
$f = 'C:\Program Files (x86)\Steam\steamapps\common\Assassins Creed Odyssey\vr_config.txt'
$cfg = @(Get-Content $f)
$found = $false
$cfg = $cfg | ForEach-Object { if ($_ -match "^$key = ") { $found = $true; "$key = $value" } else { $_ } }
if (-not $found) { $cfg += "$key = $value" }
Set-Content -Path $f -Value $cfg -Encoding ascii
Select-String -Path $f -Pattern "^$key = " | ForEach-Object { $_.Line }
