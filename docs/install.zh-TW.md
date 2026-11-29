# 從零安裝指南

本指南從一台裸機 Mac 開始，走完到「在 eGPU 上跑出第一個模型」的全部步驟。每一步都有驗證方式；任何一步失敗就停下來，不要跳過。

最後更新：2026-11-24。在 Mac15,9（M3 Max）+ macOS 15.5 + RTX 3060（GA106）上驗證。

## 0. 硬體

| 項目 | 需求 |
|---|---|
| Mac | Apple Silicon（M1/M2/M3/M4），Thunderbolt/USB4 埠 |
| eGPU 外接盒 | Thunderbolt 外接盒（已測：Razer Core X V2） |
| NVIDIA 顯示卡 | GA10x Ampere（已測：RTX 3060 GA106）。Ada 和 Blackwell 的韌體已釘選但尚未卡測 |

插上外接盒，在「系統資訊 → Thunderbolt」確認看到裝置。

## 1. 安裝 TinyGPU

iCuda 目前透過 [TinyGPU](https://github.com/tinygrad/tinygpu_releases) 的 DriverKit 擴展跟顯示卡溝通。

1. 從 tinygpu_releases 下載 `TinyGPU.app`，放到 `/Applications/`。
2. 開啟一次讓系統載入 dext，然後在「系統設定 → 一般 → 登入項目與擴充功能 → 驅動程式擴充功能」允許 `org.tinygrad.tinygpu.driver2`。
3. 驗證：

```sh
ioreg -c IOPCIDevice -r -d 1 | grep -A2 '"vendor-id"' | head -6
# 應該看到 vendor-id 0x10de（NVIDIA）
```

## 2. 安裝軟體依賴

```sh
# Homebrew（如果還沒有）
/bin/bash -c "$(curl -fsSL https://raw.githubusercontent.com/Homebrew/install/HEAD/install.sh)"

# LLVM 23（iCuda 的 host CUDA 編譯器）
brew install llvm

# Docker Desktop（nvcc 在容器裡跑；不需要 NVIDIA 驅動）
# 從 https://www.docker.com/products/docker-desktop/ 下載安裝

# 驗證版本
/opt/homebrew/opt/llvm/bin/clang --version   # 需要 major 23
docker --version                              # 需要 Docker Engine
```

LLVM 只用 Homebrew 的；**不要**裝 CUDA Toolkit 或 NVIDIA 驅動——全部由 Docker 裡的釘選映像提供。

## 3. 拉取 CUDA Docker 映像

這是整個 build 唯一的大型下載（約 7 GB）。拉完之後 build 全程離線。

```sh
docker pull --platform linux/arm64 \
  nvidia/cuda@sha256:b7ae301dea2c162444795462ce17a05f6a516e5a75944b57af5b88540a1a2266
```

驗證：

```sh
docker image inspect \
  nvidia/cuda@sha256:b7ae301dea2c162444795462ce17a05f6a516e5a75944b57af5b88540a1a2266 \
  --format '{{.Os}}/{{.Architecture}} {{.Id}}'
# 應該印出 linux/arm64 sha256:eeb4252f...（或 sha256:b7ae301d... 取決於儲存後端）
```

## 4. Clone 並設定

```sh
git clone https://github.com/suzuke/icuda.git
cd icuda
```

初始化 CUDA 標頭和 shim cubin（從本機的 Docker 映像抽取，不連網）：

```sh
bash toolchain/setup.sh --with-tests
```

這會在 `build/cuda/` 下產生：
- `cuda-13/include/` — CUDA 13.0 標頭
- `shim-cubins/` — 4 個（sm_86）或 8 個（all）shim cubin
- `driver-fixtures/` — 驅動測試用的 fixture 檔案

驗證：

```sh
bash toolchain/verify-cubins.sh
# 應該印出 "N of N cubins match"
```

## 5. Build 驅動和代理

```sh
nice -n 19 make -j2
```

這會編譯 `libicuda`（驅動）、`icudad`（代理守護程式）、`icuda-supervise`（監督者）、`icuda-bmclear`（緊急清除工具），以及全部測試。

驗證（韌體還沒取時可以先跳過，到步驟 6 之後再回來）：

```sh
ICUDA_FW_DIR="$PWD/build/firmware" nice -n 19 make -j2 gate
```

`make gate` 跑離線測試、mock 卡測、sanitizer 和靜態分析。在第一個失敗停下。正常通過約需 5–10 分鐘。沒有韌體時 gate 會立刻失敗；取得韌體（步驟 6）之後再跑即可。

## 6. 取得韌體

韌體是 NVIDIA 的 GSP-RM 映像，不進 git。

```sh
# 從網路下載（約 64 MB）
bash toolchain/fetch-firmware.sh --dest "$PWD/build/firmware"

# 或者，從本機已有的韌體目錄複製（不連網）：
bash toolchain/fetch-firmware.sh --dest "$PWD/build/firmware" \
  --from /path/to/existing/firmware
```

只需要你的卡的 chip family：

```sh
# 只下載 GA10x（RTX 3060 等）
bash toolchain/fetch-firmware.sh --dest "$PWD/build/firmware" --chip ga102
```

驗證：

```sh
bash toolchain/fetch-firmware.sh --dest "$PWD/build/firmware" --verify
```

## 7. 取得模型

```sh
# 從 Hugging Face 下載 Qwen2.5-0.5B（約 644 MB，apache-2.0）
bash toolchain/fetch-model.sh

# 或者，從本機已有的模型檔複製：
bash toolchain/fetch-model.sh --from /path/to/qwen2.5-0.5b-instruct-q8_0.gguf
```

腳本會驗 SHA-256，不符就拒絕。

## 8. Build CUDA 程式（pipeline）

這一步用 Docker 裡的 nvcc 編譯 208 個 ggml-cuda translation unit，然後連結 llama.cpp。第一次約 15–20 分鐘。

```sh
# 取得 llama.cpp（釘選版本 401563f10）
bash toolchain/fetch-llama.sh          # 從 GitHub clone（需要網路），或
bash toolchain/fetch-llama.sh --from /path/to/existing/llama.cpp  # 從本機 git repo 複製

# 為 RTX 3060 另外 build sm_86 的三個 archive 到 build/sm86
nice -n 19 make -j2 B=build/sm86 SHIM_ARCH=sm_86 \
  build/sm86/libicuda.a build/sm86/libicudart.a build/sm86/libicublas.a

# 跑完整 pipeline（驅動庫位置在 build/sm86）
export ICUDA_LIB_DIR="$PWD/build/sm86"
nice -n 19 bash toolchain/pipeline.sh \
  --arch sm_86 \
  --llama "$PWD/third_party/llama.cpp" \
  cubins headers llama ggml reg link
```

步驟 5 的 `make -j2` 用預設的 `SHIM_ARCH=sm_120`，嵌進 `libicudart.a`、`libicublas.a` 的是 sm_120 的 cubin，3060 跑不了。
pipeline 的連結步驟只拿 `ICUDA_LIB_DIR` 裡的 archive 來連結，不檢查它們嵌的 cubin 架構，所以要另外用 `SHIM_ARCH=sm_86` build 到 `build/sm86`。

（這一段是 2026-11-25 依 `docs/first-model.zh-TW.md` 已上卡的做法對照程式碼改的，尚未在乾淨機器上實際走過。）

`--arch` 依照你的卡：

| 卡 | arch |
|---|---|
| RTX 3060/3070/3080/3090（GA10x） | `sm_86` |
| RTX 4060/4070/4080/4090（AD10x） | `sm_89` |

Ada（sm_89）沒有自己的 shim cubin；要給 Ada 用得手動設 `SHIM_ARCH=sm_86`。這個組合沒有建過也沒有跑過的記錄。

注意：`llama-server` 需要在 cmake 階段下載 UI 資源（需要網路）。`llama-simple`、`llama-bench` 和 `test-backend-ops` 不需要額外下載。

驗證：

```sh
ls build/cuda/sm_86/bin/
# 應該看到 llama-simple, llama-bench, test-backend-ops（有網路的話也有 llama-server）
```

## 9. 安裝 LaunchAgent（推薦）

這會安裝一個使用者層級的常駐服務：`icuda-supervise` 監督 `icudad`，`icudad` 擁有 TinyGPU 連線並管理匯流排主控。

```sh
# 寫入 plist 和複製執行檔到 ~/.local/
bash launchd/install.sh \
  --i-understand-this-writes-a-launch-agent \
  --prefix "$HOME/.local" \
  --own-server

# 載入（需要卡在手邊）
launchctl bootstrap "gui/$(id -u)" \
  "$HOME/Library/LaunchAgents/local.icuda.icudad.plist"
```

驗證：

```sh
launchctl print "gui/$(id -u)/local.icuda.icudad"
# 應該看到 state = running

tail -20 ~/Library/Logs/icuda/icudad.log
# 應該看到 "listening" 和 clear verified
```

停止服務：

```sh
launchctl bootout "gui/$(id -u)/local.icuda.icudad"
```

## 10. 跑第一個模型

確認服務在跑。最短的路是 repo 根目錄的 `icuda`：

```sh
./icuda doctor                  # 就是 tools/preflight.sh，最後一行要是 VERDICT: OK
./icuda run build/cuda/sm_86/bin/llama-simple \
  -m models/qwen2.5-0.5b-instruct-q8_0.gguf -p "The capital of France is" -n 32
```

`icuda run` 會先檢查：程式是可執行的檔案、服務的 socket 存在、`build/firmware` 存在、preflight 最後一行是
`VERDICT: OK`（`--no-preflight` 只跳過 preflight 這一項）。通過後用 `nice -n 19` 跑你的程式，並帶上
`TINYNV_SOCKET`、`TINYNV_FW_DIR`、`TINYGPU_APP`，參數原封不動傳給程式。自己 build 的程式也一樣：`./icuda run ./your-program`。

想在任何目錄都能打 `icuda`，就在一個已經在 PATH 裡的目錄放一個符號連結，例如
`ln -s "$PWD/icuda" ~/bin/icuda`；它會沿著連結找到 repo。`quiesce`、`smi`、`install` 還沒寫。
`icuda` 用 stub 測過（`test/icuda-cli-test.sh`），並在 2026-11-29 於卡上跑過一次（GA106，main `727bb9d`，紀錄在
`~/icuda-card-logs/icuda-cli/20261129-210158`）：`icuda doctor`、`icuda run`（跑 `llama-simple`）、`icuda sd`。
`icuda serve` 和 `icuda bench` 還沒透過 `icuda` 在卡上跑過。

不用 `icuda` 的寫法（這樣不會先跑 preflight，也沒有 `nice -n 19`）：

```sh
TINYNV_SOCKET="$HOME/Library/Application Support/icuda/icudad.sock" \
TINYNV_FW_DIR="$PWD/build/firmware" \
  build/cuda/sm_86/bin/llama-simple \
  -m models/qwen2.5-0.5b-instruct-q8_0.gguf \
  -p "The capital of France is" \
  -n 32
```

預期：模型載入、25 層 offload 到 "GA106 (sm_86)"，然後輸出 32 個 token。如果結果開頭是「Paris」，就對了。

效能參考（RTX 3060, 0.5B q8_0）：約 250–300 t/s eval。

## 11. 本機 OpenAI 相容伺服器（選用）

步驟 8 有 build 出 `llama-server` 的話，可以用 `examples/llama-server/serve.sh` 在卡上開一個只聽 127.0.0.1 的伺服器。
`./icuda serve start`、`./icuda serve stop` 等會把參數原封不動交給這支腳本，效果一樣：

```sh
examples/llama-server/serve.sh start     # 先跑 preflight，等 /health 回 200
examples/llama-server/serve.sh test      # 送一個 chat 請求，印出回答和 tokens/s
examples/llama-server/serve.sh status
examples/llama-server/serve.sh stop      # 只送一次 SIGTERM 給記錄的 pid
```

用戶端的 base URL 是 `http://127.0.0.1:8080/v1`。同一時間只能有一個 `start`（有鎖）。伺服器在跑的時候，不要再開其他 GPU 程式。
這支腳本在卡上跑過一次（2026-11-29，0.5B 模型：啟動、測試、狀態、閒置時停止）。哪些情況有測過、哪些沒有，見 [examples/llama-server/README.md](../examples/llama-server/README.md)。

## 12. 產生圖片：stable-diffusion.cpp 的 sd-cli（選用）

需要先完成步驟 8（sd-cli 沿用那次 pipeline 產生的 `libggml-cuda.a` 和 `ggml-backend-reg.cuda.o`，不用再跑 Docker）。

```sh
# 取得 stable-diffusion.cpp（釘選版本 59c23bce），ggml 會連到 third_party/llama.cpp/ggml
bash toolchain/fetch-sd.sh          # 從 GitHub clone（需要網路），或
bash toolchain/fetch-sd.sh --from /path/to/existing/stable-diffusion.cpp  # 從本機 git repo 複製

# build CPU 版的 sd-cli，再和 iCuda 的庫連結成 build/cuda/sm_86/bin/sd-cli
export ICUDA_LIB_DIR="$PWD/build/sm86"
nice -n 19 bash toolchain/sd.sh --arch sm_86 --jobs 2

# 在卡上產生一張圖（SD 1.5 模型檔要自己準備，預設路徑 models/sd/v1-5-pruned-emaonly.safetensors）
examples/sd/run.sh                  # 或 ./icuda sd（同一支腳本，參數原封不動）
```

`sd.sh` 會套用 `toolchain/patches/` 裡的 patch（stable-diffusion.cpp 才能用 llama.cpp 的 ggml 編譯）。以下情況它會拒絕：checkout 不在釘選版本；`ggml` 不是連到釘選、沒有修改的 llama.cpp 頂層的 `ggml`，或那個 `ggml` 裡有未追蹤的檔案；checkout 裡（`ggml` 和 build 目錄以外）有未追蹤的檔案；工作目錄和釘選版本比，既不是完全相同，也不是剛好等於套上這個 patch 的結果。`--sd`、`--build` 接受任何路徑，只有 `fetch-sd.sh` 會限制在 `third_party` 裡。
在卡上只跑過一種設定，各一次（2026-11-29：SD 1.5、512x512、4 步、txt2img）。結果、限制和比對方法見 [examples/sd/README.md](../examples/sd/README.md)。

## 故障排除

| 問題 | 原因 | 解法 |
|---|---|---|
| `setup.sh` 說找不到映像 | Docker 映像沒拉，或 ID 不符 | 回到步驟 3 |
| `make gate` 韌體相關測試失敗 | 沒有韌體或 `ICUDA_FW_DIR` 沒設 | 設 `ICUDA_FW_DIR="$PWD/build/firmware"` 或不管（gate 會報 reduced pass） |
| pipeline link 失敗 "ICUDA_LIB_DIR" | 沒設環境變數 | `export ICUDA_LIB_DIR="$PWD/build/sm86"`（先照步驟 8 build 出 `build/sm86` 的三個 archive） |
| `llama-simple` 說 "no GPU: null device" | socket 路徑錯或服務沒跑 | 檢查 `TINYNV_SOCKET` 和 `launchctl print` |
| "this binary carries sm_120 code" | cubin arch 和卡不符：pipeline 的 `--arch` 不對，或 `ICUDA_LIB_DIR` 指到預設 `SHIM_ARCH=sm_120` build 的 archive | pipeline 的 `--arch` 要和你的卡相符（RTX 3060 用 `sm_86`），`ICUDA_LIB_DIR` 指到用 `SHIM_ARCH=sm_86` build 的 `build/sm86` |
| DART fault / panic | 匯流排主控沒被清除 | 不要繞過 icudad 直接跟 TinyGPU 溝通 |
| `sh tools/preflight.sh` 印出 `VERDICT: ABORT`，原因是 `a new dext instance since the record`（例如重開機後） | dext 實例比上次的記錄新。每次開機都會起新的 dext 實例；同一次開機內出現，代表卡重新列舉過。括號裡會寫是哪一種 | 先由人確認原因（為什麼重開機、卡有沒有被重插）。沒問題才跑 `sh tools/dart-stale.sh --clear`，然後再跑一次 preflight |
| preflight 說 `DART error data ABSENT but a snapshot exists`，ABORT 原因是 `nub re-enumerated since the DART snapshot` | 記下 DART 快照之後，nub 重新列舉過 | 先由人看過，再跑 `sh tools/dart-stale.sh --clear`，然後再跑一次 preflight。`--clear` 會刪掉 DART 快照和 dext 實例記錄。dext 實例記錄會在下一次 preflight 自動重新記錄；DART 快照不會，只有 `sh tools/dart-stale.sh "<原因>"` 才會寫。只在 preflight 自己要求時才跑；原因是 `new DART error data` 時不要跑 |
| `sh tools/preflight.sh` 印出 `VERDICT: ABORT`，原因是 `N dext instances in this boot: reboot the Mac before any GPU step or replug` | 這次開機內累積了 5 個以上 dext 實例（每次卡斷線重新列舉都會洩漏一個舊實例，upstream tinygpu_releases#2 回報第 8 次就 kernel panic）。2 到 4 個時只印 `WARNING` 不 ABORT | 重開 Mac，不要先重插或重開外接盒。`dart-stale.sh --clear` 清不掉這個原因，只有重開機會 |

## Tensor unlock（選用，GPL-2.0-only）

GA10x 消費級卡的 tensor core 被韌體限速。tensor unlock 用 SEC2 exploit 解除限制。2026-11-18 在測試機的 RTX 3060 上以 macuda
實測 FP16 GEMM 的速度比：4096³ 為 1.45 倍、8192³ 為 1.44 倍、2048³ 為 1.10 倍。iCuda 移植後的版本（`TENSOR_UNLOCK=1`）還沒有上卡的記錄。

```sh
# 只 build libicuda（含 tensor unlock）
nice -n 19 make -j2 B=build/tensor TENSOR_UNLOCK=1 libicuda

# shim 不受 tensor unlock 影響，從步驟 8 的 build/sm86 複製過來即可
cp build/sm86/libicudart.a build/sm86/libicublas.a build/tensor/
```

pipeline link 時用 `ICUDA_LIB_DIR="$PWD/build/tensor"` 即可。執行時設 `TINYNV_TENSOR_UNLOCK=1`。

注意：這是 GPL-2.0-only 授權，預設 build 不包含。
