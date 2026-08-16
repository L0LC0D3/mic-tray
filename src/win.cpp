#include "audio.hpp"
#include "icon.hpp"
#include "platform.hpp"
#include "tray.hpp"

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <endpointvolume.h>
#include <functiondiscoverykeys_devpkey.h>
#include <mmreg.h>
#include <propidl.h>
#include <wincodec.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "uuid.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "windowscodecs.lib")

namespace {

#ifndef NOTIFYICONDATA_V3_SIZE
#define NOTIFYICONDATA_V3_SIZE NOTIFYICONDATA_V2_SIZE
#endif
constexpr UINT WM_TRAY = WM_APP + 1;
constexpr UINT WM_INVOKE = WM_APP + 2;
constexpr UINT kOsdTimer = 1;
constexpr GUID kTrayGuid = {0xb5e8c2a1, 0x4d3f, 0x4a9b, {0x8c, 0x1e, 0x7f, 0x2a, 0x9d, 0x4b, 0x6c, 0x11}};
UINT g_taskbar_created = 0;

template <class Fn>
Fn api(const wchar_t* dll, const char* name) {
    HMODULE mod = GetModuleHandleW(dll);
    if (!mod) mod = LoadLibraryW(dll);
    return mod ? reinterpret_cast<Fn>(GetProcAddress(mod, name)) : nullptr;
}

bool os_at_least(DWORD major, DWORD minor) {
    using Fn = LONG(WINAPI*)(OSVERSIONINFOW*);
    auto fn = api<Fn>(L"ntdll.dll", "RtlGetVersion");
    OSVERSIONINFOW v{};
    v.dwOSVersionInfoSize = sizeof(v);
    if (!fn || fn(&v) != 0) return true;
    if (v.dwMajorVersion != major) return v.dwMajorVersion > major;
    return v.dwMinorVersion >= minor;
}

void init_dpi() {
    using CtxFn = BOOL(WINAPI*)(HANDLE);
    if (auto fn = api<CtxFn>(L"user32.dll", "SetProcessDpiAwarenessContext")) {
        if (fn(reinterpret_cast<HANDLE>(-4))) return;
        if (fn(reinterpret_cast<HANDLE>(-3))) return;
    }
    using AwFn = HRESULT(WINAPI*)(int);
    if (auto fn = api<AwFn>(L"shcore.dll", "SetProcessDpiAwareness")) {
        fn(2);
        return;
    }
    using OldFn = BOOL(WINAPI*)();
    if (auto fn = api<OldFn>(L"user32.dll", "SetProcessDPIAware")) fn();
}

UINT window_dpi(HWND hwnd) {
    using Fn = UINT(WINAPI*)(HWND);
    if (auto fn = api<Fn>(L"user32.dll", "GetDpiForWindow")) {
        const UINT d = fn(hwnd);
        if (d) return d;
    }
    HDC dc = GetDC(hwnd);
    const int d = dc ? GetDeviceCaps(dc, LOGPIXELSX) : 96;
    if (dc) ReleaseDC(hwnd, dc);
    return d > 0 ? static_cast<UINT>(d) : 96;
}

int metric_for_dpi(int index, UINT dpi) {
    using Fn = int(WINAPI*)(int, UINT);
    if (auto fn = api<Fn>(L"user32.dll", "GetSystemMetricsForDpi")) return fn(index, dpi);
    return GetSystemMetrics(index);
}

void allow_message(HWND hwnd, UINT msg) {
    using ExFn = BOOL(WINAPI*)(HWND, UINT, DWORD, void*);
    if (auto fn = api<ExFn>(L"user32.dll", "ChangeWindowMessageFilterEx")) {
        fn(hwnd, msg, 1, nullptr);
        return;
    }
    using OldFn = BOOL(WINAPI*)(UINT, DWORD);
    if (auto fn = api<OldFn>(L"user32.dll", "ChangeWindowMessageFilter")) fn(msg, 1);
}

void copy_z(wchar_t* dst, size_t dst_n, const std::wstring& s) {
    if (!dst || !dst_n) return;
    const size_t n = std::min(s.size(), dst_n - 1);
    if (n) std::memcpy(dst, s.c_str(), n * sizeof(wchar_t));
    dst[n] = 0;
}

std::wstring to_wide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<size_t>(n), 0);
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string to_utf8(const wchar_t* w) {
    if (!w || !*w) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string s(static_cast<size_t>(n - 1), 0);
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}

MIDL_INTERFACE("f8679f50-850a-41cf-9c72-430f290290c8")
IPolicyConfig : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(PCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, WAVEFORMATEX*, WAVEFORMATEX*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, INT, PINT64, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR wszDeviceId, ERole eRole) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(PCWSTR, INT) = 0;
};

MIDL_INTERFACE("568b9108-44bf-40b4-9006-86afe5b5a620")
IPolicyConfigVista : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, WAVEFORMATEX*, WAVEFORMATEX*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, INT, PINT64, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR wszDeviceId, ERole eRole) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(PCWSTR, INT) = 0;
};

const CLSID CLSID_PolicyConfigClient = {0x870af99c, 0x171d, 0x4f9e, {0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9}};
const CLSID CLSID_PolicyConfigVistaClient = {0x294935ce, 0xf637, 0x4e7c, {0xa4, 0x1b, 0xab, 0x25, 0x54, 0x60, 0xb8, 0x6d}};

template <class T>
class ComPtr {
public:
    ComPtr() = default;
    ~ComPtr() { reset(); }
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;
    ComPtr(ComPtr&& o) noexcept : p_(o.p_) { o.p_ = nullptr; }
    ComPtr& operator=(ComPtr&& o) noexcept {
        if (this != &o) {
            reset();
            p_ = o.p_;
            o.p_ = nullptr;
        }
        return *this;
    }
    T* get() const { return p_; }
    T** put() {
        reset();
        return &p_;
    }
    T* operator->() const { return p_; }
    explicit operator bool() const { return p_ != nullptr; }
    void reset() {
        if (p_) {
            p_->Release();
            p_ = nullptr;
        }
    }

private:
    T* p_ = nullptr;
};

template <class Policy>
bool apply_default(Policy* p, const std::wstring& id) {
    if (!p) return false;
    p->SetDefaultEndpoint(id.c_str(), eConsole);
    p->SetDefaultEndpoint(id.c_str(), eMultimedia);
    p->SetDefaultEndpoint(id.c_str(), eCommunications);
    return true;
}

bool set_default_endpoint(const std::wstring& id) {
    ComPtr<IPolicyConfig> cfg;
    if (SUCCEEDED(CoCreateInstance(CLSID_PolicyConfigClient, nullptr, CLSCTX_ALL, __uuidof(IPolicyConfig),
                                   reinterpret_cast<void**>(cfg.put()))) &&
        apply_default(cfg.get(), id)) {
        return true;
    }
    ComPtr<IPolicyConfigVista> vista;
    if (SUCCEEDED(CoCreateInstance(CLSID_PolicyConfigVistaClient, nullptr, CLSCTX_ALL, __uuidof(IPolicyConfigVista),
                                   reinterpret_cast<void**>(vista.put()))) &&
        apply_default(vista.get(), id)) {
        return true;
    }
    if (SUCCEEDED(CoCreateInstance(CLSID_PolicyConfigClient, nullptr, CLSCTX_ALL, __uuidof(IPolicyConfigVista),
                                   reinterpret_cast<void**>(vista.put()))) &&
        apply_default(vista.get(), id)) {
        return true;
    }
    return false;
}

class DeviceNotify final : public IMMNotificationClient {
public:
    explicit DeviceNotify(std::function<void()> cb) : cb_(std::move(cb)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** pp) override {
        if (!pp) return E_POINTER;
        if (riid == IID_IUnknown || riid == __uuidof(IMMNotificationClient)) {
            *pp = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        *pp = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs_); }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = InterlockedDecrement(&refs_);
        if (!r) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override {
        if (cb_) cb_();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override {
        if (cb_) cb_();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override {
        if (cb_) cb_();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole, LPCWSTR) override {
        if (flow == eCapture && cb_) cb_();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

private:
    LONG refs_ = 1;
    std::function<void()> cb_;
};

class VolumeNotify final : public IAudioEndpointVolumeCallback {
public:
    explicit VolumeNotify(std::function<void()> cb) : cb_(std::move(cb)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** pp) override {
        if (!pp) return E_POINTER;
        if (riid == IID_IUnknown || riid == __uuidof(IAudioEndpointVolumeCallback)) {
            *pp = static_cast<IAudioEndpointVolumeCallback*>(this);
            AddRef();
            return S_OK;
        }
        *pp = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs_); }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = InterlockedDecrement(&refs_);
        if (!r) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE OnNotify(PAUDIO_VOLUME_NOTIFICATION_DATA) override {
        if (cb_) cb_();
        return S_OK;
    }

private:
    LONG refs_ = 1;
    std::function<void()> cb_;
};

float pcm_rms(const BYTE* data, UINT32 frames, int ch, bool is_float, int bits) {
    if (!data || !frames || ch < 1) return 0.f;
    const int n = static_cast<int>(frames) * ch;
    double acc = 0;
    if (is_float) {
        const auto* s = reinterpret_cast<const float*>(data);
        for (int i = 0; i < n; ++i) acc += static_cast<double>(s[i]) * s[i];
    } else if (bits == 16) {
        const auto* s = reinterpret_cast<const INT16*>(data);
        for (int i = 0; i < n; ++i) {
            const double x = s[i] / 32768.0;
            acc += x * x;
        }
    } else {
        return 0.f;
    }
    return static_cast<float>(std::sqrt(acc / n));
}

bool mix_is_float(const WAVEFORMATEX* w) {
    if (!w) return false;
    if (w->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) return true;
    if (w->wFormatTag != WAVE_FORMAT_EXTENSIBLE || w->cbSize < 22) return false;
    return reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(w)->SubFormat.Data1 == 3;
}

int icon_level(float v) {
    if (!std::isfinite(v) || v < 0.04f) return 0;
    return std::clamp(static_cast<int>(v * 8.f + 0.5f), 0, 8);
}

class WinAudio final : public Audio {
public:
    WinAudio() {
        CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(enum_.put()));
        device_notify_ = new DeviceNotify([this] {
            if (on_change_) on_change_();
        });
        volume_notify_ = new VolumeNotify([this] {
            sync_capture();
            if (on_change_) on_change_();
        });
        if (enum_) enum_->RegisterEndpointNotificationCallback(device_notify_);
        bind_endpoint();
    }

    ~WinAudio() override {
        on_level_ = nullptr;
        on_change_ = nullptr;
        unbind_endpoint();
        if (enum_ && device_notify_) enum_->UnregisterEndpointNotificationCallback(device_notify_);
        if (device_notify_) {
            device_notify_->Release();
            device_notify_ = nullptr;
        }
        if (volume_notify_) {
            volume_notify_->Release();
            volume_notify_ = nullptr;
        }
    }

    std::vector<MicDevice> devices() override {
        std::vector<MicDevice> out;
        if (!enum_) return out;
        ComPtr<IMMDeviceCollection> col;
        if (FAILED(enum_->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, col.put())) || !col) return out;
        LPWSTR def_id = nullptr;
        ComPtr<IMMDevice> def = default_capture();
        if (def) def->GetId(&def_id);
        UINT n = 0;
        col->GetCount(&n);
        for (UINT i = 0; i < n; ++i) {
            ComPtr<IMMDevice> d;
            if (FAILED(col->Item(i, d.put())) || !d) continue;
            LPWSTR id = nullptr;
            d->GetId(&id);
            MicDevice md;
            md.id = to_utf8(id);
            md.name = friendly_name(d.get());
            md.is_default = def_id && id && wcscmp(def_id, id) == 0;
            if (md.name.empty()) md.name = md.id;
            out.push_back(std::move(md));
            CoTaskMemFree(id);
        }
        CoTaskMemFree(def_id);
        return out;
    }

    bool available() override {
        bind_endpoint();
        return static_cast<bool>(vol_);
    }

    bool muted() override {
        bind_endpoint();
        if (!vol_) return false;
        BOOL m = FALSE;
        if (FAILED(vol_->GetMute(&m))) return false;
        return m != FALSE;
    }

    float volume() override {
        bind_endpoint();
        if (!vol_) return 0.f;
        float v = 0.f;
        if (FAILED(vol_->GetMasterVolumeLevelScalar(&v)) || !std::isfinite(v)) return 0.f;
        return std::clamp(v, 0.f, 1.f);
    }

    void set_muted(bool muted) override {
        bind_endpoint();
        if (vol_) vol_->SetMute(muted ? TRUE : FALSE, nullptr);
        sync_capture();
    }

    void set_volume(float v) override {
        bind_endpoint();
        if (!vol_ || !std::isfinite(v)) return;
        vol_->SetMasterVolumeLevelScalar(std::clamp(v, 0.f, 1.f), nullptr);
    }

    void set_default_device(const std::string& id) override {
        if (id.empty()) return;
        set_default_endpoint(to_wide(id));
        bind_endpoint();
    }

    float peak() override { return peak_.load(); }
    void set_on_change(std::function<void()> cb) override { on_change_ = std::move(cb); }
    void set_on_level(std::function<void()> cb) override { on_level_ = std::move(cb); }

private:
    ComPtr<IMMDevice> default_capture() {
        ComPtr<IMMDevice> dev;
        if (!enum_) return dev;
        const ERole roles[] = {eMultimedia, eCommunications, eConsole};
        for (ERole role : roles) {
            if (SUCCEEDED(enum_->GetDefaultAudioEndpoint(eCapture, role, dev.put())) && dev) return dev;
        }
        return dev;
    }

    static std::string friendly_name(IMMDevice* d) {
        ComPtr<IPropertyStore> props;
        if (FAILED(d->OpenPropertyStore(STGM_READ, props.put())) || !props) return {};
        const PROPERTYKEY keys[] = {PKEY_Device_FriendlyName, PKEY_Device_DeviceDesc};
        for (const auto& key : keys) {
            PROPVARIANT var;
            PropVariantInit(&var);
            std::string name;
            if (SUCCEEDED(props->GetValue(key, &var)) && var.vt == VT_LPWSTR) name = to_utf8(var.pwszVal);
            PropVariantClear(&var);
            if (!name.empty()) return name;
        }
        return {};
    }

    void unbind_endpoint() {
        stop_capture();
        if (vol_ && volume_notify_) vol_->UnregisterControlChangeNotify(volume_notify_);
        vol_.reset();
        endpoint_id_.clear();
    }

    void bind_endpoint() {
        if (!enum_) return;
        ComPtr<IMMDevice> dev = default_capture();
        if (!dev) {
            unbind_endpoint();
            return;
        }
        LPWSTR id = nullptr;
        dev->GetId(&id);
        const std::wstring wid = id ? id : L"";
        CoTaskMemFree(id);
        if (wid == endpoint_id_ && vol_) return;
        unbind_endpoint();
        if (FAILED(dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
                                 reinterpret_cast<void**>(vol_.put())))) {
            return;
        }
        endpoint_id_ = wid;
        if (volume_notify_) vol_->RegisterControlChangeNotify(volume_notify_);
        sync_capture();
    }

    void publish_peak(float env) {
        env = std::clamp(env, 0.f, 1.f);
        peak_.store(env);
        const int q = icon_level(env);
        if (qlevel_.exchange(q) != q && on_level_) on_level_();
    }

    void start_capture() {
        std::lock_guard<std::mutex> lock(cap_mu_);
        stop_capture_locked();
        cap_stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!cap_stop_) return;
        cap_thread_ = CreateThread(nullptr, 0, &WinAudio::capture_thunk, this, 0, nullptr);
        if (!cap_thread_) {
            CloseHandle(cap_stop_);
            cap_stop_ = nullptr;
        }
    }

    void stop_capture() {
        std::lock_guard<std::mutex> lock(cap_mu_);
        stop_capture_locked();
    }

    void stop_capture_locked() {
        if (cap_stop_) SetEvent(cap_stop_);
        if (cap_thread_) {
            WaitForSingleObject(cap_thread_, 3000);
            CloseHandle(cap_thread_);
            cap_thread_ = nullptr;
        }
        if (cap_stop_) {
            CloseHandle(cap_stop_);
            cap_stop_ = nullptr;
        }
        peak_.store(0.f);
        qlevel_.store(0);
    }

    void sync_capture() {
        BOOL m = FALSE;
        bool have = static_cast<bool>(vol_);
        if (have && FAILED(vol_->GetMute(&m))) have = false;
        if (have && !m) {
            if (!cap_thread_) start_capture();
        } else {
            stop_capture();
        }
    }

    static DWORD WINAPI capture_thunk(LPVOID p) {
        static_cast<WinAudio*>(p)->capture_thread();
        return 0;
    }

    void capture_thread() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        float env = 0.f;
        while (WaitForSingleObject(cap_stop_, 0) != WAIT_OBJECT_0) {
            if (capture_session(env)) break;
            if (WaitForSingleObject(cap_stop_, 400) == WAIT_OBJECT_0) break;
        }
        publish_peak(0.f);
        CoUninitialize();
    }

    bool capture_session(float& env) {
        ComPtr<IMMDeviceEnumerator> en;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(en.put()))) || !en) {
            return false;
        }
        ComPtr<IMMDevice> dev;
        const ERole roles[] = {eMultimedia, eCommunications, eConsole};
        for (ERole role : roles) {
            if (SUCCEEDED(en->GetDefaultAudioEndpoint(eCapture, role, dev.put())) && dev) break;
        }
        if (!dev) return false;
        ComPtr<IAudioClient> client;
        if (FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                 reinterpret_cast<void**>(client.put())))) {
            return false;
        }
        WAVEFORMATEX* wfx = nullptr;
        if (FAILED(client->GetMixFormat(&wfx)) || !wfx) return false;
        const bool is_float = mix_is_float(wfx);
        const int ch = std::max(1, static_cast<int>(wfx->nChannels));
        const int bits = wfx->wBitsPerSample;
        bool use_event = true;
        HRESULT hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 10000000, 0, wfx,
                                        nullptr);
        if (FAILED(hr)) {
            client.reset();
            use_event = false;
            if (FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                     reinterpret_cast<void**>(client.put())))) {
                CoTaskMemFree(wfx);
                return false;
            }
            hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 10000000, 0, wfx, nullptr);
        }
        CoTaskMemFree(wfx);
        if (FAILED(hr)) return false;
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!ev) return false;
        if (use_event && FAILED(client->SetEventHandle(ev))) {
            CloseHandle(ev);
            return false;
        }
        ComPtr<IAudioCaptureClient> cap;
        if (FAILED(client->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void**>(cap.put())))) {
            CloseHandle(ev);
            return false;
        }
        if (FAILED(client->Start())) {
            CloseHandle(ev);
            return false;
        }
        HANDLE waits[2] = {cap_stop_, ev};
        bool ok = true;
        for (;;) {
            const DWORD w = use_event ? WaitForMultipleObjects(2, waits, FALSE, 80) : WaitForSingleObject(cap_stop_, 20);
            if (w == WAIT_OBJECT_0) break;
            if (w == WAIT_FAILED) {
                ok = false;
                break;
            }
            UINT32 packet = 0;
            if (FAILED(cap->GetNextPacketSize(&packet))) {
                ok = false;
                break;
            }
            while (packet) {
                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                if (FAILED(cap->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) {
                    ok = false;
                    packet = 0;
                    break;
                }
                float instant = 0.f;
                if (frames && data && (flags & AUDCLNT_BUFFERFLAGS_SILENT) == 0) {
                    instant = std::clamp(pcm_rms(data, frames, ch, is_float, bits) * 6.f, 0.f, 1.f);
                }
                cap->ReleaseBuffer(frames);
                if (instant > env) env = instant;
                else env *= 0.78f;
                if (env < 0.04f) env = 0.f;
                publish_peak(env);
                if (FAILED(cap->GetNextPacketSize(&packet))) {
                    ok = false;
                    break;
                }
            }
            if (!ok) break;
            if (w == WAIT_TIMEOUT) {
                env *= 0.78f;
                if (env < 0.04f) env = 0.f;
                publish_peak(env);
            }
        }
        client->Stop();
        CloseHandle(ev);
        return ok && WaitForSingleObject(cap_stop_, 0) == WAIT_OBJECT_0;
    }

    ComPtr<IMMDeviceEnumerator> enum_;
    ComPtr<IAudioEndpointVolume> vol_;
    DeviceNotify* device_notify_ = nullptr;
    VolumeNotify* volume_notify_ = nullptr;
    std::wstring endpoint_id_;
    std::function<void()> on_change_;
    std::function<void()> on_level_;
    std::atomic<float> peak_{0.f};
    std::atomic<int> qlevel_{0};
    HANDLE cap_stop_ = nullptr;
    HANDLE cap_thread_ = nullptr;
    std::mutex cap_mu_;
};

HICON make_icon(int sz, bool muted, float volume, bool available) {
    if (sz < 16) sz = 16;
    if (sz > 256) sz = 256;
    std::size_t png_n = 0;
    const unsigned char* png = mic_icon_png(muted || !available, &png_n);
    ComPtr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(factory.put()))) ||
        !factory) {
        return nullptr;
    }
    ComPtr<IWICStream> stream;
    if (FAILED(factory->CreateStream(stream.put()))) return nullptr;
    if (FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(png), static_cast<DWORD>(png_n)))) return nullptr;
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(factory->CreateDecoderFromStream(stream.get(), nullptr, WICDecodeMetadataCacheOnLoad, decoder.put()))) {
        return nullptr;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, frame.put()))) return nullptr;
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(factory->CreateFormatConverter(conv.put()))) return nullptr;
    if (FAILED(conv->Initialize(frame.get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                WICBitmapPaletteTypeCustom))) {
        return nullptr;
    }
    IWICBitmapSource* src = conv.get();
    ComPtr<IWICBitmapScaler> scaler;
    if (SUCCEEDED(factory->CreateBitmapScaler(scaler.put())) &&
        SUCCEEDED(scaler->Initialize(conv.get(), static_cast<UINT>(sz), static_cast<UINT>(sz),
                                     WICBitmapInterpolationModeLinear))) {
        src = scaler.get();
    } else {
        UINT w = 0, h = 0;
        conv->GetSize(&w, &h);
        sz = static_cast<int>(w);
        if (sz <= 0) return nullptr;
    }
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = sz;
    bmi.bmiHeader.biHeight = -sz;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC hdc = GetDC(nullptr);
    HBITMAP color = CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (hdc) ReleaseDC(nullptr, hdc);
    if (!color || !bits) return nullptr;
    const UINT stride = static_cast<UINT>(sz * 4);
    if (FAILED(src->CopyPixels(nullptr, stride, stride * static_cast<UINT>(sz), static_cast<BYTE*>(bits)))) {
        DeleteObject(color);
        return nullptr;
    }
    if (!muted && available && volume > 0.f) {
        mic_icon_apply_level(static_cast<unsigned char*>(bits), sz, sz, static_cast<int>(stride), true, volume);
    }
    ICONINFO ii{};
    ii.fIcon = TRUE;
    ii.hbmColor = color;
    ii.hbmMask = CreateBitmap(sz, sz, 1, 1, nullptr);
    HICON icon = CreateIconIndirect(&ii);
    if (ii.hbmMask) DeleteObject(ii.hbmMask);
    DeleteObject(color);
    return icon;
}

class WinTray final : public Tray {
public:
    WinTray() {
        hinst_ = GetModuleHandleW(nullptr);
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = wnd_proc;
        wc.hInstance = hinst_;
        wc.lpszClassName = L"MicTrayWnd";
        RegisterClassExW(&wc);
        WNDCLASSEXW oc{};
        oc.cbSize = sizeof(oc);
        oc.lpfnWndProc = osd_proc;
        oc.hInstance = hinst_;
        oc.hbrBackground = CreateSolidBrush(RGB(32, 34, 40));
        oc.lpszClassName = L"MicTrayOsd";
        RegisterClassExW(&oc);
        hwnd_ = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"MicTrayWnd", L"mic-tray", WS_POPUP, 0, 0, 0, 0,
                                nullptr, nullptr, hinst_, this);
        osd_ = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED, L"MicTrayOsd", L"",
                               WS_POPUP, 0, 0, 148, 52, hwnd_, nullptr, hinst_, this);
        if (osd_) {
            SetWindowLongPtrW(osd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
            SetLayeredWindowAttributes(osd_, 0, 235, LWA_ALPHA);
        }
        if (g_taskbar_created) allow_message(hwnd_, g_taskbar_created);
        nid_.cbSize = os_at_least(6, 1) ? sizeof(NOTIFYICONDATAW) : NOTIFYICONDATA_V3_SIZE;
        nid_.hWnd = hwnd_;
        nid_.uID = 1;
        nid_.guidItem = kTrayGuid;
        nid_.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        if (os_at_least(6, 1)) nid_.uFlags |= NIF_GUID | NIF_SHOWTIP;
        nid_.uCallbackMessage = WM_TRAY;
        nid_.uVersion = NOTIFYICON_VERSION_4;
        nid_.hIcon = make_icon(icon_size(), false, 1.f, true);
        if (!nid_.hIcon) {
            nid_.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
            icon_owned_ = false;
        }
        add_tray_icon();
        RAWINPUTDEVICE rid{};
        rid.usUsagePage = 0x01;
        rid.usUsage = 0x02;
        rid.dwFlags = RIDEV_INPUTSINK;
        rid.hwndTarget = hwnd_;
        RegisterRawInputDevices(&rid, 1, sizeof(rid));
    }

    ~WinTray() override {
        if (hwnd_) KillTimer(hwnd_, kOsdTimer);
        Shell_NotifyIconW(NIM_DELETE, &nid_);
        if (icon_owned_ && nid_.hIcon) DestroyIcon(nid_.hIcon);
        if (osd_) DestroyWindow(osd_);
        if (hwnd_) DestroyWindow(hwnd_);
    }

    void set_tooltip(const std::string& text) override {
        tip_ = to_wide(text);
        if (tip_.size() > 127) tip_.resize(127);
        if (osd_visible_) return;
        copy_z(nid_.szTip, 128, tip_);
        Shell_NotifyIconW(NIM_MODIFY, &nid_);
    }

    void set_icon(bool muted, float volume, bool available) override {
        const bool off = muted || !available;
        const int lv = off ? 0 : icon_level(volume);
        if (icon_ready_ && off == last_off_ && lv == last_lv_) return;
        HICON icon = make_icon(icon_size(), muted, volume, available);
        if (!icon) return;
        HICON old = icon_owned_ ? nid_.hIcon : nullptr;
        nid_.hIcon = icon;
        icon_owned_ = true;
        Shell_NotifyIconW(NIM_MODIFY, &nid_);
        if (old) DestroyIcon(old);
        last_off_ = off;
        last_lv_ = lv;
        icon_ready_ = true;
    }

    void set_menu(const std::vector<MenuItem>& items) override { items_ = items; }
    void set_on_menu(std::function<void(int id)> cb) override { on_menu_ = std::move(cb); }
    void set_on_menu_open(std::function<void()> cb) override { on_menu_open_ = std::move(cb); }
    void set_on_click(std::function<void()> cb) override { on_click_ = std::move(cb); }
    void set_on_scroll(std::function<void(int delta)> cb) override { on_scroll_ = std::move(cb); }

    void show_osd(const std::string& text) override {
        osd_visible_ = true;
        nid_.szTip[0] = 0;
        nid_.uFlags &= ~(NIF_TIP | NIF_SHOWTIP);
        Shell_NotifyIconW(NIM_MODIFY, &nid_);
        osd_text_ = to_wide(text);
        int x = 40, y = 40;
        RECT rc{};
        if (icon_rect(&rc)) {
            x = (rc.left + rc.right) / 2 - 74;
            if (rc.top > 80) y = rc.top - 60;
            else y = rc.bottom + 8;
        } else {
            RECT wa{};
            SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
            x = wa.right - 168;
            y = wa.bottom - 72;
        }
        if (osd_) {
            SetWindowPos(osd_, HWND_TOPMOST, x, y, 148, 52, SWP_SHOWWINDOW | SWP_NOACTIVATE);
            InvalidateRect(osd_, nullptr, TRUE);
        }
        SetTimer(hwnd_, kOsdTimer, 900, nullptr);
    }

    void invoke(std::function<void()> fn) override {
        {
            std::lock_guard<std::mutex> lock(mu_);
            queue_.push_back(std::move(fn));
        }
        if (hwnd_) PostMessageW(hwnd_, WM_INVOKE, 0, 0);
    }

    void quit() override { PostQuitMessage(0); }

    int run_loop() override {
        MSG msg;
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        return static_cast<int>(msg.wParam);
    }

private:
    int icon_size() const {
        const UINT dpi = window_dpi(hwnd_);
        return std::max(16, metric_for_dpi(SM_CXSMICON, dpi));
    }

    void add_tray_icon() {
        NOTIFYICONDATAW stale{};
        stale.cbSize = nid_.cbSize;
        stale.hWnd = hwnd_;
        stale.uID = 1;
        Shell_NotifyIconW(NIM_DELETE, &stale);
        stale.uID = 0;
        Shell_NotifyIconW(NIM_DELETE, &stale);
        Shell_NotifyIconW(NIM_DELETE, &nid_);
        use_guid_ = (nid_.uFlags & NIF_GUID) != 0;
        if (!Shell_NotifyIconW(NIM_ADD, &nid_) && use_guid_) {
            nid_.uFlags &= ~(NIF_GUID | NIF_SHOWTIP);
            nid_.guidItem = GUID{};
            use_guid_ = false;
            Shell_NotifyIconW(NIM_DELETE, &nid_);
            Shell_NotifyIconW(NIM_ADD, &nid_);
        }
        version4_ = Shell_NotifyIconW(NIM_SETVERSION, &nid_) != FALSE;
        if (!version4_) nid_.uVersion = 0;
    }

    bool icon_rect(RECT* rc) const {
        using Fn = HRESULT(WINAPI*)(const NOTIFYICONIDENTIFIER*, RECT*);
        static auto fn = api<Fn>(L"shell32.dll", "Shell_NotifyIconGetRect");
        if (!fn) return false;
        NOTIFYICONIDENTIFIER id{};
        id.cbSize = sizeof(id);
        if (use_guid_) id.guidItem = kTrayGuid;
        else {
            id.hWnd = hwnd_;
            id.uID = 1;
        }
        return SUCCEEDED(fn(&id, rc));
    }

    static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        WinTray* self = nullptr;
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            self = static_cast<WinTray*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        } else {
            self = reinterpret_cast<WinTray*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        return self ? self->handle(hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
    }

    static LRESULT CALLBACK osd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_PAINT) {
            auto* self = reinterpret_cast<WinTray*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);
            RECT rc;
            GetClientRect(hwnd, &rc);
            SetBkMode(hdc, TRANSPARENT);
            SetTextColor(hdc, RGB(255, 255, 255));
            HFONT font = CreateFontW(22, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0,
                                     CLEARTYPE_QUALITY, 0, L"Segoe UI");
            if (!font) font = CreateFontW(22, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0,
                                          CLEARTYPE_QUALITY, 0, L"Tahoma");
            HGDIOBJ old = font ? SelectObject(hdc, font) : nullptr;
            DrawTextW(hdc, self ? self->osd_text_.c_str() : L"", -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            if (old) SelectObject(hdc, old);
            if (font) DeleteObject(font);
            EndPaint(hwnd, &ps);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    LRESULT handle(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (g_taskbar_created && msg == g_taskbar_created) {
            add_tray_icon();
            return 0;
        }
        switch (msg) {
        case WM_INVOKE: {
            std::vector<std::function<void()>> q;
            {
                std::lock_guard<std::mutex> lock(mu_);
                q.swap(queue_);
            }
            for (auto& fn : q) fn();
            return 0;
        }
        case WM_TIMER:
            if (wp == kOsdTimer) {
                KillTimer(hwnd, kOsdTimer);
                if (osd_) ShowWindow(osd_, SW_HIDE);
                osd_visible_ = false;
                nid_.uFlags |= NIF_TIP;
                if (use_guid_) nid_.uFlags |= NIF_SHOWTIP;
                copy_z(nid_.szTip, 128, tip_);
                Shell_NotifyIconW(NIM_MODIFY, &nid_);
            }
            return 0;
        case WM_TRAY:
            return on_tray(wp, lp);
        case WM_INPUT:
            on_raw_input(lp);
            return 0;
        case WM_COMMAND:
            if (on_menu_) on_menu_(LOWORD(wp));
            return 0;
        case WM_DPICHANGED:
            icon_ready_ = false;
            set_icon(last_off_, 0.f, true);
            return 0;
        case WM_DESTROY:
            Shell_NotifyIconW(NIM_DELETE, &nid_);
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
    }

    LRESULT on_tray(WPARAM wp, LPARAM lp) {
        UINT notify = 0;
        int x = 0, y = 0;
        if (version4_) {
            notify = LOWORD(lp);
            x = GET_X_LPARAM(wp);
            y = GET_Y_LPARAM(wp);
        } else {
            notify = static_cast<UINT>(lp);
            POINT pt{};
            GetCursorPos(&pt);
            x = pt.x;
            y = pt.y;
        }
        if (notify == NIN_SELECT || notify == WM_LBUTTONUP || notify == WM_LBUTTONDBLCLK || notify == WM_MBUTTONUP) {
            if (on_click_) on_click_();
            return 0;
        }
        if (notify == WM_CONTEXTMENU || notify == WM_RBUTTONUP) {
            if (x == 0 && y == 0) {
                POINT pt{};
                GetCursorPos(&pt);
                x = pt.x;
                y = pt.y;
            }
            popup_menu(x, y);
            return 0;
        }
        return 0;
    }

    void popup_menu(int x, int y) {
        if (on_menu_open_) on_menu_open_();
        HMENU menu = CreatePopupMenu();
        add_items(menu, items_);
        SetForegroundWindow(hwnd_);
        TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, x, y, 0, hwnd_, nullptr);
        PostMessageW(hwnd_, WM_NULL, 0, 0);
        DestroyMenu(menu);
    }

    void add_items(HMENU menu, const std::vector<MenuItem>& items) {
        for (const auto& it : items) {
            if (it.type == MenuItem::Separator) {
                AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                continue;
            }
            const std::wstring label = to_wide(it.label);
            UINT flags = MF_STRING;
            if (!it.enabled) flags |= MF_GRAYED;
            if (it.checked) flags |= MF_CHECKED;
            if (it.type == MenuItem::Submenu) {
                HMENU sub = CreatePopupMenu();
                add_items(sub, it.children);
                AppendMenuW(menu, MF_POPUP | flags, reinterpret_cast<UINT_PTR>(sub), label.c_str());
            } else {
                AppendMenuW(menu, flags, static_cast<UINT_PTR>(it.id), label.c_str());
            }
        }
    }

    void on_raw_input(LPARAM lp) {
        UINT size = 0;
        GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, nullptr, &size, sizeof(RAWINPUTHEADER));
        if (!size) return;
        std::vector<BYTE> buf(size);
        if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, buf.data(), &size, sizeof(RAWINPUTHEADER)) ==
            static_cast<UINT>(-1)) {
            return;
        }
        auto* ri = reinterpret_cast<RAWINPUT*>(buf.data());
        if (ri->header.dwType != RIM_TYPEMOUSE) return;
        if ((ri->data.mouse.usButtonFlags & RI_MOUSE_WHEEL) == 0) return;
        POINT pt{};
        GetCursorPos(&pt);
        RECT rc{};
        if (!icon_rect(&rc)) return;
        InflateRect(&rc, 6, 6);
        if (!PtInRect(&rc, pt) || !on_scroll_) return;
        on_scroll_(static_cast<short>(ri->data.mouse.usButtonData));
    }

    HINSTANCE hinst_ = nullptr;
    HWND hwnd_ = nullptr;
    HWND osd_ = nullptr;
    NOTIFYICONDATAW nid_{};
    bool last_off_ = false;
    int last_lv_ = -1;
    bool icon_ready_ = false;
    bool icon_owned_ = true;
    bool osd_visible_ = false;
    bool use_guid_ = true;
    bool version4_ = false;
    std::wstring tip_;
    std::vector<MenuItem> items_;
    std::function<void(int)> on_menu_;
    std::function<void()> on_menu_open_;
    std::function<void()> on_click_;
    std::function<void(int)> on_scroll_;
    std::mutex mu_;
    std::vector<std::function<void()>> queue_;
    std::wstring osd_text_;
};

HANDLE g_instance = nullptr;

std::wstring exe_path() {
    std::wstring path(MAX_PATH, 0);
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (n == 0) return {};
        if (n < path.size() - 1) {
            path.resize(n);
            return path;
        }
        path.resize(path.size() * 2);
    }
}

} // namespace

bool platform_init() {
    init_dpi();
    g_taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
    const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (hr == RPC_E_CHANGED_MODE) CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    return true;
}

bool acquire_single_instance() {
    if (FindWindowW(L"MicTrayWnd", L"mic-tray")) return false;
    SetLastError(0);
    g_instance = CreateMutexW(nullptr, TRUE, L"Local\\MicTray.Instance");
    return g_instance && GetLastError() != ERROR_ALREADY_EXISTS;
}

void open_sound_settings() {
    if (os_at_least(10, 0)) {
        const INT_PTR r = reinterpret_cast<INT_PTR>(
            ShellExecuteW(nullptr, L"open", L"ms-settings:sound", nullptr, nullptr, SW_SHOWNORMAL));
        if (r > 32) return;
    }
    ShellExecuteW(nullptr, L"open", L"control.exe", L"mmsys.cpl,,1", nullptr, SW_SHOWNORMAL);
}

bool autostart_enabled() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_READ, &key) !=
        ERROR_SUCCESS) {
        return false;
    }
    wchar_t buf[MAX_PATH];
    DWORD n = sizeof(buf);
    const LONG r = RegQueryValueExW(key, L"MicTray", nullptr, nullptr, reinterpret_cast<LPBYTE>(buf), &n);
    RegCloseKey(key);
    return r == ERROR_SUCCESS;
}

void set_autostart(bool on) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, nullptr, 0,
                        KEY_WRITE, nullptr, &key, nullptr) != ERROR_SUCCESS) {
        return;
    }
    if (on) {
        std::wstring path = exe_path();
        if (path.empty()) {
            RegCloseKey(key);
            return;
        }
        std::wstring val = L"\"" + path + L"\"";
        RegSetValueExW(key, L"MicTray", 0, REG_SZ, reinterpret_cast<const BYTE*>(val.c_str()),
                       static_cast<DWORD>((val.size() + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteValueW(key, L"MicTray");
    }
    RegCloseKey(key);
}

std::unique_ptr<Audio> create_audio() { return std::make_unique<WinAudio>(); }
std::unique_ptr<Tray> create_tray() { return std::make_unique<WinTray>(); }
