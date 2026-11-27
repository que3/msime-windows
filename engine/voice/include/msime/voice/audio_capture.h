#pragma once
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <vector>
namespace metasequoia::voice
{
// A capture endpoint: a microphone (recording endpoint) or a speaker/headset (playback endpoint,
// used as the target of system-audio loopback capture).
struct AudioDeviceInfo
{
    // WASAPI endpoint id (UTF-8). This is the MMDevice endpoint id (e.g. "{0.0.1.00000000}.{guid}").
    // It is stable across reboots and re-plugging the same device, so it is suitable for storing in
    // config to identify a device. The system-default device is not represented by this field (see
    // AudioCaptureOptions::device_id).
    std::string id;
    std::string name;        // display name (UTF-8)
    bool is_default = false; // the current system-default device
};

// Capture source: a microphone, or the system audio loopback (recording "what is being played").
enum class AudioSource
{
    Microphone,
    SystemLoopback
};

struct AudioCaptureOptions
{
    AudioSource source = AudioSource::Microphone;
    // Empty = system default (Microphone: default recording device; SystemLoopback: default playback
    // device). Non-empty = AudioDeviceInfo::id of a specific endpoint (from EnumerateCaptureDevices
    // for microphones, EnumeratePlaybackDevices for loopback). When the chosen device is not present,
    // start() does NOT fall back: it returns false and sets last_start_error() to DeviceNotFound, so
    // the caller can decide whether to retry with the default device.
    std::string device_id;
};

enum class AudioCaptureError
{
    None,
    DeviceNotFound, // the requested device_id is not currently enumerable
    OpenFailed      // the device exists but opening/starting it failed (in use, driver error, no callback)
};

// Enumerate capture endpoints. Returns an empty vector on failure (COM unavailable, backend without
// enumeration, etc.); never throws.
std::vector<AudioDeviceInfo> EnumerateCaptureDevices();  // microphones and other recording endpoints
std::vector<AudioDeviceInfo> EnumeratePlaybackDevices(); // speakers/headsets (loopback targets)

// A single capture instance. Output is always mono 16 kHz float PCM.
//
// Running several AudioCapture instances in one process at once (microphone + loopback + a dictation
// stream) is supported: each instance owns its own miniaudio device (and, when a specific endpoint is
// requested, its own ma_context). There is no process-wide mutable state in this translation unit.
//
// --- Two WASAPI-backend behaviours established from the miniaudio implementation, which phase B's
//     recorder must account for ---
//
// 1) Loopback delivers no data during silence (gaps in the timeline). A WASAPI loopback stream only
//    produces frames while audio is actually playing; when nothing plays, IAudioCaptureClient::GetBuffer
//    returns AUDCLNT_S_BUFFER_EMPTY. miniaudio's capture read loop (ma_device_read__wasapi in
//    miniaudio.h, around lines 24866-24890) uses a short 10 ms timeout for loopback and simply keeps
//    waiting ("continue") on an empty buffer; it does NOT synthesise silence frames and does NOT invoke
//    the callback. So the AudioCallback is not called at all during silent stretches, and this library
//    does not pad the gap. Phase B's recorder must insert silence based on frame arrival time to keep
//    the loopback and microphone streams aligned.
//
// 2) Automatic default-device rerouting only applies when the DEFAULT device is opened, and it applies
//    to both capture and loopback. miniaudio enables allowCaptureAutoStreamRouting only when
//    pDeviceID == NULL, i.e. no specific endpoint was requested (miniaudio.h around lines 24421-24427,
//    the condition covers capture / duplex / loopback). With it enabled, OnDefaultDeviceChanged (around
//    line 22475, which treats a loopback device's dataFlow as capture) and OnDeviceStateChanged (around
//    line 22381) automatically stop the old device and reopen on the new default when the default device
//    changes or is plugged/unplugged. Conversely, once a specific endpoint is given in options.device_id,
//    allowCaptureAutoStreamRouting stays off: if that endpoint disappears the stream just stalls and is
//    not switched, so the caller must detect it and reopen. This library installs no device-change
//    listener of its own.
class AudioCapture
{
  public:
    using AudioCallback = std::function<void(const float *, std::size_t)>;
    AudioCapture();
    ~AudioCapture();
    AudioCapture(const AudioCapture &) = delete;
    AudioCapture &operator=(const AudioCapture &) = delete;
    // Host grants microphone permission first, and serializes start/stop/destruction.
    // Callback runs on the capture thread; never call stop or destroy from it.
    bool start(AudioCallback callback); // default microphone; keeps the original behaviour.
    bool start(const AudioCaptureOptions &options, AudioCallback callback);
    void stop(); // idempotent; waits for the device callback before releasing it
    bool callback_failed() const;
    // Reason the most recent start() failed; reset to None once start() succeeds.
    AudioCaptureError last_start_error() const;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

namespace detail
{
// A WASAPI endpoint id is a UTF-16 (wchar_t) string in miniaudio; config stores UTF-8. These convert
// losslessly both ways, and are exposed for unit tests (no device needs to be opened). Characters
// outside the BMP are handled via UTF-16 surrogate pairs.
std::string WasapiEndpointIdToUtf8(const std::wstring &wide);
std::wstring Utf8ToWasapiEndpointId(const std::string &utf8);
} // namespace detail
} // namespace metasequoia::voice
