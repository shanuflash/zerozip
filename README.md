# ZeroZip

Extract huge zip and RAR files on a nearly full drive.

A normal unzip needs free space for everything inside the zip, while the zip itself still sits on the drive. A 100 GB game zip needs roughly another 115 GB free. ZeroZip gives the zip's space back while it extracts, so it needs only about the difference between the unpacked size and the zip, plus room for one file.

## Download

[`ZeroZip-<version>-setup.exe`](https://github.com/shanuflash/zerozip/releases/latest), the installer in the latest release. Run it, then drop a zip on the window or on the exe. It installs ZeroZip for all users in `C:\Program Files\ZeroZip`, adds a Start menu entry, and asks for admin once. The file name carries the version, so take the one under "Assets" on the release page.

Or with winget:

```
winget install shanuflash.ZeroZip
```

The installer isn't code-signed yet, so Windows SmartScreen may warn the first time: choose "More info", then "Run anyway".

New versions are installed over the old one by running their installer; settings are kept.

## Updating from 1.x

Version 1 was a single exe you ran from wherever you kept it. Run the 2.0 installer and it takes over:

- the old right-click entry is removed and, if you tick the box, put back pointing at the installed ZeroZip;
- the old copies in `%LOCALAPPDATA%\Programs\ZeroZip` are deleted, and so is a per-user Start menu shortcut to the old exe;
- your settings are kept.

The old `ZeroZip.exe` itself is not touched, since the installer doesn't know where else you use it. Setup tells you where it was, and you can delete it. If Setup is approved by a different admin account than yours, it changes that account's settings and right-click entry instead.

## Uninstalling

Use **Settings > Apps > Installed apps**, or run `unins000.exe` in the install folder. Uninstalling removes the program files, the Start menu entry and the right-click entry (for every user on Windows 11), plus the settings and `%LOCALAPPDATA%\ZeroZip` of the account that runs it. The `.zerozip` resume files next to your archives are left alone.

## Resuming and notifications

A stopped or interrupted job is listed on the first screen with a **Resume** button. The list is kept on your PC in `HKCU\Software\ZeroZip\Unfinished`, holds only archive paths and start times (none on network drives), and is removed on uninstall with the rest of the settings.

If a job finishes or fails while ZeroZip is in the background, it flashes its taskbar button and shows a Windows notification. Space pauses and resumes.

## Right-click menu

The switch on the first screen adds **Extract with ZeroZip** to the right-click menu of zip files and split zips (any part on Windows 11, the first part on Windows 10), for your Windows account only. It sits next to WinRAR or 7-Zip without changing which app opens zips.

- **Windows 11:** the entry is at the top of the menu. Windows only allows that for an app package, so ZeroZip comes with a small one (`assets/package`, installed as `ZeroZip.msix`) that points Explorer at `ZeroZipShell.dll` in the install folder. The package isn't signed, so adding it takes admin: the installer's box does it as part of setup, and the switch on the first screen asks once. Turning it off doesn't.
- **Windows 10:** the entry is a plain registry entry, with no admin needed.

The installer's "Add 'Extract with ZeroZip' to the right-click menu" box, which is ticked by default, turns the switch on. Updating ZeroZip keeps the entry as it was.

## Updates

ZeroZip checks when it opens, a second or two after the window shows, and then once a day while it stays open, by asking GitHub for the latest release (one HTTPS request to `api.github.com`). The request carries no information about you or your PC, only the usual network address and the name `ZeroZip-update-check`. Nothing is sent when you turn the check off.

The **Updates** row on the first screen shows what it is doing: "Version x.y.z · checking for updates…", then "up to date" or "couldn't check". If the release is newer, ZeroZip downloads its setup to `%LOCALAPPDATA%\ZeroZip\Updates` ("Downloading x.y.z · 45%" with a thin progress bar), checks it ("Checking x.y.z…"), and the row says "x.y.z is ready". Nothing is installed until you press **Update**, which runs the setup (it asks for admin) and restarts ZeroZip. Nothing is checked, downloaded or installed while a zip is being extracted.

- **Turn it off:** the switch on the Updates row. That also deletes a downloaded update. The setting is `CheckUpdates` (0 or 1) in `HKCU\Software\ZeroZip`.
- **How it's verified:** a download is kept only if all of these hold, and otherwise it is deleted and nothing is installed:
  1. its SHA-256 is the digest GitHub lists for the file;
  2. its signature (`ZeroZip-<version>-setup.exe.sig`, ECDSA P-256 over the file's SHA-256) matches the public key built into ZeroZip, so a file from anywhere else is refused even with a matching digest;
  3. the version inside the setup is the release's version.

  The hash and signature are checked again right before the setup starts.

Releases are signed with `tools/sign-release.ps1` (Windows PowerShell, nothing to install). `-NewKey <path>` makes the key pair and prints the public key for `src/update.cpp`; `-Sign <file> -Key <path>` writes `<file>.sig`. The private key stays out of the repo.

## How it works

A zip stores its files one after another, with an index at the end. ZeroZip:

1. Reads the index and saves a copy of it next to the zip (`<name>.zip.zerozip`, hidden), so a stopped run can resume.
2. Extracts the **last** file in the zip and checks its CRC-32 as it is written.
3. Flushes the file to disk, and only then cuts that file's data off the end of the zip. The drive gets the space back immediately.
4. Repeats, working towards the front, until the zip is empty. Then it deletes the zip.

Files that are already in the destination folder, for example from a WinRAR run that ran out of space, are CRC-checked and kept instead of being written again. Ones that don't match are replaced. The plan says so before you start, and **Keep the old files** renames them instead (`config (old).ini`).

### Split zips

Zips that come in parts work the same way, opened from any of their parts:

- **Split**, as 7-Zip makes them: `Game.zip.001`, `Game.zip.002`, …, which is one zip cut into pieces.
- **Spanned**, as WinZip and WinRAR make them: `Game.z01`, `Game.z02`, …, `Game.zip`.

ZeroZip reads the parts as one zip. As the cut moves back past the start of a part, that part is deleted, so the parts disappear one by one from the last. The resume data sits next to the first part, which goes last. A set with a part missing is refused before anything is touched, naming the missing part where it can.

Before starting, ZeroZip simulates the whole run against your actual free space and shows:
- the lowest point free space will reach,
- how much will be free at the end,
- whether a regular unzip would even fit.

It refuses to start if free space would drop below a 1 GB safety floor.

### Files bigger than the free space

When a single file won't fit, and the zip and the folder are on the same NTFS or ReFS drive, ZeroZip extracts that file in **hole-punch mode**. It marks the zip as a sparse file and frees the file's compressed data in 64 MB steps as it is decompressed, using only data that has already been written and flushed.

The trade-off is that the file's CRC can only be checked once its data is already gone. ZeroZip lists these files before you start and warns in the confirm step:

- If one fails its check, or the PC loses power while it is being extracted, that one file is lost. ZeroZip says which one, skips it on the next run, carries on with the rest, and says so again at the end.
- A stop during such a file takes effect once the file is finished.

FAT32 and exFAT drives can't free part of a file, so there the biggest file has to fit whole.

In an encrypted zip, ZeroZip first decrypts and checks one whole small file (up to 256 MB) with the password, so a wrong password can't cost a file. ZipCrypto's own password check is only one byte, so a ZipCrypto zip with no file small enough for that is never extracted in this mode.

## Safety

- A file of your own in the folder is only replaced when the plan has said so, and with **Keep the old files** it is renamed, never deleted.
- A file's data is only removed from the zip after the file has been written, CRC-checked and flushed to disk. Hole-punch mode, above, is the one exception, and it is shown before you start.
- New files are written as `*.zzpart`, then renamed into place and the folder is flushed. A finished `.zzpart` left behind by a crash is recovered on the next run.
- Stopping, closing the window, a crash or a power cut leave a resumable state. Open the zip again and ZeroZip picks up where it stopped, in the same folder.
- The resume data is tied to the zip file itself. A new download that reuses the old name starts fresh instead of being cut using the old zip's layout.
- A password is checked before anything is removed, and is never saved: not in the resume data, not in a log. Resuming asks for it again.
- Before anything is touched, ZeroZip checks every entry and refuses the zip if any would fail partway:
  - unsupported compression or encryption;
  - unsafe paths such as `..`;
  - names too long for Windows;
  - a file and a folder with the same name;
  - files over 4 GB on FAT32;
  - entries whose data overlaps.
- Paths are cleaned up: Windows reserved names (`CON`, `NUL`, …) and invalid characters are renamed. Names that differ only in case get a numbered copy (`readme (2)`) instead of overwriting each other.

**The zip is consumed.** When ZeroZip finishes, the zip is gone. Keep a copy elsewhere if you need it.

## Supported archives

| | |
|---|---|
| Compression | Store, Deflate, Zstandard |
| Sizes | ZIP64 (files and archives over 4 GB) |
| Parts | split (`.zip.001`, …) and spanned (`.z01`, …, `.zip`) |
| Names | UTF-8, legacy code-page names, Info-ZIP Unicode path extra |
| Passwords | zips with ZipCrypto (the traditional zip password) or WinZip AES (128, 192 and 256 bit); RARs with encrypted files or encrypted file names |
| Not supported | Deflate64, BZip2, LZMA, XZ, PPMd, PKWARE strong encryption, self-extractors |
| RAR | RAR 4 and 5, in one file or in parts, solid or not |

## RAR

RAR archives are read with the official UnRAR code, front to back, so their space comes back a volume at a time:

- **In parts** (`Game.part01.rar`, … or the old `Game.rar`, `Game.r00`, …): each volume is deleted once every file with data in it is written, checked and flushed. Free space dips by about one volume, plus the file being written. Any volume opens the set, and a stopped run resumes from the first volume left.
- **In one file**: it's only deleted at the end, so its files have to fit next to it. The plan shows whether they do.
- **Solid** RARs can only be read from their start. ZeroZip keeps their volumes until the space is actually needed, so with room to spare a solid RAR stops and resumes like any other. When it has to delete one, it says so before starting, and from then on it can be paused but not stopped.

A RAR with encrypted file names can't be listed without its password. Links inside a RAR aren't supported, and are refused before anything is touched. NTFS streams stored in a RAR aren't kept.

## Requirements

Windows 10 or 11 (x64). The installer is about 2.5 MB; ZeroZip.exe itself is about 1 MB.

The window is drawn natively with Direct2D and DirectWrite, in ZeroZip's own dark look with the Geist fonts built in. It looks the same on Windows 10 and 11.

Measured on Windows 11, it uses about 10–14 MB of private memory and no CPU while idle, and about 23 MB while extracting.

Not done yet: screen readers can't read the window, and High Contrast themes aren't followed.

## Building

Needs Visual Studio 2022 or newer with the C++ desktop workload, which includes the Windows SDK (for `makeappx`, which packs the right-click menu package). The installer also needs [Inno Setup](https://jrsoftware.org/isinfo.php) 6.7 or newer.

```bat
build.bat          :: builds ZeroZip.exe
build.bat test     :: builds the engine test driver, build\zztest.exe
build.bat setup    :: builds everything, then the installer, build\ZeroZip-<version>-setup.exe
build.bat setup prebuilt   :: only the installer, from the ZeroZip.exe, build\ZeroZipShell.dll and build\ZeroZip.msix already built (for signed files)
```

Tests, which need Python 3 with `pip install zstandard`:

```bat
build.bat test
python tests\run_tests.py
```

Test switches, read from the environment:

| Variable | Effect |
|---|---|
| `ZEROZIP_TEST_PUNCH_OVER=<bytes>` | Files at least this big use hole-punch mode, so it can be tested on a drive with plenty of space. |
| `ZEROZIP_TEST_PASSWORD=<text>` | The password `zztest` gives to `plan` and `run`. |
| `ZEROZIP_UPDATE_API=<url>` | Where the update check looks instead of GitHub, e.g. `http://127.0.0.1:8000`, which serves `/repos/shanuflash/zerozip/releases/latest` and `/releases/download/<tag>/<file>`. Plain http is accepted for 127.0.0.1 and localhost only. Downloads still have to pass the signature check. |
| `ZEROZIP_UPDATE_DELAY_MS=<ms>` | The first check this long after start (default 1500). |
| `ZEROZIP_UPDATE_LOG=<file>` | Appends what the updater did and why it refused something. |

The three `ZEROZIP_UPDATE_*` switches, and the updater itself, are off when ZeroZip runs as administrator.

`tests/make_e2e_zip.py` builds a game-like zip, about 2.4 GB with `--big`, for trying the app by hand.

## Layout

```
src/engine.*      zip and RAR reading, space planning, extract + truncate / hole punching
src/zipcrypt.*    ZipCrypto and WinZip AES decryption (Windows CNG)
src/gfx.*         Direct2D / DirectWrite drawing in the ZeroZip style, with the embedded fonts
src/main.cpp      the window, its screens and input, and the engine on a worker thread
src/shell.cpp     ZeroZipShell.dll, the Windows 11 right-click entry
installer/        the Inno Setup script for the installer
src/update.*      the daily update check, the download and its verification, starting the setup
tools/            sign-release.ps1, which signs release setups
third_party/      zstd (decoder), miniz (inflate) and UnRAR
tests/            engine tests
assets/           the icon, the script that draws it, the fonts, and the menu package
```

## Credits

- [Zstandard](https://github.com/facebook/zstd) (BSD)
- [UnRAR](https://www.rarlab.com/rar_add.htm) by Alexander Roshal, under its own license: "UnRAR source code may be used in any software to handle RAR archives without limitations free of charge, but cannot be used to develop RAR (WinRAR) compatible archiver and to re-create RAR compression algorithm, which is proprietary. Distribution of modified UnRAR source code in separate form or as a part of other software is permitted, provided that full text of this paragraph, starting from "UnRAR source code" words, is included in license, or in documentation if license is not available, and in source code comments of resulting package."
- [miniz](https://github.com/richgel999/miniz) (MIT)
- [Geist](https://vercel.com/font) and Geist Mono fonts (SIL OFL 1.1)

Their licenses are next to each in `third_party/` and `assets/fonts/`.
