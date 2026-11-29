# llama-server on iCuda

Run llama.cpp's OpenAI-compatible server on the card, check it, and stop it.

## Prerequisites

- The install guide, [docs/install.zh-TW.md](../../docs/install.zh-TW.md), up to and including section 9:
  - TinyGPU (section 1), firmware (6) and a model (7);
  - llama.cpp built for the card (8), which produces `build/cuda/sm_86/bin/llama-server`. llama-server's cmake step
    downloads its web UI, so that build needs the network (section 8 says so too);
  - the resident LaunchAgent (9).
- The card connected and powered on.

## Use

```sh
examples/llama-server/serve.sh start          # the default model, models/qwen2.5-0.5b-instruct-q8_0.gguf
examples/llama-server/serve.sh test           # one chat request: prints the reply and tokens/s
examples/llama-server/serve.sh status
examples/llama-server/serve.sh stop
```

Another model, and extra llama-server arguments after `--`:

```sh
examples/llama-server/serve.sh start models/other.gguf -- --jinja
```

`start` refuses to start in any of these cases:
- the binary is missing;
- the model is missing;
- the service socket is missing;
- `tools/preflight.sh` does not end in `VERDICT: OK`;
- another GPU program is running;
- the server in the pid file is still running;
- the port already answers.

Otherwise it starts the server in the background with `-ngl 99` at `nice 19`, and waits for `/health` to answer 200.
`--host`, `--port` and `-m` are not accepted after `--`. Use `HOST`, `PORT` and the model argument instead.
`--connect` (llama.cpp's peer-to-peer tunnel) is refused, and `LLAMA_ARG_CONNECT` and `LLAMA_ARG_HOST` are removed from
the server's environment unless `ICUDA_ALLOW_NON_LOOPBACK=1` is set.

Only one `start` runs at a time: a second one finds the lock directory `llama-server.pid.lock` next to the pid file
and refuses.

`start` runs `tools/preflight.sh`, which records the dext instance on first sighting (`tools/preflight.sh:99-100`). It
does so in null-device mode too, unless `ICUDA_PREFLIGHT` points elsewhere.

| Variable | Default | |
|---|---|---|
| `PORT` | `8080` | |
| `HOST` | `127.0.0.1` | Only `127.0.0.1`, `localhost` or `::1` are accepted. Another address also needs `ICUDA_ALLOW_NON_LOOPBACK=1`. llama-server has no authentication unless you pass `--api-key`. |
| `CTX` | `8192` | context size (`-c`) |
| `PARALLEL` | `1` | parallel slots (`--parallel`) |
| `MODEL` | `$ICUDA/models/qwen2.5-0.5b-instruct-q8_0.gguf` | used when `start` gets no model argument |
| `LLAMA_SERVER` | `$ICUDA/build/cuda/sm_86/bin/llama-server` | |
| `TINYNV_SOCKET`, `TINYNV_FW_DIR`, `TINYGPU_APP` | as in [llama-bench](../llama-bench/README.md) | |
| `START_TIMEOUT` | `300` | seconds to wait for `/health` |
| `STOP_TIMEOUT` | `60` | seconds to wait after SIGTERM |
| `ICUDA_PREFLIGHT` | `$ICUDA/tools/preflight.sh` | the preflight `start` runs, also with `ICUDA_NULL_DEVICE=1` |
| `ICUDA_LOG_DIR` | `~/Library/Logs/icuda` | where the logs and `llama-server.pid` go, next to `icudad.log` |

The server's output goes to `~/Library/Logs/icuda/llama-server-<date>-<time>.log`, one file per start.

`status` exits with one of these codes:

| Exit code | Meaning |
|---|---|
| 0 | running and healthy |
| 3 | running, `/health` not 200 |
| 1 | not running |
| 2 | stale pid file: the recorded pid is not running |
| 4 | the pid file is malformed, or its pid now runs another program or started at another time: nothing is done, the file is kept |

## Clients

Point any OpenAI-compatible client at `http://127.0.0.1:8080/v1`. The API key can be any string unless you started the
server with `--api-key`:

```sh
export OPENAI_BASE_URL=http://127.0.0.1:8080/v1 OPENAI_API_KEY=none
```

## Stopping, and what is tested

`stop` sends one SIGTERM to the recorded pid, and only after checking all of these:
- the pid's command is the recorded binary;
- its start time is the recorded one;
- `/health` answers 200;
- `/slots` shows no request in progress.

It then waits up to `STOP_TIMEOUT`. On the card, llama-server exited with status 0 one second after SIGTERM, idle, with
bus mastering cleared afterwards (2026-11-25, iCuda `4133cc9`, through the resident LaunchAgent, but not through
this script: `~/icuda-card-logs/icuda-dverify/20261125-212502/s3c-verbose/result.txt` and `RESULT.md` there).
Through this script, one run on the card 2026-11-29 (iCuda `ec9cf1c`, 0.5B q8 model, `-v`): `start` healthy in 7 s,
`test` answered "Paris", `stop` ended the idle server 0 s after one SIGTERM; preflight OK before and after, no
kernel DART line, bus mastering cleared afterwards (`~/icuda-card-logs/icuda-server/20261129-120509/srv1/result.txt`).

`/health` turns 200 a few statements before llama-server installs its SIGTERM handler (`tools/server/server.cpp:706`
and `:717` in llama.cpp `401563f10`). A SIGTERM in that instant reaches libicuda's handler instead, which exits without
touching the GPU session (`libicuda/src/crash.c:45-48`); that is not tested on the card.

Nothing else is tested on the card yet, so `stop` does not do it. It prints the command for you to run instead, in each
of these cases:
- **The model is still loading.** llama-server installs its own SIGTERM handler only after the model has loaded.
- **A request is being processed.** A request that arrives between the `/slots` check and the SIGTERM is still
  signalled mid-request; that window is not measured.
- **`/slots` does not answer**, for example with `--no-slots`, or with `--api-key` (only `/health` is public, per
  `tools/server/server-http.cpp` in llama.cpp; `stop` and `test` send no key, so `test` fails there too).
- **The server is still running after the wait.** A second SIGTERM makes llama-server call `exit(1)` from its signal
  handler. `kill -9` was tested on the card for a client in the middle of decoding (README, "Is it safe"), but not for
  llama-server. After either one, run `tools/preflight.sh` before the next GPU program.

If `start` times out, the server is left running with its pid file, and `start` prints the end of the log. Watch it
with `status`, and `stop` it once it is healthy.

## Limits

- One program at a time ([README](../../README.md), Limits). While the server runs, no other GPU program can use the
  card. `start` finds other GPU programs only by process name, with `pgrep -f` and the pattern in `serve.sh`
  (`ICUDA_CLIENT_PGREP` replaces it): `llama-*`, `test-backend-ops`, `sd-cli*`, `hello_cuda`, `sm_map`,
  `test_gpt2*`/`train_gpt2*`, `tinynv-*`, `robench`, `tgbench` and macuda's tools. A CUDA program with any other name is
  not seen.
- Loopback only by default (see `HOST` above).
- On the card, llama-server has served 12 of 12 requests with 4 in parallel, and `--cache-ram` prompt-cache hits
  ([docs/support.md](../../docs/support.md)).
- These are not measured on the card yet:
  - this script beyond one start, test, status and stop of an idle server (above);
  - a server that stays up for many hours;
  - what llama-server does when the service (`icudad`) is restarted under it.

  libicuda connects to the service once, when the program starts (`libicuda/src/drv/tinynv.c:375-382`). After a
  service restart, check `status` and start the server again.
- `ICUDA_NULL_DEVICE=1` runs the server on the null device, with no service socket passed to it. The model loads and
  `/health` answers, but no kernel runs, so the replies are meaningless. It is for testing the script, not for use. `start` still runs the preflight, which aborts with no card present;
  point `ICUDA_PREFLIGHT` at a stub for such a test.
