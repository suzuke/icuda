# llama-bench 速度比較：iCuda 對 macuda（RTX 3060）

給在場的 owner 看的一頁說明。指令由 main session 執行，owner 在旁邊看卡和螢幕。
這一步接在第一個模型（`docs/first-model.zh-TW.md`，2026-11-20 PASS）之後。

A（`macuda-bench.sh`）和 C（`--macuda-client`）都是選用的開發比較（dev-only）。

## 比的是什麼

同一張 3060、同一個模型、同一條指令，只換驅動和路徑：

| 代號 | 跑什麼 | 路徑 | 腳本 |
|---|---|---|---|
| A | macuda 的 `llama-bench-null` | 直接連 TinyGPU 的 socket，macuda 的安全網全開 | `test/card/macuda-bench.sh` |
| B | iCuda 的 `llama-bench`（`build/first-model/sm_86/bin`） | 經過 icudad | `test/card/kill-client.sh --run-bench` |
| C（可選） | macuda 的 `llama-bench-null` | 經過 icudad | `test/card/kill-client.sh --run-bench --macuda-client` |

- **A 對 B**：使用者實際感受到的差距（驅動加路徑）。
- **A 對 C**：同一個 macuda binary，只差中間多一層 icudad，也就是 proxy 的成本。
- **C 對 B**：路徑相同（都經過 icudad），只差驅動：libtinynv 對 libicuda。

指令兩邊完全一樣，就是 macuda 自己的 runner（`tools/nv_shim_step.sh bench`）用的參數：

```
llama-bench -m "$PWD/models/qwen2.5-0.5b-instruct-q8_0.gguf" -ngl 99 -p 256 -n 128 -r 3
```

`pp256` 是處理 256 個 token 的 prompt（prefill），`tg128` 是生成 128 個 token（decode），單位都是 tokens/s。
輸出格式是 llama-bench 預設的 markdown 表格。

兩邊的 llama.cpp 和 ggml-cuda 是同一份（2026-11-20 量過）：

- llama.cpp 都是 `401563f10`（兩個 binary 結尾都印 `build: 401563f10 (12499)`）。
- ggml-cuda 的編譯定義相同：`GGML_CUDA_FORCE_MMQ`、`GGML_CUDA_NO_VMM`、`GGML_CUDA_USE_GRAPHS`、`NDEBUG`，host 端都是 `-O2`。
- 208 個 sm_86 fatbin 裡有 203 個逐 byte 相同。不同的 5 個是 head dim 96、112、256、512、576 的 fattn-tile，
  大小相同、內容不同。這個模型的 head dim 是 64（`n_embd_head_k = 64`），用不到這 5 個。
- 驅動不同，這正是要比的東西。macuda 的 binary 帶 libtinynv `7d3177c`，比 macuda 的 main（`4dfe821`）舊 17 個 commit；
  這 17 個 commit 在驅動原始碼裡只改了 helper 和韌體的路徑查找，和速度無關。iCuda 的 binary 帶這個分支 HEAD 的 libicuda。

**為什麼用 `llama-bench-null` 而不是 `llama-bench-mc`**：`-mc` 是 Metal 加 CUDA 的 binary。`-ngl 99` 又沒給 `-dev` 時，
llama.cpp 會把層分到 CUDA0 和 MTL0 兩個裝置上，量到的就不是 3060。而且 `-mc` 預設關掉 CUDA graphs（macuda README）。
macuda 自己的 runner 也用 `llama-bench-null`。

llama-bench 表格的 `backend` 欄在 CPU fallback 時一樣寫 `CUDA`，因為它列的是連結進來的 backend，不是找到的裝置，所以不能拿來判斷有沒有上卡。
兩支腳本看的是：`Device 0: GA106 (sm_86), compute capability 8.6` 那行、build 那行，以及沒有任何 CPU fallback 的訊息。
B 和 C 另外還要求 icudad 看到用戶端把 bus master 打開過。

## 開跑前（在這個 worktree 根目錄）

binary 要對應這個 worktree 的 HEAD，所以先 commit，再建、再連結。llama.cpp 的 CPU 樹和 sm_86 的 `libggml-cuda.a`
直接用 `../icuda-first` 已經建好的，只讀、不寫：

```sh
bash toolchain/fetch-model.sh       # 釘住的 Qwen2.5-0.5B-Instruct q8_0，apache-2.0
bash toolchain/fetch-model.sh --verify
bash toolchain/fetch-firmware.sh --dest "${ICUDA_FW_DIR:-$PWD/build/firmware}" --verify
bash toolchain/fetch-cuda-headers.sh
bash toolchain/build-cubins.sh --install
bash toolchain/build-driver-fixtures.sh
bash toolchain/fetch-llama.sh --from /path/to/local/llama.cpp
git log -1 --format=%h                                    # 記下 commit
make -B -j2 && make -B -j2 B=build/sm86 SHIM_ARCH=sm_86 build/sm86/libicuda.a build/sm86/libicudart.a build/sm86/libicublas.a
ICUDA_OUT="$PWD/build/first-model" ICUDA_LIB_DIR="$PWD/build/sm86" \
  nice -n 19 bash toolchain/pipeline.sh --arch sm_86 --llama "$PWD/third_party/llama.cpp" --jobs 2
strings -a build/first-model/sm_86/bin/llama-bench | grep '^icuda '   # 必須是上面那個 commit，而且沒有 -dirty
python3 test/card/bin-sm.py build/first-model/sm_86/bin/llama-bench    # sm=86 images=208 ... other_entries=0
otool -L build/first-model/sm_86/bin/llama-bench                       # 只能有 /usr/lib 和 /System 的東西
test/card/macuda-bench.sh --dry-run                        # A 的完整計畫，什麼都不會執行
test/card/kill-client.sh --dry-run --run-bench             # B 的完整計畫
```

兩支腳本預設都用 `models/qwen2.5-0.5b-instruct-q8_0.gguf`。`kill-client.sh` 第一次真正執行會自動下載並驗證；
`macuda-bench.sh` 不自動下載，缺少時會提示上面的 fetch 指令。`KC_MODEL`／`MB_MODEL` 只用來明確覆寫既有檔案。

`link-llama.sh` 必須印出 `coverage: all 84 cuda*/cublas* symbols libggml-cuda.a needs are defined by the shim`。
`kill-client.sh` 自己也會在連上任何東西之前查 build id 和 sm_86，不符就拒絕（`docs/first-model.zh-TW.md` 同一套）。

## 機器狀態（每一輪開始前看一次，記下來）

- 筆電接自己的電源轉接器，不要由外接盒供電（macuda README：外接盒供電時曾在重負載下重新列舉）。
- 關掉會吃 CPU 或 GPU 的東西：瀏覽器分頁裡的影片、Docker／`container`、編譯、Spotlight 正在建索引、其他模型、Metal 工作。
- 記下 load average：兩支腳本都會把 `uptime` 寫進 log（A 開頭和結尾各一次，B／C 開頭一次）。
  macuda README 的 9 月那批量測是在 load 5.9 到 8.7 下做的；我們希望低於 2。高於 4 的那一輪，數字只能參考。
- `pmset -g | grep -i lowpowermode` 要是 0（低耗電模式會降頻）。
- 卡和外接盒先靜置。兩次之間等大約 1 分鐘，讓溫度回穩。
- 開始前和每一輪結束後確認 TinyGPU 伺服器的 pid 沒變：`pgrep -f 'TinyGPU server'`（2026-11-20 是 57296）。腳本自己也會比對。

## 順序與指令

**一次只跑一個。** 每一個都是 detached 啟動，指令會立刻回來並印出 watch 指令。等 `DONE` 出現、VERDICT 是 PASS，才跑下一個。
**不要中斷正在跑的 GPU 程序**（不要 Ctrl-C、kill、pkill；macuda README 2026-11-19）。腳本自己也從不 signal 它。

每個做 **2 輪，交錯跑**：A、B、C，再 A、B、C。這樣同一個時段的雜訊（溫度、背景負載）會平均落在三種跑法上，
也能看出同一種跑法兩次之間差多少。

```sh
# 第 1 輪
test/card/macuda-bench.sh --owner-present                                                                          # A
ICUDAD_REAL_CARD_OK=1 ICUDAD_REAL_READONLY_OK=1 test/card/kill-client.sh --owner-present --run-bench                 # B
ICUDAD_REAL_CARD_OK=1 ICUDAD_REAL_READONLY_OK=1 test/card/kill-client.sh --owner-present --run-bench --macuda-client # C（可選）
# 第 2 輪：同樣三行，同樣順序
```

每一個實際做的事：

- **A**（`macuda-bench.sh`）：iCuda 的 preflight 必須 `VERDICT: OK`；剛好一個 TinyGPU 伺服器、只有它自己拿著 socket；
  沒有其他 GPU 程序。**沒有伺服器就拒絕，絕不啟動或殺掉 TinyGPU.app**（`nv_shim_step.sh` 會用 `tinygpu-server.sh ensure`
  在沒有伺服器時自己起一個，這裡不這麼做）。binary 必須全是 sm_86，印出它帶的 libtinynv build id。
  環境先洗過（拿掉 `TINYNV_*`、`TINYCUDART_*`、`TINYCUBLAS_*`、`MACUDA_*`、`ICUDA_*`、`ICUDAD_*`），只給 `TINYNV_SOCKET`。
  macuda 自己的安全網（watchdog、tinynv-bmclear）保持預設開啟。跑完後確認：沒有殘留的 tinynv-bmclear、preflight OK、
  kernel 沒有 DART 錯誤行、伺服器 pid 沒變而且又只有它拿著 socket。輸出在 `logs/macuda-bench-<時間>/`。
- **B**（`kill-client.sh --run-bench`）：和第一個模型同一套流程：preflight、`icudad --card`、robench 探測（必須是 3060）、
  用戶端經過 icudad、icudad 驗證過的清除、SIGTERM 再清一次、robench 直接讀卡、preflight、DART 行、TinyGPU pid。
  沒有 CPU 參考，跑的時候也不做 lsof 配對檢查，計時的時候機器上只有 bench 在跑。輸出在 `logs/card-fault-<時間>-bench/`。
- **C**（`--run-bench --macuda-client`）：和 B 一樣的流程，用戶端換成 macuda 的 `llama-bench-null`（macuda 的安全網開著，
  透過 icudad 清；`TINYGPU_APP` 指到不存在的路徑，所以它的 tinynv-bmclear 不可能另外起一個伺服器）。VERDICT 會寫
  `MACUDA'S BINARY ... not iCuda's build`，不要和 B 搞混。輸出在 `logs/card-fault-<時間>-bench-macuda/`。

**關於 `QUIESCE=1`**：macuda 的文件對 3060 的說法不一致。`docs/bench/ampere-3060-20260917.md` 說每一步都要 quiesce，
`docs/install-from-scratch.zh-TW.md` 和 `nv_shim_step.sh` 的註解則說驅動本身已經讓 Ampere 卡冷停，`QUIESCE=1` 只是額外保險。
A 預設**不** quiesce，因為 B 和 C 都沒有，兩邊每次開卡前的狀態才會一樣（都是驅動自己冷停的卡）。
如果 owner 要照 macuda 的程序，A 加 `--quiesce`（量完之後才做 FLR，不影響這一次的數字），而且兩輪的 A 都要加，並記下來。

## PASS 的條件

三個都要：exit 0，`VERDICT: PASS`，結果區塊裡有 `pp256` 和 `tg128` 兩行，各是 `平均 ± 標準差`。

- A：`VERDICT: PASS (macuda baseline: pp256 X ± Y t/s, tg128 X ± Y t/s on the GA106, libtinynv 7d3177c)`
- B：`VERDICT: PASS (bench, iCuda's llama-bench (icuda <commit>): pp256 ... tg128 ... on the card through icudad, ...)`
- C：`VERDICT: PASS (bench, MACUDA'S BINARY through icudad (libtinynv 7d3177c, not iCuda's build): ...)`

任何一個不是 PASS 就停下來，先不要繼續下一個：

- B、C 的 FAIL、STOPPED、`!!!!! BUS MASTER IS ON` 等：完全照 `docs/first-model.zh-TW.md` 的「失敗時」處理。
- A 的 FAIL：看 `bench.err`。`no TinyGPU server` 是伺服器沒在跑，請 owner 決定（腳本不會起伺服器）。
  `STOPPED: the bench ... still runs after 600 s`：**不要 kill 它**，照 log 裡那行等它結束，再跑 iCuda 的 `sh tools/preflight.sh`。
- 重跑前一律先跑 iCuda 的 `sh tools/preflight.sh`，確認 VERDICT OK、TinyGPU pid 還是同一個。

## 怎麼讀 ±

llama-bench 每個測試先跑一次 warmup（不計），再跑 `-r 3` 次；表格裡的 `X ± Y` 是這 3 次 t/s 的平均和樣本標準差。

- 3 次算出來的標準差本身就很不準，只能當量級看。
- 同一種跑法、兩輪之間的差，往往比單輪的 ± 大。所以判斷兩種跑法有沒有差，看的是**兩輪的範圍有沒有重疊**：
  A 的兩輪平均都高於 B 的兩輪平均，而且差距大於各自兩輪之間的差，才說「A 比 B 快」。範圍重疊就寫「分不出來」。
- 用百分比報：`(B − A) / A`。tg 對 host 端每個 token 的延遲（kernel 發送、同步、經過 socket 的往返）很敏感，
  proxy 的成本主要會出現在 tg；pp 一次處理 256 個 token，主要受卡本身的運算限制。
- 小模型的 tg 很快（macuda 過去量過約 280 t/s，也就是每個 token 約 3.5 ms），每個 token 多幾十微秒就看得出來。

## 過去的 macuda 數字（只當參考，不是基準）

`macuda/logs` 裡這個模型只有兩次 llama-bench（`qwen2 1B Q8_0`、638.74 MiB 就是這個檔案），參數同樣是 `-p 256 -n 128 -r 3`：

| log | libtinynv | llama.cpp | pp256 | tg128 |
|---|---|---|---:|---:|
| `shim-bench-20261117-233411.log` | `e797e31-dirty` | `fb7e281b2` | 13596.39 ± 1169.02 | 282.99 ± 11.68 |
| `shim-bench-20261118-171149.log` | `da61fdc-dirty` | `fb7e281b2` | 12113.35 ± 329.82 | 282.40 ± 20.76 |

兩次都是未 commit 的驅動，llama.cpp 也是舊的 pin（`fb7e281b2`，不是現在的 `401563f10`）。所以這次一定要重跑 A，不能拿這兩行比。
iCuda 第一個模型（llama-simple，32 個 token）量到 eval 3.60 ms/token（277.5 t/s），那是另一個工具、另一種量法，也不能直接比。

## 記錄表

| 輪 | 跑法 | 時間 | load (1 分鐘) | pp256 | tg128 | VERDICT | run dir |
|---|---|---|---|---:|---:|---|---|
| 1 | A macuda 直連 | | | | | | |
| 1 | B iCuda 經 icudad | | | | | | |
| 1 | C macuda 經 icudad | | | | | | |
| 2 | A | | | | | | |
| 2 | B | | | | | | |
| 2 | C | | | | | | |

## 已經在 mock 上排練過的

- `make test-card-mock` 第 22 組：假的 llama-bench（印出裝置行和 build 行、用 card_fakeclient 開關 bus master、在 stdout 印表格）
  跑 `--run-bench`。全對時 PASS，呼叫端塞的 `TINYNV_ARCH_CHECK`、`TINYCUDART_TRACE`、`MACUDA_SPLIT_GRAPHS`、`ICUDA_*`
  沒有進到用戶端。必須 FAIL 的：CPU fallback、沒有 tg 那行、兩行 pp、t/s 沒有 ±、別的 build、exit 1、macuda 的 build 行。
  沒開 bus master 判 INCONCLUSIVE；探測到 5090 拒絕；`KC_BIN` 指到 build id 不對的 binary，連上任何東西之前就拒絕。
  `--macuda-client`：PASS 而且標明是 macuda 的 binary；沒有 libtinynv build 行或 CPU fallback 都 FAIL。
- 第 23 組：`macuda-bench.sh` 直接連在假的 `${TMPDIR}tinygpu.sock` 上的 mock_tg。PASS；環境有洗；preflight 前後各一次；
  CPU fallback、沒有 tg、exit 1、不是 macuda 的 build 都 FAIL；preflight ABORT、沒有伺服器（也確認沒有起一個）、
  含 sm_120 的 binary、沒有 `--owner-present` 都拒絕；detached 啟動後 watch 指令印出 DONE 的 PASS。
- iCuda 的 `build/first-model/sm_86/bin/llama-bench` 在 null device 上（沒有 socket）實際跑過一次：表格照常印出、`backend` 寫 `CUDA`、
  stderr 有 `[icudart] no GPU` 和 `failed to initialize CUDA`。這就是腳本要擋下來的 CPU fallback 的真實樣子。

沒有排練到的：真卡上的開卡、速度數字本身、macuda 的 binary 經過 icudad 跑完整個 llama-bench。
