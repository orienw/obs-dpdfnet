; SPDX-License-Identifier: GPL-2.0-or-later

[Setup]
AppId=obs-dpdfnet
AppName=DPDFNet Noise Suppression for OBS Studio
AppVersion={#PluginVersion}
AppPublisher=orienw
AppPublisherURL=https://github.com/orienw/obs-dpdfnet
AppUpdatesURL=https://github.com/orienw/obs-dpdfnet/releases
SetupArchitecture=x64
MinVersion=10.0
WizardStyle=modern dynamic
DefaultDirName={commonappdata}\obs-studio\plugins\obs-dpdfnet
DisableDirPage=yes
UsePreviousAppDir=no
UninstallFilesDir={autopf}\obs-dpdfnet
SourceDir={#StagingDir}
OutputBaseFilename=obs-dpdfnet-{#PluginVersion}-windows-x64-setup
SolidCompression=yes
; Never let Restart Manager close a live stream, even during silent setup.
AppMutex=OBSStudioCore
CloseApplications=no

[Messages]
SetupAppRunningError=Close OBS Studio, then click OK to install the filter.
UninstallAppRunningError=Close OBS Studio, then click OK to uninstall the filter.

[Files]
Source: "obs-dpdfnet\bin\64bit\*.dll"; DestDir: "{code:DllDirectory}"; Flags: ignoreversion
Source: "obs-dpdfnet\data\*"; DestDir: "{app}\data"; Flags: ignoreversion recursesubdirs
Source: "INSTALL.txt"; DestDir: "{autopf}\obs-dpdfnet"; Flags: ignoreversion

[Code]
var
  LegacyLayout: Boolean;

function InitializeSetup(): Boolean;
var
  Root: String;
  ObsVersion, Minimum: Int64;
begin
  Result := RegQueryStringValue(HKLM64, 'SOFTWARE\OBS Studio', '', Root) and
    GetPackedVersion(AddBackslash(Root) + 'bin\64bit\obs64.exe', ObsVersion) and
    StrToVersion('{#MinimumObs}', Minimum) and
    (ComparePackedVersion(ObsVersion, Minimum) >= 0);
  if not Result then begin
    SuppressibleMsgBox('Setup could not find OBS Studio {#MinimumObs} or later (x64). ' +
      'Install OBS Studio first, or use the plugin ZIP for a portable or unregistered copy.',
      mbError, MB_OK, IDOK);
    exit;
  end;
  LegacyLayout := ComparePackedVersion(ObsVersion, PackVersionComponents(33, 0, 0, 0)) < 0;
end;

function DllDirectory(Param: String): String;
begin
  Result := ExpandConstant('{app}');
  if LegacyLayout then
    Result := Result + '\bin\64bit';
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  OldDir: String;
begin
  if CurStep <> ssPostInstall then
    exit;

  // A manual ZIP install can also leave a copy in the other layout.
  // Remove only our binaries, and only after the replacement succeeded.
  OldDir := ExpandConstant('{app}\');
  if not LegacyLayout then
    OldDir := OldDir + 'bin\64bit\';
  DeleteFile(OldDir + 'obs-dpdfnet.dll');
  DeleteFile(OldDir + 'obs-dpdfnet-ceva.dll');
  DeleteFile(OldDir + 'onnxruntime_dpdfnet.dll');
  DeleteFile(OldDir + 'onnxruntime_providers_shared.dll');
  if not LegacyLayout then begin
    RemoveDir(OldDir);
    RemoveDir(ExpandConstant('{app}\bin'));
  end;
end;
