# Installs cursorblur so it can draw above everything, Start menu and notifications included.
#
# Windows only allows that (UIAccess) to programs that are signed by a trusted certificate and live in Program Files, so:
#   1. cursorblur.exe is copied to Program Files, with a manifest that asks for UIAccess
#   2. the copy is signed with a certificate made on the spot. Only this PC trusts it, it is good for code signing only,
#      and its private key is destroyed right after: nothing else can ever be signed with it
#   3. it starts now and at every sign-in
#
#   .\install.ps1              install or update (asks for administrator rights)
#   .\install.ps1 -Uninstall   undo all of the above
param([switch]$Uninstall, [string]$Startup = [Environment]::GetFolderPath('Startup'))
$ErrorActionPreference = 'Stop'
$subject = 'CN=CursorBlur (this PC only)'
$dir = Join-Path $env:ProgramFiles 'CursorBlur'; $exe = Join-Path $dir 'cursorblur.exe'
$link = Join-Path $Startup 'CursorBlur.lnk'; $old = Join-Path $Startup 'cursorblur.exe'

$me = [Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()
if (-not $me.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    $a = "-NoProfile -ExecutionPolicy Bypass -File `"$PSCommandPath`" -Startup `"$Startup`"" + $(if ($Uninstall) { ' -Uninstall' })
    $p = Start-Process powershell.exe -Verb RunAs -ArgumentList $a -Wait -PassThru
    exit $p.ExitCode
}

function Retry($do) { for ($i = 1; ; $i++) { try { return & $do } catch { if ($i -eq 10) { throw }; Start-Sleep 1 } } } # an antivirus can hold a new exe for a few seconds

try {
    Get-Process cursorblur -ErrorAction SilentlyContinue | Stop-Process -Force
    Start-Sleep -Milliseconds 500
    Get-ChildItem Cert:\LocalMachine\Root, Cert:\CurrentUser\CA | Where-Object Subject -eq $subject | Remove-Item
    if ($Uninstall) {
        Remove-Item $link, $old -Force -ErrorAction SilentlyContinue
        if (Test-Path $dir) { Retry { Remove-Item $dir -Recurse -Force } }
        Write-Host 'cursorblur removed.'; exit 0
    }

    New-Item -ItemType Directory -Force $dir | Out-Null
    Add-Type -Name Res -Namespace CursorBlur -MemberDefinition @'
[DllImport("kernel32", CharSet = CharSet.Unicode, SetLastError = true)] public static extern IntPtr BeginUpdateResource(string file, bool deleteExisting);
[DllImport("kernel32", SetLastError = true)] public static extern bool UpdateResource(IntPtr h, IntPtr type, IntPtr name, ushort lang, byte[] data, int size);
[DllImport("kernel32", SetLastError = true)] public static extern bool EndUpdateResource(IntPtr h, bool discard);
'@
    $manifest = [Text.Encoding]::UTF8.GetBytes('<assembly xmlns="urn:schemas-microsoft-com:asm.v1" manifestVersion="1.0"><trustInfo xmlns="urn:schemas-microsoft-com:asm.v3"><security><requestedPrivileges><requestedExecutionLevel level="asInvoker" uiAccess="true"/></requestedPrivileges></security></trustInfo></assembly>')
    Retry {
        Copy-Item (Join-Path $PSScriptRoot 'cursorblur.exe') $exe -Force
        $h = [CursorBlur.Res]::BeginUpdateResource($exe, $false)
        $ok = [CursorBlur.Res]::UpdateResource($h, [IntPtr]24, [IntPtr]1, 0, $manifest, $manifest.Length) # RT_MANIFEST
        if (-not ([CursorBlur.Res]::EndUpdateResource($h, $false) -and $ok)) { throw 'could not write the manifest' }
    }

    $cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject $subject -CertStoreLocation Cert:\CurrentUser\My -KeyExportPolicy NonExportable -NotAfter (Get-Date).AddYears(20)
    try {
        $root = New-Object Security.Cryptography.X509Certificates.X509Store 'Root', 'LocalMachine'
        $root.Open('ReadWrite'); $root.Add((New-Object Security.Cryptography.X509Certificates.X509Certificate2 (, $cert.RawData))); $root.Close() # public part only
        Retry {
            $sig = Set-AuthenticodeSignature $exe $cert -HashAlgorithm SHA256
            if ($sig.Status -ne 'Valid') { throw "signing failed: $($sig.StatusMessage)" }
        }
    } finally {
        Remove-Item "Cert:\CurrentUser\My\$($cert.Thumbprint)" -DeleteKey
        Get-ChildItem Cert:\CurrentUser\CA | Where-Object Subject -eq $subject | Remove-Item # Windows leaves a copy there
    }

    $s = (New-Object -ComObject WScript.Shell).CreateShortcut($link); $s.TargetPath = $exe; $s.Save()
    Remove-Item $old -Force -ErrorAction SilentlyContinue
    explorer.exe $exe # through Explorer, so it doesn't inherit these administrator rights
    Write-Host "cursorblur installed in $dir and running."
} catch {
    if (-not $Uninstall) {
        Get-ChildItem Cert:\LocalMachine\Root | Where-Object Subject -eq $subject | Remove-Item
        if (Test-Path $old) { explorer.exe $old } # back to the copy that was there
    }
    "$_" | Out-File (Join-Path $env:TEMP 'cursorblur-install.log')
    Write-Host "Failed: $_" -ForegroundColor Red; Start-Sleep 6; exit 1
}
