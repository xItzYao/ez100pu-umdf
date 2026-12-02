"""Watches the Windows Smart Card service (SCardSvr) while the EZ100PU reader restarts, to find
the check that makes the service drop the reader. Run as Administrator.

It attaches to the service with the Win32 debug API, puts temporary breakpoints on a few places
inside SCardSvr.dll (reader add/remove/close, the C++ error-throw helper, the IOCTL helper),
restarts the reader, logs what it sees for a few seconds, then removes every breakpoint and
detaches. Nothing is changed permanently. Reads no card data. Output: out/dbg_scard.txt
"""
import ctypes
import os
import subprocess
import sys
import time
from ctypes import wintypes as W

k32 = ctypes.WinDLL("kernel32", use_last_error=True)
adv = ctypes.WinDLL("advapi32", use_last_error=True)
psapi = ctypes.WinDLL("psapi", use_last_error=True)

OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "out", "dbg_scard.txt")
RUN_SECONDS = 12

# Offsets inside SCardSvr.dll 10.0.26100 (image base 0x180000000) -> (label, expected first byte)
BPS = {
    0x2BE60: "add-reader routine enter",
    0x2C0D8: "add-reader: calling AddReader",
    0x2C0E0: "add-reader: AddReader returned",
    0x2839C: "AddReader enter",
    0x32B8B: "THROW",
    0x2C300: "Reader::Close",
    0x2BD38: "Reader::~Reader",
    0x28BC8: "remove reader by name",
    0x02843: "monitor exit: removing reader",
    0x03CC0: "monitor: card present handler",
    0x106F0: "ioctl helper",
}

PROCESS_ALL_ACCESS = 0x1FFFFF
THREAD_ALL_ACCESS = 0x1FFFFF
DBG_CONTINUE = 0x00010002
DBG_EXCEPTION_NOT_HANDLED = 0x80010001
EXCEPTION_BREAKPOINT = 0x80000003
EXCEPTION_SINGLE_STEP = 0x80000004
CONTEXT_FULL = 0x10000B

k32.OpenProcess.restype = W.HANDLE
k32.OpenThread.restype = W.HANDLE
k32.ReadProcessMemory.argtypes = [W.HANDLE, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p]
k32.WriteProcessMemory.argtypes = [W.HANDLE, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p]
k32.FlushInstructionCache.argtypes = [W.HANDLE, ctypes.c_void_p, ctypes.c_size_t]
k32.GetThreadContext.argtypes = [W.HANDLE, ctypes.c_void_p]
k32.SetThreadContext.argtypes = [W.HANDLE, ctypes.c_void_p]
k32.CloseHandle.argtypes = [W.HANDLE]
psapi.EnumProcessModulesEx.argtypes = [W.HANDLE, ctypes.c_void_p, W.DWORD, ctypes.POINTER(W.DWORD), W.DWORD]
psapi.GetModuleBaseNameW.argtypes = [W.HANDLE, ctypes.c_void_p, W.LPWSTR, W.DWORD]
k32.WaitForDebugEvent.argtypes = [ctypes.c_void_p, W.DWORD]
k32.ContinueDebugEvent.argtypes = [W.DWORD, W.DWORD, W.DWORD]


log_lines = []


def log(msg):
    line = f"{time.strftime('%H:%M:%S')}.{int(time.time() * 1000) % 1000:03d} {msg}"
    print(line, flush=True)
    log_lines.append(line)


def enable_debug_privilege():
    class LUID(ctypes.Structure):
        _fields_ = [("Low", W.DWORD), ("High", W.LONG)]

    class TP(ctypes.Structure):
        _fields_ = [("Count", W.DWORD), ("Luid", LUID), ("Attr", W.DWORD)]

    k32.GetCurrentProcess.restype = W.HANDLE
    adv.OpenProcessToken.argtypes = [W.HANDLE, W.DWORD, ctypes.POINTER(W.HANDLE)]
    adv.LookupPrivilegeValueW.argtypes = [W.LPCWSTR, W.LPCWSTR, ctypes.POINTER(LUID)]
    adv.AdjustTokenPrivileges.argtypes = [W.HANDLE, W.BOOL, ctypes.POINTER(TP), W.DWORD, ctypes.c_void_p,
                                          ctypes.c_void_p]
    tok = W.HANDLE()
    if not adv.OpenProcessToken(k32.GetCurrentProcess(), 0x28, ctypes.byref(tok)):
        sys.exit(f"OpenProcessToken failed: {ctypes.get_last_error()}")
    tp = TP(1, LUID(), 2)
    if not adv.LookupPrivilegeValueW(None, "SeDebugPrivilege", ctypes.byref(tp.Luid)):
        sys.exit(f"LookupPrivilegeValue failed: {ctypes.get_last_error()}")
    ok = adv.AdjustTokenPrivileges(tok, False, ctypes.byref(tp), 0, None, None)
    err = ctypes.get_last_error()
    k32.CloseHandle(tok)
    if not ok or err:
        sys.exit(f"Could not enable SeDebugPrivilege (ok={ok}, error={err}). "
                 "1300 means this account's admin token has no debug privilege.")


def scardsvr_pid():
    out = subprocess.run(["sc.exe", "queryex", "SCardSvr"], capture_output=True, text=True).stdout
    for line in out.splitlines():
        if "PID" in line:
            return int(line.split(":")[1])
    return 0


def module_base(hproc, name):
    mods = (ctypes.c_void_p * 1024)()
    need = W.DWORD()
    psapi.EnumProcessModulesEx(hproc, mods, ctypes.sizeof(mods), ctypes.byref(need), 3)
    for i in range(need.value // ctypes.sizeof(ctypes.c_void_p)):
        buf = ctypes.create_unicode_buffer(260)
        psapi.GetModuleBaseNameW(hproc, ctypes.c_void_p(mods[i]), buf, 260)
        if buf.value.lower() == name:
            return mods[i]
    return 0


def read(hproc, addr, n):
    buf = ctypes.create_string_buffer(n)
    got = ctypes.c_size_t()
    if not k32.ReadProcessMemory(hproc, ctypes.c_void_p(addr), buf, n, ctypes.byref(got)):
        return b""
    return buf.raw[:got.value]


def write(hproc, addr, data):
    ok = k32.WriteProcessMemory(hproc, ctypes.c_void_p(addr), data, len(data), None)
    k32.FlushInstructionCache(hproc, ctypes.c_void_p(addr), len(data))
    return ok


def q(b, off):
    return int.from_bytes(b[off:off + 8], "little")


class Ctx:
    """x64 CONTEXT in a 16-byte aligned buffer."""

    def __init__(self):
        self.raw = ctypes.create_string_buffer(0x4D0 + 16)
        self.addr = (ctypes.addressof(self.raw) + 15) & ~15
        self.off = self.addr - ctypes.addressof(self.raw)

    def get(self, ht):
        ctypes.memset(self.addr, 0, 0x4D0)
        ctypes.c_uint32.from_address(self.addr + 0x30).value = CONTEXT_FULL
        return k32.GetThreadContext(ht, ctypes.c_void_p(self.addr))

    def set(self, ht):
        return k32.SetThreadContext(ht, ctypes.c_void_p(self.addr))

    def reg(self, off, val=None):
        cell = ctypes.c_uint64.from_address(self.addr + off)
        if val is not None:
            cell.value = val
        return cell.value

    def eflags(self, val=None):
        cell = ctypes.c_uint32.from_address(self.addr + 0x44)
        if val is not None:
            cell.value = val
        return cell.value


RAX, RCX, RDX, RSP, RIP = 0x78, 0x80, 0x88, 0x98, 0xF8


def main():
    enable_debug_privilege()
    pid = scardsvr_pid()
    if not pid:
        sys.exit("SCardSvr is not running.")
    hp = k32.OpenProcess(PROCESS_ALL_ACCESS, False, pid)
    if not hp:
        sys.exit(f"OpenProcess failed: {ctypes.get_last_error()}")
    base = module_base(hp, "scardsvr.dll")
    if not base:
        sys.exit("SCardSvr.dll not found in the service process.")
    log(f"SCardSvr pid {pid}, SCardSvr.dll at {base:#x}")

    # Check every breakpoint site against the DLL on disk before touching anything.
    import pefile  # noqa: E402  (venv dependency, same as the analysis scripts)
    pe = pefile.PE(r"C:\Windows\System32\SCardSvr.dll", fast_load=True)
    orig = {}
    for off in BPS:
        disk = pe.get_data(off, 1)
        mem = read(hp, base + off, 1)
        if mem != disk:
            sys.exit(f"Byte at +{off:#x} differs from the DLL on disk ({mem.hex()} vs {disk.hex()}); "
                     "this SCardSvr build is not the analysed one. Nothing was changed.")
        orig[base + off] = mem

    if not k32.DebugActiveProcess(pid):
        sys.exit(f"DebugActiveProcess failed: {ctypes.get_last_error()}")
    k32.DebugSetProcessKillOnExit(False)
    log("attached")

    ev = ctypes.create_string_buffer(0x100)
    ctx = Ctx()
    lo, hi = base, base + 0x60000

    def arm(on):
        for a, b in orig.items():
            write(hp, a, b"\xCC" if on else b)

    try:
        loop(hp, base, orig, arm, ev, ctx, lo, hi)
    finally:
        arm(False)
        k32.DebugActiveProcessStop(pid)
        k32.CloseHandle(hp)
        log("detached")
        os.makedirs(os.path.dirname(OUT), exist_ok=True)
        with open(OUT, "w", encoding="utf-8") as f:
            f.write("\n".join(log_lines) + "\n")
        print("Saved to", OUT)


def loop(hp, base, orig, arm, ev, ctx, lo, hi):
    armed = False
    stepping = {}  # thread id -> address to re-arm after the single step
    restart_started = None
    deadline = None
    detaching = False
    quiet_since = None
    while True:
        if not k32.WaitForDebugEvent(ev, 100):
            now = time.time()
            if armed and restart_started is None:
                log("restarting the reader")
                dev = subprocess.run(["powershell", "-NoProfile", "-Command",
                                      "(Get-PnpDevice -PresentOnly | Where-Object InstanceId -like "
                                      "'USB\\VID_0CA6&PID_0010*' | Select-Object -First 1).InstanceId"],
                                     capture_output=True, text=True).stdout.strip()
                subprocess.Popen(["pnputil", "/restart-device", dev], stdout=subprocess.DEVNULL,
                                 stderr=subprocess.DEVNULL)
                restart_started = now
                deadline = now + RUN_SECONDS
            if deadline and now > deadline and not detaching:
                log("time is up; removing breakpoints")
                arm(False)
                detaching = True
                quiet_since = now
            if detaching and not stepping and now - quiet_since > 0.5:
                break
            continue

        code, epid, tid = (int.from_bytes(ev.raw[i:i + 4], "little") for i in (0, 4, 8))
        u = 0x10
        status = DBG_CONTINUE
        if code == 1:  # exception
            exc = int.from_bytes(ev.raw[u:u + 4], "little")
            addr = q(ev.raw, u + 0x10)
            first = int.from_bytes(ev.raw[u + 0x98:u + 0x9C], "little")
            ht = k32.OpenThread(THREAD_ALL_ACCESS, False, tid)
            if exc == EXCEPTION_BREAKPOINT and addr in orig:
                ctx.get(ht)
                rsp = ctx.reg(RSP)
                stack = read(hp, rsp, 0x600)
                ret = q(stack, 0)
                callers = [f"+{v - base:x}" for v in (q(stack, i) for i in range(0, len(stack), 8)) if lo <= v < hi][:8]
                label = BPS[addr - base]
                extra = ""
                if label == "THROW":
                    extra = f" code {int.from_bytes(read(hp, ctx.reg(RCX), 4), 'little'):08X}"
                elif label == "add-reader: AddReader returned":
                    extra = f" eax {ctx.reg(RAX) & 0xFFFFFFFF:08X}"
                elif label == "ioctl helper":
                    h = q(read(hp, ctx.reg(RCX) + 0x340, 8), 0)
                    extra = f" ioctl {ctx.reg(RDX) & 0xFFFFFFFF:08X} handle {h:#x}"
                if not detaching:
                    log(f"[tid {tid}] {label}{extra}  ret +{ret - base:x}  stack {' '.join(callers)}")
                # Step over the original instruction, then re-arm.
                write(hp, addr, orig[addr])
                ctx.reg(RIP, addr)
                if not detaching:
                    ctx.eflags(ctx.eflags() | 0x100)
                    stepping[tid] = addr
                ctx.set(ht)
            elif exc == EXCEPTION_SINGLE_STEP and tid in stepping:
                a = stepping.pop(tid)
                if not detaching:
                    write(hp, a, b"\xCC")
                ctx.get(ht)
                ctx.eflags(ctx.eflags() & ~0x100)
                ctx.set(ht)
            elif exc == EXCEPTION_BREAKPOINT and not armed:
                arm(True)  # the attach break-in; arm our breakpoints now
                armed = True
                log("breakpoints armed")
            else:
                if first and not detaching:
                    where = f"+{addr - base:x}" if lo <= addr < hi else f"{addr:#x}"
                    log(f"[tid {tid}] first-chance exception {exc:08X} at {where}")
                status = DBG_EXCEPTION_NOT_HANDLED
            k32.CloseHandle(ht)
        elif code in (3, 6):  # CREATE_PROCESS / LOAD_DLL: close the file handle we are given
            hfile = q(ev.raw, u)
            if hfile:
                k32.CloseHandle(hfile)
        elif code == 5:
            log("service process exited")
            k32.ContinueDebugEvent(epid, tid, status)
            return
        k32.ContinueDebugEvent(epid, tid, status)


if __name__ == "__main__":
    main()
