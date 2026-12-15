# Живая проба «что видит трансляция»: Sunshine захватывает экран не BitBlt'ом,
# а DXGI desktop duplication, и чёрный экран у пользователя есть ТОЛЬКО в потоке
# (duplication-глаз), а на мониторе картинка обновляется сразу. Условия, при
# которых чёрный появляется в жизни, воспроизводятся полностью: сложный альбом
# (тот же генератор, что в realbum-пробе: градиент+диагонали+шум, разный аспект
# и размер - каждое перелистывание перестраивает цепь апскейла) + загрузка GPU
# (пробу запускают фоном, пока агент генерирует ответ, - как в жизни, где чёрный
# усиливался во время генерации). dupprobe.exe пишет CSV кадров дупликации с
# яркостью центра; мерило - ДОЛИТА чёрного: серия >=3 тёмных (<30) подряд внутри
# показа одного фото или перелистывание без единого яркого кадра (в жизни серии
# доходили до 46 кадров ~2 с - это и есть «чёрный экран» в трансляции).
# A/B: -NoFso пишет/снимает AppCompat-флаг ~ DISABLEDXMAXIMIZEDWINDOWEDMODE в
# HKCU Layers для EXE (отключение fullscreen-оптимизаций DWM) - с ним проба
# зелёная (7.46: DWM продвигал окно в легаси-фуллскрин, окно выпадало из
# composition surface, дупликация видела обои/чёрный; __COMPAT_LAYER не работает
# из-за ретаргета запуска в отсоединённый процесс).
# Требует незаблокированного рабочего стола (DuplicateOutput не работает на lock).
# Запускать только под pwsh (как остальные пробы).
[CmdletBinding()]
param(
    [switch]$NoFso,  # A/B: отключение fullscreen-оптимизаций через HKCU Layers
    [switch]$Stress, # GPU-стрессор (compute-спин в dupprobe) вместо живой нейронки
    [ValidateRange(1, 60)] [int]$Keys = 12  # охота за редким: -Keys 24 и больше
)
$ErrorActionPreference = 'Continue'
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8
$repo = Split-Path -Parent $PSScriptRoot
$exe = Join-Path $repo "bin\x64\Release\GMagpie.exe"
if (-not (Test-Path $exe)) { Write-Output "НЕТ СБОРКИ $exe"; exit 2 }

# --- dupprobe.exe: собрать, если исходник свежее бинаря -----------------------
$tmp = Join-Path $env:TEMP 'opencode'
$cpp = Join-Path $PSScriptRoot 'dupprobe.cpp'
$dex = Join-Path $tmp 'dupprobe.exe'
if (-not (Test-Path $dex) -or (Get-Item $cpp).LastWriteTime -gt (Get-Item $dex).LastWriteTime) {
    $vc = 'C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat'
    if (-not (Test-Path $vc)) { Write-Output "НЕТ vcvars64: $vc"; exit 2 }
    cmd /c "`"$vc`" >nul 2>&1 && cl /nologo /EHsc /O2 /W3 /std:c++20 /D_CRT_SECURE_NO_WARNINGS /Fo$tmp\ $cpp /Fe:$dex /link d3d11.lib dxgi.lib" *> (Join-Path $tmp 'dupprobe-build.log')
    if (-not (Test-Path $dex)) { Write-Output "dupprobe.cpp не собрался - $(Join-Path $tmp 'dupprobe-build.log')"; exit 2 }
}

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
public static class D {
    public delegate bool EnumWindowsProc(IntPtr h, IntPtr l);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetClassNameW(IntPtr h, System.Text.StringBuilder s, int n);
    [DllImport("user32.dll")] public static extern bool EnumWindows(EnumWindowsProc cb, IntPtr l);
    [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
    [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
    [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
    [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
    [DllImport("user32.dll")] public static extern void keybd_event(byte vk, byte scan, uint flags, UIntPtr extra);
    public static void Press(byte vk) { keybd_event(vk, 0, 0, UIntPtr.Zero); keybd_event(vk, 0, 2, UIntPtr.Zero); }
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
        // сложный для апскейлера кадр (тот же генератор, что в realbum-пробе):
        // вертикальный градиент + случайные диагонали + шум через LockBits -
        // одноцветные кадры цепь перестраивает мгновенно и чёрного не дождаться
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
            Marshal.Copy(d.Scan0, buf, 0, buf.Length);
            for (int y = 0; y < b.Height; y++) for (int x = 0; x < b.Width; x++) {
                int o = y * stride + x * 3;
                int n = rnd.Next(-24, 25);
                buf[o] = (byte)Math.Clamp(buf[o] + n + x * 24 / Math.Max(1, b.Width), 0, 255);
                buf[o + 1] = (byte)Math.Clamp(buf[o + 1] + n + y * 24 / Math.Max(1, b.Height), 0, 255);
                buf[o + 2] = (byte)Math.Clamp(buf[o + 2] + n, 0, 255);
            }
            Marshal.Copy(buf, 0, d.Scan0, buf.Length);
            b.UnlockBits(d);
        }
    }
}
'@

# --- сложный альбом (кэш realbum-пробы): разный аспект и размер - каждая
# перелистывающая клавиша перестраивает цепь апскейла, как в живом просмотре
$album = Join-Path $tmp 'complex_album'
$genSizes = @(, @(2560, 1440)) + @(, @(1057, 1500)) + @(, @(1920, 1080)) + @(, @(3000, 1690))
$need = $false
foreach ($s in $genSizes) { if (-not (Test-Path -LiteralPath (Join-Path $album ("c_{0}x{1}.png" -f $s[0], $s[1])))) { $need = $true } }
if ($need) {
    if (Test-Path -LiteralPath $album) { Remove-Item -LiteralPath $album -Recurse -Force }
    New-Item -ItemType Directory -Path $album | Out-Null
    foreach ($s in $genSizes) {
        $bmp = New-Object System.Drawing.Bitmap($s[0], $s[1], [System.Drawing.Imaging.PixelFormat]::Format24bppRgb)
        [D]::Complex($bmp, 20261127 + $s[0])
        $bmp.Save((Join-Path $album ("c_{0}x{1}.png" -f $s[0], $s[1])), [System.Drawing.Imaging.ImageFormat]::Png)
        $bmp.Dispose()
    }
}

Get-Process GMagpie -ErrorAction SilentlyContinue | Where-Object { try { $_.Path -like "$repo\bin\*" } catch { $false } } | Stop-Process -Force
Start-Sleep -Milliseconds 500

# отключение fullscreen-оптимизаций: __COMPAT_LAYER не работает (GMagpie ретаргетит
# себя в отсоединённый процесс), поэтому AppCompat-флаг кладём в HKCU-реестр — он
# читается совместером при любом способе запуска; строку про EXE удаляем в финале
$compatPath = 'HKCU:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\AppCompatFlags\Layers'
$compatExe = (Get-Item $exe).FullName
$compatOld = $null
if ($NoFso) {
    if (-not (Test-Path $compatPath)) { New-Item -Path $compatPath -Force | Out-Null }
    $compatOld = (Get-ItemProperty -Path $compatPath -ErrorAction SilentlyContinue).$compatExe
    Set-ItemProperty -Path $compatPath -Name $compatExe -Value '~ DISABLEDXMAXIMIZEDWINDOWEDMODE'
}
function Restore-FsoLayer {
    if ($NoFso) {
        if ($null -eq $compatOld) { Remove-ItemProperty -Path $compatPath -Name $compatExe -ErrorAction SilentlyContinue }
        else { Set-ItemProperty -Path $compatPath -Name $compatExe -Value $compatOld }
    }
}

$csv = Join-Path $tmp 'dup-frames.csv'
Remove-Item $csv -ErrorAction SilentlyContinue
$launched = Start-Process $exe -ArgumentList '--gallery', "`"$album`"" -PassThru
$targetPid = [uint32]$launched.Id
[void][D]::SetProcessDPIAware()

# дупликация стартует сразу и идёт долго: захватывает и старт окна (пока агент
# грузит GPU генерацией токенов), и длинную фазу перелистываний
$probeStart = Get-Date
$dpproc = Start-Process $dex -ArgumentList '--out', "`"$csv`"", '--seconds', '150', $(if ($Stress) { '--stress' }) -PassThru -WindowStyle Hidden `
    -RedirectStandardError (Join-Path $tmp 'dupprobe-run.log')

$out = [IntPtr]::Zero
for ($k = 0; $k -lt 90; $k++) {
    $out = [D]::FindForPid('Window_GMagpie_967EB565-6F73-4E94-AE53-00CC42592A22', $targetPid)
    if ($out -ne [IntPtr]::Zero -and [D]::IsWindowVisible($out)) { break }
    Start-Sleep -Milliseconds 500
}
if ($out -eq [IntPtr]::Zero -or -not [D]::IsWindowVisible($out)) {
    Write-Output 'FAIL-INVALID: НЕТ СЕССИИ'
    Get-Process GMagpie -ErrorAction SilentlyContinue | Where-Object { try { $_.Path -like "$repo\bin\*" } catch { $false } } | Stop-Process -Force
    Restore-FsoLayer
    exit 3
}
# показ принимает клавиши только в фокусе (LL-хук)
[D]::Press(0x12); [void][D]::SetForegroundWindow($out)
Start-Sleep -Milliseconds 400
# стартовый тост (центральный по чужим окнам не относится, но дождёмся покоя)
Start-Sleep -Milliseconds 2500

# читатель CSV прямо во время работы dupprobe (строки флушатся); хвостовые
# неполные строки отбрасывает регулярка
function Get-DupFrames {
    $o = @()
    Get-Content $csv -ErrorAction SilentlyContinue | ForEach-Object {
        if ($_ -match '^(\d+),frame,(\d+),(\d+),(\d+),(-?\d+)$') {
            $o += [pscustomobject]@{ t = [long]$Matches[1]; l = [long]$Matches[2]; d = [long]$Matches[4] }
        }
    }
    $o
}

# эталон: дупликация ОБЯЗАНА отдать яркий кадр фото (сложный кадр ~95-110), пока
# показ стоит; поллинг, а не фиксированное время, - фиксированное ловит стартёровый
# чёрный загрузки модели VSR (7.44). Если яркого кадра так и нет - окно для захвата
# чёрное уже в покое, это и есть баг (в жизни observed on monitor picture is fine)
[D]::Press(0x26)  # present, чтобы дупликация отдала кадр
$baselineTo = -1
$baselineDeadline = (Get-Date).AddSeconds(30)
while ((Get-Date) -lt $baselineDeadline) {
    $brightNow = @(Get-DupFrames | Where-Object { $_.l -ge 95 })
    if ($brightNow.Count -gt 0) { $baselineTo = ($brightNow | Select-Object -Last 1).t; break }
    Start-Sleep -Milliseconds 500
}
if ($baselineTo -lt 0) {
    Write-Output 'FAIL: дупликация так и не увидела яркого кадра - окно чёрное для захвата уже в покое'
    [D]::Press(0x1B)
    Get-Process GMagpie -ErrorAction SilentlyContinue | Where-Object { try { $_.Path -like "$repo\bin\*" } catch { $false } } | Stop-Process -Force
    Restore-FsoLayer
    exit 1
}
Write-Output "эталон: дупликация видит фото (luma>=95) с t=${baselineTo}мс"

# перелистывания - момент, когда в потоке у пользователя чёрный экран; фаза
# длинная, чтобы на неё гарантированно попала загрузка GPU (-Keys N для охоты
# за редким: 24 перелистывания ~53 с фазы)
$keyTimes = @()
for ($k = 0; $k -lt $Keys; $k++) {
    [D]::Press(0x27)  # Right
    $keyTimes += [long](((Get-Date) - $probeStart).TotalMilliseconds)
    Start-Sleep -Milliseconds 2200
}
$keysEnd = ($keyTimes | Measure-Object -Maximum).Maximum
[D]::Press(0x1B)
Start-Sleep -Milliseconds 600
Get-Process GMagpie -ErrorAction SilentlyContinue | Where-Object { try { $_.Path -like "$repo\bin\*" } catch { $false } } | Stop-Process -Force
Wait-Process -Id $dpproc.Id -Timeout 180 -ErrorAction SilentlyContinue
Restore-FsoLayer

if (-not (Test-Path $csv)) { Write-Output 'FAIL-INVALID: dupprobe не написал CSV (заблокирован рабочий стол?)'; exit 3 }
$all = Get-DupFrames
$lostRows = @(Import-Csv $csv | Where-Object { $_.event -in 'lost', 'recreate', 'error' })
if (-not $all) {
    Write-Output 'FAIL-INVALID: дупликация не отдала ни одного кадра'
    $dplog = Join-Path $tmp 'dupprobe-run.log'
    if (Test-Path $dplog) { Get-Content $dplog -Encoding UTF8 | Select-Object -First 5 | ForEach-Object { "  dupprobe: $_" } }
    exit 3
}
Write-Output ("событий lost/recreate/error: {0}" -f @($lostRows).Count)
if ($lostRows) { $lostRows | Select-Object -First 6 | ForEach-Object { "  t={0} {1}" -f $_.t_ms, $_.event } }

# анализ только до последнего нажатия: позже (close-анимация, чужие окна) яркость
# центра не про фото; мерило по-честному - ДОЛИТА чёрного: серия >=3 тёмных подряд
# (~140 мс при ~20 fps дупликации) или перелистывание без единого яркого кадра.
# В A (FSO включён) были серии по 46 кадров - двухсекундный чёрный на всю жизнь фото
$win = @($all | Where-Object { $_.t -ge $baselineTo -and $_.t -le ($keysEnd + 2000) })
$dark = @($win | Where-Object { $_.l -lt 30 })
Write-Output ("кадров в окне анализа: {0}  тёмных (<30): {1}" -f $win.Count, $dark.Count)
# по каждому перелистыванию: был ли хоть один яркий кадр (фото видно захвату) и
# самая длинная серия тёмных подряд внутри показа этого фото
$fail = $false
foreach ($kt in $keyTimes) {
    $seg = @($win | Where-Object { $_.t -ge $kt -and $_.t -le ($kt + 2000) } | Sort-Object t -Unique)
    $sbright = @($seg | Where-Object { $_.l -ge 95 }).Count
    $sdark = @($seg | Where-Object { $_.l -lt 30 }).Count
    $best = 0; $cur = 0
    foreach ($f in $seg) { if ($f.l -lt 30) { $cur++; if ($cur -gt $best) { $best = $cur } } else { $cur = 0 } }
    $flag = if ($sbright -eq 0 -or $best -ge 3) { ' <== ЧЁРНЫЙ' } else { '' }
    if ($sbright -eq 0 -or $best -ge 3) { $fail = $true }
    "  key t=${kt}мс: кадров={0,3} ярких={1,3} тёмных={2,3} макс.серия_тьмы={3}{4}" -f $seg.Count, $sbright, $sdark, $best, $flag
}
if (-not $fail) {
    Write-Output 'PASS: дупликация (глаз Sunshine) не видела чёрного длиной ощутимой для человека'
} else {
    Write-Output 'FAIL: дупликация видит чёрные кадры - баг трансляции воспроизведён локально'
}

# --- детектор мерцания «оригинал ↔ апскейл» (7.48) ----------------------------
# после перелистывания фронтенд показывает оригинал, бэкенд - апскейл; если оба
# продолжают present, дупликация берёт то один, то другой - в потоке видно как
# мерцание резкости. Метрика detail_center (ВЧ-энергия) различает оригинал и
# нейро-апскейл, чередование = осцилляция метрики. Окно анализа - после устаканивания
# перехода (+800 мс), порог - >=6 смен знака с мёртвой зоной (3+ полных цикла A/B/A)
$DEAD = 4
$flickerKeys = @()
foreach ($kt in $keyTimes) {
    $seg = @($win | Where-Object { $_.t -ge ($kt + 800) -and $_.t -le ($kt + 2000) -and $_.l -ge 30 })
    if ($seg.Count -lt 6) { continue }
    $vals = @($seg | ForEach-Object { $_.d })
    $med = [long](($vals | Sort-Object)[[int]($vals.Count / 2)])
    $state = 0; $switches = 0
    foreach ($v in $vals) {
        $delta = $v - $med
        if ([math]::Abs($delta) -lt $DEAD) { continue }
        $s = if ($delta -gt 0) { 1 } else { -1 }
        if ($state -ne 0 -and $s -ne $state) { $switches++ }
        $state = $s
    }
    $mn = ($vals | Measure-Object -Minimum).Minimum
    $mx = ($vals | Measure-Object -Maximum).Maximum
    $tag = if ($switches -ge 6) { ' <== МЕРЦАНИЕ' } else { '' }
    if ($switches -ge 6) { $flickerKeys += $kt }
    "  flicker t=${kt}мс: detail med=$med min=$mn max=$mx смен_знака=$switches$tag"
}
if ($fail) { exit 1 }
if ($flickerKeys.Count -gt 0) {
    Write-Output ("FLICKER: мерцание оригинал<->апскейл на {0} из {1} перелистываний" -f $flickerKeys.Count, $keyTimes.Count)
    exit 4
}
Write-Output 'PASS: мерцания detail-метрики тоже нет'
exit 0
