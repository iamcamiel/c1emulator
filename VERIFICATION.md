# Verification and known limitations

This document records reproducible checks for the shared C1 core, native executable and WebAssembly application. The emulator is a functional model of the C1 XP, not a cycle-exact simulator. A successful test demonstrates the stated behavior only; it does not establish full hardware compatibility.

## Test configuration

- Windows x64 native executable built with Visual Studio LLVM Clang; Linux native executable built with GCC (including WSL).
- WebAssembly uses WASI SDK 33.0. The source-built binary is 1,173,201 bytes, SHA-256 `7b05d358f796db0669ffc5d03485b653130752c62ffd030db2b67bca6d4b1ee2`. Rebuilding after the module-comment formatting pass produced a byte-for-byte identical WebAssembly module. Its imports permit only media size and reads; guest disk writes remain local.
- `src/core/spu.c` SHA-256 `8490283d6c1a80c56ce3b4ff31e42015e4e5d1a0812894c338090edcae0807aa` (current device-separated emulator core). The IOP, bus and peripheral state are implemented in independently compiled device modules; the complete source manifest identifies all relevant source files.
- The published [synthetic media and ROMs](README.md#1-prepare-the-guest-media), checked independently before and after the regression runs (eight assembled media/ROM files). The download script also verifies the six raw EPROM dumps before assembly.

No guest media, generated binaries or saved emulator state is included in the repository. The tests exercise the real firmware and guest software; they do not substitute prerecorded boot output or synthetic command results.

## Build and component tests

From the repository root (on Windows, use `python` where appropriate):

```sh
python3 src/native/build.py --test
sh tests/test-timer-f1.sh
sh tests/test-jp-fp.sh
# With the pinned WASI SDK available:
sh tests/test-wasm.sh
sh tests/test-native.sh
```

These tests passed: the original 68000 serial demonstration (48,188 emulated cycles), the timer F1 oscillator/split-step checks, 17 IEEE arithmetic/rounding/underflow/overflow/NaN/conversion checks and SoftFloat state restoration, and the WASM serial and LED API smoke test. Both Windows and Linux native builds succeeded. The 47 upstream SoftFloat source pins were independently checked against the vendor manifest. The same shared C/header sources and compiler feature flags were used across host builds. All 62 first-party modules have a purpose and architectural function overview; the final editorial pass changed comments only. The Windows executable compiled from the formatted comments differs from the fully tested build only in two PE timestamp bytes; all seven executable sections are byte-for-byte identical.

## Cold boot and guest diagnostics

After compiling and [preparing the pinned media](README.md#1-prepare-the-guest-media):

```sh
python3 tests/test-native-cold.py --media runtime/media
python3 tests/test-native-io4000.py --media runtime/media
```

The native guest regression tests explicitly use `--overlay` to preserve the published media. Both native platforms passed the authentic power-on diagnostic sequence, front-panel `boot`, SPU `sp1` bootstrap prompt and `dk(1,0)unix` command, SPU UNIX startup, and Convex UNIX boot. The tests reached the real UNIX login, logged in to the public demo account, and verified independent shell output. All eight input file hashes were unchanged afterward. Native default persistent mode is distinct from these disposable overlay-mode regressions. Both Windows and Linux reached actual login at 4,968,289,974 cycles, shell at 5,025,457,738 and independent echo at 5,030,589,936. These counts describe the verified configuration and test input sequence, not physical hardware boot speed.

The initialized IOP guest diagnostic is run by typing `initall` and `mminit -s` at the SPU prompt, then `dshell` and `test io4000`, selecting IOP 7 and voltage tests. The memory initializer reports 128 MiB. The actual unmodified guest diagnostic reports `Test 'io4000.t' passed` after the following results (Windows elapsed guest time 7:39):

| Subtests | Result |
| --- | --- |
| 100, 101, 102, 103 | Pass |
| 200, 201, 202 | Pass |
| 300, 301 | Not executed (the guest disables Cache Accelerate for this IOP) |
| 302, 303, 600 | Pass |

The corrected IOP clock model observes the SPU group clock and scan-hold controls; interrupt transmission and reception honor the programmable PBUS receive map, ACK priority and instruction boundaries. These results come from genuine ROM and guest diagnostic execution. Running without the memory initialization reproduces subtest 102's zero pattern echo; the test's optional `--no-init` verifies that expected negative result. No test corpus bypasses the guest checks.

## Native persistent-media verification

Separate Windows and Linux tests created a file in Convex UNIX as an ordinary user on disposable copies of the reference images, verified its contents, synced the filesystem and shut down using `/etc/halt`, `sysreset` and `pwrdwn`. A second genuine cold boot reached the ordinary user login and read back the same data. Both tests confirmed that all three working-copy disk hashes changed while the ROM, boot and configuration files remained unchanged. The eight original reference inputs retained their original hashes. Native `--overlay` was also tested with read-only base files; it allows temporary guest writes without changing those files. Persistent mode correctly rejects read-only disks rather than silently switching modes.

To repeat the persistent write and restart test (uses disposable copies automatically):

```sh
python3 tests/test-native-persistent.py --media runtime/media
```

## Native Ethernet verification

The optional native Ethernet interface was tested on Windows x64 (Visual
Studio LLVM Clang with installed Npcap) and Linux (Ubuntu WSL GCC). Both
builds passed the original serial demonstration and focused in-memory tests
for frame filtering, TX source/padding, actual EXOS request/reply ownership,
asynchronous scatter/gather RX/TX, bounds, FCS length accounting and queueing.
The focused RX test includes a short 42-byte logical frame from a virtual
link that requires zero padding to the 60-byte physical minimum. Windows
also passed exact adapter enumeration and invalid selector/MAC rejection;
no physical Windows adapter was opened or used to inject frames. The native
no-network Windows build completed the genuine cold boot and all ten
applicable initialized `io4000` subtests, with the original cycle milestones.

The Linux end-to-end regression ran the **real guest and real libpcap frame
transport**, not the in-memory fixture, inside a fresh private network
namespace with a veth pair and a local test TCP peer. From the repository
root after compiling the native launcher and preparing the pinned media:

```sh
sudo python3 tests/test-native-ethernet.py --exe runtime/build/native/c1-native \
    --media runtime/media --fast
```

This test verified an authentic cold SPU/IOP/Convex UNIX boot, root login,
configuration of `ex0` at `192.0.2.2/24`, and the selected guest MAC
`02:00:00:c1:00:02` on the native host, actual guest and independently
captured peer. Guest-to-peer and peer-to-guest ICMP both succeeded (three
replies without loss in each direction). The original guest `telnet`
connected to the private peer at `192.0.2.1:8080`, sent a test request marker,
and received the peer's independent unique reply. Independent pcap validation
confirmed bidirectional ARP, matching Ethernet/ARP sender MACs, unicast
ICMP echo in both directions, TCP three-way handshake and both application
payloads. All eight pinned media/ROM hashes were unchanged. The test only
configures its own temporary virtual interfaces; they have no default
route or physical network attachment. The guest uses overlay mode.

A virtual test peer may expose offloaded, incomplete TCP checksums to pcap;
the harness disables checksum and segmentation offload on only its new
veth peer so the peer emits genuine wire-format bytes. It does not repair
checksums or synthesize guest network replies. Other physical or virtual
network adapters, particularly Wi-Fi and switches restricting additional
MAC addresses, may behave differently. See [native Ethernet setup](src/native/README.md#optional-native-ethernet-transport).

The integrated Ethernet feature also rebuilt the official WASI SDK 33
WebAssembly core bit-for-bit identical to the existing non-networked core
(`7b05d358f796db0669ffc5d03485b653130752c62ffd030db2b67bca6d4b1ee2`), with
no network or disk-write imports, and passed the WASI serial/LED, VT100,
help and status tests. The final physical-RX padding adjustment is compiled
out of non-native builds; comparison of preprocessed non-native EXOS code
before/after confirmed identical bytes. No live website deployment was made.

## WebAssembly and browser behavior

Build and install the WASM as described in the [WebAssembly guide](src/wasm/README.md), then run:

```sh
node tests/test-wasm-cold.mjs src/app/static/runner.mjs src/app/static/c1-core.wasm runtime/media cold
node tests/test-wasm-worker.mjs src/app/static src/app/static/c1-core.wasm runtime/media
node tests/test-vt100.mjs
node tests/test-help.mjs
node tests/test-console-phase.mjs
```

- **WASM runner:** genuine front-panel/`sp1`/SPU/Convex UNIX boot and independent shell output passed. The front-panel prompt was observed after 171,264,106 cycles, bootstrap after 176,361,452, SPU after 1,535,222,202, UNIX login after 4,968,289,974, shell after 5,025,457,738 and independent echo after 5,030,300,218. All 17 board lamp models changed state; 3,355 status transitions included 11 SPU and 7 IOP latch values. All three disks were read and all eight media hashes remained unchanged.
- **Secure Execution worker:** the actual worker and runner, using the real compiled core and local read-only I/O fixtures, passed automatic boot-command input, real guest login at 4,968,289,974 cycles and independent shell output at 5,030,589,936 cycles. The test observed 1,234 status frames with 10 distinct SPU latch and 6 IOP latch values and reads from all three disks. The regression accelerates host wall-clock pacing only.
- **Console and help:** DEC graphics, reverse video, margin scrolling, cursor save/restore and cursor report, login/shell help and boot-phase tests passed. The browser uses a VT100-style terminal renderer, not a simulated physical VT100.

### Snapshot and HTTP checks

After [generating fast-boot snapshots](src/wasm/README.md#optional-fast-boot-snapshots) and creating the [local guest help file](src/wasm/README.md#run-locally):

```sh
node tests/test-restore.mjs
python3 tests/test-browser.py --http-only
```

New snapshots captured from the verified WebAssembly core (298 serial bytes at the front-panel prompt and 4,760 at UNIX login) passed authentic recorded serial and LED replay, live front-panel help and UNIX login/shell input after restoring, fresh sessions/reset, corrupt-snapshot fallback, and full boot without replay. The snapshots were made from actual execution at the two checkpoints with nominal guest virtual-time timestamps, not fabricated console data.

The local HTTP test passed for HTML/JavaScript/configuration, compiled WASM, disk manifest, SPU ROM, artwork and generated snapshot index; unrelated Host, foreign Origin and private guest-help paths were denied.

The full graphical browser end-to-end test is included but **has not been completed in the verification environment** because Chromium was unavailable there. To run it on a machine with a supported browser installation, prepare media, install the core, generate snapshots and configure local help, then:

```sh
python3 -m pip install playwright
python3 -m playwright install chromium
python3 tests/test-browser.py
```

The successful worker and console regressions do not imply that this graphical browser test has passed.

## Media preparation

`python3 tools/prepare-media.py` was tested against the actual public archive and ROM URLs. The 39,822,023-byte archive matched SHA-256 `0e6f170cba8e72115ec7e9314422faaddd02481bc94926684e25f584bf6cb32a`; every expected image and EPROM matched its pin. The script's offline cache path, refusal to overwrite mismatching existing media, and cleanup of truncated inputs also passed isolated tests.

## Remaining limitations

- The model does not aim for gate-level or cycle-accurate fidelity, or for every possible C1 XP hardware configuration. Not all microarchitectural timings, peripheral interfaces or error conditions are represented.
- Browser guest networking remains disconnected. Native Ethernet is an explicit opt-in feature; other NX200 firmware operations and many optional peripherals are not fully modeled.
- `io4000` requires the appropriate SPU memory initialization. Cache Accelerate is not implemented and the guest skips tests 300/301. Passing power-on, boot and the initialized IOP test does not establish that every diagnostic succeeds.
- Full graphical browser end-to-end validation remains outstanding, as distinguished from the passing WebAssembly worker, console and HTTP checks.
