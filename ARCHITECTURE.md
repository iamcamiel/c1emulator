# Emulator architecture

The Convex C1 XP has three cooperating processors. Rather than simulate each hardware gate, the emulator reproduces architectural instructions, the relevant board and device interfaces, and the interactions required to boot and operate the original software. Its models represent a single 128 MiB C1 XP configuration, rather than every member or possible configuration of the Convex C-Series.

## Processors and hardware

### JP: Job Processor

The Job Processor is the main Convex processor. It runs the Convex instruction set and Convex UNIX. `src/core/jp.c` implements the instruction interpreter, including scalar and vector register operations, arithmetic, interrupt delivery and coordination with the board model. In `jp.h`, the architectural state contains eight 64-bit scalar registers, eight vector registers of 128 elements each, and address and control registers. Memory access, address translation, interrupt routing and cache-related operations use callbacks into the board model in `spu.c`.

The emulator performs functional vector and scalar arithmetic; it does not simulate the arithmetic pipelines at their original electrical or cycle-by-cycle timing. IEEE floating-point operations use Berkeley SoftFloat 3e, with C1-specific handling of reserved inputs, denormals and processor exception state. The C1-specific arithmetic paths are kept in the core. See [SoftFloat integration notes](src/core/3rdparty/softfloat3e/C1-SOURCE-SUBSET.md).

### SPU: Service Processor Unit

The SPU is a Motorola 68000 service computer with its own memory, boot EPROM, serial and disk interfaces. At reset it executes the real front-panel firmware, which tests the modeled hardware and initializes the SPU. It then loads SPU UNIX and participates in the initialization of the Job Processor, including scan-ring operations, board configuration and boot communication.

`src/core/spu.c` includes the memory map, reset mapping, board scan paths, address translation and interrupt wiring, and coordinates timing across all three processors. Separate modules model selected peripherals: `board.c`, `cop.c`, `timer.c`, and `sasi.c`. `ccu.c` provides a high-level CCU bootstrap fallback when genuine IOP firmware is disabled.

### IOP: I/O Processor

The IOP is a separate Motorola 68000 with its own EPROM and RAM. It runs the real IOP firmware and handles I/O through the modeled Multibus interfaces, including the Xylogics SMD disk-controller registers and DMA operations. Both 68000s use distinct Musashi CPU contexts. The core models the IOP clock gate and relevant scan interfaces separately, so SPU diagnostics can observe and control the IOP without directly substituting guest results. The `iop_bus.h` interface provides the actual IOP DMA mapping through local IOP memory or processor-bus memory; the CPU, address mapping and timeout exception logic stay in `spu.c`.

### Multibus devices

The independently compiled device modules below implement board registers and their guest-visible behavior. They do not execute guest CPU instructions or duplicate address translation.

| Source | Responsibility |
| --- | --- |
| `src/core/xylogics.c` | Xylogics 451-family SMD controller: IOPB command processing, drive geometry, DMA, sector transfers, formatter/header and ECC behavior. DKD-005 logical disk images are attached by the media model. |
| `src/core/multibus.c` | Two MBCU channel register sets, populated-device port decoding, interrupt arbitration and delivery state. Unselected addresses signal an IOP bus timeout; the IOP core generates the actual CPU exception. |
| `src/core/mti.c` | Systech MTI serial board registers, command responses and timer. No host serial connections are exposed. |
| `src/core/exos.c` | Excelan EXOS board configuration, link-level DMA request/reply queues and IRQ delivery. A native-only opt-in host transport supplies actual Ethernet frames. The browser retains the disconnected model. |

The EXOS controller implements the NX 200 link-level request/reply interface described in the [Excelan NX 200 Reference Manual, 4200036-00](https://bitsavers.org/communications/excelan/4200036-00_NX200refMay86.pdf), especially chapters 2 and 6. The IOP transfers actual packet scatter/gather descriptors through Multibus DMA. Pending receive buffers remain owned by the controller until a matching frame arrives; payload and descriptor lengths are written before reply ownership and IRQ notification. Native `exos_tick()` polls bounded nonblocking receive work in existing emulated cycle slices.

The Xylogics controller uses a narrow Multibus IRQ-release interface to preserve the hardware’s interrupt re-arm ordering. It and EXOS perform DMA through the common IOP bus interface. Disk operations use the same host media bridge on both targets, with persistence or overlay policy selected by the native launcher rather than by controller commands.

## Power-on and boot sequence

1. The SPU sees the front-panel EPROM in its reset memory mapping. The real firmware performs its power-on tests and reaches `(fp)>`.
2. The firmware loads its actual disk bootstrap, `sp1`. On the local maintenance path, `boot` at the front-panel prompt and `dk(1,0)unix` at the bootstrap prompt lead to SPU UNIX.
3. SPU UNIX initializes the system, using the modeled board/scan/interrupt interfaces. The IOP runs its own firmware self-test and initialization or loader operations.
4. `/mnt/os/boot` requests Convex UNIX startup. The SPU and IOP cooperate with the Job Processor to load the guest kernel and start it. The Job Processor then executes Convex UNIX and ultimately user programs.

The Secure Execution control sends the same serial commands at real guest prompts; it does not inject guest state or simulate boot output. `--diagnostic-direct` and `--diagnostic-hle` are development shortcuts to isolate post-ROM or IOP problems; neither constitutes a complete cold-boot test.

## One core, two hosts

The shared emulator implementation is in `src/core/`. `src/wasm/prepare_engine.py` generates the host entry points for the emulator core, separating initialization from bounded execution steps and adapting host I/O. Both the native and WebAssembly builds use this generator and the same CPU, board, peripheral and floating-point sources; the build recipe provides the common compiler feature switches and source lists.

The native launcher in `src/native/` connects the core to a local terminal and disk files. With `--ethernet`, `native-ethernet.c` connects the native EXOS model to exactly one selected Ethernet interface via an optional libpcap/Npcap runtime. The guest runs its original TCP/IP stack; there is no host NAT or TCP/IP emulation. The host provides complete Ethernet frames without preamble or FCS, and filters unrelated unicast traffic and guest-source echoes. The WebAssembly build compiles out these callbacks and never opens a network adapter. Native disk access is writable and persistent by default; `--overlay` opens base images read-only for a disposable session. The WebAssembly adapter compiles the emulator core for execution in a browser worker. `src/wasm/browser_host.c` bridges guest disk operations and serial output to host callbacks; the browser fetches base disk blocks through HTTP. The application in `src/app/` displays status and lamp states reported by the worker. The UI does not decode or execute guest instructions.

The browser always directs guest writes into per-session sparse in-memory overlays. Native overlay mode does the same. In the native default persistent mode, guest disk writes update the explicitly supplied disk images, so the next run sees those changes. The SPU and IOP ROMs are always read-only. Work from copies or use `--overlay` when original disks must be preserved. The firmware, operating systems and other guest applications are separate runtime inputs, not part of the emulator source license.

## Timing, serial I/O and lamps

Guest peripherals advance from simulated SPU cycles. Interactive hosts pace execution against nominal emulated clock rates (5.4 MHz during front-panel ROM execution, 8 MHz afterward); a slow host may run more slowly. The test harnesses can run unpaced. These timing models coordinate device behavior and guest time but are not cycle-exact measurements of the original C1 hardware.

Console characters travel through the emulator's serial path. In native mode the terminal provides keyboard and display; the web UI uses xterm.js to interpret VT100-style escape sequences. Board indicators and SPU/IOP diagnostic latch values come from the modeled scan and peripheral state. Context-sensitive browser status and help are inferred from actual serial output.

The optional WebAssembly fast-boot facility saves a real emulator memory state and a timed serial/LED recording at a prompt. Replaying the recording and restoring that state requires matching compiled core and disk hashes. Normal cold startup is always available, and incompatible snapshots are rejected.

## Model boundaries

The implemented hardware is sufficient for the verified SPU UNIX and Convex UNIX startup, console use, disk I/O, and selected maintenance diagnostics. Many bus-arbitration details, optional devices, and hardware-specific error conditions remain incomplete. Native Ethernet supports the verified EXOS TCP/IP path only; the host filter intentionally does not expose unrelated unicast frames to guest promiscuous mode, and other NX200 firmware features are not fully modeled. With the SPU memory initialized (`initall`, then `mminit -s`), the IOP's `io4000` diagnostic now passes all ten executed subtests; Cache Accelerate tests 300 and 301 are skipped because this IOP does not advertise that feature. Without memory initialization, subtest 102 fails because the IOP finds no configured memory. Successful boot and diagnostics do not imply that every original peripheral or error condition is implemented.

The [verification guide](VERIFICATION.md) records the current tested behaviors and limitations. The [VAXBARN collection page](https://www.vaxbarn.com/collection/super/convex-c1xp) describes the physical machine and its original card-cage inventory.
