# Builds eztool.exe (WinUSB test tool) and the UMDF driver package, then signs the package.
#   .\build.ps1            build tool + driver + signed package (out\package)
#   .\build.ps1 -ToolOnly  build only eztool.exe
# Signing uses a fresh self-signed certificate whose private key is deleted right after
# signing; install.ps1 trusts only the public part (out\ez100pu.cer).
param([switch]$ToolOnly)
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$out = Join-Path $root 'out'
New-Item -ItemType Directory -Force $out, "$out\obj", "$out\package" | Out-Null

# --- MSVC environment
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -products * -latest -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw 'MSVC build tools not found' }
cmd /c "`"$vs\VC\Auxiliary\Build\vcvars64.bat`" >nul 2>&1 && set" | ForEach-Object {
    if ($_ -match '^([^=]+)=(.*)$') { Set-Item "env:$($Matches[1])" $Matches[2] }
}

$common = '/nologo', '/std:c++17', '/O2', '/MT', '/W4', '/EHsc', '/Zi', '/DUNICODE', '/D_UNICODE'
# /PDBALTPATH:%_PDB% (below) stores only the .pdb file name in the binaries, not this machine's build path.
$core = "$root\core\ccid.cpp", "$root\core\slot.cpp"

& cl @common "/Fo$out\obj\\" "/Fd$out\obj\eztool.pdb" @core "$root\tool\eztool.cpp" "/Fe$out\eztool.exe" /link /DEBUG /PDBALTPATH:%_PDB%
if ($LASTEXITCODE) { throw 'eztool build failed' }
if ($ToolOnly) { return }

# --- UMDF 2 driver
$kit = 'C:\Program Files (x86)\Windows Kits\10'
# WDF headers/libs come from the official WDK NuGet package extracted into ..\tools\wdk.
# UMDF 2.15 ships with every Windows 10/11 release, so the driver loads on all of them.
$wdk = Join-Path $root '..\tools\wdk\c'
$umdf = Get-Item "$wdk\Include\wdf\umdf\2.15"
$minor = '15'
$umdfLib = "$wdk\Lib\wdf\umdf\x64\2.15"
"UMDF $($umdf.Name)"
& cl @common /LD "/DUMDF_VERSION_MAJOR=2" "/DUMDF_VERSION_MINOR=$minor" "/I$($umdf.FullName)" `
    "/Fo$out\obj\\" "/Fd$out\obj\ez100pu.pdb" @core "$root\umdf\driver.cpp" "/Fe$out\ez100pu.dll" `
    /link /DEBUG /PDBALTPATH:%_PDB% "/LIBPATH:$umdfLib" WdfDriverStubUm.lib ntdll.lib
if ($LASTEXITCODE) { throw 'driver build failed' }

# --- package + signing
$pkg = "$out\package"
Remove-Item "$pkg\*" -Force -ErrorAction SilentlyContinue
Copy-Item "$out\ez100pu.dll" $pkg
(Get-Content "$root\umdf\ez100pu.inf" -Raw) -replace 'UmdfLibraryVersion = [\d.]+', "UmdfLibraryVersion = $($umdf.Name).0" |
    Set-Content -Encoding ascii "$pkg\ez100pu.inf"

$sdk = Get-ChildItem "$kit\bin" -Directory -Filter '10.*' | Sort-Object { [version]$_.Name } | Select-Object -Last 1
$signtool = "$($sdk.FullName)\x64\signtool.exe"
$makecat = "$($sdk.FullName)\x64\makecat.exe"
$cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject 'CN=EZ100PU UMDF Driver (local only)' `
    -CertStoreLocation Cert:\CurrentUser\My -KeyExportPolicy NonExportable -KeyUsage DigitalSignature `
    -NotAfter (Get-Date).AddYears(10)
try {
    & $signtool sign /q /fd sha256 /sha1 $cert.Thumbprint /s My "$pkg\ez100pu.dll"
    if ($LASTEXITCODE) { throw 'signing dll failed' }
    Push-Location $pkg
    try {
        @"
[CatalogHeader]
Name=ez100pu.cat
ResultDir=.
PublicVersion=0x0000001
EncodingType=0x00010001
CATATTR1=0x10010001:OSAttr:2:10.0

[CatalogFiles]
<hash>ez100pu.inf=ez100pu.inf
<hash>ez100pu.dll=ez100pu.dll
"@ | Set-Content -Encoding ascii ez100pu.cdf
        & $makecat ez100pu.cdf | Out-Null
        if ($LASTEXITCODE) { throw 'makecat failed' }
        Remove-Item ez100pu.cdf
    } finally { Pop-Location }
    & $signtool sign /q /fd sha256 /sha1 $cert.Thumbprint /s My "$pkg\ez100pu.cat"
    if ($LASTEXITCODE) { throw 'signing catalog failed' }
    Export-Certificate -Cert $cert -FilePath "$out\ez100pu.cer" | Out-Null
} finally {
    Remove-Item "Cert:\CurrentUser\My\$($cert.Thumbprint)" -DeleteKey
}
"Package ready in $pkg (signed by $($cert.Thumbprint), private key deleted)"
