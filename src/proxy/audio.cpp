// Test mode: mute this process' audio sessions (in addition to -nosound),
// so nothing is ever heard during automated runs.
#include "state.h"
#include "log.h"
#include <mmdeviceapi.h>
#include <audiopolicy.h>

namespace r6v2 {

static int MuteOwnSessions() {
    int muted = 0;
    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                reinterpret_cast<void**>(&en))))
        return -1;
    IMMDeviceCollection* devs = nullptr;
    if (SUCCEEDED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &devs))) {
        UINT n = 0;
        devs->GetCount(&n);
        for (UINT i = 0; i < n; ++i) {
            IMMDevice* dev = nullptr;
            if (FAILED(devs->Item(i, &dev))) continue;
            IAudioSessionManager2* mgr = nullptr;
            if (SUCCEEDED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&mgr)))) {
                IAudioSessionEnumerator* se = nullptr;
                if (SUCCEEDED(mgr->GetSessionEnumerator(&se))) {
                    int c = 0;
                    se->GetCount(&c);
                    for (int k = 0; k < c; ++k) {
                        IAudioSessionControl* ctl = nullptr;
                        if (FAILED(se->GetSession(k, &ctl))) continue;
                        IAudioSessionControl2* ctl2 = nullptr;
                        if (SUCCEEDED(ctl->QueryInterface(__uuidof(IAudioSessionControl2), reinterpret_cast<void**>(&ctl2)))) {
                            DWORD pid = 0;
                            ctl2->GetProcessId(&pid);
                            if (pid == GetCurrentProcessId()) {
                                ISimpleAudioVolume* vol = nullptr;
                                if (SUCCEEDED(ctl->QueryInterface(__uuidof(ISimpleAudioVolume), reinterpret_cast<void**>(&vol)))) {
                                    BOOL m = FALSE;
                                    vol->GetMute(&m);
                                    if (!m) { vol->SetMute(TRUE, nullptr); ++muted; }
                                    vol->Release();
                                }
                            }
                            ctl2->Release();
                        }
                        ctl->Release();
                    }
                    se->Release();
                }
                mgr->Release();
            }
            dev->Release();
        }
        devs->Release();
    }
    en->Release();
    return muted;
}

// Mutes this process' default audio session on every output device before the game opens audio,
// so not even the first frames of the intro movies are heard (the per-session loop below catches
// streams that use their own session).
static int MuteDefaultSessions() {
    int muted = 0;
    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                reinterpret_cast<void**>(&en))))
        return -1;
    IMMDeviceCollection* devs = nullptr;
    if (SUCCEEDED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &devs))) {
        UINT n = 0;
        devs->GetCount(&n);
        for (UINT i = 0; i < n; ++i) {
            IMMDevice* dev = nullptr;
            if (FAILED(devs->Item(i, &dev))) continue;
            IAudioSessionManager* mgr = nullptr;
            if (SUCCEEDED(dev->Activate(__uuidof(IAudioSessionManager), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&mgr)))) {
                ISimpleAudioVolume* vol = nullptr;
                if (SUCCEEDED(mgr->GetSimpleAudioVolume(nullptr, FALSE, &vol)) && vol) {
                    if (SUCCEEDED(vol->SetMute(TRUE, nullptr))) ++muted;
                    vol->Release();
                }
                mgr->Release();
            }
            dev->Release();
        }
        devs->Release();
    }
    en->Release();
    return muted;
}

static DWORD WINAPI MuteThread(LPVOID) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    Log("audio: default session muted on %d device(s)", MuteDefaultSessions());
    // Sessions appear when the game (or Bink) opens audio; keep checking for the life of the process.
    for (int i = 0;; ++i) {
        int m = MuteOwnSessions();
        if (m > 0) Log("audio: muted %d session(s) of this process", m);
        Sleep(i < 60 ? 500 : 2000);
    }
}

void StartMuteThread() {
    HANDLE t = CreateThread(nullptr, 0, MuteThread, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
}

} // namespace r6v2
