# EZ100PU (VID 0CA6 / PID 0010) USB 協定筆記

來源：反組譯 Castles 官方驅動 `ezusb64.sys` 3.21（2011，Microsoft Update Catalog 版本，
SHA-256 `72F33D9D…E70F071`），以及直接從 Hub 讀取的 USB 描述元。
函式位址（`sub_xxxxx`）對應 `analysis/ezusb64.asm`。

## 1. 硬體描述元（實機讀取）

```
Device: USB 1.10, class 00/00/00, EP0 8 bytes, bcdDevice 0x0010, 1 configuration
Interface #0: 3 endpoints, class 00/00/00 (無 CCID class descriptor)
  EP 0x01  OUT  bulk       64 bytes   → 指令
  EP 0x82  IN   bulk       64 bytes   → 回應
  EP 0x83  IN   interrupt   8 bytes   → 卡片插拔通知 (interval 1ms)
```

Interface class 是 0x00 而不是 0x0B，所以 Windows 內建 `usbccid.sys` 不會綁定。

## 2. 驅動的三種模式（`sub_069fc`，存在 `devext+0x8b2`）

| 判斷條件 | 模式 | 協定 |
|---|---|---|
| 3 個端點、第一個是 interrupt | 1 | 舊式：USB 轉 UART，baud 19200，原始 ISO7816 位元組流 |
| 3 個端點、第一個是 bulk | **3** | **類 CCID（本機屬於這個）** |
| 4 個端點 | 2 | 類 CCID（端點順序不同） |

模式 3 的端點對應：pipe0 (0x01) = bulk OUT、pipe1 (0x82) = bulk IN、pipe2 (0x83) = interrupt。

## 3. 封包格式（`sub_02ee4` 組裝、`sub_0474c` 收送）

與 USB CCID 1.1 的 10-byte 標頭相同，**唯一差異：dwLength 是大端序**。

```
off  0     1..4            5      6      7          8      9      10..
     bType dwLength(BE!)   bSlot  bSeq   param1     0      0      data
```

- `bSlot` 恆為 0。
- `bSeq`：全域計數器，每送一個指令 +1；收回應時以 `bSeq == 上一個送出的 seq` 尋找封包開頭。
- 回應同樣是 10-byte 標頭，`dwLength` 也是大端序：
  - byte 7 = `bStatus`：bit 0-1 `bmICCStatus`（0 = 有卡已上電、1 = 有卡未上電、2 = 無卡），
    bit 6-7 `bmCommandStatus`（0 = 成功、1 = 失敗、**2 = 要求延長等待 → 繼續讀**）。
  - byte 8 = `bError`：`0xFE` = 卡片無回應 (ICC mute)、`0xBE` = 廠商自訂錯誤（驅動視為 device not ready）。
- 一次 bulk IN 最多讀 0x200 bytes，累積到 `10 + dwLength` 為止。
- 逾時（`sub_044d0` 的 bulk IN 等待）：一般 15 秒；卡片傳輸中依狀態為 30 秒、60 秒，
  或依卡片 BWT × WTX 倍數計算（最少 60 秒）。`sub_0474c` 的第二個參數實際上沒有用到。

## 4. 指令表

| bType | 標準 CCID 名稱 | 用途 / 參數 | 驅動位置 |
|---|---|---|---|
| `0x62` | PC_to_RDR_IccPowerOn | 上電，回應 `0x80` DataBlock；**data[0] 是多出來的 1 byte（實測為 `00`），ATR 從 data[1] 開始** | `sub_031f0`、`sub_02f84` |
| `0x63` | PC_to_RDR_IccPowerOff | 下電（初始化與重置時先送） | `sub_031f0`、`sub_03ff0` |
| `0x6F` | PC_to_RDR_XfrBlock | 傳 TPDU；param1 = bBWI（T=1 WTX 時帶倍數） | `sub_03a08` |
| `0x61` | PC_to_RDR_SetParameters | param1 = bProtocolNum（0 = T=0、1 = T=1），資料 7 bytes | `sub_035bc` |
| `0x6B` | PC_to_RDR_Escape | 廠商擴充 | `sub_03cd4` |
| `0x60` | （廠商）GetReaderInfo | 回應 type `0x60`；data[0..15] 為韌體字串，data[12..15] 為 ASCII 版本號 | `sub_03ff0` |
| `0x57` | （廠商）T=0 短指令 | 韌體版本 ≥ 0x90 且 APDU 只有 4 bytes（case 1）時取代 0x6F | `sub_03a08` |
| `0x59` | （廠商）重置通訊參數 | PPS 失敗後送出，再以 Fi/Di = 1/1 重試 | `sub_035bc`、`sub_031f0` |
| `0x51` | （廠商） | 1 byte 資料 `0x0E`；韌體 > 0x40 且 Fi 不是 1/9 時送 | `sub_035bc` |
| `0x56`、`0x58` | （廠商） | 記憶卡（SLE44xx）相關，自然人憑證/健保卡用不到 | `sub_03cd4` |

PPS 不是獨立指令：用 `0x6F` 送 `FF PPS0 PPS1 PCK`（`sub_03444`），回應必須完全相同。

## 5. 卡片插拔通知（interrupt EP 0x83，`sub_00388` / `sub_004e0`）

標準 CCID `RDR_to_PC_NotifySlotChange`：封包內找 `0x50`，下一個 byte 的 bit 0 = 有卡、bit 1 = 狀態有變化。
驅動一次送出 0x20 bytes 的 IN 請求，持續輪詢。

## 6. 讀卡機屬於 TPDU 層級

舊驅動用 smclib 的 `SmartcardT0Request` / `SmartcardT1Request` 把 APDU 轉成 T=0/T=1 區塊，
讀卡機只負責轉送位元組。**UMDF 無法使用 smclib（僅限核心模式）**，
所以新驅動必須自己實作：

- ATR 解析（TA1 → Fi/Di、TC1 → guard time、T=1 的 IFSC/BWI/CWI、TS 反向慣例）
- PPS 與 `0x61` SetParameters
- T=0：procedure byte、`61 xx`（GET RESPONSE）、`6C xx`（重送 Le）
- T=1：I/R/S 區塊、序號、LRC、WTX、IFS 協商、鏈結 (chaining)

## 6a. 實測紀錄（2026-12-02，WinUSB 原型 `prototype/ez100pu.py`）

- 韌體 `CAS-EMV101U-0097`（版本 0x0097）。`0x60` 回應長度 `00 00 00 10`，確認大端序。
- 健保卡 ATR：`3B FF 18 00 FF 81 31 FE 45 … 26`，只支援 T=1，IFSC 254、BWI 4、CWI 5、LRC。
- `0x61` SetParameters（T=1，`11 00 FF 45 00 00 00`）：回應 `0x82`，byte 9 = bProtocolNum。
- T=1 I-block 由主機自己組（含 LRC），讀卡機原樣轉送；SELECT 健保卡 AID 回 `90 00`。
- 尚未驗證：T=0 卡片、PPS、WTX、鏈結、interrupt 插拔通知。

## 7. 啟動流程（模式 3）

1. SELECT_CONFIGURATION，取得三個 pipe。
2. 開始輪詢 interrupt EP。
3. 送 `0x60` 讀韌體資訊與版本；`bStatus & 3` 決定初始卡片狀態。
4. 送 `0x63` 下電。
5. 讀卡機名稱：韌體字串第一個 `-` 前的部分；若是 `EMV101U` 改報為 `EZ100PU`。
