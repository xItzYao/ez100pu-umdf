"""Read a USB device's descriptors through its parent hub (works with no function driver loaded).

usage: usbdesc.py <hub device interface path> <port number>
"""
import ctypes
import struct
import sys
from ctypes import wintypes

k32 = ctypes.WinDLL("kernel32", use_last_error=True)
k32.CreateFileW.restype = wintypes.HANDLE
k32.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID,
                            wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
k32.DeviceIoControl.argtypes = [wintypes.HANDLE, wintypes.DWORD, wintypes.LPVOID, wintypes.DWORD,
                                wintypes.LPVOID, wintypes.DWORD, ctypes.POINTER(wintypes.DWORD), wintypes.LPVOID]

IOCTL_USB_GET_DESCRIPTOR_FROM_NODE_CONNECTION = 0x220410
IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX = 0x220448

hub_path, port = sys.argv[1], int(sys.argv[2])
h = k32.CreateFileW(hub_path, 0x40000000, 2, None, 3, 0, None)  # GENERIC_WRITE, FILE_SHARE_WRITE
if h == wintypes.HANDLE(-1).value:
    sys.exit(f"open hub failed: {ctypes.get_last_error()}")


def ioctl(code, inbuf, outlen):
    out = ctypes.create_string_buffer(outlen)
    inb = ctypes.create_string_buffer(inbuf, len(inbuf))
    n = wintypes.DWORD()
    if not k32.DeviceIoControl(h, code, inb, len(inbuf), out, outlen, ctypes.byref(n), None):
        raise OSError(ctypes.get_last_error())
    return out.raw[: n.value]


def get_desc(dtype, index, length):
    # USB_DESCRIPTOR_REQUEST: ULONG ConnectionIndex; SETUP_PACKET (8 bytes); UCHAR Data[]
    setup = struct.pack("<BBHHH", 0x80, 6, (dtype << 8) | index, 0, length)
    req = struct.pack("<I", port) + setup
    return ioctl(IOCTL_USB_GET_DESCRIPTOR_FROM_NODE_CONNECTION, req + b"\0" * length, len(req) + length)[len(req):]


dev = get_desc(1, 0, 18)
bcdUSB, cls, sub, proto, mps, vid, pid, bcdDev = struct.unpack_from("<HBBBBHHH", dev, 2)
print(f"Device: USB {bcdUSB:#06x} class {cls:#04x}/{sub:#04x}/{proto:#04x} mps0 {mps} "
      f"VID {vid:04x} PID {pid:04x} bcdDevice {bcdDev:#06x} iMfr {dev[14]} iProd {dev[15]} iSer {dev[16]} configs {dev[17]}")

total = struct.unpack_from("<H", get_desc(2, 0, 9), 2)[0]
cfg = get_desc(2, 0, total)
print(f"Config ({total} bytes): {cfg.hex(' ')}")
i = 0
while i < len(cfg):
    blen, btype = cfg[i], cfg[i + 1]
    d = cfg[i:i + blen]
    if btype == 2:
        print(f"  CONFIG  interfaces {d[4]} value {d[5]} attr {d[7]:#04x} maxpower {d[8] * 2}mA")
    elif btype == 4:
        print(f"  INTERFACE #{d[2]} alt {d[3]} endpoints {d[4]} class {d[5]:#04x}/{d[6]:#04x}/{d[7]:#04x}")
    elif btype == 5:
        kind = ["control", "isoch", "bulk", "interrupt"][d[3] & 3]
        print(f"  ENDPOINT {d[2]:#04x} ({'IN' if d[2] & 0x80 else 'OUT'}) {kind} mps {struct.unpack_from('<H', d, 4)[0]} interval {d[6]}")
    elif btype == 0x21:
        print(f"  CLASS-SPECIFIC 0x21 ({blen} bytes): {d.hex(' ')}")
    else:
        print(f"  desc type {btype:#04x}: {d.hex(' ')}")
    i += blen or 1

for idx, label in ((dev[14], "Manufacturer"), (dev[15], "Product"), (dev[16], "Serial")):
    if idx:
        try:
            s = get_desc(3, idx, 255)
            print(f"{label}: {s[2:s[0]].decode('utf-16le')}")
        except OSError as e:
            print(f"{label}: error {e}")
