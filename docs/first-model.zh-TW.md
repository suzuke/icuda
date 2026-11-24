# 第一個模型上卡（iCuda 自己的 llama.cpp）

給在場的 owner 看的一頁說明。指令由 main session 執行，owner 在旁邊看卡和螢幕。
這一步接在上卡故障測試（`docs/card-fault-test.zh-TW.md`）之後：**兩個階段都 PASS 才跑這一步**（2026-11-20 已在卡上 PASS，見 `docs/roadmap.md`）。

## 這一步做什麼

用 iCuda 自己的函式庫連結出來的 `llama-simple`，在 3060 上跑 Qwen2.5-0.5B q8_0，生成 32 個 token。
用戶端完全不用 macuda 的函式庫：`libicuda.a`、`libicudart.a`、`libicublas.a` 和 sm_86 的 kernel 都是這個 repo 建出來的，
llama.cpp 原始碼由 iCuda 的 pinned `third_party/llama.cpp` 提供；模型預設是 repo 釘住的
Qwen2.5-0.5B-Instruct q8_0（apache-2.0），第一次真正執行時若不存在會下載到 `models/`，韌體和 preflight 使用 iCuda 的路徑。

流程借用故障測試第一階段的那一套，同一支腳本加 `--run-model`：preflight、`icudad --card`、robench 探測、用戶端透過 icudad 跑完、
icudad 清 bus master 並讀回、SIGTERM 再清一次、直接讀卡、preflight、kernel 的 DART 行、TinyGPU pid 前後比對。
腳本會自己脫離（double fork 加 setsid），輸出全部寫到 `<run dir>/run.log`，結束時一定寫 `<run dir>/DONE`。
watch 指令、`THE RUN DIED WITHOUT DONE`、`NO RUN PID` 的處理方式，和故障測試那份完全相同。

多出來的只有三件事：

- 用戶端換成 `build/first-model/sm_86/bin/llama-simple`，不經過 macuda 的 `pick-bin.sh`。
- 用戶端帶 `TINYNV_FW_DIR=${ICUDA_FW_DIR:-$PWD/build/firmware}`（libicuda 沒有內建韌體路徑，
  每個檔案都會先對 sha256 pin），並且拿掉 `ICUDA_NULL_DEVICE`，不可能以 null 模式「假裝成功」。
- preflight 通過後，先用同一個 binary、同樣的參數、**不設 `TINYNV_SOCKET`** 跑一次 CPU 參考（`cpu-ref.out`）。
  沒有 socket 時 libicuda 開的是 null device，shim 回報沒有 CUDA 裝置，llama.cpp 改用 CPU，任何 socket 都不會被碰到。

**能把卡清乾淨的只有 icudad。** 故障測試第一階段跑的是 macuda 的用戶端，它自己帶著看門狗、`tinynv-bmclear` 和緊急清除；
iCuda 的 libicuda 刻意沒有這些（design.zh-TW.md 已定案的決定 1），程序裡沒有任何東西會去清卡。用戶端收到訊號時只寫一行
`libicuda: SIG...: exiting without touching the GPU session` 就退出，bus master 由 icudad 在 session 結束時清掉並讀回。
所以 icudad 在用戶端還活著時消失，就沒有任何東西擋在卡和 dext 之間：照「失敗時」第一段立刻做一次性清除。

## 開跑前（在這個 worktree 根目錄）

```sh
bash toolchain/fetch-model.sh --verify || bash toolchain/fetch-model.sh
bash toolchain/fetch-firmware.sh --dest "${ICUDA_FW_DIR:-$PWD/build/firmware}" --verify
git log -1 --format=%h                         # 記下 commit
bash toolchain/fetch-cuda-headers.sh
bash toolchain/build-cubins.sh --install
bash toolchain/build-driver-fixtures.sh
bash toolchain/fetch-llama.sh --from /path/to/local/llama.cpp
make -j2 && make -j2 B=build/sm86 SHIM_ARCH=sm_86 build/sm86/libicuda.a build/sm86/libicudart.a build/sm86/libicublas.a
ICUDA_OUT="$PWD/build/first-model" ICUDA_LIB_DIR="$PWD/build/sm86" \
  nice -n 19 bash toolchain/pipeline.sh --arch sm_86 --llama "$PWD/third_party/llama.cpp" --jobs 2
strings -a build/first-model/sm_86/bin/llama-simple | grep '^icuda '   # 必須是上面那個 commit，而且沒有 -dirty
python3 test/card/bin-sm.py build/first-model/sm_86/bin/llama-simple   # sm=86 images=208 ... other_entries=0
otool -L build/first-model/sm_86/bin/llama-simple                      # 只能有 /usr/lib 和 /System 的東西
test/card/kill-client.sh --dry-run --run-model                   # 完整計畫，這一步什麼都不會執行
```

`link-llama.sh` 必須印出 `coverage: all 84 cuda*/cublas* symbols libggml-cuda.a needs are defined by the shim`。
`build/sm86` 一定要用 `SHIM_ARCH=sm_86`：預設是 sm_120（5090），3060 跑不了。
後面兩項腳本自己也會查，不符就在連上任何東西之前拒絕：binary 裡的 build id 必須等於這個 worktree 的 `git describe`
（真 socket 上 worktree 不能有未 commit 的改動，`KC_BIN` 指到別的 binary 也一樣要相符），binary 裡的 CUDA 機器碼必須全是 sm_86。

## 指令

```sh
ICUDAD_REAL_CARD_OK=1 ICUDAD_REAL_READONLY_OK=1 test/card/kill-client.sh --owner-present --run-model
```

用戶端實際執行的是（run.log 第 3 步會印出完整一行）：

```
env -u <呼叫端環境裡每一個 TINYNV_*、ICUDA_*、ICUDAD_* 變數> \
  TINYNV_FW_DIR="${ICUDA_FW_DIR:-$PWD/build/firmware}" \
  TINYNV_SOCKET=/tmp/icuda-card.XXXXXX/icudad.sock TINYGPU_APP=/nonexistent/icuda-card-test/TinyGPU \
  <setsid> build/first-model/sm_86/bin/llama-simple -m "$PWD/models/qwen2.5-0.5b-instruct-q8_0.gguf" -ngl 99 -n 32 "The capital of France is"
```

`KC_MODEL` 只是在需要別的既有模型時才用的 override；腳本不會下載到 override 路徑。預設模型不存在時，第一次真正執行會在碰卡或 detach 前以前景執行 `toolchain/fetch-model.sh`；檔案存在時則先驗證 size 與 SHA-256，錯誤即拒絕。

用戶端的環境是洗過的：呼叫端的 `TINYNV_*`、`ICUDA_*`、`ICUDAD_*` 全部拿掉（例如 `TINYNV_ARCH_CHECK=0`、
`TINYNV_REASSERT_BME=0`、`ICUDA_NULL_DEVICE` 都進不去），只給 `TINYNV_FW_DIR`、`TINYNV_SOCKET`、`TINYGPU_APP` 三個。
`TINYNV_SOCKET` 指的是 icudad 的私有 socket，不是 `${TMPDIR}tinygpu.sock`；只有 icudad 連真伺服器。
token 數可以用 `KC_TOKENS` 調整（預設 32）。用戶端最長 300 秒（`KC_CLIENT_TIMEOUT_S`）。

## 什麼算 PASS

`VERDICT: PASS (first model: N tokens decoded on the card ...)`，exit 0。腳本要求的條件：

1. 卡的清除：icudad 對用戶端做了驗證過的清除，SIGTERM 時再清一次並 exit 0，直接讀卡 bit 2 已清，preflight OK，
   kernel 沒有 DART 錯誤行，**TinyGPU 的 pid 沒變**，用戶端 exit 0，而且它透過 icudad 寫過 bus master on。
2. 是對的卡：探測時讀到的 vendor_device 必須是 RTX 3060（GA106：0x2503、0x2504、0x2544；GA104：0x2487），否則腳本停掉
   icudad（驗證過的清除）、不啟動用戶端就拒絕。`client.err` 的裝置行必須是 `Device 0: GA106 (sm_86), compute capability 8.6, ...`
   （晶片名照探測結果）。
3. 模型真的跑在卡上：`offloaded 25/25 layers to GPU`，沒有 `failed to initialize CUDA`，也沒有 `[icudart] no GPU`。
   llama.cpp 在 CUDA 起不來時會改用 CPU，照樣 exit 0、照樣生出通順的句子，所以只看 exit 和文字會把失敗當成功。
4. 跑的是這份程式：`[icudart] libicuda build icuda <commit>` 必須等於這個 worktree 的 `git describe`。
5. 每個要求的 token 都生出來了：`decoded 32 tokens`（等於 `-n`），而且 llama.cpp 自己的 `prompt eval time` 那行在、
   `eval time` 那行是 31 runs（第一個 token 來自 prompt eval）。模型提早吐出結束 token 也算 FAIL，看 `text (card)`。

**文字通不通順由 owner 判斷。** `==== result ====` 區塊並排印出 `text (card)` 和 `text (CPU reference)`。
CPU 參考在這台 Mac 上是：

> The capital of France is Paris. It is the largest city in Europe and the second largest city in the world. It is located in the center of the French Alps, in the south

（內容事實不對沒關係，這是 0.5B 模型。）卡上用的是 greedy 取樣，前面幾個字通常和 CPU 一樣，後面因為浮點運算順序不同可能分岔。
要看的是：句子是英文、文法通順、和 prompt 有關。亂碼、重複同一個 token（例如 `_EXISTS_EXISTS...`，那是 null 模式的樣子）
或全是空白，就算 VERDICT 是 PASS 也要當成失敗回報。

`result` 區塊的 `build:` 那行會寫 `[icudart] libicuda build icuda <commit>`，腳本已經比對過，也可以和開跑前記下的 commit 對一下。

## 失敗時

**畫面凍結、panic、OPERATOR STEPS、`icudad ... is GONE`、`!!!!! BUS MASTER IS ON`**：完全照
`docs/card-fault-test.zh-TW.md` 的「出事時」處理。一次性清除在 worktree 根目錄執行 `ICUDA_BMCLEAR_REAL_OK=1 ./build/icuda-bmclear --real`（OPERATOR STEPS 也會印出確切路徑）。

**VERDICT: FAIL，但卡已經清乾淨**（`icudad's clear` 是 `bus master off`、直接讀卡 bit 2 已清、preflight OK、pid 沒變）：
卡是安全的，問題在用戶端。依括號裡的原因看 `<run dir>/client.err`：

- `the crash handler is not installed for SIG...`：程序裡有訊號裝不上 libicuda 的處理器，libicuda 就不開卡（在 bus master
  之前拒絕，`test_crash_gate`）。回報那一行。舊的訊息 `the crash handler could not be installed, so the card is not opened: `
  （冒號後面是空的）代表 binary 是本分支修正前連結的，重新連結。
- `firmware ... is missing` 或 hash 不符：`TINYNV_FW_DIR` 指錯，或韌體檔變了。
- `this binary carries sm_120 code, which cannot run on ...`：用到了 sm_120 的 build，用 `build/sm86` 重新連結。
  `architecture ... is not one this driver knows`：讀到的卡不是 3060（或讀錯了），回報那一行。
- `libtinynv: boot stage failed: ...`、`GPU LOST`、`session LOST`：開卡途中失敗。記下那一行和 `icudad.log` 裡 client 2 那一段，
  不要直接重跑；先回報，由 main session 決定。
- `CUDA error` 加上 llama.cpp 的 backtrace（exit 134）：開卡成功但某個 CUDA 呼叫失敗。保留 `client.err`，回報出錯的函式。

**INCONCLUSIVE（exit 2）**：用戶端沒有開過 bus master，代表卡根本沒被用到（通常是開卡前就失敗）。看 `client.err` 的第一個錯誤。
不要只是重跑：同樣的原因會再出現一次。

重跑前一律先跑 iCuda 的 `sh tools/preflight.sh`，確認 VERDICT OK、TinyGPU 的 pid 還是同一個。

## 已經在 mock 上排練過的

- `make test-card-mock` 第 21 組：用一個假的 llama-simple（印出 llama.cpp 的裝置行，再用 card_fakeclient 開 bus master、跑完、關掉）
  跑 `--run-model`。全部條件都對的情況 PASS，而且呼叫端塞的 `TINYNV_ARCH_CHECK=0` 等變數沒有進到用戶端。每次只改一件事、
  必須 FAIL 的：CPU fallback、32 個只生出 1 個、`eval` runs 對不上、沒有 perf 行、沒有 build 行、別的 build、RTX 5090 的裝置行、
  sm_120 的裝置行、tinynv-null、0/0 offload。沒開 bus master 判 INCONCLUSIVE。探測到 5090 的 id：停掉 icudad 並拒絕，不啟動用戶端。
  `KC_BIN` 指到 build id 不對的、或含 sm_120 機器碼的 binary：連上任何東西之前就拒絕。找不到韌體也一樣。
- 真正的 `build/first-model/sm_86/bin/llama-simple` 透過 icudad 跑在 mock_tg 上（假的 `${TMPDIR}tinygpu.sock`）：mock 不是 GPU，
  開卡在讀架構時失敗（mock 的 BOOT_42 是假的），session 留著 bus master on 結束，icudad 讀到 `0x0006`、寫回 `0x0002`、讀回確認，
  腳本判 FAIL（client exit 134、沒有裝置、沒有 offload）。這證明失敗路徑上 icudad 會把卡清乾淨，以及腳本不會把它當成 PASS。

沒有排練到的：真的 GSP 開卡、模型上傳、kernel 在卡上的結果。目前也沒有開卡流程的 replay trace（`pci_replay` 需要一份錄好的
session，iCuda 還沒錄過），所以開卡這一段只有真卡能驗。
