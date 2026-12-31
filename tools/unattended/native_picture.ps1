param([string]$what = 'show')
# The mod's setting "the game's picture as large as the headset asks for" (VR_NativePicture in
# vr_config.txt), for the unattended scripts, whose clicks and pictures are for a window of a
# known size:
#   native_picture.ps1 off       remember what the setting is and switch it off (game closed)
#   native_picture.ps1 restore   put back what was remembered (game closed)
#   native_picture.ps1 show      what it is now, and what is remembered
$f = 'C:\Program Files (x86)\Steam\steamapps\common\Assassins Creed Odyssey\vr_config.txt'
$keep = Join-Path $env:TEMP 'anvilvr_runs\native_picture_was.txt'
function Now { $m = Select-String -Path $f -Pattern '^VR_NativePicture = (\w+)' | Select-Object -First 1; if ($m) { $m.Matches[0].Groups[1].Value } else { 'false' } }
function Put($value) {
    $cfg = @(Get-Content $f); $found = $false
    $cfg = $cfg | ForEach-Object { if ($_ -match '^VR_NativePicture = ') { $found = $true; "VR_NativePicture = $value" } else { $_ } }
    if (-not $found) { $cfg += "VR_NativePicture = $value" }
    Set-Content -Path $f -Value $cfg -Encoding ascii
}
switch ($what) {
    'off' {
        if (Get-Process ACOdyssey -ErrorAction SilentlyContinue) { 'the game is running: not changed'; break }
        if (-not (Test-Path $keep)) { Set-Content -Path $keep -Value (Now) -Encoding ascii }   # (an earlier run's note still there: that one is what was there before any run)
        Put 'false'; "switched off (it was $(Get-Content $keep))"
    }
    'restore' {
        if (-not (Test-Path $keep)) { "nothing remembered; it is $(Now)"; break }
        if (Get-Process ACOdyssey -ErrorAction SilentlyContinue) { 'the game is running: not changed'; break }
        $was = (Get-Content $keep | Select-Object -First 1).Trim(); Put $was; Remove-Item $keep -Confirm:$false; "put back: $was"
    }
    default { "now: $(Now); remembered: $(if (Test-Path $keep) { Get-Content $keep } else { 'nothing' })" }
}
