"""User-mode EZ100PU client over WinUSB, to verify PROTOCOL.md against the real reader.

usage:
  python ez100pu.py info            reader firmware string, version and slot status
  python ez100pu.py atr             power the card on and parse its ATR
  python ez100pu.py select          power on, set parameters, send harmless SELECT commands
  python ez100pu.py watch           print card insert/remove notifications (Ctrl+C to stop)

Only SELECT-type commands are sent to cards: nothing reads personal data and nothing
touches a PIN counter.
"""
import ctypes
import struct
import sys
import uuid
from ctypes import wintypes

INTERFACE_GUID = "{A12D66C8-3D38-43CC-AC60-5867265A0608}"
EP_OUT, EP_IN, EP_INT = 0x01, 0x82, 0x83

# --------------------------------------------------------------------------- WinUSB plumbing
setupapi = ctypes.WinDLL("setupapi", use_last_error=True)
winusb = ctypes.WinDLL("winusb", use_last_error=True)
k32 = ctypes.WinDLL("kernel32", use_last_error=True)


class GUID(ctypes.Structure):
    _fields_ = [("Data1", wintypes.DWORD), ("Data2", wintypes.WORD), ("Data3", wintypes.WORD),
                ("Data4", ctypes.c_ubyte * 8)]

    @classmethod
    def parse(cls, text):
        u = uuid.UUID(text)
        g = cls()
        g.Data1, g.Data2, g.Data3 = u.fields[0], u.fields[1], u.fields[2]
        g.Data4[:] = list(u.bytes[8:])
        return g


class SP_DEVICE_INTERFACE_DATA(ctypes.Structure):
    _fields_ = [("cbSize", wintypes.DWORD), ("InterfaceClassGuid", GUID), ("Flags", wintypes.DWORD),
                ("Reserved", ctypes.c_void_p)]


setupapi.SetupDiGetClassDevsW.restype = wintypes.HANDLE
setupapi.SetupDiGetClassDevsW.argtypes = [ctypes.POINTER(GUID), wintypes.LPCWSTR, wintypes.HWND, wintypes.DWORD]
setupapi.SetupDiEnumDeviceInterfaces.argtypes = [wintypes.HANDLE, ctypes.c_void_p, ctypes.POINTER(GUID),
                                                 wintypes.DWORD, ctypes.POINTER(SP_DEVICE_INTERFACE_DATA)]
setupapi.SetupDiGetDeviceInterfaceDetailW.argtypes = [wintypes.HANDLE, ctypes.POINTER(SP_DEVICE_INTERFACE_DATA),
                                                      ctypes.c_void_p, wintypes.DWORD,
                                                      ctypes.POINTER(wintypes.DWORD), ctypes.c_void_p]
setupapi.SetupDiDestroyDeviceInfoList.argtypes = [wintypes.HANDLE]
k32.CreateFileW.restype = wintypes.HANDLE
k32.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID,
                            wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
k32.CloseHandle.argtypes = [wintypes.HANDLE]
winusb.WinUsb_Initialize.argtypes = [wintypes.HANDLE, ctypes.POINTER(ctypes.c_void_p)]
winusb.WinUsb_Free.argtypes = [ctypes.c_void_p]
winusb.WinUsb_SetPipePolicy.argtypes = [ctypes.c_void_p, ctypes.c_ubyte, wintypes.ULONG, wintypes.ULONG,
                                        ctypes.c_void_p]
winusb.WinUsb_WritePipe.argtypes = [ctypes.c_void_p, ctypes.c_ubyte, ctypes.c_void_p, wintypes.ULONG,
                                    ctypes.POINTER(wintypes.ULONG), ctypes.c_void_p]
winusb.WinUsb_ReadPipe.argtypes = winusb.WinUsb_WritePipe.argtypes
winusb.WinUsb_ResetPipe.argtypes = [ctypes.c_void_p, ctypes.c_ubyte]
PIPE_TRANSFER_TIMEOUT = 0x03
ERROR_SEM_TIMEOUT = 121


def find_device_path():
    guid = GUID.parse(INTERFACE_GUID)
    info = setupapi.SetupDiGetClassDevsW(ctypes.byref(guid), None, None, 0x12)  # PRESENT | DEVICEINTERFACE
    try:
        ifd = SP_DEVICE_INTERFACE_DATA(cbSize=ctypes.sizeof(SP_DEVICE_INTERFACE_DATA))
        if not setupapi.SetupDiEnumDeviceInterfaces(info, None, ctypes.byref(guid), 0, ctypes.byref(ifd)):
            sys.exit("找不到讀卡機：請確認已插上，且 install.ps1 已執行成功。")
        need = wintypes.DWORD()
        setupapi.SetupDiGetDeviceInterfaceDetailW(info, ctypes.byref(ifd), None, 0, ctypes.byref(need), None)
        buf = ctypes.create_string_buffer(need.value)
        struct.pack_into("<I", buf, 0, 8)  # cbSize of SP_DEVICE_INTERFACE_DETAIL_DATA_W on x64
        if not setupapi.SetupDiGetDeviceInterfaceDetailW(info, ctypes.byref(ifd), buf, need, None, None):
            raise ctypes.WinError(ctypes.get_last_error())
        return ctypes.wstring_at(ctypes.addressof(buf) + 4)
    finally:
        setupapi.SetupDiDestroyDeviceInfoList(info)


class ReaderError(Exception):
    pass


class Reader:
    def __init__(self):
        path = find_device_path()
        self.file = k32.CreateFileW(path, 0xC0000000, 3, None, 3, 0x40000080, None)  # R/W, OVERLAPPED
        if self.file == wintypes.HANDLE(-1).value:
            raise ctypes.WinError(ctypes.get_last_error())
        self.h = ctypes.c_void_p()
        if not winusb.WinUsb_Initialize(self.file, ctypes.byref(self.h)):
            raise ctypes.WinError(ctypes.get_last_error())
        self.seq = 0
        self.set_timeout(EP_IN, 15000)
        self.set_timeout(EP_OUT, 5000)

    def close(self):
        winusb.WinUsb_Free(self.h)
        k32.CloseHandle(self.file)

    def set_timeout(self, ep, ms):
        v = wintypes.ULONG(ms)
        winusb.WinUsb_SetPipePolicy(self.h, ep, PIPE_TRANSFER_TIMEOUT, 4, ctypes.byref(v))

    def _write(self, data):
        n = wintypes.ULONG()
        if not winusb.WinUsb_WritePipe(self.h, EP_OUT, data, len(data), ctypes.byref(n), None):
            raise ctypes.WinError(ctypes.get_last_error())

    def _read(self, ep, size):
        buf = ctypes.create_string_buffer(size)
        n = wintypes.ULONG()
        if not winusb.WinUsb_ReadPipe(self.h, ep, buf, size, ctypes.byref(n), None):
            err = ctypes.get_last_error()
            if err == ERROR_SEM_TIMEOUT:
                return None
            raise ctypes.WinError(err)
        return buf.raw[:n.value]

    # ---------------------------------------------------------------- CCID-like framing
    def command(self, msg_type, data=b"", param1=0, verbose=True):
        """Send one command, return (header, data). dwLength is big-endian on this reader."""
        seq = self.seq
        self.seq = (self.seq + 1) & 0xFF
        frame = bytes([msg_type]) + struct.pack(">I", len(data)) + bytes([0, seq, param1, 0, 0]) + data
        if verbose:
            print(f"  -> {frame.hex(' ')}")
        self._write(frame)
        while True:
            buf = b""
            while len(buf) < 10 or len(buf) < 10 + struct.unpack(">I", buf[1:5])[0]:
                chunk = self._read(EP_IN, 0x200)
                if chunk is None:
                    raise ReaderError(f"逾時，沒有收到回應（已收到 {buf.hex(' ') or '無'}）")
                buf += chunk
            if verbose:
                print(f"  <- {buf.hex(' ')}")
            if buf[6] != seq:
                raise ReaderError(f"序號不符：送出 {seq}，收到 {buf[6]}")
            status = buf[7]
            if status & 0xC0 == 0x80:  # time extension requested: keep reading
                continue
            length = struct.unpack(">I", buf[1:5])[0]
            return buf[:10], buf[10:10 + length]

    @staticmethod
    def check(header, what):
        status, error = header[7], header[8]
        if status & 0xC0:
            names = {0xFE: "ICC mute（卡片沒有回應）", 0xBE: "廠商錯誤 0xBE"}
            raise ReaderError(f"{what} 失敗：bStatus={status:#04x} bError={error:#04x} {names.get(error, '')}")

    # ---------------------------------------------------------------- reader commands
    def info(self):
        hdr, data = self.command(0x60)
        if hdr[0] != 0x60:
            raise ReaderError(f"GetReaderInfo 回應類型是 {hdr[0]:#04x}，預期 0x60")
        fw = data[:16]
        version = data[12:16].decode("ascii", "replace")
        return fw.rstrip(b"\0").decode("ascii", "replace"), version, hdr[7] & 3

    def power_off(self):
        hdr, _ = self.command(0x63)
        return hdr

    def power_on(self):
        hdr, atr = self.command(0x62)
        self.check(hdr, "IccPowerOn")
        if hdr[0] != 0x80:
            raise ReaderError(f"IccPowerOn 回應類型是 {hdr[0]:#04x}，預期 0x80")
        # The firmware prefixes the ATR with one extra byte; the Castles driver skips it too
        # (sub_02f84: source offset 11, length - 1).
        return atr[1:]

    def set_parameters(self, atr_info):
        fidi = atr_info["fidi"]
        conv = 0x02 if atr_info["inverse"] else 0x00
        if atr_info["protocol"] == 1:
            # The Castles driver sends bmTCCKST1 without CCID's 0x10 bit (sub_035bc); mirror it.
            t1 = conv | (1 if atr_info["crc"] else 0)
            data = bytes([fidi, t1, atr_info["tc1"], (atr_info["bwi"] << 4) | atr_info["cwi"], 0, 0, 0])
            hdr, _ = self.command(0x61, data, param1=1)
        else:
            data = bytes([fidi, conv, (atr_info["tc1"] + 1) & 0xFF, atr_info["wi"], 0])
            hdr, _ = self.command(0x61, data, param1=0)
        self.check(hdr, "SetParameters")

    def xfr(self, tpdu, bwi=0):
        hdr, data = self.command(0x6F, tpdu, param1=bwi)
        self.check(hdr, "XfrBlock")
        return data


# --------------------------------------------------------------------------- ATR / T=0 / T=1
def parse_atr(atr):
    if not atr:
        raise ReaderError("ATR 是空的")
    info = {"inverse": atr[0] == 0x3F, "fidi": 0x11, "tc1": 0, "protocol": 0, "crc": False,
            "bwi": 4, "cwi": 13, "wi": 10, "ifsc": 32, "specific": False, "protocols": []}
    t0 = atr[1]
    y, i, level, hist = t0 >> 4, 2, 1, t0 & 0x0F
    prev_t = None  # protocol named by the TD that introduced this group
    seen_t1 = False
    while True:
        ta = tb = tc = td = None
        if y & 1: ta = atr[i]; i += 1
        if y & 2: tb = atr[i]; i += 1
        if y & 4: tc = atr[i]; i += 1
        if y & 8: td = atr[i]; i += 1
        if level == 1:
            if ta is not None: info["ta1"] = ta
            if tc is not None: info["tc1"] = tc
        elif level == 2:
            if ta is not None: info["specific"] = True
            if tc is not None and prev_t == 0: info["wi"] = tc
        elif prev_t == 1 and not seen_t1:  # first T=1-specific group only
            seen_t1 = True
            if ta is not None: info["ifsc"] = ta
            if tb is not None: info["bwi"], info["cwi"] = tb >> 4, tb & 0x0F
            if tc is not None: info["crc"] = bool(tc & 1)
        if td is None:
            break
        prev_t = td & 0x0F
        info["protocols"].append(prev_t)
        y, level = td >> 4, level + 1
    info["historical"] = atr[i:i + hist]
    protos = [p for p in info["protocols"] if p in (0, 1)] or [0]
    info["protocol"] = protos[0]
    if info["specific"] and "ta1" in info:
        info["fidi"] = info["ta1"]
    return info


class T1:
    def __init__(self, reader, ifsc):
        self.r, self.ifsc, self.ns, self.nr = reader, min(ifsc, 254), 0, 0

    @staticmethod
    def block(pcb, inf=b""):
        b = bytes([0, pcb, len(inf)]) + inf
        lrc = 0
        for x in b:
            lrc ^= x
        return b + bytes([lrc])

    def exchange(self, block):
        bwi = 0
        while True:
            resp = self.r.xfr(block, bwi)
            if len(resp) < 4:
                raise ReaderError(f"T=1 回應太短：{resp.hex(' ')}")
            pcb, inf = resp[1], resp[3:3 + resp[2]]
            if pcb & 0xC0 == 0xC0 and pcb & 0x3F == 0x03:  # S(WTX request)
                block, bwi = self.block(0xE3, inf), inf[0]
                continue
            return pcb, inf

    def transmit(self, apdu):
        out = b""
        chunks = [apdu[k:k + self.ifsc] for k in range(0, len(apdu), self.ifsc)] or [b""]
        for n, chunk in enumerate(chunks):
            more = 0x20 if n < len(chunks) - 1 else 0
            pcb, inf = self.exchange(self.block((self.ns << 6) | more, chunk))
            self.ns ^= 1
            if more:
                if pcb & 0xC0 != 0x80:
                    raise ReaderError(f"T=1 鏈結時預期 R-block，收到 PCB {pcb:#04x}")
        while True:
            if pcb & 0x80:
                raise ReaderError(f"T=1 預期 I-block，收到 PCB {pcb:#04x}")
            out += inf
            self.nr ^= 1
            if not pcb & 0x20:
                return out
            pcb, inf = self.exchange(self.block(0x80 | (self.nr << 4)))


def t0_transmit(reader, apdu):
    """TPDU-level T=0: the reader handles procedure bytes; we handle 61xx / 6Cxx."""
    tpdu = apdu
    if len(apdu) > 5 and len(apdu) == 5 + apdu[4] + 1:  # case 4: drop Le
        tpdu = apdu[:-1]
    resp = reader.xfr(tpdu)
    while len(resp) >= 2:
        sw1, sw2 = resp[-2], resp[-1]
        if sw1 == 0x61:
            resp = resp[:-2] + reader.xfr(bytes([apdu[0] & 0x03, 0xC0, 0, 0, sw2]))
        elif sw1 == 0x6C:
            resp = reader.xfr(tpdu[:4] + bytes([sw2]))
        else:
            break
    return resp


# --------------------------------------------------------------------------- commands
def cmd_info(r):
    fw, version, slot = r.info()
    print(f"韌體字串：{fw!r}  版本：{version}  卡槽：{['有卡（已上電）', '有卡（未上電）', '無卡', '?'][slot]}")


def cmd_atr(r):
    r.power_off()
    atr = r.power_on()
    info = parse_atr(atr)
    print(f"ATR：{atr.hex(' ').upper()}")
    print(f"  支援協定 T={info['protocols'] or [0]}，使用 T={info['protocol']}，FiDi={info['fidi']:#04x}"
          f"{'（specific mode）' if info['specific'] else ''}，反向慣例={info['inverse']}")
    if info["protocol"] == 1:
        print(f"  T=1：IFSC={info['ifsc']} BWI={info['bwi']} CWI={info['cwi']} {'CRC' if info['crc'] else 'LRC'}")
    print(f"  歷史位元組：{info['historical'].hex(' ').upper()}")
    return info


def cmd_select(r):
    info = cmd_atr(r)
    if info["crc"]:
        raise ReaderError("這張卡要求 CRC，原型只實作 LRC")
    r.set_parameters(info)
    print("SetParameters 成功")
    send = T1(r, info["ifsc"]).transmit if info["protocol"] == 1 else (lambda a: t0_transmit(r, a))
    tests = [
        ("SELECT MF (3F00)", "00 A4 00 00 02 3F 00"),
        ("SELECT 健保卡 AID", "00 A4 04 00 10 D1 58 00 00 01 00 00 00 00 00 00 00 00 00 11 00"),
    ]
    for name, hexapdu in tests:
        resp = send(bytes.fromhex(hexapdu))
        sw = resp[-2:].hex().upper() if len(resp) >= 2 else "??"
        print(f"{name}: SW={sw}  （回應 {len(resp) - 2} bytes 資料，內容不顯示）")
    r.power_off()


def cmd_watch(r):
    print("插拔卡片看看（Ctrl+C 結束）")
    r.set_timeout(EP_INT, 1000)
    while True:
        pkt = r._read(EP_INT, 8)
        if pkt:
            print(f"  interrupt: {pkt.hex(' ')}" + (f"  → {'有卡' if pkt[1] & 1 else '無卡'}" if pkt[0] == 0x50 else ""))


def main():
    action = sys.argv[1] if len(sys.argv) > 1 else "info"
    r = Reader()
    try:
        {"info": cmd_info, "atr": cmd_atr, "select": cmd_select, "watch": cmd_watch}[action](r)
    except ReaderError as e:
        print(f"錯誤：{e}")
        sys.exit(1)
    except KeyboardInterrupt:
        pass
    finally:
        r.close()


if __name__ == "__main__":
    main()
