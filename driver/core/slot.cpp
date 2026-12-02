#include "slot.h"

#include <cstring>

// ------------------------------------------------------------------------------------- ATR
bool ParseAtr(const Bytes& atr, AtrInfo& out) {
    out = AtrInfo{};
    if (atr.size() < 2 || (atr[0] != 0x3B && atr[0] != 0x3F)) return false;
    out.inverse = atr[0] == 0x3F;
    size_t i = 2;
    uint8_t y = atr[1] >> 4;
    const size_t hist = atr[1] & 0x0F;
    int level = 1, prevT = -1;
    bool sawT1Group = false, sawTd = false;
    for (;;) {
        int ta = -1, tb = -1, tc = -1, td = -1;
        auto next = [&](int& v) { if (i >= atr.size()) return false; v = atr[i++]; return true; };
        if ((y & 1) && !next(ta)) return false;
        if ((y & 2) && !next(tb)) return false;
        if ((y & 4) && !next(tc)) return false;
        if ((y & 8) && !next(td)) return false;
        if (level == 1) {
            if (ta >= 0) out.fidi = uint8_t(ta);
            if (tc >= 0) out.n = uint8_t(tc);
        } else if (level == 2) {
            if (ta >= 0) { out.specific = true; out.specificProtocol = uint8_t(ta & 0x0F); }
            if (tc >= 0 && prevT == 0) out.wi = uint8_t(tc);
        } else if (prevT == 1 && !sawT1Group) {
            sawT1Group = true;
            if (ta >= 0) out.ifsc = uint8_t(ta);
            if (tb >= 0) { out.bwi = uint8_t(tb >> 4); out.cwi = uint8_t(tb & 0x0F); }
            if (tc >= 0) out.crc = (tc & 1) != 0;
        }
        if (td < 0) break;
        prevT = td & 0x0F;
        if (!sawTd) { out.firstProtocol = prevT; sawTd = true; }
        if (prevT == 0) out.protocols |= 1;
        if (prevT == 1) out.protocols |= 2;
        y = uint8_t(td >> 4);
        ++level;
    }
    if (!sawTd) out.protocols = 1;  // no TD1: T=0 only
    if (i + hist > atr.size()) return false;
    out.historical.assign(atr.begin() + i, atr.begin() + i + hist);
    if (out.ifsc == 0 || out.ifsc == 0xFF) out.ifsc = 32;
    return true;
}

// ------------------------------------------------------------------------------------- Slot
Err Slot::Xfr(uint8_t type, const Bytes& tpdu, Bytes& response, uint8_t bwi) {
    if (!present_) return Err::NoCard;
    CcidReply r;
    if (Err e = ccid_.Command(type, tpdu, bwi, r, 60000); e != Err::Ok) return e;
    if (Err e = Ccid::ReplyError(r); e != Err::Ok) {
        if (e == Err::NoCard) { present_ = false; powered_ = false; protocol_ = 0; }
        return e;
    }
    if (r.type != kDataBlock) return Err::Protocol;
    response = std::move(r.data);
    return Err::Ok;
}

Err Slot::Init() {
    CcidReply r;
    if (Err e = ccid_.Command(kReaderInfo, {}, 0, r); e != Err::Ok) return e;
    if (r.type != kReaderInfo || r.data.size() < 16) return Err::Protocol;
    memcpy(firmware_, r.data.data(), 16);
    firmware_[16] = 0;
    fwVersion_ = 0;
    for (int k = 12; k < 16; ++k) fwVersion_ = (fwVersion_ << 4) | uint32_t((r.data[k] - '0') & 0x0F);
    present_ = r.IccStatus() != 2;
    return PowerOff();
}

Err Slot::PowerOff() {
    powered_ = false;
    protocol_ = 0;
    atr_.clear();
    CcidReply r;
    return ccid_.Command(kPowerOff, {}, 0, r);
}

Err Slot::PowerOn(Bytes& atr) {
    if (!present_) return Err::NoCard;
    if (Err e = PowerOff(); e != Err::Ok) return e;
    CcidReply r;
    if (Err e = ccid_.Command(kPowerOn, {}, 0, r); e != Err::Ok) return e;
    if (Err e = Ccid::ReplyError(r); e != Err::Ok) {
        if (e == Err::NoCard) present_ = false;
        return e;
    }
    // The firmware prefixes the ATR with one extra byte (the original driver skips it too).
    if (r.type != kDataBlock || r.data.size() < 3) return Err::Protocol;
    atr_.assign(r.data.begin() + 1, r.data.end());
    if (!ParseAtr(atr_, info_)) { PowerOff(); return Err::Protocol; }
    powered_ = true;
    t1_.Reset(info_.ifsc);
    atr = atr_;
    return Err::Ok;
}

uint32_t Slot::State() const {
    if (!present_) return kAbsent;
    if (!powered_) return kSwallowed;
    return protocol_ ? kSpecific : kNegotiable;
}

void Slot::OnCardPresence(bool present) {
    if (!present) { powered_ = false; protocol_ = 0; atr_.clear(); }
    present_ = present;
}

Err Slot::SetParameters(int protocol) {
    // Mirrors sub_035bc of the original driver. Speed stays at the default Fd/Dd (0x11):
    // the higher rates need firmware-specific guard-time workarounds, and these cards'
    // commands are short enough that it does not matter.
    const uint8_t conv = info_.inverse ? 0x02 : 0x00;
    CcidReply r;
    Err e;
    if (protocol == 1) {
        if (info_.crc) return Err::NotSupported;
        Bytes p = {0x11, conv, info_.n, uint8_t((info_.bwi << 4) | info_.cwi), 0, 0, 0};
        e = ccid_.Command(kSetParameters, p, 1, r);
    } else {
        Bytes p = {0x11, conv, uint8_t(info_.n + 1), info_.wi, 0};
        e = ccid_.Command(kSetParameters, p, 0, r);
    }
    if (e != Err::Ok) return e;
    return Ccid::ReplyError(r);
}

Err Slot::SetProtocol(uint32_t requested, uint32_t& selected) {
    if (!present_) return Err::NoCard;
    if (!powered_) return Err::InvalidParam;
    uint32_t usable = (requested & 3) & info_.protocols;
    if (info_.specific) usable &= (info_.specificProtocol == 1) ? 2u : 1u;
    if (!usable) return Err::NotSupported;
    const int protocol = (usable & 2) ? 1 : 0;  // prefer T=1, like the original driver

    if (!info_.specific && protocol != info_.firstProtocol) {
        // PPS to switch protocol, default speed (no PPS1).
        Bytes pps = {0xFF, uint8_t(protocol), 0};
        pps[2] = pps[0] ^ pps[1];
        Bytes reply;
        Err e = Xfr(kXfrBlock, pps, reply);
        if (e != Err::Ok || reply != pps) { Bytes atr; PowerOn(atr); return e != Err::Ok ? e : Err::Protocol; }
    }
    if (Err e = SetParameters(protocol); e != Err::Ok) return e;
    protocol_ = protocol == 1 ? 2u : 1u;
    t1_.Reset(info_.ifsc);
    selected = protocol_;
    return Err::Ok;
}

Err Slot::Transmit(uint32_t protocol, const Bytes& apdu, Bytes& response) {
    if (!present_) return Err::NoCard;
    if (!protocol_ || protocol != protocol_) return Err::InvalidParam;
    if (apdu.size() < 4) return Err::InvalidParam;
    Err e = protocol_ == 2 ? t1_.Transmit(apdu, response) : T0Transmit(apdu, response);
    if (e == Err::NoCard) OnCardPresence(false);
    return e;
}

// ------------------------------------------------------------------------------------- T=0
// TPDU level: the reader handles procedure bytes. Like smclib, 61xx / 6Cxx go back to the
// caller unchanged.
Err Slot::T0Transmit(const Bytes& apdu, Bytes& response) {
    if (apdu.size() == 4) {
        if (fwVersion_ >= 0x90) return Xfr(kXfrShortT0, apdu, response);
        Bytes tpdu = apdu;
        tpdu.push_back(0);
        return Xfr(kXfrBlock, tpdu, response);
    }
    if (apdu.size() == 5) return Xfr(kXfrBlock, apdu, response);  // case 2
    const size_t lc = apdu[4];
    if (lc == 0) return Err::NotSupported;                              // extended length
    if (apdu.size() == 5 + lc) return Xfr(kXfrBlock, apdu, response);   // case 3
    if (apdu.size() == 6 + lc) {                                         // case 4: drop Le
        Bytes tpdu(apdu.begin(), apdu.end() - 1);
        return Xfr(kXfrBlock, tpdu, response);
    }
    return Err::InvalidParam;
}

// ------------------------------------------------------------------------------------- T=1
void T1::Reset(uint8_t ifsc) {
    ifsc_ = ifsc ? ifsc : 32;
    ns_ = nr_ = 0;
    ifsdDone_ = false;
}

Bytes T1::Block(uint8_t pcb, const uint8_t* inf, size_t len) {
    Bytes b = {0x00, pcb, uint8_t(len)};
    b.insert(b.end(), inf, inf + len);
    uint8_t lrc = 0;
    for (uint8_t x : b) lrc ^= x;
    b.push_back(lrc);
    return b;
}

bool T1::Valid(const Bytes& b) {
    if (b.size() < 4 || b[2] == 0xFF || b.size() != size_t(b[2]) + 4) return false;
    uint8_t lrc = 0;
    for (uint8_t x : b) lrc ^= x;
    return lrc == 0;
}

Err T1::Exchange(const Bytes& block, Bytes& reply, uint8_t bwi) {
    // Reuses Slot::Xfr through the owning Ccid; the card answers with a whole block.
    CcidReply r;
    if (Err e = ccid_.Command(kXfrBlock, block, bwi, r, 60000); e != Err::Ok) return e;
    if (Err e = Ccid::ReplyError(r); e != Err::Ok) return e;
    if (r.type != kDataBlock) return Err::Protocol;
    reply = std::move(r.data);
    return Err::Ok;
}

Err T1::NegotiateIfsd() {
    // S(IFS request) announcing IFSD = 254, as smclib does on the first exchange.
    const uint8_t ifsd = 254;
    Bytes reply;
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (Err e = Exchange(Block(0xC1, &ifsd, 1), reply, 0); e != Err::Ok) {
            if (e == Err::Mute || e == Err::Timeout) continue;
            return e;
        }
        if (Valid(reply) && reply[1] == 0xE1) break;
    }
    ifsdDone_ = true;  // a card that ignores the request keeps IFSD = 32, still fine
    return Err::Ok;
}

Err T1::Transmit(const Bytes& apdu, Bytes& response) {
    response.clear();
    if (!ifsdDone_) {
        if (Err e = NegotiateIfsd(); e != Err::Ok) return e;
    }

    size_t offset = 0;
    auto chunkLen = [&] { return (apdu.size() - offset) < ifsc_ ? apdu.size() - offset : size_t(ifsc_); };
    auto makeI = [&] {
        const size_t n = chunkLen();
        const bool more = offset + n < apdu.size();
        return Block(uint8_t((ns_ << 6) | (more ? 0x20 : 0)), apdu.data() + offset, n);
    };

    bool sending = true;
    Bytes lastI = makeI();
    Bytes toSend = lastI;
    uint8_t bwi = 0;
    int errors = 0;
    for (int rounds = 0; rounds < 512; ++rounds) {
        Bytes reply;
        Err e = Exchange(toSend, reply, bwi);
        bwi = 0;
        if (e == Err::NoCard || e == Err::Io) return e;
        if (e != Err::Ok || !Valid(reply)) {
            if (++errors > 3) return e != Err::Ok ? e : Err::Protocol;
            toSend = Block(uint8_t(0x80 | (nr_ << 4) | (e == Err::Ok ? 0x01 : 0x02)), nullptr, 0);
            continue;
        }
        const uint8_t pcb = reply[1];
        const uint8_t* inf = reply.data() + 3;
        const size_t len = reply[2];

        if ((pcb & 0xC0) == 0xC0) {  // S-block
            switch (pcb & 0x3F) {
            case 0x03:  // WTX request
                if (len != 1) return Err::Protocol;
                toSend = Block(0xE3, inf, 1);
                bwi = inf[0];
                continue;
            case 0x01:  // IFS request from the card
                if (len != 1 || inf[0] == 0 || inf[0] == 0xFF) return Err::Protocol;
                ifsc_ = inf[0];
                toSend = Block(0xE1, inf, 1);
                continue;
            case 0x02:  // abort request
                Exchange(Block(0xE2, nullptr, 0), reply, 0);
                return Err::Protocol;
            default:
                return Err::Protocol;
            }
        }
        if ((pcb & 0xC0) == 0x80) {  // R-block
            const uint8_t nrCard = (pcb >> 4) & 1;
            if (sending && nrCard != ns_ && (lastI[1] & 0x20)) {
                // Acknowledges a chained block: send the next one.
                offset += lastI[2];
                ns_ ^= 1;
                lastI = makeI();
                toSend = lastI;
                errors = 0;
                continue;
            }
            if (++errors > 3) return Err::Protocol;
            toSend = sending ? lastI : toSend;  // retransmit what we sent last
            continue;
        }
        // I-block
        if (sending) {
            if (lastI[1] & 0x20) return Err::Protocol;  // card answered mid-chain
            ns_ ^= 1;
            sending = false;
        }
        if (((pcb >> 6) & 1) != nr_) {  // duplicate: ask for the next one again
            if (++errors > 3) return Err::Protocol;
            toSend = Block(uint8_t(0x80 | (nr_ << 4)), nullptr, 0);
            continue;
        }
        response.insert(response.end(), inf, inf + len);
        nr_ ^= 1;
        errors = 0;
        if (!(pcb & 0x20)) return Err::Ok;
        toSend = Block(uint8_t(0x80 | (nr_ << 4)), nullptr, 0);
    }
    return Err::Protocol;
}
