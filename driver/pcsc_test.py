"""Checks the installed driver through the Windows smart card API (WinSCard), the same
path HiCOS and the NHI components use. Sends only SELECT commands; prints no card data."""
import ctypes
import sys
from ctypes import wintypes

w = ctypes.WinDLL("winscard")
SCARD_SCOPE_USER = 0
SCARD_SHARE_SHARED = 2
SCARD_PROTOCOL_T0, SCARD_PROTOCOL_T1 = 1, 2
SCARD_LEAVE_CARD = 0
SCARD_ATTR_VENDOR_NAME, SCARD_ATTR_VENDOR_IFD_TYPE, SCARD_ATTR_ATR_STRING = 0x10100, 0x10101, 0x90303


class IO_REQUEST(ctypes.Structure):
    _fields_ = [("dwProtocol", wintypes.DWORD), ("cbPciLength", wintypes.DWORD)]


def check(rc, what):
    if rc:
        sys.exit(f"{what} failed: 0x{rc & 0xFFFFFFFF:08X}")


ctx = ctypes.c_void_p()
check(w.SCardEstablishContext(SCARD_SCOPE_USER, None, None, ctypes.byref(ctx)), "SCardEstablishContext")
size = wintypes.DWORD(0)
w.SCardListReadersW(ctx, None, None, ctypes.byref(size))
buf = ctypes.create_unicode_buffer(size.value or 1)
check(w.SCardListReadersW(ctx, None, buf, ctypes.byref(size)), "SCardListReaders")
readers = [r for r in buf[:size.value].split("\0") if r]
print("Readers:", readers)
reader = next((r for r in readers if "EZ100PU" in r.upper()), None)
if not reader:
    sys.exit("EZ100PU reader not listed")

card = ctypes.c_void_p()
proto = wintypes.DWORD()
check(w.SCardConnectW(ctx, reader, SCARD_SHARE_SHARED, SCARD_PROTOCOL_T0 | SCARD_PROTOCOL_T1,
                      ctypes.byref(card), ctypes.byref(proto)), "SCardConnect")
print(f"Connected, protocol T={0 if proto.value == 1 else 1}")

attr = ctypes.create_string_buffer(64)
for name, aid in (("vendor", SCARD_ATTR_VENDOR_NAME), ("type", SCARD_ATTR_VENDOR_IFD_TYPE),
                  ("ATR", SCARD_ATTR_ATR_STRING)):
    n = wintypes.DWORD(64)
    rc = w.SCardGetAttrib(card, aid, attr, ctypes.byref(n))
    val = attr.raw[:n.value]
    print(f"  {name}: " + (val.hex(" ").upper() if name == "ATR" else val.decode(errors="replace")) if rc == 0
          else f"  {name}: error 0x{rc & 0xFFFFFFFF:08X}")

pci = IO_REQUEST(proto.value, ctypes.sizeof(IO_REQUEST))
for label, apdu in (("SELECT MF", "00A40000023F00"),
                    ("SELECT NHI AID", "00A4040010D158000001000000000000000000110000")):
    data = bytes.fromhex(apdu)
    resp = ctypes.create_string_buffer(258)
    n = wintypes.DWORD(258)
    check(w.SCardTransmit(card, ctypes.byref(pci), data, len(data), None, resp, ctypes.byref(n)), label)
    print(f"  {label}: SW={resp.raw[n.value - 2:n.value].hex().upper()}")

w.SCardDisconnect(card, SCARD_LEAVE_CARD)
w.SCardReleaseContext(ctx)
print("OK")
