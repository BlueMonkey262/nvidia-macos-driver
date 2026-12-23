#!/usr/bin/env python3
"""mkimage.py nv-kernel.o_binary OUTDIR: links the resource manager core of NVIDIA's own Linux driver (branch 580, the last one
for Volta) into one flat image that NVRMVolta.kext can place in the kernel.

The core is compiled with the Linux kernel's code model: 74,945 of its instructions hold a sign-extended 32-bit address, so as it
comes it only runs in the top 2 GiB of the address space. macOS shuffles the areas of its kernel map at every boot and often has one
of its own there. So every such instruction is rewritten here to address relative to itself: "mov $address, register" becomes "lea"
in place (same length), all others jump to a small piece of code of their own that does the same (relocatable()). The image then
runs at any address, and only the 64-bit addresses in its tables have to be moved when it is loaded.

Nothing of NVIDIA's is in this repository: the input comes from NVIDIA's own .run file and the outputs stay on the user's machine.
Needs GNU binutils (as, ld, objcopy) for x86_64 ELF, pyelftools and capstone.
Writes: core.img (the image), nvv_tables.S and nvv_imports.inc (the kext's side of the calls in both directions).
"""
import bisect, os, re, struct, subprocess, sys
import capstone
from elftools.elf.elffile import ELFFile

BASE = 0xffffffffa0000000            # where the image is linked; it runs anywhere once the loader has added the distance to the listed places
MAGIC = b"NVVIMG01"
PAGE = 4096
STUB_ROOM = 4 << 20             # space behind the core's code for the rewritten instructions
R64, PC32, S32, PLT32 = 1, 2, 11, 4
HEADER = "<8s16Q"

# Variables (not functions) the core expects from the operating system layer. The image holds them; the loader copies the layer's
# values in before the first call. name -> bytes reserved.
DATA = {"os_page_size": 8, "os_page_mask": 8, "os_page_shift": 8, "os_max_page_size": 8, "os_cc_enabled": 8, "os_cc_sev_snp_enabled": 8,
        "os_cc_sme_enabled": 8, "os_cc_snp_vtom_enabled": 8, "os_cc_tdx_enabled": 8, "nvidia_caps_root": 8,
        "os_imex_channel_is_supported": 8, "os_dma_buf_enabled": 8, "nv_is_rm_firmware_supported_os": 8, "nv_parms": 16384}


def run(*a):
    subprocess.run(a, check=True)


GROUP = [("rax", "eax", "ax", "al", "ah"), ("rbx", "ebx", "bx", "bl", "bh"), ("rcx", "ecx", "cx", "cl", "ch"), ("rdx", "edx", "dx", "dl", "dh"),
         ("rsi", "esi", "si", "sil"), ("rdi", "edi", "di", "dil"), ("rbp", "ebp", "bp", "bpl")] \
    + [(f"r{i}", f"r{i}d", f"r{i}w", f"r{i}b") for i in range(8, 16)]
WHOLE = {n: g[0] for g in GROUP for n in g}


def relocatable(flat, text_size, stub_at, places, starts, tmp):
    """Rewrites the instructions at the given places (offsets of their 32-bit address) in flat; returns the stubs' code and a list
    (offset, length, stub offset or None) for tools/test_nvv_rewrite.py."""
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    md.detail = True
    X = capstone.x86
    named = set()

    def near(a):        # an address relative to the instruction; the assembler would take a bare number for the distance itself
        a &= (1 << 64) - 1
        named.add(a)
        return f"[rip + T_{a:x}]"
    todo = {}
    for o in places:
        todo.setdefault(starts[bisect.bisect_right(starts, o) - 1], set()).add(o)
    asm, done, sites = [".intel_syntax noprefix", ".text"], [], []

    def operand(ins, m, end, up, extra=None, disp=None):
        name = lambda r: ins.reg_name(r)
        d = m.disp if disp is None else disp
        if m.base == X.X86_REG_RIP:
            return near(BASE + end + d)
        if not m.base and not m.index and not extra:
            return f"ds:{d:#x}"
        t = [name(m.base)] if m.base else []
        if extra:
            t.append(extra)
        if m.index:
            t.append(f"{name(m.index)}*{m.scale}")
        if m.base == X.X86_REG_RSP:
            d += up
        return "[" + " + ".join(t) + (f" + {d:#x}" if d >= 0 else f" - {-d:#x}") + "]"

    for fs, want in sorted(todo.items()):
        i = bisect.bisect_right(starts, fs)
        fe = starts[i] if i < len(starts) else text_size
        for ins in md.disasm(bytes(flat[fs:fe]), fs):
            hit = [o for o in range(ins.address + 1, ins.address + ins.size - 3) if o in want]
            if not hit:
                continue
            assert len(hit) == 1, hex(ins.address)
            o = hit[0]
            want.discard(o)
            at, n, end = ins.address, ins.size, ins.address + ins.size
            target = struct.unpack_from("<i", flat, o)[0] & (1 << 64) - 1
            rex, op, modrm = flat[at], flat[at + 1], flat[at + 2]
            if n == 7 and o == at + 3 and rex in (0x48, 0x49) and op == 0xc7 and 0xc0 <= modrm <= 0xc7:
                # mov r/m64, imm32 -> lea r64, [rip + distance]; the register moves from the r/m field to the reg field
                flat[at:end] = bytes((0x4c if rex & 1 else 0x48, 0x8d, (modrm & 7) << 3 | 5)) + struct.pack("<i", target - BASE - end)
                done.append((at, n, None))
                continue
            assert n >= 5, hex(at)
            used = {WHOLE.get(ins.reg_name(r)) for rs in ins.regs_access() for r in rs}
            s = next(r for r in ("r11", "r10", "r9", "r8", "rax", "rcx", "rdx") if r not in used)
            is_imm = ins.imm_offset and at + ins.imm_offset == o
            is_disp = ins.disp_offset and at + ins.disp_offset == o
            assert is_imm != is_disp, hex(at)
            body = [f"lea {s}, {near(target)}"]
            m = ins.mnemonic
            mem = [x.mem for x in ins.operands if x.type == X.X86_OP_MEM]
            if is_imm and m == "push":
                body.append(f"xchg qword ptr [rsp], {s}")
            elif is_imm and m in ("mov", "cmp", "add", "sub", "xor", "or", "and", "test") and ins.operands[0].size == 8:
                dst = "qword ptr " + operand(ins, mem[0], end, 8) if mem else ins.reg_name(ins.operands[0].reg)
                assert dst != "rsp", hex(at)
                body += [f"{m} {dst}, {s}", f"pop {s}"]
            elif is_disp and m not in ("push", "pop", "call", "jmp") and "rsp" not in [ins.reg_name(x.reg) for x in ins.operands if x.type == X.X86_OP_REG]:
                q = mem[0]
                if q.base and q.index:
                    base = ins.reg_name(q.base)
                    body.append(f"lea {s}, [{s} + {base}{' + 8' if base == 'rsp' else ''}]")
                    new = f"[{s} + {ins.reg_name(q.index)}*{q.scale}]"
                elif q.base:
                    new = operand(ins, q, end, 8, extra=s, disp=0)
                else:
                    new = f"[{s} + {ins.reg_name(q.index)}*{q.scale}]" if q.index else f"[{s}]"
                text, k = re.subn(r"\[[^\]]*\]", new, ins.op_str)
                assert k == 1, hex(at)
                body += [f"{m} {text}", f"pop {s}"]
            else:
                sys.exit(f"STOP: no rewrite for {at:#x}: {m} {ins.op_str}")
            k = len(sites)
            asm.append(f"S{k}: push {s}\n" + "\n".join(body) + f"\njmp {BASE + end:#x}")
            sites.append((at, n))
        assert not want, f"not reached by the disassembler: {[hex(o) for o in sorted(want)][:5]}"
    asm.append(".section .index,\"a\"\n" + "\n".join(f".long S{k} - S0" for k in range(len(sites))))
    p = lambda e: os.path.join(tmp, "stubs." + e)
    with open(p("s"), "w") as f:
        f.write("\n".join(asm) + "\n")
    with open(p("ld"), "w") as f:
        f.write("".join(f"T_{a:x} = {a:#x};\n" for a in sorted(named)))
    run("as", "--64", "-o", p("o"), p("s"))
    run("ld", "-m", "elf_x86_64", "-e", "0", "--no-relax", f"-Ttext={BASE + stub_at:#x}", "--section-start=.index=0x1000", "-o", p("elf"), p("o"), p("ld"))
    e = ELFFile(open(p("elf"), "rb"))
    code, index = e.get_section_by_name(".text"), struct.unpack(f"<{len(sites)}I", e.get_section_by_name(".index").data())
    assert code["sh_addr"] == BASE + stub_at and code["sh_size"] <= STUB_ROOM, "the stubs need more room"
    for (at, n), k in zip(sites, index):
        flat[at:at + n] = b"\xe9" + struct.pack("<i", stub_at + k - at - 5) + b"\xcc" * (n - 5)
        done.append((at, n, stub_at + k))
    return code.data(), done


def main():
    src, out = sys.argv[1], sys.argv[2]
    os.makedirs(out, exist_ok=True)
    p = lambda n: os.path.join(out, n)
    elf = ELFFile(open(src, "rb"))
    syms = list(elf.get_section_by_name(".symtab").iter_symbols())
    undef = sorted({s.name for s in syms if s["st_shndx"] == "SHN_UNDEF" and s.name})
    exports = sorted(s.name for s in syms if s["st_info"].bind == "STB_GLOBAL" and s["st_shndx"] != "SHN_UNDEF" and s["st_info"].type == "STT_FUNC"
                     and not s.name.startswith("_nv"))
    thunks = [n for n in undef if n.startswith("__x86_indirect_thunk_")]
    data = [n for n in undef if n in DATA]
    funcs = [n for n in undef if n not in thunks and n not in data]

    # every data reference must be in DATA, or the core would read a jump instruction as a number
    calls = {}
    text = elf.get_section_by_name(".text").data()
    for off, info, _ in struct.iter_unpack("<QQq", elf.get_section_by_name(".rela.text").data()):
        s = syms[info >> 32]
        if s["st_shndx"] == "SHN_UNDEF" and s.name in funcs and not (info & 0xffffffff in (PC32, PLT32) and text[off - 1] in (0xe8, 0xe9)):
            calls.setdefault(s.name, hex(off))
    if calls:
        sys.exit(f"STOP: used as data but not listed in DATA: {calls}")

    with open(p("glue.s"), "w") as f:
        f.write('.section .text.nvv,"ax"\n')
        for n in thunks:
            r = n.rsplit("_", 1)[1]
            f.write(f".globl {n}\n.balign 32\n{n}:\n call 1f\n2: pause\n lfence\n jmp 2b\n1: mov %{r},(%rsp)\n ret\n")
        for i, n in enumerate(funcs):
            f.write(f".globl {n}\n.balign 16\n{n}: jmp *nvv_slots+{8 * i}(%rip)\n")
        f.write(f'.section .data.nvv,"aw"\n.balign 64\n.globl nvv_slots\nnvv_slots: .zero {8 * len(funcs)}\n')
        for n in data:
            f.write(f".balign 64\n.globl {n}\n{n}: .zero {DATA[n]}\n")
        f.write('.section .note.GNU-stack,"",@progbits\n')
    run("as", "--64", "-o", p("glue.o"), p("glue.s"))
    with open(p("image.ld"), "w") as f:
        f.write(f"""SECTIONS {{
  . = {BASE:#x};
  .text : {{ *(.text) *(.text.nvv) }}
  . = ALIGN({PAGE});
  . += {STUB_ROOM};
  .rodata : {{ *(.rodata) }}
  . = ALIGN({PAGE});
  .data : {{ *(.data) *(.data.nvv) }}
  . = ALIGN(64);
  .bss : {{ *(.bss) }}
  /DISCARD/ : {{ *(.comment) *(.note*) *(.eh_frame) }}
}}
""")
    run("ld", "-m", "elf_x86_64", "-static", "--no-relax", "--emit-relocs", "-z", "noexecstack", "--no-warn-rwx-segments", "-T", p("image.ld"), "-e", "0",
        "-o", p("core.elf"), src, p("glue.o"))

    e = ELFFile(open(p("core.elf"), "rb"))
    sec = {s.name: s for s in e.iter_sections()}
    t, ro, d, b = (sec[n] for n in (".text", ".rodata", ".data", ".bss"))
    end_file = d["sh_addr"] + d["sh_size"] - BASE
    total = (b["sh_addr"] + b["sh_size"] - BASE + PAGE - 1) & ~(PAGE - 1)
    flat = bytearray(end_file)
    for s in (t, ro, d):
        o = s["sh_addr"] - BASE
        flat[o:o + s["sh_size"]] = s.data()
    fix32, fix64 = [], []
    for name in (".rela.text", ".rela.rodata", ".rela.data"):
        if name not in sec:
            continue
        for off, info, _ in struct.iter_unpack("<QQq", sec[name].data()):
            ty = info & 0xffffffff
            if ty == S32:
                fix32.append(off - BASE)
            elif ty == R64:
                fix64.append(off - BASE)
            elif ty not in (PC32, PLT32):
                sys.exit(f"STOP: relocation type {ty} at {off:#x}")
    top = BASE + total
    for o in fix32:                  # each stored address must lie inside the image, or the linker truncated it
        v = struct.unpack_from("<i", flat, o)[0] & 0xffffffffffffffff
        assert BASE - PAGE <= v <= top + PAGE, (hex(o), hex(v))
    addr = {s.name: s["st_value"] - BASE for s in sec[".symtab"].iter_symbols() if s.name}
    with open(p("original.bin"), "wb") as f:      # for tools/test_nvv_rewrite.py
        f.write(flat)
    starts = sorted({s["st_value"] - BASE for s in sec[".symtab"].iter_symbols() if s["st_info"].type == "STT_FUNC" and s["st_value"] >= BASE})
    stub_at = (t["sh_size"] + PAGE - 1) & ~(PAGE - 1)
    stubs, done = relocatable(flat, t["sh_size"], stub_at, fix32, starts, out)
    flat[stub_at:stub_at + len(stubs)] = stubs
    with open(p("rewritten.bin"), "wb") as f:
        f.write(b"".join(struct.pack("<III", a, n, s or 0) for a, n, s in sorted(done)))
    assert len(done) == len(fix32)
    n32, fix32 = len(fix32), []

    def table(names):
        r = b""
        for n in names:
            r += struct.pack("<I", addr[n]) + n.encode() + b"\0"
        return r
    body = bytes(flat)
    parts, pos = [], PAGE
    for blob in (body, struct.pack(f"<{len(fix32)}I", *fix32), struct.pack(f"<{len(fix64)}I", *fix64),
                 b"".join(n.encode() + b"\0" for n in funcs), table(data), table(exports)):
        parts.append((pos, blob))
        pos = (pos + len(blob) + PAGE - 1) & ~(PAGE - 1)
    hdr = struct.pack(HEADER, MAGIC, BASE, total, len(body), ro["sh_addr"] - BASE, d["sh_addr"] - BASE, len(fix32), len(fix64), len(funcs), len(data),
                      len(exports), addr["nvv_slots"], *[o for o, _ in parts[1:]])
    with open(p("core.img"), "wb") as f:
        f.write(hdr)
        for o, blob in parts:
            f.seek(o)
            f.write(blob)
        f.truncate(pos)

    with open(p("nvv_tables.S"), "w") as f:      # Mach-O assembly: the core's functions under their own names, through slots
        f.write(".text\n")
        for i, n in enumerate(exports):
            f.write(f".globl _{n}\n.p2align 4\n_{n}: jmpq *_nvv_export_slots+{8 * i}(%rip)\n")
        f.write(".const\n.globl _nvv_export_names\n_nvv_export_names:\n" + "".join(f' .asciz "{n}"\n' for n in exports) + " .byte 0\n")
        f.write(f".globl _nvv_export_slots\n.zerofill __DATA,__bss,_nvv_export_slots,{8 * len(exports)},4\n")
    with open(p("nvv_imports.inc"), "w") as f:
        f.write("".join(f"NVV_FUNC({n})\n" for n in funcs) + "".join(f"NVV_DATA({n}, {DATA[n]})\n" for n in data))
    print(f"core.img {pos >> 20} MiB, {total >> 20} MiB in memory: text {t['sh_size']:#x} rodata {ro['sh_size']:#x} data {d['sh_size']:#x} bss {b['sh_size']:#x};"
          f" {len(funcs)} functions and {len(data)} variables wanted, {len(exports)} offered, {n32} instructions rewritten ({len(stubs) >> 10} KiB of stubs), {len(fix64)} addresses to move")


main()
