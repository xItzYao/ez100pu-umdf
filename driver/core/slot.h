// Card slot: power, ATR, protocol selection and APDU transmission (T=0 / T=1).
// The reader works at TPDU level, so T=1 blocks are built here (the job smclib did
// for the original kernel driver).
#pragma once
#include "ccid.h"

struct AtrInfo {
    bool inverse = false;       // TS = 3F
    uint8_t fidi = 0x11;        // TA1 (default Fd/Dd)
    uint8_t n = 0;              // TC1, extra guard time
    bool specific = false;      // TA2 present: protocol fixed by the card
    uint8_t specificProtocol = 0;
    uint32_t protocols = 0;     // bit 0 = T=0, bit 1 = T=1 (same as SCARD_PROTOCOL_T0/T1)
    int firstProtocol = 0;      // protocol the card uses if no PPS is done
    uint8_t wi = 10;            // T=0 waiting integer (TC2)
    uint8_t ifsc = 32;          // T=1
    uint8_t bwi = 4, cwi = 13;  // T=1
    bool crc = false;           // T=1 error detection
    Bytes historical;
};

bool ParseAtr(const Bytes& atr, AtrInfo& out);

class T1 {
public:
    explicit T1(Ccid& ccid) : ccid_(ccid) {}
    void Reset(uint8_t ifsc);
    Err Transmit(const Bytes& apdu, Bytes& response);

private:
    Err Exchange(const Bytes& block, Bytes& reply, uint8_t bwi);
    static Bytes Block(uint8_t pcb, const uint8_t* inf, size_t len);
    static bool Valid(const Bytes& b);
    Err NegotiateIfsd();

    Ccid& ccid_;
    uint8_t ifsc_ = 32;
    uint8_t ns_ = 0;  // N(S) of the next I-block we send
    uint8_t nr_ = 0;  // N(S) we expect from the card
    bool ifsdDone_ = false;
};

// Card states as reported to the smart card service (SCARD_* in winsmcrd.h).
enum CardState : uint32_t {
    kAbsent = 1, kSwallowed = 3, kNegotiable = 5, kSpecific = 6,
};

class Slot {
public:
    explicit Slot(ITransport& t) : ccid_(t), t1_(ccid_) {}

    Err Init();                       // reads firmware info and initial card presence
    Err PowerOff();
    Err PowerOn(Bytes& atr);          // cold reset
    Err SetProtocol(uint32_t requested, uint32_t& selected);
    Err Transmit(uint32_t protocol, const Bytes& apdu, Bytes& response);

    // Called from the card-change notification; only flips flags.
    void OnCardPresence(bool present);

    bool Present() const { return present_; }
    uint32_t State() const;
    uint32_t Protocol() const { return protocol_; }
    const Bytes& Atr() const { return atr_; }
    const AtrInfo& Info() const { return info_; }
    uint32_t FirmwareVersion() const { return fwVersion_; }
    const char* Firmware() const { return firmware_; }

private:
    Err SetParameters(int protocol);
    Err T0Transmit(const Bytes& apdu, Bytes& response);
    Err Xfr(uint8_t type, const Bytes& tpdu, Bytes& response, uint8_t bwi = 0);
    friend class T1;

    Ccid ccid_;
    T1 t1_;
    volatile bool present_ = false;
    volatile bool powered_ = false;
    uint32_t protocol_ = 0;  // 0 until SET_PROTOCOL succeeds
    Bytes atr_;
    AtrInfo info_;
    uint32_t fwVersion_ = 0;
    char firmware_[17] = {};
};
