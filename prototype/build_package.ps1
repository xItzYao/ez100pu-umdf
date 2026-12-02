# Builds and signs the WinUSB prototype driver package (no admin needed).
# A fresh self-signed code-signing certificate is created, used once to sign the
# catalog, and its private key is deleted right after, so nothing can be signed
# with it later. Only the public part (ez100pu_prototype.cer) is kept for install.ps1.
$ErrorActionPreference = 'Stop'
$pkg = Join-Path $PSScriptRoot 'package'
$sdk = 'C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64'
$subject = 'CN=EZ100PU Prototype Driver (local only)'

Push-Location $pkg
try {
    Remove-Item ez100pu_winusb.cat, ez100pu_winusb.cdf -ErrorAction SilentlyContinue
    @"
[CatalogHeader]
Name=ez100pu_winusb.cat
ResultDir=.
PublicVersion=0x0000001
EncodingType=0x00010001
CATATTR1=0x10010001:OSAttr:2:10.0

[CatalogFiles]
<hash>ez100pu_winusb.inf=ez100pu_winusb.inf
"@ | Set-Content -Encoding ascii ez100pu_winusb.cdf
    & "$sdk\makecat.exe" -v ez100pu_winusb.cdf
    if ($LASTEXITCODE) { throw "makecat failed ($LASTEXITCODE)" }

    $cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject $subject `
        -CertStoreLocation Cert:\CurrentUser\My -KeyExportPolicy NonExportable `
        -KeyUsage DigitalSignature -NotAfter (Get-Date).AddYears(10)
    try {
        & "$sdk\signtool.exe" sign /fd sha256 /sha1 $cert.Thumbprint /s My ez100pu_winusb.cat
        if ($LASTEXITCODE) { throw "signtool failed ($LASTEXITCODE)" }
        Export-Certificate -Cert $cert -FilePath (Join-Path $PSScriptRoot 'ez100pu_prototype.cer') | Out-Null
    } finally {
        # Delete the certificate together with its private key.
        Remove-Item "Cert:\CurrentUser\My\$($cert.Thumbprint)" -DeleteKey
    }
    Remove-Item ez100pu_winusb.cdf
    "Signed with $($cert.Thumbprint); private key deleted."
} finally { Pop-Location }
