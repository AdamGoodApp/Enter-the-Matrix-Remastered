"""Fill zero entries of an xbe_symbols config from XbSymbolDatabaseCLI output.
Usage: python merge_xbsdb.py <config.toml> <xbsdb.txt> <out.toml>
Writes the merged config and prints a report: filled, conflicts, still missing.
Only addresses and argument registers are taken from the scanner, no pattern data.
"""
import re
import sys

DATA_MAP = {
    "D3D_pDevice": "D3D_g_pDevice",
    "D3D_RenderState": "D3D_g_RenderState",
    "D3D_DeferredTextureState": "D3D_g_DeferredTextureState",
    "D3D_Streams": "D3D_g_Stream",
    "XPP_GamepadType": "g_DeviceType_Gamepad",
    "XPP_MemoryUnitType": "g_DeviceType_MU",
}

fun_re = re.compile(r"^([A-Z0-9]+)__(FUN|VAR)__(?:(\w+?)__)?(\w+?)(\(.*?\))? = 0x([0-9a-fA-F]+)\s*$")


def load_xbsdb(path):
    funs, vars_ = {}, {}
    for line in open(path, encoding="latin-1"):
        m = fun_re.match(line.strip())
        if not m:
            continue
        lib, kind, conv, name, args, addr = m.groups()
        addr = int(addr, 16)
        if kind == "VAR":
            vars_.setdefault(name, addr)
            continue
        abi = None
        lt = re.match(r"(\w+?)_(\d+)__LTCG_(\w+)$", name)
        if lt:
            base, pop, regs = lt.group(1), int(lt.group(2)), lt.group(3)
            slots = {int(r[-1]): r[:-1] for r in regs.split("_")}
            n = len(slots) + pop // 4
            abi = [slots.get(i + 1, "stack") for i in range(n)]
            name = base
        names = {name, re.sub(r"__r\d+$", "", name), re.sub(r"_\d+$", "", name)}
        for nm in names:
            funs.setdefault(nm, (addr, abi, conv))
    return funs, vars_


def main():
    cfg, sdb, out = sys.argv[1:4]
    funs, vars_ = load_xbsdb(sdb)
    lines = open(cfg, encoding="utf-8").read().splitlines()
    section, filled, conflicts, missing, abis = None, [], [], [], {}
    res = []
    for line in lines:
        s = re.match(r"^\[(\w+)\]", line)
        if s:
            section = s.group(1)
        m = re.match(r"^(\w+)(\s*)= (0x[0-9A-Fa-f]+|0)\b(.*)$", line)
        if m and section in ("symbols", "data"):
            name, pad, val, rest = m.groups()
            val = int(val, 16)
            if section == "symbols":
                hit = funs.get(name)
            else:
                v = vars_.get(DATA_MAP.get(name, name))
                hit = (v, None, None) if v is not None else None
            if hit:
                addr, abi, conv = hit
                if val == 0:
                    line = f"{name}{pad}= 0x{addr:X}{rest}"
                    filled.append(name)
                    if abi:
                        abis[name] = abi
                elif val != addr:
                    conflicts.append(f"{name}: tool 0x{val:X}, scanner 0x{addr:X}")
                elif abi:
                    abis[name] = abi
            elif val == 0:
                missing.append(name)
        res.append(line)
    # [abi]: keep existing, add scanner-derived
    text = "\n".join(res) + "\n"
    abi_lines = []
    for name, abi in sorted(abis.items()):
        if re.search(rf"^{name} = \[", text, re.M):
            text = re.sub(rf"^{name} = \[.*$", f"{name} = {abi!r}  # from scanner".replace("'", '"'), text, flags=re.M)
        else:
            abi_lines.append(f"{name} = {abi!r}  # from scanner".replace("'", '"'))
    if abi_lines:
        if "[abi]" not in text:
            text += "\n[abi]\n"
        text = text.rstrip("\n") + "\n" + "\n".join(abi_lines) + "\n"
    open(out, "w", encoding="utf-8").write(text)
    print(f"filled {len(filled)}: {' '.join(filled)}\n")
    print(f"conflicts {len(conflicts)}:\n  " + "\n  ".join(conflicts) + "\n")
    print(f"abi {len(abis)}: " + ", ".join(f"{k}={v}" for k, v in sorted(abis.items())) + "\n")
    print(f"still missing {len(missing)}: {' '.join(missing)}")


if __name__ == "__main__":
    main()
