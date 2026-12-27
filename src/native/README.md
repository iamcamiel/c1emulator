# Native launcher (Windows/Linux)

The native launcher is a command-line executable that runs the same three processor instruction engines and hardware models as the WebAssembly target. It connects the serial console to a normal host terminal and the guest disk interfaces to local image files. By default guest disk writes are persistent. Use `--overlay` for a disposable session with read-only base images; closing an overlay session discards its changes. Unlike the graphical WebAssembly front end, the native CLI does not display a cabinet or lamp panel and does not use browser boot snapshots.

## Build and run

All commands below start in the repository root. Python 3.11 or newer is required. The C compiler must support the 128-bit integer operations used by the Convex processor's arithmetic implementation.

### Linux or WSL

Install GCC or Clang and Python. On Debian/Ubuntu the usual packages are `build-essential` and `python3`.

```sh
python3 src/native/build.py --test
python3 tools/prepare-media.py
./runtime/build/native/c1-native --media runtime/media --profile secure --overlay
```

The compiler can be selected with `--cc`, for example `--cc gcc` or `--cc clang`. `--debug` enables a debug build instead of optimization. `--test` generates and executes an original 68000 serial demonstration, confirming the compiler and serial path without any historical firmware or disk images. `make -C src/core test` runs the native smoke, floating-point, and timer checks.

### Windows x64

Install Visual Studio 2022 or newer with **Desktop development with C++** and the **C++ Clang compiler for Windows** component, including the matching LLVM compiler-rt library. Install Python 3.11 or newer. From an x64 Developer PowerShell or x64 Native Tools Command Prompt, run these commands in the repository root:

```powershell
python src/native/build.py --cc clang --test
python tools/prepare-media.py
.\runtime\build\native\c1-native.exe --media runtime/media --profile secure --overlay
```

If `clang` is not on PATH, give `--cc` the full path to `clang.exe`. The script links the matching x64 compiler-rt helpers required for 128-bit integer operations; MSVC `cl.exe` is not a supported compiler for this core. WSL is not required for the Windows executable. The Windows host uses binary serial output to preserve CRLF and translates terminal cursor keys into VT100 sequences.

## Media and console

`tools/prepare-media.py` downloads and verifies the published synthetic disk archive and six EPROMs. See [the repository setup instructions](../../README.md#1-prepare-the-guest-media). The native media directory must contain:

- `spu.img`, `da0.img`, `da1.img`: the three base disk images;
- `boot.bin`, `cop.bin`, `spu-rom.bin`: SPU boot and configuration data and assembled ROM;
- `iop-firmware/iop-even.bin` and `iop-firmware/iop-odd.bin`: IOP ROM byte lanes.

**Persistent disk access is the native default.** The emulator opens the three explicitly selected disk images for writing and persists guest filesystem changes; it requires write access to them. Firmware, ROM and boot/configuration files stay read-only. Back up or make working copies of base disk images before booting in persistent mode, especially any original historical media. Never boot an irreplaceable image directly. Use `--overlay` to open the base disks read-only and store changes in an in-memory overlay that disappears when the process exits. The examples above deliberately use this option for a disposable demonstration. To keep changes, omit `--overlay` and use a working-copy media directory. You may supply your own compatible disk images and firmware, using the supported geometry and filenames. The automated download and regression tests use the published demonstration images and known hashes. The preparation script verifies the reference inputs and refuses to overwrite changed files; persistent working copies need not retain the pristine hash. The images represent logical disk sectors; modeled physical track headers and ECC metadata are maintained in the controller during a session rather than written to a separate persistent file.

For example, after preparing pristine media, create a **new** working directory and start a persistent session against it. On Linux or WSL:

```sh
test ! -e runtime/media-working &&
  cp -a runtime/media runtime/media-working &&
  ./runtime/build/native/c1-native --media runtime/media-working --profile secure
```

On Windows PowerShell:

```powershell
if (Test-Path runtime/media-working) { throw 'Choose a new working directory' }
Copy-Item runtime/media runtime/media-working -Recurse
.\runtime\build\native\c1-native.exe --media runtime/media-working --profile secure
```

Do not start persistent instances using the same disk files concurrently. Shut down both Convex UNIX and SPU UNIX cleanly before exiting the host; a forced exit is equivalent to removing power and can leave the guest filesystems in need of recovery.

For the reference demonstration image, the following shutdown sequence has been tested. Stop user applications and become root in Convex UNIX, then:

```text
sync
/etc/halt
```

Wait until the Job Processor halts and the `(spu)>` prompt returns. Enter:

```text
sysreset
pwrdwn
```

Wait for `pwrdwn: Ready for power down`, then press Ctrl-] to exit the host. This sequence closes the guest filesystems before the virtual power-off. See Chapter 6 of the [CONVEX SPU System Manager's Guide (November 1991)](https://www.vaxbarn.com/pub/pdf/convex/spu/Convex%20SPU%20System%20Managers%20Guide%20-%20e1%20-%201991-11.pdf) for additional shutdown procedures, especially live multi-user systems.

Use `--profile local` to start at the genuine front-panel maintenance prompt. Type `boot`, then `dk(1,0)unix` at the bootstrap prompt, and `/mnt/os/boot` at `(spu)>`. Use `--profile secure` to have the native host type these commands at the actual guest prompts. Neither interactive profile enters login credentials. Once Convex UNIX starts, log in with `user` / `user` or `root` / `toor` for the published synthetic image.

Press **Ctrl-]** (control-right-bracket) to exit the host and restore terminal settings. Ctrl-C is passed through to the guest. Full cold boot runs at nominal guest speed and can take upwards of 15 minutes. The `--fast` option runs unpaced for explicit diagnostic tests; it is not the normal emulation speed.

## Diagnostic and development options

| Option | Purpose |
| --- | --- |
| `--overlay` | Open base disks read-only and redirect guest writes to temporary memory; omit for persistent disk writes. |
| `--trace` | Print detailed emulator traces to stderr; guest data may appear in traces. |
| `--until fp` / `spu` / `login` | Stop at the stated actual guest prompt. |
| `--max-cycles N` | Set a cycle budget for finite test runs. |
| `--verify-login` | Run Secure Execution on the public synthetic image, log in automatically and verify the actual output of `echo C1_NATIVE_PARITY`. Intended specifically for the reference demonstration image. |
| `--diagnostic-direct` | Bypass the front-panel firmware to isolate later SPU/guest behavior. |
| `--diagnostic-hle` | Additionally select a high-level IOP bootstrap for isolating IOP firmware issues. |

The last two options are diagnostic shortcuts, not validation of authentic cold ROM startup. A complete cold run exercises the original front-panel and IOP ROMs. `--trace` output may contain guest data and should not be committed.

For debugging, a bounded unpaced run to the front-panel prompt is:

```sh
./runtime/build/native/c1-native --media runtime/media --overlay --until fp --fast --max-cycles 1000000000
```

## Regression tests

After preparing media and compiling the native executable, run:

```sh
python3 tests/test-native-cold.py --media runtime/media
python3 tests/test-native-io4000.py --media runtime/media
```

On Windows use `python` in place of `python3`. The cold test checks actual firmware diagnostics, typed boot commands, SPU UNIX and Convex UNIX startup, a real login and independent shell output. The `io4000` test drives the guest diagnostic shell using serial input and performs `initall` and `mminit -s` before entering `dshell`, and verifies that all ten executed subtests pass (300 and 301 skipped as Cache Accelerate is unsupported). Both tests explicitly use `--overlay` and verify all eight pinned input files before and after the run. `tests/test-native-cold.py --media runtime/media --check-media` checks the pins without booting.

## Build internals

`build.py` uses `src/wasm/prepare_engine.py` to generate the emulator coreâ€™s host entry points, and extracts the common feature flags, C source files and include paths from the WebAssembly compiler recipe. The native launcher supplies local media access, host serial/terminal I/O, and pacing. Build products are generated under `runtime/build/native/`; `--output` overrides the executable path. The default generated directory is ignored in Git.

See [verification results](../../VERIFICATION.md) for test evidence and the remaining hardware-model limitations.

## Optional native Ethernet transport

Ethernet is off by default. Normal native builds and browser builds need no
packet capture runtime or network privileges. To connect the native emulator
to an Ethernet segment, install the separately licensed [Npcap runtime](https://npcap.com/)
on Windows or your Linux distribution's libpcap runtime (for example
`libpcap0.8` on Debian/Ubuntu). The emulator dynamically loads only the small
public pcap API; neither Npcap binaries nor libpcap headers are distributed
with this project. The installed driver's own permissions determine who can
open a capture adapter. On Linux this generally requires the appropriate
packet-socket capabilities; prefer an isolated test namespace or a suitably
configured dedicated interface, rather than broadening permissions across
your workstation.

List the available pcap interface names and descriptions:

```sh
./runtime/build/native/c1-native --list-interfaces
```

```powershell
.\runtime\build\native\c1-native.exe --list-interfaces
```

Pass the exact interface name printed by that command. There is deliberately
no default adapter, description matching, or fallback to `any`:

```sh
./runtime/build/native/c1-native --media runtime/media --overlay \
    --profile secure --ethernet eth0
```

```powershell
.\runtime\build\native\c1-native.exe --media runtime/media --overlay `
    --profile secure --ethernet '\Device\NPF_{EXACT-GUID-FROM-LIST}'
```

Use a network you own or are authorized to connect an additional Ethernet
station to. A private VM switch, isolated veth namespace or dedicated wired
adapter is a good test environment. Wi-Fi adapters, hypervisor switch policy,
port security and network authentication may reject an additional source MAC.
This is a layer-2 connection, not NAT or an internet proxy: configure the
historical guest's IP address/netmask/routing with appropriate unique values.
The host prints a randomly generated locally administered unicast guest MAC. Do not expose this historical, unpatched operating system or its network services to untrusted networks; an isolated segment is strongly recommended.
To keep that address stable across boots, supply `--ethernet-mac
02:c1:12:34:56:78` (choose a unique address for your network). The host checks
against enumerated local adapter addresses, rejects mismatched transmit
source addresses, filters unrelated unicast and self-originated frames, and
never opens a second interface if the requested one is unavailable. The
browser has no network transport or raw packet API.

`python src/native/build.py --test` also exercises an in-memory Ethernet
transport: RX filtering, bounded frame handling, source validation, zero
padding and disabled operation. It does not open or inject on a real adapter.
`--list-interfaces` enumerates names only; it is not a capture session.
The original Convex UNIX guest driver is the `ex0` interface. After booting
and logging in as root on the demonstration disk, assign a unique address
for your chosen network. For example, on an **isolated** test Ethernet
segment with a peer at 192.0.2.1 (these addresses are examples, not LAN
settings):

```sh
/etc/ifconfig ex0 inet 192.0.2.2 netmask 255.255.255.0 up
/etc/ifconfig ex0
/usr/ucb/netstat -i
/usr/ucb/netstat -rn
/usr/etc/ping 192.0.2.1 56 3
/usr/ucb/telnet 192.0.2.1 8080
```

This Convex UNIX release does not support `ifconfig -a`. The ping command
uses positional data-size and packet-count arguments. A direct subnet route
is installed by `ifconfig`; no default route is needed to reach a peer on
that segment. Do not install an Internet default route just to test Ethernet.
The original guest runs its own ARP, IP, ICMP and TCP implementation; the
emulator provides the EXOS Ethernet controller and frame transport.

The Linux/WSL end-to-end regression creates an ephemeral network namespace
containing only a virtual Ethernet pair and a local test TCP peer. It uses
historical guest commands through the native serial console, verifies the
actual packet exchange and application data and checks all reference media
hashes before/after. It needs Linux `ip` (iproute2), `ethtool`, `tcpdump`, `ping`,
Python and libpcap. From Linux/WSL, run after compiling and preparing the media:

```sh
sudo python3 tests/test-native-ethernet.py --exe runtime/build/native/c1-native \
    --media runtime/media --fast
```

The test refuses to create interfaces unless it first verifies a fresh
private network namespace with only down loopback and no routes. It never
opens a host physical interface, configures forwarding or modifies any
reference media. The test disables checksum and segmentation offload only
on its new private veth peer so captured TCP frames have finalized wire
checksums. Virtual networks that expose partially offloaded checksums need
this equivalent configuration; the emulator does not repair TCP/IP packet
checksums. The initial focused EXOS queue regression also runs as
part of `python3 src/native/build.py --test`.
