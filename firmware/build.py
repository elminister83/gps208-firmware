"""Builds the GPS208 firmware: python firmware/build.py

Uses the compiler and the WCH package unpacked under tools/. Output goes to
firmware/build/. Nothing is written to the chip.
"""
import gzip
import os
import pathlib
import re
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


# the program is optimised as a whole (boot.c stays on its own: it shares nothing)
LTO = ["-flto"]

if os.environ.get("DIAG"):      # bring-up build, prints network counters
    CFLAGS = CFLAGS + ["-DDIAG"]


def run(*args, cwd=None):
    r = subprocess.run([str(a) for a in args], capture_output=True, text=True, cwd=cwd)
    if r.stdout:
        print(r.stdout, end="")
    if r.stderr:
        print(r.stderr, end="")
    if r.returncode:
        sys.exit("build failed")


def compact(page):
    """without comments, indentation and empty lines; line ends stay, the script needs them"""
    page = re.sub(rb"/\*.*?\*/", b"", page, flags=re.S)
    return b"\n".join(l.strip() for l in page.split(b"\n") if l.strip())


def web_page():
    data = (FW / "web" / "index.html").read_bytes().replace(b"\r\n", b"\n")
    data = gzip.compress(compact(data), 9, mtime=0)
    rows = ",\n".join(",".join(str(b) for b in data[i:i + 24]) for i in range(0, len(data), 24))
    (OUT / "web_page.c").write_text(
        "#include <stdint.h>\n"
        f"const uint8_t web_page[] = {{\n{rows}\n}};\n"
        f"const uint32_t web_page_len = {len(data)};\n")
    return OUT / "web_page.c"


PAGE = 256
BAD_PAGES = FW.parent / "local" / "bad-pages.txt"     # flash pages of one chip that do not take data


def bad_pages():
    if not BAD_PAGES.exists():
        return []
    lines = (l.split("#")[0].strip() for l in BAD_PAGES.read_text().splitlines())
    return sorted({int(l, 16) for l in lines if l})


def input_sections(map_file):
    """(file, section, size) of every piece of program and constants in a linked map"""
    text = map_file.read_text(errors="replace")
    text = text[text.index("Linker script and memory map"):]
    # "name address size file", the name on a line of its own when it is long
    found = re.findall(r"^ (\S+)(?:\n +|[ \t]+)0x[0-9a-f]+[ \t]+0x([0-9a-f]+) (.+)$", text, re.M)
    pieces, whole = [], set()
    for section, size, file in found:
        if not re.match(r"\.text|\.rodata|i\.|\.constdata|\.conststring", section) or ".str" in section:
            continue        # strings get merged: they stay together in the last region
        file = file.strip().replace("\\", "/").rsplit("/", 1)[-1]
        member = re.match(r"(.+\.a)\((.+)\)$", file)
        if member:
            file = f"*{member[1]}:{member[2]}"
        if file != "boot.o" and int(size, 16):
            pieces.append((file, section, int(size, 16)))
            # the objects of the whole-program step have a new name at every link
            if re.search(r"\.ltrans\d*\.ltrans\.o$", file):
                whole.add(section)
    sizes = {}
    for file, section, size in pieces:          # those are picked by section name alone
        key = ("*", section) if section in whole else (file, section)
        sizes[key] = sizes.get(key, 0) + ((size + 3) & ~3)
    return [(file, section, size) for (file, section), size in sizes.items()]


def linker_script(bad, map_file):
    """link.ld with the program spread around the pages that do not take data: the largest
    pieces go into the lower regions, whatever is left goes into the last one"""
    script = (FW / "link.ld").read_text()
    start, end = 0x400, 0x400 + 0x1EA00
    assert all(p % PAGE == 0 and start < p < end for p in bad), "bad page outside the program or not a page"
    regions, at = [], start
    for p in bad:
        if p > at:
            regions.append((at, p))
        at = p + PAGE
    regions.append((at, end))
    free = [b - a - 16 for a, b in regions[:-1]]
    free[0] -= 256      # vectors and the firmware id
    chosen = [[] for _ in free]
    for file, section, size in sorted(input_sections(map_file), key=lambda x: (-x[2], x[0], x[1])):
        need = (size + 3) & ~3
        fits = [i for i, room in enumerate(free) if room >= need]
        if fits:
            i = min(fits, key=lambda i: free[i])
            free[i] -= need
            chosen[i].append(f"{file}({section})")
    memory = "".join(f"  F{i} (rx)  : ORIGIN = {a:#x}, LENGTH = {b - a:#x}\n" for i, (a, b) in enumerate(regions))
    text = "".join(f"  .text{i} : {{ {' '.join(c)} }} > F{i}\n" for i, c in enumerate(chosen) if c)
    last = f"F{len(regions) - 1}"
    text += f"  .text : {{ . = ALIGN(4); *(.text*) *(.rodata*) *(i.*) *(.constdata) *(.conststring) . = ALIGN(4); }} > {last}\n"

    def replace(old, new):
        nonlocal script
        assert script.count(old) == 1, "link.ld changed: " + old
        script = script.replace(old, new)

    replace("  FLASH (rx)  : ORIGIN = 0x00000400, LENGTH = 0x1EA00      /* APP_BASE, APP_MAX */\n", memory)
    replace("KEEP(*(.fwid)) } > FLASH", "KEEP(*(.fwid)) } > F0")
    replace("  .text : { . = ALIGN(4); *(.text*) *(.rodata*) . = ALIGN(4); } > FLASH\n", text)
    replace("  .ARM.exidx : { *(.ARM.exidx*) } > FLASH", f"  .ARM.exidx : {{ *(.ARM.exidx*) }} > {last}")
    replace("*(.data*) . = ALIGN(4); _edata = .; } > RAM AT > FLASH", f"*(.data*) . = ALIGN(4); _edata = .; }} > RAM AT > {last}")
    out = OUT / "link.ld"
    out.write_text(script)
    return out


def check_pages(bad):
    """nothing of the program may lie in a page that does not take data"""
    image = (OUT / "gps208.bin").read_bytes()
    for p in bad:
        part = image[p - 0x400:p - 0x400 + PAGE]
        if part.count(0xFF) != len(part):
            sys.exit(f"build failed: program bytes in the bad page {p:#x}")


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
        elif src.parent.name in ("src", "unifi", "build"):    # the vendor's code stays as it is
            extra = extra + LTO
        run(GCC, *CFLAGS, *extra, "-c", src, "-o", obj)
        objects.append(obj)
    elf = OUT / "gps208.elf"
    bad = bad_pages()
    map_file = OUT / "gps208.map"

    def link(script):
        run(GCC, *CFLAGS, *LTO, *[o.name for o in objects], "-T", script, "-nostartfiles", "--specs=nano.specs", "--specs=nosys.specs",
            "-Wl,--gc-sections", "-Wl,--no-wchar-size-warning", "-Wl,--no-warn-rwx-segments", "-Wl,--print-memory-usage", f"-Wl,-Map={map_file}",
            "-L", FW / "wch", "-lch57xnet", "-o", elf, cwd=OUT)

    link(FW / "link.ld")
    if bad:
        link(linker_script(bad, map_file))
    # .bin: for the web page, the program alone. .hex: for the serial programmer, with boot.c too.
    run(BIN / "arm-none-eabi-objcopy.exe", "-O", "binary", "--gap-fill", "0xFF", "--remove-section=.boot", elf, OUT / "gps208.bin")
    run(BIN / "arm-none-eabi-objcopy.exe", "-O", "ihex", elf, OUT / "gps208.hex")
    run(BIN / "arm-none-eabi-size.exe", elf)
    check_pages(bad)
    if bad:
        print("skipped the bad pages:", " ".join(f"{p:#x}" for p in bad))
    print("ok:", OUT / "gps208.bin", (OUT / "gps208.bin").stat().st_size, "bytes")


if __name__ == "__main__":
    main()
