#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Camiel Vanderhoeven
# Module purpose: Native launcher build driver.
# Structure: toolset() selects the host compiler; prepare() generates the
# common core sources and common_build() compiles the dependencies. main()
# links and optionally runs the serial demonstration.
"""Compile the shared C1 emulator core and native launcher for Windows or Linux.

Python 3 and a C99 compiler are required. On Windows run in an x64 Visual
Studio Developer PowerShell using the LLVM clang toolset (which supports
128-bit arithmetic used by the retained CPU). The WASM build script remains
our definition of the common core's source paths and emulation feature flags.
"""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

ROOT=Path(__file__).resolve().parents[2]
ADAPTER=ROOT/"src/wasm"
ENGINE=ROOT/"src/core"


def run(command):
    print(subprocess.list2cmdline([str(x) for x in command]),flush=True)
    subprocess.run([str(x) for x in command],check=True)


def common_build():
    # Keep compiler feature switches and exact common C source paths in sync
    # with the WASM build. Only expand the explicit $ENGINE paths in the source
    # recipe and explicit *.c directory lists (e.g. SoftFloat 3e); no shell
    # execution or arbitrary variable expansion.
    script=(ADAPTER/"build-wasm.sh").read_text(encoding="utf-8")
    definitions=list(dict.fromkeys(re.findall(r"(?<!\S)-D[A-Za-z_]\w*(?:=[A-Za-z0-9_]+)?",script)))
    sources=list(dict.fromkeys(re.findall(r'"\$ENGINE/([^"\n]+\.c)"',script)))
    for directory in re.findall(r'"\$ENGINE/([^"\n]+/)"\*\.c',script):
        matches=sorted((ENGINE/directory).glob("*.c"))
        if not matches:raise ValueError(f"Missing C source directory: {directory}")
        sources.extend(x.relative_to(ENGINE).as_posix() for x in matches)
    includes=list(dict.fromkeys(re.findall(r'-I"\$ENGINE(?:/([^"\n]+))?"',script)))
    if not sources or "jp.c" not in sources or "3rdparty/musashi/m68kcpu.c" not in sources:
        raise ValueError("The shared WASM source recipe changed; update common_build() rather than silently omit sources.")
    return definitions,[ENGINE/s for s in sources],[ENGINE/d for d in includes]


def prepare(out):
    generated=out/"spu-reactor.c"
    run([sys.executable,ADAPTER/"prepare_engine.py",ENGINE,generated])
    if os.name=="nt":
        # The POSIX terminal and sleeping functions belong to the old native
        # stand-alone main. prepare_engine.py removes all their callers: both
        # WASM and this host supply serial I/O and pace actual cycle deltas.
        # Strip unused helpers on Windows instead of making fake POSIX stubs.
        s=generated.read_text(encoding="utf-8").replace("#include <unistd.h>\n","").replace("#include <fcntl.h>\n","")
        start=s.find("static bool web_clock_paced;")
        if start>=0:
            end=s.index("static void web_observe(",start)
            s=s[:start]+s[end:]
        if re.search(r"\b(?:clock_gettime|nanosleep|fcntl|ssize_t|STDIN_FILENO)\b",s):
            raise ValueError("Native POSIX helpers still used in generated reactor; port these calls explicitly.")
        generated.write_text(s,encoding="utf-8",newline="\n")
    return generated


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--cc",default=os.environ.get("CC","clang" if os.name=="nt" else "cc"))
    p.add_argument("--output",type=Path,default=ROOT/"runtime/build/native"/("c1-native.exe" if os.name=="nt" else "c1-native"))
    p.add_argument("--test",action="store_true",help="compile and run the original synthetic serial demonstration")
    p.add_argument("--debug",action="store_true")
    args=p.parse_args()
    compiler=shutil.which(args.cc)
    if compiler is None:
        raise SystemExit("C compiler not found. On Windows install Visual Studio C++ Build Tools and LLVM clang, then start x64 Developer PowerShell.")
    out=args.output.resolve();out.parent.mkdir(parents=True,exist_ok=True)
    generated=prepare(out.parent)
    flags,sources,includes=common_build()
    cmd=[compiler,"-std=c99","-O0" if args.debug else "-O2","-DC1_NATIVE_PERSISTENT=1","-DC1_NATIVE_ETHERNET=1",*flags]
    if args.debug:cmd.append("-g")
    if os.name=="nt":cmd.extend(["-D_CRT_SECURE_NO_WARNINGS","--target=x86_64-pc-windows-msvc"])
    else:cmd.append("-D_POSIX_C_SOURCE=200809L")
    cmd.extend(f"-I{x}" for x in dict.fromkeys([ADAPTER,ENGINE,ENGINE/"3rdparty/musashi",*includes]))
    cmd.extend(["-o",out,generated,ADAPTER/"browser_host.c",ROOT/"src/native/native-main.c",ROOT/"src/native/native-ethernet.c",out.parent/"sasi-reactor.c",out.parent/"xylogics-reactor.c",*sources])
    if os.name=="nt":
        resource=Path(subprocess.check_output([compiler,"-print-resource-dir"],text=True).strip())
        # m68k/JP integer helper routines use the compiler's own 128-bit
        # operations. MSVC-target clang needs the matching compiler-rt lib.
        builtins=resource/"lib/windows/clang_rt.builtins-x86_64.lib"
        if not builtins.is_file():raise FileNotFoundError(f"Missing LLVM compiler-rt library: {builtins}")
        cmd.append(builtins)
    else:cmd.extend(["-lm","-ldl"])
    # SoftFloat 3e may contribute many C files. Windows process command-line
    # length is limited, so use Clang's normal response-file interface.
    if os.name=="nt":
        rsp=out.parent/"compile.rsp"
        rsp.write_text("\n".join(subprocess.list2cmdline([str(x).replace(chr(92),"/")]) for x in cmd[1:])+"\n",encoding="utf-8",newline="\n")
        run([compiler,"@"+str(rsp)])
    else:run(cmd)
    print(f"Built {out}",flush=True)
    if args.test:
        demo=out.parent/"demo.bin"
        run([sys.executable,ROOT/"tools/demo_rom.py",demo])
        run([out,"--demo",demo])
        # Exercise the actual Ethernet frame boundary via an in-memory wire;
        # never open or transmit on a host interface during regression tests.
        test_exe=out.parent/("test-ethernet.exe" if os.name=="nt" else "test-ethernet")
        test_cmd=[compiler,"-std=c99","-O2","-DC1_ETHERNET_TEST=1",
                  "-I"+str(ROOT/"src/native"),"-o",test_exe,
                  ROOT/"tests/test-native-ethernet.c",ROOT/"src/native/native-ethernet.c"]
        if os.name=="nt":test_cmd.extend(["-D_CRT_SECURE_NO_WARNINGS","--target=x86_64-pc-windows-msvc"])
        else:test_cmd.append("-ldl")
        run(test_cmd);run([test_exe])
        # Exercise the actual EXOS controller against bounded in-memory DMA
        # and host Ethernet callbacks, separately from any real interface.
        exos_test=out.parent/("test-exos.exe" if os.name=="nt" else "test-exos")
        exos_cmd=[compiler,"-std=c99","-O2","-DC1_NATIVE_ETHERNET=1",
                  "-I"+str(ENGINE),"-I"+str(ADAPTER),"-o",exos_test,
                  ROOT/"tests/test-exos.c",ENGINE/"exos.c"]
        if os.name=="nt":exos_cmd.extend(["-D_CRT_SECURE_NO_WARNINGS","--target=x86_64-pc-windows-msvc"])
        run(exos_cmd);run([exos_test])

if __name__=="__main__":
    main()
