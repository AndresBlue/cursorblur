# Builds cursorblur, its installer and a portable zip, all in dist\. Needs mingw-w64 (gcc) and Inno Setup 6.
param([string]$Version = '1.0.0')
$ErrorActionPreference = 'Stop'
$iscc = "$env:LOCALAPPDATA\Programs\Inno Setup 6\ISCC.exe", "${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe" | Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $iscc) { throw 'Inno Setup 6 is missing: winget install JRSoftware.InnoSetup' }

Push-Location $PSScriptRoot
try {
    New-Item -ItemType Directory -Force dist | Out-Null
    & gcc -O2 -s -mwindows cursorblur.c -o dist\cursorblur.exe -ld3d11 -ldxgi -ldcomp -ldwmapi -lgdi32 -luser32
    if ($LASTEXITCODE) { throw 'gcc failed' }
    & $iscc /Q "/DVersion=$Version" cursorblur.iss
    if ($LASTEXITCODE) { throw 'Inno Setup failed' }
    Compress-Archive dist\cursorblur.exe, README.md, LICENSE "dist\CursorBlur-$Version-portable.zip" -Force
} finally { Pop-Location }
Get-ChildItem $PSScriptRoot\dist
