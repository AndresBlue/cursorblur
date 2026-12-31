# Lets cursorblur draw above everything, Start menu and notifications included.
#
# Windows only allows that (UIAccess) to programs that are signed by a trusted certificate and live in Program Files, so:
#   1. cursorblur.exe gets a manifest that asks for UIAccess
#   2. it is signed with a certificate made on the spot. Only this PC trusts it, it is good for code signing only,
#      and its private key is destroyed right after: nothing else can ever be signed with it
#
# The installer runs this, as administrator, when that option is chosen. The exe is replaced only once everything worked.
#
#   .\sign.ps1           sign the cursorblur.exe next to this script
#   .\sign.ps1 -Remove   make this PC stop trusting the certificate
param([switch]$Remove)
$ErrorActionPreference = 'Stop'
$subject = 'CN=CursorBlur (this PC only)'
$exe = Join-Path $PSScriptRoot 'cursorblur.exe'; $new = Join-Path $PSScriptRoot 'cursorblur.new.exe'

function Retry($do) { for ($i = 1; ; $i++) { try { return & $do } catch { if ($i -eq 10) { throw }; Start-Sleep 1 } } } # an antivirus can hold a new exe for a few seconds

Get-ChildItem Cert:\LocalMachine\Root, Cert:\CurrentUser\CA | Where-Object Subject -eq $subject | Remove-Item
if ($Remove) { exit 0 }

try {
    Add-Type -Name Res -Namespace CursorBlur -MemberDefinition @'
[DllImport("kernel32", CharSet = CharSet.Unicode, SetLastError = true)] public static extern IntPtr BeginUpdateResource(string file, bool deleteExisting);
[DllImport("kernel32", SetLastError = true)] public static extern bool UpdateResource(IntPtr h, IntPtr type, IntPtr name, ushort lang, byte[] data, int size);
[DllImport("kernel32", SetLastError = true)] public static extern bool EndUpdateResource(IntPtr h, bool discard);
'@
    $manifest = [Text.Encoding]::UTF8.GetBytes('<assembly xmlns="urn:schemas-microsoft-com:asm.v1" manifestVersion="1.0"><trustInfo xmlns="urn:schemas-microsoft-com:asm.v3"><security><requestedPrivileges><requestedExecutionLevel level="asInvoker" uiAccess="true"/></requestedPrivileges></security></trustInfo></assembly>')
    Retry {
        Copy-Item $exe $new -Force
        $h = [CursorBlur.Res]::BeginUpdateResource($new, $false)
        $ok = [CursorBlur.Res]::UpdateResource($h, [IntPtr]24, [IntPtr]1, 0, $manifest, $manifest.Length) # RT_MANIFEST
        if (-not ([CursorBlur.Res]::EndUpdateResource($h, $false) -and $ok)) { throw 'could not write the manifest' }
    }

    $cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject $subject -CertStoreLocation Cert:\CurrentUser\My -KeyExportPolicy NonExportable -NotAfter (Get-Date).AddYears(20)
    try {
        $root = New-Object Security.Cryptography.X509Certificates.X509Store 'Root', 'LocalMachine'
        $root.Open('ReadWrite'); $root.Add((New-Object Security.Cryptography.X509Certificates.X509Certificate2 (, $cert.RawData))); $root.Close() # public part only
        Retry {
            $sig = Set-AuthenticodeSignature $new $cert -HashAlgorithm SHA256
            if ($sig.Status -ne 'Valid') { throw "signing failed: $($sig.StatusMessage)" }
        }
    } finally {
        Remove-Item "Cert:\CurrentUser\My\$($cert.Thumbprint)" -DeleteKey
        Get-ChildItem Cert:\CurrentUser\CA | Where-Object Subject -eq $subject | Remove-Item # Windows leaves a copy there
    }
    Retry { Move-Item $new $exe -Force }
} catch {
    Get-ChildItem Cert:\LocalMachine\Root | Where-Object Subject -eq $subject | Remove-Item
    Remove-Item $new -Force -ErrorAction SilentlyContinue
    "$_" | Out-File (Join-Path $env:TEMP 'cursorblur-sign.log')
    exit 1
}
