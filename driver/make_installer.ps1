# Packs the signed driver (out\package, from build.ps1) and the installer scripts into
#   out\EZ100PU_Setup.exe  - one-file installer (IExpress self-extractor, runs install.cmd)
#   out\EZ100PU_Setup.zip  - the same files, for PCs where the .exe is blocked
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$out = Join-Path $root 'out'
$stage = Join-Path $out 'installer'
Remove-Item $stage -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory $stage | Out-Null

foreach ($f in 'ez100pu.inf', 'ez100pu.dll', 'ez100pu.cat') { Copy-Item "$out\package\$f" $stage }
Copy-Item "$out\ez100pu.cer", "$root\installer\install.cmd", "$root\installer\uninstall.cmd" $stage
# Windows PowerShell 5.1 reads BOM-less scripts as the ANSI code page, so save them as UTF-8 with BOM.
$bom = New-Object Text.UTF8Encoding $true
foreach ($f in 'setup.ps1', 'uninstall.ps1') {
    [IO.File]::WriteAllText("$stage\$f", [IO.File]::ReadAllText("$root\installer\$f"), $bom)
}

$files = Get-ChildItem $stage -File | Sort-Object Name
# IExpress fails (exit 1, no message) with this project's long paths, so it works in a short temp folder.
$work = Join-Path $env:TEMP 'ezsetup'
Remove-Item $work -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory "$work\s" | Out-Null
Copy-Item "$stage\*" "$work\s"
$exe = Join-Path $work 'EZ100PU_Setup.exe'
$sed = Join-Path $work 'EZ100PU_Setup.sed'
$strings = for ($i = 0; $i -lt $files.Count; $i++) { "FILE$i=`"$($files[$i].Name)`"" }
$entries = for ($i = 0; $i -lt $files.Count; $i++) { "%FILE$i%=" }
@"
[Version]
Class=IEXPRESS
SEDVersion=3
[Options]
PackagePurpose=InstallApp
ShowInstallProgramWindow=0
HideExtractAnimation=1
UseLongFileName=1
InsideCompressed=0
CAB_FixedSize=0
CAB_ResvCodeSigning=0
RebootMode=N
InstallPrompt=%InstallPrompt%
DisplayLicense=%DisplayLicense%
FinishMessage=%FinishMessage%
TargetName=%TargetName%
FriendlyName=%FriendlyName%
AppLaunched=%AppLaunched%
PostInstallCmd=%PostInstallCmd%
AdminQuietInstCmd=%AdminQuietInstCmd%
UserQuietInstCmd=%UserQuietInstCmd%
SourceFiles=SourceFiles
[Strings]
InstallPrompt=
DisplayLicense=
FinishMessage=
TargetName=$exe
FriendlyName=EZ100PU Driver Setup
AppLaunched=cmd /c install.cmd
PostInstallCmd=<None>
AdminQuietInstCmd=
UserQuietInstCmd=
$($strings -join "`r`n")
[SourceFiles]
SourceFiles0=$work\s\
[SourceFiles0]
$($entries -join "`r`n")
"@ | Set-Content -Encoding ascii $sed

$p = Start-Process "$env:windir\System32\iexpress.exe" -ArgumentList '/N', '/Q', $sed -Wait -PassThru
if (-not (Test-Path $exe)) { throw "IExpress failed (exit $($p.ExitCode))" }
Copy-Item $exe $out -Force
Remove-Item $work -Recurse -Force
$exe = Join-Path $out 'EZ100PU_Setup.exe'
Remove-Item "$out\EZ100PU_Setup.sed" -ErrorAction SilentlyContinue

$zip = Join-Path $out 'EZ100PU_Setup.zip'
Remove-Item $zip -Force -ErrorAction SilentlyContinue
Compress-Archive "$stage\*" $zip
Get-Item $exe, $zip | Format-Table Name, Length -AutoSize
