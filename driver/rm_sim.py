"""Replays the Smart Card service's reader start-up sequence against the EZ100PU interface
(GET_ATTRIBUTE x5, IS_PRESENT, GET_STATE) and reports any PnP handle notifications that
arrive meanwhile. Sends no APDUs to the card."""
import ctypes
import time
from ctypes import wintypes

k32 = ctypes.WinDLL("kernel32", use_last_error=True)
cfg = ctypes.WinDLL("cfgmgr32")


class GUID(ctypes.Structure):
    _fields_ = [("d1", wintypes.DWORD), ("d2", wintypes.WORD), ("d3", wintypes.WORD), ("d4", ctypes.c_ubyte * 8)]


READER_GUID = GUID(0x50DD5230, 0xBA8A, 0x11D1, (ctypes.c_ubyte * 8)(0xBF, 0x5D, 0x00, 0x00, 0xF8, 0x05, 0xF5, 0x30))


def interfaces():
    n = wintypes.ULONG()
    cfg.CM_Get_Device_Interface_List_SizeW(ctypes.byref(n), ctypes.byref(READER_GUID), None, 0)
    buf = ctypes.create_unicode_buffer(n.value)
    cfg.CM_Get_Device_Interface_ListW(ctypes.byref(READER_GUID), None, buf, n.value, 0)
    return [s for s in buf[:n.value].split("\0") if s]


def ctl(code):
    return 0x310000 | (code << 2)


k32.CreateFileW.restype = wintypes.HANDLE
k32.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p,
                            wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
k32.DeviceIoControl.argtypes = [wintypes.HANDLE, wintypes.DWORD, ctypes.c_void_p, wintypes.DWORD,
                                ctypes.c_void_p, wintypes.DWORD, ctypes.POINTER(wintypes.DWORD), ctypes.c_void_p]


def ioctl(h, code, inp=b"", outlen=0):
    ib = ctypes.create_string_buffer(inp, len(inp)) if inp else None
    ob = ctypes.create_string_buffer(outlen) if outlen else None
    n = wintypes.DWORD()
    ok = k32.DeviceIoControl(h, code, ib, len(inp), ob, outlen, ctypes.byref(n), None)
    err = 0 if ok else ctypes.get_last_error()
    return err, (ob.raw[:n.value] if ob else b"")


# --- handle notifications (CM_Register_Notification, CM_NOTIFY_FILTER_TYPE_DEVICEHANDLE = 1)
class FILTER(ctypes.Structure):
    _fields_ = [("cbSize", wintypes.DWORD), ("Flags", wintypes.DWORD), ("FilterType", ctypes.c_int),
                ("Reserved", wintypes.DWORD), ("hTarget", wintypes.HANDLE), ("pad", ctypes.c_byte * 400)]


ACTIONS = {0: "INTERFACE_ARRIVAL", 1: "INTERFACE_REMOVAL", 2: "QUERYREMOVE", 3: "QUERYREMOVEFAILED",
           4: "REMOVEPENDING", 5: "REMOVECOMPLETE", 6: "CUSTOMEVENT"}
CB = ctypes.WINFUNCTYPE(wintypes.DWORD, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD)


@CB
def on_notify(hnotify, ctx, action, data, size):
    print(f"  {time.perf_counter() - t0:7.3f}s notification: {ACTIONS.get(action, action)}", flush=True)
    return 0


for path in interfaces():
    print("Interface:", path)
    h = k32.CreateFileW(path, 0xC0000000, 0, None, 3, 0, None)
    if h in (None, wintypes.HANDLE(-1).value):
        print("  open failed:", ctypes.get_last_error())
        continue
    t0 = time.perf_counter()
    flt = FILTER(cbSize=ctypes.sizeof(FILTER) - 400 + 8, FilterType=1, hTarget=h)
    hn = ctypes.c_void_p()
    print("  register notification ->", cfg.CM_Register_Notification(ctypes.byref(flt), None, on_notify, ctypes.byref(hn)))
    for attr in (0x60150, 0x10100, 0x10101, 0x7FFF0001, 0x20110):
        err, val = ioctl(h, ctl(2), attr.to_bytes(4, "little"), 36)
        shown = val.decode(errors="replace") if attr in (0x10100, 0x10101) else val.hex(" ")
        print(f"  GET_ATTRIBUTE {attr:08X}: err {err}, {len(val)} bytes: {shown}")
    print("  IS_PRESENT: err", ioctl(h, ctl(10))[0])
    err, val = ioctl(h, ctl(14), b"", 4)
    print("  GET_STATE: err", err, "state", int.from_bytes(val, "little") if val else None)
    time.sleep(3)
    cfg.CM_Unregister_Notification(hn)
    k32.CloseHandle(h)
    print("  closed")
