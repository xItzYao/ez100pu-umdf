# EZ100PU 讀卡機驅動程式 (UMDF) 解除安裝。由 uninstall.cmd 以系統管理員身分執行。
# 移除驅動程式、它的憑證和「已安裝的應用程式」項目。
# 智慧卡服務在 Calais 機碼的寫入權限會保留：那是 Windows 本來就需要的，任何讀卡機都用得到。
$ErrorActionPreference = 'Stop'
$installDir = Join-Path $env:ProgramFiles 'EZ100PU UMDF'
try {
    Write-Host 'EZ100PU 讀卡機驅動程式 (UMDF) 解除安裝' -ForegroundColor White
    Get-WindowsDriver -Online |
        Where-Object { (Split-Path $_.OriginalFileName -Leaf) -eq 'ez100pu.inf' } |
        ForEach-Object {
            "  移除驅動程式 $($_.Driver)"
            pnputil /delete-driver $_.Driver /uninstall /force | Out-Null
        }
    foreach ($store in 'Root', 'TrustedPublisher') {
        Get-ChildItem "Cert:\LocalMachine\$store" |
            Where-Object { $_.Subject -match 'EZ100PU (UMDF Driver|Prototype Driver)' } |
            ForEach-Object { Remove-Item $_.PSPath; "  移除憑證 $($_.Thumbprint) ($store)" }
    }
    Remove-Item 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\EZ100PU_UMDF' -Recurse -Force -ErrorAction SilentlyContinue
    Write-Host "`n解除安裝完成。" -ForegroundColor Green
    Write-Host '讀卡機現在沒有驅動程式；要恢復使用請重新執行安裝程式。'
    Read-Host "`n按 Enter 關閉" | Out-Null
    # Last: remove our own folder (PowerShell has already read this script into memory, and
    # uninstall.cmd parsed its final line before running us).
    Set-Location $env:TEMP
    Remove-Item $installDir -Recurse -Force -ErrorAction SilentlyContinue
    exit 0
} catch {
    Write-Host "`n解除安裝失敗：$($_.Exception.Message)" -ForegroundColor Red
    Read-Host "`n按 Enter 關閉" | Out-Null
    exit 1
}
