# Lets the Smart Card service write its reader list again. Run as Administrator.
# SCardSvr (running as NT AUTHORITY\LocalService, service SID NT SERVICE\SCardSvr) must create
# HKLM\SOFTWARE\Microsoft\Cryptography\Calais\Readers\<reader name> when a reader arrives. On this PC
# the Calais key only has inherited ACEs (read-only for services), so that fails with
# ERROR_ACCESS_DENIED and the service drops every reader. This adds one ACE: NT SERVICE\SCardSvr
# full control on Calais and its subkeys. The old ACL is saved first; -Revert restores it.
param([switch]$Revert)
$ErrorActionPreference = 'Stop'
if (-not ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
        [Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Please run this script from an Administrator PowerShell.'
}
$key = 'HKLM:\SOFTWARE\Microsoft\Cryptography\Calais'
$backup = Join-Path $PSScriptRoot 'out\calais_acl_backup.txt'

if ($Revert) {
    $acl = Get-Acl $key
    $acl.SetSecurityDescriptorSddlForm((Get-Content $backup -Raw).Trim())
    Set-Acl $key $acl
    "Restored the original ACL from $backup"
} else {
    New-Item -ItemType Directory -Force (Split-Path $backup) | Out-Null
    if (-not (Test-Path $backup)) { (Get-Acl $key).Sddl | Out-File $backup -Encoding ascii }
    $acl = Get-Acl $key
    $rule = New-Object Security.AccessControl.RegistryAccessRule('NT SERVICE\SCardSvr', 'FullControl',
        'ContainerInherit', 'None', 'Allow')
    $acl.AddAccessRule($rule)
    Set-Acl $key $acl
    "Granted NT SERVICE\SCardSvr full control on $key (old ACL saved to $backup)"
}

Restart-Service SCardSvr -Force
Start-Sleep -Seconds 3
certutil -scinfo -silent 2>&1 | Select-Object -First 8
