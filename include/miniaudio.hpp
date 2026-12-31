#pragma once
// C++17/C++23 RAII wrapper for miniaudio 0.11.26: Decoder (WAV, FLAC, MP3 to samples), Encoder (WAV files), Device
// (playback or capture with a callback), devices() and Engine with its Sounds. Errors carry the MA_* result
// (miniaudio::errc) as std::error_code.
//
// Samples are std::int16_t or float (-1..1), interleaved: left, right, left, right... A frame is one sample of
// every channel.
//
// Every object can be moved: the C structs, which must stay where they were initialized, live on the heap. After a
// move from it every call gives errc::invalid_args. One object: from one thread at a time.
//
// Windows: C turns COM on (MTA) in the thread that opens a Device or an Engine, and off when it is closed there. Closed
// in another thread, it stays on in the first one. A thread with windows calls its own OleInitialize before open().

#include <miniaudio.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace miniaudio {

// Everything up to the compatibility block is shared by the C++17 and C++23 variants below: one category object, so
// error codes compare equal in a program that mixes both standards.

// The MA_* results that files and devices give: e.code == miniaudio::errc::no_device. Any other one is
// static_cast<miniaudio::errc>(MA_...).
enum class errc {
    error = MA_ERROR, // C knows no more
    invalid_args = MA_INVALID_ARGS,
    invalid_operation = MA_INVALID_OPERATION,
    out_of_memory = MA_OUT_OF_MEMORY,
    out_of_range = MA_OUT_OF_RANGE,
    access_denied = MA_ACCESS_DENIED,
    does_not_exist = MA_DOES_NOT_EXIST,
    too_many_open_files = MA_TOO_MANY_OPEN_FILES,
    invalid_file = MA_INVALID_FILE,
    too_big = MA_TOO_BIG,
    is_directory = MA_IS_DIRECTORY,
    at_end = MA_AT_END, // never given here: the end of the data is not an error
    busy = MA_BUSY,
    io_error = MA_IO_ERROR,
    unavailable = MA_UNAVAILABLE,
    bad_seek = MA_BAD_SEEK,
    deadlock = MA_DEADLOCK,
    not_implemented = MA_NOT_IMPLEMENTED,
    invalid_data = MA_INVALID_DATA,
    timeout = MA_TIMEOUT,
    format_not_supported = MA_FORMAT_NOT_SUPPORTED,
    device_type_not_supported = MA_DEVICE_TYPE_NOT_SUPPORTED,
    share_mode_not_supported = MA_SHARE_MODE_NOT_SUPPORTED,
    no_backend = MA_NO_BACKEND,
    no_device = MA_NO_DEVICE,
    api_not_found = MA_API_NOT_FOUND,
    invalid_device_config = MA_INVALID_DEVICE_CONFIG,
    backend_not_enabled = MA_BACKEND_NOT_ENABLED,
    device_not_initialized = MA_DEVICE_NOT_INITIALIZED,
    device_not_started = MA_DEVICE_NOT_STARTED,
    device_not_stopped = MA_DEVICE_NOT_STOPPED,
    failed_to_init_backend = MA_FAILED_TO_INIT_BACKEND,
    failed_to_open_backend_device = MA_FAILED_TO_OPEN_BACKEND_DEVICE,
    failed_to_start_backend_device = MA_FAILED_TO_START_BACKEND_DEVICE,
    failed_to_stop_backend_device = MA_FAILED_TO_STOP_BACKEND_DEVICE,
};

} // namespace miniaudio

template <>
struct std::is_error_code_enum<miniaudio::errc> : std::true_type {};

namespace miniaudio {

// name() "miniaudio", message() is ma_result_description.
inline const std::error_category& category() noexcept
{
    struct Category : std::error_category {
        const char* name() const noexcept override { return "miniaudio"; }
        std::string message(int c) const override { return ma_result_description(static_cast<ma_result>(c)); }
        // So that e.code == std::errc::no_such_file_or_directory holds for every function that opens a file.
        std::error_condition default_error_condition(int c) const noexcept override
        {
            switch (c) {
            case MA_INVALID_ARGS: return std::errc::invalid_argument;
            case MA_OUT_OF_MEMORY: return std::errc::not_enough_memory;
            case MA_ACCESS_DENIED: return std::errc::permission_denied;
            case MA_DOES_NOT_EXIST: return std::errc::no_such_file_or_directory;
            default: return {c, *this};
            }
        }
    };
    static const Category c;
    return c;
}

inline std::error_code make_error_code(errc e) noexcept { return {static_cast<int>(e), category()}; }

struct Error {
    std::error_code code; // compare: e.code == miniaudio::errc::no_device
    std::string message;  // code.message(), or a clearer text for the errors the wrapper itself finds
};

struct Format {
    std::uint32_t channels = 2; // 1..254
    std::uint32_t sampleRate = 48000;
};

template <class Sample>
struct Audio {
    std::vector<Sample> samples; // interleaved
    Format format;

    std::size_t frames() const noexcept { return format.channels == 0 ? 0 : samples.size() / format.channels; }
};

// A sound device of the system, from devices(). DeviceInfo{} is the default device of the first sound system
// (backend) that works.
struct DeviceInfo {
    std::string name; // UTF-8
    bool isDefault = false;
    std::optional<ma_backend> backend;
    std::optional<ma_device_id> id; // belongs to the backend; empty: its default device
};

// Needs no sound card: time passes and the callback is called, but nobody hears it, and a capture gives silence. For
// tests and servers.
inline DeviceInfo silentDevice()
{
    DeviceInfo d;
    d.backend = ma_backend_null;
    return d;
}

struct Devices {
    std::vector<DeviceInfo> playback, capture;
};

} // namespace miniaudio

// C++23: std::expected and std::span. Older: the header-only tl::expected and span-lite (which
// itself uses std::span in C++20), fetched by CMake and installed next to this header.
// Each variant opens its own inline namespace, so a program mixing C++17 and C++23 targets gets
// distinct symbols instead of one inline function name with two different return types.
#if __has_include(<version>)
#include <version>
#endif
#if defined(__cpp_lib_expected) && __cpp_lib_expected >= 202202L
#include <expected>
#include <span>
namespace miniaudio { inline namespace cxx23 {
using std::expected;
using std::span;
using std::unexpected;
#else
#include <nonstd/span.hpp>
#include <tl/expected.hpp>
namespace miniaudio { inline namespace cxx17 {
using nonstd::span;
using tl::expected;
using tl::unexpected;
#endif

template <class T>
using Result = expected<T, Error>;

// The exception API for every function: throws std::system_error(code, message).
template <class T>
T orThrow(Result<T> r)
{
    if (!r) {
        const Error& e = r.error();
        if (e.message == e.code.message())
            throw std::system_error(e.code); // what() would repeat the same text twice
        throw std::system_error(e.code, e.message);
    }
    if constexpr (!std::is_void_v<T>)
        return std::move(*r);
}

// What every function reads: a std::string, std::string_view or literal (without its NUL), a std::vector, std::array
// or span of std::uint8_t. Does not own the bytes: like a std::string_view, it is for parameters.
class Input : public span<const std::uint8_t> {
    using Span = span<const std::uint8_t>;

public:
    Input() = default;

    template <class T, std::enable_if_t<std::is_convertible_v<const T&, Span>, int> = 0>
    Input(const T& data) : Span(data)
    {
    }

    // Not a char*: it may point to a buffer without a NUL. Say std::string_view(p) or std::string_view(p, n).
    template <class T, std::enable_if_t<!std::is_convertible_v<const T&, Span> &&
                                            std::is_convertible_v<const T&, std::string_view> &&
                                            !std::is_convertible_v<const T&, const char*>, int> = 0>
    Input(const T& text) : Input(std::string_view(text), 0)
    {
    }

    // So that f({ptr, size}) and f({first, last}) work as with a span. An empty range is not handed on:
    // span-lite dereferences its first iterator, which MSVC Debug refuses.
    template <class It, std::enable_if_t<std::is_constructible_v<Span, It, std::size_t>, int> = 0>
    Input(It first, std::size_t size) : Span(size == 0 ? Span() : Span(first, size))
    {
    }

    template <class It, class End, std::enable_if_t<!std::is_convertible_v<End, std::size_t> &&
                                                        std::is_constructible_v<Span, It, End>, int> = 0>
    Input(It first, End last) : Span(first == last ? Span() : Span(first, last))
    {
    }

    // A literal or a constant array: all of it, except one NUL at the end. So also what follows the text in a
    // const char field[64]: the text alone is std::string_view(field, length).
    template <std::size_t N>
    Input(const char (&text)[N]) : Input(std::string_view(text, text[N - 1] == '\0' ? N - 1 : N), 0)
    {
    }

    // A buffer, not text: say how much of it is data, std::string_view(buf, n).
    template <std::size_t N>
    Input(char (&)[N]) = delete;

private:
    Input(std::string_view s, int) : Span(reinterpret_cast<const std::uint8_t*>(s.data()), s.size()) {}
};

namespace detail {

inline unexpected<Error> fail(std::error_code code, const char* message = nullptr)
{
    return unexpected<Error>(Error{code, message ? std::string(message) : code.message()});
}
inline unexpected<Error> fail(ma_result r, const char* message = nullptr) { return fail(static_cast<errc>(r), message); }
inline Result<void> check(ma_result r)
{
    if (r != MA_SUCCESS)
        return fail(r);
    return {};
}
// What C gives for a NULL object.
inline unexpected<Error> movedFrom() { return fail(errc::invalid_args, "the object was moved from"); }

template <class Sample>
inline constexpr ma_format formatOf = std::is_same_v<Sample, float> ? ma_format_f32 : ma_format_s16;
template <class Sample>
inline constexpr bool isSample = std::is_same_v<Sample, float> || std::is_same_v<Sample, std::int16_t>;

inline bool goodChannels(std::uint32_t n) noexcept { return n >= MA_MIN_CHANNELS && n <= MA_MAX_CHANNELS; }

// C would open the file named by the part before the NUL.
inline bool hasNul(const std::filesystem::path& p)
{
    return p.native().find(std::filesystem::path::value_type()) != std::filesystem::path::string_type::npos;
}

#ifdef _WIN32
// This thread and no other one. The id alone is not enough: Windows gives the one of an ended thread away again
// (measured: at the earliest 1380 threads later). Nor is the number: every exe and DLL counts for itself.
inline std::pair<std::thread::id, std::uint64_t> thisThread() noexcept
{
    static std::atomic<std::uint64_t> last{0};
    thread_local std::uint64_t mine = 0;
    if (mine == 0)
        mine = ++last;
    return {std::this_thread::get_id(), mine};
}
#endif

// A connection to a sound system. Must not move: devices point to it.
struct Context {
    ma_context c{};
    bool open = false;
#ifdef _WIN32
    std::pair<std::thread::id, std::uint64_t> opener;
#endif
    Context() = default;
    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;
    ~Context() { close(); }
    ma_result init(const ma_backend* backends, ma_uint32 count) noexcept
    {
        const ma_result r = ma_context_init(backends, count, nullptr, &c);
        open = r == MA_SUCCESS;
#ifdef _WIN32
        opener = thisThread();
#endif
        return r;
    }
    void close() noexcept
    {
        if (!std::exchange(open, false))
            return;
#ifdef _WIN32
        // C has turned COM on in the thread that opened the context, and would now turn it off in this one.
        if (opener != thisThread())
            c.win32.CoInitializeResult = -1;
#endif
        ma_context_uninit(&c);
    }
};

// Calls use() with the context of the wanted backend, or of each one in C's order of preference until use() succeeds.
// Never with the null backend, unless it is the wanted one: C ends its own list with it, so without a sound card it
// opens a device that nobody hears and calls that a success.
template <class Use>
ma_result withBackend(const std::optional<ma_backend>& wanted, Context& context, Use use)
{
    ma_backend list[ma_backend_null + 1];
    ma_uint32 left = 0;
    if (wanted)
        list[left++] = *wanted;
    else
        for (int i = 0; i < ma_backend_custom; ++i)
            list[left++] = static_cast<ma_backend>(i);
    list[left++] = ma_backend_null; // so that C never fails: it would leak handles and leave COM on in this thread

    ma_result first = MA_NO_BACKEND; // the reason from the most preferred backend that got as far as use()
    for (const ma_backend* next = list; context.init(next, left) == MA_SUCCESS;) {
        const ma_backend backend = context.c.backend;
        if (backend != ma_backend_null || wanted == ma_backend_null) {
            const ma_result r = use();
            if (r == MA_SUCCESS)
                return r;
            if (first == MA_NO_BACKEND)
                first = r;
        }
        context.close();
        if (backend == ma_backend_null)
            break;
        for (bool found = false; !found; ++next, --left)
            found = *next == backend;
    }
    return first;
}

inline unexpected<Error> failOpen(ma_result r)
{
    return fail(r, r == MA_NO_BACKEND ? "no working sound system: no sound card, or no driver or sound server" : nullptr);
}

} // namespace detail

// The sound devices, of the first sound system that works or of the given one.
// Errors: errc::no_backend (none works).
inline Result<Devices> devices(std::optional<ma_backend> backend = std::nullopt)
{
    detail::Context context;
    Devices all;
    const ma_result r = detail::withBackend(backend, context, [&] {
        ma_device_info *playback, *capture; // belong to the context
        ma_uint32 playbacks, captures;
        const ma_result got = ma_context_get_devices(&context.c, &playback, &playbacks, &capture, &captures);
        const auto copy = [&](const ma_device_info* from, ma_uint32 n, std::vector<DeviceInfo>& to) {
            for (ma_uint32 i = 0; i < n; ++i)
                to.push_back({from[i].name, from[i].isDefault != MA_FALSE, context.c.backend, from[i].id});
        };
        if (got == MA_SUCCESS) {
            copy(playback, playbacks, all.playback);
            copy(capture, captures, all.capture);
        }
        return got;
    });
    if (r != MA_SUCCESS)
        return detail::failOpen(r);
    return all;
}

// Reads a WAV, FLAC or MP3 sound as samples of the wanted type; C converts them. Channels and sample rate stay as they
// are in the file. Move-only.
// A cut or damaged file gives the samples that can still be read and then ends, without an error, as in C. length() shows
// that some are missing for a FLAC that says its length and an MP3 with a Xing or LAME tag, but not for an ordinary WAV.
template <class Sample>
class Decoder {
    static_assert(detail::isSample<Sample>, "samples are std::int16_t or float");

public:
    // Errors: does_not_exist, access_denied..., invalid_file or no_backend (not such a sound, or its start is damaged).
    static Result<Decoder> open(const std::filesystem::path& file)
    {
        if (detail::hasNul(file))
            return detail::fail(errc::invalid_args, "the path contains a NUL");
        auto s = std::make_unique<State>();
#ifdef _WIN32
        return start(std::move(s), ma_decoder_init_file_w, file.c_str());
#else
        return start(std::move(s), ma_decoder_init_file, file.c_str());
#endif
    }

    // Copies the bytes of a sound file, so they may go away. Errors: as open(); invalid_args for no bytes at all.
    static Result<Decoder> fromMemory(Input data)
    {
        auto s = std::make_unique<State>();
        s->data.assign(data.data(), data.data() + data.size());
        const void* const p = s->data.data();
        const std::size_t size = s->data.size();
        return start(std::move(s), ma_decoder_init_memory, p, size);
    }

    Format format() const noexcept
    {
        return s_ ? Format{s_->decoder.outputChannels, s_->decoder.outputSampleRate} : Format{0, 0};
    }

    // In frames, as the file says. 0 also when a FLAC file does not say it. Of a cut PCM or float WAV: only what is left.
    // For an MP3 without a Xing or LAME tag C decodes all of the file to count, so ask once.
    Result<std::uint64_t> length()
    {
        if (!s_)
            return detail::movedFrom();
        ma_uint64 n = 0;
        if (const ma_result r = ma_decoder_get_length_in_pcm_frames(&s_->decoder, &n); r != MA_SUCCESS)
            return detail::fail(r);
        return n;
    }

    // The frame that read() gives next.
    std::uint64_t position() const noexcept { return s_ ? s_->position : 0; }

    // Errors: bad_seek (past the end, or damaged data on the way); the position is then as before. seek(length()) is fine.
    // In a damaged file C cannot always find the way back: the position is then 0, or the same number at another place.
    Result<void> seek(std::uint64_t frame)
    {
        if (!s_)
            return detail::movedFrom();
        const std::uint64_t before = s_->position;
        if (go(frame))
            return {};
        go(0);
        if (!go(before))
            go(0);
        return detail::fail(errc::bad_seek, "cannot seek there: past the end, or the data is damaged");
    }

    // Fills the buffer with the next samples and gives the filled part of it: whole frames, empty at the end.
    // Errors: invalid_args (the buffer is too small for one frame).
    Result<span<Sample>> read(span<Sample> buffer)
    {
        if (!s_)
            return detail::movedFrom();
        const std::size_t channels = s_->decoder.outputChannels;
        if (buffer.size() < channels)
            return detail::fail(errc::invalid_args, "the buffer is too small for one frame");
        ma_uint64 frames = 0;
        const ma_result r = ma_decoder_read_pcm_frames(&s_->decoder, buffer.data(), buffer.size() / channels, &frames);
        if (r != MA_SUCCESS && r != MA_AT_END)
            return detail::fail(r);
        s_->position += frames;
        return buffer.first(static_cast<std::size_t>(frames) * channels);
    }

    // Everything from position() to the end. A short file can hold hours of silence, hence the limit; e.g. ten minutes
    // are 600 * format().sampleRate. Errors: too_big (over maxFrames; the position is then as after a failed seek()).
    // Like any std::vector, the samples can throw std::bad_alloc.
    Result<Audio<Sample>> readAll(std::size_t maxFrames)
    {
        if (!s_)
            return detail::movedFrom();
        const std::uint64_t start = position();
        const std::size_t channels = s_->decoder.outputChannels;
        Audio<Sample> audio{{}, format()};
        std::vector<Sample> over(channels);
        std::size_t used = 0; // frames
        for (;;) {
            const std::size_t room = std::min<std::size_t>(maxFrames - used, used < 4096 ? 4096 : used);
            if (room != 0)
                audio.samples.resize((used + room) * channels);
            const auto got = read(room != 0 ? span<Sample>(audio.samples).subspan(used * channels) : span<Sample>(over));
            if (!got)
                return unexpected<Error>(got.error());
            if (got->empty())
                break;
            if (room == 0) {
                (void)seek(start);
                return detail::fail(errc::too_big, "the sound is longer than the limit");
            }
            used += got->size() / channels;
        }
        audio.samples.resize(used * channels);
        audio.samples.shrink_to_fit();
        return audio;
    }

    // For the parts of miniaudio this wrapper leaves out; NULL when moved from. Do not uninit it.
    ma_decoder* native() const noexcept { return s_ ? &s_->decoder : nullptr; }

private:
    struct State {
        std::vector<std::uint8_t> data; // C reads from it as long as the decoder lives
        ma_decoder decoder{};
        std::uint64_t position = 0; // C's own one is wrong after a seek past the end
        bool open = false;
        State() = default;
        State(const State&) = delete;
        State& operator=(const State&) = delete;
        ~State()
        {
            if (open)
                ma_decoder_uninit(&decoder);
        }
    };

    template <class Init, class... Source>
    static Result<Decoder> start(std::unique_ptr<State> s, Init init, Source... source)
    {
        const ma_decoder_config config = ma_decoder_config_init(detail::formatOf<Sample>, 0, 0); // 0: as in the file
        const ma_result r = init(source..., &config, &s->decoder);
        if (r != MA_SUCCESS)
            return detail::fail(r, r == MA_INVALID_FILE || r == MA_NO_BACKEND
                                       ? "not a WAV, FLAC or MP3 sound, or its start is damaged"
                                       : nullptr);
        s->open = true;
        if (s->decoder.outputSampleRate == 0) // C takes such a FLAC file, then an Engine fails on it
            return detail::fail(errc::invalid_file, "the sound says it has 0 Hz");
        Decoder d;
        d.s_ = std::move(s);
        return d;
    }

    // Where the data of the file is. For an MP3 with a LAME tag (most of them) this counts the frames that C skips at
    // the start too, so it is ahead of position().
    std::uint64_t cursor() const noexcept
    {
        ma_uint64 n = 0;
        ma_data_source_get_cursor_in_pcm_frames(s_->decoder.pBackend, &n);
        return n;
    }

    bool go(std::uint64_t frame) noexcept
    {
        ma_decoder* const d = &s_->decoder;
        if (cursor() == frame && s_->position != frame)
            ma_decoder_seek_to_pcm_frame(d, 0); // C compares with that cursor, and would stay where it is
        // For WAV and FLAC C stops at the end and calls that a success.
        if (ma_decoder_seek_to_pcm_frame(d, frame) != MA_SUCCESS || cursor() < frame)
            return false;
        s_->position = frame;
        return true;
    }

    Decoder() = default;
    std::unique_ptr<State> s_;
};

// Writes a WAV file: 16-bit integers or 32-bit floats. Move-only.
template <class Sample>
class Encoder {
    static_assert(detail::isSample<Sample>, "samples are std::int16_t or float");

public:
    // Makes the file, or replaces it. Errors: invalid_args (the format; the old file then stays); errors of the file
    // system are errno values: e.code == std::errc::no_such_file_or_directory.
    static Result<Encoder> create(const std::filesystem::path& file, Format format)
    {
        if (detail::hasNul(file))
            return detail::fail(errc::invalid_args, "the path contains a NUL");
        // C writes any numbers (16 bits of the channels), also into a file that it then refuses to read.
        if (!detail::goodChannels(format.channels) || format.sampleRate == 0 ||
            format.sampleRate > ma_standard_sample_rate_max)
            return detail::fail(errc::invalid_args, "1 to 254 channels and 1 to 384000 Hz are needed");
        Encoder e;
        e.s_ = std::make_unique<State>();
        errno = 0;
        e.s_->file.open(file, std::ios::binary | std::ios::trunc);
        e.s_->checkFile();
        if (e.s_->error != 0)
            return e.s_->failed();
        const ma_encoder_config config =
            ma_encoder_config_init(ma_encoding_format_wav, detail::formatOf<Sample>, format.channels, format.sampleRate);
        const ma_result r = ma_encoder_init(onWrite, onSeek, e.s_.get(), &config, &e.s_->encoder);
        if (r != MA_SUCCESS)
            return detail::fail(r);
        e.s_->open = true;
        if (e.s_->error != 0)
            return e.s_->failed();
        return e;
    }

    // Errors: invalid_args (not whole frames), too_big (a WAV file holds at most 4 GiB; nothing is written),
    // invalid_operation (closed), errno values such as std::errc::no_space_on_device. After an errno value the file is
    // damaged and every later call gives the same error.
    Result<void> write(span<const Sample> samples)
    {
        if (!s_)
            return detail::movedFrom();
        if (s_->error != 0)
            return s_->failed();
        if (!s_->open)
            return detail::fail(errc::invalid_operation, "the encoder is closed");
        const std::size_t channels = s_->encoder.config.channels;
        if (samples.size() % channels != 0)
            return detail::fail(errc::invalid_args, "the samples are not whole frames");
        // C would go on and leave wrong sizes in the header, which count this and the 36 bytes in front of it.
        if (samples.size() > (0xFFFFFFFFu - 36 - s_->bytes) / sizeof(Sample))
            return detail::fail(errc::too_big, "a WAV file holds at most 4 GiB");
        if (samples.empty())
            return {};
        const ma_result r = ma_encoder_write_pcm_frames(&s_->encoder, samples.data(), samples.size() / channels, nullptr);
        if (r != MA_SUCCESS)
            return detail::fail(r);
        if (s_->error != 0) // C calls that a success
            return s_->failed();
        s_->bytes += static_cast<std::uint32_t>(samples.size() * sizeof(Sample));
        return {};
    }

    // The destructor closes the file too, but cannot tell that the last bytes did not fit on the disk.
    // Errors: errno values, invalid_operation (closed already).
    Result<void> close()
    {
        if (!s_)
            return detail::movedFrom();
        if (!s_->open && s_->error == 0)
            return detail::fail(errc::invalid_operation, "the encoder is closed");
        s_->close();
        if (s_->error != 0)
            return s_->failed();
        return {};
    }

private:
    // The file is ours, not C's: C ignores the result of fclose, which is where a full disk shows.
    struct State {
        ma_encoder encoder{};
        std::ofstream file;
        int error = 0;           // errno of the first failure
        std::uint32_t bytes = 0; // of samples
        bool open = false;
        State() = default;
        State(const State&) = delete;
        State& operator=(const State&) = delete;
        ~State() { close(); }

        void close()
        {
            if (!std::exchange(open, false))
                return;
            ma_encoder_uninit(&encoder);
            errno = 0;
            file.close();
            checkFile();
        }
        void checkFile() noexcept
        {
            if (!file && error == 0)
                error = errno != 0 ? errno : EIO;
        }
        unexpected<Error> failed() const { return detail::fail(std::error_code(error, std::generic_category())); }
    };

    // C always hears that all went well: it would leak memory when the first write fails. The state keeps the error.
    static ma_result onWrite(ma_encoder* e, const void* data, std::size_t size, std::size_t* written)
    {
        State& s = *static_cast<State*>(e->pUserData);
        errno = 0;
        s.file.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
        s.checkFile();
        *written = size;
        return MA_SUCCESS;
    }
    static ma_result onSeek(ma_encoder* e, ma_int64 offset, ma_seek_origin origin)
    {
        State& s = *static_cast<State*>(e->pUserData);
        errno = 0;
        s.file.seekp(static_cast<std::ofstream::off_type>(offset), origin == ma_seek_origin_start     ? std::ios::beg
                                                                   : origin == ma_seek_origin_current ? std::ios::cur
                                                                                                      : std::ios::end);
        s.checkFile();
        return MA_SUCCESS;
    }

    Encoder() = default;
    std::unique_ptr<State> s_;
};

// Plays or records through a callback. Opened stopped: call start(). Move-only; the destructor stops it.
//
// The callback runs on a thread of the sound system that must never wait: no memory allocation, no file, no lock that
// another thread may hold for long, or the sound breaks up. Exchange data through std::atomic or a lock-free queue.
// - If it throws, the device goes on with silence and the callback is not called again; failed() turns true, and the
//   next stop() or start() throws that exception.
// - start() and stop() in it give errc::deadlock. The device may even be destroyed in it: the callback is then not
//   called again, and another thread closes the device (and destroys the callback) once it has returned.
class Device {
public:
    // fill gets the buffer to play, whole frames of silence, and writes samples to it. miniaudio converts them to what
    // the device wants. Errors: invalid_args (channels over 254, a rate outside of 8000..384000 Hz, an empty function),
    // no_backend, no_device and others of the sound system.
    static Result<Device> playback(Format format, std::function<void(span<float>)> fill, const DeviceInfo& where = {})
    {
        return open<float, ma_device_type_playback>(format, std::move(fill), where);
    }
    static Result<Device> playback(Format format, std::function<void(span<std::int16_t>)> fill, const DeviceInfo& where = {})
    {
        return open<std::int16_t, ma_device_type_playback>(format, std::move(fill), where);
    }

    // take gets the samples just recorded, whole frames; copy what you want to keep. Errors: as playback().
    static Result<Device> capture(Format format, std::function<void(span<const float>)> take, const DeviceInfo& where = {})
    {
        return open<float, ma_device_type_capture>(format, std::move(take), where);
    }
    static Result<Device> capture(Format format, std::function<void(span<const std::int16_t>)> take, const DeviceInfo& where = {})
    {
        return open<std::int16_t, ma_device_type_capture>(format, std::move(take), where);
    }

    // Already started or stopped: no effect. After stop() returns the callback is not running. Both throw what the
    // callback threw; start() only what it threw before the call, so never something by chance.
    Result<void> start() { return change(ma_device_start, false); }
    Result<void> stop() { return change(ma_device_stop, true); }

    // Also false when the system stopped it, e.g. because the sound card was unplugged.
    bool isRunning() const noexcept { return s_ && ma_device_is_started(&s_->device); }

    // Did the callback throw? See above.
    bool failed() const noexcept { return s_ && s_->failed.load(std::memory_order_acquire); }

    // For the parts of miniaudio this wrapper leaves out; NULL when moved from. Do not uninit it.
    ma_device* native() const noexcept { return s_ ? &s_->device : nullptr; }

private:
    struct State {
        std::function<void(void* out, const void* in, std::size_t samples)> callback;
        std::size_t channels = 0;
        std::size_t sampleSize = 0;
        std::atomic<std::thread::id> inCallback{std::thread::id()}; // the thread that runs the callback now
        std::atomic<bool> failed{false};                            // exception is set, and is this thread's to read
        std::atomic<bool> closing{false};
        std::atomic<bool> changing{false}; // a thread is in start() or stop()
        std::exception_ptr exception;
        detail::Context context;
        ma_device device{};
        bool open = false;
        State() = default;
        State(const State&) = delete;
        State& operator=(const State&) = delete;
        ~State()
        {
            if (open)
                ma_device_uninit(&device); // before the context; waits for the callback
        }
        bool calledFromCallback() const noexcept { return inCallback.load() == std::this_thread::get_id(); }
    };
    static_assert(std::atomic<std::thread::id>::is_always_lock_free, "the callback must not wait for a lock");

    struct Close {
        void operator()(State* s) const noexcept
        {
            if (!s->calledFromCallback()) {
                delete s;
                return;
            }
            // ma_device_uninit would wait for this very thread. It does not wait for start(), in which another thread
            // may still be: the first callback can come before start() has returned.
            s->closing = true;
            try {
                std::thread([s] {
                    while (s->changing)
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    delete s;
                }).detach();
            } catch (...) { // no thread to be had: the device stays open and silent
            }
        }
    };

    static void onData(ma_device* device, void* out, const void* in, ma_uint32 frames) noexcept
    {
        State& s = *static_cast<State*>(device->pUserData);
        if (s.failed.load(std::memory_order_acquire) || s.closing)
            return; // C has filled the output with silence
        s.inCallback = std::this_thread::get_id();
        try {
            s.callback(out, in, frames * s.channels);
        } catch (...) {
            s.exception = std::current_exception();
            if (out)
                std::memset(out, 0, frames * s.channels * s.sampleSize);
            s.failed.store(true, std::memory_order_release);
        }
        s.inCallback = std::thread::id();
    }

    template <class Sample, ma_device_type type, class F>
    static Result<Device> open(Format format, F f, const DeviceInfo& where)
    {
        // With less than 100 Hz C starts the null device but never calls the callback; the range is C's own.
        if (!f || !detail::goodChannels(format.channels) || format.sampleRate < ma_standard_sample_rate_min ||
            format.sampleRate > ma_standard_sample_rate_max)
            return detail::fail(errc::invalid_args, "a callback, 1 to 254 channels and 8000 to 384000 Hz are needed");
        Device d;
        d.s_.reset(new State);
        State& s = *d.s_;
        s.channels = format.channels;
        s.sampleSize = sizeof(Sample);
        ma_device_config config = ma_device_config_init(type);
        config.sampleRate = format.sampleRate;
        config.dataCallback = onData;
        config.pUserData = &s;
        const ma_device_id* const id = where.id ? &*where.id : nullptr;
        if constexpr (type == ma_device_type_playback) {
            s.callback = [f = std::move(f)](void* out, const void*, std::size_t n) { f({static_cast<Sample*>(out), n}); };
            config.playback.format = detail::formatOf<Sample>;
            config.playback.channels = format.channels;
            config.playback.pDeviceID = id;
        } else {
            s.callback = [f = std::move(f)](void*, const void* in, std::size_t n) { f({static_cast<const Sample*>(in), n}); };
            config.capture.format = detail::formatOf<Sample>;
            config.capture.channels = format.channels;
            config.capture.pDeviceID = id;
        }
        const ma_result r = detail::withBackend(where.backend, s.context,
                                                [&] { return ma_device_init(&s.context.c, &config, &s.device); });
        if (r != MA_SUCCESS)
            return detail::failOpen(r);
        s.open = true;
        return d;
    }

    Result<void> change(ma_result (*f)(ma_device*), bool stopping)
    {
        if (!s_)
            return detail::movedFrom();
        State& s = *s_;
        if (s.calledFromCallback())
            return detail::fail(errc::deadlock, "a device cannot be started or stopped in its own callback");
        const bool pending = s.failed;
        s.changing = true;
        const ma_result r = f(&s.device); // the callback may destroy this Device now: from here on only s
        // When the system has stopped the device before, C leaves an event set and returns too early. And when the
        // system stops it at this very moment, C leaves this state for ever: hence the end, but not in a callback.
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        while (stopping && ma_device_get_state(&s.device) == ma_device_state_stopping &&
               (s.inCallback.load() != std::thread::id() || std::chrono::steady_clock::now() < end))
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        std::exception_ptr e;
        if (pending || (stopping && s.failed)) {
            e = std::exchange(s.exception, nullptr);
            s.failed = false;
        }
        s.changing = false; // the last use of s
        if (e)
            std::rethrow_exception(e);
        return detail::check(r);
    }

    Device() = default;
    std::unique_ptr<State, Close> s_;
};

namespace detail {

struct EngineState {
    Context context;
    ma_engine engine{};
    bool open = false;
    EngineState() = default;
    EngineState(const EngineState&) = delete;
    EngineState& operator=(const EngineState&) = delete;
    ~EngineState()
    {
        if (open)
            ma_engine_uninit(&engine); // before the context
    }
};

struct SoundState {
    std::shared_ptr<EngineState> engine;
    std::shared_ptr<const void> samples; // what buffer points to
    ma_audio_buffer_ref buffer{};
    ma_sound sound{};
    bool open = false;
    explicit SoundState(std::shared_ptr<EngineState> e) noexcept : engine(std::move(e)) {}
    SoundState(const SoundState&) = delete;
    SoundState& operator=(const SoundState&) = delete;
    ~SoundState()
    {
        if (open)
            ma_sound_uninit(&sound); // before its samples and its engine; waits for the mixer
        if (samples)
            ma_audio_buffer_ref_uninit(&buffer);
    }
};

// 60 dB up. Near the largest float the sum of two sounds would be infinite, then NaN.
inline bool goodVolume(float v) noexcept { return v >= 0 && v <= 1000; }

// C counts the speed in thousandths: it ignores a slower one, and an integer overflows for a much faster one.
inline bool goodSpeed(double ratio) noexcept { return ratio >= 0.001 && ratio <= 100; }

} // namespace detail

// One sound of an Engine. Opened stopped, at full volume. Move-only; the destructor stops it. Keeps its engine alive.
class Sound {
public:
    // Goes on from where it was stopped; from the start when it has ended. Playing: no effect.
    Result<void> play()
    {
        return s_ ? detail::check(ma_sound_start(&s_->sound)) : detail::movedFrom();
    }

    Result<void> stop() // keeps the position
    {
        return s_ ? detail::check(ma_sound_stop(&s_->sound)) : detail::movedFrom();
    }

    // To the start, playing or not. As in C, what is already read is still heard first: up to one period of the device,
    // counted in frames of the sound. Mostly 10 ms, but a hundred times longer at the pitch 0.01.
    Result<void> rewind()
    {
        return s_ ? detail::check(ma_sound_seek_to_pcm_frame(&s_->sound, 0)) : detail::movedFrom();
    }

    // False also once it has ended.
    bool isPlaying() const noexcept { return s_ && ma_sound_is_playing(&s_->sound); }

    // 1: unchanged, 0: silent. Errors: invalid_args (not in 0..1000).
    Result<void> setVolume(float volume)
    {
        if (!s_)
            return detail::movedFrom();
        if (!detail::goodVolume(volume))
            return detail::fail(errc::invalid_args, "the volume is not in 0..1000");
        ma_sound_set_volume(&s_->sound, volume);
        return {};
    }

    // 2: an octave up and twice as fast, 0.5: an octave down. C has steps of 0.001.
    // Errors: invalid_args (not in 0.001..100, counted together with the change from the sample rate of an Audio to
    // that of the device).
    Result<void> setPitch(float pitch)
    {
        if (!s_)
            return detail::movedFrom();
        const ma_engine_node& node = s_->sound.engineNode;
        if (!detail::goodSpeed(static_cast<double>(pitch) * node.sampleRate / ma_engine_get_sample_rate(&s_->engine->engine)))
            return detail::fail(errc::invalid_args, "the pitch is too low or too high");
        ma_sound_set_pitch(&s_->sound, pitch);
        return {};
    }

    Result<void> setLooping(bool on)
    {
        if (!s_)
            return detail::movedFrom();
        ma_sound_set_looping(&s_->sound, on ? MA_TRUE : MA_FALSE);
        return {};
    }

    // For the parts of miniaudio this wrapper leaves out; NULL when moved from. Do not uninit it.
    ma_sound* native() const noexcept { return s_ ? &s_->sound : nullptr; }

private:
    Sound() = default;
    std::unique_ptr<detail::SoundState> s_;
    friend class Engine;
};

// Mixes sounds and plays them on a device. Copies share one engine, which lives as long as they or its sounds do: use
// them, too, from one thread at a time.
class Engine {
public:
    // Runs at once, with the channels and the sample rate of the device. Errors: no_backend, no_device and others of
    // the sound system.
    static Result<Engine> open(const DeviceInfo& where = {})
    {
        auto s = std::make_shared<detail::EngineState>();
        const ma_result r = detail::withBackend(where.backend, s->context, [&] {
            ma_engine_config config = ma_engine_config_init();
            config.pContext = &s->context.c;
            config.pPlaybackDeviceID = where.id ? const_cast<ma_device_id*>(&*where.id) : nullptr; // C only reads it
            // Started below: when C fails to start it itself, it frees memory that its other threads still use.
            config.noAutoStart = MA_TRUE;
            ma_result got = ma_engine_init(&config, &s->engine);
            if (got == MA_SUCCESS) {
                got = ma_engine_start(&s->engine);
                if (got != MA_SUCCESS)
                    ma_engine_uninit(&s->engine);
            }
            return got;
        });
        if (r != MA_SUCCESS)
            return detail::failOpen(r);
        s->open = true;
        Engine e;
        e.s_ = std::move(s);
        return e;
    }

    // Reads a WAV, FLAC or MP3 file into memory and decodes it while it plays. Sounds from the same path share the
    // memory. Errors: as Decoder::open().
    Result<Sound> load(const std::filesystem::path& file)
    {
        if (!s_)
            return detail::movedFrom();
        // C never lets go of a file that it could not decode: the same path would fail in this engine for ever, also
        // when the file is good again. So such a file must not reach it.
        if (const auto playable = Decoder<float>::open(file); !playable)
            return unexpected<Error>(playable.error());
        auto s = std::make_unique<detail::SoundState>(s_);
#ifdef _WIN32
        const auto init = ma_sound_init_from_file_w;
#else
        const auto init = ma_sound_init_from_file;
#endif
        if (const ma_result r = init(&s_->engine, file.c_str(), flags, nullptr, nullptr, &s->sound); r != MA_SUCCESS)
            return detail::fail(r);
        return finish(std::move(s));
    }

    // Plays samples from memory: the sound owns them, so std::move them here if you do not need them any more.
    // Errors: invalid_args (not whole frames, channels not in 1..254, a sample rate too far from the device's one).
    template <class Sample>
    Result<Sound> load(Audio<Sample> audio)
    {
        static_assert(detail::isSample<Sample>, "samples are std::int16_t or float");
        if (!s_)
            return detail::movedFrom();
        const Format format = audio.format;
        if (!detail::goodChannels(format.channels) || audio.samples.size() % format.channels != 0 ||
            !detail::goodSpeed(static_cast<double>(format.sampleRate) / ma_engine_get_sample_rate(&s_->engine)))
            return detail::fail(errc::invalid_args, "bad channels or sample rate, or not whole frames");
        auto s = std::make_unique<detail::SoundState>(s_);
        const std::size_t frames = audio.frames();
        auto samples = std::make_shared<const std::vector<Sample>>(std::move(audio.samples));
        ma_result r =
            ma_audio_buffer_ref_init(detail::formatOf<Sample>, format.channels, samples->data(), frames, &s->buffer);
        if (r != MA_SUCCESS)
            return detail::fail(r);
        s->samples = std::move(samples);
        s->buffer.sampleRate = format.sampleRate; // C leaves 0, and then plays it at the wrong speed
        r = ma_sound_init_from_data_source(&s_->engine, &s->buffer, flags, nullptr, &s->sound);
        if (r != MA_SUCCESS)
            return detail::fail(r);
        return finish(std::move(s));
    }

    // Of all sounds together; 1: unchanged. Errors: invalid_args (not in 0..1000).
    Result<void> setVolume(float volume)
    {
        if (!s_)
            return detail::movedFrom();
        if (!detail::goodVolume(volume))
            return detail::fail(errc::invalid_args, "the volume is not in 0..1000");
        return detail::check(ma_engine_set_volume(&s_->engine, volume));
    }

    // For the parts of miniaudio this wrapper leaves out; NULL when moved from. Do not uninit it.
    ma_engine* native() const noexcept { return s_ ? &s_->engine : nullptr; }

private:
    static constexpr ma_uint32 flags = MA_SOUND_FLAG_NO_SPATIALIZATION; // no 3D: the channels stay as they are

    static Sound finish(std::unique_ptr<detail::SoundState> s)
    {
        s->open = true;
        Sound sound;
        sound.s_ = std::move(s);
        return sound;
    }

    Engine() = default;
    std::shared_ptr<detail::EngineState> s_;
};

}} // namespace miniaudio::cxx23 or miniaudio::cxx17
