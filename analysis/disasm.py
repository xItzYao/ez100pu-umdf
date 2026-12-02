"""Disassemble every function listed in .pdata, annotating imports, data refs and calls."""
import struct
import sys

import capstone
import pefile

path, out = sys.argv[1], sys.argv[2]
pe = pefile.PE(path)
base = pe.OPTIONAL_HEADER.ImageBase
image = pe.get_memory_mapped_image()

imports = {}
for entry in pe.DIRECTORY_ENTRY_IMPORT:
    for imp in entry.imports:
        imports[imp.address - base] = imp.name.decode()

# Functions from the exception directory (RUNTIME_FUNCTION: begin, end, unwind).
funcs = {}
exc = pe.OPTIONAL_HEADER.DATA_DIRECTORY[3]
for off in range(exc.VirtualAddress, exc.VirtualAddress + exc.Size, 12):
    b, e, _ = struct.unpack_from("<III", image, off)
    if b:
        funcs[b] = max(funcs.get(b, 0), e)
# Chained unwind entries can split one function; merge contiguous ranges.
entry_rva = pe.OPTIONAL_HEADER.AddressOfEntryPoint
funcs.setdefault(entry_rva, entry_rva + 0x200)


def section_of(rva):
    for s in pe.sections:
        if s.VirtualAddress <= rva < s.VirtualAddress + max(s.Misc_VirtualSize, s.SizeOfRawData):
            return s.Name.rstrip(b"\0").decode()
    return "?"


md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
md.detail = True
callers = {}
lines = []
for start in sorted(funcs):
    end = funcs[start]
    lines.append(f"\n;===== sub_{start:05x}  ({section_of(start)}, {end - start:#x} bytes)")
    for ins in md.disasm(bytes(image[start:end]), start):
        note = ""
        for op in ins.operands:
            if op.type == capstone.x86.X86_OP_MEM and op.mem.base == capstone.x86.X86_REG_RIP:
                target = ins.address + ins.size + op.mem.disp
                if target in imports:
                    note = f"  ; {imports[target]}"
                else:
                    note = f"  ; [{section_of(target)}:{target:#07x}]"
            elif op.type == capstone.x86.X86_OP_IMM and ins.mnemonic in ("call", "jmp") and op.imm in funcs:
                note = f"  ; -> sub_{op.imm:05x}"
                if ins.mnemonic == "call":
                    callers.setdefault(op.imm, set()).add(start)
        lines.append(f"  {ins.address:05x}: {ins.mnemonic:6} {ins.op_str}{note}")

lines.append("\n;===== call graph (callee <- callers)")
for f in sorted(callers):
    lines.append(f"sub_{f:05x} <- " + ", ".join(f"sub_{c:05x}" for c in sorted(callers[f])))
open(out, "w").write("\n".join(lines))
print(f"{len(funcs)} functions, {len(lines)} lines")
