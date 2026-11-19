# 上卡故障測試：SIGKILL 用戶端（roadmap 1a 第 3 步）

給在場的 owner 看的一頁說明。指令由 main session 執行，owner 在旁邊看卡和螢幕。

## 這次要證明什麼

GPU 用戶端在卡正在 DMA 時被 SIGKILL，icudad 用自己還連著的伺服器連線把 bus master 關掉並讀回確認，Mac 不會 panic。
這件事目前只在 mock 上驗證過。為了讓結果只能歸功於 icudad，macuda 自己的三道保險都只對用戶端這一個指令關閉：
`TINYNV_EMERGENCY_BM=0`、`TINYNV_WATCHDOG=0`、`TINYNV_BMCLEAR_HELPER` 指向不存在的路徑。

## 會發生什麼，要多久

正常大約 1 到 2 分鐘：

1. 跑 macuda 的 preflight，確認伺服器的 socket 只有伺服器自己拿著、沒有其他 GPU 程式在跑，並記下 TinyGPU 的 pid。
2. 啟動 `icudad --card`，先用 robench 透過 icudad 讀一次 PCI_COMMAND（只讀），icudad 會順便在卡上做一次清除，這時還沒有任何 DMA 映射。
3. 透過 icudad 跑 macuda 的 `llama-simple-null`（qwen2.5-0.5b，`-ngl 99 -n 8000`）：載入模型、開韌體、開始生成文字。
4. 生成開始後 1 到 4 秒，對用戶端送 SIGKILL。
5. icudad 收尾：先收完欠的回覆，再讀 PCI_COMMAND、寫回 bit 2 清掉的值、讀回確認。正常不到一秒。
6. 對 icudad 送 SIGTERM，它會再清一次後退出。接著用 robench 直接向伺服器讀 PCI_COMMAND，再跑一次 preflight，
   並看整段期間 kernel 有沒有 DART 錯誤。

每一步都有時限，最壞情況大約 7 分鐘後一定會停下來並印出結果。

## 過程中看什麼

- **螢幕和滑鼠**：凍結或游標不動是最重要的警訊，DART 錯誤風暴會先讓畫面卡住。
- **外接盒的風扇**：SIGKILL 之後韌體還在跑，但 bus master 已經關掉，風扇可能變大聲甚至全速。這本身不危險，
  只要畫面正常就繼續等腳本跑完。
- **終端機**：腳本會印出每一步的時間。看到 `STOPPED` 或 `==== OPERATOR STEPS` 就照下一節處理。

## 出事時

**畫面凍結或 Mac 自己重開機（panic）**：先等 1 到 2 分鐘，panic 通常會自動重開機。完全沒反應時才長按電源鍵強制關機。
凍結時拔外接盒的線會怎樣沒有測過，所以先不要拔。重開機後：

1. 腳本在每個關鍵步驟後都會 `sync`，log 留在 `logs/card-fault-<時間>/`，先把這個資料夾保留下來。
2. 收證據：
   - `log show --style syslog --start "<測試日期> <開始時間>" --predicate 'eventMessage CONTAINS "DART" OR eventMessage CONTAINS "apciec"' > kern.txt`
   - `ls -t /Library/Logs/DiagnosticReports/ | grep -i panic | head -3`，把最新一份 panic 報告複製進同一個資料夾
   - `ioreg -l -w0 | grep -o '"pci-dart-error-data" = <[0-9a-f]*>'`（重開機後多半已經沒有了）
3. 在 macuda 跑 `sh tools/preflight.sh`。重開機後它會說「a new dext instance」並 ABORT，這是正常的提醒。
   確認卡和外接盒狀態正常後，才執行 `sh tools/dart-stale.sh --clear`，然後再跑一次 preflight。
   只有 preflight 自己要求時才用 `--clear`。

**腳本印出 OPERATOR STEPS**（icudad WEDGED、某一步逾時，或腳本被中斷）：照它印的步驟做，那些步驟取自
`icudad/icudad.c` 開頭的說明。重點有三個：

- **不要關掉 icudad，也不要動 TinyGPU 伺服器。** icudad 抓著伺服器的 session，dext 就不會在卡可能還在 DMA 時拆掉映射。
- icudad 會自己重試。伺服器恢復回應時它會清掉 bus master 並記一行 `WEDGED -> recovered`。
- 如果一直不恢復，請在看得到卡的情況下二選一：重開機（最安全）；或 `kill -KILL <icudad pid>` 後馬上跑腳本印出的
  `tinynv-bmclear --sock ... --no-start --timeout 8`。後者在兩個動作之間有一段空窗，這個風險要自己接受。

## 指令

在 iCuda 的 `feat/card-fault-test` worktree 裡執行：

```sh
make
test/card/kill-client.sh --dry-run          # 先看完整計畫，這一步什麼都不會執行
ICUDAD_REAL_CARD_OK=1 ICUDAD_REAL_READONLY_OK=1 test/card/kill-client.sh --owner-present
```

這兩個環境變數是人的同意，腳本自己不會設定。前者只交給 icudad，後者只交給最後直接讀卡的 robench。
用戶端和 preflight 兩個都拿不到。

## 怎麼讀結果

最後的 `==== result ====` 區塊之後有一行 `VERDICT`：

- **PASS**：icudad 清除並讀回成功，直接讀卡 bit 2 已經清掉，preflight OK，kernel 沒有 DART 錯誤，TinyGPU 的 pid 沒變，
  也沒有第三個用戶端或 `tinynv-bmclear` 插手。**要算通過閘門，下面兩行也必須都是 yes：**
  - `kill reached a live client: yes`：SIGKILL 確實打在還活著的用戶端上；
  - `bus master on at the kill (icudad read): yes (0x.... -> 0x....)`：icudad 清除前讀到 bus master 是開著的。
  如果其中一行是 no，代表這次沒有真正在 DMA 進行中測到，要重跑。
- **INCONCLUSIVE**（exit 2）：用戶端在觸發前就自己結束了，腳本沒有送 SIGKILL。先看 `client.err` 了解原因再決定要不要重跑。
- **FAIL**（exit 1）：括號裡會寫出哪一項不符合。如果同時印出 OPERATOR STEPS，先照上一節處理，再來看原因。

`icudad.log`、`client.err`、`kern-stream.log`、`kern-show.log`、`after-read.txt`、`run.log` 都在同一個 `logs/card-fault-<時間>/` 資料夾。
kernel 的 DART 錯誤只算 `kernel[0]` 的行，取 `log stream` 和事後 `log show` 兩者中較多的那個數字。

## 測試之後

卡會停在「韌體還在跑、bus master 關閉」的狀態。照 macuda 平常的流程讓卡回到冷狀態：
`sh tools/nv_quiesce.sh` 需要 `env.sh` 的 tinygrad-stable；或者下一次 macuda 開卡時，它也會自己 reset。
接著跑一次 `sh tools/nv_shim_step.sh A opverify`，確認卡還能正常工作。這些都是另外的步驟，由 main session 和 owner 決定。
