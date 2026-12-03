; ISCC definitions are supplied by package_windows.ps1 after validating the stage.
#ifdef InstallerSmokeIdentity
  #define SetupAppId "VulkanSceneRenderer.Windows.x64.Smoke"
  #define SetupName "VulkanSceneRenderer Installer Smoke Test"
  #define SetupFolder "VulkanSceneRendererInstallerSmoke"
#else
  #define SetupAppId "VulkanSceneRenderer.Windows.x64"
  #define SetupName "VulkanSceneRenderer"
  #define SetupFolder "VulkanSceneRenderer"
#endif

[Setup]
AppId={#SetupAppId}
AppName={#SetupName}
AppVersion={#PackageVersion}
AppPublisher=VulkanSceneRenderer contributors
AppPublisherURL=https://github.com/semihguresci/VulkanSceneRenderer
DefaultDirName={localappdata}\Programs\{#SetupFolder}
DefaultGroupName={#SetupName}
UsePreviousAppDir=yes
DisableProgramGroupPage=yes
PrivilegesRequired=lowest
ArchitecturesAllowed=x64os
ArchitecturesInstallIn64BitMode=x64os
MinVersion=10.0
UninstallDisplayIcon={app}\VulkanSceneRenderer.exe
CloseApplications=no
RestartApplications=no
OutputDir={#InstallerOutputDirectory}
OutputBaseFilename={#InstallerBaseName}
Compression=lzma2/normal
SolidCompression=yes
WizardStyle=modern
VersionInfoTextVersion={#PackageVersion}

[Files]
Source: "{#StageDirectory}\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs createallsubdirs

[Icons]
Name: "{group}\{#SetupName}"; Filename: "{app}\VulkanSceneRenderer.exe"; WorkingDir: "{app}"
Name: "{group}\Quick Start"; Filename: "{app}\README.md"; WorkingDir: "{app}"

[Code]
function DirectoryHasContents(const Target: String): Boolean;
var
  Entry: TFindRec;
begin
  Result := False;
  if FindFirst(AddBackslash(Target) + '*', Entry) then
  try
    repeat
      if (Entry.Name <> '.') and (Entry.Name <> '..') then
      begin
        Result := True;
        Break;
      end;
    until not FindNext(Entry);
  finally
    FindClose(Entry);
  end;
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
var
  Target, Previous: String;
begin
  Result := '';
  Target := RemoveBackslashUnlessRoot(ExpandFileName(ExpandConstant('{app}')));
  if RegQueryStringValue(HKCU64,
      'Software\Microsoft\Windows\CurrentVersion\Uninstall\{#SetupAppId}_is1',
      'InstallLocation', Previous) then
  begin
    Previous := RemoveBackslashUnlessRoot(ExpandFileName(Previous));
    if CompareText(Previous, Target) <> 0 then
      Result := 'Install upgrades in the existing application directory. Uninstall first to move the application.';
  end else if DirectoryHasContents(Target) then
    Result := 'Choose a new or empty application directory. Keep recipes and capture output in a separate folder.';
end;
