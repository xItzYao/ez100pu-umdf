# EZ100PU 讀卡機驅動程式安裝 (UMDF 版，可在開啟「記憶體完整性」時使用)
# 由 install.cmd 以系統管理員身分執行。所有檔案都在這個腳本旁邊。
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$installDir = Join-Path $env:ProgramFiles 'EZ100PU UMDF'
$uninstallKey = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\EZ100PU_UMDF'
$version = '1.0.1'

function Step($text) { Write-Host "`n== $text" -ForegroundColor Cyan }

try {
    if (-not ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
            [Security.Principal.WindowsBuiltInRole]::Administrator)) {
        throw '需要系統管理員權限，請改用 install.cmd 執行。'
    }
    Write-Host "EZ100PU 讀卡機驅動程式 $version 安裝程式" -ForegroundColor White

    Step '1/6 信任驅動程式憑證'
    # 這張自簽憑證只用來簽這個驅動程式，簽完私鑰就刪除了，無法再拿來簽其他東西。
    $cer = New-Object Security.Cryptography.X509Certificates.X509Certificate2 "$here\ez100pu.cer"
    foreach ($store in 'Root', 'TrustedPublisher') {
        Get-ChildItem "Cert:\LocalMachine\$store" |
            Where-Object { $_.Subject -match 'EZ100PU (UMDF Driver|Prototype Driver)' -and $_.Thumbprint -ne $cer.Thumbprint } |
            ForEach-Object { Remove-Item $_.PSPath; "  移除舊版憑證 $($_.Thumbprint) ($store)" }
        if (-not (Test-Path "Cert:\LocalMachine\$store\$($cer.Thumbprint)")) {
            Import-Certificate -FilePath "$here\ez100pu.cer" -CertStoreLocation "Cert:\LocalMachine\$store" | Out-Null
        }
    }
    "  憑證 $($cer.Thumbprint)"

    Step '2/6 移除舊的 EZ100PU 驅動程式'
    # ezusb.inf 是 Castles 原廠驅動 (核心模式，會被記憶體完整性擋下，造成代碼 39)。
    $old = Get-WindowsDriver -Online | Where-Object {
        (Split-Path $_.OriginalFileName -Leaf) -in 'ezusb.inf', 'ez100pu.inf', 'ez100pu_winusb.inf' }
    foreach ($d in $old) {
        "  移除 $(Split-Path $d.OriginalFileName -Leaf) ($($d.Driver))"
        pnputil /delete-driver $d.Driver /uninstall /force | Out-Null
    }
    if (-not $old) { '  沒有舊版驅動程式' }

    Step '3/6 檢查智慧卡服務的登錄檔權限'
    # 智慧卡服務 (SCardSvr) 必須能在 Calais\Readers 底下建立讀卡機項目，否則會默默丟掉讀卡機，
    # 程式只會看到「智慧卡服務未執行」。有些電腦的這個機碼只剩唯讀權限，在這裡補上。
    $calais = 'HKLM:\SOFTWARE\Microsoft\Cryptography\Calais'
    if (-not (Test-Path $calais)) { New-Item $calais -Force | Out-Null }
    $scardSid = 'S-1-5-80-1209419826-1829913269-3824447628-1153237837-3789837839'   # NT SERVICE\SCardSvr
    $okSids = $scardSid, 'S-1-5-19'                                                 # 或 LOCAL SERVICE
    $acl = Get-Acl $calais
    $canWrite = $acl.Access | Where-Object {
        $_.AccessControlType -eq 'Allow' -and
        ($_.RegistryRights -band [Security.AccessControl.RegistryRights]::CreateSubKey) -and
        ($_.InheritanceFlags -band [Security.AccessControl.InheritanceFlags]::ContainerInherit) -and
        $(try { $_.IdentityReference.Translate([Security.Principal.SecurityIdentifier]).Value -in $okSids } catch { $false })
    }
    if ($canWrite) {
        '  權限正常'
    } else {
        New-Item -ItemType Directory -Force $installDir | Out-Null
        $backup = Join-Path $installDir 'calais_acl_backup.txt'
        if (-not (Test-Path $backup)) { $acl.Sddl | Out-File $backup -Encoding ascii }
        $sid = New-Object Security.Principal.SecurityIdentifier $scardSid
        $acl.AddAccessRule((New-Object Security.AccessControl.RegistryAccessRule($sid, 'FullControl',
            'ContainerInherit', 'None', 'Allow')))
        Set-Acl $calais $acl
        "  已讓智慧卡服務可以寫入 Calais (原本的權限備份在 $backup)"
        $aclChanged = $true
    }

    Step '4/6 安裝驅動程式'
    pnputil /add-driver "$here\ez100pu.inf" /install | Out-Null
    # 0 = 成功, 259 = 目前沒有插著讀卡機 (之後插上會自動套用), 3010 = 需要重新開機
    if ($LASTEXITCODE -notin 0, 259, 3010) { throw "pnputil 安裝失敗 (代碼 $LASTEXITCODE)" }
    '  驅動程式已加入系統'

    Step '5/6 啟動智慧卡服務'
    # Replacing the driver removes the reader for a moment, and the service stops by itself when its
    # last reader goes away, so it may be stopping or starting right now. Wait for it to settle.
    Set-Service SCardSvr -StartupType Automatic
    $svc = Get-Service SCardSvr
    for ($i = 0; $i -lt 30 -and $svc.Status -in 'StopPending', 'StartPending'; $i++) { Start-Sleep 1; $svc.Refresh() }
    try {
        if ($svc.Status -ne 'Running') { Start-Service SCardSvr }
        elseif ($aclChanged) { Restart-Service SCardSvr -Force -WarningAction SilentlyContinue }  # re-read readers with the new permission
        '  完成'
    } catch {
        Write-Host "  智慧卡服務暫時無法重新啟動 ($($_.Exception.Message))，重新開機後就會生效。" -ForegroundColor Yellow
    }

    Step '6/6 登記到「已安裝的應用程式」'
    New-Item -ItemType Directory -Force $installDir | Out-Null
    Copy-Item "$here\uninstall.ps1", "$here\uninstall.cmd" $installDir -Force
    New-Item $uninstallKey -Force | Out-Null
    $props = @{
        DisplayName     = 'EZ100PU 讀卡機驅動程式 (UMDF)'
        DisplayVersion  = $version
        Publisher       = 'EZ100PU UMDF (local)'
        InstallLocation = $installDir
        UninstallString = "`"$installDir\uninstall.cmd`""
        NoModify        = 1
        NoRepair        = 1
    }
    foreach ($k in $props.Keys) {
        $type = if ($props[$k] -is [int]) { 'DWord' } else { 'String' }
        New-ItemProperty $uninstallKey -Name $k -Value $props[$k] -PropertyType $type -Force | Out-Null
    }
    '  可從「設定 > 應用程式」解除安裝'

    Start-Sleep -Seconds 3
    Write-Host "`n安裝完成。" -ForegroundColor Green
    $readers = Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object InstanceId -like 'USB\VID_0CA6&PID_0010*'
    if ($readers) {
        $readers | Format-Table @{n = '讀卡機'; e = { $_.FriendlyName } }, @{n = '狀態'; e = { $_.Status } } -AutoSize | Out-String | Write-Host
    } else {
        Write-Host '目前沒有插著 EZ100PU，插上後就會自動使用這個驅動程式。'
    }
    Write-Host '建議重新開機一次，讓已經開著的程式 (例如報稅、聯徵中心元件) 重新連上智慧卡服務。' -ForegroundColor Yellow
    exit 0
} catch {
    Write-Host "`n安裝失敗：$($_.Exception.Message)" -ForegroundColor Red
    exit 1
}
