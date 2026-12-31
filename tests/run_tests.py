"""End-to-end tests for the ZeroZip engine.

Needs the `zstandard` package. Run after `build.bat test`:
    python tests/run_tests.py
"""
import ctypes, hashlib, hmac, os, random, shutil, stat, struct, subprocess, tempfile, threading, warnings, zipfile, zlib

import zstandard

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ZZ = os.path.join(ROOT, "build", "zztest.exe")
WINRAR_DIR = os.path.join(os.environ.get("ProgramFiles", r"C:\Program Files"), "WinRAR")
RAR = os.path.join(WINRAR_DIR, "Rar.exe")   # makes the RAR test archives
WINRAR = os.path.join(WINRAR_DIR, "WinRAR.exe")   # makes the WinZip AES test archives; Rar.exe can't write zips


def dos_time(t=(2024, 5, 17, 13, 45, 30)):
    y, mo, d, h, mi, s = t
    return (h << 11) | (mi << 5) | (s // 2), ((y - 1980) << 9) | (mo << 5) | d


def write_zip(path, entries):
    """Minimal zip writer so tests can use Zstandard (method 93) and odd flags.
    entries: (name, data or None for a folder, method, flags[, overrides]) where
    overrides may replace the stored "crc" or "size" to make a broken entry."""
    tm, dt = dos_time()
    cd = b""
    with open(path, "wb") as f:
        for name, data, method, flags, *rest in entries:
            over = rest[0] if rest else {}
            raw = name.encode("utf-8")
            flags |= 0x800
            data = data or b""
            if method == 8:
                c = zlib.compressobj(6, zlib.DEFLATED, -15)
                comp = c.compress(data) + c.flush()
            elif method == 93:
                comp = zstandard.ZstdCompressor(level=3).compress(data)
            else:
                comp = data
            crc = over.get("crc", zlib.crc32(data))
            size = over.get("size", len(data))
            off = f.tell()
            f.write(struct.pack("<IHHHHHIIIHH", 0x04034B50, 20, flags, method, tm, dt, crc, len(comp), size, len(raw), 0))
            f.write(raw + comp)
            attrs = 0x10 if name.endswith("/") else 0x20
            cd += struct.pack("<IHHHHHHIIIHHHHHII", 0x02014B50, 20, 20, flags, method, tm, dt, crc, len(comp), size,
                              len(raw), 0, 0, 0, 0, attrs, off) + raw
        cdo = f.tell()
        f.write(cd)
        f.write(struct.pack("<IHHHHIIH", 0x06054B50, 0, 0, len(entries), len(entries), len(cd), cdo, 0))


def split_file(path, part):
    """Cuts a zip into Game.zip.001, .002, ... as 7-Zip's split does, and removes it."""
    data = open(path, "rb").read()
    os.remove(path)
    names = []
    for i in range(0, len(data), part):
        names.append("%s.%03d" % (path, len(names) + 1))
        open(names[-1], "wb").write(data[i:i + part])
    return names


def write_spanned(stem, entries, part):
    """A spanned zip as WinZip and WinRAR write one: stem.z01, .z02, ..., stem.zip, each
    offset counted from the start of the part ("disk") it falls in."""
    tm, dt = dos_time()
    body = bytearray(struct.pack("<I", 0x08074B50))   # spanning signature at the start of the first part
    recs = []
    for name, data, method, flags in entries:
        raw = name.encode("utf-8")
        data = data or b""
        if method == 8:
            c = zlib.compressobj(6, zlib.DEFLATED, -15)
            comp = c.compress(data) + c.flush()
        elif method == 93:
            comp = zstandard.ZstdCompressor(level=3).compress(data)
        else:
            comp = data
        crc = zlib.crc32(data)
        recs.append((raw, flags | 0x800, method, crc, len(comp), len(data), 0x10 if name.endswith("/") else 0x20, len(body)))
        body += struct.pack("<IHHHHHIIIHH", 0x04034B50, 20, flags | 0x800, method, tm, dt, crc, len(comp), len(data), len(raw), 0)
        body += raw + comp
    cd = b""
    for raw, flags, method, crc, cs, us, attrs, off in recs:
        cd += struct.pack("<IHHHHHHIIIHHHHHII", 0x02014B50, 20, 20, flags, method, tm, dt, crc, cs, us, len(raw), 0, 0,
                          off // part, 0, attrs, off % part) + raw
    cdo = len(body)
    body += cd
    disks = (len(body) + 22 + part - 1) // part
    body += struct.pack("<IHHHHIIH", 0x06054B50, disks - 1, cdo // part, len(recs), len(recs), len(cd), cdo % part, 0)
    names = ["%s.z%02d" % (stem, i + 1) for i in range(disks - 1)] + [stem + ".zip"]
    for i, n in enumerate(names):
        open(n, "wb").write(body[i * part:(i + 1) * part])
    return names


# ---- encrypted zips, written here so the engine isn't tested against its own idea of the format ----

def deflate(data):
    c = zlib.compressobj(6, zlib.DEFLATED, -15)
    return c.compress(data) + c.flush()


class ZipCryptoStream:
    """Traditional PKWARE encryption: three keys stepped by every plaintext byte."""
    def __init__(self, password):
        self.k = [305419896, 591751049, 878082192]
        for b in password:
            self.step(b)

    @staticmethod
    def crc(c, b):
        return zlib.crc32(bytes([b]), c ^ 0xFFFFFFFF) ^ 0xFFFFFFFF   # the plain table step, with no inversions

    def step(self, c):
        k = self.k
        k[0] = self.crc(k[0], c)
        k[1] = ((k[1] + (k[0] & 0xFF)) * 134775813 + 1) & 0xFFFFFFFF
        k[2] = self.crc(k[2], k[1] >> 24)

    def ks(self):
        t = (self.k[2] | 2) & 0xFFFF
        return ((t * (t ^ 1)) >> 8) & 0xFF

    def encrypt(self, data):
        out = bytearray()
        for p in data:
            out.append(p ^ self.ks())
            self.step(p)
        return bytes(out)

    def decrypt(self, data):
        out = bytearray()
        for c in data:
            p = c ^ self.ks()
            self.step(p)
            out.append(p)
        return bytes(out)


def lucky_header(password, wrong, check, rnd):
    """A 12-byte encryption header that decrypts to a last byte of `check` under `password` and also under
    `wrong`, so `wrong` passes the entry's check byte (1 in 256 would anyway). Returns the header and the
    stream for `password`, ready to encrypt the entry's data."""
    while True:
        right, other, head = ZipCryptoStream(password), ZipCryptoStream(wrong), bytearray()
        for _ in range(11):
            c = rnd.randrange(256)
            head.append(c)
            right.step(c ^ right.ks())
            other.step(c ^ other.ks())
        if right.ks() == other.ks():
            head.append(check ^ right.ks())
            right.step(check)
            return bytes(head), right


def write_zipcrypto_zip(path, entries, password, seed=1, wrong=None):
    """entries: (name, data or None for a folder, method 0 or 8, data_descriptor). With a data
    descriptor (flag bit 3) the check byte in the header is the high byte of the time, not the CRC.
    With `wrong` (a password, as bytes), every header is made so that `wrong` gets through its check byte too."""
    tm, dt = dos_time()
    rnd = random.Random(seed)
    cd = b""
    with open(path, "wb") as f:
        for name, data, method, desc in entries:
            raw = name.encode("utf-8")
            data = data or b""
            comp = deflate(data) if method == 8 else data
            crc = zlib.crc32(data)
            flags = 0x800
            if name.endswith("/"):
                crypt = comp
            else:
                flags |= 1 | (8 if desc else 0)
                check = (tm >> 8) & 0xFF if desc else crc >> 24
                if wrong is None:
                    crypt = ZipCryptoStream(password).encrypt(rnd.randbytes(11) + bytes([check]) + comp)
                else:
                    head, stream = lucky_header(password, wrong, check, rnd)
                    crypt = head + stream.encrypt(comp)
            off = f.tell()
            f.write(struct.pack("<IHHHHHIIIHH", 0x04034B50, 20, flags, method, tm, dt, 0 if desc else crc,
                                0 if desc else len(crypt), 0 if desc else len(data), len(raw), 0))
            f.write(raw + crypt)
            if desc:
                f.write(struct.pack("<IIII", 0x08074B50, crc, len(crypt), len(data)))
            attrs = 0x10 if name.endswith("/") else 0x20
            cd += struct.pack("<IHHHHHHIIIHHHHHII", 0x02014B50, 20, 20, flags, method, tm, dt, crc, len(crypt), len(data),
                              len(raw), 0, 0, 0, 0, attrs, off) + raw
        cdo = f.tell()
        f.write(cd)
        f.write(struct.pack("<IHHHHIIH", 0x06054B50, 0, 0, len(entries), len(entries), len(cd), cdo, 0))


def _aes_sbox():
    sbox, p, q = [0] * 256, 1, 1
    while True:
        p = (p ^ ((p << 1) & 0xFF) ^ (0x1B if p & 0x80 else 0)) & 0xFF
        q ^= (q << 1) & 0xFF
        q ^= (q << 2) & 0xFF
        q ^= (q << 4) & 0xFF
        q ^= 0x09 if q & 0x80 else 0
        rot = lambda v, n: ((v << n) | (v >> (8 - n))) & 0xFF
        sbox[p] = q ^ rot(q, 1) ^ rot(q, 2) ^ rot(q, 3) ^ rot(q, 4) ^ 0x63
        if p == 1:
            break
    sbox[0] = 0x63
    return sbox


SBOX = _aes_sbox()


def _xtime(a):
    return ((a << 1) ^ 0x1B) & 0xFF if a & 0x80 else a << 1


def aes_round_keys(key):
    nk = len(key) // 4
    w, rcon = [list(key[4 * i:4 * i + 4]) for i in range(nk)], 1
    for i in range(nk, 4 * (nk + 7)):
        t = list(w[i - 1])
        if i % nk == 0:
            t = [SBOX[b] for b in t[1:] + t[:1]]
            t[0] ^= rcon
            rcon = _xtime(rcon)
        elif nk > 6 and i % nk == 4:
            t = [SBOX[b] for b in t]
        w.append([a ^ b for a, b in zip(w[i - nk], t)])
    return [sum(w[4 * r:4 * r + 4], []) for r in range(nk + 7)]


def aes_encrypt_block(rks, block):
    s = [b ^ k for b, k in zip(block, rks[0])]
    for r in range(1, len(rks)):
        s = [SBOX[b] for b in s]
        s = [s[4 * ((c + row) % 4) + row] for c in range(4) for row in range(4)]   # shift rows
        if r < len(rks) - 1:   # mix columns
            m = []
            for c in range(4):
                a = s[4 * c:4 * c + 4]
                m += [_xtime(a[i]) ^ _xtime(a[(i + 1) % 4]) ^ a[(i + 1) % 4] ^ a[(i + 2) % 4] ^ a[(i + 3) % 4] for i in range(4)]
            s = m
        s = [a ^ b for a, b in zip(s, rks[r])]
    return bytes(s)


# FIPS-197's example, so the AES above is known to be right before anything is built with it.
for _n, _want in ((16, "69c4e0d86a7b0430d8cdb78070b4c55a"), (24, "dda97ca4864cdfe06eaf70a0ec0d7191"),
                  (32, "8ea2b7ca516745bfeafc49904b496089")):
    assert aes_encrypt_block(aes_round_keys(bytes(range(_n))), bytes.fromhex("00112233445566778899aabbccddeeff")).hex() == _want


def aes_ctr(key, data):
    """WinZip's counter mode: the keystream block is AES of a 16-byte little-endian counter from 1."""
    rks, out = aes_round_keys(key), bytearray()
    for i in range(0, len(data), 16):
        ks = aes_encrypt_block(rks, (i // 16 + 1).to_bytes(16, "little"))
        out += bytes(a ^ b for a, b in zip(data[i:i + 16], ks))
    return bytes(out)


def write_aes_zip(path, entries, password, tamper=None):
    """WinZip AES. entries: (name, data or None for a folder, method 0 or 8, version 1 or 2, strength 1/2/3).
    AE-1 stores the CRC, AE-2 stores 0. `tamper` names an entry to flip one bit of the ciphertext of."""
    tm, dt = dos_time()
    cd = b""
    with open(path, "wb") as f:
        for name, data, method, ver, strength in entries:
            raw = name.encode("utf-8")
            data = data or b""
            comp = deflate(data) if method == 8 else data
            if name.endswith("/"):
                payload, real, extra, crc, flags = comp, method, b"", 0, 0x800
            else:
                klen = {1: 16, 2: 24, 3: 32}[strength]
                salt = bytes((i * 37 + strength) & 0xFF for i in range(klen // 2))
                dk = hashlib.pbkdf2_hmac("sha1", password, salt, 1000, 2 * klen + 2)
                ct = aes_ctr(dk[:klen], comp)
                mac = hmac.new(dk[klen:2 * klen], ct, "sha1").digest()[:10]
                if name == tamper:
                    ct = bytes([ct[0] ^ 1]) + ct[1:]
                payload = salt + dk[2 * klen:] + ct + mac
                extra = struct.pack("<HHHHBH", 0x9901, 7, ver, 0x4541, strength, method)
                crc = zlib.crc32(data) if ver == 1 else 0
                real, flags = 99, 0x801
            off = f.tell()
            f.write(struct.pack("<IHHHHHIIIHH", 0x04034B50, 51, flags, real, tm, dt, crc, len(payload), len(data), len(raw),
                                len(extra)))
            f.write(raw + extra + payload)
            attrs = 0x10 if name.endswith("/") else 0x20
            cd += struct.pack("<IHHHHHHIIIHHHHHII", 0x02014B50, 51, 51, flags, real, tm, dt, crc, len(payload), len(data),
                              len(raw), len(extra), 0, 0, 0, attrs, off) + raw + extra
        cdo = f.tell()
        f.write(cd)
        f.write(struct.pack("<IHHHHIIH", 0x06054B50, 0, 0, len(entries), len(entries), len(cd), cdo, 0))


def blob(n, seed):
    r = random.Random(seed)
    words = [bytes(r.randrange(97, 123) for _ in range(r.randrange(3, 9))) for _ in range(200)]
    out = bytearray()
    while len(out) < n:
        out += r.choice(words) + b" "
        if r.random() < 0.01:
            out += r.randbytes(64)
    return bytes(out[:n])


def noise(n, seed):
    r = random.Random(seed)
    return b"".join(r.randbytes(min(16 << 20, n - i)) for i in range(0, n, 16 << 20))


def sha(b):
    return hashlib.sha256(b).hexdigest()


def run(*args, env=None):
    p = subprocess.run([ZZ, *args], capture_output=True, text=True, encoding="utf-8", env=env)
    return p.returncode, p.stdout


def punch_env(over):
    env = dict(os.environ)
    env["ZEROZIP_TEST_PUNCH_OVER"] = str(over)
    return env


def allocated(path):
    """Bytes a file really takes on disk (smaller than its size once it is sparse)."""
    f = ctypes.windll.kernel32.GetCompressedFileSizeW
    f.restype = ctypes.c_uint32
    high = ctypes.c_uint32(0)
    low = f(ctypes.c_wchar_p(path), ctypes.byref(high))
    return (high.value << 32) | low


def is_sparse(path):
    """Whether the file has been marked sparse, which hole-punch mode does to a zip before it frees anything
    (the files these tests use are too small to have any of their zip data actually freed)."""
    return bool(ctypes.windll.kernel32.GetFileAttributesW(ctypes.c_wchar_p(path)) & 0x200)


def expect_tree(dest, expected):
    for name, data in expected.items():
        p = os.path.join(dest, *name.split("/"))
        if data is None:
            assert os.path.isdir(p), "missing dir " + name
        else:
            assert os.path.isfile(p), "missing file " + name
            with open(p, "rb") as f:
                got = f.read()
            assert sha(got) == sha(data), "content differs: %s (%d vs %d bytes)" % (name, len(got), len(data))
    leftovers = [os.path.join(d, n) for d, _, fs in os.walk(dest) for n in fs if n.endswith(".zzpart")]
    assert not leftovers, leftovers


def attributes(path):
    return ctypes.windll.kernel32.GetFileAttributesW(ctypes.c_wchar_p(path))


def long_path(p):
    return "\\\\?\\" + os.path.abspath(p)


def put(path, data):
    os.makedirs(long_path(os.path.dirname(path)), exist_ok=True)
    with open(long_path(path), "wb") as f:
        f.write(data)


def get(path):
    with open(long_path(path), "rb") as f:
        return f.read()


def lost_tests(work, ok):
    """Files a hole-punched run lost stay on record until the whole zip is done."""
    work = os.path.join(work, "lost")
    os.makedirs(work)
    env = punch_env(1 << 20)
    huge = noise(100 << 20, 71)   # over the 64 MB window, so zip data is freed before the check fails
    small = {"Game/a.txt": b"first " * 1000, "Game/b.txt": b"second " * 1000}

    def damaged(name, bads):
        """A zip of the small files with damaged big ones after them; the run starts at the end."""
        z = os.path.join(work, name)
        write_zip(z, [(n, v, 0, 0) for n, v in small.items()] + [(n, huge, 0, 0) for n in bads])
        with zipfile.ZipFile(z) as zf:
            offsets = [zf.getinfo(n).header_offset for n in bads]
        with open(z, "r+b") as f:
            for n, off in zip(bads, offsets):
                f.seek(off + 30 + len(n) + (5 << 20))
                b = f.read(1)
                f.seek(-1, 1)
                f.write(bytes([b[0] ^ 1]))
        return z, offsets

    def marks(z):
        raw = get(z + ".zerozip-lost")
        return list(struct.unpack("<%dQ" % (len(raw) // 8), raw))

    def lose(z, d, name):
        code, out = run("run", z, d, env=env)
        assert code == 1 and '"%s" was lost' % name in out and os.path.exists(z + ".zerozip-lost"), out

    def cleared(z):
        for p in (z, z + ".zerozip", z + ".zerozip-lost", z + ".zerozip-lost.tmp"):
            assert not os.path.exists(p), p

    none = 2 ** 64 - 1
    z, (off,) = damaged("once.zip", ["Game/bad.bin"])
    d = os.path.join(work, "once-out")
    lose(z, d, "Game/bad.bin")
    assert marks(z) == [off], marks(z)
    code, out = run("run", z, d, "--stop-after", "1", env=env)
    assert code == 3 and "lost  Game/bad.bin" in out, out
    assert marks(z) == [none, off], marks(z)
    code, out = run("plan", z, d, env=env)
    assert code == 0 and "problems=0" in out and "lostCount=1" in out and "resuming=1" in out, out
    code, out = run("run", z, d, env=env)
    assert code == 0 and "lost  Game/bad.bin" in out and out.strip().endswith("done"), out
    expect_tree(d, small)
    cleared(z)
    ok("a lost file is still known after a stop that came after it was skipped")

    z, (off1, off2) = damaged("twice.zip", ["Game/bad1.bin", "Game/bad2.bin"])
    d = os.path.join(work, "twice-out")
    lose(z, d, "Game/bad2.bin")
    lose(z, d, "Game/bad1.bin")
    assert marks(z) == [off1, off2], marks(z)
    code, out = run("plan", z, d, env=env)
    assert "problems=0" in out and "lostCount=2" in out and "resuming=1" in out, out
    code, out = run("run", z, d, "--stop-after", "2", env=env)
    assert code == 3 and out.count("lost ") == 2 and marks(z) == [none, off2, off1], out
    code, out = run("run", z, d, env=env)
    assert code == 0 and "lost  Game/bad1.bin" in out and "lost  Game/bad2.bin" in out, out
    expect_tree(d, small)
    assert not os.path.exists(os.path.join(d, "Game", "bad1.bin"))
    cleared(z)
    ok("files lost in separate runs are all still reported at the end")

    z, (off,) = damaged("old-marker.zip", ["Game/bad.bin"])
    d = os.path.join(work, "old-marker-out")
    lose(z, d, "Game/bad.bin")
    with open(z + ".zerozip-lost", "r+b") as f:
        f.truncate(8)   # what 2.2.0 wrote
    code, out = run("plan", z, d, env=env)
    assert "problems=0" in out and "lostCount=1" in out and "lost=Game/bad.bin" in out, out
    code, out = run("run", z, d, env=env)
    assert code == 0 and "lost  Game/bad.bin" in out, out
    expect_tree(d, small)
    cleared(z)
    ok("an 8-byte marker from an older version still works")

    z, _ = damaged("found.zip", ["Game/bad.bin"])
    d = os.path.join(work, "found-out")
    lose(z, d, "Game/bad.bin")
    put(os.path.join(d, "Game", "bad.bin"), huge)   # the user got a good copy themselves
    code, out = run("plan", z, d, env=env)
    assert "problems=0" in out and "lostCount=0" in out, out
    code, out = run("run", z, d, env=env)
    assert code == 0 and "ok    Game/bad.bin" in out and "lost " not in out, out
    expect_tree(d, dict(small, **{"Game/bad.bin": huge}))
    cleared(z)
    ok("a lost file since put in the folder counts as verified")

    # A failure before any zip data is freed: a folder in the way of the temp file.
    z = os.path.join(work, "intact.zip")
    write_zip(z, [(n, v, 0, 0) for n, v in small.items()] + [("Game/big.bin", huge, 0, 0)])
    d = os.path.join(work, "intact-out")
    block = os.path.join(d, "Game", "big.bin.zzpart")
    os.makedirs(block)
    code, out = run("run", z, d, env=env)
    assert code == 1 and "Couldn't create" in out, out
    os.rmdir(block)
    code, out = run("run", z, d, env=env)
    assert code == 0 and "wrote Game/big.bin" in out and "lost " not in out, out
    expect_tree(d, dict(small, **{"Game/big.bin": huge}))
    cleared(z)
    ok("a hole-punched file that failed before any of it was freed is extracted next time, not given up on")

    # The power goes after a file is done and cut but before the marker is cleared; AE-2 has no CRC to tell by.
    done = {"Sec/a.txt": b"a" * 5000, "Sec/z.bin": noise(200000, 78)}
    z = os.path.join(work, "ae2.zip")
    write_aes_zip(z, [(n, v, 0, 2, 3) for n, v in done.items()], b"s3cret")
    with zipfile.ZipFile(z) as zf:
        off = zf.getinfo("Sec/z.bin").header_offset
    d = os.path.join(work, "ae2-out")
    penv = dict(os.environ, ZEROZIP_TEST_PASSWORD="s3cret")
    code, out = run("run", z, d, "--stop-after", "1", env=penv)
    assert code == 3 and "wrote Sec/z.bin" in out and os.path.getsize(z) == off, out
    put(z + ".zerozip-lost", struct.pack("<Q", off))
    code, out = run("plan", z, d, env=penv)
    assert "problems=0" in out and "lostCount=0" in out, out
    code, out = run("run", z, d, env=penv)
    assert code == 0 and "ok    Sec/z.bin" in out and "lost " not in out, out
    expect_tree(d, done)
    cleared(z)
    ok("a finished file the marker still names isn't called lost, even with no CRC to check it by")

    # Encrypted: the lost entry's encryption header is wiped, as if freed, and the marker names it as cut off.
    pw = "s3cret"
    enc = {"Sec/a.txt": b"a" * 5000, "Sec/gone.bin": noise(200000, 72), "Sec/b.txt": b"b" * 5000, "Sec/c.txt": b"c" * 100}
    z = os.path.join(work, "enc.zip")
    write_zipcrypto_zip(z, [(n, v, 0, False) for n, v in enc.items()], pw.encode())
    with zipfile.ZipFile(z) as zf:
        off = zf.getinfo("Sec/gone.bin").header_offset
    d = os.path.join(work, "enc-out")
    penv = dict(os.environ, ZEROZIP_TEST_PASSWORD=pw)
    code, out = run("run", z, d, "--stop-after", "2", env=penv)
    assert code == 3 and "wrote Sec/b.txt" in out, out
    with open(z, "r+b") as f:
        f.seek(off + 30 + len("Sec/gone.bin"))
        f.write(bytes(12))
    put(z + ".zerozip-lost", struct.pack("<Q", off))
    code, out = run("run", z, d, "--stop-after", "3", env=penv)   # stops right after the skip
    assert code == 3 and "lost  Sec/gone.bin" in out and marks(z) == [none, off], out
    code, out = run("plan", z, d, env=penv)
    assert "problems=0" in out and "lostCount=1" in out and "encrypted=1 passwordOk=1 badPassword=0" in out, out
    code, out = run("run", z, d, env=penv)
    assert code == 0 and "lost  Sec/gone.bin" in out and "wrote Sec/a.txt" in out, out
    expect_tree(d, {n: v for n, v in enc.items() if n != "Sec/gone.bin"})
    cleared(z)
    ok("an encrypted zip with a lost file, stopped after the skip, resumes with the password")
    shutil.rmtree(work, ignore_errors=True)


def existing_tests(work, ok):
    """Files already in the folder are replaced, and the plan says so, or are kept under another name."""
    work = os.path.join(work, "existing")
    os.makedirs(work)
    new = {"Game/diff.txt": b"new contents " * 100, "Game/same.txt": b"NEW!" * 500, "Game/ident.txt": b"unchanged" * 300,
           "Game/fresh.txt": b"fresh"}
    old = {"Game/diff.txt": b"old", "Game/same.txt": b"OLD!" * 500, "Game/ident.txt": new["Game/ident.txt"]}
    both = dict(new, **{"Game/diff (old).txt": old["Game/diff.txt"], "Game/same (old).txt": old["Game/same.txt"]})

    def setup(name, entries=None, have=old):
        z = os.path.join(work, name + ".zip")
        write_zip(z, entries or [(n, v, 8, 0) for n, v in new.items()])
        d = os.path.join(work, name + "-out")
        for n, v in have.items():
            put(os.path.join(d, *n.split("/")), v)
        return z, d

    def exactly(d, expected):
        expect_tree(d, expected)
        found = sorted(os.path.relpath(os.path.join(r, n), d).replace(os.sep, "/") for r, _, fs in os.walk(d) for n in fs)
        assert found == sorted(expected), found

    z, d = setup("replace")
    for flag in ((), ("--keep-old",)):
        code, out = run("plan", z, d, *flag)
        assert code == 0 and "replaced=1 same=2 lostCount=0" in out, out
    code, out = run("run", z, d)
    assert code == 0 and "ok    Game/ident.txt" in out, out
    exactly(d, new)
    ok("existing files: counted in the plan and replaced by default")

    z, d = setup("keep")
    code, out = run("run", z, d, "--keep-old")
    assert code == 0 and "ok    Game/ident.txt" in out, out
    exactly(d, both)
    ok("keep old: differing files are renamed, identical ones aren't")

    z, d = setup("taken", have=dict(old, **{"Game/diff (old).txt": b"an earlier one"}))
    ro = os.path.join(d, "Game", "same.txt")
    os.chmod(ro, stat.S_IREAD)
    code, out = run("run", z, d, "--keep-old")
    assert code == 0, out
    kept = os.path.join(d, "Game", "same (old).txt")
    exactly(d, dict(both, **{"Game/diff (old).txt": b"an earlier one", "Game/diff (old 2).txt": old["Game/diff.txt"]}))
    assert attributes(kept) & 1 and not attributes(ro) & 1, (attributes(kept), attributes(ro))
    os.chmod(kept, stat.S_IWRITE)
    ok("keep old: a taken name gets the next number, and a read-only file stays read-only")

    # 248 characters is the longest name an entry can have; "(old 2)" then has to shorten the stem.
    plain = "n" * 244
    paired = "p" * 242 + "\U0001F600"
    names = [plain + ".txt", paired + ".txt"]
    z, d = setup("long", [(n, b"new", 0, 0) for n in names],
                 {k: v for n in names for k, v in ((n, n[:1].encode()), (n[:-4] + " (old).txt", b"taken"))})
    code, out = run("run", z, d, "--keep-old")
    assert code == 0, out
    assert get(os.path.join(d, "n" * 243 + " (old 2).txt")) == b"n"
    assert get(os.path.join(d, "p" * 242 + " (old 2).txt")) == b"p"   # the pair is left out, not split
    assert all(get(os.path.join(d, n)) == b"new" for n in names)
    ok("keep old: a long name is shortened without splitting a surrogate pair")

    z, d = setup("damaged", [("a.txt", b"new contents", 0, 0, {"crc": 1})], {"a.txt": b"mine"})
    code, out = run("run", z, d, "--keep-old")
    assert code == 1 and "failed its check" in out, out
    exactly(d, {"a.txt": b"mine"})
    ok("keep old: a damaged entry leaves the file in the folder as it was")

    z, d = setup("stop")
    code, out = run("run", z, d, "--stop-after", "2", "--keep-old")
    assert code == 3, out
    code, out = run("plan", z, d, "--keep-old")
    assert "resuming=1" in out and "problems=0" in out, out
    code, out = run("run", z, d, "--keep-old")
    assert code == 0, out
    exactly(d, both)
    ok("keep old: stop and resume")

    z, d = setup("part")
    put(os.path.join(d, "Game", "diff.txt.zzpart"), new["Game/diff.txt"])
    code, out = run("run", z, d, "--keep-old")
    assert code == 0 and "ok    Game/diff.txt" in out, out
    exactly(d, both)
    ok("keep old: a finished temp file is recovered without overwriting the file in the folder")

    big_new, big_old = noise(3 << 20, 73), noise(2 << 20, 74)
    z, d = setup("punch", [("a.bin", big_new, 0, 0)], {"a.bin": big_old})
    code, out = run("plan", z, d, "--keep-old", env=punch_env(1 << 20))
    assert "sparse=1" in out and "punchFiles=1" in out, out
    code, out = run("run", z, d, "--keep-old", env=punch_env(1 << 20))
    assert code == 0, out
    exactly(d, {"a.bin": big_new, "a (old).bin": big_old})
    ok("keep old: with a hole-punched file")

    z, d = setup("space", [("a.bin", noise(6 << 20, 75), 0, 0)], {"a.bin": noise(4 << 20, 76)})
    need = []
    for flag in ((), ("--keep-old",)):
        code, out = run("plan", z, d, *flag)
        need.append(int(out.split("free=")[1].split()[0]) - int(out.split("minFree=")[1].split()[0]))
    assert abs(need[1] - need[0] - (4 << 20)) < (256 << 10), need
    ok("keep old: the plan doesn't count on the kept files' space")
    shutil.rmtree(work, ignore_errors=True)


def existing_rar_tests(work, ok):
    work = os.path.join(work, "existing-rar")
    src = os.path.join(work, "src")
    new = {"Game/diff.txt": b"new contents " * 100, "Game/same.txt": b"NEW!" * 500, "Game/ident.txt": b"unchanged" * 300,
           "Game/pad.bin": noise(3 << 20, 77)}
    old = {"Game/diff.txt": b"old", "Game/same.txt": b"OLD!" * 500, "Game/ident.txt": new["Game/ident.txt"]}
    for n, v in new.items():
        put(os.path.join(src, *n.split("/")), v)
    for solid in ((), ("-s",)):
        for keep in (False, True):
            here = os.path.join(work, "%d%d" % (bool(solid), keep))
            os.makedirs(here)
            subprocess.run([RAR, "a", "-ep1", "-r", "-y", "-idq", "-v1m", *solid, os.path.join(here, "Game.rar"),
                            os.path.join(src, "Game")], check=True, capture_output=True)
            vols = sorted(os.path.join(here, f) for f in os.listdir(here))
            assert len(vols) > 2, vols
            d = os.path.join(here, "out")
            for n, v in old.items():
                put(os.path.join(d, *n.split("/")), v)
            flag = ("--keep-old",) if keep else ()
            code, out = run("plan", vols[0], d, *flag)
            assert code == 0 and "replaced=1 same=2 lostCount=0" in out, out
            code, out = run("run", vols[0], d, *flag)
            assert code == 0 and "ok    Game\\ident.txt" in out, out   # UnRAR names use backslashes
            expected = dict(new)
            if keep:
                expected.update({"Game/diff (old).txt": old["Game/diff.txt"], "Game/same (old).txt": old["Game/same.txt"]})
            expect_tree(d, expected)
            assert len(os.listdir(os.path.join(d, "Game"))) == len(expected), os.listdir(os.path.join(d, "Game"))
            assert not any(os.path.exists(v) for v in vols)
    ok("RAR, solid or not: existing files are replaced, or kept under another name")
    shutil.rmtree(work, ignore_errors=True)


def resumable(path):
    code, out = run("resumable", path)
    assert code == 0, out
    return out.strip() == "1"


def resume_data_tests(work, ok):
    """Which archives the first screen can offer to resume."""
    work = os.path.join(work, "resume-data")
    os.makedirs(work)
    files = [("Game/%d.bin" % i, noise(100000, 80 + i), 0, 0) for i in range(4)]
    for split in (False, True):
        z = os.path.join(work, "split.zip" if split else "one.zip")
        write_zip(z, files)
        first = split_file(z, 120000)[0] if split else z
        d = first + "-out"
        assert not resumable(first)
        code, out = run("run", first, d, "--stop-after", "1")
        assert code == 3 and resumable(first), out
        code, out = run("run", first, d)
        assert code == 0 and not resumable(first), out
    z = os.path.join(work, "gone.zip")
    write_zip(z, files)
    code, out = run("run", z, z + "-out", "--stop-after", "1")
    assert code == 3, out
    os.remove(z)
    assert os.path.exists(z + ".zerozip") and not resumable(z)
    ok("resume data: only after a stopped run, and only while the zip is there")
    shutil.rmtree(work, ignore_errors=True)


def resume_data_rar_tests(work, ok):
    work = os.path.join(work, "resume-data-rar")
    src = os.path.join(work, "src", "Game")
    for i in range(6):
        put(os.path.join(src, "%d.bin" % i), noise(600000, 90 + i))
    out_dir = os.path.join(work, "vols")
    os.makedirs(out_dir)
    subprocess.run([RAR, "a", "-ep1", "-r", "-y", "-idq", "-v1m", os.path.join(out_dir, "Game.rar"), src],
                   check=True, capture_output=True)
    vols = sorted(os.path.join(out_dir, f) for f in os.listdir(out_dir))
    assert len(vols) > 2 and not resumable(vols[0]), vols
    code, out = run("run", vols[0], os.path.join(work, "out"), "--stop-after", "4")
    assert code == 3 and not os.path.exists(vols[0]), out
    assert resumable(vols[0])
    for v in vols:
        if os.path.exists(v):
            os.remove(v)
    assert not resumable(vols[0])   # only the resume file is left
    ok("resume data: a stopped RAR whose first volume is gone can still be resumed, but not with every volume gone")
    shutil.rmtree(work, ignore_errors=True)


def main():
    os.environ.pop("ZEROZIP_TEST_PASSWORD", None)   # only the tests that mean to give a password do
    work = tempfile.mkdtemp(prefix="zztest-")
    big = blob(23 << 20, 1)          # several 4 MiB chunks
    rnd = noise(9 << 20, 2)
    files = {
        "Game/": None,
        "Game/readme.txt": b"hello zerozip\r\n",
        "Game/empty.dat": b"",
        "Game/data/big-zstd.bin": big,
        "Game/data/big-deflate.bin": big[::-1],
        "Game/data/random-stored.bin": rnd,
        "Game/data/sub/": None,
        "Game/data/sub/ünïcödé ファイル.txt": "ünïcödé".encode("utf-8") * 1000,
        "Game/CON.txt": b"reserved name",
    }
    methods = {"Game/data/big-deflate.bin": 8, "Game/data/random-stored.bin": 0, "Game/readme.txt": 8, "Game/empty.dat": 8}
    entries = [(n, d, methods.get(n, 93), 0) for n, d in files.items()]
    expected = dict(files)
    expected["Game/_CON.txt"] = expected.pop("Game/CON.txt")
    passed = 0

    def fresh(name, ents):
        p = os.path.join(work, name)
        write_zip(p, ents)
        return p

    def ok(msg):
        nonlocal passed
        passed += 1
        print("ok  " + msg)

    # full run
    z = fresh("mixed.zip", entries)
    d = os.path.join(work, "out1")
    code, out = run("plan", z, d)
    assert code == 0 and "problems=0" in out, out
    code, out = run("run", z, d)
    assert code == 0 and out.strip().endswith("done"), out
    expect_tree(d, expected)
    assert not os.path.exists(z) and not os.path.exists(z + ".zerozip")
    ok("full run, mixed methods")

    # stop part way, check the zip shrank, then resume; the folder is remembered
    z = fresh("resume.zip", entries)
    size0 = os.path.getsize(z)
    d = os.path.join(work, "out2")
    code, out = run("run", z, d, "--stop-after", "3")
    assert code == 3 and "stopped" in out, out
    assert os.path.getsize(z) < size0 and os.path.exists(z + ".zerozip")
    code, out = run("plan", z)
    assert "resuming=1" in out and "problems=0" in out and "dest=%s\n" % d in out, out
    code, out = run("run", z, d)
    assert code == 0 and "done" in out, out
    expect_tree(d, expected)
    assert not os.path.exists(z)
    ok("stop and resume, folder remembered")

    # some files already extracted by another tool
    z = fresh("partial.zip", entries)
    d = os.path.join(work, "out3")
    for n in ("Game/readme.txt", "Game/data/random-stored.bin"):
        p = os.path.join(d, *n.split("/"))
        os.makedirs(os.path.dirname(p), exist_ok=True)
        open(p, "wb").write(files[n])
    half = os.path.join(d, "Game", "data", "big-zstd.bin")       # a half-written file
    open(half, "wb").write(big[: len(big) // 2])
    code, out = run("plan", z, d)
    assert "present=2" in out, out
    code, out = run("run", z, d)
    assert code == 0 and out.count("ok   ") == 2, out
    expect_tree(d, expected)
    ok("skips files already extracted, redoes half-written ones")

    # a same-size copy with different content is replaced, never trusted
    z = fresh("corrupt.zip", entries)
    d = os.path.join(work, "out4")
    p = os.path.join(d, "Game", "readme.txt")
    os.makedirs(os.path.dirname(p), exist_ok=True)
    open(p, "wb").write(b"HELLO ZEROZIP\r\n")
    code, out = run("run", z, d)
    assert code == 0 and "wrote Game/readme.txt" in out, out
    expect_tree(d, expected)
    ok("same-size file with wrong content is replaced")

    # entries that would fail partway block the run and leave the zip alone
    for name, ents, why in (
        ("evil.zip", [("../evil.txt", b"x", 0, 0)], "path leads outside the folder"),
        ("strong.zip", [("a.txt", b"x", 0, 0x40)], "PKWARE strong encryption"),
        ("strong-cd.zip", [("a.txt", b"x", 0, 0x2000)], "PKWARE strong encryption"),
        ("aes-bare.zip", [("a.txt", b"x", 99, 1)], "damaged AES"),
        ("lzma.zip", [("a.txt", b"x", 14, 0)], "LZMA"),
        ("long.zip", [("d/" + "n" * 252 + ".txt", b"x", 0, 0)], "name too long"),
        ("clash.zip", [("a", b"file", 0, 0), ("a/b.txt", b"x", 0, 0)], "same name"),
        ("temp.zip", [("x.zzpart", b"x", 0, 0)], "temporary files"),
    ):
        z = fresh(name, ents)
        size0 = os.path.getsize(z)
        code, out = run("plan", z, os.path.join(work, "out5"))
        assert "problems=1" in out and why in out, out
        code, out = run("run", z, os.path.join(work, "out5"))
        assert code == 1 and os.path.getsize(z) == size0 and not os.path.exists(z + ".zerozip"), out
        assert not os.path.exists(os.path.join(work, "evil.txt"))
    ok("unsafe / unsupported / clashing names are refused untouched")

    # zip made by Python's zipfile with ZIP64 extras and a duplicate name
    z = os.path.join(work, "py64.zip")
    with zipfile.ZipFile(z, "w", zipfile.ZIP_DEFLATED) as zf:
        for n, data in files.items():
            if data is None:
                continue
            with zf.open(n, "w", force_zip64=True) as w:
                w.write(data)
        with warnings.catch_warnings():
            warnings.simplefilter("ignore")
            zf.writestr("Game/readme.txt", b"second copy wins")
    d = os.path.join(work, "out6")
    code, out = run("run", z, d)
    assert code == 0 and "done" in out, out
    exp = {k: v for k, v in expected.items() if v is not None}
    exp["Game/readme.txt"] = b"second copy wins"
    expect_tree(d, exp)
    ok("zip64 extras + duplicate names (last wins)")

    # names that differ only in case both survive
    z = fresh("case.zip", [("src/README", b"upper", 0, 0), ("src/readme", b"lower", 8, 0)])
    d = os.path.join(work, "out7")
    code, out = run("run", z, d)
    assert code == 0, out
    expect_tree(d, {"src/README": b"upper", "src/readme (2)": b"lower"})
    ok("case-only name clash gets a numbered name")

    # default destination: one top folder -> next to the zip
    z = fresh("smart.zip", entries)
    code, out = run("plan", z)
    assert "dest=%s\n" % work in out and "singleRoot=1" in out, out
    z2 = fresh("loose.zip", [("a.txt", b"a", 0, 0), ("b.txt", b"b", 8, 0)])
    code, out = run("plan", z2)
    assert "dest=%s\n" % os.path.join(work, "loose") in out, out
    ok("default destination")

    # the zip is locked by another program
    z = fresh("busy.zip", entries)
    with open(z, "rb"):
        code, out = run("run", z, os.path.join(work, "out8"))
    assert code == 1 and "Another app has the zip open" in out, out
    ok("refuses while another app has the zip open")

    # resume data left by a different zip with the same name is ignored
    z = fresh("same-name.zip", entries)
    d = os.path.join(work, "out9")
    code, out = run("run", z, d, "--stop-after", "2")
    assert code == 3 and os.path.exists(z + ".zerozip"), out
    os.remove(z)
    other = {"Game/new.bin": blob(3 << 20, 9), "Game/readme.txt": b"version two\r\n"}
    write_zip(z, [(n, v, 93, 0) for n, v in other.items()])
    code, out = run("plan", z, d)
    assert "resuming=0" in out, out
    code, out = run("run", z, d)
    assert code == 0 and "done" in out, out
    expect_tree(d, other)
    ok("stale resume data from another zip is ignored")

    # a finished temp file whose rename was lost is recovered, not deleted
    z = fresh("rename.zip", entries[:-1])     # ends with a plainly named file
    d = os.path.join(work, "out10")
    code, out = run("run", z, d, "--stop-after", "1")
    last = out.split("\n")[0].split(" ", 1)[1]
    p = os.path.join(d, *last.split("/"))
    os.replace(p, p + ".zzpart")
    code, out = run("run", z, d)
    assert code == 0 and ("ok    " + last) in out, out
    expect_tree(d, {k: v for k, v in files.items() if k != "Game/CON.txt"})
    ok("temp file left by a crash is recovered")

    # an entry that decompresses to more than it claims is stopped early
    z = fresh("liar.zip", [("a.bin", blob(5 << 20, 3), 93, 0, {"size": 1 << 20})])
    size0 = os.path.getsize(z)
    code, out = run("run", z, os.path.join(work, "out11"))
    assert code == 1 and "more data than the zip says" in out and os.path.getsize(z) == size0, out
    ok("output is capped at the stored size")

    # space comes back as the zip is cut, so free space never falls below the plan
    slabs = {"Game/slab-%d.bin" % i: noise(96 << 20, 20 + i) for i in range(8)}
    z = fresh("space.zip", [(n, v, 0, 0) for n, v in slabs.items()])
    d = os.path.join(work, "out15")
    code, out = run("plan", z, d)
    planned_low = int(out.split("minFree=")[1].split()[0])
    lowest_free = [shutil.disk_usage(work).free]
    done = threading.Event()

    def watch_free():
        while not done.is_set():
            lowest_free[0] = min(lowest_free[0], shutil.disk_usage(work).free)
            done.wait(0.01)
    t = threading.Thread(target=watch_free)
    t.start()
    code, out = run("run", z, d)
    done.set()
    t.join()
    assert code == 0, out
    expect_tree(d, slabs)
    short = planned_low - lowest_free[0]
    assert short < 160 << 20, "free space fell %d MB below the plan" % (short >> 20)
    ok("free space follows the plan as the zip is cut (%+d MB vs plan)" % (-short >> 20))

    # hole-punch mode: forced for files over 1 MB, zip space freed mid-file
    huge = noise(640 << 20, 4)
    pents = entries + [("Game/data/huge.bin", huge, 0, 0)]
    pexp = dict(expected, **{"Game/data/huge.bin": huge})
    z = fresh("punch.zip", pents)
    d = os.path.join(work, "out12")
    env = punch_env(1 << 20)
    code, out = run("plan", z, d, env=env)
    assert "sparse=1" in out and "punchFiles=4" in out, out
    lowest = [os.path.getsize(z)]
    free0 = shutil.disk_usage(work).free
    lowest_free = [free0]
    done = threading.Event()

    def watch():
        while not done.is_set():
            try:
                lowest[0] = min(lowest[0], allocated(z))
            except OSError:
                pass
            lowest_free[0] = min(lowest_free[0], shutil.disk_usage(work).free)
            done.wait(0.02)
    t = threading.Thread(target=watch)
    t.start()
    code, out = run("run", z, d, env=env)
    done.set()
    t.join()
    assert code == 0 and "done" in out, out
    expect_tree(d, pexp)
    assert lowest[0] < 500 << 20, "zip space was never freed mid-file (lowest %d)" % lowest[0]
    dip = free0 - lowest_free[0]
    assert dip < 320 << 20, "free space fell by %d MB extracting a 640 MB hole-punched file" % (dip >> 20)
    ok("hole-punch mode frees zip space during a file (zip down to %d MB on disk, free space dipped %d MB)"
       % (lowest[0] >> 20, dip >> 20))

    # a stop during a hole-punched file waits for that file to finish
    z = fresh("punch-stop.zip", pents)
    d = os.path.join(work, "out13")
    code, out = run("run", z, d, "--stop-while-punching", env=env)
    assert code == 3 and "stop requested while punching" in out, out
    assert "wrote Game/data/huge.bin" in out, out
    with open(os.path.join(d, "Game", "data", "huge.bin"), "rb") as f:
        assert sha(f.read()) == sha(huge)
    code, out = run("run", z, d, env=env)
    assert code == 0, out
    expect_tree(d, pexp)
    ok("stop during a hole-punched file finishes that file first")

    # a hole-punched file that fails its CRC is reported lost, then skipped
    bad = noise(300 << 20, 5)
    z = fresh("punch-bad.zip", entries + [("Game/data/bad.bin", bad, 0, 0, {"crc": zlib.crc32(bad) ^ 1})])
    d = os.path.join(work, "out14")
    code, out = run("run", z, d, env=env)
    assert code == 1 and "was lost" in out and os.path.exists(z + ".zerozip-lost"), out
    code, out = run("plan", z, d, env=env)
    assert "lost=Game/data/bad.bin" in out and "problems=0" in out, out
    code, out = run("run", z, d, env=env)
    assert code == 0 and "lost  Game/data/bad.bin" in out, out
    expect_tree(d, expected)
    assert not os.path.exists(os.path.join(d, "Game", "data", "bad.bin")) and not os.path.exists(z + ".zerozip-lost")
    ok("damaged hole-punched file is reported lost and skipped on resume")

    # split zips: Game.zip.001, .002, ... and Game.z01, .z02, ..., Game.zip
    part = 3 << 20
    kinds = (
        ("split", lambda stem: split_file(fresh(stem + ".zip", entries), part)),
        ("spanned", lambda stem: write_spanned(os.path.join(work, stem), entries, part)),
    )
    for kind, make in kinds:
        parts = make(kind + "-full")
        assert len(parts) > 4, parts
        d = os.path.join(work, kind + "-out1")
        code, out = run("plan", parts[2], d)   # any part opens the whole set
        assert code == 0 and "problems=0" in out, out
        code, out = run("run", parts[2], d)
        assert code == 0 and out.strip().endswith("done"), out
        expect_tree(d, expected)
        assert not any(os.path.exists(p) for p in parts) and not os.path.exists(parts[0] + ".zerozip")
    ok("split zips (.001 and .z01) extract in full, opened from any part")

    for kind, make in kinds:
        parts = make(kind + "-resume")
        d = os.path.join(work, kind + "-out2")
        code, out = run("run", parts[-1], d, "--stop-after", "3")
        assert code == 3 and "stopped" in out, out
        left = [p for p in parts if os.path.exists(p)]
        assert left and len(left) < len(parts) and left == parts[:len(left)], (kind, left)
        assert os.path.exists(parts[0] + ".zerozip")
        code, out = run("plan", parts[0])   # the last part, holding the index, is already gone
        assert "resuming=1" in out and "problems=0" in out and "dest=%s\n" % d in out, out
        code, out = run("run", parts[0], d)
        assert code == 0 and "done" in out, out
        expect_tree(d, expected)
        assert not any(os.path.exists(p) for p in parts)
    ok("split zips delete used-up parts from the end, and resume")

    # Whichever part is missing, nothing is touched and the message names it (a split
    # zip's last part can't be told apart from the end of the set).
    for kind, make in kinds:
        for which in ("middle", "first", "next-to-last", "last"):
            parts = make("%s-gap-%s" % (kind, which))
            gap = {"middle": 1, "first": 0, "next-to-last": len(parts) - 2, "last": len(parts) - 1}[which]
            os.rename(parts[gap], parts[gap] + ".away")
            opened = parts[2] if gap != 2 else parts[3]
            sizes = [os.path.getsize(p) for p in parts if os.path.exists(p)]
            for mode in ("plan", "run"):
                code, out = run(mode, opened, os.path.join(work, kind + "-out3"))
                assert code == 1 and "missing" in out, (kind, which, out)
                if not (kind == "split" and which == "last"):
                    assert os.path.basename(parts[gap]) in out, (kind, which, out)
            assert [os.path.getsize(p) for p in parts if os.path.exists(p)] == sizes
            assert not os.path.exists(parts[0] + ".zerozip")
    ok("a split zip with a part missing is refused untouched, naming the part")

    # A crash between shrinking one part and deleting the next leaves that next part behind.
    parts = split_file(fresh("leftover.zip", entries), part)
    keep = {p: open(p, "rb").read() for p in parts}
    d = os.path.join(work, "split-out4")
    code, out = run("run", parts[0], d, "--stop-after", "3")
    assert code == 3, out
    deleted = [p for p in parts if not os.path.exists(p)]
    assert deleted, out
    open(deleted[0], "wb").write(keep[deleted[0]])
    code, out = run("run", parts[0], d)
    assert code == 0 and "done" in out, out
    expect_tree(d, expected)
    assert not any(os.path.exists(p) for p in parts)
    ok("a part left behind by a crash is cleaned up on resume")

    # A cut right at the start of a part, under a file that runs across several parts:
    # stopped while deleting the parts after it, in either order, it still resumes.
    z = fresh("edge.zip", entries)
    with zipfile.ZipFile(z) as zf:
        at = zf.getinfo("Game/data/random-stored.bin").header_offset
    data = open(z, "rb").read()
    os.remove(z)
    cuts = [0, at, at + (3 << 20), at + (6 << 20), at + (9 << 20) + 4096, len(data)]
    parts = ["%s.%03d" % (z, i + 1) for i in range(len(cuts) - 1)]
    for i, n in enumerate(parts):
        open(n, "wb").write(data[cuts[i]:cuts[i + 1]])
    keep = {n: open(n, "rb").read() for n in parts}
    d = os.path.join(work, "split-out6")
    code, out = run("run", parts[0], d, "--stop-after", "3")   # the last three files, the stored one last
    assert code == 3 and "wrote Game/data/random-stored.bin" in out, out
    assert os.path.getsize(parts[1]) == 0 and not any(os.path.exists(n) for n in parts[2:]), out
    # as if deleting stopped partway: the emptied part and some after it are still there
    for n in parts[2:4]:
        open(n, "wb").write(keep[n])
    code, out = run("plan", parts[0])
    assert "resuming=1" in out and "problems=0" in out, out
    # and with the part at the cut still full and the ones after it gone, so the archive ends mid-file
    open(parts[1], "wb").write(keep[parts[1]])
    for n in parts[2:4]:
        os.remove(n)
    code, out = run("run", parts[0], d)
    assert code == 0 and "done" in out, out
    expect_tree(d, expected)
    assert not any(os.path.exists(n) for n in parts)
    ok("a cut at a part boundary survives being stopped while deleting parts")

    # A file spread over several parts frees its data in each of them as it goes.
    for kind, make in kinds:
        parts = make(kind + "-punch")
        d = os.path.join(work, kind + "-out5")
        code, out = run("run", parts[0], d, env=punch_env(8 << 20))
        assert code == 0 and "done" in out, out
        expect_tree(d, expected)
        assert not any(os.path.exists(p) for p in parts)
    ok("hole-punch mode works across the parts of a split zip")

    # ---- passwords ----
    secret = "Tr0ub4dor&3"

    def snap(p):
        with open(p, "rb") as f:
            return os.path.getsize(p), sha(f.read())

    def pw_env(password, punch_over=None):
        env = dict(os.environ)
        env["ZEROZIP_TEST_PASSWORD"] = password
        if punch_over:
            env["ZEROZIP_TEST_PUNCH_OVER"] = str(punch_over)
        return env

    def zip_password_flow(z, d, exp, right, wrong, env_extra=None):
        """An encrypted zip: the plan says what it needs, a missing or wrong password stops a run
        before anything is touched, and the right one extracts it all."""
        extra = {"ZEROZIP_TEST_PUNCH_OVER": str(env_extra)} if env_extra else {}
        none_env = dict(os.environ, **extra)
        code, out = run("plan", z, d, env=none_env)
        assert code == 0 and "encrypted=1 passwordOk=0 badPassword=0" in out and "problems=0" in out, out
        code, out = run("plan", z, d, env=pw_env(wrong, env_extra))
        assert code == 0 and "encrypted=1 passwordOk=0 badPassword=1" in out, out
        code, out = run("plan", z, d, env=pw_env(right, env_extra))
        assert code == 0 and "encrypted=1 passwordOk=1 badPassword=0" in out and "problems=0" in out, out
        before = snap(z)
        code, out = run("run", z, d, env=none_env)
        assert code == 1 and "This zip is password protected." in out, out
        code, out = run("run", z, d, env=pw_env(wrong, env_extra))
        assert code == 1 and "The password is wrong." in out, out
        assert snap(z) == before and not os.path.exists(z + ".zerozip") and not os.path.exists(d), out
        code, out = run("run", z, d, env=pw_env(right, env_extra))
        assert code == 0 and out.strip().endswith("done"), out
        expect_tree(d, exp)
        assert not os.path.exists(z) and not os.path.exists(z + ".zerozip")

    zc_files = {
        "Sec/": None,
        "Sec/notes.txt": blob(60000, 31),
        "Sec/data.bin": noise(40000, 32),
        "Sec/more.txt": blob(30000, 33),
        "Sec/empty.dat": b"",
    }
    zc_how = {"Sec/notes.txt": (8, False), "Sec/data.bin": (0, True), "Sec/more.txt": (8, False)}   # data.bin has flag bit 3
    zc_entries = [(n, d, *zc_how.get(n, (0, False))) for n, d in zc_files.items()]

    def zipcrypto(name, password):
        p = os.path.join(work, name)
        write_zipcrypto_zip(p, zc_entries, password)
        return p

    zipcrypto_z = zipcrypto("zc.zip", secret.encode())
    zip_password_flow(zipcrypto_z, os.path.join(work, "zc-out"), zc_files, secret, "nope")
    ok("ZipCrypto zip: right password extracts it, wrong or none leaves the zip untouched")

    # The password's encoding isn't stored in the zip, so UTF-8, the ANSI page and the OEM page are tried.
    word = "pässwörd"
    for kind, codec in (("utf-8", "utf-8"), ("ansi", "mbcs"), ("oem", "cp%d" % ctypes.windll.kernel32.GetOEMCP())):
        z = zipcrypto("zc-" + kind + ".zip", word.encode(codec))
        zip_password_flow(z, os.path.join(work, "zc-out-" + kind), zc_files, word, word + "!")
    ok("ZipCrypto password typed with non-ASCII letters works whichever way the zip encoded it")

    # a damaged byte inside a ZipCrypto file fails its CRC, with nothing removed
    z = os.path.join(work, "zc-damaged.zip")
    write_zipcrypto_zip(z, [("Sec/data.bin", zc_files["Sec/data.bin"], 0, True)], secret.encode())
    with open(z, "r+b") as f:
        f.seek(30 + len("Sec/data.bin") + 20000)
        b = f.read(1)
        f.seek(-1, 1)
        f.write(bytes([b[0] ^ 1]))
    before = snap(z)
    code, out = run("run", z, os.path.join(work, "zc-out-d"), env=pw_env(secret))
    assert code == 1 and "failed its check" in out and "Nothing was removed" in out and snap(z) == before, out
    ok("ZipCrypto file that fails its CRC is refused with nothing removed")

    # WinZip AES written here: all three strengths, AE-1 (CRC kept) and AE-2 (no CRC), deflate and store
    aes_files = {
        "Py/": None,
        "Py/a128-ae1.txt": blob(20000, 41),
        "Py/b192-ae2.txt": blob(25000, 42),
        "Py/c256-ae2.bin": noise(30000, 43),
        "Py/d256-ae1.bin": noise(10000, 44),
        "Py/e128-ae2-empty.dat": b"",
    }
    aes_how = {"Py/a128-ae1.txt": (8, 1, 1), "Py/b192-ae2.txt": (8, 2, 2), "Py/c256-ae2.bin": (0, 2, 3),
               "Py/d256-ae1.bin": (0, 1, 3), "Py/e128-ae2-empty.dat": (8, 2, 1)}
    aes_entries = [(n, d, *aes_how.get(n, (0, 0, 0))) for n, d in aes_files.items()]
    z = os.path.join(work, "aes-py.zip")
    write_aes_zip(z, aes_entries, secret.encode())
    zip_password_flow(z, os.path.join(work, "aes-py-out"), aes_files, secret, "nope")
    ok("WinZip AES zip (128/192/256 bit, AE-1 and AE-2): right password extracts it, wrong or none leaves it untouched")

    # AE-2 has no CRC: a file still in the zip is extracted again on resume, a cut one is trusted by size
    z = os.path.join(work, "aes-resume.zip")
    write_aes_zip(z, aes_entries, secret.encode())
    d = os.path.join(work, "aes-resume-out")
    code, out = run("run", z, d, "--stop-after", "2", env=pw_env(secret))
    assert code == 3 and "stopped" in out, out
    nxt = "Py/c256-ae2.bin"   # the next file the run would do: still in the zip
    os.makedirs(os.path.dirname(os.path.join(d, *nxt.split("/"))), exist_ok=True)
    with open(os.path.join(d, *nxt.split("/")), "wb") as f:
        f.write(b"\xaa" * len(aes_files[nxt]))   # the right size, the wrong content
    code, out = run("plan", z, env=pw_env(secret))
    assert "resuming=1" in out and "encrypted=1 passwordOk=1" in out and "present=2" in out, out
    code, out = run("run", z, d)
    assert code == 1 and "password protected" in out, out
    code, out = run("run", z, d, env=pw_env(secret))
    assert code == 0 and out.count("ok   ") == 2 and ("wrote " + nxt) in out, out
    expect_tree(d, aes_files)
    ok("AE-2 resume: cut files trusted by size, a leftover one still in the zip extracted again, and a password asked for")

    # one flipped bit: AE-2 has no CRC, so only the authentication code can catch it
    z = os.path.join(work, "aes-tamper.zip")
    write_aes_zip(z, [("T/stored.bin", noise(30000, 45), 0, 2, 3)], secret.encode(), tamper="T/stored.bin")
    before = snap(z)
    code, out = run("plan", z, os.path.join(work, "aes-tamper-out"), env=pw_env(secret))
    assert code == 0 and "encrypted=1 passwordOk=0 badPassword=1" in out, out
    code, out = run("run", z, os.path.join(work, "aes-tamper-out"), env=pw_env(secret))
    assert code == 1 and "failed its check" in out and "Nothing was removed" in out and snap(z) == before, out
    ok("AES file with a flipped bit fails its authentication code, with nothing removed")

    # WinRAR's own WinZip AES zips (AES-256)
    if not os.path.exists(WINRAR):
        print("--  WinZip AES tests with WinRAR skipped: WinRAR.exe isn't installed")
    else:
        asrc = os.path.join(work, "aes-src")
        wr_files = {n: d for n, d in files.items() if n != "Game/CON.txt"}
        for n, data in wr_files.items():
            path = os.path.join(asrc, *n.split("/"))
            if data is None:
                os.makedirs(path, exist_ok=True)
            else:
                os.makedirs(os.path.dirname(path), exist_ok=True)
                open(path, "wb").write(data)

        def make_winrar_zip(name, src, *args):
            out = os.path.join(work, name)
            subprocess.run([WINRAR, "a", "-afzip", "-p" + secret, "-ibck", "-y", "-ep1", "-r", *args, out, os.path.join(src, "Game")],
                           check=True, capture_output=True)
            with zipfile.ZipFile(out) as zf:
                assert any(i.compress_type == 99 for i in zf.infolist()), "WinRAR didn't make an AES zip"
            return out

        z = make_winrar_zip("wr-aes.zip", asrc)
        zip_password_flow(z, os.path.join(work, "wr-aes-out"), wr_files, secret, "nope")
        ok("WinRAR's AES zip: right password extracts it, wrong or none leaves it untouched")

        z = make_winrar_zip("wr-aes-resume.zip", asrc)
        d = os.path.join(work, "wr-aes-out2")
        code, out = run("run", z, d, "--stop-after", "3", env=pw_env(secret))
        assert code == 3 and "stopped" in out and os.path.exists(z + ".zerozip"), out
        size = os.path.getsize(z)
        code, out = run("plan", z, env=pw_env("nope"))
        assert "resuming=1" in out and "encrypted=1 passwordOk=0 badPassword=1" in out, out
        code, out = run("run", z, d, env=pw_env("nope"))
        assert code == 1 and "The password is wrong." in out and os.path.getsize(z) == size, out
        code, out = run("run", z, d, env=pw_env(secret))
        assert code == 0 and "done" in out, out
        expect_tree(d, wr_files)
        assert not os.path.exists(z)
        ok("WinRAR's AES zip stopped partway resumes with the password, and not with a wrong one")

        # hole-punch mode on an encrypted zip: a small file is decrypted in full first, then the big one is freed as it goes
        psrc = os.path.join(work, "aes-punch-src")
        os.makedirs(os.path.join(psrc, "Game"))
        small, huge = blob(100000, 46), noise(200 << 20, 47)
        open(os.path.join(psrc, "Game", "small.txt"), "wb").write(small)
        open(os.path.join(psrc, "Game", "zz-huge.bin"), "wb").write(huge)
        z = make_winrar_zip("wr-aes-punch.zip", psrc, "-m0")
        with zipfile.ZipFile(z) as zf:   # the big file is last, so it is the first one a run does
            assert max(zf.infolist(), key=lambda i: i.header_offset).filename.endswith("zz-huge.bin")
        d = os.path.join(work, "wr-aes-out3")
        penv = pw_env(secret, 1 << 20)
        code, out = run("plan", z, d, env=penv)
        assert "sparse=1" in out and "punchFiles=1" in out and "passwordOk=1" in out, out
        code, out = run("run", z, d, env=pw_env("nope", 1 << 20))
        assert code == 1 and "The password is wrong." in out and not os.path.exists(d), out
        lowest = [os.path.getsize(z)]
        done = threading.Event()

        def watch_alloc():
            while not done.is_set():
                try:
                    lowest[0] = min(lowest[0], allocated(z))
                except OSError:
                    pass
                done.wait(0.02)
        t = threading.Thread(target=watch_alloc)
        t.start()
        code, out = run("run", z, d, env=penv)
        done.set()
        t.join()
        assert code == 0 and "done" in out, out
        expect_tree(d, {"Game/small.txt": small, "Game/zz-huge.bin": huge})
        assert lowest[0] < 150 << 20, "zip space was never freed mid-file (lowest %d)" % lowest[0]
        ok("hole-punch mode on an AES zip: password tested first, then zip space freed mid-file (zip down to %d MB)" % (lowest[0] >> 20))
        shutil.rmtree(psrc, ignore_errors=True)
        shutil.rmtree(d, ignore_errors=True)

        # An encrypted file that is lost partway through hole-punching: its encryption header must survive,
        # or every password looks wrong when the run is resumed. The big file's data starts on a 64 KB
        # boundary (the small file ahead of it is sized for that), where punching would begin if it weren't
        # told to start after the header.
        lsrc = os.path.join(work, "aes-lost-src")
        os.makedirs(os.path.join(lsrc, "Game"))
        lhuge = noise(100 << 20, 48)
        open(os.path.join(lsrc, "Game", "zz-huge.bin"), "wb").write(lhuge)
        lsmall_len, lsmall, z, data_at = 100000, None, None, 1
        for _ in range(3):
            lsmall = blob(lsmall_len, 49)
            open(os.path.join(lsrc, "Game", "small.txt"), "wb").write(lsmall)
            z = make_winrar_zip("wr-aes-lost.zip", lsrc, "-m0")
            with zipfile.ZipFile(z) as zf:
                info = max(zf.infolist(), key=lambda i: i.header_offset)
            assert info.filename.endswith("zz-huge.bin")
            with open(z, "rb") as f:
                f.seek(info.header_offset + 26)
                nlen, elen = struct.unpack("<HH", f.read(4))
            data_at = info.header_offset + 30 + nlen + elen
            if data_at % 65536 == 0:
                break
            lsmall_len += -data_at % 65536
        assert data_at % 65536 == 0, "couldn't line the big file's data up on a 64 KB boundary"
        with open(z, "r+b") as f:
            f.seek(data_at)
            header = f.read(18)   # AES-256: 16 bytes of salt and the 2-byte verifier
            f.seek(data_at + (5 << 20))
            b = f.read(1)
            f.seek(-1, 1)
            f.write(bytes([b[0] ^ 1]))   # damaged well before the end, so it only fails once data has been freed
        size = os.path.getsize(z)
        d = os.path.join(work, "wr-aes-out4")
        penv = pw_env(secret, 1 << 20)
        code, out = run("run", z, d, env=penv)
        assert code == 1 and "was lost" in out and os.path.exists(z + ".zerozip-lost"), out
        assert allocated(z) < size - (32 << 20), "no zip data was freed, so this didn't test a punched file"
        with open(z, "rb") as f:
            f.seek(data_at)
            assert f.read(18) == header, "the lost file's encryption header was freed"
        code, out = run("plan", z, d, env=penv)
        assert "resuming=1" in out and "lost=Game/zz-huge.bin" in out and "encrypted=1 passwordOk=1 badPassword=0" in out, out
        code, out = run("plan", z, d, env=pw_env("nope", 1 << 20))
        assert "encrypted=1 passwordOk=0 badPassword=1" in out, out   # the other file's header still tells a wrong one
        code, out = run("run", z, d, env=penv)
        assert code == 0 and "lost  Game/zz-huge.bin" in out and "wrote Game/small.txt" in out, out
        expect_tree(d, {"Game/small.txt": lsmall})
        assert not os.path.exists(z) and not os.path.exists(z + ".zerozip-lost")
        ok("AES zip with a lost hole-punched file resumes with the right password and skips the lost file")
        shutil.rmtree(lsrc, ignore_errors=True)
        shutil.rmtree(d, ignore_errors=True)

    # hole-punch mode on a ZipCrypto zip: the smallest file is decrypted and checked before any is freed
    z = os.path.join(work, "zc-punch.zip")   # the biggest file is last, so a run starts on it
    write_zipcrypto_zip(z, [e for e in zc_entries if e[0] != "Sec/notes.txt"] + [e for e in zc_entries if e[0] == "Sec/notes.txt"],
                        secret.encode())
    zip_password_flow(z, os.path.join(work, "zc-out-p"), zc_files, secret, "nope", env_extra=40000)
    ok("hole-punch mode on a ZipCrypto zip")

    # "nope" fails every entry's header check, so the full test of a password is never reached above. This
    # wrong password gets through the check byte of every entry (the zips are built so it does): only a whole
    # entry decrypted and checked can catch it, and a run must never free any zip data before that.
    lucky = "Wr0ng-but-lucky"

    def lucky_env(punch_over, max_test=None, password=lucky):
        env = pw_env(password, punch_over)
        if max_test:
            env["ZEROZIP_TEST_MAX_TEST"] = str(max_test)
        return env

    def dest_files(d):
        return [n for _, _, fs in os.walk(d) for n in fs] if os.path.isdir(d) else []

    z = os.path.join(work, "zc-lucky.zip")   # the biggest file is last, so a run starts on it
    write_zipcrypto_zip(z, [e for e in zc_entries if e[0] != "Sec/notes.txt"] + [e for e in zc_entries if e[0] == "Sec/notes.txt"],
                        secret.encode(), wrong=lucky.encode())
    d = os.path.join(work, "zc-lucky-out")
    before = snap(z)
    code, out = run("plan", z, d, env=lucky_env(40000))
    assert code == 0 and "punchFiles=2" in out and "encrypted=1 passwordOk=0 badPassword=1" in out, out   # (a)
    code, out = run("run", z, d, env=lucky_env(40000))
    assert code == 1 and "The password is wrong." in out, out
    assert os.path.exists(z + ".zerozip"), "the wrong password was meant to pass the header checks: " + out   # a run got past them
    assert snap(z) == before and not dest_files(d), out   # (b)
    code, out = run("run", z, d, env=pw_env(secret, 40000))
    assert code == 0 and out.strip().endswith("done"), out
    expect_tree(d, zc_files)
    ok("ZipCrypto: a wrong password that passes every check byte is caught by the full test, in the plan and before punching")

    # With no entry small enough to test, ZipCrypto's check byte alone must not let anything be freed, and
    # an empty entry passing its CRC (of nothing) is not a test either. The empty one is last in the zip, so
    # it is done first, and then the big one comes with the wrong password and nothing was proved.
    lz_files = {"Lk/big.bin": noise(50000, 62), "Lk/empty.dat": b""}
    z = os.path.join(work, "zc-lucky-empty.zip")
    write_zipcrypto_zip(z, [("Lk/big.bin", lz_files["Lk/big.bin"], 0, False), ("Lk/empty.dat", b"", 0, False)], secret.encode(),
                        wrong=lucky.encode())
    with zipfile.ZipFile(z) as zf:
        cut = zf.getinfo("Lk/empty.dat").header_offset   # the zip is cut back to here once the empty file is done
    original = open(z, "rb").read()
    d = os.path.join(work, "zc-lucky-empty-out")
    env = lucky_env(40000, max_test=1000)
    code, out = run("plan", z, d, env=env)
    assert code == 0 and "punchFiles=0" in out, out
    code, out = run("run", z, d, env=env)
    assert code == 1 and "Nothing was removed" in out and "wrote Lk/empty.dat" in out, out
    assert os.path.getsize(z) == cut and open(z, "rb").read() == original[:cut], "zip data was freed on a wrong password"
    assert not is_sparse(z), "the zip was put into hole-punch mode with nothing proving the password"
    assert not [n for n in dest_files(d) if n != "empty.dat"], out
    code, out = run("run", z, d, env=pw_env(secret, 40000))
    assert code == 0 and out.strip().endswith("done"), out
    expect_tree(d, lz_files)
    ok("ZipCrypto: an empty entry passing its CRC doesn't unlock hole-punching for the entries after it")

    # AES with no entry small enough to test (ZEROZIP_TEST_MAX_TEST is tiny): a file is freed only after its
    # authentication code has been checked in a read-only pass. A flipped bit stands in for a wrong password
    # that got past the 2-byte verifier, which is hard to build: it fails the same check.
    ap_data = noise(30000, 63)
    z = os.path.join(work, "aes-punch-mac.zip")
    write_aes_zip(z, [("Ap/stored.bin", ap_data, 0, 2, 3)], secret.encode(), tamper="Ap/stored.bin")
    d = os.path.join(work, "aes-punch-mac-out")
    before = snap(z)
    env = lucky_env(20000, max_test=1000, password=secret)
    code, out = run("plan", z, d, env=env)
    assert code == 0 and "punchFiles=1" in out and "encrypted=1 passwordOk=1 badPassword=0" in out, out   # headers only, as planned
    code, out = run("run", z, d, env=env)
    assert code == 1 and "failed its check" in out and "Nothing was removed" in out, out
    assert snap(z) == before and not dest_files(d), out
    assert not is_sparse(z), "the zip was put into hole-punch mode before its authentication code was checked"
    z = os.path.join(work, "aes-punch-ok.zip")   # the same zip undamaged goes through the pass and extracts
    write_aes_zip(z, [("Ap/stored.bin", ap_data, 0, 2, 3)], secret.encode())
    d = os.path.join(work, "aes-punch-ok-out")
    code, out = run("run", z, d, env=env)
    assert code == 0 and out.strip().endswith("done"), out
    expect_tree(d, {"Ap/stored.bin": ap_data})
    ok("AES hole-punch with nothing to test: the authentication code is checked read-only before any zip data is freed")

    lost_tests(work, ok)
    existing_tests(work, ok)
    resume_data_tests(work, ok)

    # RAR, made by WinRAR's own Rar.exe when it's installed
    if not os.path.exists(RAR):
        print("--  RAR tests skipped: WinRAR's Rar.exe isn't installed")
    else:
        src = os.path.join(work, "rar-src")
        rar_files = {n: d for n, d in files.items() if n != "Game/CON.txt"}   # Windows can't make a file called CON
        for n, data in rar_files.items():
            path = os.path.join(src, *n.split("/"))
            if data is None:
                os.makedirs(path, exist_ok=True)
            else:
                os.makedirs(os.path.dirname(path), exist_ok=True)
                open(path, "wb").write(data)
        rar_expected = dict(rar_files)

        def make_rar(name, *args):
            out = os.path.join(work, name)
            os.makedirs(out)
            subprocess.run([RAR, "a", "-ep1", "-r", "-y", "-idq", *args, os.path.join(out, "Game.rar"), os.path.join(src, "Game")],
                           check=True, capture_output=True)
            return sorted(os.path.join(out, f) for f in os.listdir(out))

        vols = make_rar("rar-full", "-v4m")
        assert len(vols) >= 4 and ".part" in vols[0] and vols[0].endswith("1.rar"), vols
        d = os.path.join(work, "rar-out1")
        code, out = run("plan", vols[2], d)   # any volume opens the set
        assert code == 0 and "problems=0" in out, out
        code, out = run("run", vols[2], d)
        assert code == 0 and out.strip().endswith("done"), out
        expect_tree(d, rar_expected)
        assert not any(os.path.exists(v) for v in vols) and not os.listdir(os.path.dirname(vols[0]))
        one = make_rar("rar-one")
        d = os.path.join(work, "rar-out1b")
        code, out = run("run", one[0], d)
        assert code == 0 and "done" in out and not os.path.exists(one[0]), out
        expect_tree(d, rar_expected)
        ok("RAR in volumes and in one file, opened from any volume")

        vols = make_rar("rar-resume", "-v4m")
        d = os.path.join(work, "rar-out2")
        code, out = run("run", vols[0], d, "--stop-after", "3")
        assert code == 3 and "stopped" in out, out
        left = [v for v in vols if os.path.exists(v)]
        assert left and len(left) < len(vols) and left == vols[-len(left):], left   # volumes go from the front
        code, out = run("plan", left[0])
        assert "resuming=1" in out and "problems=0" in out and "dest=%s\n" % d in out, out
        code, out = run("run", left[0], d)
        assert code == 0 and "done" in out, out
        expect_tree(d, rar_expected)
        assert not any(os.path.exists(v) for v in vols)
        # the first volume, already deleted, still opens the stopped run
        vols = make_rar("rar-resume2", "-v4m")
        d = os.path.join(work, "rar-out2b")
        code, out = run("run", vols[0], d, "--stop-after", "3")
        assert code == 3 and not os.path.exists(vols[0]), out
        code, out = run("run", vols[0], d)
        assert code == 0 and "done" in out, out
        expect_tree(d, rar_expected)
        ok("RAR volumes are deleted from the front, and it resumes from the first one left")

        # files named like volumes that aren't part of the set are left alone
        one = make_rar("rar-stray")
        stray = os.path.join(os.path.dirname(one[0]), "Game.r00")
        open(stray, "wb").write(b"not part of it")
        vols = make_rar("rar-stray2", "-v10m")
        extra = vols[0].replace("1.rar", "9.rar")
        shutil.copy(one[0], extra)
        for first, keep in ((one[0], stray), (vols[0], extra)):
            code, out = run("run", first, os.path.join(work, "rar-out7", os.path.basename(keep)))
            assert code == 0 and "done" in out, out
            assert os.path.exists(keep), keep
        ok("files named like a RAR's parts but not part of it are left alone")

        # a file with an NTFS stream: the stream isn't kept, the file is
        streams = os.path.join(work, "rar-streams-src")
        os.makedirs(os.path.join(streams, "Game"))
        open(os.path.join(streams, "Game", "a.txt"), "wb").write(b"main data")
        open(os.path.join(streams, "Game", "a.txt") + ":extra", "wb").write(b"stream data" * 1000)
        out_dir = os.path.join(work, "rar-streams")
        os.makedirs(out_dir)
        subprocess.run([RAR, "a", "-ep1", "-r", "-y", "-idq", "-os", os.path.join(out_dir, "S.rar"), os.path.join(streams, "Game")],
                       check=True, capture_output=True)
        d = os.path.join(work, "rar-out8")
        code, out = run("run", os.path.join(out_dir, "S.rar"), d)
        assert code == 0 and "done" in out, out
        assert open(os.path.join(d, "Game", "a.txt"), "rb").read() == b"main data"
        ok("RAR with NTFS streams")

        vols = make_rar("rar-solid", "-v4m", "-s")
        d = os.path.join(work, "rar-out3")
        code, out = run("run", vols[0], d, "--stop-after", "4")
        assert code == 3, out
        assert all(os.path.exists(v) for v in vols), out   # plenty of room: nothing deleted, so it can resume
        code, out = run("run", vols[0], d)
        assert code == 0 and "done" in out and out.count("ok   ") == 4, out
        expect_tree(d, rar_expected)
        ok("a solid RAR with room keeps its volumes until the end, so it can resume")

        vols = make_rar("rar-gap", "-v4m")
        os.rename(vols[2], vols[2] + ".away")
        sizes = [os.path.getsize(v) for v in vols if os.path.exists(v)]
        code, out = run("run", vols[0], os.path.join(work, "rar-out4"))
        assert code == 1 and os.path.basename(vols[2]) in out and "missing" in out, out
        assert [os.path.getsize(v) for v in vols if os.path.exists(v)] == sizes
        ok("a RAR with a volume missing is refused untouched")

        def rar_password_flow(vols, d, exp, right, wrong, names=False):
            """An encrypted RAR: the plan says what it needs, a missing or wrong password stops a run
            with every volume still in place, and the right one extracts it all. `names` is for
            encrypted file names, which can't be listed without the password."""
            sizes = {v: os.path.getsize(v) for v in vols}
            if names:
                code, out = run("plan", vols[0], d)
                assert code == 1 and "This RAR is password protected." in out, out
                assert "encrypted=1 passwordOk=0 badPassword=0 name=Game.rar" in out, out
                code, out = run("plan", vols[0], d, env=pw_env(wrong))
                assert code == 1 and "The password is wrong." in out, out
                assert "encrypted=1 passwordOk=0 badPassword=1 name=Game.rar" in out, out
            else:
                code, out = run("plan", vols[0], d)
                assert code == 0 and "encrypted=1 passwordOk=0 badPassword=0" in out and "problems=0" in out, out
                code, out = run("plan", vols[0], d, env=pw_env(wrong))
                assert code == 0 and "encrypted=1 passwordOk=0 badPassword=1" in out, out
            code, out = run("plan", vols[0], d, env=pw_env(right))
            assert code == 0 and "encrypted=1 passwordOk=1 badPassword=0" in out and "problems=0" in out, out
            code, out = run("run", vols[0], d)
            assert code == 1 and "This RAR is password protected." in out, out
            code, out = run("run", vols[0], d, env=pw_env(wrong))
            assert code == 1 and "The password is wrong." in out, out
            assert {v: os.path.getsize(v) for v in vols if os.path.exists(v)} == sizes, out
            assert not os.path.exists(d) and not [f for f in os.listdir(os.path.dirname(vols[0])) if f.endswith(".zerozip")], out
            code, out = run("run", vols[0], d, env=pw_env(right))
            assert code == 0 and out.strip().endswith("done"), out
            expect_tree(d, exp)
            assert not any(os.path.exists(v) for v in vols)

        vols = make_rar("rar-pw-vols", "-v4m", "-p" + secret)
        rar_password_flow(vols, os.path.join(work, "rar-pw-out1"), rar_expected, secret, "nope")
        vols = make_rar("rar-pw-one", "-p" + secret)
        rar_password_flow(vols, os.path.join(work, "rar-pw-out2"), rar_expected, secret, "nope")
        ok("RAR with encrypted files, in volumes and in one file: right password extracts it, wrong or none leaves it untouched")

        vols = make_rar("rar-pw-names", "-v4m", "-hp" + secret)
        rar_password_flow(vols, os.path.join(work, "rar-pw-out3"), rar_expected, secret, "nope", names=True)
        vols = make_rar("rar-pw-names1", "-hp" + secret)
        rar_password_flow(vols, os.path.join(work, "rar-pw-out4"), rar_expected, secret, "nope", names=True)
        ok("RAR with encrypted file names can't be listed without the password, and extracts with it")

        vols = make_rar("rar-pw-solid", "-v4m", "-s", "-p" + secret)
        code, out = run("plan", vols[0], os.path.join(work, "rar-pw-out5"), env=pw_env("nope"))
        assert code == 0 and "encrypted=1 passwordOk=0 badPassword=1" in out, out
        code, out = run("run", vols[0], os.path.join(work, "rar-pw-out5"), env=pw_env("nope"))
        assert code == 1 and "The password is wrong." in out and all(os.path.exists(v) for v in vols), out
        code, out = run("run", vols[0], os.path.join(work, "rar-pw-out5"), env=pw_env(secret))
        assert code == 0 and "done" in out, out
        expect_tree(os.path.join(work, "rar-pw-out5"), rar_expected)
        ok("a solid RAR with a password")

        # WinRAR 7 can't make RAR 4 archives (-ma4 is gone), so RAR4's password path isn't covered here.


        vols = make_rar("rar-pw-resume", "-v4m", "-p" + secret)
        d = os.path.join(work, "rar-pw-out7")
        code, out = run("run", vols[0], d, "--stop-after", "3", env=pw_env(secret))
        assert code == 3 and "stopped" in out, out
        left = [v for v in vols if os.path.exists(v)]
        assert left and len(left) < len(vols), left
        sizes = [os.path.getsize(v) for v in left]
        code, out = run("run", left[0], d)
        assert code == 1 and "This RAR is password protected." in out and [os.path.getsize(v) for v in left] == sizes, out
        code, out = run("plan", left[0], env=pw_env(secret))
        assert "resuming=1" in out and "encrypted=1 passwordOk=1" in out, out
        code, out = run("run", left[0], d, env=pw_env(secret))
        assert code == 0 and "done" in out, out
        expect_tree(d, rar_expected)
        ok("an encrypted RAR stopped partway resumes with the password")

        vols = make_rar("rar-blake", "-v4m", "-htb")
        d = os.path.join(work, "rar-out6")
        code, out = run("run", vols[0], d)
        assert code == 0 and "done" in out, out
        expect_tree(d, rar_expected)
        ok("RAR with BLAKE2 checksums")

        existing_rar_tests(work, ok)
        resume_data_rar_tests(work, ok)

    shutil.rmtree(work, ignore_errors=True)
    print("\n%d groups passed" % passed)


if __name__ == "__main__":
    main()
