#include <msime/voice/audio_capture.h>
#include <cstdio>
#include <string>
#include <type_traits>
using metasequoia::voice::AudioCapture;
using metasequoia::voice::AudioCaptureError;
using metasequoia::voice::AudioCaptureOptions;
using metasequoia::voice::AudioSource;
namespace detail = metasequoia::voice::detail;

static_assert(!std::is_copy_constructible_v<AudioCapture>);

namespace
{
int failures = 0;
void check(bool ok, const char *what)
{
    if (!ok)
    {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}

// Lossless UTF-8 <-> UTF-16 round-trip of WASAPI endpoint ids: ASCII, a typical endpoint string, a
// non-ASCII device name, and a code point outside the BMP.
void test_id_roundtrip()
{
    const std::wstring samples[] = {
        L"", L"{0.0.1.00000000}.{a1b2c3d4-0000-1111-2222-334455667788}",
        // A CJK device name from code points; source stays ASCII (this TU is non-/utf-8).
        std::wstring{static_cast<wchar_t>(0x9ea6), static_cast<wchar_t>(0x514b), static_cast<wchar_t>(0x98ce)} + L" (Realtek Audio)", std::wstring{static_cast<wchar_t>(0xD83D), static_cast<wchar_t>(0xDE42)}, // U+1F642 surrogate pair
    };
    for (const auto &wide : samples)
    {
        const std::string utf8 = detail::WasapiEndpointIdToUtf8(wide);
        const std::wstring back = detail::Utf8ToWasapiEndpointId(utf8);
        check(back == wide, "device id utf8/utf16 round-trip");
    }
    check(detail::WasapiEndpointIdToUtf8(L"abc") == "abc", "ascii stays ascii");
}

// Requesting an endpoint id that certainly does not exist: start() must not fall back -- it returns
// false, reports DeviceNotFound, and never opens any device or crashes.
void test_missing_device()
{
    AudioCapture capture;
    AudioCaptureOptions options;
    options.source = AudioSource::Microphone;
    options.device_id = "<no-such-device-id-ever>";
    const bool started = capture.start(options, [](const float *, std::size_t) {});
    check(!started, "start on a missing device returns false");
    check(capture.last_start_error() == AudioCaptureError::DeviceNotFound, "missing device reports DeviceNotFound");
    check(!capture.callback_failed(), "no callback ran");

    // The loopback source resolves against playback endpoints; same missing-device semantics.
    AudioCapture loop;
    AudioCaptureOptions loopOptions;
    loopOptions.source = AudioSource::SystemLoopback;
    loopOptions.device_id = "<no-such-playback-id-ever>";
    check(!loop.start(loopOptions, [](const float *, std::size_t) {}), "loopback missing device returns false");
    check(loop.last_start_error() == AudioCaptureError::DeviceNotFound, "loopback missing device reports DeviceNotFound");
}

// An empty callback fails before any physical device is opened; several instances coexist.
void test_basic_contract()
{
    AudioCapture first, second;
    first.stop();
    first.stop();
    second.stop();
    check(!first.start(AudioCapture::AudioCallback{}), "empty callback fails before opening a device");
    check(!first.callback_failed(), "empty-callback start leaves no failure flag");
    check(!second.callback_failed(), "second instance independent");
}
} // namespace

int main()
{
    test_id_roundtrip();
    test_missing_device();
    test_basic_contract();
    if (failures != 0)
        std::fprintf(stderr, "%d check(s) failed\n", failures);
    return failures == 0 ? 0 : 1;
}
