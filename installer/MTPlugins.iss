; MTPlugins installer (Inno Setup 6), built by installer\build_installer.bat from build\Release.
; Installs d3d9.dll + RadiantLoader.ini and plugins\ (host, one folder per plugin, uninstall\) into <game>\bin.
; Settings files (*.ini) are installed only when missing, so an update keeps the user's settings and adds only missing keys.
; The launcher's update runs it as /SILENT /RELAUNCH=1: previous folder, plugins and tasks, then the launcher again.

#ifndef AppVersion
  #define AppVersion "1.2.1"
#endif
; the month of the festive wizard pictures
#ifndef FestiveMonth
  #define FestiveMonth "12"
#endif
#define Bin "..\build\Release"
#if FileExists(AddBackslash(SourcePath) + "..\LICENSE")
  #define LicenseText "..\LICENSE"
#else
  #define LicenseText "..\tools\publish\LICENSE.public"
#endif

; Inno leaves entries with a Check out of its disk space texts, so the components carry the sizes (ExtraDiskSpaceRequired)
#define SizesFile AddBackslash(SourcePath) + "..\build\installer\sizes.isi"
#if Exec("powershell.exe", "-NoProfile -ExecutionPolicy Bypass -File """ + AddBackslash(SourcePath) + "sizes.ps1"" """ + AddBackslash(SourcePath) + ".."" """ + SizesFile + """", SourcePath, 1, SW_HIDE) != 0
  #error installer\sizes.ps1 failed
#endif
#include SizesFile
; the copy of this Setup kept for Browse plugins, about its own size
#define SetupCopySize 73000000

[Setup]
AppId={{6C2D8F4E-3B1A-4E7C-9A52-8D0F1B7E6A31}
AppName=MTPlugins
AppVersion={#AppVersion}
AppVerName=MTPlugins {#AppVersion}
AppPublisher=Figglebottom
AppPublisherURL=https://github.com/Aidan601/MTPlugins
AppSupportURL=https://github.com/Aidan601/MTPlugins/issues
AppUpdatesURL=https://github.com/Aidan601/MTPlugins/releases
AppCopyright=Copyright (C) 2026 Figglebottom
VersionInfoVersion={#AppVersion}
VersionInfoCompany=Figglebottom
VersionInfoDescription=MTPlugins setup
VersionInfoProductName=MTPlugins
VersionInfoProductVersion={#AppVersion}
LicenseFile={#LicenseText}
DefaultDirName={code:DefaultGameDir}
AppendDefaultDirName=no
DirExistsWarning=no
UsePreviousAppDir=yes
DisableDirPage=no
DisableProgramGroupPage=yes
DisableWelcomePage=no
PrivilegesRequired=admin
PrivilegesRequiredOverridesAllowed=commandline
; Asset folders may be junctions to another drive, which the guard refuses with error 448
RedirectionGuard=no
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
UninstallFilesDir={app}\bin\plugins\uninstall
UninstallDisplayName=MTPlugins (Black Ops III mod tools plugins)
UninstallDisplayIcon={uninstallexe}
CloseApplications=yes
RestartApplications=no
OutputDir=..\build\installer
OutputBaseFilename=MTPlugins-Setup-{#AppVersion}
Compression=lzma2/max
SolidCompression=yes
WizardStyle=modern
; Wizard images and icon from assets\logo*.png (tools/make_branding.py), one file per display scale
SetupIconFile=images\MTPlugins.ico
WizardImageFile=images\wizard-164x314.bmp,images\wizard-192x386.bmp,images\wizard-246x459.bmp,images\wizard-273x556.bmp,images\wizard-328x628.bmp,images\wizard-355x700.bmp,images\wizard-410x797.bmp
WizardSmallImageFile=images\wizard-small-55x55.bmp,images\wizard-small-64x68.bmp,images\wizard-small-83x80.bmp,images\wizard-small-92x97.bmp,images\wizard-small-110x106.bmp,images\wizard-small-119x123.bmp,images\wizard-small-138x140.bmp
SetupLogging=yes
#ifdef Sign
SignTool=mtsign $f
SignedUninstaller=yes
#endif

[Messages]
SelectDirDesc=Where is Call of Duty: Black Ops III installed?
SelectDirLabel3=Setup adds MTPlugins to your Black Ops III folder. The files of the game and the mod tools are not changed.
DiskSpaceMBLabel=At least [mb] MB of free disk space is required, more with the plugins you pick on the next page.
DiskSpaceGBLabel=At least [gb] GB of free disk space is required, more with the plugins you pick on the next page.
LicenseLabel=Please read the license before you continue.
LicenseLabel3=MTPlugins is free software under the GNU GPL version 3. The first part says what that license does not cover: files from the game and from other projects.
WelcomeLabel2=This will install [name/ver] for the Black Ops III mod tools.%n%nClose Radiant, APE and the Mod Tools Launcher before you continue.
WizardSelectComponents=Select Plugins
SelectComponentsDesc=Which plugins should be installed?
SelectComponentsLabel2=Select which plugins you would like to have installed. Click Next when you are ready to continue.
SelectDirBrowseLabel=Select the Black Ops III folder, then click Next.
FinishedLabel=MTPlugins is installed. Start the Mod Tools Launcher, Radiant or APE the way you always do and press Ctrl+Shift+P there for the Plugins window.
FinishedLabelNoIcons=MTPlugins is installed. Start the Mod Tools Launcher, Radiant or APE the way you always do and press Ctrl+Shift+P there for the Plugins window.

[Types]
Name: "recommended"; Description: "Recommended plugins"
Name: "full"; Description: "All plugins"
Name: "custom"; Description: "Choose plugins"; Flags: iscustom

[Components]
Name: "core"; Description: "Plugin host and loader (required)"; Types: recommended full custom; ExtraDiskSpaceRequired: {#CoreSize + SetupCopySize}; Flags: fixed
Name: "teamcreate"; Description: "Team Create: Allows for multiple users to edit a map in Radiant at the same time, and to play it together with Play Test"; Types: full; ExtraDiskSpaceRequired: {#TeamCreateSize}
Name: "radiantplus"; Description: "Radiant+: QOL fixes and improvements to Radiant"; Types: recommended full; ExtraDiskSpaceRequired: {#RadiantPlusSize}
Name: "apeplus"; Description: "APE+: QOL fixes and improvements to APE"; Types: recommended full; ExtraDiskSpaceRequired: {#APEPlusSize}
Name: "buildplus"; Description: "Launcher+: QOL fixes and improvements to the Launcher"; Types: recommended full; ExtraDiskSpaceRequired: {#LauncherPlusSize}
Name: "playtest"; Description: "Play Test: Play test your maps within Radiant, see edits live while playing, and join a Team Create host's game"; Types: full; ExtraDiskSpaceRequired: {#PlayTestSize}

[Tasks]
; Windows Defender, both undone by the uninstaller, administrator installs only.
; Play Test: Defender removes BO3LiveBridge.dll otherwise. BuildPlus: the process exclusions of defender_exclusions.ps1.
Name: "defenderplaytest"; Description: "Keep Windows Defender from deleting Play Test's files (recommended)"; GroupDescription: "Windows Defender:"; Components: playtest; Check: IsAdmin
Name: "defenderbuild"; Description: "Faster map builds: Windows Defender skips scanning files the compiler and linker open"; GroupDescription: "Windows Defender:"; Components: buildplus; Check: IsAdmin
; Start menu entries for the stock exes (the loader brings the plugins), all users for an administrator install
Name: "startmenu"; Description: "Add the Mod Tools Launcher, Radiant and APE to the Start menu"; GroupDescription: "Shortcuts:"

[Files]
; loader and host
Source: "{#Bin}\d3d9.dll"; DestDir: "{app}\bin"; Components: core; Flags: ignoreversion; Check: FullRun
Source: "..\loader\RadiantLoader.ini"; DestDir: "{app}\bin"; Components: core; Flags: onlyifdoesntexist; Check: FullRun
Source: "{#Bin}\RadiantPlugins.dll"; DestDir: "{app}\bin\plugins"; Components: core; Flags: ignoreversion; Check: FullRun
Source: "images\MTPlugins-logo.png"; DestDir: "{app}\bin\plugins"; Components: core; Flags: ignoreversion; Check: FullRun
Source: "images\MTPlugins-logo-festive.png"; DestDir: "{app}\bin\plugins"; Components: core; Flags: ignoreversion; Check: FullRun
; the wizard pictures of December (FestiveWizard)
Source: "images\wizard-festive-*.bmp"; Flags: dontcopy
Source: "images\wizard-small-festive-*.bmp"; Flags: dontcopy
Source: "..\dist_template\RadiantPlugins.ini"; DestDir: "{app}\bin\plugins"; Components: core; Flags: onlyifdoesntexist; Check: FullRun
Source: "{#LicenseText}"; DestDir: "{app}\bin\plugins"; DestName: "MTPlugins-LICENSE.txt"; Components: core; Flags: ignoreversion; Check: FullRun
Source: "NOTICES.txt"; DestDir: "{app}\bin\plugins"; DestName: "MTPlugins-NOTICES.txt"; Components: core; Flags: ignoreversion; Check: FullRun
; Browse plugins: a copy of this Setup and bundled.ini (not when the copy itself runs)
Source: "{srcexe}"; DestDir: "{app}\bin\plugins\uninstall"; DestName: "MTPlugins-Setup.exe"; Components: core; Flags: external ignoreversion; Check: KeepSetup
Source: "bundled.ini"; DestDir: "{app}\bin\plugins\uninstall"; Components: core; Flags: ignoreversion; Check: FullRun
; The icons of bundled.ini, for plugins left unticked
Source: "..\plugins\TeamCreate\icon.png"; DestDir: "{app}\bin\plugins\uninstall\icons"; DestName: "TeamCreate.png"; Components: core; Flags: ignoreversion; Check: FullRun
Source: "..\plugins\RadiantPlus\icon.png"; DestDir: "{app}\bin\plugins\uninstall\icons"; DestName: "RadiantPlus.png"; Components: core; Flags: ignoreversion; Check: FullRun
Source: "..\plugins\APEPlus\icon.png"; DestDir: "{app}\bin\plugins\uninstall\icons"; DestName: "APEPlus.png"; Components: core; Flags: ignoreversion; Check: FullRun
Source: "..\plugins\LauncherPlus\icon.png"; DestDir: "{app}\bin\plugins\uninstall\icons"; DestName: "LauncherPlus.png"; Components: core; Flags: ignoreversion; Check: FullRun
Source: "..\plugins\PlayTest\icon.png"; DestDir: "{app}\bin\plugins\uninstall\icons"; DestName: "PlayTest.png"; Components: core; Flags: ignoreversion; Check: FullRun
; plugins
; shared themes (each plugin carries a copy it restores them from), add mode copies only the missing ones
Source: "..\themes\*"; DestDir: "{app}\bin\themes"; Components: radiantplus apeplus buildplus; Flags: ignoreversion recursesubdirs; Check: FullRun
Source: "..\themes\*"; DestDir: "{app}\bin\themes"; Components: radiantplus apeplus buildplus; Flags: onlyifdoesntexist recursesubdirs; Check: AddsThemes
Source: "{#Bin}\plugins\TeamCreate\TeamCreate.dll"; DestDir: "{app}\bin\plugins\TeamCreate"; Components: teamcreate; Flags: ignoreversion; Check: Wanted('TeamCreate')
Source: "..\plugins\TeamCreate\TeamCreate.ini"; DestDir: "{app}\bin\plugins\TeamCreate"; Components: teamcreate; Flags: onlyifdoesntexist; Check: Wanted('TeamCreate')
Source: "..\plugins\TeamCreate\README.md"; DestDir: "{app}\bin\plugins\TeamCreate"; Components: teamcreate; Flags: ignoreversion; Check: Wanted('TeamCreate')
Source: "..\plugins\TeamCreate\icon.png"; DestDir: "{app}\bin\plugins\TeamCreate"; Components: teamcreate; Flags: ignoreversion; Check: Wanted('TeamCreate')
Source: "{#Bin}\plugins\RadiantPlus\RadiantPlus.dll"; DestDir: "{app}\bin\plugins\RadiantPlus"; Components: radiantplus; Flags: ignoreversion; Check: Wanted('RadiantPlus')
Source: "..\plugins\RadiantPlus\RadiantPlus.ini"; DestDir: "{app}\bin\plugins\RadiantPlus"; Components: radiantplus; Flags: onlyifdoesntexist; Check: Wanted('RadiantPlus')
Source: "..\plugins\RadiantPlus\README.md"; DestDir: "{app}\bin\plugins\RadiantPlus"; Components: radiantplus; Flags: ignoreversion; Check: Wanted('RadiantPlus')
Source: "..\plugins\RadiantPlus\icon.png"; DestDir: "{app}\bin\plugins\RadiantPlus"; Components: radiantplus; Flags: ignoreversion; Check: Wanted('RadiantPlus')
Source: "{#Bin}\plugins\RadiantPlus\RadiantPlus.radiant.settings"; DestDir: "{app}\bin\plugins\RadiantPlus"; Components: radiantplus; Flags: ignoreversion; Check: Wanted('RadiantPlus')
Source: "..\themes\*"; DestDir: "{app}\bin\plugins\RadiantPlus\themes"; Components: radiantplus; Flags: ignoreversion recursesubdirs; Check: Wanted('RadiantPlus')
; DXVK 3.1.1 (doitsujin/dxvk, zlib) for the renderer switch, off until the user turns it on (fetched by build_installer.bat)
; APE Plus reads Radiant Plus's copy, so it gets its own only without Radiant Plus
Source: "..\plugins\RadiantPlus\dxvk\dxgi.dll"; DestDir: "{app}\bin\plugins\RadiantPlus\dxvk"; Components: radiantplus; Flags: ignoreversion; Check: Wanted('RadiantPlus')
Source: "..\plugins\RadiantPlus\dxvk\d3d11.dll"; DestDir: "{app}\bin\plugins\RadiantPlus\dxvk"; Components: radiantplus; Flags: ignoreversion; Check: Wanted('RadiantPlus')
Source: "..\plugins\RadiantPlus\dxvk\LICENSE.txt"; DestDir: "{app}\bin\plugins\RadiantPlus\dxvk"; Components: radiantplus; Flags: ignoreversion; Check: Wanted('RadiantPlus')
Source: "..\plugins\RadiantPlus\dxvk\version.txt"; DestDir: "{app}\bin\plugins\RadiantPlus\dxvk"; Components: radiantplus; Flags: ignoreversion; Check: Wanted('RadiantPlus')
Source: "..\plugins\RadiantPlus\dxvk\dxgi.dll"; DestDir: "{app}\bin\plugins\APEPlus\dxvk"; Components: apeplus and not radiantplus; Flags: ignoreversion; Check: Wanted('APEPlus')
Source: "..\plugins\RadiantPlus\dxvk\d3d11.dll"; DestDir: "{app}\bin\plugins\APEPlus\dxvk"; Components: apeplus and not radiantplus; Flags: ignoreversion; Check: Wanted('APEPlus')
Source: "..\plugins\RadiantPlus\dxvk\LICENSE.txt"; DestDir: "{app}\bin\plugins\APEPlus\dxvk"; Components: apeplus and not radiantplus; Flags: ignoreversion; Check: Wanted('APEPlus')
Source: "..\plugins\RadiantPlus\dxvk\version.txt"; DestDir: "{app}\bin\plugins\APEPlus\dxvk"; Components: apeplus and not radiantplus; Flags: ignoreversion; Check: Wanted('APEPlus')
Source: "{#Bin}\plugins\APEPlus\APEPlus.dll"; DestDir: "{app}\bin\plugins\APEPlus"; Components: apeplus; Flags: ignoreversion; Check: Wanted('APEPlus')
Source: "..\plugins\APEPlus\APEPlus.ini"; DestDir: "{app}\bin\plugins\APEPlus"; Components: apeplus; Flags: onlyifdoesntexist; Check: Wanted('APEPlus')
Source: "..\plugins\APEPlus\README.md"; DestDir: "{app}\bin\plugins\APEPlus"; Components: apeplus; Flags: ignoreversion; Check: Wanted('APEPlus')
Source: "..\plugins\APEPlus\icon.png"; DestDir: "{app}\bin\plugins\APEPlus"; Components: apeplus; Flags: ignoreversion; Check: Wanted('APEPlus')
Source: "{#Bin}\plugins\APEPlus\APEPlus.ape.settings"; DestDir: "{app}\bin\plugins\APEPlus"; Components: apeplus; Flags: ignoreversion; Check: Wanted('APEPlus')
Source: "..\themes\*"; DestDir: "{app}\bin\plugins\APEPlus\themes"; Components: apeplus; Flags: ignoreversion recursesubdirs; Check: Wanted('APEPlus')
Source: "..\plugins\APEPlus\deffiles\*.awi"; DestDir: "{app}\bin\plugins\APEPlus\deffiles"; Components: apeplus; Flags: ignoreversion; Check: Wanted('APEPlus')
; stock 3P player anims for the weapon preview (game content, not in git: build_installer.bat copies them in)
Source: "..\plugins\APEPlus\player3p\playeranim\*"; DestDir: "{app}\bin\plugins\APEPlus\playeranim"; Components: apeplus; Flags: ignoreversion skipifsourcedoesntexist; Check: Wanted('APEPlus')
Source: "..\plugins\APEPlus\player3p\sounds\*"; DestDir: "{app}\bin\plugins\APEPlus\sounds"; Components: apeplus; Flags: ignoreversion recursesubdirs skipifsourcedoesntexist; Check: Wanted('APEPlus')
Source: "..\plugins\APEPlus\player3p\source_data\_apeplus\*"; DestDir: "{app}\source_data\_apeplus"; Components: apeplus; Flags: ignoreversion skipifsourcedoesntexist; Check: Wanted('APEPlus')
Source: "..\plugins\APEPlus\player3p\xanim_export\_apeplus\*"; DestDir: "{app}\xanim_export\_apeplus"; Components: apeplus; Flags: ignoreversion skipifsourcedoesntexist; Check: Wanted('APEPlus')
Source: "..\plugins\APEPlus\player3p\model_export\_apeplus\*"; DestDir: "{app}\model_export\_apeplus"; Components: apeplus; Flags: ignoreversion skipifsourcedoesntexist; Check: Wanted('APEPlus')
Source: "..\plugins\APEPlus\skylight\*.led"; DestDir: "{app}\bin\plugins\APEPlus\skylight"; Components: apeplus; Flags: ignoreversion skipifsourcedoesntexist; Check: Wanted('APEPlus')
Source: "{#Bin}\plugins\LauncherPlus\*.dll"; DestDir: "{app}\bin\plugins\LauncherPlus"; Components: buildplus; Flags: ignoreversion; Check: Wanted('LauncherPlus')
Source: "{#Bin}\plugins\LauncherPlus\*.exe"; DestDir: "{app}\bin\plugins\LauncherPlus"; Components: buildplus; Flags: ignoreversion; Check: Wanted('LauncherPlus')
Source: "..\plugins\LauncherPlus\defender_exclusions.ps1"; DestDir: "{app}\bin\plugins\LauncherPlus"; Components: buildplus; Flags: ignoreversion; Check: Wanted('LauncherPlus')
Source: "..\plugins\LauncherPlus\LauncherPlus.ini"; DestDir: "{app}\bin\plugins\LauncherPlus"; Components: buildplus; Flags: onlyifdoesntexist; Check: Wanted('LauncherPlus')
Source: "..\plugins\LauncherPlus\README.md"; DestDir: "{app}\bin\plugins\LauncherPlus"; Components: buildplus; Flags: ignoreversion; Check: Wanted('LauncherPlus')
Source: "..\plugins\LauncherPlus\icon.png"; DestDir: "{app}\bin\plugins\LauncherPlus"; Components: buildplus; Flags: ignoreversion; Check: Wanted('LauncherPlus')
Source: "{#Bin}\plugins\LauncherPlus\LauncherPlus.launcher.settings"; DestDir: "{app}\bin\plugins\LauncherPlus"; Components: buildplus; Flags: ignoreversion; Check: Wanted('LauncherPlus')
Source: "{#Bin}\plugins\PlayTest\PlayTest.dll"; DestDir: "{app}\bin\plugins\PlayTest"; Components: playtest; Flags: ignoreversion; Check: Wanted('PlayTest')
Source: "{#Bin}\plugins\PlayTest\BO3LiveBridge.dll"; DestDir: "{app}\bin\plugins\PlayTest"; Components: playtest; Flags: ignoreversion skipifsourcedoesntexist; Check: Wanted('PlayTest')
Source: "..\plugins\PlayTest\PlayTest.ini"; DestDir: "{app}\bin\plugins\PlayTest"; Components: playtest; Flags: onlyifdoesntexist; Check: Wanted('PlayTest')
Source: "..\plugins\PlayTest\README.md"; DestDir: "{app}\bin\plugins\PlayTest"; Components: playtest; Flags: ignoreversion; Check: Wanted('PlayTest')
Source: "..\plugins\PlayTest\icon.png"; DestDir: "{app}\bin\plugins\PlayTest"; Components: playtest; Flags: ignoreversion; Check: Wanted('PlayTest')
Source: "..\plugins\PlayTest\defender_playtest.ps1"; DestDir: "{app}\bin\plugins\PlayTest"; Components: playtest; Flags: ignoreversion; Check: Wanted('PlayTest')
; Walk Mode, a part of Play Test: only experimental builds have these files
Source: "{#Bin}\plugins\WalkMode\WalkMode.dll"; DestDir: "{app}\bin\plugins\WalkMode"; Components: playtest; Flags: ignoreversion skipifsourcedoesntexist; Check: Wanted('PlayTest')
Source: "..\plugins\WalkMode\WalkMode.ini"; DestDir: "{app}\bin\plugins\WalkMode"; Components: playtest; Flags: onlyifdoesntexist skipifsourcedoesntexist; Check: Wanted('PlayTest')
Source: "..\plugins\WalkMode\README.md"; DestDir: "{app}\bin\plugins\WalkMode"; Components: playtest; Flags: ignoreversion skipifsourcedoesntexist; Check: Wanted('PlayTest')
Source: "..\plugins\WalkMode\player3p\*"; DestDir: "{app}\bin\plugins\WalkMode\player3p"; Components: playtest; Flags: ignoreversion skipifsourcedoesntexist; Check: Wanted('PlayTest')
; run by SkipOwnedAssets
Source: "skip_owned.ps1"; Flags: dontcopy
; ini templates for AddMissingKeys
Source: "..\dist_template\RadiantPlugins.ini"; DestName: "template-RadiantPlugins.ini"; Flags: dontcopy
Source: "..\plugins\TeamCreate\TeamCreate.ini"; DestName: "template-TeamCreate.ini"; Flags: dontcopy
Source: "..\plugins\RadiantPlus\RadiantPlus.ini"; DestName: "template-RadiantPlus.ini"; Flags: dontcopy
Source: "..\plugins\APEPlus\APEPlus.ini"; DestName: "template-APEPlus.ini"; Flags: dontcopy
Source: "..\plugins\LauncherPlus\LauncherPlus.ini"; DestName: "template-LauncherPlus.ini"; Flags: dontcopy
Source: "..\plugins\PlayTest\PlayTest.ini"; DestName: "template-PlayTest.ini"; Flags: dontcopy

[Icons]
; a shortcut of the same name that opens another existing install is left alone (scratch installs share the Start menu)
Name: "{autoprograms}\Black Ops III Mod Tools\Black Ops III Mod Tools Launcher"; Filename: "{app}\bin\modlauncher.exe"; WorkingDir: "{app}\bin"; Comment: "Black Ops III Mod Tools Launcher"; Tasks: startmenu; Check: FullRun and ShortcutFree('Black Ops III Mod Tools Launcher', 'modlauncher.exe')
Name: "{autoprograms}\Black Ops III Mod Tools\Radiant Black Edition"; Filename: "{app}\bin\Radiant_modtools.exe"; WorkingDir: "{app}\bin"; Comment: "Black Ops III map editor"; Tasks: startmenu; Check: FullRun and ShortcutFree('Radiant Black Edition', 'Radiant_modtools.exe')
Name: "{autoprograms}\Black Ops III Mod Tools\Asset Property Editor (APE)"; Filename: "{app}\bin\asseteditor_modtools.exe"; WorkingDir: "{app}\bin"; Comment: "Black Ops III asset editor"; Tasks: startmenu; Check: FullRun and ShortcutFree('Asset Property Editor (APE)', 'asseteditor_modtools.exe')

[Run]
; the launcher's silent update opens the launcher again, not elevated
Filename: "{app}\bin\modlauncher.exe"; WorkingDir: "{app}\bin"; Flags: nowait postinstall skipifnotsilent runasoriginaluser; Check: Relaunch
; an update started from Radiant or APE (no Launcher+) reopens that editor
Filename: "{app}\bin\Radiant_modtools.exe"; WorkingDir: "{app}\bin"; Flags: nowait postinstall skipifnotsilent runasoriginaluser; Check: RelaunchEditor('radiant', 'Radiant_modtools.exe')
Filename: "{app}\bin\asseteditor_modtools.exe"; WorkingDir: "{app}\bin"; Flags: nowait postinstall skipifnotsilent runasoriginaluser; Check: RelaunchEditor('ape', 'asseteditor_modtools.exe')

[INI]
; the loader loads the installed host
Filename: "{app}\bin\RadiantLoader.ini"; Section: "loader"; Key: "dll"; String: "plugins\RadiantPlugins.dll"; Components: core; Check: FullRun
Filename: "{app}\bin\RadiantLoader.ini"; Section: "loader"; Key: "enabled"; String: "1"; Components: core; Check: FullRun
Filename: "{app}\bin\RadiantLoader.ini"; Section: "loader"; Key: "process"; String: "Radiant_modtools.exe,asseteditor_modtools.exe,modlauncher.exe"; Components: core; Check: FullRun

[InstallDelete]
; a downloaded experimental build waiting for the next start
Type: filesandordirs; Name: "{app}\bin\plugins\.update"; Check: FullRun
; never in add mode (the editors are open), a plugin unticked on an update stops loading, its settings stay
Type: files; Name: "{app}\bin\plugins\TeamCreate\TeamCreate.dll"; Components: not teamcreate; Check: FullRun
Type: files; Name: "{app}\bin\plugins\RadiantPlus\RadiantPlus.dll"; Components: not radiantplus; Check: FullRun
Type: files; Name: "{app}\bin\plugins\APEPlus\APEPlus.dll"; Components: not apeplus; Check: FullRun
Type: filesandordirs; Name: "{app}\source_data\_apeplus"; Components: not apeplus; Check: FullRun
Type: filesandordirs; Name: "{app}\xanim_export\_apeplus"; Components: not apeplus; Check: FullRun
Type: filesandordirs; Name: "{app}\model_export\_apeplus"; Components: not apeplus; Check: FullRun
Type: files; Name: "{app}\bin\plugins\LauncherPlus\LauncherPlus.dll"; Components: not buildplus; Check: FullRun
Type: files; Name: "{app}\bin\plugins\PlayTest\PlayTest.dll"; Components: not playtest; Check: FullRun
Type: files; Name: "{app}\bin\plugins\WalkMode\WalkMode.dll"; Components: not playtest; Check: FullRun
#if !FileExists(AddBackslash(SourcePath) + Bin + "\plugins\WalkMode\WalkMode.dll")
; a release without Walk Mode over an experimental build that has it
Type: files; Name: "{app}\bin\plugins\WalkMode\WalkMode.dll"; Check: FullRun
#endif

; old per-plugin theme images (themes live in bin\themes)
Type: files; Name: "{app}\bin\plugins\RadiantPlus\themes\images\*.png"; Components: radiantplus; Check: FullRun
Type: files; Name: "{app}\bin\plugins\APEPlus\themes\images\*.png"; Components: apeplus; Check: FullRun
; old plugin names (Better*): the programs go, their settings stay for the host to carry over
Type: files; Name: "{app}\bin\plugins\BetterRadiant\BetterRadiant.dll"; Check: FullRun
Type: files; Name: "{app}\bin\plugins\BetterAPE\BetterAPE.dll"; Check: FullRun
Type: files; Name: "{app}\bin\plugins\BetterBuild\*.dll"; Check: FullRun
Type: files; Name: "{app}\bin\plugins\BetterBuild\*.exe"; Check: FullRun
; old BuildPlus: the same
Type: files; Name: "{app}\bin\plugins\BuildPlus\*.dll"; Check: FullRun
Type: files; Name: "{app}\bin\plugins\BuildPlus\*.exe"; Check: FullRun

[UninstallDelete]
Type: filesandordirs; Name: "{app}\bin\plugins\.update"
Type: files; Name: "{app}\bin\RadiantLoader.ini"
Type: files; Name: "{app}\bin\RadiantLoader.log"
Type: files; Name: "{app}\bin\plugins\RadiantPlugins*.log"
Type: files; Name: "{app}\bin\plugins\RadiantPlugins*.ctl"
Type: files; Name: "{app}\bin\plugins\RadiantPlugins.apegdt.txt"
Type: files; Name: "{app}\bin\plugins\RadiantPlugins.shortcuts.ini"
Type: files; Name: "{app}\bin\plugins\plugins.ini"
Type: files; Name: "{app}\bin\plugins\TeamCreate\*.settings"
Type: files; Name: "{app}\bin\plugins\PlayTest\*.settings"
Type: files; Name: "{app}\bin\plugins\WalkMode\*.settings"
; dumps, logs and caches, never the backups
Type: files; Name: "{app}\bin\plugins\TeamCreate\crash-*.dmp"
Type: files; Name: "{app}\bin\plugins\RadiantPlus\crash-*.dmp"
Type: files; Name: "{app}\bin\plugins\APEPlus\crash-*.dmp"
Type: filesandordirs; Name: "{app}\bin\plugins\APEPlus\skylight\cache"
Type: files; Name: "{app}\bin\plugins\LauncherPlus\crash-*.dmp"
Type: files; Name: "{app}\bin\plugins\PlayTest\crash-*.dmp"
Type: files; Name: "{app}\bin\plugins\PlayTest\hang-*.dmp"
Type: files; Name: "{app}\bin\plugins\WalkMode\crash-*.dmp"
Type: files; Name: "{app}\bin\plugins\PlayTest\BO3Live*.log"
Type: files; Name: "{app}\bin\plugins\PlayTest\BO3Live*.ini"
Type: files; Name: "{app}\bin\plugins\PlayTest\BO3Live*.bin"
Type: files; Name: "{app}\bin\plugins\PlayTest\BO3Live*.txt"
Type: files; Name: "{app}\bin\plugins\RadiantPlus\actionlog*.log"
Type: files; Name: "{app}\bin\plugins\APEPlus\actionlog*.log"
Type: files; Name: "{app}\bin\plugins\LauncherPlus\BuildPlusLight.log"
Type: filesandordirs; Name: "{app}\bin\plugins\LauncherPlus\compile_state"
Type: filesandordirs; Name: "{app}\bin\plugins\TeamCreate\peerlogs"
Type: filesandordirs; Name: "{app}\bin\plugins\RadiantPlus\trace_cache"
Type: filesandordirs; Name: "{app}\bin\plugins\RadiantPlus\load_prefetch"
Type: filesandordirs; Name: "{app}\bin\plugins\LauncherPlus\trace_cache"
Type: filesandordirs; Name: "{app}\bin\plugins\LauncherPlus\light_prefetch"
Type: filesandordirs; Name: "{app}\bin\plugins\LauncherPlus\linker_prefetch"
Type: filesandordirs; Name: "{app}\bin\plugins\LauncherPlus\linker_state"
Type: filesandordirs; Name: "{app}\radiant\fx_thumbs"
Type: filesandordirs; Name: "{localappdata}\RadiantPlugins\TeamCreate\asset_cache"
Type: files; Name: "{localappdata}\RadiantPlugins\TeamCreate\asset_hashes.txt"
Type: filesandordirs; Name: "{localappdata}\RadiantPlugins\WalkMode"

[Code]
function IsGameDir(const Dir: String): Boolean;
begin
  Result := (Dir <> '') and FileExists(AddBackslash(Dir) + 'bin\Radiant_modtools.exe');
end;

{ The game folder is TA_TOOLS_PATH: this process, then the saved user and machine environment }
function ToolsPath(): String;
var
  S: String;
begin
  S := GetEnv('TA_TOOLS_PATH');
  if not IsGameDir(RemoveBackslashUnlessRoot(Trim(S))) then
    if not RegQueryStringValue(HKCU, 'Environment', 'TA_TOOLS_PATH', S) or not IsGameDir(RemoveBackslashUnlessRoot(Trim(S))) then
      if not RegQueryStringValue(HKLM, 'SYSTEM\CurrentControlSet\Control\Session Manager\Environment', 'TA_TOOLS_PATH', S) then
        S := '';
  Result := RemoveBackslashUnlessRoot(Trim(S));
end;

function DefaultGameDir(Param: String): String;
begin
  Result := ToolsPath();
  if Result = '' then
    Result := ExpandConstant('{commonpf32}\Steam\steamapps\common\Call of Duty Black Ops III');
end;

{ Why this folder cannot be used, or '' when it can (checked on the folder page and before installing) }
function GameDirProblem(const Dir: String): String;
var
  Bin: String;
begin
  Result := '';
  if not IsGameDir(Dir) then
  begin
    Result := 'This folder does not contain bin\Radiant_modtools.exe:' + #13#10 + Dir + #13#10#13#10 +
              'Pick the Call of Duty: Black Ops III folder with the mod tools installed. If the mod tools are not installed yet, install them first (Steam: Library > Tools > Call of Duty: Black Ops III - Mod Tools); their installer sets TA_TOOLS_PATH and Setup then finds the folder by itself.';
    exit;
  end;
  { never replace someone else's d3d9.dll (ReShade, DXVK) }
  Bin := AddBackslash(Dir) + 'bin\';
  if FileExists(Bin + 'd3d9.dll') and not FileExists(Bin + 'RadiantLoader.ini') then
    Result := 'There is already a d3d9.dll in' + #13#10 + Bin + #13#10 +
              'that does not belong to MTPlugins (ReShade, DXVK or another wrapper?). MTPlugins needs that file name for its loader.' + #13#10#13#10 +
              'Remove or rename that d3d9.dll, then run Setup again.';
end;

{ Loads the first of the pictures (small to large) that fills the control, else the largest }
procedure FestiveImage(Image: TBitmapImage; const Prefix, Sizes: String);
var
  Rest, Size: String;
  P: Integer;
begin
  Rest := Sizes;
  repeat
    P := Pos(',', Rest);
    if P = 0 then P := Length(Rest) + 1;
    Size := Copy(Rest, 1, P - 1);
    Delete(Rest, 1, P);
  until (Rest = '') or (StrToInt(Copy(Size, 1, Pos('x', Size) - 1)) >= Image.Width);
  ExtractTemporaryFile(Prefix + Size + '.bmp');
  Image.Bitmap.LoadFromFile(ExpandConstant('{tmp}\') + Prefix + Size + '.bmp');
end;

{ December by the PC's date: Santa hat and snow. A picture that fails to load must never stop Setup }
procedure FestiveWizard();
begin
  if WizardSilent or (GetDateTimeString('mm', #0, #0) <> '{#FestiveMonth}') then exit;
  try
    FestiveImage(WizardForm.WizardBitmapImage, 'wizard-festive-', '164x314,192x386,246x459,273x556,328x628,355x700,410x797');
    FestiveImage(WizardForm.WizardBitmapImage2, 'wizard-festive-', '164x314,192x386,246x459,273x556,328x628,355x700,410x797');
    FestiveImage(WizardForm.WizardSmallBitmapImage, 'wizard-small-festive-', '55x55,64x68,83x80,92x97,110x106,119x123,138x140');
  except
    Log('Festive pictures: ' + GetExceptionMessage);
  end;
end;

{ A recorded folder that is no game folder any more (renamed, moved) gives way to TA_TOOLS_PATH }
procedure InitializeWizard();
var
  Tools: String;
begin
  FestiveWizard();
  if (ExpandConstant('{param:DIR}') <> '') or IsGameDir(WizardDirValue) then exit;
  Tools := ToolsPath();
  if IsGameDir(Tools) then WizardForm.DirEdit.Text := Tools;
end;

{ An update shows the folder page only when the recorded folder cannot be used }
function ShouldSkipPage(PageID: Integer): Boolean;
begin
  Result := (PageID = wpSelectDir) and (WizardForm.PrevAppDir <> '') and IsGameDir(WizardDirValue);
end;

function NextButtonClick(CurPageID: Integer): Boolean;
var
  Problem: String;
begin
  Result := True;
  { silent installs skip the page, PrepareToInstall refuses instead }
  if (CurPageID <> wpSelectDir) or WizardSilent then exit;
  Problem := GameDirProblem(WizardDirValue);
  if Problem <> '' then
  begin
    MsgBox(Problem, mbError, MB_OK);
    Result := False;
  end;
end;

{ Add mode: /ADDPLUGIN=Name[,Name] (plugin folder names), run by Browse plugins with the kept Setup.
  Only the named plugins' files are copied, the editors stay open and the loader and host are left alone. }
function AddParam(): String;
begin
  Result := Lowercase(Trim(ExpandConstant('{param:ADDPLUGIN|}')));
end;

function FullRun(): Boolean;
begin
  Result := AddParam() = '';
end;

function Adding(const Name: String): Boolean;
begin
  Result := Pos(',' + Lowercase(Name) + ',', ',' + AddParam() + ',') > 0;
end;

function Wanted(const Name: String): Boolean;
begin
  Result := FullRun or Adding(Name);
end;

function AddsThemes(): Boolean;
begin
  Result := Adding('RadiantPlus') or Adding('APEPlus') or Adding('LauncherPlus');
end;

function Relaunch(): Boolean;
begin
  Result := (ExpandConstant('{param:RELAUNCH|0}') = '1') and FileExists(ExpandConstant('{app}\bin\modlauncher.exe'));
end;

function RelaunchEditor(Value, Exe: String): Boolean;
begin
  Result := (CompareText(ExpandConstant('{param:RELAUNCH|0}'), Value) = 0) and FileExists(ExpandConstant('{app}\bin\' + Exe));
end;

function KeepSetup(): Boolean;
begin
  Result := FullRun and (CompareText(ExpandConstant('{srcexe}'), ExpandConstant('{app}\bin\plugins\uninstall\MTPlugins-Setup.exe')) <> 0);
end;

{ Why add mode cannot run, or '' }
function AddProblem(): String;
var
  Rest: String;
begin
  Result := '';
  if not FileExists(AddBackslash(WizardDirValue) + 'bin\plugins\RadiantPlugins.dll') then
  begin
    Result := '/ADDPLUGIN adds a plugin to an installed MTPlugins, and there is none in' + #13#10 + WizardDirValue;
    exit;
  end;
  Rest := ',' + AddParam() + ',';
  StringChangeEx(Rest, ',teamcreate,', ',', True);
  StringChangeEx(Rest, ',radiantplus,', ',', True);
  StringChangeEx(Rest, ',apeplus,', ',', True);
  StringChangeEx(Rest, ',launcherplus,', ',', True);
  StringChangeEx(Rest, ',playtest,', ',', True);
  if Rest <> ',' then
    Result := '/ADDPLUGIN names a plugin this Setup does not have: ' + Copy(Rest, 2, Length(Rest) - 2);
end;

function PrepareToInstall(var NeedsRestart: Boolean): String;
begin
  Result := GameDirProblem(WizardDirValue);
  if (Result = '') and not FullRun then Result := AddProblem();
end;

{ The DXVK switch copies dxgi.dll and d3d11.dll into bin: remove them only when they still match the shipped copies (SHA-256) }
procedure RemoveDxvkCopy(const Name: String);
var
  Bin, Shipped: String;
begin
  Bin := ExpandConstant('{app}\bin\');
  DeleteFile(Bin + Name + '.dxvk-off');
  Shipped := Bin + 'plugins\RadiantPlus\dxvk\' + Name;
  if not FileExists(Shipped) then Shipped := Bin + 'plugins\APEPlus\dxvk\' + Name;
  if FileExists(Bin + Name) and FileExists(Shipped) then
    try
      if GetSHA256OfFile(Bin + Name) = GetSHA256OfFile(Shipped) then DeleteFile(Bin + Name);
    except
    end;
end;

{ Windows Defender tasks. Returns the PowerShell exit code, -1 if it did not start. Failure is logged, never an install error }
function RunPowerShell(const Params: String): Integer;
var
  Code: Integer;
begin
  if Exec(ExpandConstant('{sys}\WindowsPowerShell\v1.0\powershell.exe'),
          '-NoProfile -NonInteractive -ExecutionPolicy Bypass ' + Params, '', SW_HIDE, ewWaitUntilTerminated, Code) then
    Result := Code
  else
    Result := -1;
end;

{ APE+'s copies of anims that the user's gdt.db already has go again. A failure leaves the full set }
procedure SkipOwnedAssets();
var
  Code: Integer;
begin
  ExtractTemporaryFile('skip_owned.ps1');
  if not ExecAndLogOutput(ExpandConstant('{sys}\WindowsPowerShell\v1.0\powershell.exe'),
                          '-NoProfile -NonInteractive -ExecutionPolicy Bypass -File "' + ExpandConstant('{tmp}\skip_owned.ps1') + '" "' + ExpandConstant('{app}') + '"',
                          '', SW_HIDE, ewWaitUntilTerminated, Code, nil) then
    Code := -1;
  Log(Format('Assets already in gdt.db: %d', [Code]));
end;

{ Verb is Add or Remove: a folder exclusion for Dir }
function DefenderFolder(const Verb, Dir: String): Integer;
var
  Quoted: String;
begin
  Quoted := Dir;
  StringChangeEx(Quoted, '''', '''''', True);
  Result := RunPowerShell('-Command "try { ' + Verb + '-MpPreference -ExclusionPath ''' + Quoted +
                          ''' -ErrorAction Stop; exit 0 } catch { exit 1 }"');
end;

{ Mode add or remove: 0 done, 3 Defender is not the active antivirus, -2 no script }
function DefenderBuildTools(const Mode: String): Integer;
var
  Script: String;
begin
  Script := ExpandConstant('{app}\bin\plugins\LauncherPlus\defender_exclusions.ps1');
  if FileExists(Script) then
    Result := RunPowerShell('-File "' + Script + '" ' + Mode + ' "' + ExpandConstant('{app}\bin') + '"')
  else
    Result := -2;
end;

{ Keys of the shipped template that the installed ini lacks are added with the template's value, existing keys stay }
procedure AddMissingKeys(const Name, Dest: String);
var
  Lines: TArrayOfString;
  I, Eq: Integer;
  Line, Section, Key: String;
begin
  if not FileExists(Dest) then exit;
  ExtractTemporaryFile('template-' + Name + '.ini');
  if not LoadStringsFromFile(ExpandConstant('{tmp}\template-') + Name + '.ini', Lines) then exit;
  Section := '';
  for I := 0 to GetArrayLength(Lines) - 1 do
  begin
    Line := Trim(Lines[I]);
    if (Line = '') or (Line[1] = ';') or (Line[1] = '#') then continue;
    if (Line[1] = '[') and (Line[Length(Line)] = ']') then
    begin
      Section := Copy(Line, 2, Length(Line) - 2);
      continue;
    end;
    Eq := Pos('=', Line);
    if (Section = '') or (Eq < 2) then continue;
    Key := Trim(Copy(Line, 1, Eq - 1));
    if not IniKeyExists(Section, Key, Dest) then
    begin
      SetIniString(Section, Key, Trim(Copy(Line, Eq + 1, Length(Line))), Dest);
      Log(Format('%s: added [%s] %s', [Dest, Section, Key]));
    end;
  end;
end;

procedure AddMissingPluginKeys(const Name: String);
begin
  if Wanted(Name) then AddMissingKeys(Name, ExpandConstant('{app}\bin\plugins\') + Name + '\' + Name + '.ini');
end;

var
  PlayTestExcluded: Boolean;

{ ---- Start menu ---- }
function StartMenuLink(const Name: String): String;
begin
  Result := ExpandConstant('{autoprograms}\Black Ops III Mod Tools\') + Name + '.lnk';
end;

function ShortcutTarget(const Lnk: String): String;
var
  Shell: Variant;
begin
  Result := '';
  try
    Shell := CreateOleObject('WScript.Shell');
    Result := Shell.CreateShortcut(Lnk).TargetPath;
  except
    Log('Cannot read shortcut ' + Lnk);
  end;
end;

function OpensThisInstall(const Target, Exe: String): Boolean;
begin
  Result := CompareText(Target, ExpandConstant('{app}\bin\') + Exe) = 0;
end;

{ True unless the shortcut exists and opens an exe of another folder that still exists }
function ShortcutFree(Name, Exe: String): Boolean;
var
  Target: String;
begin
  Result := True;
  if not FileExists(StartMenuLink(Name)) then exit;
  Target := ShortcutTarget(StartMenuLink(Name));
  Result := (Target = '') or OpensThisInstall(Target, Exe) or not FileExists(Target);
  if not Result then Log('Start menu: ' + Name + ' opens ' + Target + ', left alone');
end;

{ Task unticked: remove only the shortcuts that open this install }
procedure RemoveOwnShortcut(const Name, Exe: String);
begin
  if FileExists(StartMenuLink(Name)) and OpensThisInstall(ShortcutTarget(StartMenuLink(Name)), Exe) then
    DeleteFile(StartMenuLink(Name));
end;

procedure RemoveOwnShortcuts();
begin
  RemoveOwnShortcut('Black Ops III Mod Tools Launcher', 'modlauncher.exe');
  RemoveOwnShortcut('Radiant Black Edition', 'Radiant_modtools.exe');
  RemoveOwnShortcut('Asset Property Editor (APE)', 'asseteditor_modtools.exe');
  RemoveDir(ExpandConstant('{autoprograms}\Black Ops III Mod Tools'));
end;

{ The host gives the shortcuts a holiday icon in December (src/festive_shortcuts.cpp). It is not elevated, so the user who ran
  Setup may write to the all-users ones, and nobody else }
procedure AllowShortcutIcon(const Name, Exe: String);
var
  Code: Integer;
begin
  if not IsAdmin or not FileExists(StartMenuLink(Name)) then exit;
  if not OpensThisInstall(ShortcutTarget(StartMenuLink(Name)), Exe) then exit;
  Code := -1;
  Exec(ExpandConstant('{sys}\icacls.exe'), '"' + StartMenuLink(Name) + '" /grant "' + GetEnv('USERDOMAIN') + '\' + ExpandConstant('{username}') + ':(RX,W)"', '', SW_HIDE, ewWaitUntilTerminated, Code);
  Log(Format('Holiday icon rights on %s: %d', [Name, Code]));
end;

{ Uninstall: taskbar pins get the icon back that the host recorded. The Start menu shortcuts are removed anyway }
procedure RestoreShortcutIcons();
var
  Shell, Lnk: Variant;
  Rec, Path, Icon: String;
  I: Integer;
begin
  Rec := ExpandConstant('{app}\bin\plugins\RadiantPlugins.shortcuts.ini');
  if not FileExists(Rec) then exit;
  for I := 1 to GetIniInt('shortcuts', 'count', 0, 0, 100, Rec) do
  begin
    Path := GetIniString('shortcuts', 'path' + IntToStr(I), '', Rec);
    if (Path = '') or not FileExists(Path) then continue;
    try
      Shell := CreateOleObject('WScript.Shell');
      Lnk := Shell.CreateShortcut(Path);
      Icon := Lnk.IconLocation;
      if Pos('radiantplugins.dll', Lowercase(Icon)) > 0 then
      begin
        Lnk.IconLocation := GetIniString('shortcuts', 'icon' + IntToStr(I), '', Rec) + ',' + GetIniString('shortcuts', 'index' + IntToStr(I), '0', Rec);
        Lnk.Save;
        Log('Own icon back: ' + Path);
      end;
    except
      Log('Cannot restore the icon of ' + Path);
    end;
  end;
end;

procedure CurStepChanged(CurStep: TSetupStep);
var
  Code: Integer;
  Ini: String;
begin
  if (CurStep = ssInstall) and FullRun and not WizardIsTaskSelected('startmenu') then RemoveOwnShortcuts;
  { before the files are copied. Add mode has no task page: adding Play Test acts like the ticked task }
  if (CurStep = ssInstall) and ((FullRun and WizardIsTaskSelected('defenderplaytest')) or (IsAdmin and Adding('PlayTest'))) then
  begin
    Code := DefenderFolder('Add', ExpandConstant('{app}\bin\plugins\PlayTest'));
    Log(Format('Defender folder exclusion for Play Test: %d', [Code]));
    PlayTestExcluded := Code = 0;
  end;
  if (CurStep = ssPostInstall) and FullRun then
  begin
    AllowShortcutIcon('Black Ops III Mod Tools Launcher', 'modlauncher.exe');
    AllowShortcutIcon('Radiant Black Edition', 'Radiant_modtools.exe');
    AllowShortcutIcon('Asset Property Editor (APE)', 'asseteditor_modtools.exe');
  end;
  if CurStep = ssPostInstall then
  begin
    if FullRun then AddMissingKeys('RadiantPlugins', ExpandConstant('{app}\bin\plugins\RadiantPlugins.ini'));
    AddMissingPluginKeys('TeamCreate');
    AddMissingPluginKeys('RadiantPlus');
    AddMissingPluginKeys('APEPlus');
    if Wanted('APEPlus') and WizardIsComponentSelected('apeplus') then SkipOwnedAssets;
    { meshopt_lods replaces meshopt_autolod, so every install starts with meshoptimizer LODs off }
    { autolod_fixes replaces raise_autolod_limit and repair_autolod_normals }
    if Wanted('LauncherPlus') then
    begin
      Ini := ExpandConstant('{app}\bin\plugins\LauncherPlus\LauncherPlus.ini');
      DeleteIniEntry('linker', 'meshopt_autolod', Ini);
      DeleteIniEntry('linker', 'raise_autolod_limit', Ini);
      DeleteIniEntry('linker', 'repair_autolod_normals', Ini);
    end;
    AddMissingPluginKeys('LauncherPlus');
    AddMissingPluginKeys('PlayTest');
  end;
  { PlayTest.ini [defender] is read by Play Test's own offer and repair }
  if (CurStep = ssPostInstall) and PlayTestExcluded then
  begin
    Ini := ExpandConstant('{app}\bin\plugins\PlayTest\PlayTest.ini');
    SetIniString('defender', 'exclusion', '1', Ini);
    SetIniString('defender', 'asked', '1', Ini);
  end;
  { not in add mode (Launcher+ then makes its own offer) }
  if (CurStep = ssPostInstall) and FullRun and WizardIsComponentSelected('buildplus') and IsAdmin then
  begin
    { LauncherPlus.ini [defender] is read by the plugin's menu tick and offer }
    Ini := ExpandConstant('{app}\bin\plugins\LauncherPlus\LauncherPlus.ini');
    if WizardIsTaskSelected('defenderbuild') then
    begin
      Code := DefenderBuildTools('add');
      Log(Format('Defender process exclusions for BuildPlus: %d', [Code]));
      if Code = 0 then
      begin
        SetIniString('defender', 'exclusions', '1', Ini);
        SetIniString('defender', 'applied', GetDateTimeString('yyyy-mm-dd hh:nn', '-', ':'), Ini);
      end;
      { any other failure leaves the plugin's own offer }
      if (Code = 0) or (Code = 3) then SetIniString('defender', 'asked', '1', Ini);
    end
    else
      SetIniString('defender', 'asked', '1', Ini);   { declined here: the launcher does not ask again }
  end;
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
begin
  if CurUninstallStep = usUninstall then
  begin
    RestoreShortcutIcons;
    { before the script goes with the BuildPlus folder }
    if IsAdmin then
    begin
      DefenderBuildTools('remove');
      DefenderFolder('Remove', ExpandConstant('{app}\bin\plugins\PlayTest'));
    end;
    RemoveDxvkCopy('dxgi.dll');
    RemoveDxvkCopy('d3d11.dll');
  end;
end;
