#include "zipcrypt.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <cstring>

namespace zipcrypt {

namespace {

constexpr size_t kBatch = 256 << 10;   // AES keystream is made this much at a time
constexpr ULONG kIterations = 1000;    // WinZip's PBKDF2 round count

void Wipe(void* p, size_t n) {
    if (n) SecureZeroMemory(p, n);
}

void Wipe(std::vector<uint8_t>& v) {
    Wipe(v.data(), v.size());
    v.clear();
}

// ---- ZipCrypto ------------------------------------------------------------------

uint32_t g_table[256];
struct Table {
    Table() {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            g_table[i] = c;
        }
    }
} g_tableInit;

// PKWARE's key update. The CRC here is the plain table step, without the usual inversions.
void Update(uint32_t* k, uint8_t c) {
    k[0] = g_table[(k[0] ^ c) & 0xFF] ^ (k[0] >> 8);
    k[1] = (k[1] + (k[0] & 0xFF)) * 134775813u + 1;
    k[2] = g_table[(k[2] ^ (k[1] >> 24)) & 0xFF] ^ (k[2] >> 8);
}

uint8_t DecryptByte(uint32_t* k, uint8_t c) {
    uint32_t t = (k[2] | 2) & 0xFFFF;
    c ^= uint8_t((t * (t ^ 1)) >> 8);
    Update(k, c);
    return c;
}

// ---- CNG ------------------------------------------------------------------------

// The two algorithm providers, opened once and kept for the life of the process.
struct Providers {
    BCRYPT_ALG_HANDLE hmac = nullptr;   // HMAC-SHA1, for PBKDF2 and the authentication code
    BCRYPT_ALG_HANDLE aes = nullptr;    // AES, in ECB mode: it only makes the keystream
    ULONG hashObj = 0, aesObj = 0;
    bool ok = false;

    Providers() {
        ULONG got = 0;
        ok = BCryptOpenAlgorithmProvider(&hmac, BCRYPT_SHA1_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG) >= 0 &&
             BCryptOpenAlgorithmProvider(&aes, BCRYPT_AES_ALGORITHM, nullptr, 0) >= 0 &&
             BCryptSetProperty(aes, BCRYPT_CHAINING_MODE, PUCHAR(BCRYPT_CHAIN_MODE_ECB), sizeof(BCRYPT_CHAIN_MODE_ECB), 0) >= 0 &&
             BCryptGetProperty(hmac, BCRYPT_OBJECT_LENGTH, PUCHAR(&hashObj), sizeof hashObj, &got, 0) >= 0 &&
             BCryptGetProperty(aes, BCRYPT_OBJECT_LENGTH, PUCHAR(&aesObj), sizeof aesObj, &got, 0) >= 0;
    }
};

const Providers& P() {
    static Providers p;
    return p;
}

std::vector<uint8_t> Bytes(const std::wstring& s, UINT cp) {
    int n = WideCharToMultiByte(cp, 0, s.c_str(), int(s.size()), nullptr, 0, nullptr, nullptr);
    std::vector<uint8_t> b(size_t(std::max(n, 0)));
    if (n > 0) WideCharToMultiByte(cp, 0, s.c_str(), int(s.size()), reinterpret_cast<char*>(b.data()), n, nullptr, nullptr);
    return b;
}

}  // namespace

size_t AesSaltLen(int strength) {
    switch (strength) {
        case 1: return 8;
        case 2: return 12;
        case 3: return 16;
        default: return 0;
    }
}

Password::Password(const std::wstring& pw) {
    if (pw.empty()) return;
    for (UINT cp : {UINT(CP_UTF8), UINT(CP_ACP), UINT(CP_OEMCP)}) {
        std::vector<uint8_t> b = Bytes(pw, cp);
        bool dup = b.empty();
        for (auto& f : forms_) dup = dup || f == b;
        if (dup) Wipe(b);
        else forms_.push_back(std::move(b));
    }
}

Password::~Password() {
    for (auto& f : forms_) Wipe(f);
}

Cipher::~Cipher() {
    Reset();
}

void Cipher::Reset() {
    if (aesKey_) BCryptDestroyKey(aesKey_);
    if (hash_) BCryptDestroyHash(hash_);
    aesKey_ = hash_ = nullptr;
    Wipe(aesObj_);
    Wipe(hashObj_);
    Wipe(stream_);
    SecureZeroMemory(key_, sizeof key_);
    streamPos_ = 0;
    counter_ = 1;
    kind_ = 0;
    failed_ = false;
}

Open Cipher::OpenZipCrypto(Password& pw, const uint8_t* header, uint8_t check) {
    for (size_t t = 0; t < pw.Forms(); t++) {
        size_t i = (pw.Preferred() + t) % pw.Forms();
        const std::vector<uint8_t>& form = pw.Form(i);
        uint32_t k[3] = {305419896u, 591751049u, 878082192u};
        for (uint8_t c : form) Update(k, c);
        uint8_t last = 0;
        for (size_t j = 0; j < kZipCryptoHeader; j++) last = DecryptByte(k, header[j]);
        if (last == check) {
            Reset();
            kind_ = 1;
            memcpy(key_, k, sizeof k);
            SecureZeroMemory(k, sizeof k);
            pw.Prefer(i);
            return Open::Ok;
        }
        SecureZeroMemory(k, sizeof k);
    }
    return Open::Wrong;
}

// Keys come from PBKDF2-HMAC-SHA1 over the password and salt: the AES key, the HMAC key,
// then the 2-byte verifier, which says whether the password is right before any data is read.
Open Cipher::TryAes(const std::vector<uint8_t>& pw, int strength, const uint8_t* header) {
    const Providers& p = P();
    size_t salt = AesSaltLen(strength), keyLen = 8 * size_t(strength + 1);
    if (!p.ok) return Open::Failed;
    uint8_t derived[2 * 32 + 2];
    static const uint8_t kNone = 0;
    if (BCryptDeriveKeyPBKDF2(p.hmac, PUCHAR(pw.empty() ? &kNone : pw.data()), ULONG(pw.size()), PUCHAR(const_cast<uint8_t*>(header)),
                              ULONG(salt), kIterations, derived, ULONG(2 * keyLen + 2), 0) < 0) {
        Wipe(derived, sizeof derived);
        return Open::Failed;
    }
    Open result = Open::Wrong;
    if (memcmp(derived + 2 * keyLen, header + salt, 2) == 0) {
        Reset();
        kind_ = 2;
        aesObj_.resize(p.aesObj);
        hashObj_.resize(p.hashObj);
        if (BCryptGenerateSymmetricKey(p.aes, &aesKey_, aesObj_.data(), p.aesObj, derived, ULONG(keyLen), 0) < 0 ||
            BCryptCreateHash(p.hmac, &hash_, hashObj_.data(), p.hashObj, derived + keyLen, ULONG(keyLen), 0) < 0) {
            Reset();
            result = Open::Failed;
        } else {
            result = Open::Ok;
        }
    }
    Wipe(derived, sizeof derived);
    return result;
}

Open Cipher::OpenAes(Password& pw, int strength, const uint8_t* header) {
    if (!AesSaltLen(strength)) return Open::Failed;
    for (size_t t = 0; t < pw.Forms(); t++) {
        size_t i = (pw.Preferred() + t) % pw.Forms();
        Open r = TryAes(pw.Form(i), strength, header);
        if (r == Open::Ok) pw.Prefer(i);
        if (r != Open::Wrong) return r;
    }
    return Open::Wrong;
}

// WinZip's counter mode: the 16-byte block is a little-endian counter, starting at 1,
// which is encrypted with AES to give the next 16 bytes of keystream.
void Cipher::Refill() {
    stream_.resize(kBatch);
    for (size_t at = 0; at < kBatch; at += 16) {
        memset(&stream_[at], 0, 16);
        memcpy(&stream_[at], &counter_, 8);
        counter_++;
    }
    ULONG got = 0;
    if (BCryptEncrypt(aesKey_, stream_.data(), kBatch, nullptr, nullptr, 0, stream_.data(), kBatch, &got, 0) < 0) {
        memset(stream_.data(), 0, kBatch);   // can't happen with a good key; Finish() then fails
        failed_ = true;
    }
    streamPos_ = 0;
}

void Cipher::Authenticate(const uint8_t* p, size_t n) {
    if (kind_ != 2) return;
    for (size_t at = 0; at < n;) {
        ULONG part = ULONG(std::min<size_t>(n - at, 1u << 30));
        if (BCryptHashData(hash_, const_cast<uint8_t*>(p) + at, part, 0) < 0) failed_ = true;
        at += part;
    }
}

void Cipher::Decrypt(uint8_t* p, size_t n) {
    if (kind_ == 1) {
        for (size_t i = 0; i < n; i++) p[i] = DecryptByte(key_, p[i]);
        return;
    }
    if (kind_ != 2) return;
    Authenticate(p, n);   // the code covers the ciphertext, so it goes first
    while (n) {
        if (streamPos_ >= stream_.size()) Refill();
        size_t take = std::min(n, stream_.size() - streamPos_);
        const uint8_t* ks = stream_.data() + streamPos_;
        for (size_t i = 0; i < take; i++) p[i] ^= ks[i];
        streamPos_ += take;
        p += take;
        n -= take;
    }
}

bool Cipher::Finish(const uint8_t* mac) {
    if (kind_ != 2) return false;
    uint8_t full[20];
    bool ok = BCryptFinishHash(hash_, full, sizeof full, 0) >= 0 && memcmp(full, mac, kAesMac) == 0 && !failed_;
    Wipe(full, sizeof full);
    return ok;
}

}  // namespace zipcrypt
