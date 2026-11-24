# 錄一次真卡開機（給離線 replay 用）

給在場的 owner 看的一頁說明。指令由 main session 執行，owner 在旁邊看卡和螢幕。
前提：上卡故障測試的兩個階段都 PASS（`docs/card-fault-test.zh-TW.md`）。這一步只開機，不載模型。

## 為什麼要錄

離線測試裡沒有任何一個 gate 重播開機。`test_dev` 一直 skip（"no recorded boot trace"）。所以 GSP-RM 的 checksum 和
sequence 處理、bring-up 的暫存器序列、M 系列 finding 的修正，到現在都只在卡上跑過。
macuda 留下的錄製工具（`cuda-shim/libtinynv/tools/nv_trace.py`）是在 tinygrad 的 python driver 裡錄的，錄的是 oracle，
不是 iCuda 的 driver。它的 Makefile 指向 `traces/5090-boot-smoke`，但那份檔案不在磁碟上（`traces/` 被 gitignore，
目錄本身也不存在），而且是 5090，不是這張 GA106。**沒有現成可用的 trace，必須上卡錄一次。**

## 錄在哪一層，為什麼

錄在 libicuda 的 transport：`libicuda/src/pci_record.c`，介面是 `include/icuda_record.h`。

- 不錄在 icudad。icudad 只看得到 socket 上的訊息。GSP-RM 寫進 host 記憶體的東西（status queue、RPC 回覆）
  是透過 `MAP_SYSMEM_FD` 傳來的 fd 映射進用戶端的，driver 直接讀這塊共享記憶體，完全不經過 socket。
  `pci_tinygpu.c` 交出的 DMA view 是 `ptr = va, ops = NULL`，連 libicuda 自己的 op 都不會被呼叫。
  沒有這一半，replay 回答不了任何一個對 GSP 的 poll。
- recorder 接在已經打開的 session 上（換掉 device 的 ops，保留 context），所以 session、latch、serial、backend
  全都是同一個。錄製時 DMA view 改成不映射（`ptr = NULL`），driver 每一次經由 view 讀寫 host 記憶體都會呼叫到 recorder，
  複製的位元組和映射裡的完全相同。split read 改成在 issue 時就回答（值本來就是 issue 當下的值）。
  **只改變時間，不改變任何送到卡上的東西**，每個 op 都回傳 backend 回傳的值。
- 格式就是 `pci_replay.c` 讀的格式（`nv_trace.py` 的格式）：同值重複的讀合併成一行加 `x<N>`（值是 key 的一部分），
  寫入帶 FNV-1a hash，32 bytes 以內的寫入附上原始內容。
- 開關：`ICUDA_RECORD=<prefix>`，只在 `tinynv_init` 讀一次。沒設就什麼都不做，不會多呼叫任何東西。
  設了但開不起來（目錄不存在、檔案已存在）就拒絕開卡，不會在沒有 trace 的情況下白跑一次卡。
- 有上限：`ICUDA_RECORD_MAX_MB`（預設 4096），加上 replay 自己的上限（operation 數、resource id）。
  超過上限、寫檔失敗，或者遇到 replay 還原不了的 DMA buffer（page 不是一段連續的），錄製就**停止**：
  刪掉 `.part` 檔，印一行原因，session 照常繼續，不錄。
- 原子性：執行中只有 `<prefix>.trace.part` 和 `.blob.part`。程序正常結束時（atexit，註冊在 teardown 之前，
  所以 teardown 也錄進去）先 fsync，再以不覆蓋既有檔案的 link 依序發布 blob、trace，最後移除 `.part`。
  若在兩次發布之間中斷，可能留下正式名稱的 blob 和 `.trace.part`；沒有正式名稱的 trace 就不會被重播。

**錄什麼：只錄開機。** 用戶端是 `build/bootrec`（`test/card/bootrec.c`）：經由 libicuda 的公開 API 開機
（`tinynv_mem_info` 觸發 `device_boot`），然後退出，teardown 照常執行（unload、清 bus master）。
不用 `--run-model`，理由：

1. `test_dev` 重播 `tinynv_gpu_open` 到 `tinynv_gsp_init_queues`，對有 firmware 的自錄 trace 再驗證接下來兩筆 WPR2
   carveout 暫存器讀取；模型載入和 decode 它根本不會走到。範圍和限制見 [replay-scope.md](replay-scope.md)。
2. exec 路徑（staging copy、ring、semaphore）是直接透過 `icd_dma_t.va` 寫 host 記憶體的，recorder 看不到，
   replay 也回答不了 decode 時對 semaphore 的 poll。錄進去只會變大，不會變得更有用。
3. 模型權重和使用者的 prompt 不會進 trace，隱私問題少一大塊。卡上的時間也比較短。

## 卡上的指令

```sh
git log -1 --format=%h      # 必須是已 commit 的樹：bootrec 帶的 build id 不能是 -dirty
bash toolchain/fetch-firmware.sh --dest "$PWD/build/firmware"
bash toolchain/fetch-firmware.sh --dest "$PWD/build/firmware" --verify
nice -n 19 make -j2         # 重建 build/bootrec 和 build/drv/test_dev
strings -a build/bootrec | grep '^icuda '      # 必須等於上面的 commit
bash test/card/kill-client.sh --dry-run --record-boot     # 看計畫，不執行任何東西
ICUDAD_REAL_CARD_OK=1 ICUDAD_REAL_READONLY_OK=1 test/card/kill-client.sh --owner-present --record-boot
```

腳本和 `--run-model` 走同一套流程（preflight、`icudad --card`、robench 探測、用戶端經 icudad 跑完、icudad 清 bus master
並讀回、SIGTERM 再清一次、直接讀卡、preflight、kernel 的 DART 行、TinyGPU pid 前後比對），一樣會自己脫離，
watch 指令、`DONE`、`NO RUN PID` 的處理和故障測試那份完全相同。和 `--run-model` 不同的地方：

- 用戶端是 `build/bootrec`，不帶參數、不需要模型、不跑 CPU 參考。build id 一樣要對得上，沒有 CUDA image 所以不跑 sm_86 檢查。
- 用戶端的環境變數：所有 `TINYNV_*`、`ICUDA_*`、`ICUDAD_*` 先清掉，再只設 `TINYNV_FW_DIR`、`TINYNV_SOCKET`、
  `TINYGPU_APP`，以及**只有這個模式才有的** `ICUDA_RECORD=<run dir>/boot`。呼叫端自己設的 `ICUDA_RECORD` 會被清掉，
  其他模式（`--run-model`、`--run-bench`）永遠不會錄。
- 卡放下、icudad 退出之後（離線，不碰任何 socket）：`build/bootrec --check <run dir>/boot` 檢查 trace 完整、
  能 parse、每一筆讀都和 blob 的 hash 一致；接著用 `build/drv/test_dev` 重播一次。**replay 是 gate**：它沒有
  exit 0、沒有印 `all checks passed`、或 `replay (...)` 那一行不是 `0 divergences`，判定就是 FAIL（被 600 秒的 alarm
  砍掉也一樣）。trace 會留著：問題在 driver 或 replay，不在卡，修好之後用同一份 trace 離線重播即可，不必重錄。

判定：

| 結果 | 條件 |
|---|---|
| PASS | 原本第一階段的全部條件（icudad 清乾淨並讀回、直接讀卡 bit 2 清掉、preflight OK、沒有 DART fault、pid 不變），加上 bootrec exit 0 且印出 `bootrec: booted`、build 行是這個 commit、有經 icudad 打開 bus master 的寫入、recorder 印出 `record: finished`、trace 完整並通過 `--check`、**replay exit 0、`all checks passed`、0 divergences** |
| INCONCLUSIVE（重錄） | 開機需要第二次嘗試（`boot attempt N did not finish`）。3060 在這個外接盒上常常需要重試，但 replay 只跑一次嘗試，這份 trace 重播不了（所以這種情況 replay 失敗不另外算 FAIL）；或者 bus master 從頭到尾沒被打開 |
| FAIL | 其他任何一項沒有達成，原因寫在 VERDICT 行。replay 失敗時 VERDICT 行會帶 replay 的第一個 divergence 和要重播的 `ICUDA_TRACE=` |

## 位置和大小

- 位置：`~/icuda-card-logs/<worktree>/card-fault-<YYYYmmdd-HHMMSS>-record/boot.trace` 和 `boot.blob`。
  `ICUDA_CARD_LOGS` 可改根目錄，`KC_LOGROOT` 可改此腳本的完整 log 目錄。`*.trace`、`*.blob`、`*.part` 不管放在哪裡也都被 gitignore。**不要 commit，也不要 `git add -f`。**
- 預估大小：oracle 的 5090 開機大約 46 萬個 operation。iCuda 的開機數量級相同，每行約 60 bytes，
  所以 trace 大約 20 到 60 MB；blob 大約 2 到 10 MB，其中 VBIOS 一次讀 1 MB。遠低於 4096 MB 的上限。
  實際數字寫在 VERDICT 行和 trace 最後一行的註解裡。

## trace 裡有什麼（隱私）

trace 和 blob 的權限是 0600。裡面有：

- 卡回答的每一個暫存器值。其中可能包括能辨識這張卡的值（fuse、chip ID）。
- **完整的 VBIOS**（從 BAR0 的 PROM 讀出的 1 MB），版權屬於 NVIDIA 和板卡廠商。
- GSP-RM 寫進 host 記憶體、driver 讀到的所有東西：RPC 回覆、GPU 的靜態資訊（可能含 GPU UUID）、log buffer 的指標。
- GSP 韌體和 booter：大的寫入只留 hash，但 32 bytes 以內的寫入會留原始內容。韌體是 NVIDIA 的，不能散布。
- 位址：TinyGPU server 對 BAR 的映射位址（server 程序的 host 位址），以及 DMA 的 IOVA。
- 影響開機序列的 `TINYNV_*` 旋鈕值（`TINYNV_SOCKET` 和 `TINYNV_FW_DIR` 這兩個路徑不記錄）、libicuda 的 build id。
- **沒有**：模型權重、prompt、使用者資料（只錄開機，而且 exec 的 staging 本來就不經過 recorder）。

## 錄完之後：replay gate

gate 的指令（`make test` 裡的 `run.sh` 跑 `test_dev`；有 divergence 或任何 check 沒過，`test_dev` exit 1，`run.sh`
和 `make test` 就失敗。設了 `ICUDA_TRACE` 卻找不到 `<prefix>.trace` 也算失敗，不再是 skip）：

```sh
ICUDA_TRACE=$HOME/icuda-card-logs/icuda-trace/card-fault-20261121-142141-record/boot \
ICUDA_FW_DIR=${ICUDA_FW_DIR:-$PWD/build/firmware} nice -n 19 make -j2 test
```

只跑 driver 的離線測試（約 25 秒，含 test_dev）：

```sh
nice -n 19 make -j2 drv-tests
ICUDA_TRACE=$HOME/icuda-card-logs/icuda-trace/card-fault-20261121-142141-record/boot \
ICUDA_FW_DIR=${ICUDA_FW_DIR:-$PWD/build/firmware} nice -n 19 bash libicuda/test/drv/run.sh build
```

或者只跑那一個測試（exit 0 才算過）：

```sh
TINYNV_SOCKET= TINYNV_FW_DIR=${ICUDA_FW_DIR:-$PWD/build/firmware} \
  build/drv/test_dev "$HOME/icuda-card-logs/icuda-trace/card-fault-20261121-142141-record/boot"
```

`run.sh` 認得 libicuda 錄的 trace（header 有 `# icuda-record v1`），只跑一次，並且用錄製時的旋鈕跑：`test_dev`
從 header 的 `# env` 行把它們設回去，沒列出來的就 unset。oracle 的 trace 照舊跑 faithful 和 fast 兩種。
沒有 `ICUDA_FW_DIR` 時 test_dev 跑到 open 就停，然後 FAIL（除非設 `TINYNV_ALLOW_NO_FIRMWARE=1`）。

自己錄的 trace 以 driver 自己為基準：oracle 專屬的檢查（fingerprint `TRACE_SHA`、兩條刻意不同的寫入、1069 筆容許的
page table 重讀、`pa.base == 0x4200000`、286000 的下限）不適用，換成：0 divergence、沒有漏掉的寫入、各階段都完成，
而且唯一可以被略過的，是 GSP 啟動等待時每 0.25 秒（以牆上時間計）讀一次的 PCI_COMMAND。這種讀有幾次、落在哪裡，
看的是時鐘，不是卡，所以 replay 會在和卡不同的時間點讀，兩個方向都有（見下一節）：

- **卡讀了、replay 沒讀**：trace 裡那一筆被略過，條件是「同一個位置、driver 已經讀過同一個值」，只在 libicuda 錄的
  live trace 裡適用。舊格式沒有區分計時讀和一般讀，所以 test_dev 的 gate 只接受 fingerprint 為
  `d1777a9ea82b2a567a7a5a541aa9e0533b500e30057f4cfc2cee9bd7769a9035` 的已審查 trace 之 2173、2177、2188、2638 行；
  其他行、其他 trace 的略過、以及超過 64 筆而無法逐筆檢查時均判失敗。新 trace 若有略過，須另行審查證據。
- **replay 讀了、卡在那裡沒讀**（或讀的位置不同）：driver 把這一筆宣告成計時讀（`icd_cfg_rd_timed`，gsp.c 的
  `rpc_wait`）。replay 用 driver 已經持有的值回答它（同一個位置、同樣大小、讀過而且之後沒有寫過），**不往前找、
  不移動 cursor**，所以拖不動 poll，也搶不走後面一般的 config 讀（例如 config 快照的那一筆）。只在 live trace 適用；
  其他情況照一般的 config 讀比對，對不上就是 divergence。這種讀另外計數（`timed PCI_COMMAND checks answered from the
  value held`），不算進 tolerated：次數跟著這次 replay 的速度變，trace 裡也沒有任何東西因此被略過。
- 其他任何 config 讀都不適用。沒有宣告的讀（dev.c 的 PCI_COMMAND 讀都是確定性的）照常比對。
如果要把這份 trace 釘住，跑的時候加上 `ICUDA_TRACE_SHA=<test_dev 印出的 recording: 那一行>`。

replay 遇到 live trace 時，會用 LIVE 的 caps 開，讓 driver 走它在卡上走過的分支：config 快照、link speed、
解碼檢查，以及 quiesce 的 config op。

## 當時狀態（2026-11-21，owner 要求停在這裡）

2026-11-23 更新：目前已在 queue 初始化之後重播兩筆 WPR2 carveout 讀取，這份 trace 的結果是
`42997 of 70882 recorded operations reproduced, 4 tolerated, 0 divergences`。執行階段仍不在 gate 中；細節見
[replay-scope.md](replay-scope.md)。以下保留 2026-11-21 的原始量測和待辦。

- 根因：GSP 啟動等待裡兩個看牆上時間的動作（每 0.25 秒的 PCI_COMMAND 檢查、5 秒報告），細節見下一節和「已知限制」。
- 卡上的 trace 現在重播：一般 build `42995 of 70882 recorded operations reproduced, 4 tolerated, 0 divergences`，
  ASAN build 數字相同（只有計時讀的次數不同：4 對 58），`all checks passed`。
- gate：`make test`（帶 `ICUDA_TRACE`）在 14ee4b5 上 PASS。`make test-card-mock` 在 14ee4b5 上 176 個 check 有 2 個
  FAIL，原因是跑到一半我改了這份文件，樹變成 dirty，kill-client 的 build id 檢查（`icuda 14ee4b5c8a57` 對
  `-dirty`）就擋下了 PASS 和 INCONCLUSIVE 兩個 case；同一套腳本在 345ac96 上是 176 個全過。這次沒有重跑。
  `make test-asan` 和 `make analyze` 這一輪沒有在最終 commit 上跑（analyze 在 8d6a9c4 上過；上一輪 test-asan
  就是抓到 5 秒報告問題的那一次）。
- 下一步：在乾淨的樹上重跑 `make test-card-mock`，再跑一次 `make test-asan`（帶 `ICUDA_TRACE`）和 `make analyze`；之後才考慮 replay 到
  `tinynv_gsp_init_queues` 之後（exec、sensors、teardown），那一段現在不在 gate 裡，也還沒試過。

## 2026-11-21 第一次錄卡：divergence 的根因

錄卡本身 PASS（12006 MB、icudad 清乾淨、DART 0，trace 4.1 MB + blob 1.3 MB），但 replay 失敗：
`42994 of 70882 recorded operations reproduced, 5 tolerated, 1 divergences`，`first divergence: no recorded config
read of 0x4 (size 2) near line 2184`，`4 checks failed`。

- **「line 2184」其實不是行號。** `u_cfg_rd` 印的是 cursor（operation 的 index），不是 trace 的行號；index 2184 是
  trace 的第 2189 行，GSP 啟動等待在 poll status queue（`memr mem:0 0x41010 ... x629465`）的中間。現在印的是行號。
- **根因：** `rpc_wait`（`libicuda/src/bringup/gsp.c`）在等 GSP-RM 的啟動通知時，每 0.25 秒牆上時間讀一次 PCI_COMMAND。
  卡在 2173、2177、2188、2638 行各讀了一次。replay 的時鐘不一樣：它在 2189 行 poll 到一半時讀了一次，而 trace 裡
  下一筆 config 0x4 在 2638 行（450 個 op 之後，超出 256 的 lookahead window，中間還有 326 筆寫入），所以對不上。
  另外 3 個 FAIL（`forgave something other than the start-up wait's PCI_COMMAND check: res 0 at 0x41010`）是同一件事
  的另一個方向：replay 比卡早讀，往前找到 2177 行那一筆，把 cursor 拖過 2174 到 2176 行的 poll，那些 poll 被當成
  「已經持有的值」略過。
- **不是 recorder 漏錄：** trace 裡這幾筆就是 driver 在卡上讀的那幾筆，recorder 照實錄了。**也不是 driver 不該有的
  不確定性：** 這個檢查是故意的（卡在 GSP 開機中掉 memory window 和 bus master 的那種故障，見 gsp.c 的註解），
  改成按 poll 次數讀會改變卡上的行為，而且這份 trace 一樣重播不了。所以修在 replay 的比對：driver 宣告這一筆是
  計時讀，replay 用已持有的值回答，不動 cursor（上一節）。trace 格式不變，recorder 仍然寫成一般的 `cfgr` 行。
- **修好之後：** `replay (fast): 42995 of 70882 recorded operations reproduced, 4 tolerated, 0 divergences`，
  `4 timed PCI_COMMAND checks answered from the value held`，略過的 4 筆就是卡的 2173、2177、2188、2638 行，
  `all checks passed`。
- **為什麼只到 42995 / 70882：** test_dev 只跑到 `tinynv_gsp_init_queues`（它的最後一個階段）。trace 裡後面的
  27887 筆從第 43004 行開始，是 `device_boot` 之後的階段：WPR2 carveout 檢查、`tinynv_exec_init`（arena、兩個 16 MB
  staging buffer、64 MB 的 DMA、送出 1 個 compute batch 和 1 個 copy-engine batch）、sensors，最後是 exit 時的
  teardown（unload、清 bus master，trace 最後三行）。exec 的 ring、write pointer 和 doorbell 不經過 recorder（trace
  header 就這麼寫），replay 驗證不了送出的工作，所以 test_dev 不往下跑；這一段不在離線 gate 的範圍內。
- 回歸測試：`build/replaytest timed_late timed_early timed_steal timed_narrow`（`ICD_CAP_REPLAY_CLOCK` 那一半沒有
  in-tree 的紅綠測試：要讓等待真的超過 5 秒；證據是上面 ASAN replay 的前後數字）。前兩個就是卡上的兩種情況（晚讀、早讀），
  第三個確認計時讀搶不走後面一般的 config 讀，第四個確認規則的邊界：同樣的讀不宣告就照樣 divergence（原本的訊息），
  非 live trace、沒讀過的位置、不同大小、寫過之後，都是 divergence。用修正前的 `pci_replay.c` 編同一個測試，
  前三個都會紅（原本的 `no recorded config read of 0x4 (size 2)`，以及 `res 0 at 0x10` 被略過）。

## 已知限制

- 開機一定要第一次就成功。重試過的開機錄下來也重播不了，判定為 INCONCLUSIVE，要重錄。
- 牆上時間決定的診斷，第二個：等待超過 5 秒時 `init_wait_report` 會讀一整組暫存器和 host 記憶體（mailbox、queue
  指標、log 指標、link），大多是 driver 沒讀過的位置，沒有已持有的值可以回答。ASAN build 的 replay 很慢，啟動等待
  真的超過 5 秒，結果是 `2169 of 70882 ... 20 tolerated, 28 divergences`。修法：replay 的 device 帶
  `ICD_CAP_REPLAY_CLOCK`（「這個 session 的時鐘不是卡的時鐘」，只有 `icd_open_replay` 會設），`rpc_wait` 在這種
  device 上不做 5 秒報告。卡上錄到的開機如果真的等超過 5 秒，報告的讀會在 trace 裡，replay 不讀就會踩過去，照樣是
  divergence，不會被吞掉。修好之後 ASAN replay：`42995 of 70882 ... 4 tolerated, 0 divergences`，58 次計時讀
  （一般 build 是 4 次），整個 replay 16.9 秒（一般 build 2.1 秒）。剩下的速度依賴都是 deadline（啟動通知 60 秒、
  run.sh 的 alarm 300 秒、kill-client 的 600 秒），超過只會是 FAIL，不會是假的 PASS。
- 牆上時間的其他用法（`grep -n tinynv_now_s` 盤點過 bringup/*.c 和 drv/tinynv.c）都是 deadline，或是同一個位置的
  poll（次數不同本來就不算 divergence）；會依時間多發 bus op 的只有上面兩個。如果真的發生，divergence 會指出是哪一行。
- 離線預演（mock）只能證明管線本身是對的：錄製、環境變數、原子性、`--check`、replay 本身、replay 的 gate。
  卡上的 trace 能不能 0 divergence 重播，要真的錄到才知道；2026-11-21 那一份現在可以（上一節）。

## 離線預演

- `make test-record`（也在 `make test` 和 `make test-asan` 裡）：mock_tg 經過 icudad，跑 `drv/test_record`，內容是錄製、
  重播、0 divergence、改一個 hash 就一定要出現 divergence、blob 改一個 bit 就一定要被 selftest 擋下、上限、
  原子性（crash handler 結束只留下 `.part`，`exit()` 會完成 trace），以及 `ICUDA_RECORD` 開和關兩種情況。
  接著用真正的 `bootrec` 在 `ICUDA_RECORD` 下錄 open，再交給 `test_dev` 重播。
- `make test-card-mock` 的 case 24：`--record-boot` 整個流程跑在 mock 上，用戶端是包著真 `bootrec` 的替身。
  PASS 一種，FAIL 三種（blob 壞掉、沒有 trace、開機失敗），重試算 INCONCLUSIVE，另外檢查 dry-run 和模式互斥。
  replay 的 gate：PASS 用 replay 的替身（`KC_FAKE_REPLAY`，只有測試能用，遇到真的 socket 會拒絕），FAIL 三種：
  替身報 divergence、替身 exit 0 但報 1 個 divergence、以及真的 `test_dev` 重播 mock 的 trace（mock 的 open 失敗）。
