; The installer. package.ps1 builds it.
[Setup]
AppId=CursorBlur
AppName=CursorBlur
AppVersion={#Version}
AppPublisher=AndresBlue
AppPublisherURL=https://github.com/AndresBlue/cursorblur
; Fixed: Windows only gives UIAccess to programs in Program Files
DefaultDirName={autopf}\CursorBlur
DisableDirPage=yes
DisableProgramGroupPage=yes
PrivilegesRequired=admin
UsedUserAreasWarning=no
; 1703, the first with per-monitor DPI awareness v2
MinVersion=10.0.15063
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
CloseApplications=no
UninstallDisplayIcon={app}\cursorblur.exe
OutputDir=dist
OutputBaseFilename=CursorBlur-{#Version}-setup
SolidCompression=yes
WizardStyle=modern

[Languages]
Name: en; MessagesFile: compiler:Default.isl
Name: es; MessagesFile: compiler:Languages\Spanish.isl

[CustomMessages]
en.Above=Blur over the Start menu, notifications and other system panels too
es.Above=Difuminar también sobre el menú Inicio, las notificaciones y otros paneles del sistema
en.AboveGroup=Windows only lets signed programs draw there. This creates a certificate that only this PC trusts, signs CursorBlur with it and destroys its private key:
es.AboveGroup=Windows solo deja dibujar ahí a programas firmados. Esto crea un certificado en el que solo confía este PC, firma CursorBlur con él y destruye su clave privada:
en.SignFailed=CursorBlur could not be signed, so it won't blur over system panels. Everything else works.
es.SignFailed=No se pudo firmar CursorBlur, así que no difuminará sobre los paneles del sistema. Todo lo demás funciona.

[Tasks]
Name: startup; Description: "{cm:AutoStartProgram,CursorBlur}"
Name: above; Description: "{cm:Above}"; GroupDescription: "{cm:AboveGroup}"; Flags: unchecked

[InstallDelete]
; The first one is from install.ps1, which this installer replaces
Type: files; Name: "{userstartup}\CursorBlur.lnk"
Type: files; Name: "{autostartup}\CursorBlur.lnk"

[Files]
Source: "dist\cursorblur.exe"; DestDir: "{app}"; Flags: ignoreversion
Source: "sign.ps1"; DestDir: "{app}"; Flags: ignoreversion
Source: "LICENSE"; DestDir: "{app}"; Flags: ignoreversion

[Icons]
Name: "{autoprograms}\CursorBlur"; Filename: "{app}\cursorblur.exe"
Name: "{autostartup}\CursorBlur"; Filename: "{app}\cursorblur.exe"; Tasks: startup

[Run]
; shellexec: a program with UIAccess can't be started any other way
Filename: "{app}\cursorblur.exe"; Description: "{cm:LaunchProgram,CursorBlur}"; Flags: shellexec nowait postinstall

[Code]
procedure StopCursorBlur;
var
  Code: Integer;
begin
  // It has no window to close. Windows brings its own cursor back.
  Exec(ExpandConstant('{sys}\taskkill.exe'), '/F /IM cursorblur.exe', '', SW_HIDE, ewWaitUntilTerminated, Code);
  Sleep(500);
end;

function RunSign(const Args: String): Boolean;
var
  Code: Integer;
begin
  Result := Exec(ExpandConstant('{sys}\WindowsPowerShell\v1.0\powershell.exe'),
    '-NoProfile -ExecutionPolicy Bypass -File "' + ExpandConstant('{app}\sign.ps1') + '" ' + Args,
    '', SW_HIDE, ewWaitUntilTerminated, Code) and (Code = 0);
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
begin
  StopCursorBlur;
  Result := '';
end;

procedure CurStepChanged(CurStep: TSetupStep);
begin
  if CurStep <> ssPostInstall then
    exit;
  if not WizardIsTaskSelected('above') then
    RunSign('-Remove')
  else if not RunSign('') then
    SuppressibleMsgBox(CustomMessage('SignFailed'), mbError, MB_OK, IDOK);
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
begin
  if CurUninstallStep = usUninstall then
  begin
    StopCursorBlur;
    RunSign('-Remove');
  end;
end;
