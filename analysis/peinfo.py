"""Dump PE layout, imports and strings of a driver binary."""
import re
import sys

import pefile

path = sys.argv[1]
pe = pefile.PE(path)
base = pe.OPTIONAL_HEADER.ImageBase
print(f"ImageBase {base:#x}  EntryPoint RVA {pe.OPTIONAL_HEADER.AddressOfEntryPoint:#x}")
print(f"Machine {pe.FILE_HEADER.Machine:#x}  TimeDateStamp {pe.FILE_HEADER.TimeDateStamp:#x}")
for s in pe.sections:
    print(f"  {s.Name.rstrip(b'\0').decode():8} va={s.VirtualAddress:#07x} vsz={s.Misc_VirtualSize:#07x} raw={s.SizeOfRawData:#07x}")

print("\nImports:")
for entry in getattr(pe, "DIRECTORY_ENTRY_IMPORT", []):
    print(f" {entry.dll.decode()}")
    for imp in entry.imports:
        name = imp.name.decode() if imp.name else f"ord{imp.ordinal}"
        print(f"   {imp.address - base:#07x}  {name}")

data = open(path, "rb").read()
print("\nASCII strings (>=5):")
for m in re.finditer(rb"[\x20-\x7e]{5,}", data):
    print(f"  {m.start():#07x} {m.group().decode()}")
print("\nUTF-16 strings (>=4):")
for m in re.finditer(rb"(?:[\x20-\x7e]\x00){4,}", data):
    print(f"  {m.start():#07x} {m.group().decode('utf-16le')}")
