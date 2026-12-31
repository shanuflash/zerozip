#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

struct ZipEntry {
    std::wstring name;      // as stored in the zip, '/' separated
    std::wstring path;      // absolute output path (\\?\ form), empty if it can't be extracted
    uint64_t offset = 0;    // local header
    uint64_t data = 0;      // compressed data, found from the local header
    uint64_t csize = 0;
    uint64_t size = 0;
    uint32_t crc = 0;
    uint32_t attrs = 0;     // external attributes
    uint16_t method = 0;
    uint16_t flags = 0;
    uint16_t dosTime = 0;
    uint16_t dosDate = 0;
    uint16_t madeBy = 0;
    bool isDir = false;
    bool shadowed = false;  // an entry with the same name comes later in the zip, and wins
    bool crcKnown = true;   // a RAR can keep a BLAKE2 hash instead, which isn't checked here; WinZip's AE-2 has no CRC
    uint8_t crypt = 0;      // zip: 0 not encrypted, 1 ZipCrypto (traditional PKWARE), 2 WinZip AES
    uint8_t aesBits = 0;    // AES strength as stored: 1, 2, 3 for 128, 192, 256 bits
    uint32_t vol = 0;       // RAR: the volume the file starts in
};

struct ZipIndex {
    std::vector<ZipEntry> entries;   // sorted by offset, ascending
    std::vector<uint8_t> tail;       // central directory through end of file, for the sidecar
    uint64_t tailOffset = 0;         // where `tail` starts in the original zip
    std::wstring dest;               // from the sidecar: where the stopped run was extracting to
};

struct Problem {
    std::wstring name;
    std::wstring reason;
};

struct Analysis {
    std::wstring zip, dest;       // `zip` is the first part of a split zip
    std::wstring name;            // what to call it: "Game.zip" for Game.zip.001 or Game.z01
    size_t parts = 1;             // a split zip's parts or a RAR's volumes, including any already used up
    bool rar = false;
    bool solid = false;           // a solid RAR: once its first volumes are gone, it can't be resumed
    bool solidRisk = false;       // ... and it will have to delete some before it's done
    uint64_t zipBytes = 0;        // current size on disk
    uint64_t unpacked = 0;        // total of all files
    uint64_t toWrite = 0;         // bytes that still have to be written
    uint64_t freeBytes = 0;       // free on the destination drive now
    uint64_t normalNeed = 0;      // free space a normal extractor would need
    int64_t minFree = 0;          // lowest free space during a ZeroZip run
    int64_t endFree = 0;          // free space when done
    uint64_t margin = 0;
    size_t files = 0, dirs = 0, present = 0;
    bool sameVolume = false;
    bool sparse = false;          // the drive can free parts of a file (NTFS, ReFS)
    bool resuming = false;        // a previous run on this zip was stopped
    bool singleRoot = false;      // everything sits under one top-level folder
    std::wstring volume;          // e.g. "C:"
    std::vector<std::pair<double, int64_t>> curve;   // progress 0..1 -> free bytes
    std::vector<Problem> problems;                  // first few entries that block the run
    size_t problemCount = 0;
    // Files too big for the free space. Their zip data is freed while they are
    // extracted, so a damaged one can't be recovered from the zip afterwards.
    size_t punchFiles = 0;
    std::vector<std::wstring> punchNames;
    std::wstring lost;            // a file earlier runs lost partway through; it is skipped
    size_t lostCount = 0;         // how many there are
    // Files already in the folder that the run will write over: `replaced` certainly (another size, or
    // no CRC to check by), `sameSize` only if they differ once checked. With keepOld they are renamed instead.
    size_t replaced = 0, sameSize = 0;
    std::vector<std::wstring> replaceNames;   // the first few of `replaced`
    bool encrypted = false;       // a password is needed: some files are encrypted, or a RAR's names are
    bool namesHidden = false;     // a RAR whose file names are encrypted: Analyze fails, and only this tells it from a real error
    bool passwordOk = false;      // the password given was checked and works
    bool badPassword = false;     // a password was given and it's wrong
};

struct Progress {
    size_t done = 0, total = 0;
    uint64_t bytesDone = 0, bytesTotal = 0;   // uncompressed bytes handled, written or checked
    uint64_t zipBytes = 0;                    // zip data still on disk
    uint64_t freeBytes = 0;
    std::wstring current;
    bool verifying = false;
    bool punching = false;
    bool unstoppable = false;                 // a solid RAR's first volume is gone: stopping now loses the rest
};

enum class FileResult { Written, Verified, Lost };

// Words the engine's errors share with the window, which picks a title or a layout by matching them.
inline constexpr wchar_t kCheckFailedWhy[] = L"it failed its check, so the zip may be damaged";
inline constexpr wchar_t kNothingRemoved[] = L"Nothing was removed for this file.";
inline constexpr wchar_t kEmptyZipKept[] = L"Every file was extracted, but the empty zip couldn't be deleted";

std::wstring SidecarPath(const std::wstring& zip);
std::wstring LostMarkerPath(const std::wstring& zip);
std::wstring ArchiveName(const std::wstring& path);
// Whether a stopped run of this archive can be picked up again, going by which files exist.
bool HasResumeData(const std::wstring& archive);

// An empty dest picks one: where a stopped run was going, else next to the zip
// if it has a single top folder, else a folder named after the zip.
//
// Encrypted files with no password still give a full plan, with `encrypted` set. With a
// password, `passwordOk` or `badPassword` says whether it works. A RAR whose file names
// are encrypted can't be listed without it: that returns false with `encrypted` and `namesHidden`
// set (and `badPassword` if one was given), and `name` filled in. Any other false is a real error.
//
// `keepOld` plans for Run keeping the folder's own files (see Run), so their space isn't counted on.
bool Analyze(const std::wstring& zip, const std::wstring& dest, Analysis& a, std::wstring& err,
             const std::wstring& password = L"", bool keepOld = false);

class Extractor {
public:
    using ProgressFn = std::function<void(const Progress&)>;
    using LogFn = std::function<void(const std::wstring& name, uint64_t size, FileResult result)>;

    Extractor();
    ~Extractor();
    Extractor(const Extractor&) = delete;
    Extractor& operator=(const Extractor&) = delete;

    // Clears a previous stop or pause. Call it before handing Run to another thread.
    void Reset();

    // Runs on the calling thread until finished, stopped or failed. Returns true
    // when the whole zip was extracted and removed; false with an empty `err`
    // means it was stopped. An encrypted archive with no password, or a wrong one, fails
    // before anything is removed. The password is only held for the call, never saved.
    // A file in the folder that doesn't match the archive's is replaced, or with `keepOld` renamed
    // next to itself ("config (old).ini") once the new one is ready. It is not saved for a resume.
    bool Run(const std::wstring& zip, const std::wstring& dest, ProgressFn onProgress, LogFn onFile,
             std::wstring& err, const std::wstring& password = L"", bool keepOld = false);

    void Pause(bool on);
    // A file being extracted in hole-punch mode can't be stopped halfway, so a
    // stop then takes effect once that file is finished.
    void Stop();
    bool Stopped() const { return stop_; }
    bool WaitIfPaused();

private:
    std::atomic<bool> stop_{false};
    std::atomic<bool> paused_{false};
    HANDLE resume_;
};
