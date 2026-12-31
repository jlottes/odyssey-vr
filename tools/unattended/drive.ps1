param([string]$op, [string]$a = '', [string]$b = '', [string]$c = '')
# Drives the game from outside: screenshots, key presses, mouse clicks, window focus.
Add-Type -AssemblyName System.Drawing
Add-Type @'
using System;
using System.Runtime.InteropServices;
public static class Drv {
    [StructLayout(LayoutKind.Sequential)] public struct MOUSEINPUT { public int dx, dy; public uint mouseData, dwFlags, time; public IntPtr extra; }
    [StructLayout(LayoutKind.Sequential)] public struct KEYBDINPUT { public ushort wVk, wScan; public uint dwFlags, time; public IntPtr extra; }
    [StructLayout(LayoutKind.Explicit)] public struct INPUT {
        [FieldOffset(0)] public uint type;
        [FieldOffset(8)] public MOUSEINPUT mi;
        [FieldOffset(8)] public KEYBDINPUT ki;
    }
    [DllImport("user32.dll", SetLastError = true)] public static extern uint SendInput(uint n, INPUT[] inputs, int size);
    [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
    [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
    [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int cmd);
    [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
    [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")] public static extern void keybd_event(byte vk, byte scan, uint flags, UIntPtr extra);
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int l, t, r, b; }
    public static void Key(ushort scan, bool up, bool ext) {
        INPUT[] i = new INPUT[1];
        i[0].type = 1;
        i[0].ki.wScan = scan;
        i[0].ki.dwFlags = 0x0008u | (up ? 0x0002u : 0u) | (ext ? 0x0001u : 0u);
        SendInput(1, i, Marshal.SizeOf(typeof(INPUT)));
    }
    // The row of the strip where the template fits best: { row, mean difference per colour value }.
    public static int[] Match(byte[] s, int sStride, int sH, byte[] t, int tStride, int tH, int w) {
        long best = long.MaxValue; int bestY = -1;
        for (int y = 0; y + tH <= sH; y++) {
            long sum = 0;
            for (int ty = 0; ty < tH && sum < best; ty++) {
                int so = (y + ty) * sStride, to = ty * tStride;
                for (int x = 0; x < w * 4; x++) { if ((x & 3) == 3) continue; int d = s[so + x] - t[to + x]; sum += d < 0 ? -d : d; }
            }
            if (sum < best) { best = sum; bestY = y; }
        }
        return new int[] { bestY, (int)(best / (w * tH * 3)) };
    }
    public static void Mouse(uint flags, int dx, int dy) {
        INPUT[] i = new INPUT[1];
        i[0].type = 0;
        i[0].mi.dwFlags = flags; i[0].mi.dx = dx; i[0].mi.dy = dy;
        SendInput(1, i, Marshal.SizeOf(typeof(INPUT)));
    }
}
'@
[void][Drv]::SetProcessDPIAware()
$scan = @{ esc = 0x01; enter = 0x1C; space = 0x39; w = 0x11; a = 0x1E; s = 0x1F; d = 0x20; e = 0x12; t = 0x14; tab = 0x0F; f11 = 0x57; f3 = 0x3D; m = 0x32; p = 0x19; shift = 0x2A; '1' = 0x02; '2' = 0x03;
           up = 0x148; down = 0x150; left = 0x14B; right = 0x14D }
# (Another game than Odyssey: its program's name in the environment, without .exe, as DRIVE_GAME.)
function Get-Game { Get-Process $(if ($env:DRIVE_GAME) { $env:DRIVE_GAME } else { 'ACOdyssey' }) -ErrorAction SilentlyContinue | Where-Object { $_.MainWindowHandle -ne 0 } | Select-Object -First 1 }
switch ($op) {
    'shot' {
        $w = 3840; $h = 2160
        $bmp = New-Object System.Drawing.Bitmap $w, $h
        $g = [System.Drawing.Graphics]::FromImage($bmp)
        $g.CopyFromScreen(0, 0, 0, 0, $bmp.Size)
        $small = New-Object System.Drawing.Bitmap 1280, 720
        $g2 = [System.Drawing.Graphics]::FromImage($small)
        $g2.InterpolationMode = 'HighQualityBilinear'
        $g2.DrawImage($bmp, 0, 0, 1280, 720)
        $small.Save($a, [System.Drawing.Imaging.ImageFormat]::Png)
        $g.Dispose(); $g2.Dispose(); $bmp.Dispose(); $small.Dispose()
        "saved $a"
    }
    'win' {
        # win <png> [scale]: only the game's window, at about half size (or at the scale given: 1 is point for point)
        $p = Get-Game
        if (-not $p) { 'no game window'; break }
        $r = New-Object Drv+RECT
        [void][Drv]::GetWindowRect($p.MainWindowHandle, [ref]$r)
        $w = $r.r - $r.l; $h = $r.b - $r.t
        $bmp = New-Object System.Drawing.Bitmap $w, $h
        $g = [System.Drawing.Graphics]::FromImage($bmp)
        $g.CopyFromScreen($r.l, $r.t, 0, 0, $bmp.Size)
        $sc = 0.55; if ($b -ne '') { $sc = [double]$b }; $sw = [int]($w * $sc); $sh = [int]($h * $sc)
        $small = New-Object System.Drawing.Bitmap $sw, $sh
        $g2 = [System.Drawing.Graphics]::FromImage($small)
        $g2.InterpolationMode = 'HighQualityBilinear'
        $g2.DrawImage($bmp, 0, 0, $sw, $sh)
        $small.Save($a, [System.Drawing.Imaging.ImageFormat]::Png)
        $g.Dispose(); $g2.Dispose(); $bmp.Dispose(); $small.Dispose()
        "saved $a (window at $($r.l),$($r.t), size $w x $h, picture scale $sc)"
    }
    'hl' {
        # hl: the screen position of the middle of the highlighted row of the save list (its bright frame)
        $p = Get-Game
        if (-not $p) { 'no game window'; break }
        $r = New-Object Drv+RECT
        [void][Drv]::GetWindowRect($p.MainWindowHandle, [ref]$r)
        # One column between the save's name and its date: only the highlighted row's frame is bright there.
        $x0 = $r.l + 600; $y0 = $r.t + 480; $h = 900
        $bmp = New-Object System.Drawing.Bitmap 4, $h
        $g = [System.Drawing.Graphics]::FromImage($bmp)
        $g.CopyFromScreen($x0, $y0, 0, 0, $bmp.Size)
        $rows = @()
        for ($y = 0; $y -lt $h; $y++) { $c = $bmp.GetPixel(1, $y); if (($c.R + $c.G + $c.B) -gt 300) { $rows += $y } }
        $g.Dispose(); $bmp.Dispose()
        if ($rows.Count -lt 2) { "none (bright rows: $($rows.Count))"; break }
        $top = $rows[0]; $bottom = $rows[$rows.Count - 1]
        "$($x0) $($y0 + [int](($top + $bottom) / 2)) height $($bottom - $top)"
    }
    'tsave' {
        # tsave <png> <x> <y>: keep a 156x32 piece of the screen (at real pixels x, y) as a template
        $bmp = New-Object System.Drawing.Bitmap 156, 32
        $g = [System.Drawing.Graphics]::FromImage($bmp)
        $g.CopyFromScreen([int]$b, [int]$c, 0, 0, $bmp.Size)
        $bmp.Save($a, [System.Drawing.Imaging.ImageFormat]::Png); $g.Dispose(); $bmp.Dispose()
        "template saved $a"
    }
    'tfind' {
        # tfind <png> <x>: look for the template down the screen column that starts at real pixel x (window rows 480..1320)
        $p = Get-Game
        if (-not $p) { 'no game window'; break }
        $r = New-Object Drv+RECT
        [void][Drv]::GetWindowRect($p.MainWindowHandle, [ref]$r)
        $t = New-Object System.Drawing.Bitmap $a
        $y0 = $r.t + 480; $h = 840
        $strip = New-Object System.Drawing.Bitmap $t.Width, $h
        $g = [System.Drawing.Graphics]::FromImage($strip)
        $g.CopyFromScreen([int]$b, $y0, 0, 0, $strip.Size)
        $best = 1e9; $bestY = -1
        $sd = $strip.LockBits((New-Object System.Drawing.Rectangle 0, 0, $strip.Width, $strip.Height), 'ReadOnly', 'Format32bppArgb')
        $td = $t.LockBits((New-Object System.Drawing.Rectangle 0, 0, $t.Width, $t.Height), 'ReadOnly', 'Format32bppArgb')
        $sb = New-Object byte[] ($sd.Stride * $strip.Height); [System.Runtime.InteropServices.Marshal]::Copy($sd.Scan0, $sb, 0, $sb.Length)
        $tb = New-Object byte[] ($td.Stride * $t.Height); [System.Runtime.InteropServices.Marshal]::Copy($td.Scan0, $tb, 0, $tb.Length)
        $strip.UnlockBits($sd); $t.UnlockBits($td)
        $res = [Drv]::Match($sb, $sd.Stride, $strip.Height, $tb, $td.Stride, $t.Height, $t.Width)
        $g.Dispose(); $strip.Dispose(); $t.Dispose()
        "$($y0 + $res[0] + 16) score $($res[1])"
    }
    'park' {
        # park <x> <y>: put the mouse somewhere without clicking
        [void][Drv]::SetCursorPos([int]$a, [int]$b); Start-Sleep -Milliseconds 150
        [Drv]::Mouse(0x0001, 3, 0); Start-Sleep -Milliseconds 100; [Drv]::Mouse(0x0001, -3, 0)
        "parked $a $b"
    }
    'focus' {
        $p = Get-Game
        if (-not $p) { 'no game window'; break }
        # A key tap lets this process take the foreground.
        [Drv]::keybd_event(0x12, 0, 0, [UIntPtr]::Zero); [Drv]::keybd_event(0x12, 0, 2, [UIntPtr]::Zero)
        [void][Drv]::ShowWindow($p.MainWindowHandle, 9)
        [void][Drv]::SetForegroundWindow($p.MainWindowHandle)
        Start-Sleep -Milliseconds 300
        $r = New-Object Drv+RECT
        [void][Drv]::GetWindowRect($p.MainWindowHandle, [ref]$r)
        "foreground=$([Drv]::GetForegroundWindow() -eq $p.MainWindowHandle) rect=$($r.l),$($r.t),$($r.r),$($r.b) title=$($p.MainWindowTitle)"
    }
    'key' {
        # key <name> [hold ms] [times]
        $code = $scan[$a]; if ($null -eq $code) { "unknown key $a"; break }
        $ext = ($code -band 0x100) -ne 0; $sc = [uint16]($code -band 0xFF)
        $hold = 80; if ($b -ne '') { $hold = [int]$b }
        $times = 1; if ($c -ne '') { $times = [int]$c }
        for ($i = 0; $i -lt $times; $i++) {
            [Drv]::Key($sc, $false, $ext); Start-Sleep -Milliseconds $hold; [Drv]::Key($sc, $true, $ext); Start-Sleep -Milliseconds 250
        }
        "key $a hold $hold x$times"
    }
    'click' {
        # click <x> <y> in real screen pixels
        [void][Drv]::SetCursorPos([int]$a, [int]$b); Start-Sleep -Milliseconds 150
        [Drv]::Mouse(0x0001, 2, 0); Start-Sleep -Milliseconds 100; [Drv]::Mouse(0x0001, -2, 0); Start-Sleep -Milliseconds 100
        $hold = 80; if ($c -ne '') { $hold = [int]$c }
        [Drv]::Mouse(0x0002, 0, 0); Start-Sleep -Milliseconds $hold; [Drv]::Mouse(0x0004, 0, 0)
        "click $a $b hold $hold"
    }
    'move' {
        # move <dx> <dy>: relative mouse movement
        [Drv]::Mouse(0x0001, [int]$a, [int]$b); "move $a $b"
    }
    default { 'ops: shot <png> | focus | key <name> [hold ms] [times] | click <x> <y> | move <dx> <dy>' }
}
