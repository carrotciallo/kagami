// SPDX-License-Identifier: Apache-2.0
#include "audio_devices.hpp"

// clang-format off
#include <windows.h>
#include <audioclient.h>
#include <avrt.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
// clang-format on

#include <memory>

namespace kagami::platform {
namespace {

struct Releaser {
    void operator()(IUnknown* object) const noexcept { object->Release(); }
};
template <typename Interface>
using Com = std::unique_ptr<Interface, Releaser>;

/// The result of a call that returns an interface through a void**.
template <typename Interface, typename Call>
[[nodiscard]] Com<Interface> obtain(const Call& call) {
    void* object = nullptr;
    return SUCCEEDED(call(&object)) ? Com<Interface>(static_cast<Interface*>(object)) : nullptr;
}

struct HandleCloser {
    void operator()(HANDLE handle) const noexcept { CloseHandle(handle); }
};

#ifdef __GNUC__
#pragma GCC diagnostic push
// COM interfaces have no virtual destructor; nothing deletes this one through its base.
#pragma GCC diagnostic ignored "-Wnon-virtual-dtor"
#endif
/// Notes that another device became the default one. Lives on the stack: the enumerator is told to
/// forget it before it goes.
class DefaultDeviceWatch final : public IMMNotificationClient {
public:
    [[nodiscard]] bool changed() const noexcept { return changed_.load(std::memory_order_relaxed); }

    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** object) override {
        if (id != __uuidof(IUnknown) && id != __uuidof(IMMNotificationClient)) {
            *object = nullptr;
            return E_NOINTERFACE;
        }
        *object = static_cast<IMMNotificationClient*>(this);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role,
                                                     LPCWSTR /*id*/) override {
        if (flow == eRender && role == eConsole) {
            changed_.store(true, std::memory_order_relaxed);
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR /*id*/) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR /*id*/) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR /*id*/, DWORD /*state*/) override {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR /*id*/,
                                                     const PROPERTYKEY /*key*/) override {
        return S_OK;
    }

private:
    std::atomic<bool> changed_ = false;
};
#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif

[[nodiscard]] bool playOn(IMMDeviceEnumerator& enumerator, const DefaultDeviceWatch& watch,
                          AudioFeed& feed, const std::stop_token& stop) {
    IMMDevice* found = nullptr;
    if (FAILED(enumerator.GetDefaultAudioEndpoint(eRender, eConsole, &found))) {
        return false;
    }
    const Com<IMMDevice> device(found);
    const auto client = obtain<IAudioClient>([&](void** object) {
        return device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, object);
    });
    if (client == nullptr) {
        return false;
    }
    constexpr WORD kFrameBytes = 2 * sizeof(float);
    const WAVEFORMATEX format{.wFormatTag = WAVE_FORMAT_IEEE_FLOAT,
                              .nChannels = 2,
                              .nSamplesPerSec = kAudioSampleRate,
                              .nAvgBytesPerSec = kAudioSampleRate * kFrameBytes,
                              .nBlockAlign = kFrameBytes,
                              .wBitsPerSample = 32,
                              .cbSize = 0};
    constexpr DWORD kFlags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                             AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                             AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    constexpr REFERENCE_TIME kLatency = 200000; // 20 ms in units of 100 ns
    const std::unique_ptr<void, HandleCloser> wake(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    UINT32 bufferFrames = 0;
    if (wake == nullptr ||
        FAILED(
            client->Initialize(AUDCLNT_SHAREMODE_SHARED, kFlags, kLatency, 0, &format, nullptr)) ||
        FAILED(client->SetEventHandle(wake.get())) ||
        FAILED(client->GetBufferSize(&bufferFrames))) {
        return false;
    }
    const auto renderer = obtain<IAudioRenderClient>(
        [&](void** object) { return client->GetService(__uuidof(IAudioRenderClient), object); });
    if (renderer == nullptr || FAILED(client->Start())) {
        return false;
    }
    bool played = false;
    while (!stop.stop_requested() && !watch.changed()) {
        const auto timeout = static_cast<DWORD>(kAudioDeviceTimeout.count());
        UINT32 queued = 0;
        if (WaitForSingleObject(wake.get(), timeout) != WAIT_OBJECT_0 ||
            FAILED(client->GetCurrentPadding(&queued))) {
            break;
        }
        if (queued == 0 && played) {
            feed.reportUnderrun();
        }
        const UINT32 frames = bufferFrames - queued;
        BYTE* bytes = nullptr;
        if (frames == 0) {
            continue;
        }
        if (FAILED(renderer->GetBuffer(frames, &bytes))) {
            break;
        }
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): the format set above
        auto* samples = reinterpret_cast<float*>(bytes);
        feed.render(AudioBackend::Wasapi, {samples, std::size_t{2} * frames});
        if (FAILED(renderer->ReleaseBuffer(frames, 0))) {
            break;
        }
        played = true;
    }
    client->Stop();
    return played;
}

} // namespace

bool playWasapi(AudioFeed& feed, const std::stop_token& stop) {
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {
        return false;
    }
    DWORD taskIndex = 0;
    HANDLE const task = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
    bool played = false;
    if (const auto enumerator = obtain<IMMDeviceEnumerator>([](void** object) {
            return CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                    __uuidof(IMMDeviceEnumerator), object);
        })) {
        DefaultDeviceWatch watch;
        const bool watching = SUCCEEDED(enumerator->RegisterEndpointNotificationCallback(&watch));
        played = playOn(*enumerator, watch, feed, stop);
        if (watching) {
            enumerator->UnregisterEndpointNotificationCallback(&watch);
        }
    }
    if (task != nullptr) {
        AvRevertMmThreadCharacteristics(task);
    }
    CoUninitialize();
    return played;
}

} // namespace kagami::platform
