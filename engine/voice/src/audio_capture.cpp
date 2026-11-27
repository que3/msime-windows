// Standard library headers must be fully parsed before miniaudio's implementation section:
// MINIAUDIO_IMPLEMENTATION pulls in platform C headers and defines macros, after which first-time
// inclusion of <string>/<vector> (which reach <ctime>/<atomic>) can fail in that context.
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio.h"
#include "audio_capture.h"
namespace metasequoia::voice
{
namespace detail
{
// Hand-rolled UTF-8 <-> UTF-16 codec, free of platform APIs so the conversion is identical on every
// platform and testable without a device. Each wchar_t is treated as one UTF-16 code unit (on Windows
// wchar_t is exactly a 16-bit UTF-16 unit).
std::string WasapiEndpointIdToUtf8(const std::wstring &wide)
{
    std::string out;
    out.reserve(wide.size());
    for (std::size_t i = 0; i < wide.size(); ++i)
    {
        std::uint32_t cp = static_cast<std::uint32_t>(wide[i]) & 0xFFFFu;
        if (cp >= 0xD800u && cp <= 0xDBFFu && i + 1 < wide.size())
        {
            const std::uint32_t low = static_cast<std::uint32_t>(wide[i + 1]) & 0xFFFFu;
            if (low >= 0xDC00u && low <= 0xDFFFu)
            {
                cp = 0x10000u + ((cp - 0xD800u) << 10) + (low - 0xDC00u);
                ++i;
            }
        }
        if (cp < 0x80u)
        {
            out.push_back(static_cast<char>(cp));
        }
        else if (cp < 0x800u)
        {
            out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
        else if (cp < 0x10000u)
        {
            out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
        else
        {
            out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
    }
    return out;
}

std::wstring Utf8ToWasapiEndpointId(const std::string &utf8)
{
    std::wstring out;
    out.reserve(utf8.size());
    std::size_t i = 0;
    const std::size_t n = utf8.size();
    while (i < n)
    {
        const std::uint8_t c = static_cast<std::uint8_t>(utf8[i]);
        std::uint32_t cp = 0;
        std::size_t extra = 0;
        if (c < 0x80u)
        {
            cp = c;
        }
        else if ((c & 0xE0u) == 0xC0u)
        {
            cp = c & 0x1Fu;
            extra = 1;
        }
        else if ((c & 0xF0u) == 0xE0u)
        {
            cp = c & 0x0Fu;
            extra = 2;
        }
        else if ((c & 0xF8u) == 0xF0u)
        {
            cp = c & 0x07u;
            extra = 3;
        }
        else
        {
            ++i; // invalid lead byte, skip
            continue;
        }
        if (i + extra >= n)
            break;
        bool ok = true;
        for (std::size_t k = 1; k <= extra; ++k)
        {
            const std::uint8_t cc = static_cast<std::uint8_t>(utf8[i + k]);
            if ((cc & 0xC0u) != 0x80u)
            {
                ok = false;
                break;
            }
            cp = (cp << 6) | (cc & 0x3Fu);
        }
        if (!ok)
        {
            ++i;
            continue;
        }
        i += extra + 1;
        if (cp >= 0x10000u)
        {
            cp -= 0x10000u;
            out.push_back(static_cast<wchar_t>(0xD800u + (cp >> 10)));
            out.push_back(static_cast<wchar_t>(0xDC00u + (cp & 0x3FFu)));
        }
        else
        {
            out.push_back(static_cast<wchar_t>(cp));
        }
    }
    return out;
}
} // namespace detail

namespace
{
// ma_device_id -> a stable UTF-8 string. On Windows/WASAPI this is the endpoint id string; on other
// platforms (the library is also built on macOS/Linux CI) it degrades to a hex dump of the raw bytes,
// which still round-trips for matching but is not human-readable -- device selection in this product
// is Windows-only.
std::string DeviceIdToUtf8(const ma_device_id &id)
{
#if defined(_WIN32)
    std::wstring wide;
    for (std::size_t i = 0; i < sizeof(id.wasapi) / sizeof(id.wasapi[0]); ++i)
    {
        if (id.wasapi[i] == 0)
            break;
        wide.push_back(static_cast<wchar_t>(id.wasapi[i]));
    }
    return detail::WasapiEndpointIdToUtf8(wide);
#else
    static const char *digits = "0123456789abcdef";
    const auto *bytes = reinterpret_cast<const unsigned char *>(&id);
    std::string out;
    out.reserve(sizeof(id) * 2);
    for (std::size_t i = 0; i < sizeof(id); ++i)
    {
        out.push_back(digits[bytes[i] >> 4]);
        out.push_back(digits[bytes[i] & 0x0F]);
    }
    return out;
#endif
}

std::vector<AudioDeviceInfo> Enumerate(ma_device_type type)
{
    std::vector<AudioDeviceInfo> result;
    ma_context context;
    if (ma_context_init(nullptr, 0, nullptr, &context) != MA_SUCCESS)
        return result; // enumeration failure yields an empty list; never throws.
    ma_device_info *playback = nullptr;
    ma_uint32 playbackCount = 0;
    ma_device_info *capture = nullptr;
    ma_uint32 captureCount = 0;
    if (ma_context_get_devices(&context, &playback, &playbackCount, &capture, &captureCount) == MA_SUCCESS)
    {
        ma_device_info *infos = (type == ma_device_type_playback) ? playback : capture;
        const ma_uint32 count = (type == ma_device_type_playback) ? playbackCount : captureCount;
        result.reserve(count);
        for (ma_uint32 i = 0; i < count; ++i)
        {
            AudioDeviceInfo info;
            info.id = DeviceIdToUtf8(infos[i].id);
            info.name = infos[i].name; // miniaudio's name is already UTF-8.
            info.is_default = infos[i].isDefault != 0;
            result.push_back(std::move(info));
        }
    }
    ma_context_uninit(&context);
    return result;
}

// Find, among endpoints of the given type, the one whose serialized id equals utf8_id, and take its raw
// ma_device_id. On success returns true and fills out_id and out_context (the caller must uninit that
// context once the device is done with it).
bool ResolveDevice(ma_device_type type, const std::string &utf8_id, ma_context *out_context, ma_device_id *out_id)
{
    if (ma_context_init(nullptr, 0, nullptr, out_context) != MA_SUCCESS)
        return false;
    ma_device_info *playback = nullptr;
    ma_uint32 playbackCount = 0;
    ma_device_info *capture = nullptr;
    ma_uint32 captureCount = 0;
    bool found = false;
    if (ma_context_get_devices(out_context, &playback, &playbackCount, &capture, &captureCount) == MA_SUCCESS)
    {
        ma_device_info *infos = (type == ma_device_type_playback) ? playback : capture;
        const ma_uint32 count = (type == ma_device_type_playback) ? playbackCount : captureCount;
        for (ma_uint32 i = 0; i < count && !found; ++i)
        {
            if (DeviceIdToUtf8(infos[i].id) == utf8_id)
            {
                *out_id = infos[i].id;
                found = true;
            }
        }
    }
    if (!found)
        ma_context_uninit(out_context);
    return found;
}
} // namespace

std::vector<AudioDeviceInfo> EnumerateCaptureDevices()
{
    return Enumerate(ma_device_type_capture);
}

std::vector<AudioDeviceInfo> EnumeratePlaybackDevices()
{
    return Enumerate(ma_device_type_playback);
}

struct AudioCapture::Impl
{
    ma_device device{};
    ma_context context{};
    bool contextInitialized = false; // own context only when a specific endpoint is requested
    bool initialized = false;
    AudioCallback callback;
    std::atomic_bool failed{false};
    AudioCaptureError lastError{AudioCaptureError::None};
    static void receive(ma_device *device, void *, const void *input, ma_uint32 frames) noexcept
    {
        auto *self = static_cast<Impl *>(device->pUserData);
        if (!input || self->failed.load())
            return;
        try
        {
            if (self->callback)
                self->callback(static_cast<const float *>(input), frames);
        }
        catch (...)
        {
            self->failed = true;
        }
    }
};
AudioCapture::AudioCapture() : impl_(std::make_unique<Impl>())
{
}
AudioCapture::~AudioCapture()
{
    stop();
}
bool AudioCapture::start(AudioCallback callback)
{
    return start(AudioCaptureOptions{}, std::move(callback));
}
bool AudioCapture::start(const AudioCaptureOptions &options, AudioCallback callback)
{
    stop();
    impl_->lastError = AudioCaptureError::None;
    if (!callback)
    {
        impl_->lastError = AudioCaptureError::OpenFailed;
        return false;
    }

    // The loopback endpoint is a playback device (speaker/headset); the microphone is a recording
    // device. When a specific endpoint is requested, resolve it against the matching device type.
    const bool loopback = options.source == AudioSource::SystemLoopback;
    ma_device_id resolvedId{};
    const ma_device_id *deviceId = nullptr; // NULL = system default (and default-device auto rerouting).
    ma_context *contextPtr = nullptr;       // NULL = miniaudio's implicit context.
    if (!options.device_id.empty())
    {
        const ma_device_type enumType = loopback ? ma_device_type_playback : ma_device_type_capture;
        if (!ResolveDevice(enumType, options.device_id, &impl_->context, &resolvedId))
        {
            impl_->lastError = AudioCaptureError::DeviceNotFound;
            return false;
        }
        impl_->contextInitialized = true;
        deviceId = &resolvedId;
        contextPtr = &impl_->context;
    }

    impl_->callback = std::move(callback);
    impl_->failed = false;
    // Loopback and microphone both output mono 16 kHz float. In loopback mode the device descriptor is
    // still on the capture side; the requested playback endpoint id goes into config.capture.pDeviceID
    // (miniaudio's loopback convention).
    auto config = ma_device_config_init(loopback ? ma_device_type_loopback : ma_device_type_capture);
    config.capture.format = ma_format_f32;
    config.capture.channels = 1;
    config.capture.pDeviceID = deviceId;
    config.sampleRate = 16000;
    config.dataCallback = Impl::receive;
    config.pUserData = impl_.get();
    if (ma_device_init(contextPtr, &config, &impl_->device) != MA_SUCCESS)
    {
        impl_->callback = {};
        if (impl_->contextInitialized)
        {
            ma_context_uninit(&impl_->context);
            impl_->contextInitialized = false;
        }
        impl_->lastError = AudioCaptureError::OpenFailed;
        return false;
    }
    impl_->initialized = true;
    if (ma_device_start(&impl_->device) != MA_SUCCESS)
    {
        stop();
        impl_->lastError = AudioCaptureError::OpenFailed;
        return false;
    }
    return true;
}
void AudioCapture::stop()
{
    if (impl_->initialized)
    {
        ma_device_uninit(&impl_->device);
        impl_->initialized = false;
    }
    if (impl_->contextInitialized)
    {
        ma_context_uninit(&impl_->context);
        impl_->contextInitialized = false;
    }
    impl_->callback = {};
}
bool AudioCapture::callback_failed() const
{
    return impl_->failed.load();
}
AudioCaptureError AudioCapture::last_start_error() const
{
    return impl_->lastError;
}
} // namespace metasequoia::voice
