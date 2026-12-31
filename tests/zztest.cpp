// Command-line driver for the engine, used by tests/run_tests.py.
//   zztest plan ZIP [DEST] [--keep-old]
//   zztest run ZIP DEST [--stop-after N] [--stop-while-punching] [--keep-old]
//   zztest resumable PATH
// A password for an encrypted archive comes from the ZEROZIP_TEST_PASSWORD environment variable.
#include <cstdio>
#include <cstdlib>
#include <string>

#include "../src/engine.h"

static std::string U8(const std::wstring& w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), int(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

static std::wstring Password() {
    wchar_t v[256];
    DWORD n = GetEnvironmentVariableW(L"ZEROZIP_TEST_PASSWORD", v, 256);
    return n && n < 256 ? std::wstring(v, n) : std::wstring();
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 3) return 2;
    std::wstring mode = argv[1], zip = argv[2], dest = argc > 3 ? argv[3] : L"";
    if (dest == L"--keep-old") dest.clear();
    bool keepOld = false;
    for (int i = 3; i < argc; i++) keepOld = keepOld || std::wstring(argv[i]) == L"--keep-old";
    std::wstring err, password = Password();
    if (mode == L"resumable") {
        printf("%d\n", HasResumeData(zip));
        return 0;
    }
    if (mode == L"plan") {
        Analysis a;
        if (!Analyze(zip, dest, a, err, password, keepOld)) {
            printf("error: %s\nencrypted=%d passwordOk=%d badPassword=%d name=%s namesHidden=%d\n", U8(err).c_str(),
                   a.encrypted, a.passwordOk, a.badPassword, U8(a.name).c_str(), a.namesHidden);
            return 1;
        }
        printf("dest=%s\nfiles=%zu dirs=%zu present=%zu unpacked=%llu toWrite=%llu\n", U8(a.dest).c_str(), a.files,
               a.dirs, a.present, a.unpacked, a.toWrite);
        printf("free=%llu minFree=%lld endFree=%lld normalNeed=%llu sameVolume=%d resuming=%d singleRoot=%d\n",
               a.freeBytes, a.minFree, a.endFree, a.normalNeed, a.sameVolume, a.resuming, a.singleRoot);
        printf("problems=%zu punchFiles=%zu sparse=%d lost=%s\n", a.problemCount, a.punchFiles, a.sparse,
               U8(a.lost).c_str());
        printf("encrypted=%d passwordOk=%d badPassword=%d\n", a.encrypted, a.passwordOk, a.badPassword);
        printf("replaced=%zu same=%zu lostCount=%zu\n", a.replaced, a.sameSize, a.lostCount);
        for (auto& p : a.problems) printf("  %s: %s\n", U8(p.name).c_str(), U8(p.reason).c_str());
        return 0;
    }
    int stopAfter = -1;
    bool stopPunching = false;
    for (int i = 4; i < argc; i++) {
        std::wstring o = argv[i];
        if (o == L"--stop-after" && i + 1 < argc) stopAfter = _wtoi(argv[++i]);
        if (o == L"--stop-while-punching") stopPunching = true;
    }
    Extractor ex;
    int files = 0;
    bool ok = ex.Run(
        zip, dest,
        [&](const Progress& p) {
            if (stopPunching && p.punching && !ex.Stopped()) {
                printf("stop requested while punching %s\n", U8(p.current).c_str());
                ex.Stop();
            }
        },
        [&](const std::wstring& name, uint64_t, FileResult r) {
            const char* tag = r == FileResult::Verified ? "ok   " : r == FileResult::Lost ? "lost " : "wrote";
            printf("%s %s\n", tag, U8(name).c_str());
            if (++files == stopAfter) ex.Stop();
        },
        err, password, keepOld);
    if (ok) { printf("done\n"); return 0; }
    if (err.empty()) { printf("stopped\n"); return 3; }
    printf("error: %s\n", U8(err).c_str());
    return 1;
}
