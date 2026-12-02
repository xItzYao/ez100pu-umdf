"""Disassemble an arbitrary RVA range: disrange.py <sys> <start_hex> <end_hex>"""
import sys, capstone, pefile
pe = pefile.PE(sys.argv[1]); img = pe.get_memory_mapped_image()
s, e = int(sys.argv[2], 16), int(sys.argv[3], 16)
md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
for i in md.disasm(bytes(img[s:e]), s):
    print(f"  {i.address:05x}: {i.mnemonic:6} {i.op_str}")
