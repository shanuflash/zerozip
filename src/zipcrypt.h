// Decryption for the two kinds of password a zip can have: traditional PKWARE
// encryption ("ZipCrypto") and WinZip's AES. The AES parts use Windows CNG.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace zipcrypt {

constexpr size_t kZipCryptoHeader = 12;   // random bytes at the start of a ZipCrypto entry's data
constexpr size_t kAesMac = 10;            // the authentication code at the end of an AES entry's data

// Salt length for WinZip's AES strength 1, 2, 3 (128, 192, 256 bits); 0 for anything else.
size_t AesSaltLen(int strength);
// What an AES entry stores before its data: the salt and a 2-byte password verifier.
inline size_t AesHeaderLen(int strength) { return AesSaltLen(strength) + 2; }

// A password as bytes. Zip never said which encoding to use, so it is tried as UTF-8,
// then the ANSI code page, then the OEM one; the one that works is remembered.
// The bytes are wiped when this goes away.
class Password {
public:
    explicit Password(const std::wstring& pw);
    ~Password();
    Password(const Password&) = delete;
    Password& operator=(const Password&) = delete;

    bool Empty() const { return forms_.empty(); }
    size_t Forms() const { return forms_.size(); }
    const std::vector<uint8_t>& Form(size_t i) const { return forms_[i]; }
    size_t Preferred() const { return pref_; }
    void Prefer(size_t i) { pref_ = i; }

private:
    std::vector<std::vector<uint8_t>> forms_;
    size_t pref_ = 0;
};

enum class Open { Ok, Wrong, Failed };

// Decrypts one entry's data, in place, from its first byte on.
class Cipher {
public:
    Cipher() = default;
    ~Cipher();
    Cipher(const Cipher&) = delete;
    Cipher& operator=(const Cipher&) = delete;

    // `header` is the entry's 12 bytes of encryption header; `check` is the byte its last byte
    // must decrypt to. Wrong when no form of the password gets that.
    Open OpenZipCrypto(Password& pw, const uint8_t* header, uint8_t check);
    // `header` is AesHeaderLen(strength) bytes: the salt, then the 2-byte verifier.
    Open OpenAes(Password& pw, int strength, const uint8_t* header);

    // Decrypts `n` bytes of the entry's data. For AES `p` is the ciphertext, which is also fed to
    // the authentication code, so it must be called on every byte of the data, in order.
    void Decrypt(uint8_t* p, size_t n);
    // AES: feeds `n` bytes of ciphertext to the authentication code only, without decrypting, so a
    // read-only pass can check an entry before anything is changed. Then call Finish().
    void Authenticate(const uint8_t* p, size_t n);
    // AES: whether the authentication code (kAesMac bytes) matches everything fed to it, and
    // every CNG call along the way worked.
    bool Finish(const uint8_t* mac);

private:
    void Reset();
    Open TryAes(const std::vector<uint8_t>& pw, int strength, const uint8_t* header);
    void Refill();

    int kind_ = 0;                    // 1 ZipCrypto, 2 AES
    uint32_t key_[3] = {};
    void* aesKey_ = nullptr;          // BCRYPT_KEY_HANDLE
    void* hash_ = nullptr;            // BCRYPT_HASH_HANDLE, the HMAC-SHA1 of the ciphertext
    std::vector<uint8_t> aesObj_, hashObj_;
    std::vector<uint8_t> stream_;     // keystream not used yet
    size_t streamPos_ = 0;
    uint64_t counter_ = 1;
    bool failed_ = false;             // a CNG call failed: the output can't be trusted
};

}  // namespace zipcrypt
