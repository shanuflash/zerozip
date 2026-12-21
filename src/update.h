// ZeroZip's self-updater. A moment after it starts, and then once a day while it stays open, a worker
// thread asks GitHub for the latest release and, if it is newer, downloads its setup and signature to
// %LOCALAPPDATA%\ZeroZip\Updates and verifies them. The window shows the state live (checking,
// downloading with a percentage, verifying, ready with an Update button) and starts the install.
// Everything here is called on the UI thread; the network work never is.
// In an elevated process none of it does anything: no checks, downloads, deletions or installs.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <string>

namespace upd {

constexpr UINT kMsgResult = WM_APP + 40;    // a check finished: lParam is the result, handed to OnResult
constexpr UINT kMsgInstall = WM_APP + 41;   // starting the setup finished: wParam is handed to OnInstall
constexpr UINT kMsgProgress = WM_APP + 42;  // the worker's state or download percentage changed: repaint
constexpr UINT_PTR kTimer = 0x5A01;         // the check timer; WM_TIMER with this id goes to OnTimer

// Reads the CheckUpdates setting, cleans up old downloads and schedules the first check.
void Init(HWND hwnd);

// True while a run is extracting: nothing is checked, downloaded or installed then.
void SetExtracting(bool extracting);

bool On();                 // the CheckUpdates setting
void SetOn(bool on);       // turns it on or off; off also forgets a downloaded update
bool Checking();           // a check or download is going on
bool Ready();              // a newer version is downloaded and verified
bool Installing();         // the setup is being started (ZeroZip is about to close)
std::wstring ReadyVersion();   // "2.1.0" while Ready()
std::wstring Caption();        // the line under "Updates" on the home screen
bool Downloading();            // a download is going on and its size is known: Percent() is meaningful
int Percent();                 // 0..100 of the download so far

// The registered window message a ZeroZip window answers with nonzero while it is extracting or
// reading a zip; the updater asks other windows with it before starting the setup.
UINT BusyMessage();

void OnTimer();
void OnResult(LPARAM result);
void OnProgress();         // kMsgProgress: repaints
void StartInstall();       // checks the download again, asks other ZeroZip windows to close, runs its setup
                           // (which elevates itself and relaunches ZeroZip as the user)
bool OnInstall(WPARAM outcome);   // true when the setup is running and the app should close

}  // namespace upd
