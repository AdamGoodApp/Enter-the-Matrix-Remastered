"""Compare each config symbol's real convention in default.xbe with the reference one in a signatures.toml.
Usage: python check_abi.py <xbe> <config.toml> <signatures.toml>
For every [symbols] entry with an address and a reference {ret, regs}: decode the function (following jumps inside
it), collect the stack bytes its rets pop and the registers it reads before writing them, and print mismatches.
[abi] entries in the config are reported as such (already handled).
"""
import re
import struct
import sys

import capstone
from capstone import x86

REGS32 = {"eax", "ebx", "ecx", "edx", "esi", "edi", "ebp"}
SUB = {"al": "eax", "ah": "eax", "ax": "eax", "bl": "ebx", "bh": "ebx", "bx": "ebx", "cl": "ecx", "ch": "ecx",
       "cx": "ecx", "dl": "edx", "dh": "edx", "dx": "edx", "si": "esi", "di": "edi", "bp": "ebp"}


def load(path):
    d = open(path, "rb").read()
    nsec, secva = struct.unpack_from("<II", d, 0x11C)
    secs, o = [], secva - 0x10000
    for _ in range(nsec):
        fl, va, vs, ra, rs, nm = struct.unpack_from("<IIIIII", d, o)
        secs.append((va, vs, ra, rs)); o += 56
    return d, secs


def raw(d, secs, va, n):
    for sva, vs, ra, rs in secs:
        if sva <= va < sva + vs:
            off = va - sva
            return d[ra + off: ra + min(rs, off + n)]
    return b""


def analyse(d, secs, md, start):
    """rets pops set and registers read before written, along the first path (linear, follows jmp)."""
    pops, read, written = set(), set(), set()
    seen, work = set(), [start]
    steps = 0
    first_path = True
    while work and steps < 3000:
        va = work.pop()
        while va not in seen and steps < 3000:
            seen.add(va); steps += 1
            code = raw(d, secs, va, 16)
            ins = next(md.disasm(code, va), None)
            if ins is None:
                break
            if first_path:
                r, w = ins.regs_access()
                rr = {SUB.get(ins.reg_name(x), ins.reg_name(x)) for x in r}
                ww = {SUB.get(ins.reg_name(x), ins.reg_name(x)) for x in w}
                if ins.mnemonic == "xor" and len(ins.operands) == 2 and ins.op_str.split(",")[0].strip() == ins.op_str.split(",")[1].strip():
                    rr = set()
                if ins.mnemonic in ("push",) and ins.operands[0].type == x86.X86_OP_REG:
                    rr = set()  # saving a callee-saved register is not a use
                for x in rr & REGS32:
                    if x not in written:
                        read.add(x)
                written |= ww & REGS32
                if ins.mnemonic == "call":
                    written |= {"eax", "ecx", "edx"}
            m = ins.mnemonic
            if m in ("ret", "retn"):
                pops.add(ins.operands[0].imm if ins.operands else 0)
                first_path = False
                break
            if m == "jmp":
                if ins.operands[0].type == x86.X86_OP_IMM:
                    va = ins.operands[0].imm; continue
                first_path = False
                break
            if m.startswith("j") or m.startswith("loop"):
                if ins.operands[0].type == x86.X86_OP_IMM:
                    work.append(ins.operands[0].imm)
            va = ins.address + ins.size
    return pops, read


def main():
    xbe, cfg, sig = sys.argv[1:4]
    d, secs = load(xbe)
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32); md.detail = True
    syms, abi, section = {}, {}, None
    for line in open(cfg, encoding="utf-8"):
        s = re.match(r"^\[(\w+)\]", line)
        if s: section = s.group(1); continue
        m = re.match(r"^(\w+)\s*= (0x[0-9A-Fa-f]+)", line)
        if m and section == "symbols": syms[m.group(1)] = int(m.group(2), 16)
        m = re.match(r"^(\w+) = \[", line)
        if m and section == "abi": abi[m.group(1)] = line.strip()
    ref = {}
    for line in open(sig, encoding="utf-8"):
        m = re.match(r"^(\w+) = \{.*ret = (\d+), regs = \[([^\]]*)\]\}", line)
        if m: ref[m.group(1)] = (int(m.group(2)), {x.strip().strip('"') for x in m.group(3).split(",") if x.strip()})
    bad = 0
    for name, va in sorted(syms.items(), key=lambda x: x[1]):
        if name not in ref:
            continue
        rpop, rregs = ref[name]
        pops, read = analyse(d, secs, md, va)
        read -= {"ebp"} if "ebp" not in rregs else set()
        ok_pop = pops == {rpop} if pops else True
        ok_regs = read == rregs
        if not (ok_pop and ok_regs):
            bad += 1
            tag = "  [abi set]" if name in abi else ""
            print(f"{name:45} {va:08X}  ref pops {rpop:<3} regs {sorted(rregs)}  |  here pops {sorted(pops)} reads {sorted(read)}{tag}")
    print(f"{bad} of {len([n for n in syms if n in ref])} differ")


if __name__ == "__main__":
    main()
