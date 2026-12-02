#include "ccid.h"

const char* ErrName(Err e) {
    switch (e) {
    case Err::Ok: return "Ok";
    case Err::Timeout: return "Timeout";
    case Err::Io: return "Io";
    case Err::Protocol: return "Protocol";
    case Err::NoCard: return "NoCard";
    case Err::Mute: return "Mute";
    case Err::InvalidParam: return "InvalidParam";
    case Err::NotSupported: return "NotSupported";
    case Err::BufferTooSmall: return "BufferTooSmall";
    }
    return "?";
}

static uint32_t BigEndian32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}

Err Ccid::Command(uint8_t type, const Bytes& data, uint8_t param1, CcidReply& reply, uint32_t timeoutMs) {
    const uint8_t seq = seq_++;
    const uint32_t len = static_cast<uint32_t>(data.size());
    Bytes frame = {type, uint8_t(len >> 24), uint8_t(len >> 16), uint8_t(len >> 8), uint8_t(len),
                   0, seq, param1, 0, 0};
    frame.insert(frame.end(), data.begin(), data.end());
    if (Err e = t_.Write(frame.data(), frame.size()); e != Err::Ok) return e;

    uint8_t chunk[0x200];
    for (int frames = 0; frames < 64; ++frames) {
        Bytes buf;
        while (buf.size() < 10 || buf.size() < 10 + size_t(BigEndian32(&buf[1]))) {
            size_t got = 0;
            if (Err e = t_.Read(chunk, sizeof(chunk), &got, timeoutMs); e != Err::Ok) return e;
            if (got == 0) continue;
            buf.insert(buf.end(), chunk, chunk + got);
            if (buf.size() >= 10 && BigEndian32(&buf[1]) > 0x10000) return Err::Protocol;
        }
        if (buf[6] != seq) continue;  // stale reply to an earlier, abandoned command
        reply.type = buf[0];
        reply.status = buf[7];
        reply.error = buf[8];
        reply.param = buf[9];
        if ((reply.status & 0xC0) == 0x80) continue;  // time extension: the real reply follows
        reply.data.assign(buf.begin() + 10, buf.begin() + 10 + BigEndian32(&buf[1]));
        return Err::Ok;
    }
    return Err::Protocol;
}

Err Ccid::ReplyError(const CcidReply& r) {
    if (!r.Failed()) return Err::Ok;
    if (r.IccStatus() == 2) return Err::NoCard;
    if (r.error == 0xFE) return Err::Mute;
    return Err::Protocol;
}
