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

; Preview paths are shared by upgrade protection and obsolete-file retirement.
#dim RoboticsPreviewPaths[7] {"bimroboticssim.exe", "bimroboticsnavmap.exe", "bimroboticscollision.exe", "bimroboticsdataset.exe", "docs/bim-robotics-preview.md", "tools/robotics_preview_dataset.py", "tests/fixtures/robotics/doorway.ifc"}
#define KnownPreviewPaths "|"
#define StagedPreviewPaths ""
#define PreviewPathIndex
#sub CollectPreviewPath
  #define CurrentPreviewPath RoboticsPreviewPaths[PreviewPathIndex]
  #expr KnownPreviewPaths = KnownPreviewPaths + CurrentPreviewPath + "|"
  #if FileExists(AddBackslash(StageDirectory) + CurrentPreviewPath)
    #expr StagedPreviewPaths = StagedPreviewPaths + CurrentPreviewPath + "|"
  #endif
#endsub
#for {PreviewPathIndex = 0; PreviewPathIndex < DimOf(RoboticsPreviewPaths); PreviewPathIndex++} CollectPreviewPath

; Embed the staged file names so uninstall can identify the current FFmpeg payload.
#define FfmpegEvidenceInstallPath "third_party_licenses\ffmpeg"
#define FfmpegEvidenceMask AddBackslash(StageDirectory) + FfmpegEvidenceInstallPath + "\*"
#define public StagedFfmpegEvidenceNames "|"
#define public EvidenceFindHandle
#define EvidenceFindResult
#sub CollectFfmpegEvidence
  #define EvidenceName FindGetFileName(EvidenceFindHandle)
  #expr StagedFfmpegEvidenceNames = StagedFfmpegEvidenceNames + LowerCase(EvidenceName) + "|"
#endsub
#for {EvidenceFindHandle = EvidenceFindResult = FindFirst(FfmpegEvidenceMask, faReadOnly | faHidden | faSysFile); EvidenceFindResult; EvidenceFindResult = FindNext(EvidenceFindHandle)} CollectFfmpegEvidence
#if EvidenceFindHandle
  #expr FindClose(EvidenceFindHandle)
#endif

#if FileExists(AddBackslash(StageDirectory) + "vulkan-1.dll")
  #define StagedAppLocalVulkan "True"
#else
  #define StagedAppLocalVulkan "False"
#endif

[Setup]
AppId={#SetupAppId}
SetupMutex={#SetupAppId}.Setup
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
const
  DirectoryAttribute = $10;
  ReparsePointAttribute = $400;
  InvalidFileAttributes = $FFFFFFFF;
  FileNotFound = 2;
  PathNotFound = 3;
  MaxManifestBytes = 1024 * 1024;
  ShaderDirectory = 'spv_shaders/';
  FfmpegEvidenceDirectory = 'third_party_licenses/ffmpeg/';
  RendererName = 'vulkanscenerenderer.exe';
  VulkanLoaderName = 'vulkan-1.dll';
  VulkanLoaderBackupName = 'vulkan-1.dll.container-upgrade';
  IncomingHasAppLocalVulkan = {#StagedAppLocalVulkan};
  PreviewPaths = '{#KnownPreviewPaths}';
  IncomingPreviewPaths = '{#StagedPreviewPaths}';
  IncomingFfmpegEvidenceNames = '{#StringChange(StagedFfmpegEvidenceNames, "'", "''")}';

type
  TRuntimeHash = record
    Name, Hash: String;
  end;
  TRuntimeHashes = array of TRuntimeHash;

var
  UpgradeDirectory: String;
  PreviousRuntime: TRuntimeHashes;
  StagedVulkanLoader: String;
  PreservedPreviewDirectory: String;
  PreservedPreviewFiles: TArrayOfString;
  PreservedFfmpegDirectory: String;
  PreservedFfmpegFiles: TArrayOfString;

function ReadPathAttributes(const Path: String): Cardinal;
  external 'GetFileAttributesW@kernel32.dll stdcall';

function PlainDirectoryTree(Path: String): Boolean;
var
  Attributes: Cardinal;
  Parent: String;
begin
  Result := False;
  repeat
    Attributes := ReadPathAttributes(Path);
    if (Attributes = InvalidFileAttributes) or
        ((Attributes and (DirectoryAttribute or ReparsePointAttribute)) <> DirectoryAttribute) then Exit;
    Parent := ExtractFileDir(Path);
    if (Parent = '') or (Parent = Path) then Break;
    Path := Parent;
  until False;
  Result := True;
end;

function PlainFile(const Path: String): Boolean;
var
  Attributes: Cardinal;
begin
  Attributes := ReadPathAttributes(Path);
  Result := (Attributes <> InvalidFileAttributes) and
      ((Attributes and (DirectoryAttribute or ReparsePointAttribute)) = 0);
end;

function IsDigit(Value: Char): Boolean;
begin
  Result := (Value >= '0') and (Value <= '9');
end;

function IsHexDigit(Value: Char): Boolean;
begin
  Result := IsDigit(Value) or ((Value >= 'a') and (Value <= 'f')) or
      ((Value >= 'A') and (Value <= 'F'));
end;

function PlainPackageBasename(const Name: String; AllowPlus: Boolean): Boolean;
var
  Dot, I: Integer;
  Letter: Char;
  DeviceName, DevicePrefix: String;
begin
  Result := False;
  if Name = '' then Exit;
  if Name[Length(Name)] = '.' then Exit;
  for I := 1 to Length(Name) do
  begin
    Letter := Name[I];
    if not IsDigit(Letter) and ((Letter < 'a') or (Letter > 'z')) and
        ((I = 1) or ((Letter <> '.') and (Letter <> '-') and (Letter <> '_') and
        ((Letter <> '+') or not AllowPlus))) then Exit;
  end;
  // Windows reserves device names even when they have an extension.
  Dot := Pos('.', Name);
  DeviceName := Name;
  if Dot > 0 then DeviceName := Copy(Name, 1, Dot - 1);
  if (DeviceName = 'con') or (DeviceName = 'prn') or (DeviceName = 'aux') or (DeviceName = 'nul') then Exit;
  if Length(DeviceName) = 4 then
  begin
    DevicePrefix := Copy(DeviceName, 1, 3);
    if ((DevicePrefix = 'com') or (DevicePrefix = 'lpt')) and IsDigit(DeviceName[4]) then Exit;
  end;
  Result := True;
end;

function PlainRuntimeName(const Name, Extension: String): Boolean;
var
  StemLength: Integer;
begin
  StemLength := Length(Name) - Length(Extension);
  Result := (StemLength > 0) and (Copy(Name, StemLength + 1, Length(Extension)) = Extension) and
      PlainPackageBasename(Name, False);
end;

function FfmpegEvidenceBasename(const Name: String): Boolean;
begin
  // Match the redistribution packager's direct Windows basename policy.
  Result := (Length(Name) <= 128) and PlainPackageBasename(Name, True);
end;

function ManagedRuntimeName(const Name: String): Boolean;
begin
  if Pos(ShaderDirectory, Name) = 1 then
    Result := PlainRuntimeName(Copy(Name, Length(ShaderDirectory) + 1, Length(Name)), '.spv')
  else if Pos(FfmpegEvidenceDirectory, Name) = 1 then
    Result := FfmpegEvidenceBasename(Copy(Name, Length(FfmpegEvidenceDirectory) + 1, Length(Name)))
  else
    Result := PlainRuntimeName(Name, '.dll') or
        ((Pos('|', Name) = 0) and (Pos('|' + Name + '|', PreviewPaths) > 0));
end;

function RuntimeIndex(const Hashes: TRuntimeHashes; const Name: String): Integer;
var
  I: Integer;
begin
  Result := -1;
  for I := 0 to GetArrayLength(Hashes) - 1 do
    if Hashes[I].Name = Name then
    begin
      Result := I;
      Exit;
    end;
end;

function ReadManifestField(const Text: String; var Name, Value: String): Boolean;
var
  Quote: Integer;
begin
  Result := False;
  if (Length(Text) < 4) or (Copy(Text, 1, 1) <> '"') then Exit;
  Quote := Pos('"', Copy(Text, 2, Length(Text))) + 1;
  if Quote <= 2 then Exit;
  Name := Copy(Text, 2, Quote - 2);
  if Pos('\', Name) <> 0 then Exit;
  Value := Trim(Copy(Text, Quote + 1, Length(Text)));
  if Copy(Value, 1, 1) <> ':' then Exit;
  Value := Trim(Copy(Value, 2, Length(Value)));
  Result := Value <> '';
end;

function ReadRuntimeTable(Lines: TStringList; var Row: Integer; RootIndent: Integer;
  var Hashes: TRuntimeHashes): Boolean;
var
  Text, Name, Hash: String;
  Indent, FieldIndent, I, Count: Integer;
  NeedField, HasField: Boolean;
begin
  Result := False;
  NeedField := False;
  HasField := False;
  FieldIndent := 0;
  Row := Row + 1;
  while Row < Lines.Count - 1 do
  begin
    Text := Trim(Lines[Row]);
    Indent := Pos(Text, Lines[Row]) - 1;
    if (Text = '}') or (Text = '},') then
    begin
      Result := not NeedField and (Indent >= RootIndent);
      Exit;
    end;
    if (Indent <= RootIndent) or (HasField and not NeedField) or
        not ReadManifestField(Text, Name, Hash) then Exit;
    if HasField and (Indent <> FieldIndent) then Exit;
    HasField := True;
    FieldIndent := Indent;
    NeedField := Copy(Hash, Length(Hash), 1) = ',';
    if NeedField then Hash := Trim(Copy(Hash, 1, Length(Hash) - 1));
    if (Length(Hash) <> 66) or (Copy(Hash, 1, 1) <> '"') or (Copy(Hash, 66, 1) <> '"') then Exit;
    for I := 2 to 65 do
      if not IsHexDigit(Hash[I]) then Exit;
    Name := Lowercase(Name);
    if ManagedRuntimeName(Name) or (Name = RendererName) then
    begin
      if RuntimeIndex(Hashes, Name) >= 0 then Exit;
      Count := GetArrayLength(Hashes);
      SetArrayLength(Hashes, Count + 1);
      Hashes[Count].Name := Name;
      Hashes[Count].Hash := Lowercase(Copy(Hash, 2, 64));
    end;
    Row := Row + 1;
  end;
end;

function ReadRuntimeHashes(const Path: String; var Hashes: TRuntimeHashes): Boolean;
var
  Lines: TStringList;
  Size: Int64;
  Text, Key, Value: String;
  Row, Indent, RootIndent: Integer;
  Found: Boolean;
begin
  Result := False;
  SetArrayLength(Hashes, 0);
  if not PlainFile(Path) then Exit;
  if not FileSize64(Path, Size) or (Size > MaxManifestBytes) then Exit;
  Lines := TStringList.Create;
  try
    Lines.LoadFromFile(Path);
    if Lines.Count < 3 then Exit;
    if (Trim(Lines[0]) <> '{') or (Trim(Lines[Lines.Count - 1]) <> '}') then Exit;
    // The Windows PowerShell and PowerShell 7 package writers use different
    // indentation. Read only their top-level literal inventory field.
    RootIndent := Pos(Trim(Lines[1]), Lines[1]) - 1;
    if (RootIndent <> 2) and (RootIndent <> 4) then Exit;
    Found := False;
    Row := 1;
    while Row < Lines.Count - 1 do
    begin
      Text := Trim(Lines[Row]);
      Indent := Pos(Text, Lines[Row]) - 1;
      if Indent < RootIndent then Exit;
      if (Indent = RootIndent) and (Copy(Text, 1, 1) = '"') then
      begin
        if not ReadManifestField(Text, Key, Value) then Exit;
        if CompareText(Key, 'runtime_sha256') = 0 then
        begin
          if Found or (Key <> 'runtime_sha256') then Exit;
          if Value = '{' then
          begin
            if not ReadRuntimeTable(Lines, Row, RootIndent, Hashes) then Exit;
            Value := Trim(Lines[Row]);
          end else if (Value <> '{}') and (Value <> '{},') then Exit;
          if (Row < Lines.Count - 2) <> (Copy(Value, Length(Value), 1) = ',') then Exit;
          Found := True;
        end;
      end else if (Indent = RootIndent) and (Text <> '}') and (Text <> '},') and
          (Text <> ']') and (Text <> '],') then Exit;
      Row := Row + 1;
    end;
    Result := Found and (RuntimeIndex(Hashes, RendererName) >= 0);
  finally
    Lines.Free;
  end;
end;

procedure RetireObsoleteRuntime(const Target: String);
var
  CurrentRuntime: TRuntimeHashes;
  Name, Path, Parent: String;
  I, RendererIndex: Integer;
begin
  if (GetArrayLength(PreviousRuntime) = 0) or not PlainDirectoryTree(Target) then Exit;
  if not ReadRuntimeHashes(AddBackslash(Target) + 'build-info.json', CurrentRuntime) then
  begin
    Log('Skipping obsolete runtime cleanup because the installed inventory is unavailable or invalid.');
    Exit;
  end;
  Path := AddBackslash(Target) + RendererName;
  if not PlainDirectoryTree(Target) or not PlainFile(Path) then
  begin
    Log('Skipping obsolete runtime cleanup because the installed renderer is unavailable or linked.');
    Exit;
  end;
  RendererIndex := RuntimeIndex(CurrentRuntime, RendererName);
  if CompareText(GetSHA256OfFile(Path), CurrentRuntime[RendererIndex].Hash) <> 0 then
  begin
    Log('Skipping obsolete runtime cleanup because the installed renderer does not match the inventory.');
    Exit;
  end;
  for I := 0 to GetArrayLength(PreviousRuntime) - 1 do
  begin
    Name := PreviousRuntime[I].Name;
    if RuntimeIndex(CurrentRuntime, Name) >= 0 then Continue;
    Path := Name;
    StringChangeEx(Path, '/', '\', True);
    Path := AddBackslash(Target) + Path;
    Parent := ExtractFileDir(Path);
    try
      if not PlainDirectoryTree(Parent) or not PlainFile(Path) then
      begin
        Log('Skipped unavailable or linked obsolete runtime file: ' + Name);
        Continue;
      end;
      if (CompareText(GetSHA256OfFile(Path), PreviousRuntime[I].Hash) = 0) and
          PlainDirectoryTree(Parent) and PlainFile(Path) then
      begin
        if DeleteFile(Path) then Log('Retired obsolete runtime file: ' + Name)
        else Log('Could not retire obsolete runtime file: ' + Name);
      end else Log('Preserved unavailable or modified obsolete runtime file: ' + Name);
    except
      Log('Could not verify obsolete runtime file: ' + Name + '. ' + GetExceptionMessage);
    end;
  end;
end;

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

function MatchesPreviousRuntimeFile(const Target, Name, Path: String): Boolean;
var
  PreviousIndex: Integer;
begin
  Result := False;
  PreviousIndex := RuntimeIndex(PreviousRuntime, Name);
  if (UpgradeDirectory <> Target) or (PreviousIndex < 0) or
      not PlainDirectoryTree(ExtractFileDir(Path)) or not PlainFile(Path) then Exit;
  try
    Result := CompareText(GetSHA256OfFile(Path), PreviousRuntime[PreviousIndex].Hash) = 0;
  except
    Log('Could not verify the installed runtime file: ' + Name + '. ' + GetExceptionMessage);
  end;
end;

procedure RestoreStagedVulkanLoader;
var
  Target, Path, Message: String;
begin
  if StagedVulkanLoader = '' then Exit;
  Target := ExtractFileDir(StagedVulkanLoader);
  Path := AddBackslash(Target) + VulkanLoaderName;
  if PlainDirectoryTree(Target) and PlainFile(StagedVulkanLoader) and RenameFile(StagedVulkanLoader, Path) then
  begin
    Log('Restored the app-local Vulkan loader: ' + Path);
    StagedVulkanLoader := '';
  end else
  begin
    Message := 'Setup could not restore the previous app-local Vulkan loader. Its backup is at ' + StagedVulkanLoader;
    Log(Message);
    SuppressibleMsgBox(Message, mbError, MB_OK, IDOK);
  end;
end;

function StageSystemVulkanUpgrade(const Target: String): String;
var
  Path, Backup: String;
  PathError: Integer;
begin
  Result := '';
  if IncomingHasAppLocalVulkan then Exit;
  Path := AddBackslash(Target) + VulkanLoaderName;
  Backup := AddBackslash(Target) + VulkanLoaderBackupName;
  if ReadPathAttributes(Path) = InvalidFileAttributes then
  begin
    PathError := DLLGetLastError;
    if (PathError <> FileNotFound) and (PathError <> PathNotFound) then
      Result := 'Setup cannot access the app-local vulkan-1.dll. Check access to the application directory, then run Setup again.';
    Exit;
  end;
  if not MatchesPreviousRuntimeFile(Target, VulkanLoaderName, Path) then
  begin
    Result := 'Setup cannot verify the app-local vulkan-1.dll for this system-loader upgrade. ' +
        'Move the file out of the application directory, then run Setup again.';
    Exit;
  end;
  if ReadPathAttributes(Backup) <> InvalidFileAttributes then
  begin
    Result := 'Setup cannot stage the previous Vulkan loader because this path is already in use: ' + Backup;
    Exit;
  end;
  if not PlainDirectoryTree(Target) or not RenameFile(Path, Backup) then
  begin
    Result := 'Setup cannot retire the app-local vulkan-1.dll for this system-loader upgrade. ' +
        'Close any applications using the file, then run Setup again.';
    Exit;
  end;
  StagedVulkanLoader := Backup;
  if not MatchesPreviousRuntimeFile(Target, VulkanLoaderName, Backup) then
  begin
    Result := 'The app-local Vulkan loader changed while Setup was preparing the upgrade. Run Setup again.';
    RestoreStagedVulkanLoader;
    Exit;
  end;
  Log('Staged the verified app-local Vulkan loader before upgrade: ' + Backup);
end;

procedure FinishSystemVulkanUpgrade;
var
  Backup: String;
begin
  Backup := StagedVulkanLoader;
  if Backup = '' then Exit;
  // The new package is installed. A remaining backup has a different name
  // from the loader and must never be restored to the application path.
  StagedVulkanLoader := '';
  if MatchesPreviousRuntimeFile(UpgradeDirectory, VulkanLoaderName, Backup) and DeleteFile(Backup) then
    Log('Retired obsolete runtime file: ' + VulkanLoaderName)
  else
    Log('Kept the staged Vulkan loader backup at: ' + Backup);
end;

function PreviewUpgradeConflict(const Target: String): String;
var
  Names: TArrayOfString;
  Name, Path: String;
  I: Integer;
begin
  Result := '';
  Names := StringSplit(IncomingPreviewPaths, ['|'], stExcludeEmpty);
  for I := 0 to GetArrayLength(Names) - 1 do
  begin
    Name := Names[I];
    Path := Name;
    StringChangeEx(Path, '/', '\', True);
    Path := AddBackslash(Target) + Path;
    if ReadPathAttributes(Path) = InvalidFileAttributes then Continue;
    if not MatchesPreviousRuntimeFile(Target, Name, Path) then
    begin
      Result := 'Setup would replace a file it cannot verify as part of the current robotics preview: ' + Name +
          '. Move the file out of the application directory, then run Setup again.';
      Exit;
    end;
  end;
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
var
  Target, Previous: String;
begin
  Result := '';
  RestoreStagedVulkanLoader;
  if StagedVulkanLoader <> '' then
  begin
    Result := 'Setup could not restore the previous Vulkan loader from ' + StagedVulkanLoader;
    Exit;
  end;
  UpgradeDirectory := '';
  SetArrayLength(PreviousRuntime, 0);
  Target := RemoveBackslashUnlessRoot(ExpandFileName(ExpandConstant('{app}')));
  if RegQueryStringValue(HKCU64,
      'Software\Microsoft\Windows\CurrentVersion\Uninstall\{#SetupAppId}_is1',
      'InstallLocation', Previous) then
  begin
    Previous := RemoveBackslashUnlessRoot(ExpandFileName(Previous));
    if CompareText(Previous, Target) <> 0 then
      Result := 'Install upgrades in the existing application directory. Uninstall first to move the application.'
    else if PlainDirectoryTree(Target) then
    begin
      try
        if ReadRuntimeHashes(AddBackslash(Target) + 'build-info.json', PreviousRuntime) then
          UpgradeDirectory := Target
        else Log('Skipping obsolete runtime cleanup because the previous inventory is unavailable or invalid.');
      except
        Log('Could not read the previous runtime inventory. ' + GetExceptionMessage);
      end;
    end;
    if Result = '' then Result := PreviewUpgradeConflict(Target);
    if Result = '' then Result := StageSystemVulkanUpgrade(Target);
  end else if DirectoryHasContents(Target) then
    Result := 'Choose a new or empty application directory. Keep recipes and capture output in a separate folder.';
end;

procedure CurStepChanged(CurStep: TSetupStep);
begin
  if (CurStep = ssDone) and (UpgradeDirectory <> '') then
  begin
    try
      FinishSystemVulkanUpgrade;
      RetireObsoleteRuntime(UpgradeDirectory);
    except
      Log('Could not retire obsolete runtime files. ' + GetExceptionMessage);
    end;
  end;
end;

procedure DeinitializeSetup;
begin
  RestoreStagedVulkanLoader;
end;

function CreatePlainDirectoryTree(const Path: String): Boolean;
var
  Parent: String;
begin
  Result := PlainDirectoryTree(Path);
  if Result or (ReadPathAttributes(Path) <> InvalidFileAttributes) then Exit;
  Parent := ExtractFileDir(Path);
  if (Parent = '') or (Parent = Path) then Exit;
  if not CreatePlainDirectoryTree(Parent) then Exit;
  CreateDir(Path);
  Result := PlainDirectoryTree(Path);
end;

function CreatePreservationDirectory(const Target, Kind: String): String;
var
  Base: String;
  Number: Integer;
begin
  Base := AddBackslash(Target) + 'Preserved ' + Kind + ' files';
  Result := Base;
  Number := 1;
  while ReadPathAttributes(Result) <> InvalidFileAttributes do
  begin
    Number := Number + 1;
    Result := Base + ' (' + IntToStr(Number) + ')';
  end;
  if not PlainDirectoryTree(Target) or not CreateDir(Result) or not PlainDirectoryTree(Result) then
    RaiseException('Could not create the ' + Kind + ' preservation folder: ' + Result);
end;

procedure PreserveOptionalFile(const Target, Path, Kind: String; var Directory: String;
  var Files: TArrayOfString);
var
  Backup: String;
  Index: Integer;
begin
  if not PlainDirectoryTree(ExtractFileDir(Path)) or not PlainFile(Path) then
    RaiseException('Could not protect the retained ' + Kind + ' file: ' + Path);
  if Directory = '' then Directory := CreatePreservationDirectory(Target, Kind);
  Backup := AddBackslash(Directory) + ExtractFileName(Path);
  Index := GetArrayLength(Files);
  SetArrayLength(Files, Index + 1);
  Files[Index] := Path;
  if not PlainDirectoryTree(Directory) or not RenameFile(Path, Backup) then
  begin
    SetArrayLength(Files, Index);
    RaiseException('Could not protect the retained ' + Kind + ' file: ' + Path);
  end;
  Log('Temporarily preserved omitted ' + Kind + ' file: ' + Path + ' in ' + Directory);
end;

procedure PreserveOmittedPreviewFiles;
var
  Names: TArrayOfString;
  Target, Name, Path: String;
  I, PathError: Integer;
begin
  Target := RemoveBackslashUnlessRoot(ExpandFileName(ExpandConstant('{app}')));
  Names := StringSplit(PreviewPaths, ['|'], stExcludeEmpty);
  for I := 0 to GetArrayLength(Names) - 1 do
  begin
    Name := Names[I];
    if Pos('|' + Name + '|', '|' + IncomingPreviewPaths) > 0 then Continue;
    Path := Name;
    StringChangeEx(Path, '/', '\', True);
    Path := AddBackslash(Target) + Path;
    if ReadPathAttributes(Path) = InvalidFileAttributes then
    begin
      PathError := DLLGetLastError;
      if (PathError = FileNotFound) or (PathError = PathNotFound) then Continue;
      RaiseException('Could not access the retained robotics preview path: ' + Path);
    end;
    PreserveOptionalFile(Target, Path, 'robotics preview', PreservedPreviewDirectory, PreservedPreviewFiles);
  end;
end;

procedure PreserveOmittedFfmpegFiles;
var
  Target, Directory, Name: String;
  Entry: TFindRec;
  Paths: TArrayOfString;
  I: Integer;
begin
  Target := RemoveBackslashUnlessRoot(ExpandFileName(ExpandConstant('{app}')));
  Directory := AddBackslash(Target) + '{#FfmpegEvidenceInstallPath}';
  if not DirExists(Directory) then Exit;
  if not PlainDirectoryTree(Directory) then
    RaiseException('Could not protect retained FFmpeg redistribution files in: ' + Directory);
  if FindFirst(AddBackslash(Directory) + '*', Entry) then
  try
    repeat
      Name := Lowercase(Entry.Name);
      if ((Entry.Attributes and DirectoryAttribute) = 0) and FfmpegEvidenceBasename(Name) and
          (Pos('|' + Name + '|', IncomingFfmpegEvidenceNames) = 0) then
      begin
        I := GetArrayLength(Paths);
        SetArrayLength(Paths, I + 1);
        Paths[I] := AddBackslash(Directory) + Entry.Name;
      end;
    until not FindNext(Entry);
  finally
    FindClose(Entry);
  end;
  for I := 0 to GetArrayLength(Paths) - 1 do
    PreserveOptionalFile(Target, Paths[I], 'FFmpeg redistribution', PreservedFfmpegDirectory, PreservedFfmpegFiles);
end;

procedure RestoreOptionalFiles(const Kind: String; var Directory: String; var Files: TArrayOfString);
var
  I: Integer;
  Path, Backup: String;
  RestoreFailed: Boolean;
begin
  if Directory = '' then Exit;
  RestoreFailed := False;
  for I := 0 to GetArrayLength(Files) - 1 do
  begin
    Path := Files[I];
    Backup := AddBackslash(Directory) + ExtractFileName(Path);
    if PlainDirectoryTree(Directory) and PlainFile(Backup) and
        CreatePlainDirectoryTree(ExtractFileDir(Path)) and RenameFile(Backup, Path) then
      Log('Restored retained ' + Kind + ' file: ' + Path)
    else
    begin
      RestoreFailed := True;
      Log('Could not restore retained ' + Kind + ' file: ' + Path + '. Preserved path: ' + Backup);
    end;
  end;
  if RestoreFailed then
    SuppressibleMsgBox('Uninstall left preserved ' + Kind + ' files in: ' + Directory,
        mbInformation, MB_OK, IDOK)
  else if PlainDirectoryTree(Directory) then
    RemoveDir(Directory);
  Directory := '';
  SetArrayLength(Files, 0);
end;

procedure RestoreOmittedOptionalFiles;
begin
  RestoreOptionalFiles('FFmpeg redistribution', PreservedFfmpegDirectory, PreservedFfmpegFiles);
  RestoreOptionalFiles('robotics preview', PreservedPreviewDirectory, PreservedPreviewFiles);
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  ErrorText: String;
begin
  if CurUninstallStep <> usUninstall then Exit;
  // Earlier versions with the shared AppId can still have deletion entries for omitted paths.
  try
    PreserveOmittedPreviewFiles;
    PreserveOmittedFfmpegFiles;
  except
    ErrorText := GetExceptionMessage;
    RestoreOmittedOptionalFiles;
    Log(ErrorText);
    SuppressibleMsgBox(ErrorText, mbError, MB_OK, IDOK);
    Abort;
  end;
end;

procedure DeinitializeUninstall;
begin
  RestoreOmittedOptionalFiles;
end;
