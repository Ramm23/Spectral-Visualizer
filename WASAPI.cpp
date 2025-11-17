// ============================================================================
// SECTION 0: Build & Usage
// ----------------------------------------------------------------------------
// Build (Developer Command Prompt for VS):
//   cl WASAPI_loopback_visualizer.cpp /std:c++17 /EHsc
//
// The pragmas below will link ole32.lib and user32.lib automatically.
// Run:
//   WASAPI_loopback_visualizer.exe
//
// Press ESC to quit. It will visualize the spectrum of the *system audio*
// from the default output device using WASAPI loopback.
// ============================================================================

#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>

#include <math.h>
#include <complex>
#include <cstdio>
#include <cstring>

// Link necessary Windows libs automatically
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "user32.lib")

// ============================================================================
// SECTION 1: Basic constants & helper types
// ----------------------------------------------------------------------------

#define FFT_SIZE 1024        // Size of FFT window (power of 2)
#define MAX_CHANNELS 2       // We'll handle up to stereo for simplicity

// ============================================================================
// SECTION 2: Public API (similar to original example)
// ----------------------------------------------------------------------------
// These are forward declarations for the WASAPI "backend" and FFT helpers.
// The idea is the same as your original snippet: a small, reusable audio layer,
// and then the example program on top.
// ============================================================================

struct AudioEvents;
struct AudioDevice;

AudioEvents createAudioEvents();
void        destroyAudioEvents(AudioEvents* events);

AudioDevice createLoopbackDevice(AudioEvents* events);
void        destroyAudioDevice(AudioDevice* device);

// Spectrum / FFT helpers
struct SpectrumData;
void computeSpectrum(const SpectrumData& spec, float* outMagnitudes, int n);
void drawSpectrumCLI(const float* mags, int binCount);

// ============================================================================
// SECTION 3: Audio events & notifications (device change handling)
// ----------------------------------------------------------------------------
// AudioEvents: holds a Windows event handle that WASAPI will signal when
// new data is ready, and we can also signal on device change.
// AudioNotifications: implements IMMNotificationClient so we can detect when
// the default device changes and re-open it.
// ============================================================================

struct AudioEvents
{
    HANDLE wakeEvent = nullptr;  // Signaled by WASAPI (and by us on device change)
};

struct AudioNotifications : public IMMNotificationClient
{
    // COM ref-counting – we keep it trivial because we control lifetime
    ULONG STDMETHODCALLTYPE AddRef() override   { return 1; }
    ULONG STDMETHODCALLTYPE Release() override  { return 1; }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, VOID** ppvInterface) override
    {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient))
        {
            *ppvInterface = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        *ppvInterface = nullptr;
        return E_NOINTERFACE;
    }

    // We don’t care about these in this example, so we just return S_OK
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override                    { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override                  { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override      { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

    // Parts that actually matter for us
    volatile bool deviceChanged = false;
    HANDLE        wakeEvent     = nullptr;

    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow,
                                                    ERole role,
                                                    LPCWSTR) override
    {
        if (flow == eRender && role == eMultimedia)
        {
            deviceChanged = true;
            if (wakeEvent)
                SetEvent(wakeEvent); // wake our main loop so it can recreate the device
        }
        return S_OK;
    }
};

// ============================================================================
// SECTION 4: AudioDevice for WASAPI loopback capture
// ----------------------------------------------------------------------------
// This is similar in spirit to your original AudioDevice, but instead of using
// IAudioRenderClient to *output* audio, we use IAudioCaptureClient with
// AUDCLNT_STREAMFLAGS_LOOPBACK to *capture* what the system is playing.
// ============================================================================

struct AudioDevice
{
    IMMDeviceEnumerator*   enumerator   = nullptr;
    IMMDevice*             endpoint     = nullptr;
    IAudioClient*          audioClient  = nullptr;
    IAudioCaptureClient*   captureClient= nullptr;
    AudioNotifications*    notifications= nullptr;

    WAVEFORMATEX*          mixFormat    = nullptr;  // format the device is using
    UINT32                 bufferFrames = 0;        // internal buffer size
};

AudioEvents createAudioEvents()
{
    AudioEvents events;
    events.wakeEvent = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    return events;
}

void destroyAudioEvents(AudioEvents* events)
{
    if (events->wakeEvent)
        CloseHandle(events->wakeEvent);
    events->wakeEvent = nullptr;
}

// Helper macro to early-return AudioDevice on COM failure
#define HR_CHECK(expr)                        \
    do {                                      \
        HRESULT hr__ = (expr);                \
        if (FAILED(hr__)) {                   \
            return AudioDevice{};             \
        }                                     \
    } while (0)

AudioDevice createLoopbackDevice(AudioEvents* events)
{
    AudioDevice device;

    // 1) Create device enumerator
    HR_CHECK(CoCreateInstance(__uuidof(MMDeviceEnumerator), NULL, CLSCTX_ALL,
                              __uuidof(IMMDeviceEnumerator),
                              (void**)&device.enumerator));

    // 2) Register for default-device change notifications
    device.notifications = new AudioNotifications;
    device.notifications->wakeEvent = events->wakeEvent;
    device.enumerator->RegisterEndpointNotificationCallback(device.notifications);

    // 3) Get default render endpoint (speakers/headphones etc.)
    HR_CHECK(device.enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia,
                                                        &device.endpoint));

    // 4) Activate IAudioClient on that endpoint
    HR_CHECK(device.endpoint->Activate(__uuidof(IAudioClient), CLSCTX_ALL, NULL,
                                       (void**)&device.audioClient));

    // 5) Get the device's mix format (sample rate, channels, sample type)
    HR_CHECK(device.audioClient->GetMixFormat(&device.mixFormat));

    // 6) Get device period (buffering timing)
    REFERENCE_TIME defaultDevicePeriod = 0;
    REFERENCE_TIME minDevicePeriod     = 0;
    HR_CHECK(device.audioClient->GetDevicePeriod(&defaultDevicePeriod,
                                                 &minDevicePeriod));

    // 7) Initialize WASAPI in:
    //    - shared mode
    //    - loopback capture (AUDCLNT_STREAMFLAGS_LOOPBACK)
    //    - event-driven buffering (AUDCLNT_STREAMFLAGS_EVENTCALLBACK)
    DWORD streamFlags = AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK;

    HR_CHECK(device.audioClient->Initialize(
        AUDCLNT_SHAREMODE_SHARED,
        streamFlags,
        defaultDevicePeriod,          // buffer duration
        0,                            // periodicity (0 = default)
        device.mixFormat,
        nullptr));

    // 8) Tell WASAPI which event to signal when data is ready
    HR_CHECK(device.audioClient->SetEventHandle(events->wakeEvent));

    // 9) Get the capture client (instead of render client)
    HR_CHECK(device.audioClient->GetService(__uuidof(IAudioCaptureClient),
                                            (void**)&device.captureClient));

    // 10) Get buffer size in frames
    HR_CHECK(device.audioClient->GetBufferSize(&device.bufferFrames));

    // 11) Start capturing
    HR_CHECK(device.audioClient->Start());

    return device;
}

void destroyAudioDevice(AudioDevice* device)
{
    if (!device) return;

    if (device->audioClient)
        device->audioClient->Stop();

    if (device->enumerator && device->notifications)
        device->enumerator->UnregisterEndpointNotificationCallback(device->notifications);

    if (device->notifications) {
        delete device->notifications;
        device->notifications = nullptr;
    }

    if (device->captureClient) {
        device->captureClient->Release();
        device->captureClient = nullptr;
    }

    if (device->audioClient) {
        device->audioClient->Release();
        device->audioClient = nullptr;
    }

    if (device->endpoint) {
        device->endpoint->Release();
        device->endpoint = nullptr;
    }

    if (device->enumerator) {
        device->enumerator->Release();
        device->enumerator = nullptr;
    }

    if (device->mixFormat) {
        CoTaskMemFree(device->mixFormat);
        device->mixFormat = nullptr;
    }
}

// ============================================================================
// SECTION 5: SpectrumData – ring buffer for time-domain samples
// ----------------------------------------------------------------------------
// We keep a circular buffer of the most recent FFT_SIZE samples, updated
// continuously from the loopback capture. When we have a full window, we
// compute the FFT and draw the spectrum.
// ============================================================================

struct SpectrumData
{
    float  timeDomain[FFT_SIZE] = {0.0f}; // latest samples
    int    writeIndex           = 0;      // circular index
    UINT64 totalSamplesWritten  = 0;      // for debug/learning

    // Simple version counter: increment each time we wrap around, i.e., each
    // time we have a "fresh" block of FFT_SIZE samples.
    volatile unsigned int version = 0;
};

// ============================================================================
// SECTION 6: Naive DFT (computeFFT) and spectrum computation
// ----------------------------------------------------------------------------
// For learning, we use a simple O(N^2) DFT. For real plugins, you'd use
// FFTW, KissFFT, or a platform-specific FFT.
// ============================================================================

void computeFFT(const float* in, std::complex<float>* out, int N)
{
    const float TWO_PI = 6.28318530717958647692f;
    for (int k = 0; k < N; ++k) {
        std::complex<float> sum(0.0f, 0.0f);
        for (int n = 0; n < N; ++n) {
            float phase = -TWO_PI * k * n / N;
            std::complex<float> w(cosf(phase), sinf(phase));
            sum += in[n] * w;
        }
        out[k] = sum;
    }
}

// take SpectrumData -> magnitude spectrum (first N/2 bins)
void computeSpectrum(const SpectrumData& spec, float* outMagnitudes, int N)
{
    // Optional: windowing (Hann, etc.). You can add this later.
    static std::complex<float> freqDomain[FFT_SIZE];

    computeFFT(spec.timeDomain, freqDomain, N);

    for (int k = 0; k < N / 2; ++k) {
        float re = freqDomain[k].real();
        float im = freqDomain[k].imag();
        float mag = sqrtf(re * re + im * im); // magnitude
        outMagnitudes[k] = mag;
    }
}

// ============================================================================
// SECTION 7: CLI spectrum drawing
// ----------------------------------------------------------------------------
// We map magnitudes to dB, then to vertical bar height, and draw using '#'.
// Terminal is cleared each frame with system("cls") for simplicity.
// ============================================================================

void drawSpectrumCLI(const float* mags, int binCount)
{
    const int maxHeight = 20; // rows
    const int step      = 4;  // skip some bins to reduce width

    for (int row = maxHeight; row >= 0; --row) {
        for (int k = 0; k < binCount; k += step) {
            float db = 20.0f * log10f(mags[k] + 1e-6f);
            float norm = (db + 60.0f) / 60.0f; // map -60..0 dB to 0..1
            if (norm < 0.0f) norm = 0.0f;
            if (norm > 1.0f) norm = 1.0f;
            int h = (int)(norm * maxHeight);
            if (h >= row)
                std::printf("#");
            else
                std::printf(" ");
        }
        std::printf("\n");
    }
}

// ============================================================================
// SECTION 8: Main loop – capturing loopback audio & visualizing spectrum
// ----------------------------------------------------------------------------
// This is the "example program" portion (similar to your original).
//
// Flow:
//  1) Initialize COM
//  2) Create AudioEvents + AudioDevice (loopback capture)
//  3) In a loop:
//       - Wait for WASAPI event
//       - Read all pending captured packets
//       - Mix to mono, push into SpectrumData ring buffer
//       - When a full FFT_SIZE block is ready, compute & draw spectrum
//       - Exit when ESC is pressed
// ============================================================================

int main()
{
    // 1) Initialize COM for multi-threaded use
    CoInitializeEx(nullptr, COINIT_MULTITHREADED | COINIT_DISABLE_OLE1DDE);

    // 2) Create wake event and loopback device
    AudioEvents events = createAudioEvents();
    AudioDevice device = createLoopbackDevice(&events);
    if (!device.audioClient || !device.captureClient || !device.mixFormat) {
        std::printf("Failed to initialize WASAPI loopback.\n");
        destroyAudioDevice(&device);
        destroyAudioEvents(&events);
        CoUninitialize();
        return -1;
    }

    SpectrumData spectrum;
    unsigned int lastVersion = 0;

    std::printf("WASAPI Loopback Spectrum Visualizer\n");
    std::printf("Press ESC to quit.\n");

    // 3) Main capture + visualize loop
    bool running = true;
    while (running) {
        // a) Handle quit key (ESC)
        if (GetAsyncKeyState(VK_ESCAPE) & 0x8000) {
            running = false;
            break;
        }

        // b) Wait for either: new audio data, or timeout (for responsiveness)
        DWORD waitResult = WaitForSingleObject(events.wakeEvent, 50);

        // Check if default device changed
        if (device.notifications && device.notifications->deviceChanged) {
            std::printf("\nDefault device changed, recreating loopback device...\n");
            device.notifications->deviceChanged = false;
            destroyAudioDevice(&device);
            device = createLoopbackDevice(&events);
            if (!device.audioClient || !device.captureClient || !device.mixFormat) {
                std::printf("Re-init failed. Exiting.\n");
                running = false;
                break;
            }
            continue;
        }

        if (waitResult == WAIT_TIMEOUT) {
            // No new data, just continue; this also gives us a chance to check ESC
            continue;
        }

        if (waitResult != WAIT_OBJECT_0) {
            std::printf("WaitForSingleObject error, exiting.\n");
            break;
        }

        // c) There should be data ready. Consume all pending packets.
        while (true) {
            UINT32 packetFrames = 0;
            HRESULT hr = device.audioClient->GetService(__uuidof(IAudioCaptureClient),
                                                        (void**)&device.captureClient);
            // (The above is a bit redundant; we could store captureClient once.
            //  It’s here so you can see how GetService would normally be used.)

            hr = device.captureClient->GetNextPacketSize(&packetFrames);
            if (FAILED(hr) || packetFrames == 0)
                break; // no more data right now

            BYTE*  pData = nullptr;
            UINT32 numFrames = 0;
            DWORD  flags = 0;
            hr = device.captureClient->GetBuffer(&pData, &numFrames, &flags, nullptr, nullptr);
            if (FAILED(hr)) {
                device.captureClient->ReleaseBuffer(0);
                break;
            }

            // For simplicity, assume float samples. In practice, you’d inspect
            // device.mixFormat->wFormatTag / SubFormat and convert if needed.
            float* floatData = reinterpret_cast<float*>(pData);
            int    channels  = device.mixFormat->nChannels;

            // d) Mix to mono and push into ring buffer
            for (UINT32 frame = 0; frame < numFrames; ++frame) {
                float mono = 0.0f;
                for (int ch = 0; ch < channels && ch < MAX_CHANNELS; ++ch) {
                    mono += floatData[frame * channels + ch];
                }
                mono /= (float)channels;

                // push into SpectrumData ring buffer
                spectrum.timeDomain[spectrum.writeIndex] = mono;
                spectrum.writeIndex = (spectrum.writeIndex + 1) % FFT_SIZE;
                spectrum.totalSamplesWritten++;

                if (spectrum.writeIndex == 0) {
                    spectrum.version++; // we just wrapped -> new full block
                }
            }

            device.captureClient->ReleaseBuffer(numFrames);
        }

        // e) If we have a new full block of FFT_SIZE samples, compute & draw
        if (spectrum.version != lastVersion) {
            lastVersion = spectrum.version;

            float mags[FFT_SIZE / 2];

            computeSpectrum(spectrum, mags, FFT_SIZE);

            system("cls"); // clear console (basic but fine for demo)
            std::printf("Sample rate: %u Hz, Channels: %u\n",
                        device.mixFormat->nSamplesPerSec,
                        device.mixFormat->nChannels);
            std::printf("Press ESC to quit.\n\n");

            drawSpectrumCLI(mags, FFT_SIZE / 2);
        }
    }

    // 4) Cleanup
    destroyAudioDevice(&device);
    destroyAudioEvents(&events);
    CoUninitialize();
    return 0;
}
