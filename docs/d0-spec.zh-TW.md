# D0：離線 DriverKit 規格與證據

**未上卡、未載入、不可部署。** 這是 unsigned 原型與待驗證規格；主機測試不證明 DriverKit 生命週期或硬體安全。macuda 的 TinyGPU dext 原始碼不在本機，因此下文對 dext 內部的描述是當時研究文件的二手證據，並非這次檢查過已安裝二進位。

## TinyGPU 已知行為

以下 `macuda/` 為 `/Users/suzuke/Documents/Hack/macuda/`。每項證據分開標示：

- 伺服器以名稱 `tinygpu` 找 service，對每個 socket session 呼叫 `IOServiceOpen(type=0)`；正常斷線取消 BAR／共享記憶體映射後 `IOServiceClose`（`macuda/tinygrad-stable/extra/usbgpu/tbgpu/installer/Shared/server.c:96`, `:171`, `:255`）。服務端逐一處理連線，後續連線可能在 backlog 等待（同檔 `:267`）。服務終止通知讓程序立即退出（同檔 `:92`）。
- BAR mapping 由 `IOConnectMapMemory64` 快取至伺服器程序（同檔 `:121`）；研究文件稱 dext 用 `CopyClientMemoryForType` → `MapBar` → `_CopyDeviceMemoryWithIndex`（`macuda/docs/driver/architecture.md:14`, `:44`）。客戶端的 BAR 操作再經 socket；不是映射到客戶端程序（同文件 `:49`）。
- `MAP_SYSMEM_FD` 建立並映射 POSIX shm，大小向上對齊 4 KiB、至少 16 KiB，selector 3 回傳的 IOVA 資料複製到 shm 首部，fd 以 `SCM_RIGHTS` 傳出（`server.c:69`, `:129`, `:209`）。研究文件記載 dext 為每個 session 準備 DMA，限制最多 32 segments（`macuda/docs/driver/architecture.md:45`）；這次沒有 dext 原始碼可獨立核對。
- 研究文件記載 Start 開 PCI session 並設 bus master；user-client `Stop_Impl` 完成所有 DMA，未先清除 bus master（`macuda/docs/driver/architecture.md:17`, `:63`, `:129`; `docs/design.zh-TW.md:15`）。因此在仍有裝置 DMA 的情況解除映射可能造成 DART fault；先清 master 並驗證是修正方向（`docs/design.zh-TW.md:20`）。因果和硬體時序仍須實卡驗證。
- 專案文件記載每次重列舉遺留一個 dext instance，並指向 tinygpu_releases#2，約 8 次重插後可能 panic（`docs/design.zh-TW.md:17`）。本次未檢查 issue 原文、未重現，也不能確定本原型不會有相同問題。

## iCuda D0 介面與狀態

- 配對限 NVIDIA vendor `0x10de`，GA106 device `0x2503`、`0x2504`、`0x2544`（`docs/first-model.zh-TW.md:76`; `dext/Info.plist`）；本機已知卡是 `0x2544`（`docs/phase0-results.md:182`）。不包含 GA104 `0x2487`。Info.plist 的配對與實際註冊尚未實測。
- Start 獨占開啟 PCI provider，讀 PCI_COMMAND；讀值 `0xffff`、memory decode 關閉或 bus master bit 已設時拒絕。D0 沒有啟用 master、沒有 DMA mapping 或任何 GPU 寫入。Stop 為確認安全會寫 PCI_COMMAND 清 bit 2 並讀回，因此「唯讀」指不寫 GPU BAR、不啟動 DMA，並非 PCI config 完全不寫。不能保證 PCI provider 的 Open/Close 沒有平台副作用；需實測。
- 只接受 type 0 的單一 client。core 在 lock 下先保留 slot；開啟、關閉、拔除與 method 在同一 lock 下處理。關閉時先禁止新請求，再清除 master 並讀回；失敗保持 STOPPING，拒絕新 client。完成失敗保持 FAILED，禁止不具逐 mapping 記帳的重試。終止旗標不可復原。每個 session 有不可重複 generation；舊 client 的遲到 method／Stop 不得作用於新 session（`dext/core.c`、`dext/ICudaDriver.cpp`）。終止時即使讀回失敗也必須回報無法驗證，絕不聲稱安全；實際硬拔除的框架行為尚未測試。
- D0a selector 0：無輸入、恰一個 scalar 輸出、無結構／async；讀 BAR0 的 `PMC_BOOT_0` offset 0、4 bytes，`0xffffffff` 視為無回應。其他 selector 拒絕。memory type 0 傳回 BAR0 descriptor，以 `kIOUserClientMemoryReadOnly` 限制映射；其他 type 拒絕。範圍檢查使用減法避免溢位。映射整個 BAR 只是探索用途；即使唯讀，任意暫存器讀取也可能有副作用，probe 不解參考該映射。
- D0b 的停止順序在 core 由可注入 callback 表達：清 master **且讀回驗證成功** → completion；失敗禁止 completion。此版 completion 是 no-op，**沒有 `IODMACommand` 也沒有真正 `CompleteDMA`**；未來增加 DMA 前必須實作每一 mapping 的所有權、部分完成記帳、失敗／拔除策略及測試，不能直接把 no-op 換成迴圈就當作安全。core 的模擬測試不驗證 PCI 寫入、競態、DART 或硬體行為。
- user client 可能仍有 BAR 映射；driver lock 無法攔截程序直接讀該映射，拔除、關閉後撤銷及並行讀取能否安全由 OS 保證，尚待驗證。測試不建立硬體安全保證。

## Entitlements 與部署前提（未驗證）

- dext：`com.apple.developer.driverkit` 與 `com.apple.developer.driverkit.transport.pci`；正式簽署與散布需要 Apple 授權及相應 provisioning。`dext/ICudaD0.entitlements` 的 PCI array 格式／範圍是**推論，尚未取得 Apple 確認**，不可視為有效權限。
- probe：`com.apple.developer.driverkit.userclient-access` 列出 dext bundle ID（比照 `macuda/docs/driver/architecture.md:23`）；需要對應簽署／profile。裝有 dext 的宿主 app 還需 system-extension 安裝 entitlement `com.apple.developer.system-extension.install`、有效簽署與 Apple 所需核准；本版沒有宿主 app 或提交程式。
- 本機開發的兩條路（2026-11-25 查證，`docs/roadmap.md` 的 D0 列）：
  - **development entitlement**：Apple DTS（Kevin Elliott，2025-10）在 https://developer.apple.com/forums/thread/795835 表示已有 development-only 的 PCI DriverKit entitlement，portal 上名為 "DriverKit PCI (development)"；其 `IOPCIPrimaryMatch` 為 `0xFFFFFFFF&0x00000000`（任何 vid/pid），刻意不匹配內建硬體。Apple 沒有明說用它就不必關 SIP，只在 2025-08 把它稱為比關閉 SIP 更「elegant」的流程；Apple 文件說關閉 SIP 會略過 notarization 檢查，所以 SIP 開著時 development 簽署的 dext 能否載入，未查證。需要哪種 Apple 帳號（Program 會員或免費帳號）、portal 上是否人人可見，也未查證。另有 "DriverKit Allow Any UserClient (development)"（https://developer.apple.com/forums/thread/806493）。
  - **沒有 profile**：同一討論串（2025-08）Apple 說可以「disabling SIP (and possibly AMFI)」；Apple 文件（debugging-and-testing-system-extensions）只寫關閉 SIP。`csrutil enable --without debug`、`csrutil allow-research-guests enable` 能否代替，沒有 Apple 來源。
  - 兩條都是 owner 的決定。`allow-any-userclient-access` 是開發用寬鬆選項，非本版要求；本版不宣稱它可替代正式授權。
- 本次只做 unsigned 編譯；沒有更動 SIP、開發者模式、簽署身分、憑證、profile、系統擴充或安裝位置。
