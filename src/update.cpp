// ZeroZip's self-updater; see update.h.
//
// A second or two after launch (every launch), then once a day while ZeroZip stays open, one worker
// thread makes a single HTTPS GET to api.github.com for the latest release. If it is newer than this build, the thread downloads
// ZeroZip-<ver>-setup.exe and its .sig, and only keeps them if all of these hold:
//   1. the setup's SHA-256 is the digest GitHub lists for that asset;
//   2. the .sig is a valid ECDSA P-256 signature of that SHA-256 under the public key built in below;
//   3. the setup's version resource is the release's version.
// A failure deletes both files and nothing is installed. The signature is the real guard (a swapped
// asset would carry its own digest); the digest catches a damaged download early.
// Right before the setup is started, the file is hashed and its signature checked again.
//
// What this does and does not protect: the updates folder is the user's own, so anything running as the
// user could also replace ZeroZip itself. The checks above stop a download that is not ours from being
// started, and the file is held open (readers only) from the re-check until the process has been
// created, so it can't be modified, replaced or renamed in between. The setup is started with the
// normal "open" verb, as the user: Inno Setup elevates itself and keeps an unelevated copy of itself
// for relaunching ZeroZip as the user. A folder or file in the updates path that is a reparse point
// (junction, symlink) is treated as "no update" and never followed, and RedirectionGuard is on (main.cpp).
// When the process itself is elevated the updater does nothing at all.
#include "update.h"

#include <bcrypt.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wincrypt.h>
#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <thread>
#include <vector>

#include "resource.h"

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "version.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "ole32.lib")

#define ZZ_WIDEN2(x) L##x
#define ZZ_WIDEN(x) ZZ_WIDEN2(x)

namespace upd {
namespace {

constexpr wchar_t kUpdateMutex[] = L"Local\\ZeroZip.Update.{25DF0DBC-E33E-4208-B769-5F26377CC0CC}";
constexpr wchar_t kBusyMessage[] = L"ZeroZip.Busy.{25DF0DBC-E33E-4208-B769-5F26377CC0CC}";

// The release signing key (ECDSA P-256), a BCRYPT_ECCPUBLIC_BLOB. Made by tools/sign-release.ps1 -NewKey.
const BYTE kPublicKey[72] = {
    0x45, 0x43, 0x53, 0x31, 0x20, 0x00, 0x00, 0x00, 0x53, 0xe6, 0x79, 0x1e,
    0xe6, 0x2a, 0x48, 0xef, 0x94, 0x06, 0x0d, 0x3a, 0x09, 0xae, 0x32, 0xbd,
    0xd4, 0x93, 0xaa, 0x85, 0x47, 0x24, 0xa7, 0x51, 0x9d, 0xd0, 0xd4, 0xf1,
    0x7c, 0xe1, 0xf1, 0xea, 0xa0, 0x9a, 0xea, 0xda, 0x91, 0xb3, 0x9c, 0x33,
    0xe4, 0x01, 0x1c, 0xbb, 0x28, 0x9b, 0x8e, 0xf6, 0x10, 0x43, 0xa0, 0xed,
    0x51, 0xde, 0xac, 0xd9, 0x4d, 0x34, 0x58, 0x82, 0x2f, 0x0d, 0x9f, 0x98,
};

constexpr wchar_t kRegKey[] = L"Software\\ZeroZip";
constexpr DWORD kFirstMs = 1500;                 // first check this long after launch
constexpr DWORD kDaySecs = 24 * 3600;            // then one a day while open
constexpr DWORD kRetryMs = 6 * 3600 * 1000;      // after a network failure
constexpr DWORD kBusyMs = 5 * 60 * 1000;         // after backing off for an extraction
constexpr ULONGLONG kMaxSetup = 64ull * 1024 * 1024;

// ---- state ------------------------------------------------------------------------------------

HWND g_hwnd;
bool g_on = true;
bool g_checking = false, g_scanning = false, g_installing = false;
bool g_ready = false;
std::wstring g_readyVer, g_readySetup, g_readySig;
std::string g_readySha;                     // the setup's SHA-256 (hex) when it was verified
std::atomic<bool> g_onA{true}, g_extracting{false};
bool g_busyNote = false;                    // the last Update click found another ZeroZip window busy
enum class Last { None, UpToDate, Failed };
Last g_last = Last::None;                   // how the last finished check went, for the caption
// What the worker is doing, for the caption (it only writes these; the UI thread reads them).
enum Phase : int { kChecking, kDownloading, kVerifying };
std::atomic<int> g_phase{kChecking}, g_pct{-1};   // g_pct: download percent, -1 if unknown
std::atomic<int> g_dlV[3];                        // the version being downloaded
const wchar_t* g_windowClass = L"ZeroZipWindow";   // (a test switch: the harness points it elsewhere)
int g_elevatedOverride = -1;                // (a test switch: 0 or 1 instead of asking the token)

// Is this process elevated? If the token can't be read, it is taken to be: the updater then does nothing.
bool Elevated() {
    if (g_elevatedOverride >= 0) return g_elevatedOverride != 0;
    static const bool elevated = [] {
        HANDLE t = nullptr;
        bool e = true;
        if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) {
            TOKEN_ELEVATION te{};
            DWORD n = 0;
            if (GetTokenInformation(t, TokenElevation, &te, sizeof te, &n)) e = te.TokenIsElevated != 0;
            CloseHandle(t);
        }
        return e;
    }();
    return elevated;
}

bool Abort() { return g_extracting.load() || !g_onA.load(); }

// Worker thread: tells the window the state changed. A new phase always goes through; a new
// percentage at most about ten times a second.
void Progress(int phase, int pct) {
    static std::atomic<ULONGLONG> lastPost{0};
    const bool newPhase = g_phase.exchange(phase) != phase;
    const bool newPct = g_pct.exchange(pct) != pct;
    const ULONGLONG now = GetTickCount64();
    if (!g_hwnd || !(newPhase || (newPct && now - lastPost.load() >= 100))) return;
    lastPost = now;
    PostMessageW(g_hwnd, kMsgProgress, 0, 0);
}

// ---- small helpers ----------------------------------------------------------------------------

void Log(const wchar_t* fmt, ...) {
    wchar_t line[600];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(line, _TRUNCATE, fmt, ap);
    va_end(ap);
    OutputDebugStringW((std::wstring(L"zerozip update: ") + line + L"\n").c_str());
    wchar_t path[MAX_PATH];
    if (Elevated() || !GetEnvironmentVariableW(L"ZEROZIP_UPDATE_LOG", path, MAX_PATH)) return;   // a test switch
    FILE* f = nullptr;
    if (_wfopen_s(&f, path, L"ab") != 0 || !f) return;
    char u8[1800];
    int n = WideCharToMultiByte(CP_UTF8, 0, line, -1, u8, sizeof u8 - 2, nullptr, nullptr);
    if (n > 0) {
        u8[n - 1] = '\n';
        fwrite(u8, 1, size_t(n), f);
    }
    fclose(f);
}

std::wstring Env(const wchar_t* name) {
    wchar_t v[2048];
    DWORD n = GetEnvironmentVariableW(name, v, ARRAYSIZE(v));
    return n && n < ARRAYSIZE(v) ? std::wstring(v, n) : std::wstring();
}

// The test switches (ZEROZIP_UPDATE_*) count only when not elevated.
std::wstring TestEnv(const wchar_t* name) { return Elevated() ? std::wstring() : Env(name); }

DWORD RegDword(const wchar_t* name, DWORD def) {
    DWORD v = 0, size = sizeof v;
    return RegGetValueW(HKEY_CURRENT_USER, kRegKey, name, RRF_RT_REG_DWORD, nullptr, &v, &size) == ERROR_SUCCESS ? v : def;
}

void RegSetDword(const wchar_t* name, DWORD v) {
    RegSetKeyValueW(HKEY_CURRENT_USER, kRegKey, name, REG_DWORD, &v, sizeof v);
}

std::wstring Widen(const std::string& s) {
    std::wstring w;
    for (unsigned char c : s) w += c < 0x80 ? wchar_t(c) : L'?';
    return w;
}

// Is `dir` (an updates folder) and its parent, %LOCALAPPDATA%\ZeroZip, a real folder and not a reparse point?
bool PlainFolders(const std::wstring& dir) {
    const size_t cut = dir.rfind(L'\\');
    if (cut == std::wstring::npos) return false;
    for (const std::wstring& p : {dir, dir.substr(0, cut)}) {
        const DWORD a = GetFileAttributesW(p.c_str());
        if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY) || (a & FILE_ATTRIBUTE_REPARSE_POINT)) {
            Log(L"%s is missing or a reparse point: no update", p.c_str());
            return false;
        }
    }
    return true;
}

// Opens a file without following a reparse point at its name, and refuses one.
HANDLE OpenPlain(const std::wstring& path, DWORD access, DWORD share, DWORD disposition) {
    HANDLE h = CreateFileW(path.c_str(), access, share, nullptr, disposition, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return h;
    BY_HANDLE_FILE_INFORMATION bi{};
    if (!GetFileInformationByHandle(h, &bi) || (bi.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))) {
        CloseHandle(h);
        Log(L"%s is a reparse point or a folder: refused", path.c_str());
        SetLastError(ERROR_REPARSE_POINT_ENCOUNTERED);
        return INVALID_HANDLE_VALUE;
    }
    return h;
}

// True if nothing is at `p` or it is a plain file (so a move onto it replaces a file, not a link's target).
bool IsPlainOrMissing(const std::wstring& p) {
    const DWORD a = GetFileAttributesW(p.c_str());
    return a == INVALID_FILE_ATTRIBUTES || !(a & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY));
}

// Deletes a file in the updates folder. Nothing that is a reparse point or a folder is touched, and
// nothing at all if the folders above it are reparse points or the process is elevated.
void RemoveFile(const std::wstring& p) {
    if (Elevated()) return;
    const size_t cut = p.rfind(L'\\');
    if (cut == std::wstring::npos || !PlainFolders(p.substr(0, cut))) return;
    const DWORD a = GetFileAttributesW(p.c_str());
    if (a == INVALID_FILE_ATTRIBUTES) return;
    if (a & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) {
        Log(L"not removing %s: a reparse point or a folder", p.c_str());
        return;
    }
    SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL);
    DeleteFileW(p.c_str());
}

// %LOCALAPPDATA%\ZeroZip\Updates, made if need be. Empty if that fails, or if either folder is a
// reparse point (which is never followed), or if this process is elevated.
std::wstring UpdatesDir() {
    if (Elevated()) return {};
    std::wstring base = Env(L"LOCALAPPDATA");
    if (base.empty()) {
        PWSTR p = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &p))) base = p;
        CoTaskMemFree(p);
    }
    if (base.empty()) return {};
    const std::wstring zz = base + L"\\ZeroZip", dir = zz + L"\\Updates";
    for (const std::wstring& p : {zz, dir}) {
        if (GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES && !CreateDirectoryW(p.c_str(), nullptr) &&
            GetLastError() != ERROR_ALREADY_EXISTS)
            return {};
    }
    return PlainFolders(dir) ? dir : std::wstring();
}

// One update at a time across all ZeroZip windows. Held on the thread that took it.
struct UpdateLock {
    HANDLE h;
    bool held = false;
    UpdateLock() : h(CreateMutexW(nullptr, FALSE, kUpdateMutex)) {
        if (h) {
            const DWORD w = WaitForSingleObject(h, 0);
            held = w == WAIT_OBJECT_0 || w == WAIT_ABANDONED;
        }
        if (!held) Log(L"another ZeroZip window is updating: skipped");
    }
    ~UpdateLock() {
        if (h && held) ReleaseMutex(h);
        if (h) CloseHandle(h);
    }
    UpdateLock(const UpdateLock&) = delete;
    UpdateLock& operator=(const UpdateLock&) = delete;
};

// ---- versions and JSON --------------------------------------------------------------------------

// "1.2.3" or "1.2.3.4" (a leading v is fine) -> {1,2,3}; whatever follows the third number is ignored.
bool ParseVersion(const wchar_t* s, int v[3]) {
    if (*s == L'v' || *s == L'V') s++;
    for (int i = 0; i < 3; i++) {
        if (*s < L'0' || *s > L'9') return false;
        long n = 0;
        while (*s >= L'0' && *s <= L'9') {
            if ((n = n * 10 + (*s++ - L'0')) > 100000) return false;
        }
        v[i] = int(n);
        if (i < 2) {
            if (*s != L'.') return false;
            s++;
        }
    }
    return true;
}

bool IsNewer(const int rel[3]) {
    int cur[3];
    if (!ParseVersion(ZZ_WIDEN(ZEROZIP_VERSION_STR), cur)) return false;
    return std::lexicographical_compare(cur, cur + 3, rel, rel + 3);
}

// Where the value of "key" starts in a JSON object, looking only at the object's own keys (not at
// anything nested in it), or npos. A plain scan: it only has to read what GitHub sends.
size_t JsonValue(const std::string& js, const char* key) {
    const size_t klen = strlen(key);
    int depth = 0;
    bool str = false;
    size_t from = 0;
    for (size_t i = 0; i < js.size(); i++) {
        const char c = js[i];
        if (str) {
            if (c == '\\') {
                i++;
            } else if (c == '"') {
                str = false;
                if (depth == 1 && i - from - 1 == klen && js.compare(from + 1, klen, key) == 0) {
                    size_t p = js.find_first_not_of(" \t\r\n", i + 1);
                    if (p != std::string::npos && js[p] == ':') return js.find_first_not_of(" \t\r\n", p + 1);
                }
            }
        } else if (c == '"') {
            str = true;
            from = i;
        } else if (c == '{' || c == '[') {
            depth++;
        } else if (c == '}' || c == ']') {
            depth--;
        }
    }
    return std::string::npos;
}

// A string value, with no escapes in it.
bool JsonString(const std::string& js, const char* key, std::string& out) {
    size_t p = JsonValue(js, key);
    if (p == std::string::npos || js[p] != '"') return false;
    const size_t e = js.find('"', p + 1);
    if (e == std::string::npos) return false;
    out = js.substr(p + 1, e - p - 1);
    return out.find('\\') == std::string::npos;
}

bool JsonNumber(const std::string& js, const char* key, ULONGLONG& out) {
    size_t p = JsonValue(js, key);
    if (p == std::string::npos || js[p] < '0' || js[p] > '9') return false;
    ULONGLONG n = 0;
    for (; p < js.size() && js[p] >= '0' && js[p] <= '9'; p++) {
        n = n * 10 + ULONGLONG(js[p] - '0');
        if (n > (1ull << 40)) return false;
    }
    out = n;
    return true;
}

// The object in the release's "assets" array whose "name" is exactly `name`.
bool FindAsset(const std::string& js, const std::string& name, std::string& obj) {
    size_t p = JsonValue(js, "assets");
    if (p == std::string::npos || js[p] != '[') return false;
    int depth = 0;
    size_t start = 0;
    bool str = false;
    for (size_t i = p + 1; i < js.size(); i++) {
        const char c = js[i];
        if (str) {
            if (c == '\\') i++;
            else if (c == '"') str = false;
        } else if (c == '"') {
            str = true;
        } else if (c == '{') {
            if (depth++ == 0) start = i;
        } else if (c == '}') {
            if (--depth == 0) {
                std::string o = js.substr(start, i - start + 1), n;
                if (JsonString(o, "name", n) && n == name) {
                    obj = o;
                    return true;
                }
            }
        } else if (c == ']' && depth == 0) {
            break;
        }
    }
    return false;
}

// "sha256:<64 hex>" -> the 64 hex digits, lower case. Anything else is refused.
bool ParseDigest(const std::string& d, std::string& hex) {
    if (d.size() != 71 || d.compare(0, 7, "sha256:") != 0) return false;
    hex.clear();
    for (size_t i = 7; i < d.size(); i++) {
        char c = d[i];
        if (c >= 'A' && c <= 'F') c = char(c - 'A' + 'a');
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
        hex += c;
    }
    return true;
}

// ---- hashing and signatures ----------------------------------------------------------------------

struct Sha256 {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE h = nullptr;
    bool ok;
    Sha256() {
        ok = BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0 &&
             BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) == 0;
    }
    ~Sha256() {
        if (h) BCryptDestroyHash(h);
        if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    }
    Sha256(const Sha256&) = delete;
    Sha256& operator=(const Sha256&) = delete;
    bool Update(const void* p, DWORD n) { return ok && BCryptHashData(h, PUCHAR(const_cast<void*>(p)), n, 0) == 0; }
    bool Finish(BYTE out[32]) { return ok && BCryptFinishHash(h, out, 32, 0) == 0; }
};

std::string Hex(const BYTE* d, size_t n) {
    static const char* const dig = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; i++) {
        s += dig[d[i] >> 4];
        s += dig[d[i] & 15];
    }
    return s;
}

// SHA-256 of an open file, from its start.
bool HashHandle(HANDLE f, BYTE out[32]) {
    LARGE_INTEGER zero{};
    if (!SetFilePointerEx(f, zero, nullptr, FILE_BEGIN)) return false;
    Sha256 sha;
    std::vector<BYTE> buf(64 * 1024);
    DWORD got;
    bool ok = sha.ok;
    BOOL read = TRUE;
    while (ok && (read = ReadFile(f, buf.data(), DWORD(buf.size()), &got, nullptr)) && got) ok = sha.Update(buf.data(), got);
    return ok && read && sha.Finish(out);
}

// A .sig file: one line of base64 holding the 64 signature bytes (r then s).
bool ReadSigFile(const std::wstring& path, BYTE sig[64]) {
    HANDLE f = OpenPlain(path, GENERIC_READ, FILE_SHARE_READ, OPEN_EXISTING);
    if (f == INVALID_HANDLE_VALUE) return false;
    char buf[257];
    DWORD got = 0;
    BOOL ok = ReadFile(f, buf, 256, &got, nullptr);
    CloseHandle(f);
    if (!ok || got == 0 || got > 255) return false;
    std::string s(buf, got);
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ')) s.pop_back();
    if (s.size() != 88) return false;   // 64 bytes in base64
    for (char c : s)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '+' || c == '/' || c == '=')) return false;
    DWORD n = 64;
    return CryptStringToBinaryA(s.c_str(), DWORD(s.size()), CRYPT_STRING_BASE64, sig, &n, nullptr, nullptr) && n == 64;
}

bool VerifySignature(const BYTE hash[32], const BYTE sig[64]) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_KEY_HANDLE key = nullptr;
    bool ok = BCryptOpenAlgorithmProvider(&alg, BCRYPT_ECDSA_P256_ALGORITHM, nullptr, 0) == 0 &&
              BCryptImportKeyPair(alg, nullptr, BCRYPT_ECCPUBLIC_BLOB, &key, PUCHAR(const_cast<BYTE*>(kPublicKey)), sizeof kPublicKey, 0) == 0 &&
              BCryptVerifySignature(key, nullptr, PUCHAR(const_cast<BYTE*>(hash)), 32, PUCHAR(const_cast<BYTE*>(sig)), 64, 0) == 0;
    if (key) BCryptDestroyKey(key);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

// Does the file's version resource say `want`? Either the numeric product version or its text counts.
bool VersionMatches(const std::wstring& path, const int want[3]) {
    DWORD dummy;
    const DWORD n = GetFileVersionInfoSizeW(path.c_str(), &dummy);
    if (!n) return false;
    std::vector<BYTE> buf(n);
    if (!GetFileVersionInfoW(path.c_str(), 0, n, buf.data())) return false;
    void* v = nullptr;
    UINT len = 0;
    if (VerQueryValueW(buf.data(), L"\\", &v, &len) && len >= sizeof(VS_FIXEDFILEINFO)) {
        auto* fi = static_cast<VS_FIXEDFILEINFO*>(v);
        if (int(HIWORD(fi->dwProductVersionMS)) == want[0] && int(LOWORD(fi->dwProductVersionMS)) == want[1] &&
            int(HIWORD(fi->dwProductVersionLS)) == want[2])
            return true;
    }
    if (VerQueryValueW(buf.data(), L"\\StringFileInfo\\040904B0\\ProductVersion", &v, &len) && len) {
        std::wstring s(static_cast<const wchar_t*>(v), wcsnlen(static_cast<const wchar_t*>(v), len));
        int got[3];
        if (ParseVersion(s.c_str(), got) && got[0] == want[0] && got[1] == want[1] && got[2] == want[2]) return true;
    }
    return false;
}

// Checks a setup that is open (and so can't change) against its .sig. On success `shaOut` is its SHA-256.
bool VerifyOpenSetup(HANDLE f, const std::wstring& sigPath, std::string* shaOut) {
    BYTE hash[32], sig[64];
    if (!HashHandle(f, hash)) {
        Log(L"can't read the setup to hash it");
        return false;
    }
    if (!ReadSigFile(sigPath, sig)) {
        Log(L"the signature file is missing or malformed");
        return false;
    }
    if (!VerifySignature(hash, sig)) {
        Log(L"signature does not match: refused");
        return false;
    }
    if (shaOut) *shaOut = Hex(hash, 32);
    return true;
}

// ---- network -------------------------------------------------------------------------------------

struct Endpoint {
    bool secure = true, loopback = false;
    std::wstring host, base;   // base: a path prefix for the test override
    INTERNET_PORT port = INTERNET_DEFAULT_HTTPS_PORT;
};

struct Endpoints {
    Endpoint api, download;
    std::wstring apiPath, downloadPrefix;   // the latest-release request, and where a tag's assets are
};

// GitHub, or the ZEROZIP_UPDATE_API override. A plain-http override is only taken for this PC.
bool GetEndpoints(Endpoints& e) {
    const std::wstring ov = TestEnv(L"ZEROZIP_UPDATE_API");
    if (ov.empty()) {
        e.api.host = L"api.github.com";
        e.download.host = L"github.com";
        e.apiPath = L"/repos/shanuflash/zerozip/releases/latest";
        e.downloadPrefix = L"/shanuflash/zerozip/releases/download/";
        return true;
    }
    URL_COMPONENTS uc{sizeof uc};
    wchar_t host[256], path[512];
    uc.lpszHostName = host;
    uc.dwHostNameLength = ARRAYSIZE(host);
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = ARRAYSIZE(path);
    if (!WinHttpCrackUrl(ov.c_str(), 0, 0, &uc)) {
        Log(L"ZEROZIP_UPDATE_API is not a URL");
        return false;
    }
    Endpoint ep;
    ep.host.assign(host, uc.dwHostNameLength);
    ep.port = uc.nPort;
    ep.base.assign(path, uc.dwUrlPathLength);
    while (!ep.base.empty() && ep.base.back() == L'/') ep.base.pop_back();
    ep.secure = uc.nScheme == INTERNET_SCHEME_HTTPS;
    ep.loopback = lstrcmpiW(ep.host.c_str(), L"127.0.0.1") == 0 || lstrcmpiW(ep.host.c_str(), L"localhost") == 0;
    if (!ep.secure && !(uc.nScheme == INTERNET_SCHEME_HTTP && ep.loopback)) {
        Log(L"ZEROZIP_UPDATE_API: plain http is only allowed for 127.0.0.1 and localhost");
        return false;
    }
    e.api = e.download = ep;
    e.apiPath = ep.base + L"/repos/shanuflash/zerozip/releases/latest";
    e.downloadPrefix = ep.base + L"/releases/download/";
    return true;
}

struct Handle {
    HINTERNET h;
    explicit Handle(HINTERNET x) : h(x) {}
    ~Handle() { if (h) WinHttpCloseHandle(h); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
};

// One GET. True only if it came back 200 with at most `maxBytes` (exactly `expect` if that is not
// 0) inside `totalMs`, every chunk was taken by `sink`, and nothing asked to stop.
bool HttpGet(const Endpoint& ep, const std::wstring& path, bool json, ULONGLONG maxBytes, ULONGLONG expect, DWORD totalMs,
             const std::function<bool(const BYTE*, DWORD)>& sink) {
    Handle ses(WinHttpOpen(L"ZeroZip-update-check", ep.loopback ? WINHTTP_ACCESS_TYPE_NO_PROXY : WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                           WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!ses.h) return false;
    WinHttpSetTimeouts(ses.h, 10000, 10000, 10000, 10000);   // resolve, connect, send, receive: 10 s each
    DWORD pol = ep.loopback ? WINHTTP_OPTION_REDIRECT_POLICY_NEVER : WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    WinHttpSetOption(ses.h, WINHTTP_OPTION_REDIRECT_POLICY, &pol, sizeof pol);
    Handle con(WinHttpConnect(ses.h, ep.host.c_str(), ep.port, 0));
    if (!con.h) return false;
    Handle req(WinHttpOpenRequest(con.h, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                  ep.secure ? WINHTTP_FLAG_SECURE : 0));
    if (!req.h) return false;
    const ULONGLONG deadline = GetTickCount64() + totalMs;
    DWORD status = 0, sz = sizeof status;
    if (!WinHttpSendRequest(req.h, json ? L"Accept: application/vnd.github+json" : WINHTTP_NO_ADDITIONAL_HEADERS, json ? DWORD(-1) : 0,
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(req.h, nullptr) ||
        !WinHttpQueryHeaders(req.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz,
                             WINHTTP_NO_HEADER_INDEX)) {
        Log(L"request failed (error %lu)", GetLastError());
        return false;
    }
    if (status != 200) {
        Log(L"status %lu", status);
        return false;
    }
    if (ep.secure) {   // a redirect must not have left HTTPS
        DWORD usz = 0;
        WinHttpQueryOption(req.h, WINHTTP_OPTION_URL, nullptr, &usz);
        std::vector<wchar_t> url(usz / sizeof(wchar_t) + 2, 0);
        if (usz) WinHttpQueryOption(req.h, WINHTTP_OPTION_URL, url.data(), &usz);
        if (wcsncmp(url.data(), L"https://", 8) != 0) {
            Log(L"download ended on a non-HTTPS URL, refused");
            return false;
        }
    }
    DWORD clen = 0;
    sz = sizeof clen;
    if (expect && WinHttpQueryHeaders(req.h, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                                      &clen, &sz, WINHTTP_NO_HEADER_INDEX) &&
        clen != expect) {
        Log(L"Content-Length %lu is not the expected %llu", clen, expect);
        return false;
    }
    std::vector<BYTE> buf(64 * 1024);
    ULONGLONG total = 0;
    DWORD got;
    BOOL read;
    while ((read = WinHttpReadData(req.h, buf.data(), DWORD(buf.size()), &got)) && got) {
        total += got;
        if (total > maxBytes || GetTickCount64() > deadline || Abort()) {
            Log(L"stopped: too big, too slow or no longer wanted");
            return false;
        }
        if (!sink(buf.data(), got)) return false;
    }
    if (!read) return false;
    if (expect && total != expect) {
        Log(L"got %llu bytes, expected %llu", total, expect);
        return false;
    }
    return true;
}

// ---- the worker --------------------------------------------------------------------------------

enum class Outcome { UpToDate, Ready, NetFail, Rejected, Aborted };

struct Result {
    bool scan = false;   // the start-up tidy-up, not a check
    Outcome outcome = Outcome::NetFail;
    std::wstring ver, setup, sig;
    std::string sha;
};

struct Release {
    int v[3]{};
    std::wstring ver;   // "2.1.0", without the tag's v
    std::wstring tag;
    std::string digest;
    ULONGLONG size = 0;
    bool complete = false;   // the setup and its signature are both listed, with a digest for the setup
};

// The release as GitHub describes it. False if the JSON is not what we expect.
bool ParseRelease(const std::string& body, Release& r) {
    std::string tag;
    if (!JsonString(body, "tag_name", tag) || tag.empty() || tag.size() > 24) return false;
    for (char c : tag)   // exactly v1.2.3: it becomes part of file names and a URL
        if (!((c >= '0' && c <= '9') || c == '.' || c == 'v')) return false;
    r.tag = Widen(tag);
    if (!ParseVersion(r.tag.c_str(), r.v)) return false;
    r.ver = std::to_wstring(r.v[0]) + L"." + std::to_wstring(r.v[1]) + L"." + std::to_wstring(r.v[2]);
    if (r.tag != L"v" + r.ver && r.tag != r.ver) return false;
    const std::string name = "ZeroZip-" + std::to_string(r.v[0]) + "." + std::to_string(r.v[1]) + "." + std::to_string(r.v[2]) + "-setup.exe";
    std::string asset, dg, sigAsset;
    ULONGLONG sigSize = 0;
    r.complete = FindAsset(body, name, asset) && JsonString(asset, "digest", dg) && ParseDigest(dg, r.digest) &&
                 JsonNumber(asset, "size", r.size) && r.size > 0 && r.size <= kMaxSetup &&
                 FindAsset(body, name + ".sig", sigAsset) && JsonNumber(sigAsset, "size", sigSize) && sigSize > 0 && sigSize <= 256;
    return true;
}

// Downloads and verifies the release into the updates folder. All or nothing.
Outcome Fetch(const Endpoints& e, const Release& r, Result& out) {
    if (Elevated()) return Outcome::Aborted;
    UpdateLock lock;
    if (!lock.held) return Outcome::Aborted;
    const std::wstring dir = UpdatesDir();
    if (dir.empty()) return Outcome::Rejected;
    const std::wstring name = L"ZeroZip-" + r.ver + L"-setup.exe";
    const std::wstring setup = dir + L"\\" + name, sigFile = setup + L".sig", part = setup + L".part";
    const std::wstring urlBase = e.downloadPrefix + r.tag + L"/";
    RemoveFile(setup);
    RemoveFile(sigFile);
    RemoveFile(part);
    auto fail = [&](Outcome o) {
        RemoveFile(part);
        RemoveFile(setup);
        RemoveFile(sigFile);
        return o;
    };

    // CREATE_NEW: if anything is still there (RemoveFile leaves a reparse point alone), nothing is written.
    HANDLE f = OpenPlain(part, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, CREATE_NEW);
    if (f == INVALID_HANDLE_VALUE) return Outcome::Rejected;
    Log(L"downloading %s (%llu bytes)", name.c_str(), r.size);
    for (int i = 0; i < 3; i++) g_dlV[i] = r.v[i];
    Progress(kDownloading, 0);
    Sha256 sha;
    bool wrote = sha.ok;
    ULONGLONG done = 0;
    bool got = HttpGet(e.download, urlBase + name, false, r.size, r.size, 10 * 60 * 1000, [&](const BYTE* p, DWORD n) {
        DWORD wr;
        wrote = sha.Update(p, n) && WriteFile(f, p, n, &wr, nullptr) && wr == n;
        done += n;
        Progress(kDownloading, int(std::min<ULONGLONG>(100, done * 100 / r.size)));
        return wrote;
    });
    BYTE hash[32];
    if (!got || !wrote || !sha.Finish(hash)) {
        CloseHandle(f);
        return fail(Abort() ? Outcome::Aborted : Outcome::NetFail);
    }
    Progress(kVerifying, -1);
    // 1. the digest GitHub lists for the asset
    const std::string have = Hex(hash, 32);
    Log(L"sha256 expected=%s actual=%s", Widen(r.digest).c_str(), Widen(have).c_str());
    if (have != r.digest) {
        CloseHandle(f);
        Log(L"digest mismatch, discarding the download");
        return fail(Outcome::Rejected);
    }
    // 2. the signature
    std::string sigText;
    if (!HttpGet(e.download, urlBase + name + L".sig", false, 256, 0, 60 * 1000, [&](const BYTE* p, DWORD n) {
            sigText.append(reinterpret_cast<const char*>(p), n);
            return true;
        })) {
        CloseHandle(f);
        return fail(Abort() ? Outcome::Aborted : Outcome::NetFail);
    }
    HANDLE sf = OpenPlain(sigFile, GENERIC_WRITE, 0, CREATE_NEW);
    DWORD wr = 0;
    bool sigWritten = sf != INVALID_HANDLE_VALUE && WriteFile(sf, sigText.data(), DWORD(sigText.size()), &wr, nullptr) && wr == sigText.size();
    if (sf != INVALID_HANDLE_VALUE) CloseHandle(sf);
    BYTE sig[64];
    if (!sigWritten || !ReadSigFile(sigFile, sig) || !VerifySignature(hash, sig)) {
        CloseHandle(f);
        Log(L"the signature is missing or does not match, discarding the download");
        return fail(Outcome::Rejected);
    }
    // 3. the version inside the setup
    CloseHandle(f);
    if (!VersionMatches(part, r.v)) {
        Log(L"the setup's version resource is not %s, discarding the download", r.ver.c_str());
        return fail(Outcome::Rejected);
    }
    if (!IsPlainOrMissing(setup) || !MoveFileExW(part.c_str(), setup.c_str(), MOVEFILE_REPLACE_EXISTING)) return fail(Outcome::NetFail);
    out.ver = r.ver;
    out.setup = setup;
    out.sig = sigFile;
    out.sha = have;
    Log(L"%s is downloaded and verified", r.ver.c_str());
    return Outcome::Ready;
}

Outcome Check(Result& out) {
    Endpoints e;
    if (Elevated() || Abort() || !GetEndpoints(e)) return Outcome::Aborted;
    std::string body;
    if (!HttpGet(e.api, e.apiPath, true, 256 * 1024, 0, 20000, [&](const BYTE* p, DWORD n) {
            body.append(reinterpret_cast<const char*>(p), n);
            return true;
        }))
        return Abort() ? Outcome::Aborted : Outcome::NetFail;
    Release r;
    if (!ParseRelease(body, r)) {
        Log(L"the release information could not be read");
        return Outcome::Rejected;
    }
    if (!IsNewer(r.v)) {
        Log(L"up to date (latest %s)", r.ver.c_str());
        return Outcome::UpToDate;
    }
    if (!r.complete) {
        Log(L"%s has no setup, signature and digest to download", r.ver.c_str());
        return Outcome::Rejected;
    }
    return Fetch(e, r, out);
}

// At start-up: delete whatever is in the updates folder, except a complete, newer download that
// still verifies (its signature and version), which is kept as the ready update. Off: delete all.
void Tidy(bool keep, Result& out) {
    if (Elevated()) return;
    UpdateLock lock;
    if (!lock.held) return;
    const std::wstring dir = UpdatesDir();
    if (dir.empty()) return;
    std::vector<std::wstring> names;
    WIN32_FIND_DATAW fd;
    HANDLE find = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            // a reparse point (or a folder) is neither kept nor followed nor deleted
            if (!(fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) names.push_back(fd.cFileName);
        } while (FindNextFileW(find, &fd));
        FindClose(find);
    }
    std::wstring keepSetup, keepSig, keepVer;
    if (keep) {
        int best[3] = {-1, 0, 0};
        for (const std::wstring& n : names) {
            const wchar_t* pre = L"ZeroZip-";
            const wchar_t* post = L"-setup.exe";
            if (n.size() < 8 + 5 + 10 || n.compare(0, 8, pre) != 0 || n.compare(n.size() - 10, 10, post) != 0) continue;
            const std::wstring ver = n.substr(8, n.size() - 18);
            int v[3];
            if (!ParseVersion(ver.c_str(), v) || ver != std::to_wstring(v[0]) + L"." + std::to_wstring(v[1]) + L"." + std::to_wstring(v[2])) continue;
            if (!IsNewer(v) || std::find(names.begin(), names.end(), n + L".sig") == names.end()) continue;
            if (std::lexicographical_compare(best, best + 3, v, v + 3) || best[0] < 0) {
                std::copy(v, v + 3, best);
                keepSetup = dir + L"\\" + n;
                keepSig = keepSetup + L".sig";
                keepVer = ver;
            }
        }
        if (!keepSetup.empty()) {
            HANDLE f = OpenPlain(keepSetup, GENERIC_READ, FILE_SHARE_READ, OPEN_EXISTING);
            std::string sha;
            bool ok = f != INVALID_HANDLE_VALUE && VerifyOpenSetup(f, keepSig, &sha);
            if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
            if (ok && VersionMatches(keepSetup, best)) {
                out.outcome = Outcome::Ready;
                out.ver = keepVer;
                out.setup = keepSetup;
                out.sig = keepSig;
                out.sha = sha;
                Log(L"kept the verified download of %s from before", keepVer.c_str());
            } else {
                keepSetup.clear();
                keepSig.clear();
            }
        }
    }
    for (const std::wstring& n : names) {
        const std::wstring p = dir + L"\\" + n;
        if (p == keepSetup || p == keepSig) continue;
        Log(L"removing stale file %s", n.c_str());
        RemoveFile(p);
    }
}

void Post(Result* r) {
    if (!g_hwnd || !PostMessageW(g_hwnd, kMsgResult, 0, LPARAM(r))) delete r;
}

void StartWorker(bool scan) {
    if (Elevated()) return;
    if (scan) {
        g_scanning = true;
    } else {
        g_checking = true;
        g_phase = kChecking;
        g_pct = -1;
        InvalidateRect(g_hwnd, nullptr, FALSE);   // shows "checking for updates…"
    }
    const bool keep = g_on;
    std::thread([scan, keep] {
        auto* r = new Result;
        r->scan = scan;
        r->outcome = Outcome::UpToDate;
        try {
            if (scan) Tidy(keep, *r);
            else r->outcome = Check(*r);
        } catch (...) {
            r->outcome = Outcome::NetFail;
        }
        Post(r);
    }).detach();
}

// ---- scheduling and state (UI thread) ---------------------------------------------------------------

void Schedule(DWORD ms) {
    if (g_on && g_hwnd && !Elevated()) SetTimer(g_hwnd, kTimer, ms, nullptr);
}

void Forget() {   // no longer ready; the files go
    if (!g_readySetup.empty()) RemoveFile(g_readySetup);
    if (!g_readySig.empty()) RemoveFile(g_readySig);
    g_ready = false;
    g_readyVer.clear();
    g_readySetup.clear();
    g_readySig.clear();
    g_readySha.clear();
}

void ScheduleFirst() {
    const std::wstring ms = TestEnv(L"ZEROZIP_UPDATE_DELAY_MS");   // a test switch
    Schedule(ms.empty() ? kFirstMs : DWORD(_wtoi(ms.c_str())));   // every launch, no daily limit
}

// ---- installing ------------------------------------------------------------------------------------

enum Install : WPARAM { kLaunched, kOthersBusy, kRejected, kFailed };

UINT BusyMessageId() {
    static const UINT m = RegisterWindowMessageW(kBusyMessage);
    return m;
}

struct Others {
    std::vector<HWND> windows;
    bool busy = false;
};

BOOL CALLBACK EnumOthers(HWND h, LPARAM lp) {
    auto* o = reinterpret_cast<Others*>(lp);
    wchar_t cls[64];
    if (!GetClassNameW(h, cls, ARRAYSIZE(cls)) || wcscmp(cls, g_windowClass) != 0) return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid == GetCurrentProcessId()) return TRUE;
    DWORD_PTR res = 0;
    // No answer (hung, or a window we aren't allowed to message) counts as busy: it can't be closed either.
    if (!SendMessageTimeoutW(h, BusyMessageId(), 0, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK, 1500, &res) || res) o->busy = true;
    o->windows.push_back(h);
    return TRUE;
}

// The setup's path as the file system names it, taken from the open handle, without the \?\ prefix
// (CreateProcess takes the plain form). Empty on failure.
std::wstring FinalPath(HANDLE f) {
    DWORD n = GetFinalPathNameByHandleW(f, nullptr, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (!n) return {};
    std::wstring s(n, L'\0');
    n = GetFinalPathNameByHandleW(f, s.data(), DWORD(s.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (!n || n >= s.size()) return {};
    s.resize(n);
    if (s.compare(0, 8, L"\\\\?\\UNC\\") == 0) return L"\\\\" + s.substr(8);
    if (s.size() > 6 && s.compare(0, 4, L"\\\\?\\") == 0 && s[5] == L':') return s.substr(4);
    return s;
}

// Worker thread. Checks the download once more, asks other ZeroZip windows to close, and starts the
// setup as the user (the normal "open", not "runas": the setup elevates itself and keeps an unelevated
// copy to relaunch ZeroZip with). The file is held open (readers only) from the re-check until the
// process has been created, and the path started is the one the handle names.
WPARAM RunSetup(const std::wstring& setup, const std::wstring& sig, const std::string& sha, const std::wstring& ver) {
    if (Elevated()) return kFailed;
    UpdateLock lock;
    if (!lock.held) return kFailed;
    const size_t cut = setup.rfind(L'\\');
    if (cut == std::wstring::npos || !PlainFolders(setup.substr(0, cut))) return kRejected;   // no update

    HANDLE f = OpenPlain(setup, GENERIC_READ, FILE_SHARE_READ, OPEN_EXISTING);
    int v[3];
    if (f == INVALID_HANDLE_VALUE) {
        Log(L"the downloaded setup is gone");
        return kRejected;
    }
    BYTE h[32];
    const bool ok = HashHandle(f, h);
    if (!ok || Hex(h, 32) != sha) {
        Log(L"the setup changed since it was verified, refused");
        CloseHandle(f);
        return kRejected;
    }
    const std::wstring file = FinalPath(f);
    if (file.empty()) {
        Log(L"could not get the setup's path");
        CloseHandle(f);
        return kFailed;
    }
    if (!VerifyOpenSetup(f, sig, nullptr) || !ParseVersion(ver.c_str(), v) || !VersionMatches(file, v)) {
        CloseHandle(f);
        return kRejected;
    }

    // Another ZeroZip window would keep the silent setup waiting on ZeroZip's mutex, and then stop it.
    Others others;
    EnumWindows(EnumOthers, reinterpret_cast<LPARAM>(&others));
    if (others.busy) {
        Log(L"another ZeroZip window is busy: not starting the setup");
        CloseHandle(f);
        return kOthersBusy;
    }
    std::wstring dir = file.substr(0, file.rfind(L'\\'));
    std::wstring cmd = L"\"" + file + L"\" /VERYSILENT /SUPPRESSMSGBOXES /NORESTART /ZZRELAUNCH";
    STARTUPINFOW si{sizeof si};
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    const BOOL started = CreateProcessW(file.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, dir.c_str(), &si, &pi);
    const DWORD error = GetLastError();
    CloseHandle(f);
    if (started) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        // Now the other windows are asked to go (the setup waits for them, up to 30 s).
        for (HWND w : others.windows) PostMessageW(w, WM_CLOSE, 0, 0);
        return kLaunched;
    }
    Log(L"starting the setup %s in %s failed (error %lu)", file.c_str(), dir.c_str(), error);
    return kFailed;
}

}  // namespace

// ---- public ---------------------------------------------------------------------------------------

void Init(HWND hwnd) {
    g_hwnd = hwnd;
    g_on = g_onA = RegDword(L"CheckUpdates", 1) != 0;
    if (Elevated()) return;   // as admin the row shows, but nothing is checked, downloaded, deleted or started
    StartWorker(true);
    if (g_on) ScheduleFirst();
}

UINT BusyMessage() { return BusyMessageId(); }

void SetExtracting(bool extracting) { g_extracting = extracting; }

bool On() { return g_on; }
bool Checking() { return g_checking; }
bool Ready() { return g_on && g_ready; }
bool Installing() { return g_installing; }
std::wstring ReadyVersion() { return g_readyVer; }

bool Downloading() { return g_checking && g_phase == kDownloading && g_pct >= 0; }
int Percent() { return g_pct; }

std::wstring Caption() {
    const std::wstring cur = L"Version " ZZ_WIDEN(ZEROZIP_VERSION_STR);
    if (Elevated()) return cur;   // nothing is checked as administrator
    if (!g_on) return cur + L" · updates off";
    if (g_installing) return L"ZeroZip will close and reopen";
    if (g_busyNote) return L"Close other ZeroZip windows to update";
    if (g_ready) return g_readyVer + L" is ready";
    if (g_checking) {
        const std::wstring ver = std::to_wstring(g_dlV[0].load()) + L"." + std::to_wstring(g_dlV[1].load()) + L"." + std::to_wstring(g_dlV[2].load());
        if (g_phase == kDownloading)
            return L"Downloading " + ver + (g_pct >= 0 ? L" · " + std::to_wstring(g_pct.load()) + L"%" : L"");
        if (g_phase == kVerifying) return L"Checking " + ver + L"…";
        return cur + L" · checking for updates…";
    }
    if (g_last == Last::Failed) return cur + L" · couldn't check";
    if (g_last == Last::UpToDate) return cur + L" · up to date";
    return cur;   // not checked yet
}

void SetOn(bool on) {
    if (on == g_on || g_installing) return;
    g_on = g_onA = on;
    RegSetDword(L"CheckUpdates", on ? 1 : 0);
    if (on) {
        Schedule(1000);   // asked for just now
    } else {
        KillTimer(g_hwnd, kTimer);
        Forget();
        if (!g_checking && !g_scanning) StartWorker(true);   // clear out anything left over
    }
}

void OnTimer() {
    KillTimer(g_hwnd, kTimer);
    if (!g_on || g_ready) return;
    if (g_checking || g_scanning) return Schedule(500);
    if (g_extracting) return Schedule(kBusyMs);
    StartWorker(false);
}

void OnResult(LPARAM lp) {
    std::unique_ptr<Result> r(reinterpret_cast<Result*>(lp));
    if (r->scan) {
        g_scanning = false;
        if (r->outcome == Outcome::Ready && g_on && !g_ready) {
            g_ready = true;
            g_readyVer = r->ver;
            g_readySetup = r->setup;
            g_readySig = r->sig;
            g_readySha = r->sha;
        } else if (r->outcome == Outcome::Ready) {
            if (r->setup != g_readySetup) RemoveFile(r->setup), RemoveFile(r->sig);
        }
        InvalidateRect(g_hwnd, nullptr, FALSE);
        return;
    }
    g_checking = false;
    if (r->outcome == Outcome::Ready && (!g_on || g_ready)) {   // turned off meanwhile
        if (r->setup != g_readySetup) RemoveFile(r->setup), RemoveFile(r->sig);
        InvalidateRect(g_hwnd, nullptr, FALSE);
        return;
    }
    switch (r->outcome) {
        case Outcome::Ready:
            g_ready = true;
            g_readyVer = r->ver;
            g_readySetup = r->setup;
            g_readySig = r->sig;
            g_readySha = r->sha;
            break;
        case Outcome::UpToDate:
            g_last = Last::UpToDate;
            Schedule(kDaySecs * 1000);
            break;
        case Outcome::Rejected:
            g_last = Last::Failed;
            Schedule(kDaySecs * 1000);
            break;
        case Outcome::NetFail:
            g_last = Last::Failed;
            Schedule(kRetryMs);
            break;
        case Outcome::Aborted:
            Schedule(kBusyMs);
            break;
    }
    InvalidateRect(g_hwnd, nullptr, FALSE);
}

void OnProgress() { InvalidateRect(g_hwnd, nullptr, FALSE); }

void StartInstall() {
    if (!g_on || !g_ready || g_installing || g_extracting || Elevated()) return;
    g_installing = true;
    g_busyNote = false;
    std::wstring setup = g_readySetup, sig = g_readySig, ver = g_readyVer;
    std::string sha = g_readySha;
    std::thread([setup, sig, sha, ver] {
        const WPARAM outcome = RunSetup(setup, sig, sha, ver);
        if (!g_hwnd || !PostMessageW(g_hwnd, kMsgInstall, outcome, 0)) Log(L"could not report the install");
    }).detach();
    InvalidateRect(g_hwnd, nullptr, FALSE);
}

bool OnInstall(WPARAM outcome) {
    g_installing = false;
    InvalidateRect(g_hwnd, nullptr, FALSE);
    if (outcome == kLaunched) return true;
    if (outcome == kOthersBusy) g_busyNote = true;
    if (outcome == kRejected) {   // the download isn't what was verified: it goes, and nothing is installed
        Forget();
        Schedule(kDaySecs * 1000);
    }
    return false;   // other windows busy or the setup didn't start: the update stays ready
}

}  // namespace upd
