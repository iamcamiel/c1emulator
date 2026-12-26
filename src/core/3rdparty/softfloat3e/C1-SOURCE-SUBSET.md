# Berkeley SoftFloat Release 3e integration

Upstream: https://www.jhauser.us/arithmetic/SoftFloat.html

Official release archive: https://www.jhauser.us/arithmetic/SoftFloat-3e.zip
SHA-256 of archive downloaded from the author's site: `21130ce885d35c1fe73fc1e1bf2244178167e05c6747cad5f450cc991714c746`.

This directory contains a source subset for the Convex JP's IEEE f32/f64 addition, subtraction, multiplication and conversions, plus their integer primitives and 8086-SSE NaN specialization. Each arithmetic source/header is copied unmodified from Release 3e; `platform.h` is a new portable C1 target configuration, not an upstream file. See `COPYING.txt` for the upstream BSD-3-Clause license. `VENDOR-MANIFEST.sha256` records the included upstream files.

The C1 JP wrapper still enforces the C1 architecture's reserved-input handling, denormal flush, sticky PSW exception bits, cancellation sign and division rounding. The native D/S conversion and C1-specific division are not replaced with the generic IEEE implementation. The 68000 SPU and IOP do not use a 68k floating-point coprocessor or PMMU.
