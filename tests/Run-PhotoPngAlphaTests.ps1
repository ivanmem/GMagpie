#Requires -Version 7.0
# Интеграционный тест прозрачного PNG: WinRT-декодер + общий с продакшеном композит.
param([string]$Output)
$ErrorActionPreference = 'Stop'
$repo = Split-Path $PSScriptRoot -Parent
if (!$Output) { $Output = Join-Path $repo 'obj/tests/photo-png-alpha' }
New-Item -ItemType Directory -Path $Output -Force | Out-Null
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio/Installer/vswhere.exe'
$vs = & $vswhere -latest -products * -requires Microsoft.Component.MSBuild -property installationPath | Select-Object -First 1
Import-Module (Join-Path $vs 'Common7/Tools/Microsoft.VisualStudio.DevShell.dll')
Enter-VsDevShell -VsInstallPath $vs -SkipAutomaticLocation -DevCmdArguments '-arch=x64 -host_arch=x64' | Out-Null
if (!$env:WindowsSdkDir -or !$env:WindowsSDKVersion) {
    throw 'Windows SDK is not available in the developer environment.'
}
$cppwinrt = Join-Path $env:WindowsSdkDir "Include/$env:WindowsSDKVersion/cppwinrt"
& cl.exe /nologo /std:c++20 /EHsc /utf-8 /MT /O2 /W4 /WX "/I$cppwinrt" "/I$repo/src/GMagpie.Core/include" `
    (Join-Path $PSScriptRoot 'PhotoPngAlphaTests.cpp') "/Fe:$Output/PhotoPngAlphaTests.exe" "/Fo:$Output/PhotoPngAlphaTests.obj" `
    /link WindowsApp.lib
if ($LASTEXITCODE) { throw 'PNG alpha integration test compilation failed.' }
& (Join-Path $Output 'PhotoPngAlphaTests.exe')
if ($LASTEXITCODE) { throw 'PNG alpha integration test failed.' }
