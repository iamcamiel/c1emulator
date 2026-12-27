# Convex C1 XP emulator

Introduced in 1986, the Convex C1 XP was a vector minisupercomputer designed for scientific and engineering computing. Its custom 64-bit processor combined general-purpose scalar execution with pipelined vector arithmetic, offering a route to supercomputing on a UNIX system. The XP enhanced the original C1 with dedicated scalar floating-point hardware and greater memory capacity. This project emulates the C1 XP configuration represented by the machine in the [VAXBARN collection](https://www.vaxbarn.com/collection/super/convex-c1xp), with 128 MiB of main memory.

The emulator models three cooperating processors and the hardware that connects them:

| Processor | Role |
| --- | --- |
| **JP (Job Processor)** | The custom Convex scalar/vector processor, which executes Convex instructions and runs Convex UNIX. |
| **SPU (Service Processor Unit)** | A Motorola 68000 that runs front-panel firmware, power-on diagnostics and SPU UNIX, and brings up the Job Processor. |
| **IOP (I/O Processor)** | A second Motorola 68000 that runs its own firmware and handles I/O through Multibus, including the main disk controller. |

All three execute emulated machine instructions. The original EPROM firmware runs at power-on and the original guest operating systems boot from disk images. The hardware models include processor memory and address translation, interrupt and scan-ring interfaces, serial I/O, timers, the SPU disk interface, and the Xylogics SMD disk controller used by the IOP. See the [architecture guide](ARCHITECTURE.md) for the components and their limits.

There are two ways to run the same emulator core:

- **Native launcher:** a command-line executable on Windows or Linux, with serial console I/O through your terminal and optional Ethernet through an explicitly selected host interface.
- **WebAssembly adapter:** a browser application with a virtual cabinet, keyswitch, board indicator lamps and VT100-style serial terminal. The processor emulation runs in the browser; the local HTTP service provides read-only disk blocks and static assets.

The native executable writes guest changes directly to the disk-image files by default. Run it on working copies of any media you want to preserve, or use `--overlay` for a disposable session. The browser always uses a private, temporary overlay and never writes to the underlying disk images. The emulator is a functional model, not an electrical or cycle-exact simulation. Native Ethernet is disabled by default; enable it only on an authorized network using the [native guide](src/native/README.md#optional-native-ethernet-transport). Browser sessions remain disconnected, and many optional peripherals are not implemented. The IOP `io4000` diagnostic passes its ten supported subtests after memory initialization (`initall`, then `mminit -s` at the SPU prompt). Cache Accelerate tests 300 and 301 are not executed, since the modeled IOP does not advertise that feature.

## 1. Prepare the guest media

The repository contains source code, not the original operating system, firmware, or disk images. Both execution modes use the same media. Install Python 3.11 or newer, then run the following command from the repository root:

```sh
python3 tools/prepare-media.py
```

On Windows, use `python` instead of `python3` if that is how Python is installed. The script downloads the following published runtime inputs from VAXBARN:

- [Synthetic disk archive](https://www.vaxbarn.com/pub/bits/convex/Convex-C1-public-synthetic-v7-xfoil.zip), 39,822,023 bytes, SHA-256 `0e6f170cba8e72115ec7e9314422faaddd02481bc94926684e25f584bf6cb32a`. The archive contains demonstration disks and their boot data.
- Four SPU and two IOP EPROM dumps from the [Convex ROM directory](https://www.vaxbarn.com/pub/rom/Convex/).

The script verifies the exact archive and individual file sizes/hashes, and assembles the correct byte lanes for the SPU ROM and IOP firmware. The prepared files are placed in `runtime/media/`, with the download and EPROM caches in `runtime/downloads/` and `runtime/eproms/`. Allow about 1 GB of disk space. Existing files are verified rather than overwritten.

An existing copy of the exact archive can be supplied with `--archive /path/to/Convex-C1-public-synthetic-v7-xfoil.zip`; `--offline` requires the appropriate files to be cached and makes no network requests. The downloadable set is the reference configuration for the automated setup and regression tests. You can also use your own compatible images and firmware, subject to their separate rights. The native guide describes custom media; the browser backend verifies configured media hashes. Guest materials are not covered by this repository's GPL.

## 2. Choose a build

### Native executable

On Linux (or Ubuntu under WSL), install GCC or Clang with 128-bit integer support and Python 3.11+. From the repository root:

```sh
python3 src/native/build.py --test
./runtime/build/native/c1-native --media runtime/media --profile secure --overlay
```

On 64-bit Windows, install Visual Studio C++ Build Tools, its LLVM Clang component, and Python 3.11+. Open the x64 Developer PowerShell, then run:

```powershell
python src/native/build.py --cc clang --test
.\runtime\build\native\c1-native.exe --media runtime/media --profile secure --overlay
```

`--test` runs a small serial demonstration as a build check; the following command starts the actual guest in temporary overlay mode. Omit `--overlay` to keep guest changes in writable disk images. **Back up or copy original media before using persistent mode**; firmware images remain read-only. Use `--profile local` to enter the front-panel prompt and boot manually. Press **Ctrl-]** to exit the native host. See the [native guide](src/native/README.md) for requirements, console behavior and diagnostic options.

### WebAssembly browser application

Use Linux or WSL with Python 3.11+ and the [WASI SDK 33.0](https://github.com/WebAssembly/wasi-sdk/releases/tag/wasi-sdk-33). The [WebAssembly guide](src/wasm/README.md) includes the pinned x86-64 Linux download and verification commands. Node.js 24+ is recommended for the optional snapshot tools and regression tests; ordinary browser use does not require Node.

From the repository root, set `WASI_SDK_PATH` to the extracted SDK directory:

```sh
export WASI_SDK_PATH=/path/to/wasi-sdk-33.0-x86_64-linux
sh src/wasm/build-wasm.sh
python3 tools/install-core.py runtime/build/c1-core.wasm
```

The installer places the compiled core in `src/app/static/` and generates `core-config.mjs`, recording its exact size and SHA-256. The browser checks that digest before execution. Use a current browser with WebAssembly exception handling and Web Crypto support.

Start the local HTTP service from the repository root:

```sh
printf '{"user":"user","root":"toor"}\n' > runtime/guest-help.json
python3 src/app/backend/browser_server.py --lan-open --guest-help-file runtime/guest-help.json
```

Open [http://127.0.0.1:18743/](http://127.0.0.1:18743/), rather than opening `index.html` directly. Select **Local Maintenance** or **Secure Execution** on the keyswitch. The server binds to loopback by default; `--lan-open` omits the access code for this local preview while retaining exact Host/Origin checks and peer-network restrictions.

The keyswitch offers an optional fast-boot experience if compatible snapshots have been generated. The [WebAssembly guide](src/wasm/README.md#optional-fast-boot-snapshots) explains recording and restoring actual boot state. Without a compatible snapshot, the emulator performs a full boot.

## 3. Boot the emulated computer

A complete boot can take upwards of 15 minutes. Secure Execution enters the boot commands automatically as the real firmware and operating systems prompt for them. Local Maintenance leaves the commands to you:

| Prompt | Command |
| --- | --- |
| `(fp)>` | `boot` |
| `:` (SPU disk bootstrap) | `dk(1,0)unix` |
| `(spu)>` | `/mnt/os/boot` |

At the Convex UNIX login prompt, the published demonstration image provides `user` / `user` and `root` / `toor`. These credentials are for the synthetic guest only. You can explore the UNIX shell, run installed tools and compilers, or enter SPU diagnostics through the maintenance prompt. Changes made through the native executable persist on disk unless `--overlay` is selected. Browser changes and native overlay-mode changes disappear when the session is reset or closed. If using persistent mode, follow the [native guide’s clean shutdown instructions](src/native/README.md#media-and-console) before closing the emulator.

## Repository organization

```text
src/
  core/            Job Processor interpreter and board/device hardware models
    xylogics.c     SMD disk controller
    multibus.c     Multibus registers, device selection and interrupts
    mti.c, exos.c  Serial and network-board models
    3rdparty/      Musashi and SoftFloat, with their own licenses
  wasm/            WebAssembly adapter, shared host bridge and build recipe
  native/          Windows/Linux launcher and build script
  app/             Browser application and Python HTTP service
    static/        Cabinet UI, terminal, worker and runtime JavaScript
    backend/       Read-only media and static asset HTTP service
tools/             Media preparation, core installation and snapshot capture
tests/             Instruction, peripheral, boot and application regressions
runtime/           Ignored local input and build data (created by tools)
```

Start with the native serial demonstration, timer and floating-point regression tests, which do not need guest media:

```sh
python3 src/native/build.py --test
sh tests/test-timer-f1.sh
sh tests/test-jp-fp.sh
```

See the [verification guide](VERIFICATION.md) for broader native, WASM, guest diagnostic and HTTP tests, measured results, and remaining limitations.

## Further reading and license

- [Convex C1 XP in the VAXBARN collection](https://www.vaxbarn.com/collection/super/convex-c1xp) and [diagnostics on the original machine](https://www.vaxbarn.com/collection/super/convex-c1xp/getting-a-convex-c1-to-pass-all-diagnostics).
- [Benchmark of the Convex C-1 mini supercomputer](https://digital.library.unt.edu/ark:/67531/metadc1053783/m1/3/), Los Alamos National Laboratory, 1986: an architectural description and numerical benchmarks of the original C1.
- [Try the browser exhibit](https://c1.vaxbarn.com/).

Original project code: Copyright (c) 2026 Camiel Vanderhoeven; licensed under GPL-3.0-or-later. See [COPYING](COPYING) and [third-party notices](THIRD-PARTY-NOTICES.md) for the licenses that apply to imported code and separate runtime material.
