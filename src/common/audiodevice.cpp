#include "audiodevice.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <ksmedia.h>
#include <functiondiscoverykeys_devpkey.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "log.h"

#pragma comment(lib, "ole32.lib")

namespace {

#if defined(_WIN64)
#define FMOD_CALL
const wchar_t kEventDll[] = L"fmod_event64.dll";
const wchar_t kExDll[] = L"fmodex64.dll";
const char kExDllName[] = "fmodex64.dll";
const char kUpdateName[] = "?update@System@FMOD@@QEAA?AW4FMOD_RESULT@@XZ";
#else
#define FMOD_CALL __stdcall
const wchar_t kEventDll[] = L"fmod_event.dll";
const wchar_t kExDll[] = L"fmodex.dll";
const char kExDllName[] = "fmodex.dll";
const char kUpdateName[] = "?update@System@FMOD@@QAG?AW4FMOD_RESULT@@XZ";
#endif

// FMOD::System::update is a member function: `this` comes first (x86: on the stack, __stdcall; x64: rcx). The C
// functions take the same pointer (FMOD_SYSTEM* is the System object).
typedef int(FMOD_CALL* UpdateFn)(void* system);
typedef int(FMOD_CALL* GetIntFn)(void* system, int* value);
typedef int(FMOD_CALL* SetIntFn)(void* system, int value);
typedef int(FMOD_CALL* GetSoftwareFormatFn)(void* system, int* rate, int* format, int* out_channels, int* in_channels,
                                            int* resampler, int* bits);

UpdateFn g_update = nullptr;
GetIntFn g_get_driver = nullptr;
SetIntFn g_set_driver = nullptr;
GetIntFn g_get_speaker_mode = nullptr;
GetSoftwareFormatFn g_get_software_format = nullptr;

int g_mixer_channels = 0;  // read at the first update (FMOD's mixer is set up by then and never changes)
bool g_described = false;  // audio thread only

// One switch arrives as one notification per role (console, multimedia, and often communications) within a few ms;
// the move waits until they have all come in. A device that fails to open is tried once more a second later.
constexpr uint64_t kSettleMs = 200;
constexpr uint64_t kRetryMs = 1000;
std::atomic<int> g_pending{0};
std::atomic<uint64_t> g_pending_at{0};
int g_retry = 0;  // audio thread only

std::mutex g_lock;
std::wstring g_default_id;   // the default playback device the game's sound was last put on (or started with)
std::string g_default_name;  // its name, UTF-8, for the log
HANDLE g_changed = nullptr;  // set by the notification callback when g_default_id changed (auto-reset)

// A C function of fmodex: plain on x64, decorated on x86 (_NAME@bytes).
FARPROC fmod_proc(HMODULE dll, const char* name) {
    if (FARPROC p = GetProcAddress(dll, name)) return p;
    auto* base = reinterpret_cast<uint8_t*>(dll);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (!dir.VirtualAddress) return nullptr;
    auto* exp = reinterpret_cast<IMAGE_EXPORT_DIRECTORY*>(base + dir.VirtualAddress);
    auto* names = reinterpret_cast<DWORD*>(base + exp->AddressOfNames);
    char want[96];
    const int n = std::snprintf(want, sizeof(want), "_%s@", name);
    for (DWORD i = 0; i < exp->NumberOfNames; ++i) {
        const char* candidate = reinterpret_cast<const char*>(base + names[i]);
        if (std::strncmp(candidate, want, static_cast<size_t>(n)) == 0) return GetProcAddress(dll, candidate);
    }
    return nullptr;
}

// Writes `hook` into a function-pointer slot (an import or a COM table), keeping what was there in *original first:
// another mod's hook in the slot is kept, since ours calls whatever was there.
bool patch_slot(void** slot, void* hook, void** original) {
    DWORD old = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) return false;
    *original = *slot;
    InterlockedExchangePointer(slot, hook);
    VirtualProtect(slot, sizeof(void*), old, &old);
    return true;
}

// ---- keeplayout: FMOD's output opened on the audio thread keeps the mixer's channel count (see audiodevice.h) ----

typedef HRESULT(STDMETHODCALLTYPE* InitializeFn)(IAudioClient*, AUDCLNT_SHAREMODE, DWORD, REFERENCE_TIME,
                                                  REFERENCE_TIME, const WAVEFORMATEX*, LPCGUID);
typedef HRESULT(STDMETHODCALLTYPE* GetMixFormatFn)(IAudioClient*, WAVEFORMATEX**);
typedef HRESULT(STDMETHODCALLTYPE* GetServiceFn)(IAudioClient*, REFIID, void**);
typedef ULONG(STDMETHODCALLTYPE* ReleaseFn)(IUnknown*);
typedef HRESULT(STDMETHODCALLTYPE* GetBufferFn)(IAudioRenderClient*, UINT32, BYTE**);
typedef HRESULT(STDMETHODCALLTYPE* ReleaseBufferFn)(IAudioRenderClient*, UINT32, DWORD);

InitializeFn g_initialize = nullptr;
GetMixFormatFn g_get_mix_format = nullptr;
GetServiceFn g_get_service = nullptr;
ReleaseFn g_render_release = nullptr;
GetBufferFn g_get_buffer = nullptr;
ReleaseBufferFn g_release_buffer = nullptr;
std::atomic<bool> g_layout_hooked{false};

std::atomic<DWORD> g_layout_thread{0};  // the audio thread while it may open FMOD's output, else 0

// The open in progress (audio thread): the device as GetMixFormat really gave it, and whether FMOD was shown the
// mixer's channels instead; what the open did, for the log.
WAVEFORMATEXTENSIBLE g_device{};
bool g_device_shown = false;
int g_opened_channels = 0;  // the device's channels when they differed from the mixer's
bool g_opened_folded = false;

// The folding client: FMOD writes g_src channels, the device takes g_dst.
std::atomic<IAudioClient*> g_fold_client{nullptr};
std::atomic<IAudioRenderClient*> g_fold_render{nullptr};
int g_src = 0, g_dst = 0;
float g_matrix[8][8];  // [device channel][mixer channel]
std::vector<float> g_scratch;
BYTE* g_device_data = nullptr;

bool layout_thread() { return g_layout_thread.load(std::memory_order_acquire) == GetCurrentThreadId(); }

// FMOD's layouts and their channel order: front L/R, centre, LFE, back L/R, side L/R.
DWORD channel_mask(int channels) {
    switch (channels) {
        case 1: return SPEAKER_FRONT_CENTER;
        case 2: return KSAUDIO_SPEAKER_STEREO;
        case 4: return KSAUDIO_SPEAKER_QUAD;
        case 5:
            return SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT | SPEAKER_FRONT_CENTER | SPEAKER_BACK_LEFT |
                   SPEAKER_BACK_RIGHT;
        case 6: return KSAUDIO_SPEAKER_5POINT1;
        case 8: return KSAUDIO_SPEAKER_7POINT1_SURROUND;
        default: return 0;
    }
}

const char* layout_name(int channels) {
    switch (channels) {
        case 1: return "mono";
        case 2: return "stereo";
        case 4: return "quad";
        case 5: return "5.0";
        case 6: return "5.1";
        case 8: return "7.1";
        default: return "another layout";
    }
}

bool is_float32(const WAVEFORMATEX* f) {
    if (f->wBitsPerSample != 32) return false;
    if (f->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) return true;
    return f->wFormatTag == WAVE_FORMAT_EXTENSIBLE && f->cbSize >= 22 &&
           reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(f)->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
}

WAVEFORMATEXTENSIBLE extensible(const WAVEFORMATEX* f) {
    WAVEFORMATEXTENSIBLE x{};
    if (f->wFormatTag == WAVE_FORMAT_EXTENSIBLE && f->cbSize >= 22) {
        std::memcpy(&x, f, sizeof(x));
    } else {
        x.Format = *f;
        x.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
        x.Format.cbSize = 22;
        x.Samples.wValidBitsPerSample = f->wBitsPerSample;
        x.SubFormat = f->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ? KSDATAFORMAT_SUBTYPE_IEEE_FLOAT : KSDATAFORMAT_SUBTYPE_PCM;
    }
    if (x.dwChannelMask == 0) x.dwChannelMask = channel_mask(x.Format.nChannels);  // FMOD leaves it 0
    return x;
}

// How each mixer speaker reaches the device's: where the device has it, as it is; otherwise centre into front left
// and right, back into side (and side into back), and failing that into the front of its side, each at -3 dB; the
// LFE only where the device has one. No overall scaling: the fold keeps the game's loudness (clamped at full scale).
bool build_matrix(DWORD src_mask, int src_n, DWORD dst_mask, int dst_n) {
    DWORD sp[8], dp[8];
    int n = 0;
    for (int b = 0; b < 32; ++b) {
        if (!(src_mask & (1u << b))) continue;
        if (n == 8) return false;
        sp[n++] = 1u << b;
    }
    if (n != src_n) return false;
    n = 0;
    for (int b = 0; b < 32; ++b) {
        if (!(dst_mask & (1u << b))) continue;
        if (n == 8) return false;
        dp[n++] = 1u << b;
    }
    if (n != dst_n) return false;
    std::memset(g_matrix, 0, sizeof(g_matrix));
    auto put = [&](int s, DWORD pos, float c) {
        for (int d = 0; d < dst_n; ++d) {
            if (dp[d] == pos) {
                g_matrix[d][s] += c;
                return true;
            }
        }
        return false;
    };
    const float h = 0.70710678f;
    for (int s = 0; s < src_n; ++s) {
        const DWORD p = sp[s];
        if (put(s, p, 1.0f)) continue;
        switch (p) {
            case SPEAKER_FRONT_LEFT:
            case SPEAKER_FRONT_RIGHT:
                put(s, SPEAKER_FRONT_CENTER, h);
                break;
            case SPEAKER_FRONT_CENTER:
                put(s, SPEAKER_FRONT_LEFT, h);
                put(s, SPEAKER_FRONT_RIGHT, h);
                break;
            case SPEAKER_BACK_LEFT:
            case SPEAKER_SIDE_LEFT: {
                const DWORD twin = p == SPEAKER_BACK_LEFT ? SPEAKER_SIDE_LEFT : SPEAKER_BACK_LEFT;
                if (!put(s, twin, 1.0f) && !put(s, SPEAKER_FRONT_LEFT, h)) put(s, SPEAKER_FRONT_CENTER, 0.5f);
                break;
            }
            case SPEAKER_BACK_RIGHT:
            case SPEAKER_SIDE_RIGHT: {
                const DWORD twin = p == SPEAKER_BACK_RIGHT ? SPEAKER_SIDE_RIGHT : SPEAKER_BACK_RIGHT;
                if (!put(s, twin, 1.0f) && !put(s, SPEAKER_FRONT_RIGHT, h)) put(s, SPEAKER_FRONT_CENTER, 0.5f);
                break;
            }
            default:  // the LFE, and speakers FMOD does not mix for
                break;
        }
    }
    return true;
}

HRESULT STDMETHODCALLTYPE hook_get_mix_format(IAudioClient* self, WAVEFORMATEX** out) {
    const HRESULT hr = g_get_mix_format(self, out);
    if (FAILED(hr) || !out || !*out || !layout_thread() || g_mixer_channels <= 0) return hr;
    WAVEFORMATEX* device = *out;
    g_device = extensible(device);
    g_device_shown = false;
    if (device->nChannels == g_mixer_channels) return hr;
    auto* shown = static_cast<WAVEFORMATEXTENSIBLE*>(CoTaskMemAlloc(sizeof(WAVEFORMATEXTENSIBLE)));
    if (!shown) return hr;
    *shown = g_device;
    shown->Format.nChannels = static_cast<WORD>(g_mixer_channels);
    shown->Format.nBlockAlign = static_cast<WORD>(g_mixer_channels * (shown->Format.wBitsPerSample / 8));
    shown->Format.nAvgBytesPerSec = shown->Format.nSamplesPerSec * shown->Format.nBlockAlign;
    shown->dwChannelMask = channel_mask(g_mixer_channels);
    CoTaskMemFree(device);
    *out = &shown->Format;
    g_device_shown = true;
    return hr;
}

HRESULT STDMETHODCALLTYPE hook_initialize(IAudioClient* self, AUDCLNT_SHAREMODE mode, DWORD flags,
                                          REFERENCE_TIME duration, REFERENCE_TIME period, const WAVEFORMATEX* format,
                                          LPCGUID session) {
    // An open on the audio thread replaces FMOD's client, ours (move_to_default) or one the game makes inside update
    // (Remastered's device-lost callback): the last fold's client is gone, and the new client, which can be given its
    // address, folds only if it is stored again below.
    if (layout_thread()) g_fold_client.store(nullptr, std::memory_order_release);
    if (!layout_thread() || mode != AUDCLNT_SHAREMODE_SHARED || !format || !g_device_shown ||
        format->nChannels == g_device.Format.nChannels) {
        return g_initialize(self, mode, flags, duration, period, format, session);
    }
    g_opened_channels = g_device.Format.nChannels;
    const WAVEFORMATEXTENSIBLE mixer = extensible(format);
    if (is_float32(format) && is_float32(&g_device.Format) &&
        build_matrix(mixer.dwChannelMask, mixer.Format.nChannels, g_device.dwChannelMask, g_device.Format.nChannels)) {
        // The device's own layout, at the rate FMOD mixes in (Windows converts the rate if it differs).
        WAVEFORMATEXTENSIBLE device = g_device;
        device.Format.nSamplesPerSec = format->nSamplesPerSec;
        device.Format.nAvgBytesPerSec = device.Format.nSamplesPerSec * device.Format.nBlockAlign;
        DWORD extra = 0;
        if (device.Format.nSamplesPerSec != g_device.Format.nSamplesPerSec) {
            extra = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
        }
        const HRESULT hr = g_initialize(self, mode, flags | extra, duration, period, &device.Format, session);
        if (SUCCEEDED(hr)) {
            g_src = mixer.Format.nChannels;
            g_dst = device.Format.nChannels;
            g_fold_client.store(self, std::memory_order_release);
            g_opened_folded = true;
        }
        return hr;
    }
    // Another sample format: Windows' channel matrix converts it (quieter: it scales the mix down so it cannot clip).
    return g_initialize(self, mode, flags | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                        duration, period, &mixer.Format, session);
}

ULONG STDMETHODCALLTYPE hook_render_release(IUnknown* self) {
    const ULONG left = g_render_release(self);
    if (left == 0) {
        IAudioRenderClient* gone = reinterpret_cast<IAudioRenderClient*>(self);
        g_fold_render.compare_exchange_strong(gone, nullptr);
    }
    return left;
}

// FMOD's feeder thread: FMOD writes its mix into a buffer of ours, folded into the device's buffer on release.
HRESULT STDMETHODCALLTYPE hook_get_buffer(IAudioRenderClient* self, UINT32 frames, BYTE** data) {
    if (self != g_fold_render.load(std::memory_order_acquire)) return g_get_buffer(self, frames, data);
    const HRESULT hr = g_get_buffer(self, frames, &g_device_data);
    if (FAILED(hr) || !data) {
        g_device_data = nullptr;
        if (data) *data = nullptr;
        return hr;
    }
    const size_t need = static_cast<size_t>(frames) * g_src;
    if (g_scratch.size() < need) g_scratch.resize(need);
    *data = reinterpret_cast<BYTE*>(g_scratch.data());
    return hr;
}

HRESULT STDMETHODCALLTYPE hook_release_buffer(IAudioRenderClient* self, UINT32 frames, DWORD flags) {
    if (self != g_fold_render.load(std::memory_order_acquire)) return g_release_buffer(self, frames, flags);
    if (!(flags & AUDCLNT_BUFFERFLAGS_SILENT) && g_device_data && frames) {
        const float* in = g_scratch.data();
        float* out = reinterpret_cast<float*>(g_device_data);
        const int src = g_src, dst = g_dst;
        for (UINT32 f = 0; f < frames; ++f, in += src, out += dst) {
            for (int d = 0; d < dst; ++d) {
                float v = 0.0f;
                for (int s = 0; s < src; ++s) v += g_matrix[d][s] * in[s];
                out[d] = v > 1.0f ? 1.0f : (v < -1.0f ? -1.0f : v);
            }
        }
    }
    g_device_data = nullptr;
    return g_release_buffer(self, frames, flags);
}

HRESULT STDMETHODCALLTYPE hook_get_service(IAudioClient* self, REFIID iid, void** out) {
    const HRESULT hr = g_get_service(self, iid, out);
    if (SUCCEEDED(hr) && out && *out && iid == __uuidof(IAudioRenderClient) &&
        self == g_fold_client.load(std::memory_order_acquire)) {
        if (!g_get_buffer) {
            void** table = *static_cast<void***>(*out);
            patch_slot(&table[2], reinterpret_cast<void*>(&hook_render_release),
                       reinterpret_cast<void**>(&g_render_release));
            patch_slot(&table[4], reinterpret_cast<void*>(&hook_release_buffer),
                       reinterpret_cast<void**>(&g_release_buffer));
            patch_slot(&table[3], reinterpret_cast<void*>(&hook_get_buffer), reinterpret_cast<void**>(&g_get_buffer));
        }
        if (g_get_buffer && g_release_buffer && g_render_release) {
            g_fold_render.store(static_cast<IAudioRenderClient*>(*out), std::memory_order_release);
        }
    }
    return hr;
}

// The hooks go in IAudioClient's table, which every audio client in the process shares; they act only on the audio
// thread while it may open FMOD's output, and on the render client opened there.
bool install_layout_hooks(IMMDeviceEnumerator* enumerator, HRESULT* failure) {
    IMMDevice* device = nullptr;
    HRESULT hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
    if (FAILED(hr) || !device) {
        IMMDeviceCollection* all = nullptr;  // no default now: any active playback device has the same table
        UINT count = 0;
        if (SUCCEEDED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &all)) && all) {
            if (SUCCEEDED(all->GetCount(&count)) && count > 0) hr = all->Item(0, &device);
            all->Release();
        }
        if (!device) {
            *failure = FAILED(hr) ? hr : E_FAIL;
            return false;
        }
    }
    IAudioClient* client = nullptr;
    hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&client));
    device->Release();
    if (FAILED(hr) || !client) {
        *failure = FAILED(hr) ? hr : E_FAIL;
        return false;
    }
    void** table = *reinterpret_cast<void***>(client);
    const bool ok =
        patch_slot(&table[3], reinterpret_cast<void*>(&hook_initialize), reinterpret_cast<void**>(&g_initialize)) &&
        patch_slot(&table[8], reinterpret_cast<void*>(&hook_get_mix_format),
                   reinterpret_cast<void**>(&g_get_mix_format)) &&
        patch_slot(&table[14], reinterpret_cast<void*>(&hook_get_service), reinterpret_cast<void**>(&g_get_service));
    if (!ok) *failure = HRESULT_FROM_WIN32(GetLastError());
    client->Release();
    return ok;
}

// ---- following the default device ----

// Watch thread only: not from the notification callback, which must not release the last reference to a device.
std::string device_name(IMMDeviceEnumerator* enumerator, const wchar_t* id) {
    std::string out = "(unnamed device)";
    IMMDevice* device = nullptr;
    if (FAILED(enumerator->GetDevice(id, &device)) || !device) return out;
    IPropertyStore* store = nullptr;
    if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &store)) && store) {
        PROPVARIANT value;
        PropVariantInit(&value);
        if (SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &value)) && value.vt == VT_LPWSTR && value.pwszVal) {
            char narrow[256];
            if (WideCharToMultiByte(CP_UTF8, 0, value.pwszVal, -1, narrow, sizeof(narrow), nullptr, nullptr) > 0) {
                out = narrow;
            }
        }
        PropVariantClear(&value);
        store->Release();
    }
    device->Release();
    return out;
}

class DefaultDeviceClient : public IMMNotificationClient {
public:
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }  // one static object, never freed
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IMMNotificationClient)) {
            *out = static_cast<IMMNotificationClient*>(this);
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    // Called on the device list's own thread, which must not be held up: it only notes the new default's id (g_lock is
    // never held across a call that can wait) and wakes the watch thread, which looks its name up and asks for the move.
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR id) override {
        // The communications role is for voice chat programs; the game's device is the console/multimedia default.
        if (flow != eRender || (role != eConsole && role != eMultimedia)) return S_OK;
        bool none_now = false;
        {
            std::lock_guard<std::mutex> lock(g_lock);
            if (!id) {
                // No playback device left: nothing to move to. The next one to appear becomes the default and comes
                // here.
                none_now = !g_default_id.empty();
                g_default_id.clear();
            } else if (g_default_id != id) {
                g_default_id = id;
                SetEvent(g_changed);
            }
        }
        if (none_now) LOG_INFO("Audio: no default playback device now (the game's sound waits for one)");
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }
};
DefaultDeviceClient g_client;

// On the audio thread, with the layout hooks acting for it.
void move_to_default(void* system) {
    std::string name;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        name = g_default_name;
    }
    int driver = -1;
    const int got = g_get_driver(system, &driver);
    if (got != 0 || driver != 0) {
        LOG_INFO("Audio: the default playback device is now %s; the game's sound stays where it is (it plays on FMOD "
                 "driver %d, not the default; result %d)", name.c_str(), driver, got);
        return;
    }
    g_opened_channels = 0;
    g_opened_folded = false;
    g_device_shown = false;
    g_fold_client.store(nullptr, std::memory_order_relaxed);
    const uint64_t start = GetTickCount64();
    const int result = g_set_driver(system, 0);
    const unsigned long long took = GetTickCount64() - start;
    if (result == 0) {
        g_retry = 0;
        char layout[128] = "";
        if (g_opened_channels) {
            std::snprintf(layout, sizeof(layout), "; its %s mixed into the device's %s%s", layout_name(g_mixer_channels),
                          layout_name(g_opened_channels), g_opened_folded ? "" : " by Windows");
        }
        LOG_INFO("Audio: the default playback device is now %s; the game's sound moved to it (%llu ms%s)", name.c_str(),
                 took, layout);
    } else if (g_retry == 0) {
        g_retry = 1;
        LOG_INFO("Audio: the default playback device is now %s, but FMOD could not open it (setDriver result %d); "
                 "trying again in a second", name.c_str(), result);
        g_pending_at.store(GetTickCount64() + kRetryMs - kSettleMs, std::memory_order_relaxed);
        g_pending.store(1, std::memory_order_release);
    } else {
        g_retry = 0;
        LOG_ERROR("Audio: the default playback device is now %s, but FMOD could not open it (setDriver result %d); the "
                  "game's sound comes back when another default is set", name.c_str(), result);
    }
}

int FMOD_CALL hook_update(void* system) {
    if (!g_described) {
        // FMOD's mixer is set up before the first update and keeps its layout for good.
        g_described = true;
        int rate = 0, format = 0, out_ch = 0, in_ch = 0, resampler = 0, bits = 0, speakers = -1;
        g_get_software_format(system, &rate, &format, &out_ch, &in_ch, &resampler, &bits);
        g_get_speaker_mode(system, &speakers);
        g_mixer_channels = out_ch;
        LOG_INFO("Audio: the game mixes %s (%d channels, FMOD speaker mode %d) at %d Hz", layout_name(out_ch), out_ch,
                 speakers, rate);
    }
    // FMOD may open its output in update too (Remastered calls setDriver(0) from its system callback when a device is
    // lost): those opens keep the mixer's layout as well.
    if (g_layout_hooked.load(std::memory_order_acquire)) {
        g_layout_thread.store(GetCurrentThreadId(), std::memory_order_release);
    }
    if (g_pending.load(std::memory_order_acquire) != 0 &&
        static_cast<int64_t>(GetTickCount64() - g_pending_at.load(std::memory_order_relaxed)) >=
            static_cast<int64_t>(kSettleMs) &&
        g_pending.exchange(0) != 0) {
        move_to_default(system);
    }
    const int result = g_update(system);
    g_layout_thread.store(0, std::memory_order_release);
    return result;
}

DWORD WINAPI watch_thread(void*) {
    // The notifications need COM's multithreaded apartment alive for as long as the game runs: this thread keeps it.
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {
        LOG_ERROR("Audio: COM could not start; FollowDefaultAudioDevice is off");
        return 0;
    }
    IMMDeviceEnumerator* enumerator = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                reinterpret_cast<void**>(&enumerator))) ||
        !enumerator) {
        LOG_ERROR("Audio: the device list is not available; FollowDefaultAudioDevice is off");
        return 0;
    }
    HRESULT why = S_OK;
    if (install_layout_hooks(enumerator, &why)) {
        g_layout_hooked.store(true, std::memory_order_release);
    } else {
        LOG_ERROR("Audio: the speaker-layout hooks could not be set (0x%08lX); the game's sound can move only to devices "
                  "with the layout it started with", static_cast<unsigned long>(why));
    }
    std::wstring start_id;
    std::string start_name;
    IMMDevice* device = nullptr;
    if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device)) && device) {
        LPWSTR id = nullptr;
        if (SUCCEEDED(device->GetId(&id)) && id) {
            start_id = id;
            start_name = device_name(enumerator, id);
            CoTaskMemFree(id);
        }
        device->Release();
    }
    {
        std::lock_guard<std::mutex> lock(g_lock);
        g_default_id = start_id;
        g_default_name = start_name;
    }
    g_changed = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_changed || FAILED(enumerator->RegisterEndpointNotificationCallback(&g_client))) {
        LOG_ERROR("Audio: could not ask for device changes; FollowDefaultAudioDevice is off");
        return 0;
    }
    LOG_INFO("FollowDefaultAudioDevice: the game's sound follows the Windows default playback device (now %s)",
             start_id.empty() ? "none" : start_name.c_str());
    // Each new default: its name for the log, then the move, on the audio thread's next update after kSettleMs. A
    // newer default noted meanwhile has set the event again and comes round next.
    for (;;) {
        WaitForSingleObject(g_changed, INFINITE);
        std::wstring id;
        {
            std::lock_guard<std::mutex> lock(g_lock);
            id = g_default_id;
        }
        if (id.empty()) continue;
        const std::string name = device_name(enumerator, id.c_str());
        {
            std::lock_guard<std::mutex> lock(g_lock);
            if (g_default_id != id) continue;
            g_default_name = name;
        }
        g_pending_at.store(GetTickCount64(), std::memory_order_relaxed);
        g_pending.store(1, std::memory_order_release);
    }
}

// The import slot of FMOD::System::update in fmod_event's table: found by name, else by the address it holds.
void** find_update_slot(HMODULE event_dll, void* update) {
    auto* base = reinterpret_cast<uint8_t*>(event_dll);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return nullptr;
    for (auto* desc = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); desc->Name; ++desc) {
        if (_stricmp(reinterpret_cast<const char*>(base + desc->Name), kExDllName) != 0) continue;
        auto* slots = reinterpret_cast<void**>(base + desc->FirstThunk);
        auto* names = desc->OriginalFirstThunk ? reinterpret_cast<IMAGE_THUNK_DATA*>(base + desc->OriginalFirstThunk)
                                               : nullptr;
        for (size_t i = 0; slots[i]; ++i) {
            if (names && !IMAGE_SNAP_BY_ORDINAL(names[i].u1.Ordinal)) {
                auto* by_name = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names[i].u1.AddressOfData);
                if (std::strcmp(reinterpret_cast<const char*>(by_name->Name), kUpdateName) == 0) return &slots[i];
            } else if (slots[i] == update) {
                return &slots[i];
            }
        }
    }
    return nullptr;
}

}  // namespace

bool audiodevice_install(bool follow) {
    if (!follow) {
        LOG_INFO("FollowDefaultAudioDevice: false (the game's sound stays on the device it started with)");
        return true;
    }
    HMODULE event_dll = GetModuleHandleW(kEventDll);
    HMODULE ex_dll = GetModuleHandleW(kExDll);
    if (!event_dll || !ex_dll) {
        LOG_ERROR("FollowDefaultAudioDevice: the game's sound libraries are not loaded; off");
        return false;
    }
    void* update = reinterpret_cast<void*>(GetProcAddress(ex_dll, kUpdateName));
    g_get_driver = reinterpret_cast<GetIntFn>(fmod_proc(ex_dll, "FMOD_System_GetDriver"));
    g_set_driver = reinterpret_cast<SetIntFn>(fmod_proc(ex_dll, "FMOD_System_SetDriver"));
    g_get_speaker_mode = reinterpret_cast<GetIntFn>(fmod_proc(ex_dll, "FMOD_System_GetSpeakerMode"));
    g_get_software_format = reinterpret_cast<GetSoftwareFormatFn>(fmod_proc(ex_dll, "FMOD_System_GetSoftwareFormat"));
    void** slot = update ? find_update_slot(event_dll, update) : nullptr;
    if (!update || !slot || !g_get_driver || !g_set_driver || !g_get_speaker_mode || !g_get_software_format) {
        LOG_ERROR("FollowDefaultAudioDevice: this FMOD does not match (update %p, slot %p, driver functions %p %p); off",
                  update, static_cast<void*>(slot), reinterpret_cast<void*>(g_get_driver),
                  reinterpret_cast<void*>(g_set_driver));
        return false;
    }
    // g_update is filled before the slot points at the hook, which the audio thread may call at once. The layout
    // hooks come later, from the watch thread; until then the update hook only waits for a switch.
    if (!patch_slot(slot, reinterpret_cast<void*>(&hook_update), reinterpret_cast<void**>(&g_update))) {
        LOG_ERROR("FollowDefaultAudioDevice: the import slot could not be written (Win32=%lu); off", GetLastError());
        return false;
    }
    HANDLE thread = CreateThread(nullptr, 0, watch_thread, nullptr, 0, nullptr);
    if (!thread) {
        LOG_ERROR("FollowDefaultAudioDevice: no watch thread (Win32=%lu); the game's sound stays where it starts",
                  GetLastError());
        return false;
    }
    CloseHandle(thread);
    return true;
}
