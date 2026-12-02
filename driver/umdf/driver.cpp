// EZ100PU UMDF 2 smart card reader driver.
// Runs in user mode (WUDFHost) on top of WinUSB, so memory integrity does not apply.
// The protocol engine lives in ../core; this file adapts it to WDF and the smart card
// IOCTL interface that the Smart Card service (SCardSvr) uses.
#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
#include <ntstatus.h>
#include <wdf.h>
#include <usb.h>
#include <wdfusb.h>
#include <winsmcrd.h>
#include <initguid.h>

#include <cstdarg>
#include <cstdio>
#include <new>

#include "../core/slot.h"

DEFINE_GUID(EZ_GUID_SMARTCARD_READER, 0x50DD5230, 0xBA8A, 0x11D1, 0xBF, 0x5D, 0x00, 0x00, 0xF8, 0x05, 0xF5, 0x30);

static const char kVendorName[] = "CASTLES";
static const char kIfdType[] = "EZ100PU";
static const DWORD kClockKhz = 4000;
static const DWORD kDataRate = 10752;  // 4 MHz / 372

// ------------------------------------------------------------------------------ transport
class UmdfTransport : public ITransport {
public:
    UmdfTransport(WDFUSBPIPE out, WDFUSBPIPE in) : out_(out), in_(in) {}

    Err Write(const uint8_t* data, size_t len) override {
        WDF_MEMORY_DESCRIPTOR md;
        WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&md, const_cast<uint8_t*>(data), ULONG(len));
        WDF_REQUEST_SEND_OPTIONS opt;
        WDF_REQUEST_SEND_OPTIONS_INIT(&opt, WDF_REQUEST_SEND_OPTION_TIMEOUT);
        WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&opt, WDF_REL_TIMEOUT_IN_MS(5000));
        ULONG n = 0;
        NTSTATUS s = WdfUsbTargetPipeWriteSynchronously(out_, nullptr, &opt, &md, &n);
        if (!NT_SUCCESS(s)) { WdfUsbTargetPipeResetSynchronously(out_, nullptr, nullptr); return Err::Io; }
        return Err::Ok;
    }

    Err Read(uint8_t* buf, size_t cap, size_t* got, uint32_t timeoutMs) override {
        WDF_MEMORY_DESCRIPTOR md;
        WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&md, buf, ULONG(cap));
        WDF_REQUEST_SEND_OPTIONS opt;
        WDF_REQUEST_SEND_OPTIONS_INIT(&opt, WDF_REQUEST_SEND_OPTION_TIMEOUT);
        WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&opt, WDF_REL_TIMEOUT_IN_MS(timeoutMs));
        ULONG n = 0;
        NTSTATUS s = WdfUsbTargetPipeReadSynchronously(in_, nullptr, &opt, &md, &n);
        if (s == STATUS_IO_TIMEOUT || s == STATUS_CANCELLED) return Err::Timeout;
        if (!NT_SUCCESS(s)) { WdfUsbTargetPipeResetSynchronously(in_, nullptr, nullptr); return Err::Io; }
        *got = n;
        return Err::Ok;
    }

private:
    WDFUSBPIPE out_, in_;
};

// ------------------------------------------------------------------------------ context
struct DeviceContext {
    WDFUSBDEVICE usb;
    WDFUSBPIPE pipeOut, pipeIn, pipeInt;
    WDFQUEUE presentQueue, absentQueue;  // pending IS_PRESENT / IS_ABSENT
    WDFWAITLOCK presenceLock;            // guards cardPresent, changeCount and both queues
    volatile LONG cardPresent;           // latest state from the interrupt endpoint
    volatile LONG changeCount;
    LONG changeSeen;                     // changeCount the slot was last synced to
    UmdfTransport* transport;
    Slot* slot;
    bool initialized;
    DWORD unit;
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DeviceContext, GetContext)

static LONG g_nextUnit = -1;

// Diagnostics: appended to C:\ProgramData\ez100pu\driver.log, but only if that folder exists
// (create it to turn logging on, delete it to turn logging off).
static void Log(const char* fmt, ...) {
    char buf[600];
    SYSTEMTIME t;
    GetLocalTime(&t);
    int n = sprintf_s(buf, "%02u:%02u:%02u.%03u [%lu] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds,
                      GetCurrentThreadId());
    va_list ap;
    va_start(ap, fmt);
    int m = vsnprintf(buf + n, sizeof(buf) - n - 2, fmt, ap);
    va_end(ap);
    n += (m < 0 || m >= int(sizeof(buf)) - n - 2) ? int(sizeof(buf)) - n - 3 : m;
    buf[n++] = '\r';
    buf[n++] = '\n';
    HANDLE h = CreateFileW(L"C:\\ProgramData\\ez100pu\\driver.log", FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD written;
    WriteFile(h, buf, DWORD(n), &written, nullptr);
    CloseHandle(h);
}

static void Diag(WDFDEVICE, PCWSTR name, ULONG value) { Log("%ls = 0x%08lX", name, value); }

static void DrainQueue(WDFQUEUE q) {
    WDFREQUEST r;
    while (NT_SUCCESS(WdfIoQueueRetrieveNextRequest(q, &r))) WdfRequestComplete(r, STATUS_SUCCESS);
}

// Records a presence change and completes the matching pending requests.
static void SetPresence(DeviceContext* ctx, bool present, bool changed) {
    WdfWaitLockAcquire(ctx->presenceLock, nullptr);
    if (changed || LONG(present) != ctx->cardPresent) InterlockedIncrement(&ctx->changeCount);
    InterlockedExchange(&ctx->cardPresent, present ? 1 : 0);
    DrainQueue(present ? ctx->presentQueue : ctx->absentQueue);
    WdfWaitLockRelease(ctx->presenceLock);
}

// Brings the slot (used only on the sequential IOCTL queue) up to date with notifications.
static void SyncSlot(DeviceContext* ctx) {
    const LONG count = ctx->changeCount;
    if (count != ctx->changeSeen) {
        ctx->changeSeen = count;
        ctx->slot->OnCardPresence(false);  // any change invalidates power/protocol state
        ctx->slot->OnCardPresence(ctx->cardPresent != 0);
    }
}

static bool EnsureInit(DeviceContext* ctx) {
    if (ctx->initialized) return true;
    if (ctx->slot->Init() != Err::Ok) return false;
    ctx->initialized = true;
    SetPresence(ctx, ctx->slot->Present(), false);
    ctx->changeSeen = ctx->changeCount;
    return true;
}

// ------------------------------------------------------------------------------ interrupt EP
static VOID EvtInterruptRead(WDFUSBPIPE, WDFMEMORY buffer, size_t n, WDFCONTEXT context) {
    auto* ctx = GetContext(static_cast<WDFDEVICE>(context));
    const uint8_t* p = static_cast<const uint8_t*>(WdfMemoryGetBuffer(buffer, nullptr));
    for (size_t i = 0; i + 1 < n; ++i) {
        if (p[i] == 0x50) {  // RDR_to_PC_NotifySlotChange: bit 0 present, bit 1 changed
            Log("slot change %02X", p[i + 1]);
            SetPresence(ctx, (p[i + 1] & 1) != 0, (p[i + 1] & 2) != 0);
            ++i;
        }
    }
}

static BOOLEAN EvtReadersFailed(WDFUSBPIPE, NTSTATUS, USBD_STATUS) {
    return TRUE;  // let the framework reset the pipe and restart the reader
}

// ------------------------------------------------------------------------------ PnP / power
static NTSTATUS EvtPrepareHardware(WDFDEVICE device, WDFCMRESLIST, WDFCMRESLIST) {
    auto* ctx = GetContext(device);
    Diag(device, L"DiagStep", 1);
    if (!ctx->usb) {
        NTSTATUS s = WdfUsbTargetDeviceCreate(device, WDF_NO_OBJECT_ATTRIBUTES, &ctx->usb);
        Diag(device, L"DiagCreateUsb", ULONG(s));
        if (!NT_SUCCESS(s)) return s;
    }
    WDF_USB_DEVICE_SELECT_CONFIG_PARAMS sel;
    WDF_USB_DEVICE_SELECT_CONFIG_PARAMS_INIT_SINGLE_INTERFACE(&sel);
    NTSTATUS s = WdfUsbTargetDeviceSelectConfig(ctx->usb, WDF_NO_OBJECT_ATTRIBUTES, &sel);
    Diag(device, L"DiagSelectConfig", ULONG(s));
    WDFUSBINTERFACE iface = NT_SUCCESS(s) ? sel.Types.SingleInterface.ConfiguredUsbInterface : nullptr;
    if (!iface) {
        // Fall back to the interface WinUSB already configured.
        iface = WdfUsbTargetDeviceGetInterface(ctx->usb, 0);
        Diag(device, L"DiagFallbackInterface", iface ? 1 : 0);
        if (!iface) return NT_SUCCESS(s) ? STATUS_DEVICE_CONFIGURATION_ERROR : s;
    }

    Log("interfaces %u, endpoints in setting 0: %u", WdfUsbTargetDeviceGetNumInterfaces(ctx->usb),
        WdfUsbInterfaceGetNumEndpoints(iface, 0));
    for (BYTE i = 0; i < WdfUsbInterfaceGetNumEndpoints(iface, 0); ++i) {
        WDF_USB_PIPE_INFORMATION info;
        WDF_USB_PIPE_INFORMATION_INIT(&info);
        WdfUsbInterfaceGetEndpointInformation(iface, 0, i, &info);
        Log("  endpoint %u: addr %02X type %d mps %lu", i, info.EndpointAddress, info.PipeType, info.MaximumPacketSize);
    }
    ctx->pipeOut = ctx->pipeIn = ctx->pipeInt = nullptr;
    const BYTE pipes = WdfUsbInterfaceGetNumConfiguredPipes(iface);
    Diag(device, L"DiagPipeCount", pipes);
    for (BYTE i = 0; i < pipes; ++i) {
        WDF_USB_PIPE_INFORMATION info;
        WDF_USB_PIPE_INFORMATION_INIT(&info);
        WDFUSBPIPE pipe = WdfUsbInterfaceGetConfiguredPipe(iface, i, &info);
        WCHAR name[] = L"DiagPipe0";
        name[8] = WCHAR(L'0' + i);
        Diag(device, name, (ULONG(info.PipeType) << 8) | info.EndpointAddress);
        // Match by endpoint address (PROTOCOL.md: 0x01 bulk OUT, 0x82 bulk IN, 0x83 interrupt IN).
        switch (info.EndpointAddress) {
        case 0x01: ctx->pipeOut = pipe; break;
        case 0x82: ctx->pipeIn = pipe; break;
        case 0x83: ctx->pipeInt = pipe; break;
        }
    }
    if (!ctx->pipeOut || !ctx->pipeIn || !ctx->pipeInt) return STATUS_DEVICE_CONFIGURATION_ERROR;
    Diag(device, L"DiagStep", 2);
    WdfUsbTargetPipeSetNoMaximumPacketSizeCheck(ctx->pipeIn);

    WDF_USB_CONTINUOUS_READER_CONFIG rc;
    WDF_USB_CONTINUOUS_READER_CONFIG_INIT(&rc, EvtInterruptRead, device, 8);
    rc.EvtUsbTargetPipeReadersFailed = EvtReadersFailed;
    s = WdfUsbTargetPipeConfigContinuousReader(ctx->pipeInt, &rc);
    Diag(device, L"DiagContinuousReader", ULONG(s));
    if (!NT_SUCCESS(s)) return s;

    delete ctx->slot;
    delete ctx->transport;
    ctx->transport = new (std::nothrow) UmdfTransport(ctx->pipeOut, ctx->pipeIn);
    ctx->slot = ctx->transport ? new (std::nothrow) Slot(*ctx->transport) : nullptr;
    if (!ctx->slot) return STATUS_INSUFFICIENT_RESOURCES;
    ctx->initialized = false;
    return STATUS_SUCCESS;
}

static NTSTATUS EvtReleaseHardware(WDFDEVICE device, WDFCMRESLIST) {
    auto* ctx = GetContext(device);
    delete ctx->slot;
    delete ctx->transport;
    ctx->slot = nullptr;
    ctx->transport = nullptr;
    return STATUS_SUCCESS;
}

static NTSTATUS EvtD0Entry(WDFDEVICE device, WDF_POWER_DEVICE_STATE) {
    auto* ctx = GetContext(device);
    WdfIoTargetStart(WdfUsbTargetPipeGetIoTarget(ctx->pipeIn));
    WdfIoTargetStart(WdfUsbTargetPipeGetIoTarget(ctx->pipeOut));
    NTSTATUS s = WdfIoTargetStart(WdfUsbTargetPipeGetIoTarget(ctx->pipeInt));
    Diag(device, L"DiagStartInterrupt", ULONG(s));
    if (!NT_SUCCESS(s)) return s;
    ctx->initialized = false;
    const bool ok = EnsureInit(ctx);  // a failure here is retried on the next IOCTL
    Diag(device, L"DiagInit", ok ? 1 : 0);
    Diag(device, L"DiagFirmware", ctx->slot->FirmwareVersion());
    Diag(device, L"DiagStep", 3);
    return STATUS_SUCCESS;
}

static NTSTATUS EvtD0Exit(WDFDEVICE device, WDF_POWER_DEVICE_STATE) {
    auto* ctx = GetContext(device);
    WdfIoTargetStop(WdfUsbTargetPipeGetIoTarget(ctx->pipeInt), WdfIoTargetCancelSentIo);
    SetPresence(ctx, false, true);  // releases pending IS_ABSENT waiters
    return STATUS_SUCCESS;
}

static VOID EvtDeviceCleanup(WDFOBJECT object) {
    auto* ctx = GetContext(static_cast<WDFDEVICE>(object));
    delete ctx->slot;
    delete ctx->transport;
}

// ------------------------------------------------------------------------------ IOCTLs
static NTSTATUS ToStatus(Err e) {
    switch (e) {
    case Err::Ok: return STATUS_SUCCESS;
    case Err::Timeout: return STATUS_IO_TIMEOUT;
    case Err::Mute: return STATUS_IO_TIMEOUT;
    case Err::NoCard: return STATUS_NO_MEDIA;
    case Err::InvalidParam: return STATUS_INVALID_PARAMETER;
    case Err::NotSupported: return STATUS_NOT_SUPPORTED;
    case Err::BufferTooSmall: return STATUS_BUFFER_TOO_SMALL;
    case Err::Io: return STATUS_DEVICE_DATA_ERROR;
    case Err::Protocol: break;
    }
    return STATUS_DEVICE_PROTOCOL_ERROR;
}

struct Output {
    WDFREQUEST req;
    size_t info = 0;
    NTSTATUS Put(const void* data, size_t len) {
        void* out = nullptr;
        size_t cap = 0;
        NTSTATUS s = WdfRequestRetrieveOutputBuffer(req, len ? len : 1, &out, &cap);
        if (!NT_SUCCESS(s)) return s == STATUS_BUFFER_TOO_SMALL ? s : STATUS_BUFFER_TOO_SMALL;
        memcpy(out, data, len);
        info = len;
        return STATUS_SUCCESS;
    }
    NTSTATUS PutDword(DWORD v) { return Put(&v, sizeof(v)); }
};

static NTSTATUS GetAttribute(DeviceContext* ctx, DWORD attr, Output& out) {
    Slot& slot = *ctx->slot;
    const AtrInfo& a = slot.Info();
    const bool powered = slot.State() >= kNegotiable;
    switch (attr) {
    case SCARD_ATTR_VENDOR_NAME: return out.Put(kVendorName, sizeof(kVendorName) - 1);
    case SCARD_ATTR_VENDOR_IFD_TYPE: return out.Put(kIfdType, sizeof(kIfdType) - 1);
    case SCARD_ATTR_VENDOR_IFD_VERSION: return out.PutDword(slot.FirmwareVersion());
    case SCARD_ATTR_DEVICE_UNIT: return out.PutDword(ctx->unit);
    case SCARD_ATTR_CHANNEL_ID: return out.PutDword(SCARD_READER_TYPE_USB << 16);
    case SCARD_ATTR_PROTOCOL_TYPES: return out.PutDword(SCARD_PROTOCOL_T0 | SCARD_PROTOCOL_T1);
    case SCARD_ATTR_DEFAULT_CLK:
    case SCARD_ATTR_MAX_CLK: return out.PutDword(kClockKhz);
    case SCARD_ATTR_DEFAULT_DATA_RATE:
    case SCARD_ATTR_MAX_DATA_RATE: return out.PutDword(kDataRate);
    case SCARD_ATTR_MAX_IFSD: return out.PutDword(254);
    case SCARD_ATTR_POWER_MGMT_SUPPORT: return out.PutDword(0);
    case SCARD_ATTR_CHARACTERISTICS: return out.PutDword(0);
    case SCARD_ATTR_ICC_PRESENCE: return out.PutDword(slot.Present() ? 1 : 0);
    case SCARD_ATTR_ICC_INTERFACE_STATUS: return out.PutDword(powered ? 1 : 0);
    case SCARD_ATTR_CURRENT_PROTOCOL_TYPE: return out.PutDword(slot.Protocol());
    case SCARD_ATTR_ATR_STRING:
        if (!powered) return STATUS_NO_MEDIA;
        return out.Put(slot.Atr().data(), slot.Atr().size());
    case SCARD_ATTR_CURRENT_CLK: return powered ? out.PutDword(kClockKhz) : STATUS_NO_MEDIA;
    case SCARD_ATTR_CURRENT_F: return powered ? out.PutDword(372) : STATUS_NO_MEDIA;
    case SCARD_ATTR_CURRENT_D: return powered ? out.PutDword(1) : STATUS_NO_MEDIA;
    case SCARD_ATTR_CURRENT_N: return powered ? out.PutDword(a.n) : STATUS_NO_MEDIA;
    case SCARD_ATTR_CURRENT_W: return powered ? out.PutDword(a.wi) : STATUS_NO_MEDIA;
    case SCARD_ATTR_CURRENT_IFSC: return powered ? out.PutDword(a.ifsc) : STATUS_NO_MEDIA;
    case SCARD_ATTR_CURRENT_IFSD: return powered ? out.PutDword(254) : STATUS_NO_MEDIA;
    case SCARD_ATTR_CURRENT_BWT: return powered ? out.PutDword(a.bwi) : STATUS_NO_MEDIA;
    case SCARD_ATTR_CURRENT_CWT: return powered ? out.PutDword(a.cwi) : STATUS_NO_MEDIA;
    case SCARD_ATTR_CURRENT_EBC_ENCODING: return powered ? out.PutDword(a.crc ? 1 : 0) : STATUS_NO_MEDIA;
    }
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS InputDword(WDFREQUEST req, DWORD& v) {
    void* in = nullptr;
    NTSTATUS s = WdfRequestRetrieveInputBuffer(req, sizeof(DWORD), &in, nullptr);
    if (NT_SUCCESS(s)) v = *static_cast<DWORD*>(in);
    return s;
}

static VOID EvtFileCreate(WDFDEVICE, WDFREQUEST req, WDFFILEOBJECT) {
    Log("create (requestor %s)", WdfRequestGetRequestorMode(req) == KernelMode ? "kernel" : "user");
    WdfRequestComplete(req, STATUS_SUCCESS);
}

static VOID EvtFileClose(WDFFILEOBJECT) { Log("close"); }

static VOID EvtIoDeviceControl(WDFQUEUE queue, WDFREQUEST req, size_t outLen, size_t inLen, ULONG code) {
    auto* ctx = GetContext(WdfIoQueueGetDevice(queue));
    Log("ioctl %08lX enter (in %zu, out %zu, requestor %s)", code, inLen, outLen,
        WdfRequestGetRequestorMode(req) == KernelMode ? "kernel" : "user");

    if (code == IOCTL_SMARTCARD_IS_PRESENT || code == IOCTL_SMARTCARD_IS_ABSENT) {
        const bool wantPresent = code == IOCTL_SMARTCARD_IS_PRESENT;
        WdfWaitLockAcquire(ctx->presenceLock, nullptr);
        if ((ctx->cardPresent != 0) == wantPresent) {
            Log("  %s: already so, completing", wantPresent ? "IS_PRESENT" : "IS_ABSENT");
            WdfRequestComplete(req, STATUS_SUCCESS);
        } else {
            NTSTATUS s = WdfRequestForwardToIoQueue(req, wantPresent ? ctx->presentQueue : ctx->absentQueue);
            Log("  %s: pending (forward %08lX)", wantPresent ? "IS_PRESENT" : "IS_ABSENT", ULONG(s));
            if (!NT_SUCCESS(s)) WdfRequestComplete(req, s);
        }
        WdfWaitLockRelease(ctx->presenceLock);
        return;
    }

    Output out{req};
    NTSTATUS s;
    if (!ctx->slot || !EnsureInit(ctx)) {
        WdfRequestComplete(req, STATUS_DEVICE_NOT_READY);
        return;
    }
    SyncSlot(ctx);
    Slot& slot = *ctx->slot;
    DWORD arg = 0;

    switch (code) {
    case IOCTL_SMARTCARD_GET_ATTRIBUTE:
        s = InputDword(req, arg);
        if (NT_SUCCESS(s)) s = GetAttribute(ctx, arg, out);
        break;

    case IOCTL_SMARTCARD_SET_ATTRIBUTE:
        s = InputDword(req, arg);
        if (NT_SUCCESS(s))
            s = (arg == SCARD_ATTR_DEVICE_IN_USE || arg == SCARD_ATTR_SUPRESS_T1_IFS_REQUEST) ? STATUS_SUCCESS
                                                                                             : STATUS_NOT_SUPPORTED;
        break;

    case IOCTL_SMARTCARD_GET_STATE:
        s = out.PutDword(slot.State());
        break;

    case IOCTL_SMARTCARD_GET_LAST_ERROR:
        s = out.PutDword(0);
        break;

    case IOCTL_SMARTCARD_POWER:
        s = InputDword(req, arg);
        if (!NT_SUCCESS(s)) break;
        if (arg == SCARD_POWER_DOWN) {
            s = ToStatus(slot.PowerOff());
        } else if (arg == SCARD_COLD_RESET || arg == SCARD_WARM_RESET) {
            Bytes atr;
            Err e = slot.PowerOn(atr);
            if (e == Err::Mute || e == Err::Protocol) s = STATUS_UNRECOGNIZED_MEDIA;
            else s = ToStatus(e);
            void* outBuf = nullptr;
            size_t outLen = 0;
            if (NT_SUCCESS(s) && NT_SUCCESS(WdfRequestRetrieveOutputBuffer(req, 1, &outBuf, &outLen)))
                s = out.Put(atr.data(), atr.size());  // ATR only when the caller passed a buffer
        } else {
            s = STATUS_INVALID_DEVICE_REQUEST;
        }
        break;

    case IOCTL_SMARTCARD_SET_PROTOCOL: {
        s = InputDword(req, arg);
        if (!NT_SUCCESS(s)) break;
        uint32_t selected = 0;
        Err e = slot.SetProtocol(arg, selected);
        s = e == Err::NotSupported ? STATUS_INVALID_DEVICE_REQUEST
          : e == Err::InvalidParam ? STATUS_INVALID_DEVICE_STATE : ToStatus(e);
        if (NT_SUCCESS(s)) s = out.PutDword(selected);
        break;
    }

    case IOCTL_SMARTCARD_TRANSMIT: {
        void* inBuf = nullptr;
        size_t inLen = 0;
        s = WdfRequestRetrieveInputBuffer(req, sizeof(SCARD_IO_REQUEST), &inBuf, &inLen);
        if (!NT_SUCCESS(s)) break;
        auto* io = static_cast<SCARD_IO_REQUEST*>(inBuf);
        if (io->cbPciLength < sizeof(SCARD_IO_REQUEST) || io->cbPciLength > inLen) { s = STATUS_INVALID_PARAMETER; break; }
        if (!slot.Protocol()) { s = slot.Present() ? STATUS_INVALID_DEVICE_STATE : STATUS_NO_MEDIA; break; }
        if (io->dwProtocol != slot.Protocol()) { s = STATUS_INVALID_DEVICE_STATE; break; }
        const uint8_t* base = static_cast<const uint8_t*>(inBuf);
        Bytes apdu(base + io->cbPciLength, base + inLen);
        const DWORD protocol = io->dwProtocol;  // the input buffer is reused for output
        Bytes resp;
        s = ToStatus(slot.Transmit(protocol, apdu, resp));
        if (!NT_SUCCESS(s)) break;
        Bytes reply(sizeof(SCARD_IO_REQUEST));
        auto* hdr = reinterpret_cast<SCARD_IO_REQUEST*>(reply.data());
        hdr->dwProtocol = protocol;
        hdr->cbPciLength = sizeof(SCARD_IO_REQUEST);
        reply.insert(reply.end(), resp.begin(), resp.end());
        s = out.Put(reply.data(), reply.size());
        break;
    }

    default:
        s = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }
    Log("ioctl %08lX arg %08lX -> %08lX (%zu bytes), state %lu", code, arg, ULONG(s), NT_SUCCESS(s) ? out.info : 0,
        slot.State());
    WdfRequestCompleteWithInformation(req, s, NT_SUCCESS(s) ? out.info : 0);
}

// ------------------------------------------------------------------------------ driver
static NTSTATUS EvtDeviceAdd(WDFDRIVER, PWDFDEVICE_INIT init) {
    Log("---- EvtDeviceAdd (build " __DATE__ " " __TIME__ ")");
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = EvtPrepareHardware;
    pnp.EvtDeviceReleaseHardware = EvtReleaseHardware;
    pnp.EvtDeviceD0Entry = EvtD0Entry;
    pnp.EvtDeviceD0Exit = EvtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &pnp);

    WDF_FILEOBJECT_CONFIG fileConfig;
    WDF_FILEOBJECT_CONFIG_INIT(&fileConfig, EvtFileCreate, EvtFileClose, WDF_NO_EVENT_CALLBACK);
    WdfDeviceInitSetFileObjectConfig(init, &fileConfig, WDF_NO_OBJECT_ATTRIBUTES);

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, DeviceContext);
    attr.EvtCleanupCallback = EvtDeviceCleanup;
    WDFDEVICE device;
    NTSTATUS s = WdfDeviceCreate(&init, &attr, &device);
    if (!NT_SUCCESS(s)) return s;

    auto* ctx = GetContext(device);
    ctx->unit = DWORD(InterlockedIncrement(&g_nextUnit));
    s = WdfWaitLockCreate(WDF_NO_OBJECT_ATTRIBUTES, &ctx->presenceLock);
    if (!NT_SUCCESS(s)) return s;

    WDF_IO_QUEUE_CONFIG q;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&q, WdfIoQueueDispatchSequential);
    q.EvtIoDeviceControl = EvtIoDeviceControl;
    s = WdfIoQueueCreate(device, &q, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(s)) return s;

    WDF_IO_QUEUE_CONFIG_INIT(&q, WdfIoQueueDispatchManual);
    s = WdfIoQueueCreate(device, &q, WDF_NO_OBJECT_ATTRIBUTES, &ctx->presentQueue);
    if (!NT_SUCCESS(s)) return s;
    s = WdfIoQueueCreate(device, &q, WDF_NO_OBJECT_ATTRIBUTES, &ctx->absentQueue);
    if (!NT_SUCCESS(s)) return s;

    return WdfDeviceCreateDeviceInterface(device, &EZ_GUID_SMARTCARD_READER, nullptr);
}

extern "C" NTSTATUS DriverEntry(PDRIVER_OBJECT driverObject, PUNICODE_STRING registryPath) {
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, EvtDeviceAdd);
    return WdfDriverCreate(driverObject, registryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}
