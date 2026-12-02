# Installs (or updates) the EZ100PU UMDF driver from out\package. Run as Administrator.
# - Trusts out\ez100pu.cer (public key only) and removes certificates of earlier builds.
# - Removes the WinUSB prototype package and any earlier build of this driver.
$ErrorActionPreference = 'Stop'
if (-not ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
        [Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Please run this script from an Administrator PowerShell.'
}
$out = Join-Path $PSScriptRoot 'out'
$cer = New-Object Security.Cryptography.X509Certificates.X509Certificate2 "$out\ez100pu.cer"

foreach ($store in 'Root', 'TrustedPublisher') {
    Get-ChildItem "Cert:\LocalMachine\$store" |
        Where-Object { $_.Subject -match 'EZ100PU (UMDF Driver|Prototype Driver)' -and $_.Thumbprint -ne $cer.Thumbprint } |
        ForEach-Object { Remove-Item $_.PSPath; "Removed old certificate $($_.Thumbprint) from $store" }
    if (-not (Test-Path "Cert:\LocalMachine\$store\$($cer.Thumbprint)")) {
        Import-Certificate -FilePath "$out\ez100pu.cer" -CertStoreLocation "Cert:\LocalMachine\$store" | Out-Null
        "Trusted $($cer.Thumbprint) in $store"
    }
}

# Get-WindowsDriver returns structured data, unlike pnputil's localized text output.
Get-WindowsDriver -Online |
    Where-Object { (Split-Path $_.OriginalFileName -Leaf) -in 'ez100pu_winusb.inf', 'ez100pu.inf', 'ezusb.inf' } |
    ForEach-Object {
        "Removing $(Split-Path $_.OriginalFileName -Leaf) ($($_.Driver))"
        pnputil /delete-driver $_.Driver /uninstall /force | Out-Null
    }

pnputil /add-driver "$out\package\ez100pu.inf" /install
pnputil /scan-devices | Out-Null
Start-Sleep -Seconds 2
Get-PnpDevice -PresentOnly | Where-Object InstanceId -like 'USB\VID_0CA6&PID_0010*' |
    Format-Table FriendlyName, Status, Class, Problem -AutoSize
