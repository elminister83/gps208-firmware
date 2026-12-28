"""Builds the GPS208 firmware: python firmware/build.py

Uses the compiler and the WCH package unpacked under tools/. Output goes to
firmware/build/. Nothing is written to the chip.
"""
import gzip
import pathlib
import subprocess
import sys

FW = pathlib.Path(__file__).resolve().parent
TOOLS = FW.parent / "tools"
GCC = next(TOOLS.glob("gcc/*/bin/arm-none-eabi-gcc.exe"))
BIN = GCC.parent
SDK = TOOLS / "evt" / "EVT" / "EXAM" / "SRC"
OUT = FW / "build"

CPU = ["-mcpu=cortex-m0", "-mthumb"]
CFLAGS = CPU + ["-Os", "-g", "-std=gnu11", "-ffunction-sections", "-fdata-sections", "-fno-common",
                "-D__nop()=__asm volatile(\"nop\")",     # Keil intrinsic used by the WCH drivers
                "-I", str(FW / "src"), "-I", str(FW / "wch"), "-I", str(FW / "unifi"),
                "-isystem", str(SDK / "StdPeriphDriver" / "inc"), "-isystem", str(SDK / "CMSIS" / "Include")]
# warnings for our code; vendor code is compiled as it comes
OURS = ["-Wall", "-Wextra", "-Wno-unused-parameter"]
SDK_FILES = ["sys", "clk", "gpio", "uart1", "uart3", "flash", "pwr"]


def run(*args):
    r = subprocess.run([str(a) for a in args], capture_output=True, text=True)
    if r.stdout:
        print(r.stdout, end="")
    if r.stderr:
        print(r.stderr, end="")
    if r.returncode:
        sys.exit("build failed")


def web_page():
    data = (FW / "web" / "index.html").read_bytes().replace(b"\r\n", b"\n")
    data = gzip.compress(data, 9, mtime=0)
    rows = ",\n".join(",".join(str(b) for b in data[i:i + 24]) for i in range(0, len(data), 24))
    (OUT / "web_page.c").write_text(
        "#include <stdint.h>\n"
        f"const uint8_t web_page[] = {{\n{rows}\n}};\n"
        f"const uint32_t web_page_len = {len(data)};\n")
    return OUT / "web_page.c"


def main():
    OUT.mkdir(exist_ok=True)
    sources = [(p, OURS) for d in ("src", "unifi") for p in sorted((FW / d).glob("*.c"))]
    sources += [(FW / "wch" / "eth_driver.c", [])]
    sources += [(SDK / "StdPeriphDriver" / f"CH57x_{n}.c", []) for n in SDK_FILES]
    sources += [(web_page(), [])]
    objects = []
    for src, extra in sources:
        obj = OUT / (src.stem + ".o")
        if src.name == "boot.c":        # it must not call into the program or a library
            extra = extra + ["-ffreestanding", "-fno-tree-loop-distribute-patterns", "-fno-jump-tables", "--param=min-pagesize=0"]
        run(GCC, *CFLAGS, *extra, "-c", src, "-o", obj)
        objects.append(obj)
    elf = OUT / "gps208.elf"
    run(GCC, *CPU, *objects, "-T", FW / "link.ld", "-nostartfiles", "--specs=nano.specs", "--specs=nosys.specs",
        "-Wl,--gc-sections", "-Wl,--no-wchar-size-warning", "-Wl,--no-warn-rwx-segments", "-Wl,--print-memory-usage", f"-Wl,-Map={OUT / 'gps208.map'}",
        "-L", FW / "wch", "-lch57xnet", "-o", elf)
    # .bin: for the web page, the program alone. .hex: for the serial programmer, with boot.c too.
    run(BIN / "arm-none-eabi-objcopy.exe", "-O", "binary", "--remove-section=.boot", elf, OUT / "gps208.bin")
    run(BIN / "arm-none-eabi-objcopy.exe", "-O", "ihex", elf, OUT / "gps208.hex")
    run(BIN / "arm-none-eabi-size.exe", elf)
    print("ok:", OUT / "gps208.bin", (OUT / "gps208.bin").stat().st_size, "bytes")


if __name__ == "__main__":
    main()
