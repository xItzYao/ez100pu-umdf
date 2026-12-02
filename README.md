# EZ100PU UMDF 驅動程式

讓 Castles **EZ100PU** 晶片讀卡機（USB `VID_0CA6&PID_0010`）在 Windows 11 開啟
**記憶體完整性（HVCI）** 時也能使用的替代驅動程式。

原廠驅動 `ezusb64.sys`（2011 年）是核心模式驅動，會被記憶體完整性擋下，裝置管理員出現
**代碼 39**。這個專案改寫成 **UMDF 2 使用者模式驅動**，架在 Windows 內建的 WinUSB 上，
沒有自己的核心模式程式碼，所以不受記憶體完整性影響。

實測可用：健保卡（健保署元件）、自然人憑證（HiCOS、聯徵中心安控元件）。

> 本專案與 Castles Technology 無關，也不是官方驅動程式。使用風險自負。

## 前置需求

- **Windows 10（1607 版以後）或 Windows 11，64 位元 x64。** ARM 處理器的電腦（例如 Snapdragon 筆電）不支援。
- **系統管理員帳號**（安裝時會跳出確認視窗）。
- **讀卡機必須是 `VID_0CA6&PID_0010`**：裝置管理員 → 讀卡機（或「其他裝置」）→ 內容 → 詳細資料 → 硬體識別碼。其他 Castles 型號不適用。
- **「智慧型應用程式控制」必須是關閉的**（Windows 安全性 → 應用程式與瀏覽器控制）。大多數電腦本來就是關閉的；如果是開著的，它會擋下自簽的驅動程式。注意：部分 Windows 版本關掉後要重設系統才能再打開。
- **公司或學校管理的電腦**可能有應用程式控制政策（WDAC / 群組原則）擋下自簽驅動，需要請 IT 協助。
- 不需要另外安裝 VC++ 執行階段或 .NET。
- 要使用的憑證軟體請另外到官方網站安裝：自然人憑證用 [HiCOS](https://moica.nat.gov.tw/rac_plugin.html)，健保卡用[健保卡元件](https://cloudicweb.nhi.gov.tw/cloudic/system/SMC/Eventesting.htm)。

## 安裝

到 [Releases](../../releases) 下載 `EZ100PU_Setup.exe`，雙擊執行（會要求系統管理員權限）。
若 `.exe` 被擋，改下載 `EZ100PU_Setup.zip`，解壓後執行 `install.cmd`。

安裝程式會：

1. 信任驅動程式的自簽憑證（只能用於程式碼簽章、不是 CA，簽完私鑰即刪除）。
2. 移除原廠 `ezusb.inf` 與本驅動的舊版本。
3. 檢查並修正智慧卡服務的登錄檔權限（見下方「已知問題」）。
4. 安裝驅動程式、啟動智慧卡服務。
5. 登記到「設定 > 應用程式」，可從那裡解除安裝。

注意事項：

- 開著 **智慧型應用程式控制** 的電腦要先關閉，否則自簽驅動會被擋。
- 從網路下載的 `.exe` 會出現 SmartScreen 警告，按「其他資訊 → 仍要執行」。
- 若 Windows Update 又裝回原廠驅動（再次出現代碼 39），重新執行安裝程式即可。
- 裝完建議重新開機，讓已開啟的程式重新連上智慧卡服務。

## 已知問題：智慧卡服務默默丟掉讀卡機

在部分電腦上，`HKLM\SOFTWARE\Microsoft\Cryptography\Calais` 只剩繼承來的唯讀權限。
智慧卡服務（SCardSvr，以 LocalService 執行）新增讀卡機時要在 `Calais\Readers` 底下建立
子機碼，失敗（`ERROR_ACCESS_DENIED`）就會把讀卡機丟掉，而且不寫任何事件記錄；
應用程式只會看到 `SCARD_E_NO_SERVICE`「智慧卡服務未執行」。重新啟動服務無效。

安裝程式會在需要時給 `NT SERVICE\SCardSvr` 該機碼的完整控制權（原權限先備份）。
單獨修正可用 `driver/fix_calais_acl.ps1`（`-Revert` 還原）。

## 專案結構

| 路徑 | 內容 |
|---|---|
| `PROTOCOL.md` | 讀卡機 USB 協定說明（由原廠驅動行為整理） |
| `driver/core/` | 協定層：CCID 類指令、ATR 解析、T=0 / T=1 |
| `driver/umdf/` | UMDF 2 驅動程式（`driver.cpp`）與 INF |
| `driver/tool/` | `eztool.exe`：透過 WinUSB 直接測試讀卡機 |
| `driver/installer/` | 安裝 / 解除安裝腳本 |
| `driver/pcsc_test.py` | 透過 WinSCard 測試（只送 SELECT，不讀個人資料） |
| `driver/dbg_scard.py`、`trace_scard.ps1`、`rm_sim.py` | 診斷智慧卡服務問題用的工具 |
| `prototype/` | 早期 WinUSB 原型（Python） |
| `analysis/` | 分析原廠驅動用的腳本 |

## 自行建置

需求：

- Visual Studio 2022（或 Build Tools），含 **MSVC x64** 與 **Windows 10/11 SDK**（提供 `signtool`、`makecat`）。
- 微軟 WDK NuGet 套件 [`Microsoft.Windows.WDK.x64` 10.0.26100.6584](https://www.nuget.org/packages/Microsoft.Windows.WDK.x64/10.0.26100.6584)：
  下載 `.nupkg`，當成 zip 解壓到 `tools/wdk`（應有 `tools/wdk/c/Include/wdf/umdf/2.15`）。

```powershell
cd driver
.\build.ps1           # 建置並以新的自簽憑證簽章，輸出 out\package、out\ez100pu.cer
.\make_installer.ps1  # 打包成 out\EZ100PU_Setup.exe 與 .zip
```

每次建置都會產生新的自簽憑證，簽完立即刪除私鑰。

## 除錯記錄

建立資料夾 `C:\ProgramData\ez100pu` 後，驅動程式會把 IOCTL 紀錄寫到其中的 `driver.log`
（只記錄指令代碼與長度，不記錄卡片資料）；刪除資料夾即停止記錄。
