# 上卡故障測試（roadmap 1a 第 3 步）

給在場的 owner 看的一頁說明。指令由 main session 執行，owner 在旁邊看卡和螢幕。分兩階段，第一階段 PASS 才跑第二階段。

## 兩個階段

**第一階段 `--no-kill`：** macuda 第一次在實機上透過 icudad 完整開卡並生成文字（phase 0 上卡時只做過讀取）。
macuda 自己的保險全部開著，用戶端跑完後自己正常結束，接著 icudad 清掉 bus master 並讀回確認。
這一階段也會量第二階段要用的 socket 配對，結果寫在 `pairing for stage 2 would hold:` 這一行。

**第二階段（kill）：** 用戶端在卡正在 DMA 時被 SIGKILL，icudad 用自己還連著的伺服器連線關掉 bus master 並讀回確認，
Mac 不會 panic。為了讓結果只能歸功於 icudad，macuda 的三道保險只對用戶端這一個指令關閉：`TINYNV_EMERGENCY_BM=0`、
`TINYNV_WATCHDOG=0`、`TINYNV_BMCLEAR_HELPER` 指向不存在的路徑。

兩個階段的用戶端都會帶 `TINYGPU_APP=/nonexistent/...`。這不會關掉任何保險。macuda 的看門狗把 icudad 當成伺服器，
如果 icudad 在用戶端還活著時消失，看門狗的 `tinynv-bmclear` 會在 icudad 的 socket 上啟動 TinyGPU.app，
變成真伺服器之外的第二個伺服器。這個變數讓它啟動不了。macuda 自己的測試也是這樣設定的。

## 指令（在 iCuda 的 worktree 根目錄）

預設模型是釘住的 Qwen2.5-0.5B-Instruct q8_0（apache-2.0）。第一次真正執行若 `models/` 裡沒有它，腳本會在碰卡或 detach 前以前景下載並驗證；`KC_MODEL` 只用來覆寫成另一個既有檔案，不會下載到該路徑。

```sh
bash toolchain/fetch-model.sh --verify || true   # 可先看是否已經存在；真正執行會自動下載
make
test/card/kill-client.sh --dry-run          # 兩階段的完整計畫和啟動方式，這一步什麼都不會執行
ICUDAD_REAL_CARD_OK=1 ICUDAD_REAL_READONLY_OK=1 test/card/kill-client.sh --owner-present --no-kill   # 第一階段
ICUDAD_REAL_CARD_OK=1 ICUDAD_REAL_READONLY_OK=1 test/card/kill-client.sh --owner-present             # 第二階段
```

這兩個環境變數代表人的同意，腳本自己不會設定。前者只交給 icudad，後者只交給最後直接讀卡的 robench，用戶端和 preflight
兩個都拿不到。真 socket 的實際執行不接受 `MACUDA`、`ICUDA_BUILD` 指到預設以外的地方、任何 `KC_` 測試開關，也不接受 `--foreground`。`--dry-run` 只印計畫，可以顯示不同的 `MACUDA`。

**啟動方式：腳本會自己脫離。** 檢查通過後，它用 double fork 加 setsid 在獨立的 session 裡重新啟動自己。SIGHUP 忽略，
stdin 是 `/dev/null`，輸出全部寫進 `<run dir>/run.log`。然後印出 run 目錄、`run.pid` 和一行 watch 指令，立刻返回。
啟動它的 shell、process group 或工具逾時都碰不到正在跑的測試。不論結果如何（PASS、FAIL、INCONCLUSIVE、STOPPED），
結束時都會寫 `<run dir>/DONE`，內容是 exit 狀態和 VERDICT 那一行。

main session 只做兩件事：用 `tail -f <run dir>/run.log` 看進度，並把腳本印出的 watch 指令放到背景執行
（它會跑超過工具的 600 秒上限）。watch 會等到 DONE 出現，或執行中的 pid 消失（這時印出 `THE RUN DIED WITHOUT DONE`），
然後印出 DONE 和 run.log 的結尾。**不要去 kill 這個 run。** 真的需要停下腳本時，用 `kill -TERM $(cat <run dir>/run.pid)`：
腳本什麼都不會送出，icudad 和用戶端原地保留，它會印出 OPERATOR STEPS 再退出。

watch 印出 `NO RUN PID` 時，代表脫離後的 run 在 120 秒內沒有寫出 `run.pid`。先 `pgrep -fl kill-client.sh` 和看 run.log，
確定它沒有在跑之前，不要再啟動一次。

**watch 印出 `THE RUN DIED WITHOUT DONE`**：腳本本身死了（例如被 SIGKILL），沒有人在收尾，icudad 和用戶端可能還在。
在 worktree 根目錄依序做：

1. 從 run.log 找出 pid：`grep -E "icudad pid|client pid|kernel log reader pid" <run dir>/run.log`。
   用 `ps -p <pid>` 看各自還在不在。kernel log reader 還在的話，`kill <它的 pid>`。
2. **icudad 已經不在**：卡可能還在 bus master，立刻跑一次性清除，然後跳到第 5 步：
   `ICUDA_BMCLEAR_REAL_OK=1 ./build/icuda-bmclear --real`
   （run.log 的 OPERATOR STEPS 印出當次的確切路徑。exit 0 代表 bus master 已關並讀回確認。）
3. 用戶端還在：讓它跑完（第一階段），或 `kill -KILL <client pid>`（第二階段）。接著在 `<run dir>/icudad.log`
   等到 `teardown of client 2 done`。
4. `kill -TERM <icudad pid>`，然後看 `<run dir>/icudad.log`：
   - 出現 `SIGTERM: bus master off and read back; closing the upstream and exiting 0` 是驗證過的清除，icudad 會退出；
   - 出現 `WEDGED` 就不要再動它，照「出事時」裡 icudad 還活著的那一段處理。
5. icudad 退出後（或第 2 步之後），直接向伺服器讀一次：
   `env -u ICUDAD_REAL_CARD_OK ICUDAD_REAL_READONLY_OK=1 perl -e '$SIG{INT} = $SIG{TERM} = $SIG{HUP} = "IGNORE"; exec { $ARGV[0] } @ARGV' build/robench "${TMPDIR%/}/tinygpu.sock" 1 1`
   exit 0 而且 `pci_command_before` 的 bit 2 是 0 才算清掉。exit 3 代表 bus master 還開著，立刻跑第 2 步的一次性清除，再讀一次。
6. 跑 iCuda 的 `sh tools/preflight.sh`，保留整個 run 目錄。


## 會發生什麼，要多久

1. 跑 iCuda 的 preflight。確認伺服器的 socket 只有伺服器自己拿著、沒有其他 GPU 程式，並記下 TinyGPU 的 pid。
2. 啟動 `icudad --card`。先用 robench 透過 icudad 讀一次 PCI_COMMAND（只讀），icudad 會順便清一次，這時還沒有任何映射。
3. 透過 icudad 跑 iCuda 自己建置的 `llama-simple`（qwen2.5-0.5b，`-ngl 99`）。第一階段生成 128 個 token 後自己結束；
   第二階段生成 8000 個，開始生成後 1 到 4 秒送 SIGKILL。送之前用 `lsof -a -U -p` 確認三件事：
   用戶端唯一的 unix socket 接在 icudad 的 listen socket 上；用戶端沒有任何 socket 碰到伺服器；
   伺服器只有自己的 listen socket 加上一條連線，而且那條連線接的是 icudad。任何一項不成立就停下來，不送 kill。
   接到「共用接收端」的 socket 不算在內，例如系統 log 的 `/var/run/syslog`：它的另一端同時是許多 socket 的對端，
   只有 datagram 接收端會這樣，而伺服器的 socket 是 stream。這種 socket 會在 run.log 裡列出來。
4. icudad 收尾：先收完欠的回覆，再讀 PCI_COMMAND、寫回 bit 2 清掉的值、讀回確認。正常不到一秒。
5. 對 icudad 送 SIGTERM，它會再清一次再退出。接著用 robench 直接向伺服器讀 PCI_COMMAND（這段期間 INT、TERM、HUP
   都被忽略，不會讀到一半被打斷），再跑一次 preflight，並看整段期間 kernel 有沒有 DART 錯誤。

正常情況每個階段大約 1 到 2 分鐘。每一步都有時限，最壞情況下，第二階段約 10 分鐘、第一階段約 15 分鐘
（多了用戶端最長 300 秒和看門狗那一輪），之後一定會停下並寫出 DONE。最後的 `log show` 不在時限內：mock 排練中
（只涵蓋幾秒）不到 1 秒，跨幾分鐘的區間沒有量過。

## 過程中看什麼

- **螢幕和滑鼠**：凍結或游標不動是最重要的警訊，DART 錯誤風暴會先讓畫面卡住。
- **外接盒的風扇**：第二階段 SIGKILL 之後韌體還在跑，但 bus master 已經關掉，風扇可能變大聲甚至全速。這本身不危險，
  只要畫面正常就等腳本跑完。2026-11-23 實測風扇持續全速，直到下一個 client 開卡、reset 並正常卸載 GSP-RM。
  cold helper 現在預設啟用（`launchd/install.sh --no-cold-helper` 可關閉），離線測試使用 reset 與 WPR2 讀回；reset 單獨能否讓實卡風扇降速、回冷耗時仍需 owner 在場驗證。
- **run.log**：每一步都有時間戳。看到 `STOPPED`、`==== OPERATOR STEPS` 或 `!!!!!` 就照下一節處理。

## 出事時

**畫面凍結或 Mac 自己重開機（panic）**：先等 1 到 2 分鐘，panic 通常會自動重開機。完全沒反應時才長按電源鍵強制關機。
凍結時拔外接盒的線會怎樣沒有測過，先不要拔。重開機後：保留 `logs/card-fault-<時間>/`（腳本在每個關鍵步驟後都會 `sync`）。
收集 `log show --style syslog --start "<日期> <開始時間>" --predicate 'eventMessage CONTAINS "DART" OR eventMessage CONTAINS "apciec"'`、
`/Library/Logs/DiagnosticReports/` 裡最新的 panic 報告，以及 `ioreg -l -w0 | grep -o '"pci-dart-error-data" = <[0-9a-f]*>'`。
然後在 iCuda worktree 跑 `sh tools/preflight.sh`。重開機後它會說「a new dext instance」並 ABORT，這是正常的提醒。
只有 preflight 自己要求時才跑 `sh tools/dart-stale.sh --clear`，然後再跑一次 preflight。

**OPERATOR STEPS，icudad 還活著**（WEDGED、某一步逾時、kill 前的檢查沒過，或腳本被中斷）：照它印的步驟做。
**不要關 icudad，也不要動 TinyGPU 伺服器。** icudad 抓著伺服器的 session，dext 就不會在卡可能還在 DMA 時拆掉映射。
伺服器恢復回應時，icudad 會自己清掉 bus master 並記一行 `WEDGED -> recovered`。一直不恢復的話，在看得到卡的情況下二選一：
重開機（最安全）；或 `kill -KILL <icudad pid>` 後馬上跑印出的 `icuda-bmclear` 指令。後者在兩個動作之間有一段空窗，風險要自己接受。

**OPERATOR STEPS 說 `icudad (pid N) is GONE`**：icudad 已經不在，沒有人擋在卡和 dext 的拆除之間。**立刻**跑它印出的一次性清除：

```sh
ICUDA_BMCLEAR_REAL_OK=1 ./build/icuda-bmclear --real
```

exit 0 代表 bus master 已關閉。接著跑 preflight，再看 `icudad.log` 找出它為什麼消失。這時用戶端是因為 icudad 不在才結束的，
不是自己結束。

**`!!!!! BUS MASTER IS ON after icudad exited`**：icudad 已經退出，直接讀卡卻看到 bus master 還開著。同樣**立刻**跑那一行一次性清除，
然後再跑 preflight。

## 怎麼讀結果

`==== result ====` 區塊之後有一行 `VERDICT`，DONE 檔裡也有同一行：

- **PASS（exit 0）**：icudad 對這個用戶端做了驗證過的清除；SIGTERM 時又清一次並以 0 退出；直接讀卡 bit 2 已清；preflight OK；
  kernel 沒有 DART 錯誤行；TinyGPU 的 pid 沒變；沒有殘留的 `tinynv-bmclear`。
  第一階段另外要求用戶端 exit 0，而且它透過 icudad 寫過 bus master on（真的用到了卡）。
  第二階段另外要求 `kill -KILL` 成功、用戶端 exit 137（死於 SIGKILL）、icudad 清除前讀到 bus master 是開著的。
- **第一階段 PASS 之後，看 `pairing for stage 2 would hold:`。** 是 `yes` 才跑第二階段。如果是 `NO: ...`，
  第二階段一定會在 kill 前停下，先把那一行回報再決定。如果是 `unchecked`（輸出還沒到觸發量就結束）或 `not known`
  （檢查途中用戶端結束），代表沒量到，重跑第一階段，可以把 `KC_TOKENS` 調高讓它跑久一點。
- **INCONCLUSIVE（exit 2）：重跑。** 這次沒有真正測到：用戶端在 kill 前自己結束、沒有死於 SIGKILL、kill 時 bus master 是關的，
  或第一階段的用戶端沒開過 bus master。icudad 照樣清除，卡是安全的，括號裡寫了原因。
- **FAIL（exit 1）**：括號裡寫出哪一項不符合。如果同時印出 OPERATOR STEPS，先照上一節處理，再看原因。

`icudad.log`、`client.err`、`kern-stream.log`、`kern-show.log`、`after-read.txt`、`run.log`、`DONE` 都在同一個
`logs/card-fault-<時間>[-nokill]/` 資料夾。kernel 的 DART 錯誤只算 `kernel[0]` 的行，取 `log stream` 和事後 `log show`
兩者中較多的那個數字。

## 測試之後

卡會停在「韌體還在跑、bus master 關閉」的狀態。用 iCuda 的 `ICUDA_BMCLEAR_REAL_OK=1 ./build/icuda-bmclear --real`
再次確認 bus master 關閉，接著跑 `sh tools/preflight.sh`；若需要冷重設，交由 resident service 的 cold helper（必須是 owner 已驗證並啟用的設定），
確認卡還能正常工作。這些是另外的步驟，由 main session 和 owner 決定。

## 第三階段：殺掉 icudad 本身（phase 1，`feat/ownership`）

**前提：第二階段已經 PASS，而且由 owner 決定要跑。** 這一階段會故意觸發 dext 的 bug。icudad 被 SIGKILL 時，它和伺服器的
session 會在 bus master 還開著的情況下結束，dext 的 `Stop_Impl` 會在卡還在 DMA 時拆掉映射。macuda 量過的狀況是
52 ms 內開始出現 DART 錯誤，約 32 秒內 panic。這一階段要驗證的是：icudad 的上層 `icuda-supervise` 會在 icudad
一死就跑一次性清除（`icuda-bmclear`），趕在 panic 之前把 bus master 關掉並讀回確認。

**和前兩階段不同的地方：**

- icudad 由 `icuda-supervise` 啟動，參數和 `launchd/icudad.plist.in` 裡的一樣：`--card --confirm-start`，
  `--upstream` 由 supervisor 自己加上。supervisor 啟動 icudad 之前會先清一次（clear first），這次清除必須讀回 bus master 關閉，否則腳本停下。
- 用戶端和第二階段一樣，macuda 的三道保險只對用戶端關閉。送 kill 前的檢查也一樣，另外確認 supervisor 還活著、
  icudad 是它的子程序。**SIGKILL 送給 icudad，不是送給用戶端。**
- kill 之後不送 SIGTERM，因為 icudad 已經不在。用戶端失去伺服器後會自己結束；15 秒後還沒結束的話，腳本會 SIGKILL 它。
  它唯一的 socket 接的是 icudad，所以這樣做是安全的。
- 多一個環境變數 `ICUDA_BMCLEAR_REAL_OK=1`：同意 supervisor 的一次性清除連到真伺服器。只交給 supervisor，
  用戶端、preflight 和 robench 都拿不到。

```sh
make
test/card/kill-client.sh --dry-run --kill-icudad      # 第三階段的計畫，什麼都不會執行
ICUDAD_REAL_CARD_OK=1 ICUDAD_REAL_READONLY_OK=1 ICUDA_BMCLEAR_REAL_OK=1 test/card/kill-client.sh --owner-present --kill-icudad
```

啟動方式、run.pid、DONE、watch 指令都和前兩階段相同。資料夾名稱是 `logs/card-fault-<時間>-killicudad/`。
**如果機器上裝了 icudad 的 LaunchAgent，先不要跑**：preflight 那一步看到 `icuda-supervise` 或 `icuda-bmclear` 在執行就會拒絕。

**2026-11-25 補記：** 這一階段在 2026-11-23 用另寫的腳本跑過兩次（不是用本腳本），事後依本腳本的規則判讀：兩次都在 kill 之後不久出現一筆被忽略的 DART 事件，所以都不算通過。
在 dext 修掉之前，這是預期的結果，腳本的規則維持不變。第二次執行前事先定下的判讀規則記在
[card-run-rules.md](card-run-rules.md)，結果記在 [roadmap.md](roadmap.md)。

**過程中看什麼：** icudad 死掉到清除完成之間，kernel 可能出現 DART 錯誤行；腳本保守地將 kill 同秒起的錯誤都判為失敗。
mock 排練中，supervisor 觀察到 icudad 死亡後 0 ms 開始派送清除，整個清除不到 10 ms；這不包含觀察死亡之前的延遲。
真卡上要等伺服器先結束 icudad 的 session，才會開始服務清除，這段時間還沒量過，
就是這次要量的數字。畫面凍結的處理方式和前面一樣。

**怎麼讀結果：**

- **PASS（exit 0）**：icudad 死於 SIGKILL；supervisor 以 1 退出，log 有 `one-shot clear exited 0 ... bus master read back OFF`；
  從送出 SIGKILL 前到 supervisor 驗證清除並退出的單調時鐘時間上界不超過 5 秒；無法量測或超時均判 FAIL。
  此上界包含排程、腳本的 `sync` 和等待，不代表實際寫入恰好花了這麼久；
  清除第一次讀到的 PCI_COMMAND 有 bit 2（`bus master on at the clear's first read: yes`）；直接讀卡 bit 2 已清；preflight OK；
  TinyGPU 的 pid 沒變；整段期間沒有任何 DART 錯誤行。這個保守界線可能把 kill 之前同一秒的錯誤算入，
  但不會忽略清除後的錯誤。腳本依每筆 kernel 錯誤的時間戳和該時間點分類，
  並從同一時間點另外跑一次 `log show`（`kern-show-after.log`）；錯誤行時間戳無法解析或 preflight 中止時判 FAIL。
  結果區塊的 `started N ms after the death was observed` 只量到觀察死亡後的派送時間；要評估整段延遲，使用 kill 到驗證清除的單調時鐘上界。
- **INCONCLUSIVE（exit 2）：重跑。** 用戶端在 kill 前自己結束（腳本會對 supervisor 送 SIGTERM 正常收掉）、icudad 不是死於
  SIGKILL，或清除讀到的 bus master 是關的（沒有測到正在 DMA 的卡）。
- **FAIL（exit 1）**：括號裡寫原因。如果看到 `!!!!! the supervisor's clear did NOT verify bus master off`，**立刻**跑它印出的那一行：

```sh
ICUDA_BMCLEAR_REAL_OK=1 ./build/icuda-bmclear --real
```

`icuda-bmclear` 的 exit 0 代表 bus master 已關閉並讀回確認；7 代表讀回時 bit 2 還在；3 是連不上；4 是連上了但伺服器沒有服務它
（伺服器一次只服務一個用戶端）。其餘代碼寫在 `icudad/bmclear.c` 開頭。之後跑 preflight，再依「出事時」那一節處理。

**OPERATOR STEPS 出現在 kill 之前**（某項檢查沒過）：icudad 和 supervisor 都還在跑。**不要只殺 supervisor**，
殺了之後就沒有人會清除。要收掉的話用 `kill -TERM <supervisor pid>`：supervisor 會把訊號轉給 icudad，icudad 清除後以 0 退出。
如果 icudad 卡在 WEDGED，supervisor 會在 100 秒後 SIGKILL icudad，然後自己跑清除。
