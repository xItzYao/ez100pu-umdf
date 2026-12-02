# Installs the WinUSB prototype package for the EZ100PU. Run as Administrator.
# 1. Trusts the prototype certificate (public key only; its private key was deleted after signing).
# 2. Removes Castles' ezusb.inf package, which Windows would otherwise prefer but cannot load
#    with memory integrity on. Restore it with uninstall.ps1.
# 3. Adds the prototype package and installs it on the plugged-in reader.
$ErrorActionPreference = 'Stop'
if (-not ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
        [Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Please run this script from an Administrator PowerShell.'
}
$cer = Join-Path $PSScriptRoot 'ez100pu_prototype.cer'
foreach ($store in 'Root', 'TrustedPublisher') {
    Import-Certificate -FilePath $cer -CertStoreLocation "Cert:\LocalMachine\$store" | Out-Null
    "Trusted certificate in LocalMachine\$store"
}

$castles = pnputil /enum-drivers | Out-String
foreach ($m in [regex]::Matches($castles, '(oem\d+\.inf)\s+Original Name:\s+ezusb\.inf')) {
    $oem = $m.Groups[1].Value
    "Removing Castles driver package $oem"
    pnputil /delete-driver $oem /uninstall /force
}

pnputil /add-driver (Join-Path $PSScriptRoot 'package\ez100pu_winusb.inf') /install
pnputil /scan-devices | Out-Null
Get-PnpDevice -PresentOnly | Where-Object InstanceId -like 'USB\VID_0CA6&PID_0010*' |
    Format-Table FriendlyName, Status, Class -AutoSize
