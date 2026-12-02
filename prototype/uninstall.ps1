# Undoes install.ps1. Run as Administrator.
# Removes the prototype package and its certificate, and re-adds Castles' original ezusb.inf
# (from ..\original) so the machine is back where it started.
$ErrorActionPreference = 'Stop'
if (-not ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
        [Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Please run this script from an Administrator PowerShell.'
}
$drivers = pnputil /enum-drivers | Out-String
foreach ($m in [regex]::Matches($drivers, '(oem\d+\.inf)\s+Original Name:\s+ez100pu_winusb\.inf')) {
    "Removing prototype package $($m.Groups[1].Value)"
    pnputil /delete-driver $m.Groups[1].Value /uninstall /force
}

$thumb = (New-Object Security.Cryptography.X509Certificates.X509Certificate2 (Join-Path $PSScriptRoot 'ez100pu_prototype.cer')).Thumbprint
foreach ($store in 'Root', 'TrustedPublisher') {
    $path = "Cert:\LocalMachine\$store\$thumb"
    if (Test-Path $path) { Remove-Item $path; "Removed certificate from LocalMachine\$store" }
}

pnputil /add-driver (Join-Path $PSScriptRoot '..\original\ezusb.inf')
pnputil /scan-devices | Out-Null
