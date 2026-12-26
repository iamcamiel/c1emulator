# WebAssembly adapter

The WebAssembly adapter runs the Convex Job Processor, the two Motorola 68000 service and I/O processors, and the shared hardware models inside a browser worker. The browser application presents a virtual C1 XP cabinet with a keyswitch, VT100-style terminal and board lamps. A Python HTTP backend supplies the static application, verified ROMs and read-only blocks from the demo disks. Each instance has its own temporary disk overlay.

## Build requirements

Use Linux or WSL with Python 3.11+ and the [WASI SDK 33.0](https://github.com/WebAssembly/wasi-sdk/releases/tag/wasi-sdk-33). A current browser with WebAssembly exception handling and Web Crypto support is required. Node.js 24+ is recommended for optional snapshot generation and regressions.

For an x86-64 Linux or WSL host, the pinned SDK is:

```sh
curl -fLO https://github.com/WebAssembly/wasi-sdk/releases/download/wasi-sdk-33/wasi-sdk-33.0-x86_64-linux.tar.gz
echo '0ba8b5bfaeb2adf3f29bab5841d76cf5318ab8e1642ea195f88baba1abd47bce  wasi-sdk-33.0-x86_64-linux.tar.gz' | sha256sum -c -
tar -xzf wasi-sdk-33.0-x86_64-linux.tar.gz
export WASI_SDK_PATH="$PWD/wasi-sdk-33.0-x86_64-linux"
```

Keep the SDK outside the source checkout. From the repository root:

```sh
python3 tools/prepare-media.py
sh src/wasm/build-wasm.sh
python3 tools/install-core.py runtime/build/c1-core.wasm
```

The first command downloads and verifies the published guest media; see [media preparation](../../README.md#1-prepare-the-guest-media). The build uses Musashi's real exception handling and the WASI SDK setjmp/longjmp path, so WebAssembly exception handling is required. The installer copies the core into `src/app/static/` and generates `core-config.mjs` with size and SHA-256. The browser verifies the downloaded core before executing it. `C1_TEST_DEBUG=1` enables optional read-only debugging state in the core; use it for developer inspection only.

## Run locally

From the repository root:

```sh
printf '{"user":"user","root":"toor"}\n' > runtime/guest-help.json
python3 src/app/backend/browser_server.py --lan-open --guest-help-file runtime/guest-help.json
```

Visit [http://127.0.0.1:18743/](http://127.0.0.1:18743/). Choose Local Maintenance to interact with the real front-panel prompt, or Secure Execution to automatically enter boot commands when the actual guest prompts for them. Booting may take upwards of 15 minutes. At the Convex UNIX login prompt the synthetic guest accepts `user` / `user` or `root` / `toor`. Reset discards the session's temporary disk changes. For manual boot commands, see [Boot the emulated computer](../../README.md#3-boot-the-emulated-computer).

## Optional fast-boot snapshots

A full boot always executes firmware. To give users a shorter wait, the browser can restore saved emulator state at the front-panel or Convex UNIX login prompt. Generate snapshots only after preparing media and installing the exact core that will be served:

```sh
node tools/capture-boot.mjs
python3 tools/pack-boot.py
```

The capture runs actual firmware and guest software, recording serial output, lamp state and emulator memory at the checkpoints. It does not enter a login. The normal capture follows guest timing; `node tools/capture-boot.mjs --unpaced` accelerates a regression capture while retaining timestamps based on nominal emulated clock time. The packer writes a generated manifest, compressed nonzero memory segments and a static asset allowlist. The browser replays the observed serial and lamp timeline at 20x before resuming the live emulator. A restore requires the matching core and disk hashes; absent, corrupt or incompatible snapshots fall back to a normal boot. Never reuse snapshots with another compiled core or other media. These files are local generated runtime data, not source files.

## Hosting considerations

The HTTP backend uses only Python's standard library. The default example is a loopback preview, not a public internet service. `--lan-open` disables the unlock code for the configured private network but still enforces Host/Origin and peer-network checks. Production hosting requires a correctly configured HTTPS reverse proxy, explicit allowed host/origin and private peer-network restrictions, and permission to redistribute the chosen guest media and firmware. The default disk-manifest pins are for the reference demonstration set; if hosting a different compatible set, configure verified hashes explicitly with `--media` and `--pins` and ensure any saved boot states match those inputs. See `python3 src/app/backend/browser_server.py --help` for backend options. Do not expose the Python port directly to the internet.

The backend does not record feedback/transcripts by default. To enable them in a private test, create `runtime/feedback/` and set `--feedback-dir runtime/feedback`; review privacy and retention requirements before collecting visitor data. Do not commit access codes, guest data, transcripts or snapshots.

## Development and verification

`prepare_engine.py` generates the host entry points from the shared emulator core in `src/core/`. The WASI build uses the reactor execution model: the module exports an initializer and functions that the host invokes repeatedly, instead of running a standalone `main` to completion. The `browser_host.[ch]` bridge maps read-only media and per-instance RAM overlays to host callbacks. The core exports bounded execution, serial I/O and modeled board indicators, including SPU/IOP latch state. The native build uses the same generator and common source recipe. See [architecture](../../ARCHITECTURE.md) for the three processors and model boundaries.

Without guest media, run the original synthetic serial demonstration and focused regressions:

```sh
sh tests/test-wasm.sh
sh tests/test-native.sh
sh tests/test-jp-fp.sh
```

`test-wasm.sh` compiles the core using the selected SDK; it does not download one implicitly. To test a core you have already built:

```sh
python3 tools/demo_rom.py runtime/build/demo.bin
node tests/test-wasm.mjs src/app/static/runner.mjs runtime/build/c1-core.wasm runtime/build/demo.bin
```

The demonstration exercises the emulated 68000 and serial interface, not historical firmware. For tests of the actual cold boot, secure-execution browser worker, terminal UI components, and snapshot restoration, see [verification](../../VERIFICATION.md).
