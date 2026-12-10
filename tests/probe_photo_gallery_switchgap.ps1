# Проверка «содержимое не пропадает при смене апскейлера» (Num6) внутри идущего
# показа. Красное фото (>= экрана, без апскейла): Num6 -> ACNet (быстрая цепь),
# ещё Num6 -> VSR (долгая загрузка модели ~2 с). Вердикт FAIL, если после переключений
# были кадры без содержимого или содержимое не вернулось за 12 с. Логи: что строил бэкенд.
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
$drawDeps = 'System.Private.Windows.GdiPlus.dll', 'System.Private.Windows.Core.dll', 'System.Drawing.Primitives.dll' |
    ForEach-Object { Join-Path (Split-Path $drawCommon) $_ } | Where-Object { Test-Path $_ }
Add-Type -Language CSharp -ReferencedAssemblies (@($drawCommon) + $drawDeps) -TypeDefinition @'
using System;
using System.Drawing;
using System.Drawing.Imaging;
using System.Runtime.InteropServices;
public static class D {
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
    // numpad-цифры: со скан-кодом и флагом extended, чтобы не зависеть от NumLock
    public static void PressNumpad6() { keybd_event(0x66, 0x4C, 0x1, UIntPtr.Zero); keybd_event(0x66, 0x4C, 0x3, UIntPtr.Zero); }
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
    public static string Analyze(Bitmap src) {
        var small = new Bitmap(320, 180, PixelFormat.Format24bppRgb);
        using (var g = Graphics.FromImage(small)) {
            g.InterpolationMode = System.Drawing.Drawing2D.InterpolationMode.Bilinear;
            g.DrawImage(src, 0, 0, 320, 180);
        }
        var d = small.LockBits(new Rectangle(0, 0, 320, 180), ImageLockMode.ReadOnly, PixelFormat.Format24bppRgb);
        int red = 0, bright = 0;
        byte[] buf = new byte[Math.Abs(d.Stride) * 180];
        Marshal.Copy(d.Scan0, buf, 0, buf.Length);
        for (int y = 0; y < 180; y++) for (int x = 0; x < 320; x++) {
            int o = y * d.Stride + x * 3;
            int b = buf[o], gg = buf[o + 1], r = buf[o + 2];
            if (r + gg + b > 90) bright++;
            if (r > 80 && r > b + 30 && r > gg + 30) red++;
        }
        small.UnlockBits(d); small.Dispose(); src.Dispose();
        return "red=" + red + " bright=" + bright;
    }
}
'@
$album = Join-Path $env:TEMP "opencode\switchgap_album"
if (Test-Path $album) { Remove-Item -LiteralPath $album -Recurse -Force }
New-Item -ItemType Directory -Path $album | Out-Null
$bmp = New-Object System.Drawing.Bitmap(2560, 1440)
$g = [System.Drawing.Graphics]::FromImage($bmp)
$g.Clear([System.Drawing.Color]::FromArgb(255, 220, 20, 60)); $g.Dispose()
$bmp.Save((Join-Path $album 'a_red_wide.png'), [System.Drawing.Imaging.ImageFormat]::Png)
$bmp.Dispose()
$ours = Get-Process GMagpie -ErrorAction SilentlyContinue | Where-Object { try { $_.Path -like "$repo\bin\*" } catch { $false } }
if ($ours) { $ours | Stop-Process -Force; Start-Sleep -Seconds 2 }
$launchTime = Get-Date
$launched = Start-Process $exe -ArgumentList '--gallery', "`"$album`"" -PassThru
$targetPid = [uint32]$launched.Id
[void][D]::SetProcessDPIAware()
$out = [IntPtr]::Zero
for ($i = 0; $i -lt 30; $i++) { Start-Sleep -Seconds 1; $out = [D]::FindForPid('Window_Magpie_967EB565-6F73-4E94-AE53-00CC42592A22', $targetPid); if ($out -ne [IntPtr]::Zero) { break } }
if ($out -eq [IntPtr]::Zero) {
    Write-Output 'НЕТ СЕССИИ'
    Get-Process GMagpie -ErrorAction SilentlyContinue | Where-Object { try { $_.Path -like "$repo\bin\*" } catch { $false } } | Stop-Process -Force
    exit 2
}
Start-Sleep -Seconds 7   # показ сел (первый кадр + VSR)
[D]::Press(0x12); [void][D]::SetForegroundWindow($out)
Start-Sleep -Milliseconds 400
$rect = New-Object 'D+RECT'
[void][D]::GetWindowRect($out, [ref]$rect)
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
function Snap() { $script:frames += [pscustomobject]@{ t = [int](Get-Date).Subtract($t0).TotalMilliseconds; s = [D]::Analyze((Grab)) } }
# падение GMagpie в середине серии иначе выглядит как «содержимое пропало»
function Assert-Alive([string]$where) {
    $alive = Get-Process GMagpie -ErrorAction SilentlyContinue | Where-Object { try { $_.Path -like "$repo\bin\*" } catch { $false } }
    if (-not $alive) {
        Write-Output "FAIL-INVALID: GMagpie упал ($where); смотри журнал приложений, событие 1000"
        exit 3
    }
}
Snap
[D]::PressNumpad6()   # открыть меню апскейлеров
Start-Sleep -Milliseconds 500
[D]::Press(0x28)      # вниз - следующий пункт (ACNet)
Start-Sleep -Milliseconds 200
[D]::Press(0x0D)      # Enter - применить
$deadline = (Get-Date).AddSeconds(6)
$stable = 0
$firstSwitchEnd = -1
while ((Get-Date) -lt $deadline) {
    if ($script:frames.Count % 6 -eq 0) { Assert-Alive 'в серии переключения 1' }
    Snap
    $last = $frames[-1].s
    if ($last -match 'red=(\d+)' -and [int]$Matches[1] -gt 5000) { $stable++; if ($stable -ge 3) { break } } else { $stable = 0 }
    Start-Sleep -Milliseconds 100
}
$firstSwitchEnd = $frames.Count   # сюда помечены кадры первой серии
Snap
[D]::PressNumpad6()   # меню
Start-Sleep -Milliseconds 500
[D]::Press(0x28)      # вниз (оборачивается обратно на VSR - долгая загрузка модели)
Start-Sleep -Milliseconds 200
[D]::Press(0x0D)
$deadline = (Get-Date).AddSeconds(12)
$stable = 0
$switch2Recovered = $false
while ((Get-Date) -lt $deadline) {
    if ($script:frames.Count % 6 -eq 0) { Assert-Alive 'в серии переключения 2' }
    Snap
    $last = $frames[-1].s
    if ($last -match 'red=(\d+)' -and [int]$Matches[1] -gt 5000) { $stable++; if ($stable -ge 3) { $switch2Recovered = $true; break } } else { $stable = 0 }
    Start-Sleep -Milliseconds 100
}
[D]::Press(0x1B); Start-Sleep -Milliseconds 600; [D]::Press(0x1B)
Start-Sleep -Seconds 2
Get-Process GMagpie -ErrorAction SilentlyContinue | Where-Object { try { $_.Path -like "$repo\bin\*" } catch { $false } } | Stop-Process -Force
Write-Output '--- кадры ---'
foreach ($f in $frames) { Write-Output ("{0,6} мс {1}" -f $f.t, $f.s) }
Write-Output '--- лог переключений ---'
Get-Content $logFile -Encoding UTF8 | Where-Object { $_ -match '^(\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}\.\d{3})\|' -and [datetime]::ParseExact($Matches[1],'yyyy-MM-dd HH:mm:ss.fff',[cultureinfo]::InvariantCulture) -gt $launchTime } |
    Where-Object { $_ -match 'модель|перестройка цепи|RestartWith|цепь|First frontend|Scaling output shown|загрузка' } |
    Select-Object -First 40 | ForEach-Object { $_.Substring(0,[Math]::Min(130,$_.Length)) }
# вердикт: показываемое фото обязано оставаться на экране всё время перестройки цепи
$blank = @($frames | Select-Object -Skip $firstSwitchEnd | Where-Object { $_.s -match 'red=(\d+)' -and [int]$Matches[1] -le 5000 })
Write-Output '--- итог ---'
if (-not $switch2Recovered) {
    Write-Output 'FAIL: после возврата на VSR содержимое не вернулось за 12 с'
    exit 1
}
if ($blank.Count -gt 0) {
    Write-Output ("FAIL: без содержимого {0} из {1} кадров после переключений" -f $blank.Count, ($frames.Count - $firstSwitchEnd))
    exit 1
}
Write-Output ("PASS: содержимое не пропадало (пустых кадров: 0 из {0})" -f ($frames.Count - $firstSwitchEnd))
exit 0
