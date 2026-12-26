# Third-party software and runtime material

Original C1 emulator, browser application and host code: Copyright (c) 2026 Camiel Vanderhoeven, GPL-3.0-or-later. See [COPYING](COPYING). The external libraries below retain their respective notices and licenses; the project does not claim their copyrights.

## Included source and libraries

- **Musashi** 68000 emulator: Copyright Karl Stenerud; MIT. See [`LICENSE.MUSASHI`](src/core/3rdparty/musashi/LICENSE.MUSASHI) and the original source headers in `src/core/3rdparty/musashi/`. This distribution uses the Motorola 68000 model only; later 680x0 FPU and MMU source is not included.
- **Berkeley SoftFloat Release 3e**: Copyright 2011-2018 Regents of the University of California; BSD-3-Clause. See the [upstream license](src/core/3rdparty/softfloat3e/COPYING.txt), [integration notes](src/core/3rdparty/softfloat3e/C1-SOURCE-SUBSET.md) and [upstream source manifest](src/core/3rdparty/softfloat3e/VENDOR-MANIFEST.sha256). The original C1 portable configuration `platform.h` is GPL-3.0-or-later; the arithmetic source files retain their upstream license. SoftFloat Release 2b is not included.
- **xterm.js 6.0.0**: MIT, locally bundled as `src/app/static/xterm-v6.mjs` and `src/app/static/xterm-v6.css`, with [license text](src/app/static/xterm-license.txt). Source: [xterm.js 6.0.0](https://github.com/xtermjs/xterm.js/tree/6.0.0). Obtain the upstream corresponding source or include it with a binary distribution; the license text is preserved.
- **Cabinet, grille and keyswitch artwork**: retained from the VAXBARN browser exhibit, separately identified as exhibit artwork rather than asserted to be third-party GPL code.

## Build-time software

- **WASI SDK 33.0**: download from the [official release](https://github.com/WebAssembly/wasi-sdk/releases/tag/wasi-sdk-33). LLVM/compiler-rt are Apache-2.0 WITH LLVM-exception; wasi-libc has its own MIT/BSD/Apache notices. Keep applicable upstream runtime notices when distributing compiled WASM (see [wasi-libc](https://github.com/WebAssembly/wasi-libc) and [LLVM's license](https://llvm.org/LICENSE.txt)). The SDK itself is not shipped with this repository.

## Firmware and guest disk images

Original firmware, Convex UNIX, XFOIL and associated boot media are **not relicensed** by this project. They are separate runtime inputs, not included in the repository. The [media download instructions](README.md#1-prepare-the-guest-media) retrieve a published reference demonstration image set and matching ROM dumps. Compatible media from other sources can be used where supported. Review the applicable rights and licenses before redistributing firmware, guest software or disk images.
