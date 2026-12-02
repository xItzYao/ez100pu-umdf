// Transport and framing for the EZ100PU's CCID-like protocol (see PROTOCOL.md).
// Independent of UMDF so the same code runs in the driver and in the WinUSB test tool.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

using Bytes = std::vector<uint8_t>;

enum class Err {
    Ok,
    Timeout,        // reader did not answer in time
    Io,             // USB transfer failed
    Protocol,       // malformed or unexpected reader/card response
    NoCard,         // no card in the slot
    Mute,           // card did not answer (CCID bError 0xFE)
    InvalidParam,   // bad request from the caller
    NotSupported,   // card/reader feature this driver does not implement
    BufferTooSmall,
};

const char* ErrName(Err e);

struct ITransport {
    virtual ~ITransport() = default;
    virtual Err Write(const uint8_t* data, size_t len) = 0;
    // One bulk IN transfer; returns Err::Timeout if nothing arrived within timeoutMs.
    virtual Err Read(uint8_t* buf, size_t cap, size_t* got, uint32_t timeoutMs) = 0;
};

// CCID message types used by this reader.
enum : uint8_t {
    kPowerOn = 0x62,
    kPowerOff = 0x63,
    kSetParameters = 0x61,
    kXfrBlock = 0x6F,
    kReaderInfo = 0x60,   // vendor: firmware string and version
    kXfrShortT0 = 0x57,   // vendor: T=0 case-1 APDU (4 bytes), firmware >= 0x90
    kDataBlock = 0x80,
    kSlotStatus = 0x81,
    kParameters = 0x82,
};

struct CcidReply {
    uint8_t type = 0;
    uint8_t status = 0;   // bStatus: bits 0-1 ICC status, bits 6-7 command status
    uint8_t error = 0;    // bError
    uint8_t param = 0;    // byte 9 (bProtocolNum for Parameters, chain param for DataBlock)
    Bytes data;

    bool Failed() const { return (status & 0xC0) != 0; }
    uint8_t IccStatus() const { return status & 0x03; }  // 0 active, 1 inactive, 2 absent
};

class Ccid {
public:
    explicit Ccid(ITransport& t) : t_(t) {}
    // Sends one command and waits for its reply. dwLength is big-endian on this reader.
    Err Command(uint8_t type, const Bytes& data, uint8_t param1, CcidReply& reply,
                uint32_t timeoutMs = 15000);
    // Maps a failed reply to an error code.
    static Err ReplyError(const CcidReply& r);

private:
    ITransport& t_;
    uint8_t seq_ = 0;
};
