# Вспомогательная проверка (не инвариант): чёрные кадры МЕЖДУ фотографиями при
# перелистывании, когда следующее фото требует долгой перестройки цепи (VSR грузит
# модель под новый размер). Альбом: красный 16:9 (>= экрана, апскейл не нужен) ->
# синий квадрат (меньше экрана, цепь VSR ~2 с). Считаем кадры без содержимого.
$ErrorActionPreference = 'Continue'
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8
$repo = Split-Path -Parent $PSScriptRoot
$exe = Join-Path $repo "bin\x64\Release\GMagpie.exe"
if (-not (Test-Path $exe)) { Write-Output "НЕТ СБОРКИ $exe"; exit 2 }
Add-Type -AssemblyName System.Drawing
$drawCommon = [AppDomain]::CurrentDomain.GetAssemblies() |
    Where-Object { $_.Location -like '*System.Drawing.Common.dll' } |
    Select-Object -First 1 -ExpandProperty Location
$drawDeps = 'System.Private.Windows.GdiPlus.dll', 'System.Private.Windows.Core.dll', 'System.Drawing.Primitives.dll' |
    ForEach-Object { Join-Path (Split-Path $drawCommon) $_ } | Where-Object { Test-Path $_ }
Add-Type -Language CSharp -ReferencedAssemblies (@($drawCommon) + $drawDeps) -TypeDefinition @'
using System;
using System.Drawing;
using System.Drawing.Imaging;
using System.Runtime.InteropServices;
public static class C {
    public delegate bool EnumWindowsProc(IntPtr h, IntPtr l);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern IntPtr FindWindowW(string cls, string wnd);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetClassNameW(IntPtr h, System.Text.StringBuilder s, int n);
    [DllImport("user32.dll")] public static extern bool EnumWindows(EnumWindowsProc cb, IntPtr l);
    [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
    [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
    [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
    [DllImport("user32.dll")] public static extern void keybd_event(byte vk, byte scan, uint flags, UIntPtr extra);
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int l, t, r, b; }
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
    public static void Press(byte vk) { keybd_event(vk, 0, 0, UIntPtr.Zero); keybd_event(vk, 0, 2, UIntPtr.Zero); }
    // окно вывода по классу И PID запущенного процесса (чужая сессия GMagpie не помешает)
    public static IntPtr FindForPid(string cls, uint targetPid) {
        IntPtr found = IntPtr.Zero;
        EnumWindows((h, l) => {
            var sb = new System.Text.StringBuilder(256);
            GetClassNameW(h, sb, 256);
            if (sb.ToString() != cls) return true;
            uint pid; GetWindowThreadProcessId(h, out pid);
            if (pid != targetPid) return true;
            found = h;
            return false;
        }, IntPtr.Zero);
        return found;
    }
    // счётчики (красный, синий, яркие) на уменьшенном до 320x180 кадре
    public static string Analyze(Bitmap src) {
        var small = new Bitmap(320, 180, PixelFormat.Format24bppRgb);
        using (var g = Graphics.FromImage(small)) {
            g.InterpolationMode = System.Drawing.Drawing2D.InterpolationMode.Bilinear;
            g.DrawImage(src, 0, 0, 320, 180);
        }
        var d = small.LockBits(new Rectangle(0, 0, 320, 180), ImageLockMode.ReadOnly, PixelFormat.Format24bppRgb);
        int red = 0, blue = 0, bright = 0;
        byte[] buf = new byte[Math.Abs(d.Stride) * 180];
        Marshal.Copy(d.Scan0, buf, 0, buf.Length);
        for (int y = 0; y < 180; y++) for (int x = 0; x < 320; x++) {
            int o = y * d.Stride + x * 3;
            int b = buf[o], gg = buf[o + 1], r = buf[o + 2];
            if (r + gg + b > 90) bright++;
            if (r > 80 && r > b + 30 && r > gg + 30) red++;
            else if (b > 80 && b > r + 30 && b > gg + 30) blue++;
        }
        small.UnlockBits(d); small.Dispose(); src.Dispose();
        return "red=" + red + " blue=" + blue + " bright=" + bright;
    }
}
'@
$album = Join-Path $env:TEMP "opencode\flipblack_album"
if (Test-Path $album) { Remove-Item -LiteralPath $album -Recurse -Force }
New-Item -ItemType Directory -Path $album | Out-Null
foreach ($spec in @(@('a_red_wide.png', 2560, 1440, [System.Drawing.Color]::FromArgb(255, 220, 20, 60)),
                   @('b_blue_square.png', 1440, 1440, [System.Drawing.Color]::FromArgb(255, 30, 60, 230)))) {
    $bmp = New-Object System.Drawing.Bitmap([int]$spec[1], [int]$spec[2])
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.Clear($spec[3]); $g.Dispose()
    $bmp.Save((Join-Path $album $spec[0]), [System.Drawing.Imaging.ImageFormat]::Png)
    $bmp.Dispose()
}
$ours = Get-Process GMagpie -ErrorAction SilentlyContinue | Where-Object { try { $_.Path -like "$repo\bin\*" } catch { $false } }
if ($ours) { $ours | Stop-Process -Force; Start-Sleep -Seconds 2 }
$launched = Start-Process $exe -ArgumentList '--gallery', "`"$album`"" -PassThru
$targetPid = [uint32]$launched.Id
[void][C]::SetProcessDPIAware()
$out = [IntPtr]::Zero
for ($i = 0; $i -lt 25; $i++) { Start-Sleep -Seconds 1; $out = [C]::FindForPid('Window_GMagpie_967EB565-6F73-4E94-AE53-00CC42592A22', $targetPid); if ($out -ne [IntPtr]::Zero) { break } }
if ($out -eq [IntPtr]::Zero) {
    Write-Output 'НЕТ СЕССИИ'
    Get-Process GMagpie -ErrorAction SilentlyContinue | Where-Object { try { $_.Path -like "$repo\bin\*" } catch { $false } } | Stop-Process -Force
    exit 2
}
Start-Sleep -Seconds 6   # первая фотография седла
[C]::Press(0x12); [void][C]::SetForegroundWindow($out)
Start-Sleep -Milliseconds 400
$rect = New-Object 'C+RECT'
[void][C]::GetWindowRect($out, [ref]$rect)
$x, $y, $w, $h = $rect.l, $rect.t, ($rect.r - $rect.l), ($rect.b - $rect.t)
function Grab() {
    $bmp = New-Object System.Drawing.Bitmap([Math]::Max(10, $w), [Math]::Max(10, $h))
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.CopyFromScreen($x, $y, 0, 0, $bmp.Size)
    $g.Dispose()
    return $bmp
}
$t0 = Get-Date
$frames = @()
function Snap($tag) {
    $script:frames += [pscustomobject]@{ t = [int](Get-Date).Subtract($t0).TotalMilliseconds; tag = $tag; s = [C]::Analyze((Grab)) }
}
# проверка живости: если GMagpie упал в середине серии, дальше идут кадры рабочего
# стола и «чёрные кадры» меряют падение, а не баг (AV после загрузки модели VSR уже случался)
function Assert-Alive([string]$where) {
    $alive = Get-Process GMagpie -ErrorAction SilentlyContinue | Where-Object { try { $_.Path -like "$repo\bin\*" } catch { $false } }
    if (-not $alive) {
        Write-Output "FAIL-INVALID: GMagpie упал ($where); смотри журнал приложений, событие 1000"
        Get-Content -LiteralPath (Join-Path $repo "bin\x64\Release\logs\magpie.log") -Encoding UTF8 -Tail 5 |
            ForEach-Object { Write-Output ("лог: " + $_.Substring(0, [Math]::Min(140, $_.Length))) }
        exit 3
    }
}
Snap 'before1'; Snap 'before2'
[C]::Press(0x27)   # -> синий квадрат (долгая перестройка VSR под новый размер)
$deadline = (Get-Date).AddSeconds(10)
$stableBlue = 0
while ((Get-Date) -lt $deadline) {
    if ($script:frames.Count % 6 -eq 0) { Assert-Alive 'в серии перелистывания' }
    Snap 'burst'
    $last = $frames[-1].s
    if ($last -match 'blue=(\d+)' -and [int]$Matches[1] -gt 5000) {
        $stableBlue++
        if ($stableBlue -ge 4) { break }
    } else { $stableBlue = 0 }
    Start-Sleep -Milliseconds 100
}
Get-Process GMagpie -ErrorAction SilentlyContinue | Where-Object { try { $_.Path -like "$repo\bin\*" } catch { $false } } | Stop-Process -Force
Write-Output '--- кадры ---'
foreach ($f in $frames) { Write-Output ("{0,6} мс {1,-8} {2}" -f $f.t, $f.tag, $f.s) }
# чёрный = нет ни красного, ни синего содержимого, кадр тёмный
$seenRed = $false; $blacks = 0
foreach ($f in $frames) {
    $red = 0; $blue = 0; $bright = 0
    if ($f.s -match 'red=(\d+) blue=(\d+) bright=(\d+)') { $red = [int]$Matches[1]; $blue = [int]$Matches[2]; $bright = [int]$Matches[3] }
    if ($red -gt 5000) { $seenRed = $true; continue }
    if ($seenRed -and $blue -le 5000 -and $bright -lt 3000) { $blacks++ }
}
Write-Output '--- итог ---'
Write-Output "чёрных (пустых) кадров между красным и синим: $blacks"
if ($blacks -gt 0) {
    Write-Output 'FAIL: при перестройке цепи на экране был чёрный кадр (оригинал не показан)'
    exit 1
}
Write-Output 'PASS: чёрных кадров между фотографиями нет'
exit 0
