param([string[]]$changes = @('none'), [string]$rig = 'bench_plain.rig', [string]$results = '')
# What each of the game's own graphics settings costs with both eyes drawn: for every change
# ("Key=value" as in the [Graphics] part of ACOdyssey.ini, or "none"), the ini is put back as it
# was, the one line is changed, the game is run through run.ps1 with a measuring script, and the
# frame time is added to a results file. The ini is put back as it was at the end, whatever happens.
$s = Split-Path -Parent $MyInvocation.MyCommand.Path
$py = 'python'
$ini = Join-Path $env:USERPROFILE "Documents\Assassin's Creed Odyssey\ACOdyssey.ini"
$out = Join-Path $env:TEMP 'anvilvr_runs'; New-Item -ItemType Directory -Force $out | Out-Null
if ($results -eq '') { $results = Join-Path $out 'sweep_results.txt' }
$keep = Join-Path $out 'ACOdyssey.ini.before_sweep'
Copy-Item $ini $keep -Force
try {
    foreach ($c in $changes) {
        Copy-Item $keep $ini -Force
        if ($c -ne 'none') {
            $key = $c.Split('=')[0]
            $lines = Get-Content $ini
            if (-not ($lines | Select-String -Pattern "^$key=" -Quiet)) { Add-Content $results "$c : no such line in the ini"; continue }
            $lines = $lines | ForEach-Object { if ($_ -match "^$key=") { $c } else { $_ } }
            Set-Content -Path $ini -Value $lines -Encoding ascii
        }
        $tag = 'sweep_' + ($c -replace '[^A-Za-z0-9]', '_')
        $r = & (Join-Path $s 'run.ps1') -tag $tag -walkW 0 -walkA 0 -rig (Join-Path $s $rig) -rigWait 300
        $t = & $py (Join-Path $s 'bench_table.py') (Join-Path $out "$tag.log") | Select-Object -Skip 1
        Add-Content $results ("{0,-22} {1}   [{2}]" -f $c, (($t | Out-String).Trim()), (($r | Select-Object -First 2) -join '; '))
    }
} finally {
    Get-Process ACOdyssey -ErrorAction SilentlyContinue | Stop-Process -Force -Confirm:$false
    Copy-Item $keep $ini -Force
    Add-Content $results ("ini put back as it was: " + ((Get-FileHash $ini).Hash -eq (Get-FileHash $keep).Hash))
}
