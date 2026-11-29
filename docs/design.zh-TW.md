# iCuda 設計

狀態：草案（2026-11-19）。來源：macuda 從 M1 到 M7 的 DART panic 調查，以及從零安裝時踩到的坑。

## 前提：TinyGPU 是目前的傳輸方式，不是固定前提

現在 macOS 上能讓使用者空間碰到 PCI 裝置的，是 tinygrad 簽署過的 TinyGPU DriverKit 擴充（它的 dext 帶有 Apple 核發、
涵蓋所有 NVIDIA 與 AMD 卡的 `driverkit.transport.pci` 權限；能開它的只有帶 `userclient-access` 的 TinyGPU.app）。
iCuda 先建在它上面，把它當成一條「生命週期不可信」的通道；傳輸層一開始就設計成可以換成 iCuda 自己的 dext
（BAR 直接映射進驅動程序），見 roadmap D0。有更好的方案就換。

| TinyGPU 的現實 | 後果 |
|---|---|
| 伺服器一次只接一個用戶端，listen backlog 只有 1 | 第二個程序會搶位子；緊急清除也要先搶到連線才做得了 |
| dext 一啟動就開 bus master；`TinyGPUDriverUserClient::Stop_Impl` 收尾時只拿掉 DMA 映射，不關 bus master | session 意外結束時，卡會繼續 DMA，引發 DART 錯誤風暴，最後 panic |
| 伺服器只是一般程序 | 可能被 `pkill`、tinygrad 的 `ensure_app()` 殺掉，或自己當掉 |
| 每次重新列舉都會遺留一個 dext 實例（tinygpu_releases#2） | 同一次開機重插大約 8 次之後 panic |
| 協定只有 PROBE、MAP_BAR、MAP_SYSMEM(_FD)、CFG_READ/WRITE、RESET、MMIO_READ/WRITE、SYSMEM_READ/WRITE | 夠用：驅動需要的都在裡面 |

能做的事：成為它唯一的用戶端、自己看管它的伺服器、擋住會殺它的東西、把根治的修法提給上游
（在 `Stop_Impl` 的 `CompleteDMA` 之前先關 bus master）。

## 核心規則

**卡的 bus master 開著時，必須剛好有一個長期存在的擁有者負責它。** macuda 是用 M1–M7、SIGPIPE 防護、watchdog、
伺服器包裝、sentinel 一層一層補出這條規則的。iCuda 把它收進同一個地方：`icudad`。

## 架構

```
應用（llama.cpp 原封不動；stable-diffusion.cpp 加一個 patch 才能用 llama.cpp 的 ggml）
  └─ shim：libcudart / libcublas 相容層（靜態連結）
       └─ libicuda：使用者空間 NVIDIA 驅動（C）
            └─ socket ──► icudad ──► TinyGPU 伺服器 ──► dext ──► 卡
```

### icudad：卡的擁有者

- **它是 TinyGPU 伺服器唯一、而且一直連著的用戶端。** 其他人（tinygrad、第二個推論程序）都連不上，意外的第二個
  用戶端從架構上就不可能出現。
- **它說的是同一套 TinyGPU 協定，對驅動透明。** libicuda 只要把 socket 指向它。它看得到每一次 config 寫入
  （例如開 bus master）和每一次 DMA 映射，所以知道卡現在的狀態。
- **推論程序斷線、崩潰、被 SIGKILL，都只是它的一條連線斷了。** 它的伺服器連線還在，可以直接關 bus master、冷停，
  不必再搶位子。macuda 的 M3、M4、M7 在這裡合成一個。
- **它啟動並看管 TinyGPU 伺服器。** 伺服器是它的子程序，死掉時它立刻知道，並記錄退出狀態和 DART 快照
  （對應 macuda 的 M6）。
- **它自己由 launchd 看管。** 它死掉時，launchd 會跑一支只做一件事的程式：連上伺服器、關 bus master
  （對應 macuda 的 `tinynv-bmclear`）。
- **卡的狀態持久化成一份狀態機**：cold、warm、lost、wedged，加上這次開機的重新列舉次數。重插次數接近 tinygpu_releases#2
  的危險值時，拒絕再開卡並要求重開機。其中次數守衛已在 `tools/preflight.sh` 實作：直接數目前存活的 dext 行程
  （洩漏的實例到重開機才會消失，所以存活數就是這次開機的次數，不必持久化）；2 到 4 個印警告，5 個以上 ABORT 並要求重開機
  （門檻寫死，依據是該 issue 回報的第 8 次重新列舉就 panic）。持久化的狀態機本身仍未實作。
- **用戶端排隊**：一次服務一個用戶端，其他人在 icudad 排隊，不必再靠文件提醒「不要同時跑兩個」。
- **額外好處**：韌體和記憶體可以在不同用戶端之間保留，換模型、重跑不必每次都重新開機韌體（Blackwell 適用；Ampere 照它的冷停政策）。

**最大的風險**：代理會讓每一次 MMIO 多經過一個 socket。推論的熱路徑（doorbell）每個 token 都會走到這裡。
第 0 階段要先量出額外延遲。太慢的話，退路是把驅動搬進 icudad，用戶端改用共享記憶體送指令，但改動大得多。

### libicuda：驅動

從 macuda 的 libtinynv 搬過來（C）：開卡、GSP、MMU、指令提交。另外加上復原操作：quiesce（關 bus master、FLR、
等卡回應並確認韌體開機完成、還原 COMMAND 和 BAR）、讀暫存器、讀溫度。**執行時不依賴 Python 或 tinygrad**；
tinygrad 只留給離線測試產生參考資料。

### shim

macuda 的 libtinycudart 和 libtinycublas：讓 llama.cpp 和 stable-diffusion.cpp 直接使用 ggml-cuda 的 kernel。

### 建置與發布

- 預設出一份 multi-arch 執行檔（sm_86 加 sm_120a，執行時依卡選擇），不分 `bin` 和 `bin-<arch>`。
- 裝置碼用容器裡的 nvcc 編譯（Apple `container` 或 Docker），不需要 Linux 機器。
- 路徑一開始就可以搬移：helper、韌體、log 都相對於執行檔去找。

### 測試

- mock TinyGPU 伺服器加上故障注入：殺伺服器、SIGPIPE、慢回應、斷線、半關閉。每次 commit 都要通過。
- 錄製與重播、null device，從 macuda 搬過來。
- 上卡故障測試是一套有腳本、有紀錄的固定程序，不是每次臨時寫。

### 文件

說明只維護一份來源。CLI 的提示、README 和安裝指南如果互相矛盾，要由測試抓出來。

## 已定案的決定（2026-11-19，依 docs/audit/A-B-transport-teardown.md）

1. **崩潰時的安全處理在程序外面。** libicuda 的 signal handler 只做 async-signal-safe 的事（標記遺失、`_exit`），
   不碰 socket。用戶端斷線時由 icudad 用自己完整的連線關 bus master：先把送到一半的上游訊息送完、收齊欠的回覆
   （有時限），再讀 PCI_COMMAND、清掉 bit 2、讀回確認。這個清除是無條件的，不看追蹤到的流量
   （dext 的 `Start_Impl` 自己就會開 bus master）。
2. **每一次等待都有上限。** 用戶端這邊：逾時就標記遺失、斷線，由 icudad 收尾。icudad 對 TinyGPU 伺服器這邊：
   **逾時絕不關上游連線**（關掉正是 dext bug 的觸發條件），而是進入 wedged 狀態、拒絕新用戶端、回報；
   只有讀回 PCI_COMMAND 確認 bit 2 已清，才可以關上游。
3. **session 不跨 fork 存活。** 子程序繼承到的連線一律視為失效，結束時不執行收尾。

M3（程序內緊急清除）在卡上驗證過，它的取代者還沒有。所以**在 iCuda 第一次跑模型之前，必須先在卡上做一次故障測試**
（有 owner 在場）：跑到一半 SIGKILL 用戶端，結果是 bus master 關閉、沒有 panic。

## 不變的原則

- preflight 唯讀，而且寧可擋下也不放行（fail closed）。
- 每個說法都要有可以重跑的證據。
- 碰卡的故障測試要有人在場。
