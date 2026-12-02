# Records what the Windows Smart Card service does with the EZ100PU reader. Run as Administrator.
# Restarts the reader once while an ETW trace of the smart card components is running, then
# writes the decoded events to out\trace\. Records no card data (the driver only sends SELECT).
$ErrorActionPreference = 'Stop'
if (-not ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
        [Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Please run this script from an Administrator PowerShell.'
}
$dir = Join-Path $PSScriptRoot 'out\trace'
New-Item -ItemType Directory -Force $dir | Out-Null
Remove-Item "$dir\*" -Force -ErrorAction SilentlyContinue
$name = 'ez100pu_scard'
logman stop $name -ets 2>$null | Out-Null

$providers = @(
    '{4FCBF664-A33A-4652-B436-9D558983D955}'   # Microsoft-Windows-Smartcard-Server
    '{AEDD909F-41C6-401A-9E41-DFC33006AF5D}'   # Microsoft-Windows-Smartcard-Trigger
    '{AAEAC398-3028-487C-9586-44EACAD03637}'   # Microsoft-Windows-SmartCard-DeviceEnum
    '{13038E47-FFEC-425D-BC69-5707708075FE}'   # scardsvr (WPP)
    '{3FCE7C5F-FB3B-4BCE-A9D8-55CC0CE1CF01}'   # winscard (WPP)
)
logman create trace $name -ets -o "$dir\scard.etl" -p $providers[0] 0xffffffffffffffff 0xff | Out-Null
foreach ($p in $providers[1..($providers.Count - 1)]) {
    logman update trace $name -ets -p $p 0xffffffffffffffff 0xff | Out-Null
}
"Tracing; restarting the reader..."
$dev = Get-PnpDevice -PresentOnly | Where-Object InstanceId -like 'USB\VID_0CA6&PID_0010*' | Select-Object -First 1
if (-not $dev) { logman stop $name -ets | Out-Null; throw 'EZ100PU not found - is it plugged in?' }
pnputil /restart-device "$($dev.InstanceId)" | Out-Null
Start-Sleep -Seconds 8
certutil -scinfo -silent 2>&1 | Select-Object -First 5 | Out-File "$dir\certutil.txt"
Start-Sleep -Seconds 2
logman stop $name -ets | Out-Null

tracerpt "$dir\scard.etl" -o "$dir\scard.xml" -of XML -y 2>&1 | Out-Null
Get-WinEvent -Path "$dir\scard.etl" -Oldest -ErrorAction SilentlyContinue |
    ForEach-Object { '{0:HH:mm:ss.fff} {1} {2} {3}' -f $_.TimeCreated, $_.ProviderName, $_.Id, ($_.Message -replace '\s+', ' ') } |
    Out-File "$dir\scard.txt"
"Done. $((Get-Content "$dir\scard.txt" -ErrorAction SilentlyContinue).Count) decoded events in $dir"
