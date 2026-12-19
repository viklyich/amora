#define Version GetStringFileInfo("output\stage\amora.exe", PRODUCT_VERSION)
#dim Extensions[59] {"bmp", "gif", "ico", "jpeg", "jpg", "png", "tif", "tiff", "webp", "arw", "cr2", "cr3", "dng", "nef", "orf", "raf", "rw2", "heic", "heif", "hif", "avif", "jxl", "jxr", "wdp", "hdp", "dds", "jpe", "jfif", "jfi", "dib", "apng", "psd", "psb", "tga", "qoi", "pbm", "pgm", "ppm", "pnm", "pam", "pfm", "phm", "hdr", "exr", "3fr", "crw", "dcr", "erf", "fff", "iiq", "kdc", "mos", "mrw", "nrw", "pef", "rwl", "sr2", "srf", "srw"}
#define Component(Ext) (Ext == "3fr" ? "raw" : "") + Ext
#define Codec(Store, Name, Package) "Filename: ""ms-windows-store://pdp/?ProductId=" + Store + """; Description: ""Get " + Name + " from the Microsoft Store""; Flags: shellexec postinstall unchecked skipifsilent nowait; Check: LacksPackage('" + Package + "')"
#define I

[Setup]
AppId={{BC3EC5CA-6B48-453E-B168-89AD7490D636}
AppName=amora
AppVersion={#Version}
VersionInfoVersion={#Version}
DefaultDirName={localappdata}\Programs\amora
DisableDirPage=no
DisableProgramGroupPage=yes
PrivilegesRequired=lowest
SetupArchitecture=x64
MinVersion=10.0.14393
ChangesAssociations=yes
SolidCompression=yes
WizardStyle=modern
WizardImageFile=output\wizard.png
WizardSmallImageFile=output\wizard-small.png
SetupIconFile=..\amora\res\amora.ico
UninstallDisplayIcon={app}\amora.exe
LicenseFile=..\amora\LICENSE
OutputDir=output
OutputBaseFilename=amora-{#Version}-windows-x64-setup

[Messages]
WizardSelectComponents=File extensions
SelectComponentsDesc=Choose which file extensions to register with amora.
SelectComponentsLabel2=Register all supported extensions or choose them individually. You can set amora as the default in Windows Settings.

[Types]
Name: "none"; Description: "Skip file registration"
Name: "all"; Description: "All supported extensions"
Name: "custom"; Description: "Choose extensions"; Flags: iscustom

[Components]
#sub ComponentEntry
Name: "{#Component(Extensions[I])}"; Description: "{#UpperCase(Extensions[I])} image (.{#Extensions[I]})"; Types: all
#endsub
#for {I = 0; I < DimOf(Extensions); I++} ComponentEntry

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"
Name: "updates"; Description: "Check for updates once a week"

[InstallDelete]
Type: files; Name: "{userdesktop}\amora.lnk"; Tasks: not desktopicon; Check: HadDesktopShortcut

[Files]
Source: "output\stage\*"; DestDir: "{app}"; Flags: ignoreversion recursesubdirs

[Icons]
Name: "{userprograms}\amora"; Filename: "{app}\amora.exe"; WorkingDir: "{app}"
Name: "{userdesktop}\amora"; Filename: "{app}\amora.exe"; WorkingDir: "{app}"; Tasks: desktopicon

[Registry]
Root: HKCU; Subkey: "Software\RegisteredApplications"; ValueType: string; ValueName: "amora.Viewer"; ValueData: "Software\amora\Viewer\Capabilities"; Flags: uninsdeletevalue; Check: HasSelectedExtensions
Root: HKCU; Subkey: "Software\amora\Viewer\Capabilities"; ValueType: string; ValueName: "ApplicationName"; ValueData: "amora"; Flags: uninsdeletekey; Check: HasSelectedExtensions
Root: HKCU; Subkey: "Software\amora\Viewer\Capabilities"; ValueType: string; ValueName: "ApplicationDescription"; ValueData: "View photos, animations, HDR images, and camera RAW files."; Check: HasSelectedExtensions
Root: HKCU; Subkey: "Software\amora\Viewer\Capabilities"; ValueType: string; ValueName: "ApplicationIcon"; ValueData: """{app}\amora.exe"",0"; Check: HasSelectedExtensions
Root: HKCU; Subkey: "Software\RegisteredApplications"; ValueType: none; ValueName: "amora.Viewer"; Flags: deletevalue dontcreatekey; Check: not HasSelectedExtensions
Root: HKCU; Subkey: "Software\amora\Viewer\Capabilities"; ValueType: none; Flags: deletekey; Check: not HasSelectedExtensions
Root: HKCU; Subkey: "Software\amora\Viewer\Updates"; ValueType: dword; ValueName: "Enabled"; ValueData: 1; Flags: uninsdeletekey; Tasks: updates
Root: HKCU; Subkey: "Software\amora\Viewer\Updates"; ValueType: none; Flags: deletekey; Tasks: not updates
#sub Association
  #define Ext Extensions[I]
  #define ProgId "amora.Image." + Ext
Root: HKCU; Subkey: "Software\Classes\{#ProgId}"; ValueType: string; ValueData: "{#UpperCase(Ext)} image (.{#Ext})"; Flags: uninsdeletekey; Components: {#Component(Ext)}
Root: HKCU; Subkey: "Software\Classes\{#ProgId}\DefaultIcon"; ValueType: string; ValueData: """{app}\amora.exe"",0"; Components: {#Component(Ext)}
Root: HKCU; Subkey: "Software\Classes\{#ProgId}\shell\open\command"; ValueType: string; ValueData: """{app}\amora.exe"" ""%1"""; Components: {#Component(Ext)}
Root: HKCU; Subkey: "Software\Classes\.{#Ext}\OpenWithProgids"; ValueType: string; ValueName: "{#ProgId}"; Flags: uninsdeletevalue; Components: {#Component(Ext)}
Root: HKCU; Subkey: "Software\amora\Viewer\Capabilities\FileAssociations"; ValueType: string; ValueName: ".{#Ext}"; ValueData: "{#ProgId}"; Components: {#Component(Ext)}
Root: HKCU; Subkey: "Software\Classes\{#ProgId}"; ValueType: none; Flags: deletekey; Components: not {#Component(Ext)}
Root: HKCU; Subkey: "Software\Classes\.{#Ext}\OpenWithProgids"; ValueType: none; ValueName: "{#ProgId}"; Flags: deletevalue dontcreatekey; Components: not {#Component(Ext)}
Root: HKCU; Subkey: "Software\amora\Viewer\Capabilities\FileAssociations"; ValueType: none; ValueName: ".{#Ext}"; Flags: deletevalue dontcreatekey; Components: not {#Component(Ext)}
#endsub
#for {I = 0; I < DimOf(Extensions); I++} Association

[Run]
Filename: "ms-settings:defaultapps?registeredAppUser=amora.Viewer"; Description: "Open Windows Default Apps settings"; Flags: shellexec postinstall unchecked skipifsilent nowait; Check: HasSelectedExtensions
{#Codec("9PMMSR1CGPWG", "HEIF for HEIC and AVIF images (free)", "Microsoft.HEIFImageExtension")}; Components: heic heif hif avif
{#Codec("9NMZLZ57R3T7", "HEVC for HEIC photos ($0.99)", "Microsoft.HEVCVideoExtension")}; Components: heic heif hif
{#Codec("9MVZQVXJBQ9V", "AV1 for AVIF images (free)", "Microsoft.AV1VideoExtension")}; Components: avif
{#Codec("9MZPRTH5C0TB", "JPEG XL (free)", "Microsoft.JPEG-XLImageExtension")}; Components: jxl; MinVersion: 10.0.26100

[Code]
function HasSelectedExtensions: Boolean;
begin
  Result := WizardSelectedComponents(False) <> '';
end;

function LacksPackage(Name: String): Boolean;
var
  Packages: TArrayOfString;
  I: Integer;
begin
  Result := True;
  if RegGetSubkeyNames(HKCU, 'Software\Classes\Local Settings\Software\Microsoft\Windows\CurrentVersion\AppModel\Repository\Packages', Packages) then
    for I := 0 to GetArrayLength(Packages) - 1 do
      if Pos(Name, Packages[I]) = 1 then
        Result := False;
end;

function HadDesktopShortcut: Boolean;
begin
  Result := GetPreviousData('DesktopShortcut', '0') = '1';
end;

procedure RegisterPreviousData(PreviousDataKey: Integer);
begin
  if WizardIsTaskSelected('desktopicon') then
    SetPreviousData(PreviousDataKey, 'DesktopShortcut', '1')
  else
    SetPreviousData(PreviousDataKey, 'DesktopShortcut', '0');
end;
