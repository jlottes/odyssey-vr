param([string]$headset = 'show')
# The game window's size for a headset. The mod takes everything else from the headset when the
# game starts; the window's size is the game's own setting (ACOdyssey.ini), and it decides how
# many pixels the game draws for each eye. Run with the game closed:
#
#   window.ps1 quest   2272 x 2112: what the Quest 3 asks for across (2265) made a multiple of
#                      16; down, as much as the 2160 screen holds (the Quest would take 2347).
#                      A multiple of 16 because the game's menus and cutscenes use a 16:10 part of
#                      the picture, width x 10 / 16 rows: with 2265 that was 1415.6 rows, the
#                      game and the mod rounded it differently, and the graphics card stopped
#                      answering when the menu opened (1 Dec). 1904 = 16 x 119 never had that.
#   window.ps1 rift    1904 x 1762: the size used on the Rift CV1 until 1 Dec, exactly as before
#   window.ps1 show    what the file holds now
#
# Only the four window lines are changed. The file as it was is kept next to it once
# (ACOdyssey.ini.before_window).
$ini = Join-Path $env:USERPROFILE "Documents\Assassin's Creed Odyssey\ACOdyssey.ini"
$sizes = @{
    quest = @{ WindowedWidth = 2272; WindowedHeight = 2112; WindowPosX = 49; WindowPosY = 31 }
    rift  = @{ WindowedWidth = 1904; WindowedHeight = 1762; WindowPosX = 49; WindowPosY = 304 }
}
function Show-Window { (Get-Content $ini | Select-String -Pattern '^(WindowedWidth|WindowedHeight|WindowPosX|WindowPosY|PixelDensity)=' | ForEach-Object { $_.Line }) -join ', ' }
if ($headset -eq 'show') { Show-Window; exit 0 }
if (-not $sizes.ContainsKey($headset)) { "unknown headset '$headset' (quest, rift or show)"; exit 1 }
if (Get-Process ACOdyssey -ErrorAction SilentlyContinue) { 'the game is running: close it first (it writes the file itself when it closes)'; exit 2 }
$keep = "$ini.before_window"
if (-not (Test-Path $keep)) { Copy-Item $ini $keep }
$want = $sizes[$headset]
$lines = Get-Content $ini | ForEach-Object {
    if ($_ -match '^(WindowedWidth|WindowedHeight|WindowPosX|WindowPosY)=') { "$($Matches[1])=$($want[$Matches[1]])" } else { $_ }
}
Set-Content -Path $ini -Value $lines -Encoding ascii
"window for the ${headset}: $(Show-Window)"
