# 從零安裝指南

English version: [install.md](install.md)。兩個版本保持同步。

本指南從一台裸機 Mac 開始，走完到「在 eGPU 上跑出第一個模型」的全部步驟。每一步都有驗證方式；任何一步失敗就停下來，不要跳過。

最後更新：2026-11-30。在 Mac15,9（M3 Max）+ macOS 15.5 + RTX 3060（GA106）上驗證。

2026-11-30 從 GitHub 重新 clone（main `c78013a`），在作者那台依賴早就裝好的機器上照本指南走過一次：步驟 3 的驗證、步驟 4–8，以及步驟 12 到 build 出 `sd-cli` 為止。韌體、模型、llama.cpp 和 stable-diffusion.cpp 都是真的連網下載。那次走出來的問題已經改進本指南：步驟 1 舊的 ioreg 檢查在正常機器上也找不到卡，現在的兩個指令是之後在同一台機器上跑過的；步驟 5 的 `make gate` 一開始因為四個測試失敗而停下，修好之後在同一份 clone（main 加上這些修正）裡以 `gate: PASS (reduced: ...)` 結束。步驟 2 的安裝和步驟 3 的 `docker pull` 沒有重做（工具和映像本來就在）。步驟 9–11 那次沒有執行；它們更早之前在卡上驗證過，日期寫在各步驟裡。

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
ioreg -c IOPCIDevice -r -d 1 | grep '"vendor-id" = <de100000>'
# 至少要有一行 "vendor-id" = <de100000>：這是 NVIDIA 的 0x10de，ioreg 用 little-endian 的位元組印出來。
# 測試機的 RTX 3060 印兩行（顯示卡本身和它的音訊功能）。

ioreg -r -n tinygpu -d 1 | grep '"CFBundleIdentifier" ='
# 應該印出 "CFBundleIdentifier" = "org.tinygrad.tinygpu.driver2"
```

第一個指令確認卡在 PCI 上被列舉出來，第二個確認 TinyGPU 的 dext 已經接上卡。任何一個什麼都沒印，就回頭檢查外接盒和擴充功能的允許。

## 2. 安裝軟體依賴

```sh
# Xcode Command Line Tools（git、make、cc、python3 等；Homebrew 的安裝程式發現沒裝時也會自己裝）
# 已經有的話 xcode-select -p 會印出一個路徑（例如 /Library/Developer/CommandLineTools），就不用再裝
xcode-select -p || xcode-select --install

# Homebrew（如果還沒有）
/bin/bash -c "$(curl -fsSL https://raw.githubusercontent.com/Homebrew/install/HEAD/install.sh)"

# LLVM 23（iCuda 的 host CUDA 編譯器）和 cmake（步驟 8、12 build llama.cpp 和 stable-diffusion.cpp 用）
brew install llvm cmake

# Docker engine（nvcc 在容器裡跑；不需要 NVIDIA 驅動），例如 Docker Desktop：
# https://www.docker.com/products/docker-desktop/

# 驗證版本
/opt/homebrew/opt/llvm/bin/clang --version   # 需要 major 23
cmake --version
docker --version                              # 需要 Docker Engine
```

LLVM 只用 Homebrew 的；**不要**裝 CUDA Toolkit 或 NVIDIA 驅動——全部由 Docker 裡的釘選映像提供。
其他用到的指令（curl、shasum、perl、plutil、xxd）macOS 本身就有；`hf` 和 git-lfs 用不到。

Docker：2026-11-30 重走時用的是 OrbStack 提供的 Docker engine（`docker context show` 印 `orbstack`，Docker 29.4.0）。
Docker Desktop 同樣提供 `docker` 指令，但這次沒有用它測。不管用哪一個，`docker` 指令都要在 PATH 上。
如果 PATH 上有 Apple 的 `container` 指令，toolchain 會優先選它（`toolchain/container-runtime.sh`），然後以
`Apple 'container' is untested with this pipeline` 拒絕（`toolchain/lib.sh`）。這時先 `export CONTAINER_RUNTIME=docker` 再跑。

需要連網的地方：Xcode Command Line Tools、Homebrew 和 Docker 的安裝；步驟 3 的映像（Docker Hub）；步驟 4 的 clone 和步驟 8、12 的原始碼（github.com）；
步驟 6 的韌體（gitlab.com）；步驟 7 的模型和步驟 8 的 `llama-server` 網頁介面（huggingface.co）。

## 3. 拉取 CUDA Docker 映像

這是最大的一筆下載（約 7 GB）。拉完之後，用到 nvcc 的步驟都在本機的容器裡跑（`--network=none`），不再下載；其他要連網的步驟見步驟 2 最後的清單。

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
- `shim-cubins/` — 8 個 shim cubin（sm_86 和 sm_120 各 4 個；`setup.sh` 一律兩種都做）
- `driver-fixtures/` — 驅動測試用的 fixture 檔案

驗證：

```sh
bash toolchain/verify-cubins.sh
# 應該印出 "verify-cubins: 8 of 8 cubins match ..."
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

`make gate` 依序跑 `all`、`test`（含 `test-toolchain`）、`test-card-mock`、`test-asan`、`analyze`，也就是離線測試、mock 卡測、sanitizer 和靜態分析，在第一個失敗停下（`toolchain/gate.sh`）。

韌體：上面的指令設了 `ICUDA_FW_DIR`，gate 只檢查這個目錄存在。目錄不存在時，它印出 `gate: firmware directory missing`，然後以 `gate: FAILED at firmware` 結束，一個測試都不跑。沒設 `ICUDA_FW_DIR` 時，gate 改用 `build/firmware`，並先跑 `fetch-firmware.sh --verify`（檢查全部 chip），沒通過一樣以 `FAILED at firmware` 結束。所以先做完步驟 6 再跑。另外，`test` 裡的韌體測試要 gb202 的兩個映像（`libicuda/test/drv/test_fw.c`），所以步驟 6 要抓全部 chip。

`analyze` 用 PATH 上的 `clang`。已知問題清單（`libicuda/test/drv/analyze-baseline-*.txt`）和測試機上的 Apple clang 17 相符；如果你把
Homebrew 的 `/opt/homebrew/opt/llvm/bin` 放到 PATH 前面，LLVM 23 的分析器會把清單上的一項報成不同的名稱，`analyze` 就會失敗
（2026-11-30 實際碰到過）。跑 gate 時讓 `clang` 是 `/usr/bin/clang`。

時間：2026-11-30 在 M3 Max 上，機器負載約 9–12 時，完整跑一次約 30 分鐘。

結尾的 `gate: summary` 先列出每一步的結果，再列出沒跑的選用項目。照本指南第一次安裝時，下面幾行都會出現，屬於正常：

- `gate: boot-trace replay: not run (ICUDA_TRACE unset)`：要一份錄好的 boot trace
- `gate: test_global: not run (ICUDA_NV_FIXTURES)` 和 `gate: test_thread_limit: not run (ICUDA_NV_FIXTURES)`：要從 NVIDIA 函式庫抽出的檔案
- `gate: cubin corpus: not run (ICUDA_CUBIN_CORPUS)` 和 `gate: reference image: not run (ICUDA_NORM_CUBIN)`
- `gate: 12.8 fixtures: 5 missing (...)`：選用的 CUDA 12.8 fixture，`setup.sh` 不會產生

這些輸入怎麼提供，見 [docs/build.md](build.md)。依 `toolchain/gate.sh`，全部通過時最後一行是 `gate: PASS (reduced: boot-trace replay not run — ICUDA_TRACE unset; missing 5 CUDA 12.8 fixtures)`；要有 boot trace 才會是 `gate: PASS (full)`。

## 6. 取得韌體

韌體是 NVIDIA 的 GSP-RM 映像，不進 git。

```sh
# 從網路下載全部 chip 的映像（10 個檔，約 64 MB，從 gitlab.com 的 linux-firmware）
bash toolchain/fetch-firmware.sh --dest "$PWD/build/firmware"

# 或者，從本機已有的韌體目錄複製（不連網）：
bash toolchain/fetch-firmware.sh --dest "$PWD/build/firmware" \
  --from /path/to/existing/firmware
```

驗證：

```sh
bash toolchain/fetch-firmware.sh --dest "$PWD/build/firmware" --verify
# 最後一行應該是 "fetch-firmware: all 10 image(s) under .../build/firmware match their pins"
```

`--chip ga102` 可以只抓 GA10x 的 4 個檔，但省不了多少：最大的 `gsp-570.144.bin`（63.6 MB）是三個 chip family 共用的，
所以只抓 ga102 也有 63.7 MB，全部是 64.2 MB（`toolchain/firmware.manifest`）。只抓 ga102 的話，驗證也要加 `--chip ga102`
（不加會以 `6 image(s) missing or wrong` 失敗），而且步驟 5 的 gate 過不了（原因見步驟 5）。建議直接全部抓。

## 7. 取得模型

```sh
# 從 Hugging Face 下載 Qwen2.5-0.5B（約 644 MB，apache-2.0）
bash toolchain/fetch-model.sh

# 或者，從本機已有的模型檔複製：
bash toolchain/fetch-model.sh --from /path/to/qwen2.5-0.5b-instruct-q8_0.gguf
```

腳本會驗 SHA-256，不符就拒絕。

## 8. Build CUDA 程式（pipeline）

這一步用 Docker 裡的 nvcc 編譯 208 個 ggml-cuda translation unit，然後連結 llama.cpp。2026-11-30 重走時（`--jobs 2`，機器同時有其他負載）整個 pipeline 約 21 分鐘，其中 208 個 TU 約 18 分鐘。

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
  --jobs 2 \
  cubins headers llama ggml reg link
```

`--jobs 2` 讓 cmake 最多同時跑兩個編譯、nvcc 容器最多同時兩個，和本指南其他 build 的 `-j2` 一致。不加的話 `pipeline.sh` 預設是 8。

步驟 5 的 `make -j2` 用預設的 `SHIM_ARCH=sm_120`，嵌進 `libicudart.a`、`libicublas.a` 的是 sm_120 的 cubin，3060 跑不了。
pipeline 的連結步驟只拿 `ICUDA_LIB_DIR` 裡的 archive 來連結，不檢查它們嵌的 cubin 架構，所以要另外用 `SHIM_ARCH=sm_86` build 到 `build/sm86`。

（這一段是 2026-11-25 依 `docs/first-model.zh-TW.md` 已上卡的做法對照程式碼改的；2026-11-30 在新 clone 上照著走過一次，四個執行檔都有 build 出來。）

`--arch` 依照你的卡：

| 卡 | arch |
|---|---|
| RTX 3060/3070/3080/3090（GA10x） | `sm_86` |
| RTX 4060/4070/4080/4090（AD10x） | `sm_89` |

Ada（sm_89）沒有自己的 shim cubin；要給 Ada 用得手動設 `SHIM_ARCH=sm_86`。這個組合沒有建過也沒有跑過的記錄。

注意：`llama-server` 的網頁介面是在 build 階段下載的（`cmake --build` 的 `llama-ui-assets` target，不是 configure），
從 huggingface.co 的 `ggml-org/llama-ui` 抓預先 build 好的檔案（2026-11-30 是 3.5 MB，有 SHA-256 檢查）。
依釘選版 llama.cpp 的 `scripts/ui-assets.cmake`，下載失敗只會印警告，`llama-server` 照樣 build 出來，只是沒有內嵌的網頁介面
（這個情況沒有實際走過）。`llama-simple`、`llama-bench` 和 `test-backend-ops` 不需要額外下載。

驗證：

```sh
ls build/cuda/sm_86/bin/
# 應該看到 llama-bench, llama-server, llama-simple, test-backend-ops
```

## 9. 安裝 LaunchAgent（推薦）

這會安裝一個使用者層級的常駐服務：`icuda-supervise` 監督 `icudad`，`icudad` 擁有 TinyGPU 連線並管理匯流排主控。

```sh
# 寫入 plist 和複製執行檔到 ~/.local/
bash launchd/install.sh \
  --i-understand-this-writes-a-launch-agent \
  --prefix "$HOME/.local" \
  --own-server \
  --enable-cold-helper

# 載入（需要卡在手邊）
launchctl bootstrap "gui/$(id -u)" \
  "$HOME/Library/LaunchAgents/local.icuda.icudad.plist"
```

`--own-server` 讓 supervisor 自己啟動 TinyGPU 的 server；`--enable-cold-helper` 會多複製 `icuda-cold`，讓 icudad 在啟動時和每個程式結束後
檢查卡上是否還留著常駐的韌體，有就重設卡（細節見 [launchd/README.md](../launchd/README.md) 的 Optional cold helper）。
[docs/support.md](support.md) 列為已測的服務就是這兩個都開的設定（2026-11-23 在卡上驗證，見 launchd/README.md），測試機現在跑的也是它。這時 supervisor 的 grace 是 240 秒，
launchd 的 `ExitTimeOut` 是 410 秒；不加 `--enable-cold-helper` 時分別是 100 秒和 270 秒（`launchd/install.sh`）。

驗證：

```sh
launchctl print "gui/$(id -u)/local.icuda.icudad"
# 應該看到 state = running

grep -E 'listening on|bus master off|confirmed in' ~/Library/Logs/icuda/icudad.log | tail -5
# 剛啟動時應該看得到這幾行（... 是路徑和毫秒數）。
# 這是依 icudad/icudad.c 的原始碼寫的，沒有對照實際的 log：
#   icudad: listening on ...
#   icudad: clear: PCI_COMMAND read ...: bus master off
#   icudad: upstream session N confirmed in ... ms: the server is serving it, bus master read back off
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
`icuda` 用 stub 測過（`test/icuda-cli-test.sh`），並在 2026-11-29 於卡上跑過一次（GA106，main `727bb9d`）：
`icuda doctor`、`icuda run`（跑 `llama-simple`）、`icuda sd`。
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
| `make gate` 印出 `gate: FAILED at firmware` | 設了 `ICUDA_FW_DIR` 但目錄不存在；或沒設，而 `build/firmware` 沒通過全部 chip 的 `--verify` | 照步驟 6 抓全部 chip 的韌體，再用步驟 5 的指令跑。`gate: PASS (reduced: ...)` 則是正常結果，跟韌體無關（見步驟 5） |
| pipeline link 失敗 "ICUDA_LIB_DIR" | 沒設環境變數 | `export ICUDA_LIB_DIR="$PWD/build/sm86"`（先照步驟 8 build 出 `build/sm86` 的三個 archive） |
| `llama-simple` 說 "no GPU: null device" | socket 路徑錯或服務沒跑 | 檢查 `TINYNV_SOCKET` 和 `launchctl print` |
| "this binary carries sm_120 code" | cubin arch 和卡不符：pipeline 的 `--arch` 不對，或 `ICUDA_LIB_DIR` 指到預設 `SHIM_ARCH=sm_120` build 的 archive | pipeline 的 `--arch` 要和你的卡相符（RTX 3060 用 `sm_86`），`ICUDA_LIB_DIR` 指到用 `SHIM_ARCH=sm_86` build 的 `build/sm86` |
| DART fault / panic | 匯流排主控沒被清除 | 不要繞過 icudad 直接跟 TinyGPU 溝通 |
| `sh tools/preflight.sh` 印出 `VERDICT: ABORT`，原因是 `a new dext instance since the record`（例如重開機後） | dext 實例比上次的記錄新。每次開機都會起新的 dext 實例；同一次開機內出現，代表卡重新列舉過。括號裡會寫是哪一種 | 先由人確認原因（為什麼重開機、卡有沒有被重插）。沒問題才跑 `sh tools/dart-stale.sh --clear`，然後再跑一次 preflight |
| preflight 說 `DART error data ABSENT but a snapshot exists`，ABORT 原因是 `nub re-enumerated since the DART snapshot` | 記下 DART 快照之後，nub 重新列舉過 | 先由人看過，再跑 `sh tools/dart-stale.sh --clear`，然後再跑一次 preflight。`--clear` 會刪掉 DART 快照和 dext 實例記錄。dext 實例記錄會在下一次 preflight 自動重新記錄；DART 快照不會，只有 `sh tools/dart-stale.sh "<原因>"` 才會寫。`--clear` 只在 preflight 自己要求時才跑；原因是 `new DART error data` 時不要跑 |
| `sh tools/preflight.sh` 印出 `VERDICT: ABORT`，原因是 `N dext instances in this boot: reboot the Mac before any GPU step or replug` | 這次開機內累積了 5 個以上 dext 實例（每次卡斷線重新列舉都會洩漏一個舊實例，upstream tinygpu_releases#2 回報第 8 次就 kernel panic）。2 到 4 個時只印 `WARNING` 不 ABORT | 重開 Mac，不要先重插或重開外接盒。`dart-stale.sh --clear` 清不掉這個原因，只有重開機會 |

## Tensor unlock（選用，GPL-2.0-only）

GA10x 消費級卡的 tensor core 被韌體限速。tensor unlock 用 SEC2 exploit 解除限制。2026-11-18 在測試機的 RTX 3060 上以 macuda
實測 FP16 GEMM 的速度比：4096³ 為 1.45 倍、8192³ 為 1.44 倍、2048³ 為 1.10 倍。2026-12-01 iCuda 移植後的版本（`TENSOR_UNLOCK=1`）在同一張卡上重現：1.09 倍、1.46 倍、1.45 倍。

```sh
# 只 build libicuda（含 tensor unlock）
nice -n 19 make -j2 B=build/tensor TENSOR_UNLOCK=1 libicuda

# shim 不受 tensor unlock 影響，從步驟 8 的 build/sm86 複製過來即可
cp build/sm86/libicudart.a build/sm86/libicublas.a build/tensor/
```

pipeline link 時用 `ICUDA_LIB_DIR="$PWD/build/tensor"` 即可。執行時設 `TINYNV_TENSOR_UNLOCK=1` 打開；`=0` 清掉它的 enable bits；
沒設或空字串則不動 selector。預設 build 收到 `TINYNV_TENSOR_UNLOCK=1` 會在 boot 卡之前就拒絕。

注意：這是 GPL-2.0-only 授權，預設 build 不包含。
