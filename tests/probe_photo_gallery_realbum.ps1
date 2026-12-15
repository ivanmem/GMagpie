# Живая проба на альбоме: перелистывание в темпе пользователя с непрерывной серией
# скриншотов. Ищем кадры без содержимого (тёмные) между фотографиями - именно их
# видит пользователь как «чёрный экран при тормозах». Вердикт: FAIL при тёмных кадрах
# в сериях листаний. Запускать под pwsh.
# Альбом по умолчанию генерируется в $env:TEMP\opencode\complex_album: 4 сложных
# кадра (градиент+шум+диагонали, 4 размера) - на них листание упирается в долгую
# перестройку цепи. Заявленный в задачах прогон «взрывных» перелистываний
# воспроизводится прямо из репы, без внешних генераторов:
#   pwsh -File tests/probe_photo_gallery_realbum.ps1 -Flips 12 -FlipIntervalMs 500 `
#        -BurstPresses 2 -BurstIntervalMs 150
# Реальный альбом пользователя передаётся явным -AlbumPath; с -SaveShots его кадры
# пишутся на диск в %TEMP%\opencode\realbum_shots - для приватных альбомов
# -SaveShots не включать.
param(
    # пусто = синтезировать сложный тестовый альбом; реальный альбом - явным -AlbumPath
    [string]$AlbumPath = '',
    [int]$Flips = 8,
    [int]$FlipIntervalMs = 900,
    # «тормоза»: сколько нажатий подряд слать за один листательный шаг (стрелка
    # каждые BurstIntervalMs мс) - так страницы прилетают быстрее, чем перестраивается цепь
    [int]$BurstPresses = 1,
    [int]$BurstIntervalMs = 120,
    # сохранять кадры на диск (для приватных альбомов не включать)
    [switch]$SaveShots
)
$ErrorActionPreference = 'Continue'
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8
$repo = Split-Path -Parent $PSScriptRoot
$exe = Join-Path $repo "bin\x64\Release\GMagpie.exe"
if (-not (Test-Path $exe)) { Write-Output "НЕТ СБОРКИ $exe"; exit 2 }
Add-Type -AssemblyName System.Drawing
$drawCommon = [AppDomain]::CurrentDomain.GetAssemblies() |
    Where-Object { $_.Location -like '*System.Drawing.Common.dll' } |
    Select-Object -First 1 -ExpandProperty Location
if (-not $drawCommon) { Write-Output 'НЕТ System.Drawing.Common - запускать под pwsh'; exit 2 }
$drawDeps = 'System.Private.Windows.GdiPlus.dll', 'System.Private.Windows.Core.dll', 'System.Drawing.Primitives.dll' |
    ForEach-Object { Join-Path (Split-Path $drawCommon) $_ } | Where-Object { Test-Path $_ }
Add-Type -Language CSharp -ReferencedAssemblies (@($drawCommon) + $drawDeps) -TypeDefinition @'
using System;
using System.Drawing;
using System.Drawing.Imaging;
using System.Runtime.InteropServices;
public static class E {
    public delegate bool EnumWindowsProc(IntPtr h, IntPtr l);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern IntPtr FindWindowW(string cls, string wnd);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetClassNameW(IntPtr h, System.Text.StringBuilder s, int n);
    [DllImport("user32.dll")] public static extern bool EnumWindows(EnumWindowsProc cb, IntPtr l);
    [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
    [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
    [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
    [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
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
    public static void Complex(Bitmap b, int seed) {
        // сложный для апскейлера кадр: вертикальный градиент + случайные диагонали
        // + шум через LockBits (пиксельная высокочастотная деталь)
        using (var g = Graphics.FromImage(b)) {
            var rect = new Rectangle(0, 0, b.Width, b.Height);
            using (var br = new System.Drawing.Drawing2D.LinearGradientBrush(rect,
                Color.FromArgb(40, 90, 160), Color.FromArgb(210, 60, 40),
                System.Drawing.Drawing2D.LinearGradientMode.Vertical))
                g.FillRectangle(br, rect);
            var rnd = new Random(seed);
            for (int i = 0; i < 40; i++)
                g.DrawLine(Pens.White, rnd.Next(b.Width), rnd.Next(b.Height), rnd.Next(b.Width), rnd.Next(b.Height));
            var d = b.LockBits(rect, ImageLockMode.ReadWrite, PixelFormat.Format24bppRgb);
            int stride = Math.Abs(d.Stride);
            byte[] buf = new byte[stride * b.Height];
            System.Runtime.InteropServices.Marshal.Copy(d.Scan0, buf, 0, buf.Length);
            for (int y = 0; y < b.Height; y++) for (int x = 0; x < b.Width; x++) {
                int o = y * stride + x * 3;
                int n = rnd.Next(-24, 25);
                buf[o] = (byte)Math.Clamp(buf[o] + n + x * 24 / Math.Max(1, b.Width), 0, 255);
                buf[o + 1] = (byte)Math.Clamp(buf[o + 1] + n + y * 24 / Math.Max(1, b.Height), 0, 255);
                buf[o + 2] = (byte)Math.Clamp(buf[o + 2] + n, 0, 255);
            }
            System.Runtime.InteropServices.Marshal.Copy(buf, 0, d.Scan0, buf.Length);
            b.UnlockBits(d);
        }
    }
    public static string Analyze(Bitmap src) {
        var small = new Bitmap(320, 180, PixelFormat.Format24bppRgb);
        using (var g = Graphics.FromImage(small)) {
            g.InterpolationMode = System.Drawing.Drawing2D.InterpolationMode.Bilinear;
            g.DrawImage(src, 0, 0, 320, 180);
        }
        var d = small.LockBits(new Rectangle(0, 0, 320, 180), ImageLockMode.ReadOnly, PixelFormat.Format24bppRgb);
        int bright = 0, sum = 0;
        byte[] buf = new byte[Math.Abs(d.Stride) * 180];
        Marshal.Copy(d.Scan0, buf, 0, buf.Length);
        for (int y = 0; y < 180; y++) for (int x = 0; x < 320; x++) {
            int o = y * d.Stride + x * 3;
            int lum = buf[o] + buf[o + 1] + buf[o + 2];
            sum += lum;
            if (lum > 90) bright++;
        }
        small.UnlockBits(d); small.Dispose(); src.Dispose();
        return "bright=" + bright + " mean=" + (sum / (320 * 180));
    }
}
'@
# альбом по умолчанию - синтезируем сложный тестовый набор (градиент+шум+диагонали);
# существующий каталог переиспользуется, неполный пересоздаётся
$synthetic = -not $AlbumPath
if ($synthetic) {
    $AlbumPath = Join-Path $env:TEMP 'opencode\complex_album'
    $genSizes = @(, @(2560, 1440)) + @(, @(1057, 1500)) + @(, @(1920, 1080)) + @(, @(3000, 1690))
    $need = $false
    foreach ($s in $genSizes) { if (-not (Test-Path -LiteralPath (Join-Path $AlbumPath ("c_{0}x{1}.png" -f $s[0], $s[1])))) { $need = $true } }
    if ($need) {
        if (Test-Path -LiteralPath $AlbumPath) { Remove-Item -LiteralPath $AlbumPath -Recurse -Force }
        New-Item -ItemType Directory -Path $AlbumPath | Out-Null
        foreach ($s in $genSizes) {
            $bmp = New-Object System.Drawing.Bitmap($s[0], $s[1], [System.Drawing.Imaging.PixelFormat]::Format24bppRgb)
            [E]::Complex($bmp, 20261127 + $s[0])
            $bmp.Save((Join-Path $AlbumPath ("c_{0}x{1}.png" -f $s[0], $s[1])), [System.Drawing.Imaging.ImageFormat]::Png)
            $bmp.Dispose()
        }
    }
} elseif ($SaveShots) {
    Write-Output 'ПРЕДУПРЕЖДЕНИЕ: -SaveShots пишет кадры переданного альбома на диск (для приватных альбомов не включать)'
}
if (-not (Test-Path -LiteralPath $AlbumPath)) { Write-Output "НЕТ АЛЬБОМА $AlbumPath"; exit 2 }
$ours = Get-Process GMagpie -ErrorAction SilentlyContinue | Where-Object { try { $_.Path -like "$repo\bin\*" } catch { $false } }
if ($ours) { $ours | Stop-Process -Force; Start-Sleep -Seconds 2 }
$launched = Start-Process $exe -ArgumentList '--gallery', "`"$AlbumPath`"" -PassThru
$targetPid = [uint32]$launched.Id
[void][E]::SetProcessDPIAware()
$out = [IntPtr]::Zero
for ($i = 0; $i -lt 60; $i++) { Start-Sleep -Milliseconds 500; $out = [E]::FindForPid('Window_GMagpie_967EB565-6F73-4E94-AE53-00CC42592A22', $targetPid); if ($out -ne [IntPtr]::Zero) { break } }
if ($out -eq [IntPtr]::Zero) {
    Write-Output 'НЕТ СЕССИИ'
    Get-Process GMagpie -ErrorAction SilentlyContinue | Where-Object { try { $_.Path -like "$repo\bin\*" } catch { $false } } | Stop-Process -Force
    exit 2
}
Write-Output 'окно найдено'
# окно создаётся до первого present - ждём, пока оно реально покажется,
# иначе GetWindowRect/CopyFromScreen снимают пустоту; если процесс умер
# (падает GMagpie) - выходим сразу, иначе прогон снимет 50 кадров рабочего стола
$deadline = (Get-Date).AddSeconds(60)
while ((Get-Date) -lt $deadline) {
    if ([E]::IsWindowVisible($out)) { break }
    $alive = Get-Process GMagpie -ErrorAction SilentlyContinue | Where-Object { try { $_.Path -like "$repo\bin\*" } catch { $false } }
    if (-not $alive) { Write-Output 'FAIL-INVALID: GMagpie упал до показа окна (смотри журнал приложений)'; exit 3 }
    Start-Sleep -Milliseconds 300
}
Write-Output "окно видимо: $([E]::IsWindowVisible($out))"
[E]::Press(0x12); [void][E]::SetForegroundWindow($out)
Start-Sleep -Milliseconds 400
$rect = New-Object 'E+RECT'
[void][E]::GetWindowRect($out, [ref]$rect)
$x, $y, $w, $h = $rect.l, $rect.t, ($rect.r - $rect.l), ($rect.b - $rect.t)
Write-Output "окно вывода: $x,$y ${w}x$h"
function Grab() {
    $bmp = New-Object System.Drawing.Bitmap([Math]::Max(10, $w), [Math]::Max(10, $h))
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.CopyFromScreen($x, $y, 0, 0, $bmp.Size)
    $g.Dispose()
    return $bmp
}
# выдержка first frame: ждём яркого кадра (фото в альбоме точно не чернее mean 12)
$t0 = Get-Date
$frames = [System.Collections.Generic.List[object]]::new()
function Snap($tag) { $script:frames.Add([pscustomobject]@{ t = [int](Get-Date).Subtract($t0).TotalMilliseconds; tag = $tag; s = [E]::Analyze((Grab)) }) }
# прогрев: первая фотография может грузиться - ждём mean>12 до 25 с, помечая тёмные кадры start
$deadline = $t0.AddSeconds(25)
while ((Get-Date) -lt $deadline) {
    Snap 'start'
    $mean = [int](($frames[-1].s -split 'mean=')[1])
    if ($mean -gt 12) { break }
    Start-Sleep -Milliseconds 120
}
$tFlip = Get-Date
# папка со снимками (только с -SaveShots): кадры можно посмотреть глазами
$shots = Join-Path $env:TEMP 'opencode\realbum_shots'
if ($SaveShots) {
    if (Test-Path $shots) { Remove-Item -LiteralPath $shots -Recurse -Force }
    New-Item -ItemType Directory -Path $shots | Out-Null
}
for ($k = 1; $k -le $Flips; $k++) {
    [E]::Press(0x27)   # →
    $deadline = (Get-Date).AddMilliseconds($FlipIntervalMs)
    while ((Get-Date) -lt $deadline) {
        # падение в середине серии иначе считается чёрными кадрами рабочего стола
        if ($frames.Count % 6 -eq 0) {
            $alive = Get-Process GMagpie -ErrorAction SilentlyContinue | Where-Object { try { $_.Path -like "$repo\bin\*" } catch { $false } }
            if (-not $alive) {
                Write-Output 'FAIL-INVALID: GMagpie упал в серии листания (смотри журнал приложений, событие 1000)'
                exit 3
            }
        }
        $bmp = Grab
        if ($SaveShots) {
            $bmp.Save((Join-Path $shots ("{0:d3}_f{1}.png" -f ($frames.Count + 1), $k)), [System.Drawing.Imaging.ImageFormat]::Png)
        }
        $script:frames.Add([pscustomobject]@{ t = [int](Get-Date).Subtract($t0).TotalMilliseconds; tag = "f$k"; s = [E]::Analyze($bmp) })
        if ($BurstPresses -gt 1) {
            for ($b = 1; $b -lt $BurstPresses; $b++) {
                Start-Sleep -Milliseconds $BurstIntervalMs
                [E]::Press(0x27)
            }
        }
        Start-Sleep -Milliseconds 130
    }
}
[E]::Press(0x1B); Start-Sleep -Milliseconds 600; [E]::Press(0x1B)
Start-Sleep -Seconds 2
Get-Process GMagpie -ErrorAction SilentlyContinue | Where-Object { try { $_.Path -like "$repo\bin\*" } catch { $false } } | Stop-Process -Force

Write-Output '--- тёмные кадры (mean < 12) ---'
$dark = @($frames | Where-Object { [int](($_.s -split 'mean=')[1]) -lt 12 })
foreach ($f in $dark) { Write-Output ("{0,6} мс {1,-6} {2}" -f $f.t, $f.tag, $f.s) }
Write-Output ('всего кадров: ' + $frames.Count + ', тёмных: ' + $dark.Count)
Write-Output '--- первые/последние кадры серий ---'
foreach ($k in 1..$Flips) {
    $grp = $frames | Where-Object { $_.tag -eq "f$k" }
    if ($grp) { $first = $grp[0]; Write-Output ("листание {0}: {1} мс {2} | ... | {3}" -f $k, $first.t, $first.s, $grp[-1].s) }
}
# вердикт только по кадрам самих листаний: прогрев первой страницы может быть тёмным
# сам по себе (например, чёрная обложка альбома)
$darkFlips = @($dark | Where-Object { $_.tag -like 'f*' })
if ($darkFlips.Count -gt 0) {
    Write-Output ("FAIL: тёмных кадров во время листаний: {0} (между фотографиями виден чёрный экран)" -f $darkFlips.Count)
    exit 1
}
Write-Output 'PASS: тёмных кадров между фотографиями нет'
exit 0
