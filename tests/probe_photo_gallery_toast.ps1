# Живая проба «тост галереи в правом нижнем углу»: после удаления (Delete) тост
# TeachingTip рисовался по центру кадра - поверх фотографии, посреди изображения.
# Тост - окно класса Magpie_Toast (нулевого размера, его левый верхний угол и есть
# точка-якорь, вокруг которой TeachingTip центрирует пузырёк). Мерило: якорь окна
# тоста лежит в правой нижней четверти кадра вывода, а не по центру.
# Запускать только под pwsh (как остальные пробы).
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
using System.Runtime.InteropServices;
public static class T {
    public delegate bool EnumWindowsProc(IntPtr h, IntPtr l);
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
    // окно по классу И PID запущенного процесса (чужая сессия GMagpie не помешает)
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
}
'@

# магентовый альбом из двух кадров: Delete забирает первый, показ не останавливается
$album = Join-Path $env:TEMP 'opencode\toast_album'
if (Test-Path -LiteralPath $album) { Remove-Item -LiteralPath $album -Recurse -Force }
New-Item -ItemType Directory -Path $album | Out-Null
foreach ($name in 'a_magenta.png', 'b_magenta.png') {
    $bmp = New-Object System.Drawing.Bitmap(1280, 800)
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.Clear([System.Drawing.Color]::FromArgb(255, 0, 255))
    $g.Dispose()
    $bmp.Save((Join-Path $album $name), [System.Drawing.Imaging.ImageFormat]::Png)
    $bmp.Dispose()
}

Get-Process GMagpie -ErrorAction SilentlyContinue | Where-Object { try { $_.Path -like "$repo\bin\*" } catch { $false } } | Stop-Process -Force
Start-Sleep -Milliseconds 500
$launched = Start-Process $exe -ArgumentList '--gallery', "`"$album`"" -PassThru
$targetPid = [uint32]$launched.Id
[void][T]::SetProcessDPIAware()

$out = [IntPtr]::Zero
for ($i = 0; $i -lt 60; $i++) {
    $out = [T]::FindForPid('Window_GMagpie_967EB565-6F73-4E94-AE53-00CC42592A22', $targetPid)
    if ($out -ne [IntPtr]::Zero -and [T]::IsWindowVisible($out)) { break }
    Start-Sleep -Milliseconds 500
}
if ($out -eq [IntPtr]::Zero -or -not [T]::IsWindowVisible($out)) {
    Write-Output 'НЕТ СЕССИИ'
    Get-Process GMagpie -ErrorAction SilentlyContinue | Where-Object { try { $_.Path -like "$repo\bin\*" } catch { $false } } | Stop-Process -Force
    exit 2
}
# хук галереии слушает клавиши только пока показ в фокусе
[T]::Press(0x12); [void][T]::SetForegroundWindow($out)
Start-Sleep -Milliseconds 400
# стартовый тост (если какой-то появился) ждём пока погаснет - иначе замерем его
$deadline = (Get-Date).AddSeconds(5)
while ((Get-Date) -lt $deadline -and [T]::FindForPid('Magpie_Toast', $targetPid) -ne [IntPtr]::Zero) {
    Start-Sleep -Milliseconds 300
}

[T]::Press(0x2D)   # Delete: файл в корзину, тост «удалено»
$toast = [IntPtr]::Zero
$deadline = (Get-Date).AddSeconds(6)
while ((Get-Date) -lt $deadline) {
    $toast = [T]::FindForPid('Magpie_Toast', $targetPid)
    if ($toast -ne [IntPtr]::Zero) { break }
    $alive = Get-Process GMagpie -ErrorAction SilentlyContinue | Where-Object { try { $_.Path -like "$repo\bin\*" } catch { $false } }
    if (-not $alive) { Write-Output 'FAIL-INVALID: GMagpie упал после Delete'; exit 3 }
    Start-Sleep -Milliseconds 100
}
if ($toast -eq [IntPtr]::Zero) {
    Write-Output 'FAIL-INVALID: окно тоста (Magpie_Toast) так и не появилось'
    [T]::Press(0x1B); Start-Sleep -Milliseconds 600
    Get-Process GMagpie -ErrorAction SilentlyContinue | Where-Object { try { $_.Path -like "$repo\bin\*" } catch { $false } } | Stop-Process -Force
    exit 3
}
# тост открывается на центральном якоре и переставляется на правый нижний в первых
# кадрах (LayoutUpdated/наблюдатель) - берём ПОСЛЕДНЕЕ значение за время его жизни,
# иначе проба мерит промежуточное состояние
$tr = New-Object 'T+RECT'
$have = $false
$sampleDeadline = (Get-Date).AddMilliseconds(1500)
while ((Get-Date) -lt $sampleDeadline) {
    $cur = [T]::FindForPid('Magpie_Toast', $targetPid)
    if ($cur -ne [IntPtr]::Zero) {
        $r = New-Object 'T+RECT'
        if ([T]::GetWindowRect($cur, [ref]$r)) { $tr = $r; $have = $true }
    }
    Start-Sleep -Milliseconds 100
}
if (-not $have) {
    Write-Output 'FAIL-INVALID: окно тоста исчезло до замеров'
    Get-Process GMagpie -ErrorAction SilentlyContinue | Where-Object { try { $_.Path -like "$repo\bin\*" } catch { $false } } | Stop-Process -Force
    exit 3
}
$or = New-Object 'T+RECT'; [void][T]::GetWindowRect($out, [ref]$or)
$w = $or.r - $or.l; $h = $or.b - $or.t
$rx = ($tr.l - $or.l) / $w
$ry = ($tr.t - $or.t) / $h
Write-Output ("кадр вывода: {0},{1} {2}x{3}" -f $or.l, $or.t, $w, $h)
Write-Output ("якорь тоста: {0},{1}  (доли кадра: x={2:N2} y={3:N2})" -f $tr.l, $tr.t, $rx, $ry)
[T]::Press(0x1B); Start-Sleep -Milliseconds 600
Get-Process GMagpie -ErrorAction SilentlyContinue | Where-Object { try { $_.Path -like "$repo\bin\*" } catch { $false } } | Stop-Process -Force

# якорь - центр пузырька; право-нижний якорь даёт x~0.9 y~0.9, центральный - x~0.5
if ($rx -ge 0.6 -and $ry -ge 0.6) {
    Write-Output 'PASS: тост в правой нижней части кадра'
    exit 0
}
Write-Output 'FAIL: тост по центру кадра (перекрывает фотографию)'
exit 1
