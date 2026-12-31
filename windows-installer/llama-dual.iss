; Inno Setup script for Provision LLM Engine -- Windows port of docker-dual.
; Bundles llama-server (CUDA+Vulkan), all runtime DLLs, models.ini and the
; launcher into a single Setup.exe.  No model weights: the installed server
; starts without models; they are added from the admin panel, dropped into
; %ProgramData%\ProvisionLLM\models\local, or named in models.ini.
; Compile with:
;   "C:\Program Files (x86)\Inno Setup 6\ISCC.exe" llama-dual.iss
; Requires the payload\ folder produced by build-payload.ps1.

; Define "Trial" on the ISCC command line for the payload of
; build-payload.ps1 -Trial (license with the request-limited trial fallback):
;   ISCC.exe /DTrial llama-dual.iss
; The user sees the same installer either way (name, folder, Setup.exe name):
; the trial is a license state, shown by the server, not a separate product.
#ifdef Trial
  ; The AppId of the earlier "(Trial)" installers, so they upgrade in place.
  #define AppGuid        "{9A1B7C42-5E3D-4F18-A2C6-7B9D0E4A1F35}"
#else
  #define AppGuid        "{8F3C6A21-7B4D-4E92-9C1A-2D5E7A9B0C13}"
#endif
#define MyAppName        "Provision LLM Engine"
#define OutBaseName      "ProvisionLLMEngine-Setup"
#define MyAppDirName     "Provision LLM Engine"
; The version is the first line of provision-version.txt at the repo root,
; which provision-server reports in GET /health too: change it there only.
#define VersionFile      FileOpen(AddBackslash(SourcePath) + "..\provision-version.txt")
#if !VersionFile
  #error ..\provision-version.txt not found
#endif
#define MyAppVersion     Trim(FileRead(VersionFile))
#expr FileClose(VersionFile)
#if MyAppVersion == ""
  #error provision-version.txt: no version on its first line
#endif
#define MyAppPublisher   "Provision"
#define MyAppExeName     "ProvisionLLM_launcher.bat"

[Setup]
; A fresh GUID identifies this app for upgrades/uninstall. Keep it stable
; across versions so installs upgrade in place instead of stacking.
AppId={{#AppGuid}
AppName={#MyAppName}
AppVersion={#MyAppVersion}
; also the file version of Setup.exe (Properties -> Details)
VersionInfoVersion={#MyAppVersion}
AppPublisher={#MyAppPublisher}
DefaultDirName={autopf}\{#MyAppDirName}
DefaultGroupName={#MyAppName}
DisableProgramGroupPage=yes
; Program Files and %ProgramData% -> needs elevation.
PrivilegesRequired=admin
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
OutputBaseFilename={#OutBaseName}
SetupIconFile=favicon.ico
; No models inside, so one Setup.exe (no disk spanning, no .bin slices).
Compression=lzma2/normal
SolidCompression=yes
WizardStyle=modern
DirExistsWarning=no
UninstallDisplayName={#MyAppName}

[Languages]
Name: "en"; MessagesFile: "compiler:Default.isl"
Name: "ru"; MessagesFile: "compiler:Languages\Russian.isl"

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"; Flags: unchecked

[Dirs]
; The license state (license.lic, counter.dat and its ledger) lives directly
; in this folder.  The server replaces those files through a temp file and a
; rename, which needs the right to delete the old file; with the access list
; inherited from %ProgramData% only the account that created a file has it,
; so under any other account (or after a first start from an elevated Setup,
; which leaves the files to the Administrators) every counted request failed
; with counter_io_error.  Users-modify on the folder is inherited by these
; files, the existing ones too: Setup sets it on a folder that is already
; there, so an upgrade repairs an older install.  admin\ keeps the protected
; access list the server gives it (nothing is inherited from here), so the
; admin key stays with the account that started the server first.
Name: "{commonappdata}\ProvisionLLM"; Permissions: users-modify; Flags: uninsneveruninstall
; Model storage, shared by every account that runs the launcher and kept on
; uninstall (downloaded models can be many GB): models\ holds the files
; models.ini names, hf\ the admin panel downloads (LLAMA_CACHE), local\ the
; uploads and dropped-in files (--models-dir).
Name: "{commonappdata}\ProvisionLLM\models"; Permissions: users-modify; Flags: uninsneveruninstall
Name: "{commonappdata}\ProvisionLLM\models\hf"; Permissions: users-modify; Flags: uninsneveruninstall
Name: "{commonappdata}\ProvisionLLM\models\local"; Permissions: users-modify; Flags: uninsneveruninstall

[Files]
Source: "payload\*"; DestDir: "{app}"; \
    Flags: ignoreversion recursesubdirs createallsubdirs
; The preset the server reads: created once, never overwritten or removed, so
; an upgrade or an uninstall keeps the operator's edits.  The copy in {app}
; stays the default.
Source: "payload\models.ini"; DestDir: "{commonappdata}\ProvisionLLM"; \
    Permissions: users-modify; Flags: onlyifdoesntexist uninsneveruninstall

[Icons]
; Start-menu shortcut to the launcher (opens a console window with logs).
Name: "{group}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"; \
    WorkingDir: "{app}"; IconFilename: "{app}\favicon.ico"
; Start-menu shortcut that opens the WebUI in the default browser.
Name: "{group}\{#MyAppName} WebUI"; Filename: "{app}\Open-WebUI.url"
; Admin panel (models: download, upload, settings) and its key, which the
; server generates on its first start.
Name: "{group}\{#MyAppName} Admin panel"; Filename: "{app}\Open-Admin.url"
Name: "{group}\{#MyAppName} Admin key"; Filename: "{win}\notepad.exe"; \
    Parameters: """{commonappdata}\ProvisionLLM\admin\admin.key"""
; Where to drop .gguf files, and the preset.
Name: "{group}\{#MyAppName} Models folder"; Filename: "{commonappdata}\ProvisionLLM\models\local"
Name: "{group}\{#MyAppName} models.ini"; Filename: "{win}\notepad.exe"; \
    Parameters: """{commonappdata}\ProvisionLLM\models.ini"""
; Uninstaller entry.
Name: "{group}\Uninstall {#MyAppName}"; Filename: "{uninstallexe}"
; Optional desktop icon.
Name: "{autodesktop}\{#MyAppName}"; Filename: "{app}\{#MyAppExeName}"; \
    WorkingDir: "{app}"; IconFilename: "{app}\favicon.ico"; \
    Tasks: desktopicon

[Run]
; Offer to start the server right after install.
Filename: "{app}\{#MyAppExeName}"; Description: "Start {#MyAppName} now"; \
    WorkingDir: "{app}"; Flags: postinstall nowait skipifsilent

[UninstallDelete]
; Leave nothing behind under {app} (models\ only exists when an upgrade could
; not move the files of an older installer, see MoveBundledModels).  The data
; in %ProgramData%\ProvisionLLM (models, license, admin state) stays.
Type: filesandordirs; Name: "{app}\models"
Type: dirifempty; Name: "{app}"

[Code]
function InitializeSetup(): Boolean;
var
  DriverPresent: Boolean;
begin
  // nvcuda.dll ships with the NVIDIA driver, not with us.  Warn early if
  // it's missing rather than letting llama-server fall back to CPU silently.
  DriverPresent := FileExists(ExpandConstant('{sys}\nvcuda.dll'));
  if not DriverPresent then
  begin
    if MsgBox('NVIDIA driver (nvcuda.dll) was not found.' + #13#10 +
              'LlamaDual needs a recent NVIDIA driver for GPU acceleration.' + #13#10 +
              'You can continue, but it will run on CPU only (very slow for 7B).' + #13#10#13#10 +
              'Continue anyway?', mbConfirmation, MB_YESNO) = IDNO then
    begin
      Result := False;
      Exit;
    end;
  end;
  Result := True;
end;

// Earlier installers shipped the two default models in {app}\models and
// pointed models.ini there.  The preset now reads them from
// %ProgramData%\ProvisionLLM\models (same ./models/<file> path: the launcher
// starts the server in %ProgramData%\ProvisionLLM), so an upgrade moves them
// over instead of losing them: a rename on the same volume, a copy otherwise.
// A file of that name already there wins; the old one stays, and the
// uninstaller removes it with {app}\models.
procedure MoveBundledModels();
var
  SrcDir, DstDir, Src, Dst: String;
  FindRec: TFindRec;
begin
  SrcDir := ExpandConstant('{app}\models');
  DstDir := ExpandConstant('{commonappdata}\ProvisionLLM\models');
  if not DirExists(SrcDir) then
    Exit;
  if FindFirst(SrcDir + '\*.gguf', FindRec) then
  begin
    try
      repeat
        if FindRec.Attributes and FILE_ATTRIBUTE_DIRECTORY = 0 then
        begin
          Src := SrcDir + '\' + FindRec.Name;
          Dst := DstDir + '\' + FindRec.Name;
          if FileExists(Dst) then
            Log('Not moving ' + Src + ': ' + Dst + ' exists')
          else if RenameFile(Src, Dst) then
            Log('Moved ' + Src + ' to ' + Dst)
          else if CopyFile(Src, Dst, True) then
          begin
            DeleteFile(Src);
            Log('Copied ' + Src + ' to ' + Dst);
          end
          else
            Log('Could not move ' + Src + ' to ' + Dst);
        end;
      until not FindNext(FindRec);
    finally
      FindClose(FindRec);
    end;
  end;
  // removes the directory only when nothing is left in it
  RemoveDir(SrcDir);
end;

procedure CurStepChanged(CurStep: TSetupStep);
begin
  if CurStep = ssPostInstall then
    MoveBundledModels();
end;
