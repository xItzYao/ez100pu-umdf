// eztool: drives the reader through WinUSB (prototype INF) with the same core code as the
// UMDF driver, so the protocol engine can be tested without reinstalling the driver.
//
//   eztool info | atr | select | apdu <hex> [<hex> ...] | watch
#include <windows.h>
#include <setupapi.h>
#include <winusb.h>
#include <initguid.h>

#include <cstdio>
#include <string>

#include "../core/slot.h"

#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "winusb.lib")

DEFINE_GUID(GUID_EZ100PU_WINUSB, 0xA12D66C8, 0x3D38, 0x43CC, 0xAC, 0x60, 0x58, 0x67, 0x26, 0x5A, 0x06, 0x08);

static bool g_verbose = false;

static void Dump(const char* tag, const uint8_t* p, size_t n) {
    if (!g_verbose) return;
    printf("  %s", tag);
    for (size_t i = 0; i < n; ++i) printf(" %02x", p[i]);
    printf("\n");
}

class WinUsbTransport : public ITransport {
public:
    bool Open() {
        HDEVINFO info = SetupDiGetClassDevsW(&GUID_EZ100PU_WINUSB, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
        SP_DEVICE_INTERFACE_DATA ifd{sizeof(ifd)};
        if (!SetupDiEnumDeviceInterfaces(info, nullptr, &GUID_EZ100PU_WINUSB, 0, &ifd)) {
            SetupDiDestroyDeviceInfoList(info);
            return false;
        }
        DWORD need = 0;
        SetupDiGetDeviceInterfaceDetailW(info, &ifd, nullptr, 0, &need, nullptr);
        auto* detail = static_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(malloc(need));
        detail->cbSize = sizeof(*detail);
        SetupDiGetDeviceInterfaceDetailW(info, &ifd, detail, need, nullptr, nullptr);
        file_ = CreateFileW(detail->DevicePath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr);
        free(detail);
        SetupDiDestroyDeviceInfoList(info);
        return file_ != INVALID_HANDLE_VALUE && WinUsb_Initialize(file_, &usb_);
    }
    ~WinUsbTransport() override {
        if (usb_) WinUsb_Free(usb_);
        if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
    }
    Err Write(const uint8_t* data, size_t len) override {
        Dump("->", data, len);
        ULONG timeout = 5000, n = 0;
        WinUsb_SetPipePolicy(usb_, 0x01, PIPE_TRANSFER_TIMEOUT, sizeof(timeout), &timeout);
        return WinUsb_WritePipe(usb_, 0x01, const_cast<uint8_t*>(data), ULONG(len), &n, nullptr) ? Err::Ok : Err::Io;
    }
    Err Read(uint8_t* buf, size_t cap, size_t* got, uint32_t timeoutMs) override {
        return ReadPipe(0x82, buf, cap, got, timeoutMs, "<-");
    }
    Err ReadPipe(UCHAR ep, uint8_t* buf, size_t cap, size_t* got, uint32_t timeoutMs, const char* tag) {
        ULONG timeout = timeoutMs, n = 0;
        WinUsb_SetPipePolicy(usb_, ep, PIPE_TRANSFER_TIMEOUT, sizeof(timeout), &timeout);
        if (!WinUsb_ReadPipe(usb_, ep, buf, ULONG(cap), &n, nullptr))
            return GetLastError() == ERROR_SEM_TIMEOUT ? Err::Timeout : Err::Io;
        *got = n;
        Dump(tag, buf, n);
        return Err::Ok;
    }

private:
    HANDLE file_ = INVALID_HANDLE_VALUE;
    WINUSB_INTERFACE_HANDLE usb_ = nullptr;
};

static Bytes FromHex(const std::string& s) {
    Bytes out;
    int hi = -1;
    for (char c : s) {
        int v = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
        if (v < 0) continue;
        if (hi < 0) hi = v; else { out.push_back(uint8_t(hi << 4 | v)); hi = -1; }
    }
    return out;
}

static void PrintHex(const char* label, const Bytes& b) {
    printf("%s", label);
    for (uint8_t x : b) printf(" %02X", x);
    printf("\n");
}

static int Fail(const char* what, Err e) {
    printf("%s failed: %s\n", what, ErrName(e));
    return 1;
}

static int PowerAndSelectProtocol(Slot& slot) {
    Bytes atr;
    if (Err e = slot.PowerOn(atr); e != Err::Ok) return Fail("PowerOn", e);
    const AtrInfo& a = slot.Info();
    PrintHex("ATR:", atr);
    printf("  protocols mask %u, first T=%d, specific %d, TA1 %02X, N %u, IFSC %u, BWI %u, CWI %u\n",
           a.protocols, a.firstProtocol, a.specific, a.fidi, a.n, a.ifsc, a.bwi, a.cwi);
    uint32_t selected = 0;
    if (Err e = slot.SetProtocol(3, selected); e != Err::Ok) return Fail("SetProtocol", e);
    printf("  selected protocol %s\n", selected == 2 ? "T=1" : "T=0");
    return 0;
}

int main(int argc, char** argv) {
    std::string cmd = argc > 1 ? argv[1] : "info";
    for (int i = 1; i < argc; ++i) if (std::string(argv[i]) == "-v") g_verbose = true;

    WinUsbTransport usb;
    if (!usb.Open()) { printf("reader not found (is the WinUSB prototype installed?)\n"); return 1; }
    Slot slot(usb);
    if (Err e = slot.Init(); e != Err::Ok) return Fail("Init", e);
    printf("firmware '%s' version %04X, card %s\n", slot.Firmware(), slot.FirmwareVersion(),
           slot.Present() ? "present" : "absent");
    if (cmd == "info") return 0;

    if (cmd == "watch") {
        printf("insert/remove a card (Ctrl+C to stop)\n");
        for (;;) {
            uint8_t buf[8]; size_t n = 0;
            if (usb.ReadPipe(0x83, buf, sizeof(buf), &n, 1000, "int") == Err::Ok && n >= 2 && buf[0] == 0x50)
                printf("  slot change: card %s\n", (buf[1] & 1) ? "present" : "absent");
        }
    }

    if (int rc = PowerAndSelectProtocol(slot)) return rc;
    if (cmd == "atr") return 0;

    std::vector<Bytes> apdus;
    if (cmd == "select") {
        apdus.push_back(FromHex("00A4000002 3F00"));
        apdus.push_back(FromHex("00A40400 10 D1580000010000000000000000001100"));
    } else if (cmd == "apdu") {
        for (int i = 2; i < argc; ++i) if (std::string(argv[i]) != "-v") apdus.push_back(FromHex(argv[i]));
    }
    for (const Bytes& apdu : apdus) {
        Bytes resp;
        PrintHex(">>", apdu);
        if (Err e = slot.Transmit(slot.Protocol(), apdu, resp); e != Err::Ok) return Fail("Transmit", e);
        if (resp.size() >= 2)
            printf("<< SW %02X%02X (%zu data bytes, not shown)\n", resp[resp.size() - 2], resp.back(), resp.size() - 2);
    }
    slot.PowerOff();
    return 0;
}
