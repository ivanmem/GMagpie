# Живая проба «чёрный экран до апскейла»: оригинал страницы декодирован за десятки
# миллисекунд, но до первого кадра бэкенда фронт его рисовать не умел, и пока бэкенд
# строил эффект-цепь (RTX VSR грузит модель ~2 с) на экране держался чёрный фон.
# Мерило (по логу сессии): мс между «оригинал ... декодирован за» и «First frontend
# frame submitted». Скриншоты — валидация, что экран действительно становится магентовым,
# и что процесс не упал (с фиксом первая версия ловила AV 0xc0000005 после загрузки модели).
# Запускать только под pwsh (как остальные пробы). Порог: до фикса ~2100 мс, после <700.
# ВНИМАНИЕ: на старте сессии памп фронта не крутится, пока Renderer::Initialize ждёт
# _InitBackend (загрузка модели VSR) — порог останется красным, пока не сделана развязка
# инициализации (задача 7.44). Это ожидаемый страж, а не сломанная проба.
param(
    [int]$MaxOriginalToPresentMs = 700,
    # по умолчанию генерируется магентовый альбом; можно дать свой (только небанальный
    # контент: скриншоты пробы сохраняют кадры с экрана)
    [string]$AlbumPath = ''
)
$ErrorActionPreference = 'Continue'
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8
$repo = Split-Path -Parent $PSScriptRoot
$exe = Join-Path $repo "bin\x64\Release\GMagpie.exe"
$logFile = Join-Path $repo "bin\x64\Release\logs\magpie.log"
if (-not (Test-Path $exe)) { Write-Output "НЕТ СБОРКИ $exe"; exit 2 }

Add-Type -AssemblyName System.Drawing
$drawCommon = [AppDomain]::CurrentDomain.GetAssemblies() |
    Where-Object { $_.Location -like '*System.Drawing.Common.dll' } |
    Select-Object -First 1 -ExpandProperty Location
if (-not $drawCommon) { Write-Output 'НЕТ System.Drawing.Common'; exit 2 }
$drawDeps = 'System.Private.Windows.GdiPlus.dll', 'System.Private.Windows.Core.dll', 'System.Drawing.Primitives.dll' |
    ForEach-Object { Join-Path (Split-Path $drawCommon) $_ } | Where-Object { Test-Path $_ }
Add-Type -Language CSharp -ReferencedAssemblies (@($drawCommon) + $drawDeps) -TypeDefinition @'
using System;
using System.Drawing;
using System.Drawing.Imaging;
using System.Runtime.InteropServices;
public static class B {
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
    // окно вывода ищётся по классу И по PID запущенного пробы: пользователь может держать
    // открытой свою сессию GMagpie с таким же классом окна (её окно берёт фокус, Esc
    // через глобальный хук закрыл бы показ пользователю, а скриншоты мерили чужой экран)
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
    // уменьшает до 320x180 и считает пиксели «магента» (r и b высокие, g низкий)
    public static int Magenta(Bitmap src) {
        var small = new Bitmap(320, 180, PixelFormat.Format24bppRgb);
        using (var g = Graphics.FromImage(small)) {
            g.InterpolationMode = System.Drawing.Drawing2D.InterpolationMode.Bilinear;
            g.DrawImage(src, 0, 0, 320, 180);
        }
        var d = small.LockBits(new Rectangle(0, 0, 320, 180), ImageLockMode.ReadOnly, PixelFormat.Format24bppRgb);
        int count = 0;
        byte[] buf = new byte[Math.Abs(d.Stride) * 180];
        Marshal.Copy(d.Scan0, buf, 0, buf.Length);
        for (int y = 0; y < 180; y++) {
            for (int x = 0; x < 320; x++) {
                int o = y * d.Stride + x * 3;
                int b = buf[o], gg = buf[o + 1], r = buf[o + 2];
                if (r > 80 && b > 80 && r > gg + 30 && b > gg + 30) count++;
            }
        }
        small.UnlockBits(d); small.Dispose(); src.Dispose();
        return count;
    }
}
'@

# --- тестовый альбом: одна фотография меньше экрана (900x600) — апскейл реально
# запускается и строит цепь с загрузкой модели, на ней чёрная пауза и видна ---
$album = if ($AlbumPath) { $AlbumPath } else { Join-Path $env:TEMP "opencode\black_album" }
if (-not $AlbumPath) {
    if (Test-Path $album) { Remove-Item -LiteralPath $album -Recurse -Force }
    New-Item -ItemType Directory -Path $album | Out-Null
    $bmp = New-Object System.Drawing.Bitmap(900, 600)
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.Clear([System.Drawing.Color]::FromArgb(255, 220, 40, 220)); $g.Dispose()
    $bmp.Save((Join-Path $album 'a_magenta.png'), [System.Drawing.Imaging.ImageFormat]::Png)
    $bmp.Dispose()
} elseif (-not (Test-Path -LiteralPath $album)) { Write-Output "НЕТ АЛЬБОМА $album"; exit 2 }
# на чужом альбоме «содержимое» = просто яркий кадр, а не магента
$customAlbum = [bool]$AlbumPath

$ours = Get-Process GMagpie -ErrorAction SilentlyContinue | Where-Object { try { $_.Path -like "$repo\bin\*" } catch { $false } }
if ($ours) { $ours | Stop-Process -Force; Start-Sleep -Seconds 2 }
$launchTime = Get-Date
# лёгкий показ: свой мьютекс, не мешает оригинальному GMagpie
$launched = Start-Process $exe -ArgumentList '--gallery', "`"$album`"" -PassThru
$targetPid = [uint32]$launched.Id
[void][B]::SetProcessDPIAware()   # иначе GetWindowRect/CopyFromScreen режут кадр до виртуального размера

$out = [IntPtr]::Zero
for ($i = 0; $i -lt 200; $i++) {
    $out = [B]::FindForPid('Window_GMagpie_967EB565-6F73-4E94-AE53-00CC42592A22', $targetPid)
    if ($out -ne [IntPtr]::Zero) { break }
    Start-Sleep -Milliseconds 50
}
if ($out -eq [IntPtr]::Zero) {
    Write-Output 'НЕТ СЕССИИ'
    # не оставлять свой GMagpie висеть в трее даже на отказной ветке (чужой не трогаем)
    Get-Process GMagpie -ErrorAction SilentlyContinue | Where-Object { try { $_.Path -like "$repo\bin\*" } catch { $false } } | Stop-Process -Force
    exit 2
}
# BitBlt с экрана не видит flip-discard+MPO, когда окно не в фокусе. Окно показывают
# только на первом present (~2 с от старта), поэтому фокус перехватываем повторно
# уже во время серии снимков, а не один раз на старте.
function TakeForeground() { [B]::Press(0x12); [void][B]::SetForegroundWindow($out) }
TakeForeground

$rect = New-Object 'B+RECT'
[void][B]::GetWindowRect($out, [ref]$rect)
$x, $y, $w, $h = $rect.l, $rect.t, ($rect.r - $rect.l), ($rect.b - $rect.t)
Write-Output "окно вывода: $x,$y ${w}x$h"
function Grab() {
    $bmp = New-Object System.Drawing.Bitmap([Math]::Max(10, $w), [Math]::Max(10, $h))
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.CopyFromScreen($x, $y, 0, 0, $bmp.Size)
    $g.Dispose()
    return $bmp
}

# --- серия снимотов до устойчивого магентового кадра (валидация что экран ожил) ---
$frames = @()
$firstContentMs = -1
$consecutive = 0
$t0 = Get-Date
$deadline = $t0.AddSeconds(15)
while ((Get-Date) -lt $deadline) {
    $ms = [int](Get-Date).Subtract($t0).TotalMilliseconds
    # после первого present окно наконец видимо - повторяем перехват фокуса,
    # пока кадр с содержимым не сядет (BitBlt не читает MPO без фокуса)
    if ($firstContentMs -lt 0 -and ($frames.Count % 6) -eq 5) { TakeForeground }
    $magenta = [B]::Magenta((Grab))
    $content = if ($customAlbum) { $magenta -gt 1000 } else { $magenta -gt 5000 }
    $frames += [pscustomobject]@{ t = $ms; m = $magenta }
    if ($content) {
        if ($firstContentMs -lt 0) { $firstContentMs = $ms }
        $consecutive++
        if ($consecutive -ge 3) { break }   # кадр с фото сел — серию можно кончать
    } else { $consecutive = 0 }
    Start-Sleep -Milliseconds 150
}
# валидация запуска: если процесс умер до конца серии - прогон невалиден
# (так падал GMagpie с изменённой сборкой: AV сразу после загрузки модели VSR)
$aliveAtEnd = @(Get-Process GMagpie -ErrorAction SilentlyContinue | Where-Object {
    try { $_.Path -like "$repo\bin\*" -and $_.StartTime -ge $launchTime.AddSeconds(-2) } catch { $false } })
if ($aliveAtEnd.Count -eq 0) {
    Write-Output 'FAIL-INVALID: GMagpie упал во время запуска (смотри журнал приложений, событие 1000)'
    exit 3
}
# --- разбор лога этой сессии: декодирование оригинала vs первый present ---
# ВАЖНО: парсим, пока процесс ЖИВ - spdlog в релизе сбрасывает буфер своим 30-секундным
# таймером (плюс flush_on warn), а после Stop-Process неотправленные записи теряются
# навсегда (проверено живьём: «First frontend frame submitted» не появлялся и через 2 мин).
$originalReady = $null; $firstPresent = $null
$logDeadline = (Get-Date).AddSeconds(50)
while ($true) {
    if (Test-Path $logFile) {
        foreach ($line in (Get-Content $logFile -Encoding UTF8)) {
            if ($line -notmatch '^(\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}\.\d{3})\|') { continue }
            $ts = [datetime]::ParseExact($Matches[1], 'yyyy-MM-dd HH:mm:ss.fff', [cultureinfo]::InvariantCulture)
            if ($ts -lt $launchTime) { continue }   # только записи текущего запуска
            if (-not $originalReady -and $line -match 'оригинал \d+x\d+ декодирован за') { $originalReady = $ts }
            if ($line -match 'First frontend frame submitted') { $firstPresent = $ts; break }
        }
    }
    if ($originalReady -and $firstPresent) { break }
    if ((Get-Date) -gt $logDeadline) { break }
    Start-Sleep -Seconds 5
}
# остановить показ (EscEsc через хук) и не оставлять наш GMagpie в трее —
# только свой bin, чужой не трогаем
[B]::Press(0x1B); Start-Sleep -Milliseconds 600
[B]::Press(0x1B); Start-Sleep -Milliseconds 600
Get-Process GMagpie -ErrorAction SilentlyContinue | Where-Object { try { $_.Path -like "$repo\bin\*" } catch { $false } } | Stop-Process -Force

Write-Output '--- кадры ---'
foreach ($f in $frames) { Write-Output ("{0,6} мс magenta={1}" -f $f.t, $f.m) }
Write-Output '--- итог ---'
Write-Output ("скриншоты: первое содержимое в {0} мс от окна" -f $firstContentMs)
if (-not $originalReady -or -not $firstPresent) {
    Write-Output 'FAIL-INVALID: в логе нет пары «оригинал декодирован / первый present»'
    exit 1
}
if ($firstContentMs -lt 0) {
    Write-Output 'FAIL-INVALID: за 15 с экран так и не показал фото'
    exit 1
}
$deltaMs = [int]($firstPresent - $originalReady).TotalMilliseconds
if ($deltaMs -gt $MaxOriginalToPresentMs) {
    Write-Output ("FAIL: чёрный экран до апскейла — между «оригинал готов» и первым present {0} мс (порог {1} мс)" -f $deltaMs, $MaxOriginalToPresentMs)
    exit 1
}
Write-Output ("PASS: оригинал готов -> первый present за {0} мс (порог {1} мс); экран показал фото в {2} мс от окна" -f $deltaMs, $MaxOriginalToPresentMs, $firstContentMs)
exit 0
