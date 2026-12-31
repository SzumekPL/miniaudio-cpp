#undef NDEBUG // keep asserts in Release builds
#include <miniaudio.h>
// The wrapper calls these, defined below: they never let a real sound system through to C.
static ma_result spiedContextInit(const ma_backend*, ma_uint32, const ma_context_config*, ma_context*);
static ma_result spiedContextUninit(ma_context*);
static ma_result spiedDeviceStart(ma_device*);
static ma_result spiedDeviceStop(ma_device*);
static ma_result spiedDeviceInit(ma_context*, const ma_device_config*, ma_device*);
#define ma_device_init spiedDeviceInit
#define ma_device_start spiedDeviceStart
#define ma_device_stop spiedDeviceStop
#define ma_context_init spiedContextInit
#define ma_context_uninit spiedContextUninit
#include <miniaudio.hpp>
#undef ma_context_init
#undef ma_context_uninit
#undef ma_device_init
#undef ma_device_start
#undef ma_device_stop

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>
#ifdef _MSC_VER
#include <crtdbg.h>
#endif
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#endif

// The wrapper must give what raw miniaudio gives: the same samples, bytes and MA_* codes, above all on bad input.
// Only the null backend is ever opened. Deliberate differences (fixes), each asserted below:
//  1. seek() past the end: C stops at the end of a WAV or FLAC, says MA_SUCCESS and then reports a cursor that does
//     not exist; for an MP3 it says MA_ERROR. The wrapper always gives bad_seek and the real position.
//  2. read() at the end gives an empty span, not an error (C: MA_AT_END). An empty buffer is invalid_args in both.
//  3. Encoder: C says MA_SUCCESS when the disk is full. The wrapper gives the errno of the write or of the close.
//  4. Encoder: channels over 254 and more than 4 GiB of samples are errors; C cuts the numbers in the header. So is a
//     rate over 384000 Hz: C writes such a file and then refuses to read it. An empty
//     span with a NULL data() is fine (C: MA_INVALID_ARGS). Samples that are not whole frames are an error: C takes a
//     number of frames and cannot see it.
//  5. Encoder: errors of the file system are errno values (the reason of the system), not MA_* codes.
//  6. Without a sound card C opens its null backend and calls that a success. The wrapper gives no_backend, unless the
//     null backend is asked for. (It still puts it at the end of the list for C: when nothing in the list works, C
//     leaks handles and leaves COM on.)
//  7. Device: rates outside of 8000..384000 Hz are errors. C starts a null device of 99 Hz and never calls back.
//  8. start(), stop() and the destructor in the callback of the device: C waits for itself for ever.
//  9. Sounds from memory play at their own sample rate. C leaves the rate of an ma_audio_buffer_ref 0.
// 10. Volumes and pitches that C ignores or that make infinity and NaN are errors.
// 11. Engine: a path that failed once can be loaded when the file is good again; in C it fails for ever. The error code
//     is that of the decoder.
// 12. MP3 with a LAME tag: C counts the frames it skips at the start in the cursor that seek() compares with, so a seek
//     to that frame does nothing and says MA_SUCCESS. The wrapper goes there.
// 13. A FLAC file with 0 Hz is refused: C opens it, but its engine then fails and keeps the path blocked (see 11).
// 14. stop() waits until the callback is over. C returns at once when the system had stopped the device before.
// 15. Windows: a device or engine closed in another thread than the one that opened it leaves the COM of that thread
//     alone. C turns it off.

namespace fs = std::filesystem;
using miniaudio::Audio;
using miniaudio::Decoder;
using miniaudio::Device;
using miniaudio::DeviceInfo;
using miniaudio::Encoder;
using miniaudio::Engine;
using miniaudio::errc;
using miniaudio::Format;
using miniaudio::Input;
using miniaudio::orThrow;
using miniaudio::silentDevice;
using miniaudio::Sound;
using miniaudio::span;
using Bytes = std::vector<std::uint8_t>;

static_assert(int(errc::at_end) == MA_AT_END && int(errc::failed_to_stop_backend_device) == MA_FAILED_TO_STOP_BACKEND_DEVICE);
static_assert(!std::is_copy_constructible_v<Decoder<float>> && !std::is_copy_constructible_v<Encoder<float>> &&
              !std::is_copy_constructible_v<Device> && !std::is_copy_constructible_v<Sound>);
static_assert(std::is_nothrow_move_constructible_v<Device> && std::is_nothrow_move_assignable_v<Decoder<float>>);

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic ignored "-Wmismatched-new-delete" // GCC inlines only one of the two
#endif
static std::atomic<long> allocations{0};
void* operator new(std::size_t n)
{
    ++allocations;
    if (void* p = std::malloc(n ? n : 1))
        return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }

static std::vector<ma_backend> tried;          // what the wrapper asked C for, in order
static std::vector<ma_backend> workingBackends; // stand in for real sound systems: null contexts hide behind the names
static std::vector<std::pair<ma_backend, ma_result>> brokenDevices; // on these no device can be opened
static std::atomic<int> openContexts{0};
static ma_result spiedContextInit(const ma_backend* backends, ma_uint32 n, const ma_context_config* config, ma_context* c)
{
    assert(backends && n > 0 && backends[n - 1] == ma_backend_null); // else C could fail, and leak
    for (ma_uint32 i = 0; i < n; ++i) {
        tried.push_back(backends[i]);
        if (backends[i] != ma_backend_null &&
            std::find(workingBackends.begin(), workingBackends.end(), backends[i]) == workingBackends.end())
            continue;
        const ma_backend null = ma_backend_null;
        const ma_result r = ma_context_init(&null, 1, config, c);
        assert(r == MA_SUCCESS);
        ++openContexts;
        c->backend = backends[i];
        return r;
    }
    return MA_NO_BACKEND;
}
static ma_result spiedDeviceInit(ma_context* c, const ma_device_config* config, ma_device* d)
{
    for (const auto& [backend, r] : brokenDevices)
        if (c->backend == backend)
            return r;
    return ma_device_init(c, config, d);
}
static std::atomic<bool>* waitInStart = nullptr; // as on a busy machine: the callback runs before start() returns
static ma_result spiedDeviceStart(ma_device* d)
{
    const ma_result r = ma_device_start(d);
    const ma_uint32 rate = d->sampleRate;
    for (int i = 0; waitInStart && !*waitInStart && i < 60000; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if (waitInStart)
        std::this_thread::sleep_for(std::chrono::milliseconds(20)); // the exception is on its way
    assert(d->sampleRate == rate); // nobody may close the device while C works on it
    return r;
}
static bool leaveStopping = false; // as when the system stops the device while C begins to do it
static ma_result spiedDeviceStop(ma_device* d)
{
    const ma_result r = ma_device_stop(d);
    if (leaveStopping)
        d->state.value = ma_device_state_stopping;
    return r;
}
static ma_result spiedContextUninit(ma_context* c)
{
    --openContexts;
    c->backend = ma_backend_null; // the null backend checks its name in Debug
    return ma_context_uninit(c);
}

namespace {

int compared = 0;

template <class T>
void assertCode(const miniaudio::Result<T>& r, ma_result expected)
{
    if (expected == MA_SUCCESS) {
        assert(r);
    } else {
        assert(!r);
        if (r.error().code != std::error_code(expected, miniaudio::category()))
            std::fprintf(stderr, "code %s, expected %d\n", r.error().code.message().c_str(), int(expected));
        assert(r.error().code == std::error_code(expected, miniaudio::category()));
        assert(!r.error().message.empty());
    }
    ++compared;
}
template <class T>
void assertCode(const miniaudio::Result<T>& r, errc expected)
{
    assertCode(r, static_cast<ma_result>(expected));
}

template <class F>
void waitFor(F done) // a busy machine may be slow, but not that slow
{
    for (int i = 0; i < 60000 && !done(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    assert(done());
}

// ---- sound files made here ----

void le(Bytes& b, std::uint64_t v, int bytes)
{
    for (int i = 0; i < bytes; ++i)
        b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
}
void text(Bytes& b, const char* s) { b.insert(b.end(), s, s + std::strlen(s)); }

// bits: 8, 16, 24, or 32 for float
Bytes wav(int channels, std::uint32_t rate, int bits, const Bytes& data)
{
    Bytes b;
    text(b, "RIFF");
    le(b, 36 + data.size(), 4);
    text(b, "WAVEfmt ");
    le(b, 16, 4);
    le(b, bits == 32 ? 3 : 1, 2);
    le(b, channels, 2);
    le(b, rate, 4);
    le(b, std::uint64_t(rate) * channels * bits / 8, 4);
    le(b, channels * bits / 8, 2);
    le(b, bits, 2);
    text(b, "data");
    le(b, data.size(), 4);
    b.insert(b.end(), data.begin(), data.end());
    return b;
}

template <class Sample>
Bytes raw(const std::vector<Sample>& s)
{
    const auto* p = reinterpret_cast<const std::uint8_t*>(s.data()); // the test runs on little-endian machines
    return Bytes(p, p + s.size() * sizeof(Sample));
}

struct Bits {
    Bytes& b;
    int used = 0;
    void put(std::uint32_t v, int n)
    {
        while (n-- > 0) {
            if (used == 0)
                b.push_back(0);
            b.back() = static_cast<std::uint8_t>(b.back() | (((v >> n) & 1) << (7 - used)));
            used = (used + 1) % 8;
        }
    }
};

std::uint32_t crc(const std::uint8_t* p, const std::uint8_t* end, int bits, std::uint32_t polynomial)
{
    std::uint32_t c = 0;
    for (; p != end; ++p) {
        c ^= std::uint32_t(*p) << (bits - 8);
        for (int i = 0; i < 8; ++i)
            c = (c << 1) ^ ((c >> (bits - 1)) & 1 ? polynomial : 0);
    }
    return c & ((1u << bits) - 1);
}

// 16 bits, stored without compression (VERBATIM subframes), at most 128 blocks.
Bytes flac(int channels, std::uint32_t rate, const std::vector<std::int16_t>& s, std::size_t block, bool sayLength = true)
{
    const std::size_t frames = s.size() / channels;
    Bytes b;
    text(b, "fLaC");
    Bits h{b};
    h.put(0x80, 8); // the last metadata block, STREAMINFO
    h.put(34, 24);
    h.put(std::uint32_t(block), 16);
    h.put(std::uint32_t(block), 16);
    h.put(0, 24);
    h.put(0, 24);
    h.put(rate, 20);
    h.put(channels - 1, 3);
    h.put(16 - 1, 5);
    h.put(0, 4);
    h.put(sayLength ? std::uint32_t(frames) : 0, 32);
    b.insert(b.end(), 16, 0); // no MD5
    for (std::size_t first = 0, number = 0; first < frames; first += block, ++number) {
        const std::size_t n = std::min(block, frames - first), start = b.size();
        Bits f{b};
        f.put(0xFFF8, 16);
        f.put(7, 4); // the size of the block: 16 bits below
        f.put(0, 4); // the rate: as in STREAMINFO
        f.put(channels - 1, 4);
        f.put(4, 3); // 16 bits
        f.put(0, 1);
        f.put(std::uint32_t(number), 8);
        f.put(std::uint32_t(n - 1), 16);
        f.put(crc(b.data() + start, b.data() + b.size(), 8, 0x07), 8);
        for (int c = 0; c < channels; ++c) {
            f.put(2, 8); // VERBATIM
            for (std::size_t i = 0; i < n; ++i)
                f.put(static_cast<std::uint16_t>(s[(first + i) * channels + c]), 16);
        }
        f.put(crc(b.data() + start, b.data() + b.size(), 16, 0x8005), 16);
    }
    return b;
}

// MPEG-1 Layer III, 128 kbit/s, 44100 Hz, mono: a valid header and side info, then random bits as the coded spectrum.
// That decodes to noise, and always to the same. delay: with a LAME tag in front, as nearly every real file has it,
// that tells how many frames of silence the encoder put at the start.
Bytes mp3(int frames, int delay = 0)
{
    std::mt19937 random(1);
    Bytes b;
    if (delay != 0) {
        Bits t{b};
        t.put(0xFFFB, 16);
        t.put(0x90C0, 16);
        b.insert(b.end(), 17, 0); // side info of silence
        text(b, "Info");
        t.put(1, 32); // the number of frames follows
        t.put(std::uint32_t(frames), 32);
        text(b, "LAME3.100");
        b.insert(b.end(), 12, 0);
        t.put(std::uint32_t(delay), 12);
        t.put(0, 12); // no padding at the end
        b.resize(417, 0);
    }
    for (int f = 0; f < frames; ++f) {
        const std::size_t start = b.size();
        Bits h{b};
        h.put(0xFFFB, 16);
        h.put(9, 4);  // 128 kbit/s
        h.put(0, 4);  // 44100 Hz, no padding
        h.put(3, 2);  // mono
        h.put(0, 6);
        h.put(0, 18); // the spectrum starts in this frame
        for (int granule = 0; granule < 2; ++granule) {
            h.put(1000, 12); // bits of it
            h.put(60, 9);    // pairs of big values
            h.put(170, 8);   // gain
            h.put(0, 5);
            h.put(7, 5); // Huffman tables
            h.put(7, 5);
            h.put(7, 5);
            h.put(5, 4);
            h.put(3, 3);
            h.put(0, 3);
        }
        while (b.size() < start + 417)
            b.push_back(static_cast<std::uint8_t>(random()));
    }
    return b;
}

std::vector<std::int16_t> noise(std::size_t n, unsigned seed = 7)
{
    std::mt19937 random(seed);
    std::vector<std::int16_t> s(n);
    for (auto& x : s)
        x = static_cast<std::int16_t>(random());
    return s;
}

std::vector<float> noiseFloat(std::size_t n)
{
    std::vector<float> f;
    for (const auto x : noise(n))
        f.push_back(x / 32768.0f);
    return f;
}

struct File {
    const char* name;
    Bytes bytes;
};
std::vector<File> soundFiles()
{
    Bytes b24;
    for (const auto x : noise(301))
        le(b24, std::uint32_t(x) * 77u, 3);
    return {
        {"mono16.wav", wav(1, 44100, 16, raw(noise(300)))},
        {"stereo16.wav", wav(2, 48000, 16, raw(noise(600)))},
        {"float.wav", wav(2, 96000, 32, raw(noiseFloat(200)))},
        {"24bit.wav", wav(1, 8000, 24, b24)},
        {"8bit.wav", wav(3, 11025, 8, raw(noise(150)))},
        {"empty.wav", wav(1, 8000, 16, {})},
        {"stereo.flac", flac(2, 44100, noise(600), 128)},
        {"mono.flac", flac(1, 32000, noise(500), 192, false)}, // does not tell its length
        {"noise.mp3", mp3(4)},
        {"tagged.mp3", mp3(5, 576)},
    };
}

// ---- Decoder ----

constexpr std::size_t kMost = 1 << 16; // frames; no test file has more

template <class Sample>
struct RawDecoder {
    ma_decoder d;
    ma_result init;
    explicit RawDecoder(const Bytes& b) : init(ma_decoder_init_memory(b.data(), b.size(), config(), &d)) {}
    explicit RawDecoder(const fs::path& p)
#ifdef _WIN32
        : init(ma_decoder_init_file_w(p.c_str(), config(), &d))
#else
        : init(ma_decoder_init_file(p.c_str(), config(), &d))
#endif
    {
    }
    RawDecoder(const RawDecoder&) = delete;
    ~RawDecoder()
    {
        if (init == MA_SUCCESS)
            ma_decoder_uninit(&d);
    }
    static const ma_decoder_config* config()
    {
        static const ma_decoder_config c =
            ma_decoder_config_init(std::is_same_v<Sample, float> ? ma_format_f32 : ma_format_s16, 0, 0);
        return &c;
    }
    ma_uint64 length()
    {
        ma_uint64 n = 0;
        assert(ma_decoder_get_length_in_pcm_frames(&d, &n) == MA_SUCCESS);
        return n;
    }
    std::vector<Sample> read(std::size_t frames)
    {
        std::vector<Sample> s(frames * d.outputChannels);
        ma_uint64 n = 0;
        const ma_result r = ma_decoder_read_pcm_frames(&d, s.data(), frames, &n);
        assert(r == (n == 0 ? MA_AT_END : MA_SUCCESS));
        s.resize(std::size_t(n) * d.outputChannels);
        return s;
    }
    std::vector<Sample> rest()
    {
        std::vector<Sample> all;
        for (;;) {
            const auto s = read(100);
            if (s.empty() || all.size() > kMost * d.outputChannels)
                return all;
            all.insert(all.end(), s.begin(), s.end());
        }
    }
};

// Not ==: a damaged float file holds NaN.
template <class Sample>
bool same(const std::vector<Sample>& a, const std::vector<Sample>& b)
{
    return a.size() == b.size() && (a.empty() || std::memcmp(a.data(), b.data(), a.size() * sizeof(Sample)) == 0);
}

// Everything about one file, good or bad: the same code, format, length and samples as raw C.
template <class Sample, class Source>
bool sameAsRaw(const Source& source, miniaudio::Result<Decoder<Sample>> mine)
{
    RawDecoder<Sample> c(source);
    assertCode(mine, c.init);
    if (!mine)
        return false;
    assert(mine->format().channels == c.d.outputChannels && mine->format().sampleRate == c.d.outputSampleRate);
    const auto length = mine->length();
    assert(length && *length == c.length());
    const auto expected = c.rest();
    const auto all = mine->readAll(kMost);
    assert(all && same(all->samples, expected) && all->frames() * c.d.outputChannels == expected.size());
    assert(mine->position() == all->frames());
    return true;
}

template <class Sample>
void testDecoder()
{
    for (const auto& [name, bytes] : soundFiles()) {
        assert((sameAsRaw<Sample>(bytes, Decoder<Sample>::fromMemory(bytes))));

        // C's own whole-file function
        ma_decoder_config config = *RawDecoder<Sample>::config();
        ma_uint64 frames = 0;
        void* pcm = nullptr;
        assert(ma_decode_memory(bytes.data(), bytes.size(), &config, &frames, &pcm) == MA_SUCCESS);
        auto d = orThrow(Decoder<Sample>::fromMemory(bytes));
        const std::size_t channels = d.format().channels, count = std::size_t(frames);
        const std::vector<Sample> whole(static_cast<Sample*>(pcm), static_cast<Sample*>(pcm) + count * channels);
        ma_free(pcm, nullptr);
        assert(same(orThrow(d.readAll(kMost)).samples, whole));

        // the limit
        assert(orThrow(Decoder<Sample>::fromMemory(bytes)).readAll(count)->samples.size() == whole.size());
        assertCode(d.seek(0), MA_SUCCESS);
        assert(d.readAll(std::numeric_limits<std::size_t>::max())->frames() == count);
        if (count > 0) {
            for (const std::size_t limit : {count - 1, count / 2, std::size_t(0)}) {
                assertCode(d.seek(count / 3), MA_SUCCESS);
                const std::size_t left = count - count / 3;
                assertCode(d.readAll(std::min(limit, left - 1)), errc::too_big);
                assert(d.position() == count / 3); // as if nothing happened
                assert(same(orThrow(d.readAll(left)).samples,
                            std::vector<Sample>(whole.begin() + count / 3 * channels, whole.end())));
            }
        }
        assert(orThrow(d.readAll(0)).samples.empty()); // at the end nothing is left to be over the limit

        // in pieces of any size, with seeks, next to raw C
        RawDecoder<Sample> c(bytes);
        assertCode(d.seek(0), MA_SUCCESS);
        std::mt19937 random(3);
        for (int i = 0; i < 200; ++i) {
            if (random() % 4 == 0) {
                const std::uint64_t to = random() % (count + 1);
                const ma_result r = ma_decoder_seek_to_pcm_frame(&c.d, to);
                assertCode(d.seek(to), r);
                assert(d.position() == to);
            }
            std::vector<Sample> buffer(channels + random() % 300);
            const auto got = d.read(buffer);
            assert(got && (got->empty() || got->data() == buffer.data()));
            assert(same(std::vector<Sample>(got->begin(), got->end()), c.read(buffer.size() / channels)));
            ma_uint64 cursor;
            assert(ma_decoder_get_cursor_in_pcm_frames(&c.d, &cursor) == MA_SUCCESS && d.position() == cursor);
        }

        // fix 1: past the end
        for (const std::uint64_t to : {std::uint64_t(count) + 1, std::uint64_t(1) << 40}) {
            const bool isMp3 = fs::path(name).extension() == ".mp3";
            if (std::string(name) == "mono.flac")
                continue; // C does not know where its end is; see below
            assert(ma_decoder_seek_to_pcm_frame(&c.d, to) == (isMp3 ? MA_ERROR : MA_SUCCESS));
            for (const std::size_t from : {count, count / 2, std::size_t(0)}) {
                assertCode(d.seek(from), MA_SUCCESS);
                assertCode(d.seek(to), errc::bad_seek);
                assert(d.position() == from); // as if nothing happened
                assert(same(orThrow(d.readAll(kMost)).samples,
                            std::vector<Sample>(whole.begin() + std::ptrdiff_t(from * channels), whole.end())));
            }
        }

        // buffers; fix 2
        std::vector<Sample> buffer(channels * 2);
        assertCode(d.seek(0), MA_SUCCESS);
        assertCode(d.read({}), errc::invalid_args);
        ma_uint64 n;
        assert(ma_decoder_read_pcm_frames(&c.d, buffer.data(), 0, &n) == MA_INVALID_ARGS);
        if (channels > 1) {
            assertCode(d.read(span<Sample>(buffer).first(channels - 1)), errc::invalid_args);
            if (count > 0)
                assert(d.read(span<Sample>(buffer).first(channels + 1))->size() == channels);
        }
    }

    // the numbers themselves, not only "the same as C"
    const auto s = noise(600);
    for (const Bytes& file : {wav(2, 48000, 16, raw(s)), flac(2, 48000, s, 100)}) {
        const auto audio = orThrow(orThrow(Decoder<Sample>::fromMemory(file)).readAll(300));
        assert(audio.format.channels == 2 && audio.format.sampleRate == 48000 && audio.samples.size() == s.size());
        for (std::size_t i = 0; i < s.size(); ++i)
            assert(audio.samples[i] == (std::is_same_v<Sample, float> ? Sample(s[i] / 32768.0f) : Sample(s[i])));
    }
    const auto sound = orThrow(orThrow(Decoder<Sample>::fromMemory(mp3(4))).readAll(kMost));
    assert(sound.frames() == 4 * 1152 && std::count(sound.samples.begin(), sound.samples.end(), Sample(0)) < 2000);
}

template <class Sample>
void testBadData()
{
    std::mt19937 random(5);
    for (const auto& [name, bytes] : soundFiles()) {
        int opened = 0;
        for (std::size_t cut = 0; cut <= bytes.size(); ++cut) { // cut at every byte
            const Bytes b(bytes.begin(), bytes.begin() + std::ptrdiff_t(cut));
            opened += sameAsRaw<Sample>(b, Decoder<Sample>::fromMemory(b));
        }
        assert(opened > 0 && opened <= int(bytes.size()));
        // which files tell by length() that half of them is missing: what the header and the README say
        if (auto half = Decoder<Sample>::fromMemory({bytes.data(), bytes.size() / 2}))
            assert((*half->length() > orThrow(half->readAll(kMost)).frames()) ==
                   (std::string(name) == "stereo.flac" || std::string(name) == "tagged.mp3"));
        // every byte of the start damaged, then every 7th
        for (std::size_t i = 0; i < bytes.size(); i += i < 100 ? 1 : 7) {
            for (const int change : {0xFF, 0x01, 0x80, int(1 + random() % 255)}) {
                Bytes b = bytes;
                b[i] = static_cast<std::uint8_t>(b[i] ^ change);
                sameAsRaw<Sample>(b, Decoder<Sample>::fromMemory(b));
            }
        }
        for (int i = 0; i < 100; ++i) { // several at once
            Bytes b = bytes;
            for (int k = 0; k < 5; ++k)
                b[random() % std::min<std::size_t>(b.size(), 200)] = static_cast<std::uint8_t>(random());
            sameAsRaw<Sample>(b, Decoder<Sample>::fromMemory(b));
        }
    }
    // fix 13
    const Bytes noRate = flac(1, 0, noise(200), 100);
    assert(RawDecoder<Sample>(noRate).init == MA_SUCCESS);
    assertCode(Decoder<Sample>::fromMemory(noRate), errc::invalid_file);
    const auto notSound = Decoder<Sample>::fromMemory("this is not a sound at all, only a text of some length");
    assertCode(notSound, RawDecoder<Sample>(Bytes(54, 'x')).init);
    assert(notSound.error().message.find("not a WAV") == 0);
    assertCode(Decoder<Sample>::fromMemory({}), errc::invalid_args);
    assertCode(Decoder<Sample>::fromMemory(""), errc::invalid_args);
}

void testTaggedMp3() // fix 12
{
    const Bytes file = mp3(5, 576);
    const std::size_t skipped = 576 + 529; // what C adds for its own delay
    auto d = orThrow(Decoder<std::int16_t>::fromMemory(file));
    const auto whole = orThrow(d.readAll(kMost)).samples;
    assert(whole.size() == 5 * 1152 - skipped && *d.length() == whole.size());
    // the same sound as without the tag, but for the start
    const auto plain = orThrow(orThrow(Decoder<std::int16_t>::fromMemory(mp3(5))).readAll(kMost)).samples;
    assert(same(whole, std::vector<std::int16_t>(plain.begin() + skipped, plain.end())));

    std::vector<std::int16_t> one(1);
    for (const std::size_t from : {0, 1, 1000, 2000}) {
        for (const std::size_t to : {std::size_t(0), std::size_t(1), from, from + 1 + skipped, std::size_t(3000), whole.size() - 1}) {
            assertCode(d.seek(from), MA_SUCCESS);
            if (from != 0) // C's cursor is now at from + 1 + skipped
                assert(d.read(one)->size() == 1 && one[0] == whole[from] && d.position() == from + 1);
            assertCode(d.seek(to), MA_SUCCESS);
            assert(d.position() == to && d.read(one)->size() == 1 && one[0] == whole[to]);
        }
    }
    RawDecoder<std::int16_t> c(file);
    const std::size_t to = 100 + skipped;
    assert(c.read(100).size() == 100 && ma_decoder_seek_to_pcm_frame(&c.d, to) == MA_SUCCESS);
    assert(c.read(1)[0] == whole[100] && whole[100] != whole[to]); // C has not moved
}

void testLifetime()
{
    const auto s = noise(300);
    auto file = std::make_unique<Bytes>(wav(1, 8000, 16, raw(s)));
    auto d = orThrow(Decoder<std::int16_t>::fromMemory(*file));
    std::fill(file->begin(), file->end(), std::uint8_t(0));
    file.reset(); // the decoder has its own copy
    Decoder<std::int16_t> moved = std::move(d);
    std::vector<std::int16_t> buffer(100);
    assert(moved.read(buffer)->size() == 100);
    auto other = orThrow(Decoder<std::int16_t>::fromMemory(mp3(4)));
    other = std::move(moved); // in the middle of the sound
    assert(other.position() == 100);
    assert(same(orThrow(other.readAll(200)).samples, std::vector<std::int16_t>(s.begin() + 100, s.end())));

    for (auto* gone : {&d, &moved}) {
        assertCode(gone->read(buffer), errc::invalid_args);
        assertCode(gone->readAll(1), errc::invalid_args);
        assertCode(gone->seek(0), errc::invalid_args);
        assertCode(gone->length(), errc::invalid_args);
        assert(gone->position() == 0 && gone->format().channels == 0 && gone->native() == nullptr);
    }
    static_assert(std::is_same_v<decltype(other.native()), ma_decoder*>);
    assert(other.native() != nullptr);
}

// ---- files ----

void save(const fs::path& p, const Bytes& b)
{
    std::ofstream f(p, std::ios::binary);
    f.write(reinterpret_cast<const char*>(b.data()), std::streamsize(b.size()));
    assert(f.good());
}
Bytes load(const fs::path& p)
{
    std::ifstream f(p, std::ios::binary);
    assert(f.good());
    return Bytes(std::istreambuf_iterator<char>(f), {});
}

template <class Sample>
void testFiles(const fs::path& dir)
{
    for (const auto& [name, bytes] : soundFiles()) {
        const fs::path p = dir / name;
        save(p, bytes);
        assert((sameAsRaw<Sample>(p, Decoder<Sample>::open(p))));
        assert(same(orThrow(orThrow(Decoder<Sample>::open(p)).readAll(kMost)).samples,
                    orThrow(orThrow(Decoder<Sample>::fromMemory(bytes)).readAll(kMost)).samples));
        const fs::path wrong = dir / "wrong extension.mp3";
        save(wrong, bytes);
        assert((sameAsRaw<Sample>(wrong, Decoder<Sample>::open(wrong))));
        for (const std::size_t cut : {std::size_t(0), std::size_t(1), std::size_t(30), bytes.size() / 2, bytes.size() - 1}) {
            save(p, Bytes(bytes.begin(), bytes.begin() + std::ptrdiff_t(cut)));
            sameAsRaw<Sample>(p, Decoder<Sample>::open(p));
        }
    }
    const auto missing = Decoder<Sample>::open(dir / "missing.wav");
    assertCode(missing, MA_DOES_NOT_EXIST);
    assert(missing.error().code == std::errc::no_such_file_or_directory);
    assertCode(Decoder<Sample>::open(dir), RawDecoder<Sample>(dir).init); // a directory
    assertCode(Decoder<Sample>::open({}), RawDecoder<Sample>(fs::path()).init);
    save(dir / "x.wav", wav(1, 8000, 16, raw(noise(10))));
    fs::path nul = dir / "x.wav";
    nul += fs::path(std::string("\0.txt", 5)); // C would open x.wav
    assertCode(Decoder<Sample>::open(nul), errc::invalid_args);
}

// ---- Encoder ----

template <class Sample>
void testEncoder(const fs::path& dir)
{
    const fs::path mine = dir / "mine.wav", c = dir / "raw.wav";
    const ma_format format = std::is_same_v<Sample, float> ? ma_format_f32 : ma_format_s16;
    std::vector<Sample> s;
    for (const auto x : noise(2000))
        s.push_back(std::is_same_v<Sample, float> ? Sample(x / 32768.0f) : Sample(x));

    for (const std::uint32_t channels : {1u, 2u, 5u, 254u}) {
        for (const std::uint32_t rate : {1u, 8000u, 44100u, 384000u}) {
            auto e = orThrow(Encoder<Sample>::create(mine, {channels, rate}));
            const ma_encoder_config config = ma_encoder_config_init(ma_encoding_format_wav, format, channels, rate);
            ma_encoder r;
#ifdef _WIN32
            assert(ma_encoder_init_file_w(c.c_str(), &config, &r) == MA_SUCCESS);
#else
            assert(ma_encoder_init_file(c.c_str(), &config, &r) == MA_SUCCESS);
#endif
            std::size_t written = 0;
            for (const std::size_t frames : {1, 0, 3, 2, 1}) {
                const auto piece = span<const Sample>(s).subspan(written, frames * channels);
                assertCode(e.write(piece), MA_SUCCESS);
                assert(ma_encoder_write_pcm_frames(&r, piece.data(), frames, nullptr) == MA_SUCCESS);
                written += piece.size();
            }
            Encoder<Sample> moved = std::move(e);
            assertCode(moved.write({}), MA_SUCCESS); // fix 4
            assertCode(e.write({}), errc::invalid_args);
            assertCode(e.close(), errc::invalid_args);
            assertCode(moved.close(), MA_SUCCESS);
            assertCode(moved.close(), errc::invalid_operation);
            assertCode(moved.write(span<const Sample>(s).first(channels)), errc::invalid_operation);
            ma_encoder_uninit(&r);
            assert(load(mine) == load(c));

            const auto back = orThrow(orThrow(Decoder<Sample>::open(mine)).readAll(100));
            assert(same(back.samples, std::vector<Sample>(s.begin(), s.begin() + std::ptrdiff_t(written))));
            assert(back.format.channels == channels && back.format.sampleRate == rate);
        }
    }

    { // the destructor closes the file too
        auto e = orThrow(Encoder<Sample>::create(mine, {2, 44100}));
        orThrow(e.write(span<const Sample>(s).first(200)));
        if (s.size() % 2 == 0) {
            assertCode(e.write(span<const Sample>(s).first(3)), errc::invalid_args); // not whole frames
            // fix 4: over 4 GiB. Such a span over a small array is never read.
            const std::size_t most = (0xFFFFFFFFu - 36 - 200 * sizeof(Sample)) / sizeof(Sample);
            if constexpr (sizeof(std::size_t) > 4) {
                assertCode(e.write(span<const Sample>(s.data(), most / 2 * 2 + 2)), errc::too_big);
                assertCode(e.write(span<const Sample>(s.data(), (std::size_t(1) << 32) + 2)), errc::too_big); // wraps to 2
            }
        }
    }
    const Bytes old = load(mine);
    assert(old == [&] {
        const auto part = std::vector<Sample>(s.begin(), s.begin() + 200);
        return wav(2, 44100, 8 * sizeof(Sample), raw(part));
    }());

    // bad formats: an error before the old file is lost
    ma_encoder r;
    for (const Format bad : {Format{0, 48000}, Format{2, 0}}) {
        assertCode(Encoder<Sample>::create(mine, bad), MA_INVALID_ARGS);
        const auto config = ma_encoder_config_init(ma_encoding_format_wav, format, bad.channels, bad.sampleRate);
        assert(ma_encoder_init_file("never made.wav", &config, &r) == MA_INVALID_ARGS);
    }
    assertCode(Encoder<Sample>::create(mine, {255, 48000}), errc::invalid_args);
    assertCode(Encoder<Sample>::create(mine, {65537, 48000}), errc::invalid_args); // C writes 1 channel
    assertCode(Encoder<Sample>::create(mine, {1, 384001}), errc::invalid_args);
    assertCode(Decoder<Sample>::fromMemory(wav(1, 384001, 16, raw(noise(10)))), RawDecoder<Sample>(wav(1, 384001, 16, raw(noise(10)))).init);
    assert(!Decoder<Sample>::fromMemory(wav(1, 384001, 16, raw(noise(10)))));
    fs::path nul = mine;
    nul += fs::path(std::string("\0x", 2));
    assertCode(Encoder<Sample>::create(nul, {2, 48000}), errc::invalid_args);
    assert(load(mine) == old);

    // fix 5
    const auto nowhere = Encoder<Sample>::create(dir / "missing" / "x.wav", {2, 48000});
    assert(!nowhere && nowhere.error().code == std::errc::no_such_file_or_directory);
    assert(!Encoder<Sample>::create(dir, {2, 48000})); // a directory

#ifdef __linux__ // fix 3: a disk that is always full
    const auto config = ma_encoder_config_init(ma_encoding_format_wav, format, 1, 8000);
    assert(ma_encoder_init_file("/dev/full", &config, &r) == MA_SUCCESS);
    assert(ma_encoder_write_pcm_frames(&r, s.data(), 10, nullptr) == MA_SUCCESS); // C does not mind
    ma_encoder_uninit(&r);
    auto full = Encoder<Sample>::create("/dev/full", {1, 8000});
    // The first call that reaches the disk fails: which one depends on the buffer of the standard library.
    miniaudio::Result<void> last = full ? miniaudio::Result<void>() : miniaudio::unexpected<miniaudio::Error>(full.error());
    for (int i = 0; last && i < 100; ++i)
        last = full->write(s);
    if (last)
        last = full->close();
    assert(!last && last.error().code == std::errc::no_space_on_device);
    if (full) {
        assert(full->write(s).error().code == last.error().code); // the file is damaged for good
        assert(full->close().error().code == last.error().code);
    }
    auto small = Encoder<Sample>::create("/dev/full", {1, 8000}); // few samples: only close() can tell
    if (small && small->write(span<const Sample>(s).first(1)))
        assert(small->close().error().code == std::errc::no_space_on_device);
#endif
}

// ---- devices ----

std::vector<ma_backend> realBackends()
{
    std::vector<ma_backend> all;
    for (int i = 0; i < ma_backend_custom; ++i)
        all.push_back(static_cast<ma_backend>(i));
    return all;
}

struct RawContext {
    ma_context c;
    RawContext()
    {
        const ma_backend null = ma_backend_null;
        assert(ma_context_init(&null, 1, nullptr, &c) == MA_SUCCESS);
    }
    ~RawContext() { ma_context_uninit(&c); }
};

const std::function<void(span<float>)> kNothing = [](span<float>) {};

void testDeviceList()
{
    // fix 6: with no working sound system every real backend is tried, in C's order, and the null one never
    auto everything = realBackends();
    everything.push_back(ma_backend_null); // only for C, see spiedContextInit
    tried.clear();
    const auto none = miniaudio::devices();
    assertCode(none, errc::no_backend);
    assert(none.error().message.find("no working sound system") == 0);
    assert(tried == everything && openContexts == 0);
    tried.clear();
    assertCode(Device::playback({2, 48000}, kNothing), errc::no_backend);
    assert(tried == everything && openContexts == 0);
    tried.clear();
    assertCode(Engine::open(), errc::no_backend);
    assert(tried == everything && openContexts == 0);

    // the first one that works is used, and a device from the list is opened with the backend it came from
    workingBackends = {ma_backend_alsa};
    tried.clear();
    const auto all = orThrow(miniaudio::devices());
    assert(tried.back() == ma_backend_alsa && tried.size() == std::size_t(ma_backend_alsa) + 1);
    assert(all.playback.size() == 1 && all.playback[0].backend == ma_backend_alsa && all.playback[0].id);
    tried.clear();
    assert(Device::playback({2, 48000}, kNothing, all.playback[0]));
    assert(Engine::open(all.playback[0]));
    assert((tried == std::vector<ma_backend>{ma_backend_alsa, ma_backend_alsa}));
    // It opens the device, not only the context: this one does not exist.
    DeviceInfo missing = all.playback[0];
    missing.id->nullbackend = 5;
    RawContext raw;
    ma_device_config config = ma_device_config_init(ma_device_type_playback);
    config.dataCallback = [](ma_device*, void*, const void*, ma_uint32) {};
    config.playback.pDeviceID = &*missing.id;
    ma_device d;
    const ma_result r = ma_device_init(&raw.c, &config, &d);
    if (r == MA_SUCCESS)
        ma_device_uninit(&d);
    assertCode(Device::playback({2, 48000}, kNothing, missing), r);

    // a sound system without a usable device: the next one is taken; the first reason is told if there is none
    workingBackends = {ma_backend_dsound, ma_backend_alsa};
    brokenDevices = {{ma_backend_dsound, MA_ACCESS_DENIED}};
    tried.clear();
    {
        const auto next = orThrow(Device::playback({2, 48000}, kNothing));
        assert(next.native()->pContext->backend == ma_backend_alsa && openContexts == 1);
        assert(tried == std::vector<ma_backend>(everything.begin(), everything.begin() + ma_backend_alsa + 1)); // each once
    }
    brokenDevices.push_back({ma_backend_alsa, MA_NO_DEVICE});
    assertCode(Device::playback({2, 48000}, kNothing), MA_ACCESS_DENIED);
    DeviceInfo wanted;
    wanted.backend = ma_backend_dsound; // asked for: no other one
    brokenDevices.pop_back();
    tried.clear();
    assertCode(Device::playback({2, 48000}, kNothing, wanted), MA_ACCESS_DENIED);
    assert(std::count(tried.begin(), tried.end(), ma_backend_alsa) == 0 && openContexts == 0);
    wanted.backend = ma_backend_jack; // does not work
    assertCode(Device::playback({2, 48000}, kNothing, wanted), errc::no_backend);
    brokenDevices = {{ma_backend_null, MA_NO_DEVICE}};
    assertCode(Device::playback({2, 48000}, kNothing, silentDevice()), MA_NO_DEVICE);
    brokenDevices.clear();
    workingBackends.clear();
    assert(openContexts == 0);

    { // the chosen device reaches C; the null backend takes any id
        DeviceInfo five = silentDevice();
        five.id = ma_device_id{};
        five.id->nullbackend = 5;
        const auto p = orThrow(Device::playback({2, 48000}, kNothing, five));
        const auto c = orThrow(Device::capture({2, 48000}, std::function<void(span<const float>)>([](span<const float>) {}), five));
        const auto e = orThrow(Engine::open(five));
        for (const ma_device_id* id : {&p.native()->playback.id, &c.native()->capture.id,
                                       &ma_engine_get_device(e.native())->playback.id})
            assert(ma_device_id_equal(id, &*five.id));
    }

    // the same list as C
    const auto null = orThrow(miniaudio::devices(ma_backend_null));
    ma_device_info *playback, *capture;
    ma_uint32 playbacks, captures;
    assert(ma_context_get_devices(&raw.c, &playback, &playbacks, &capture, &captures) == MA_SUCCESS);
    assert(null.playback.size() == playbacks && null.capture.size() == captures && playbacks == 1 && captures == 1);
    assert(null.playback[0].name == playback[0].name && null.capture[0].name == capture[0].name);
    assert(null.playback[0].isDefault && null.playback[0].backend == ma_backend_null);
    assert(ma_device_id_equal(&*null.playback[0].id, &playback[0].id));
    assertCode(miniaudio::devices(ma_backend_custom), errc::no_backend);
    assert(openContexts == 0);
}

#ifdef _WIN32
enum class Com { Off, Sta, Mta };
Com com()
{
    APTTYPE type;
    APTTYPEQUALIFIER qualifier;
    if (CoGetApartmentType(&type, &qualifier) != S_OK || qualifier == APTTYPEQUALIFIER_IMPLICIT_MTA)
        return Com::Off; // implicit: only another thread has it on
    return type == APTTYPE_STA || type == APTTYPE_MAINSTA ? Com::Sta : Com::Mta;
}

template <class Open>
void testCom(Open open) // fix 15; the null backend turns COM on and off as the real ones do
{
    std::thread([&] { // closed where it was opened, and not opened at all: as before
        orThrow(open(silentDevice()));
        assert(com() == Com::Off);
        assert(!open(DeviceInfo()));
        assert(com() == Com::Off);
    }).join();

    // Opened in a thread that ends. Closed in one with a COM of its own, like the window's thread of a program.
    std::optional<decltype(open(silentDevice()))> opened;
    DWORD opener = 0;
    const auto openElsewhere = [&] {
        std::thread([&] {
            opener = GetCurrentThreadId();
            opened = open(silentDevice());
            assert(*opened);
        }).join();
    };
    const auto closeHere = [&] {
        assert(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)));
        opened.reset();
        assert(com() == Com::Sta);
        CoUninitialize();
    };
    openElsewhere();
    std::thread(closeHere).join();
    // The same in a new thread that got the id of the opener. Some thousand threads are needed to meet one.
    openElsewhere();
    for (int i = 0; i < 20000 && opened; ++i)
        std::thread([&] {
            if (GetCurrentThreadId() == opener)
                closeHere();
        }).join();
}
#endif

template <class Sample>
void testDevice()
{
    constexpr ma_format format = std::is_same_v<Sample, float> ? ma_format_f32 : ma_format_s16;
    RawContext raw;

    // The data, without time: the function that C calls is called here, on a device that is not started.
    {
        std::size_t seen = 0;
        auto d = orThrow(Device::playback({3, 48000}, [&](span<Sample> out) {
            seen = out.size();
            for (std::size_t i = 0; i < out.size(); ++i)
                out[i] = Sample(i + 1);
        }, silentDevice()));
        ma_device* const n = d.native();
        assert(n->type == ma_device_type_playback && n->playback.format == format && n->playback.channels == 3 &&
               n->sampleRate == 48000 && !d.isRunning());
        std::vector<Sample> buffer(31, Sample(0));
        n->onData(n, buffer.data(), nullptr, 10);
        assert(seen == 30 && buffer[0] == 1 && buffer[29] == 30 && buffer[30] == 0);
        const long before = allocations;
        for (int i = 0; i < 1000; ++i)
            n->onData(n, buffer.data(), nullptr, 10);
        assert(allocations == before); // nothing on the way to the callback allocates
    }
    {
        std::vector<Sample> got;
        auto d = orThrow(Device::capture({3, 16000}, [&](span<const Sample> in) { got.assign(in.begin(), in.end()); },
                                         silentDevice()));
        ma_device* const n = d.native();
        assert(n->type == ma_device_type_capture && n->capture.format == format && n->capture.channels == 3 &&
               n->sampleRate == 16000);
        const std::vector<Sample> data{1, 2, 3, 4, 5, 6};
        n->onData(n, nullptr, data.data(), 2);
        assert(got == data);
    }

    // bad formats; the raw calls next to them
    const std::function<void(span<Sample>)> play = [](span<Sample>) {};
    const std::function<void(span<const Sample>)> record = [](span<const Sample>) {};
    for (const Format bad : {Format{0, 48000}, Format{255, 48000}, Format{2, 0}, Format{2, 7999}, Format{2, 384001}}) {
        assertCode(Device::playback(bad, play, silentDevice()), errc::invalid_args);
        assertCode(Device::capture(bad, record, silentDevice()), errc::invalid_args);
    }
    for (const Format good : {Format{1, 8000}, Format{254, 384000}, Format{}}) {
        assertCode(Device::playback(good, play, silentDevice()), MA_SUCCESS);
        assertCode(Device::capture(good, record, silentDevice()), MA_SUCCESS);
    }
    assertCode(Device::playback({2, 48000}, std::function<void(span<Sample>)>(), silentDevice()), errc::invalid_args);
    ma_device_config config = ma_device_config_init(ma_device_type_playback);
    config.playback.format = format;
    config.playback.channels = 255;
    static std::atomic<int> rawCalls;
    rawCalls = 0;
    config.dataCallback = [](ma_device*, void*, const void*, ma_uint32) { ++rawCalls; };
    ma_device r;
    assert(ma_device_init(&raw.c, &config, &r) == MA_INVALID_ARGS);
    config.playback.channels = 1;
    config.sampleRate = 99; // fix 7
    assert(ma_device_init(&raw.c, &config, &r) == MA_SUCCESS && ma_device_start(&r) == MA_SUCCESS);
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    assert(rawCalls == 0 && ma_device_is_started(&r));
    ma_device_uninit(&r);

    // running: start and stop in any order, next to a raw device
    config.sampleRate = 48000;
    assert(ma_device_init(&raw.c, &config, &r) == MA_SUCCESS);
    std::atomic<int> calls{0};
    std::atomic<bool> inside{false}, whole{true};
    auto d = orThrow(Device::playback({2, 48000}, [&](span<Sample> out) {
        inside = true;
        whole = whole && !out.empty() && out.size() % 2 == 0;
        ++calls;
        inside = false;
    }, silentDevice()));
    for (const bool on : {false, true, true, false, false, true, false}) {
        assertCode(on ? d.start() : d.stop(), on ? ma_device_start(&r) : ma_device_stop(&r));
        assert(d.isRunning() == on && ma_device_is_started(&r) == ma_bool32(on));
    }
    ma_device_uninit(&r);
    for (int i = 0; i < 30; ++i) {
        const int before = calls;
        orThrow(d.start());
        waitFor([&] { return calls > before; });
        orThrow(d.stop());
        assert(!inside);
        const int after = calls;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        assert(calls == after);
    }
    assert(whole);

    // moved while it runs
    orThrow(d.start());
    Device moved = std::move(d);
    const int before = calls;
    waitFor([&] { return calls > before + 2; });
    assert(moved.isRunning() && !d.isRunning() && !d.failed() && d.native() == nullptr);
    assertCode(d.start(), errc::invalid_args);
    assertCode(d.stop(), errc::invalid_args);
    d = std::move(moved);
    { // destroyed while it runs
        const Device last = std::move(d);
        assert(last.isRunning());
    }
    const int after = calls;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    assert(calls == after);

    // capture, running: the null device records silence
    std::atomic<int> silent{0}, loud{0};
    auto c = orThrow(Device::capture({2, 48000}, [&](span<const Sample> in) {
        ++(std::all_of(in.begin(), in.end(), [](Sample s) { return s == 0; }) ? silent : loud);
    }, silentDevice()));
    orThrow(c.start());
    waitFor([&] { return silent > 2; });
    orThrow(c.stop());
    assert(loud == 0);
}

void testCallbackErrors()
{
    { // an exception, without time
        int calls = 0;
        auto d = orThrow(Device::playback({1, 48000}, [&](span<float> out) {
            ++calls;
            out[0] = 1;
            throw std::runtime_error("from the callback");
        }, silentDevice()));
        ma_device* const n = d.native();
        std::vector<float> buffer(8, 0.5f);
        n->onData(n, buffer.data(), nullptr, 8);
        assert(d.failed() && buffer == std::vector<float>(8, 0.0f)); // no half-written noise
        n->onData(n, buffer.data(), nullptr, 8);
        assert(calls == 1);
        try {
            (void)d.stop();
            assert(false);
        } catch (const std::runtime_error& e) {
            assert(std::string(e.what()) == "from the callback");
        }
        assert(!d.failed() && d.stop()); // thrown once
        n->onData(n, buffer.data(), nullptr, 8);
        assert(calls == 2 && d.failed()); // and never thrown when nobody asks: the destructor drops it
    }
    { // on the thread of the device
        std::atomic<int> calls{0};
        auto d = orThrow(Device::playback({2, 48000}, [&](span<std::int16_t>) {
            if (++calls == 3)
                throw 42;
        }, silentDevice()));
        orThrow(d.start());
        waitFor([&] { return d.failed(); });
        assert(d.isRunning());
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        assert(calls == 3);
        bool thrown = false;
        try {
            (void)d.start(); // still running: goes on after the exception
        } catch (int e) {
            thrown = e == 42;
        }
        assert(thrown && d.isRunning() && !d.failed());
        waitFor([&] { return calls > 5; });
        orThrow(d.stop());
    }
    { // thrown before start() has returned: it is for stop(), not for whichever call happens to be slower
        std::atomic<bool> called{false};
        auto d = orThrow(Device::playback({2, 48000}, [&](span<float>) {
            if (called.exchange(true))
                return;
            throw 7;
        }, silentDevice()));
        waitInStart = &called;
        assertCode(d.start(), MA_SUCCESS);
        waitInStart = nullptr;
        waitFor([&] { return d.failed(); });
        bool thrown = false;
        try {
            (void)d.stop();
        } catch (int e) {
            thrown = e == 7;
        }
        assert(thrown && !d.isRunning() && d.stop());
    }
    { // fix 8: start and stop in the callback
        std::optional<Device> d;
        std::atomic<bool> opened{false}, done{false};
        std::error_code start, stop;
        d = orThrow(Device::playback({2, 48000}, [&](span<float>) {
            if (!opened || done)
                return;
            start = d->start().error().code;
            stop = d->stop().error().code;
            done = true;
        }, silentDevice()));
        orThrow(d->start());
        opened = true;
        waitFor([&] { return done.load(); });
        assert(start == errc::deadlock && stop == errc::deadlock && d->isRunning());
        orThrow(d->stop()); // from here it works
    }
    { // fix 8: destroyed in its very first callback, before start() has returned
        for (int i = 0; i < 10; ++i) {
            std::atomic<bool> called{false};
            auto alive = std::make_shared<int>(5);
            const std::weak_ptr<int> watch = alive;
            std::optional<Device> d;
            d = orThrow(Device::playback({2, 48000}, [&, alive = std::move(alive)](span<float>) {
                d.reset();
                called = true;
            }, silentDevice()));
            waitInStart = &called; // C still uses the device for a while
            assertCode(d->start(), MA_SUCCESS);
            waitInStart = nullptr;
            waitFor([&] { return watch.expired(); });
        }
    }
    { // fix 14: C believes that the device has stopped already
        std::atomic<bool> inside{false}, entered{false};
        auto d = orThrow(Device::playback({2, 48000}, [&](span<float>) {
            inside = true;
            entered = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
            inside = false;
        }, silentDevice()));
        for (int i = 0; i < 3; ++i) {
            orThrow(d.start());
            entered = false;
            waitFor([&] { return entered.load(); });
            ma_event_signal(&d.native()->stopEvent); // what the worker of C does when the device goes away
            orThrow(d.stop());
            assert(!inside && ma_device_get_state(d.native()) == ma_device_state_stopped);
        }
    }
    { // C leaves the state "stopping" for ever: stop() comes back all the same
        auto d = orThrow(Device::playback({2, 48000}, kNothing, silentDevice()));
        orThrow(d.start());
        leaveStopping = true;
        orThrow(d.stop());
        leaveStopping = false;
        assert(ma_device_get_state(d.native()) == ma_device_state_stopping);
        d.native()->state.value = ma_device_state_stopped; // so that C can close it
    }
    for (const bool assign : {false, true}) { // fix 8: destroyed, or replaced, in the callback
        std::optional<Device> d, other = orThrow(Device::playback({2, 48000}, kNothing, silentDevice()));
        std::atomic<bool> opened{false}, done{false};
        std::atomic<int> late{0};
        auto alive = std::make_shared<int>(5); // lives as long as the callback
        const std::weak_ptr<int> watch = alive;
        d = orThrow(Device::playback({2, 48000}, [&, alive = std::move(alive)](span<float>) {
            if (done)
                ++late;
            if (!opened || done)
                return;
            if (assign)
                *d = std::move(*other);
            else
                d.reset();
            assert(*alive == 5); // the callback itself is still there
            done = true;
        }, silentDevice()));
        orThrow(d->start());
        opened = true;
        waitFor([&] { return watch.expired(); }); // closed by another thread
        assert(done && late == 0 && d.has_value() == assign);
        assert(!assign || d->start());
    }
}

// ---- Engine ----

std::vector<float> mix(ma_engine* e, std::size_t frames)
{
    std::vector<float> out(frames * ma_engine_get_channels(e));
    ma_uint64 n = 0;
    assert(ma_engine_read_pcm_frames(e, out.data(), frames, &n) == MA_SUCCESS && n == frames);
    return out;
}

Engine openStopped() // the sound is then pulled by mix(), not by the clock
{
    Engine e = orThrow(Engine::open(silentDevice()));
    assert(ma_device_is_started(ma_engine_get_device(e.native())));
    assert(ma_engine_stop(e.native()) == MA_SUCCESS);
    return e;
}

struct RawEngine {
    RawContext context;
    ma_engine e;
    RawEngine()
    {
        ma_engine_config c = ma_engine_config_init();
        c.pContext = &context.c;
        c.noAutoStart = MA_TRUE;
        assert(ma_engine_init(&c, &e) == MA_SUCCESS);
    }
    ~RawEngine() { ma_engine_uninit(&e); }
    ma_result load(const fs::path& p, ma_sound* s)
    {
#ifdef _WIN32
        return ma_sound_init_from_file_w(&e, p.c_str(), MA_SOUND_FLAG_NO_SPATIALIZATION, nullptr, nullptr, s);
#else
        return ma_sound_init_from_file(&e, p.c_str(), MA_SOUND_FLAG_NO_SPATIALIZATION, nullptr, nullptr, s);
#endif
    }
};

// The same random calls on both; every mixed sample must be the same. C mixes in blocks and keeps the rest of the last
// one, so both engines must have mixed the same number of frames before.
void sameMix(Engine& engine, Sound& mine, RawEngine& raw, ma_sound& c, unsigned seed)
{
    std::mt19937 random(seed);
    double heard = 0;
    for (int i = 0; i < 150; ++i) {
        const float x = float(random() % 300 + 1) / 100;
        switch (random() % 8) {
        case 0:
        case 1: assertCode(mine.play(), ma_sound_start(&c)); break;
        case 2:
            if (random() % 3 == 0)
                assertCode(mine.stop(), ma_sound_stop(&c));
            break;
        case 3: assertCode(mine.rewind(), ma_sound_seek_to_pcm_frame(&c, 0)); break;
        case 4:
            assert(mine.setVolume(x));
            ma_sound_set_volume(&c, x);
            break;
        case 5:
            assert(mine.setPitch(x));
            ma_sound_set_pitch(&c, x);
            break;
        case 6:
            assert(mine.setLooping(x > 1));
            ma_sound_set_looping(&c, x > 1);
            break;
        case 7: assertCode(engine.setVolume(x), ma_engine_set_volume(&raw.e, x)); break;
        }
        const std::size_t frames = 1 + random() % 700;
        const auto a = mix(engine.native(), frames), b = mix(&raw.e, frames);
        assert(same(a, b));
        for (const float s : a)
            heard += std::fabs(s);
        assert(mine.isPlaying() == (ma_sound_is_playing(&c) != MA_FALSE));
        ++compared;
    }
    assert(heard > 0);
    orThrow(engine.setVolume(1));
    assert(ma_engine_set_volume(&raw.e, 1) == MA_SUCCESS);
}

template <class Sample>
void testAudio()
{
    Engine engine = openStopped();
    RawEngine raw;
    const ma_format format = std::is_same_v<Sample, float> ? ma_format_f32 : ma_format_s16;
    unsigned seed = 10;
    for (const Format f : {Format{2, 48000}, Format{1, 44100}, Format{1, 8000}, Format{6, 96000}, Format{254, 48000}}) {
        Audio<Sample> audio{{}, f};
        for (const auto x : noise(f.channels * 1500))
            audio.samples.push_back(std::is_same_v<Sample, float> ? Sample(x / 32768.0f) : Sample(x));
        ma_audio_buffer_ref ref;
        assert(ma_audio_buffer_ref_init(format, f.channels, audio.samples.data(), audio.frames(), &ref) == MA_SUCCESS);
        ref.sampleRate = f.sampleRate; // fix 9
        ma_sound c;
        assert(ma_sound_init_from_data_source(&raw.e, &ref, MA_SOUND_FLAG_NO_SPATIALIZATION, nullptr, &c) == MA_SUCCESS);
        {
            auto mine = orThrow(engine.load(audio));
            sameMix(engine, mine, raw, c, ++seed);
        }
        ma_sound_uninit(&c);
        ma_audio_buffer_ref_uninit(&ref);
    }

    // how long it plays: at half the rate of the engine twice as long (fix 9)
    const std::uint32_t rate = ma_engine_get_sample_rate(engine.native());
    for (const std::uint32_t slower : {1u, 2u, 4u}) {
        auto s = orThrow(engine.load(Audio<Sample>{std::vector<Sample>(4800, Sample(1)), {1, rate / slower}}));
        assert(!s.isPlaying());
        orThrow(s.play());
        std::size_t frames = 0;
        for (; s.isPlaying(); frames += 10)
            mix(engine.native(), 10);
        assert(frames >= 4800 * slower - 10 && frames <= 4800 * slower + 1000);
        orThrow(s.play()); // again, from the start
        assert(s.isPlaying());
    }

    { // nothing to play; looped, it must not hang
        auto s = orThrow(engine.load(Audio<Sample>{{}, {2, 48000}}));
        orThrow(s.setLooping(true));
        orThrow(s.play());
        mix(engine.native(), 2000);
        assert(!s.isPlaying());
    }

    for (const Format bad : {Format{0, 48000}, Format{255, 48000}, Format{4, 48000}, Format{2, 0}, Format{2, 47},
                             Format{2, 4900000}, Format{2, 4294967295}})
        assertCode(engine.load(Audio<Sample>{std::vector<Sample>(510), bad}), errc::invalid_args);
}

void testEngine(const fs::path& dir)
{
    Engine engine = openStopped();
    RawEngine raw;
    unsigned seed = 50;
    for (const auto& [name, bytes] : soundFiles()) {
        const fs::path p = dir / name;
        const auto compare = [&, bytesOf = &bytes](std::size_t cut) {
            save(p, Bytes(bytesOf->begin(), bytesOf->begin() + std::ptrdiff_t(cut)));
            auto mine = engine.load(p);
            assertCode(mine, RawDecoder<float>(p).init);
            if (!mine)
                return;
            ma_sound c;
            assert(raw.load(p, &c) == MA_SUCCESS);
            if (std::string(p.extension().string()) != ".wav" || cut > 200)
                sameMix(engine, *mine, raw, c, ++seed);
            ma_sound_uninit(&c);
        };
        for (const std::size_t cut : {std::size_t(0), std::size_t(20), bytes.size() - 1, bytes.size()})
            compare(cut);
    }
    { // two at once, from one file
        const fs::path p = dir / "stereo16.wav";
        auto a = orThrow(engine.load(p)), b = orThrow(engine.load(p));
        orThrow(a.setLooping(true));
        orThrow(b.setLooping(true));
        orThrow(a.play());
        const auto one = mix(engine.native(), 200);
        orThrow(b.play());
        mix(engine.native(), 50);
        assert(a.isPlaying() && b.isPlaying() && one != std::vector<float>(400, 0.0f));
    }
    ma_sound c;
    { // fix 11
        const fs::path p = dir / "repaired.wav";
        const Bytes good = wav(1, 48000, 16, ::raw(noise(100)));
        for (const Bytes& bad : {Bytes(), Bytes(500, 'x'), Bytes(good.begin(), good.begin() + 30),
                                 flac(1, 0, noise(200), 100)}) {
            save(p, bad);
            assert(!engine.load(p) && !engine.load(p));
            save(p, good);
            assertCode(engine.load(p), MA_SUCCESS);
        }
        save(p, Bytes(500, 'x'));
        const ma_result r = raw.load(p, &c);
        save(p, good);
        assert(r != MA_SUCCESS && raw.load(p, &c) == r);
    }
    assertCode(engine.load(dir / "missing.wav"), raw.load(dir / "missing.wav", &c));
    assert(engine.load(dir / "missing.wav").error().code == std::errc::no_such_file_or_directory);
    assertCode(engine.load(dir), RawDecoder<float>(dir).init);
    fs::path nul = dir / "stereo16.wav";
    nul += fs::path(std::string("\0x", 2));
    assertCode(engine.load(nul), errc::invalid_args);
    for (const Bytes& odd : {wav(1, 1, 16, ::raw(noise(100))), wav(1, 384000, 16, ::raw(noise(100))),
                             flac(1, 1, noise(100), 100), flac(1, 1048575, noise(100), 100)}) {
        save(dir / "odd rate", odd); // what the decoder takes the engine must take too
        auto s = orThrow(engine.load(dir / "odd rate"));
        orThrow(s.play());
        mix(engine.native(), 1000);
    }

    // how long the old place is heard after rewind(): what the header says
    for (const float pitch : {1.0f, 0.1f, 0.01f}) {
        Audio<float> a{std::vector<float>(48000, 0.5f), {1, 48000}};
        std::fill(a.samples.begin(), a.samples.begin() + 1000, 0.0f);
        auto s = orThrow(engine.load(std::move(a)));
        orThrow(s.setPitch(pitch));
        orThrow(s.play());
        while (mix(engine.native(), 480)[0] < 0.4f) {
        }
        orThrow(s.rewind());
        std::size_t old = 0;
        while (mix(engine.native(), 1)[0] > 0.01f)
            ++old;
        assert(old <= std::size_t(480 + 480 / pitch + 10));
    }

    // fix 10: bad numbers are errors and change nothing
    const float nan = std::numeric_limits<float>::quiet_NaN(), inf = std::numeric_limits<float>::infinity(),
                most = std::numeric_limits<float>::max();
    auto s = orThrow(engine.load(Audio<float>{std::vector<float>(96000, 0.5f), {2, 48000}}));
    for (const float bad : {nan, inf, -inf, most, -most, -0.5f, 1000.5f, 1e30f}) {
        assertCode(s.setVolume(bad), errc::invalid_args);
        assertCode(engine.setVolume(bad), errc::invalid_args);
    }
    for (const float bad : {nan, inf, -inf, most, -1.0f, 0.0f, 0.0009f, 100.5f, 1e30f})
        assertCode(s.setPitch(bad), errc::invalid_args);
    assert(ma_sound_get_volume(s.native()) == 1 && ma_sound_get_pitch(s.native()) == 1 &&
           ma_engine_get_volume(engine.native()) == 1);
    auto slow = orThrow(engine.load(Audio<float>{std::vector<float>(100, 0.5f), {1, 24000}}));
    assertCode(slow.setPitch(0.0015f), errc::invalid_args); // half of it, for C
    assertCode(slow.setPitch(0.003f), MA_SUCCESS);
    // the largest allowed ones give finite samples
    auto t = orThrow(engine.load(Audio<float>{std::vector<float>(96000, -0.7f), {2, 48000}}));
    for (Sound* loud : {&s, &t}) {
        orThrow(loud->setVolume(1000));
        orThrow(loud->setLooping(true));
        orThrow(loud->play());
    }
    orThrow(engine.setVolume(1000));
    for (const float pitch : {100.0f, 0.001f, 1.0f}) {
        orThrow(s.setPitch(pitch));
        for (const float x : mix(engine.native(), 3000))
            assert(std::isfinite(x));
    }

    // moved from
    Sound moved = std::move(s);
    assert(moved.isPlaying() && !s.isPlaying() && s.native() == nullptr);
    for (const auto& r : {s.play(), s.stop(), s.rewind(), s.setVolume(1), s.setPitch(1), s.setLooping(true)})
        assertCode(r, errc::invalid_args);
    Engine gone = orThrow(Engine::open(silentDevice()));
    { Engine taken = std::move(gone); }
    assertCode(gone.setVolume(1), errc::invalid_args);
    assertCode(gone.load("x.wav"), errc::invalid_args);
    assertCode(gone.load(Audio<float>()), errc::invalid_args);
    assert(gone.native() == nullptr);
}

void testRunningEngine(const fs::path& dir)
{
    const fs::path p = dir / "stereo16.wav";
    save(p, wav(2, 48000, 16, raw(noise(9600))));
    std::optional<Engine> engine = orThrow(Engine::open(silentDevice()));
    { // by the clock: 100 ms, then it ends
        auto s = orThrow(engine->load(p));
        assert(!s.isPlaying());
        orThrow(s.play());
        assert(s.isPlaying());
        waitFor([&] { return !s.isPlaying(); });
    }
    std::vector<Sound> sounds; // come and go while the device mixes them
    std::mt19937 random(9);
    for (int i = 0; i < 300; ++i) {
        if (i % 2 == 0)
            sounds.push_back(orThrow(engine->load(p)));
        else
            sounds.push_back(orThrow(engine->load(Audio<std::int16_t>{noise(random() % 500 * 2), {2, 44100}})));
        orThrow(sounds.back().setLooping(random() % 2 == 0));
        orThrow(sounds.back().play());
        if (random() % 2 == 0)
            orThrow(sounds[random() % sounds.size()].rewind());
        if (sounds.size() > 8)
            sounds.erase(sounds.begin() + std::ptrdiff_t(random() % sounds.size()));
    }
    Sound last = orThrow(engine->load(p));
    orThrow(last.setLooping(true));
    orThrow(last.play());
    engine.reset(); // the sounds keep it
    sounds.clear();
    assert(last.isPlaying() && ma_device_is_started(ma_engine_get_device(ma_sound_get_engine(last.native()))));
    orThrow(last.stop());
    assert(!last.isPlaying());
}

// ---- the rest ----

void testErrors()
{
    assert(std::string(miniaudio::category().name()) == "miniaudio");
    for (int c = 5; c > -420; --c)
        assert(miniaudio::category().message(c) == ma_result_description(static_cast<ma_result>(c)));
    assert(std::error_code(errc::out_of_memory) == std::errc::not_enough_memory);
    assert(std::error_code(errc::access_denied) == std::errc::permission_denied);
    assert(std::error_code(errc::invalid_args) == std::errc::invalid_argument);
    assert(std::error_code(errc::no_device) == errc::no_device && std::error_code(errc::no_device) != errc::busy);

    const auto code = [](auto f) {
        try {
            f();
        } catch (const std::system_error& e) {
            return std::make_pair(e.code(), std::string(e.what()));
        }
        assert(false);
        return std::make_pair(std::error_code(), std::string());
    };
    const auto missing = code([] { orThrow(Decoder<float>::open("missing.wav")); });
    assert(missing.first == errc::does_not_exist);
    const std::string text = ma_result_description(MA_DOES_NOT_EXIST);
    assert(missing.second.find(text) != std::string::npos && missing.second.find(text) == missing.second.rfind(text));
    const auto noBytes = code([] { orThrow(Decoder<float>::fromMemory("xx")); });
    assert(noBytes.second.find("not a WAV, FLAC or MP3 sound") == 0);
}

void testInput()
{
    assert(Input("a\0b").size() == 3 && Input("a\0").size() == 2 && Input("").empty()); // only the last NUL goes
    const Bytes none; // MSVC Debug: no look at the iterators of an empty vector
    assert(Input(none.begin(), none.end()).empty() && Input(none.begin(), none.size()).empty());
    static_assert(!std::is_constructible_v<Input, char*> && !std::is_constructible_v<Input, const char*> &&
                  !std::is_constructible_v<Input, std::nullptr_t>); // strlen on a buffer could read past its end
    static_assert(!std::is_constructible_v<Input, char (&)[8]> && std::is_constructible_v<Input, const char (&)[8]>);
    static_assert(!std::is_constructible_v<Input, std::vector<int>> && !std::is_constructible_v<Input, int>);
    const Bytes b = wav(1, 8000, 16, raw(noise(10)));
    const std::string s(b.begin(), b.end());
    for (const Input& in : {Input(b), Input(s), Input(std::string_view(s)), Input({b.data(), b.size()})})
        assert(orThrow(orThrow(Decoder<std::int16_t>::fromMemory(in)).readAll(10)).samples == noise(10));
}

} // namespace

int main()
try {
#ifdef _MSC_VER // a failed assert prints and exits instead of opening a dialog
    _set_error_mode(_OUT_TO_STDERR);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
    _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
#endif
    // Polish letters in every path, and Japanese ones, which no code page of a Polish or English Windows has
    const fs::path dir = fs::current_path() / (L"za\u017c\u00f3\u0142\u0107 g\u0119\u015bl\u0105 \u65e5\u672c " +
                                               std::to_wstring(std::random_device{}()));
    assert(fs::create_directory(dir));

    testErrors();
    testInput();
    testLifetime();
    testTaggedMp3();
    testDecoder<std::int16_t>();
    testDecoder<float>();
    testBadData<std::int16_t>();
    testBadData<float>();
    testFiles<std::int16_t>(dir);
    testFiles<float>(dir);
    testEncoder<std::int16_t>(dir);
    testEncoder<float>(dir);
    testDeviceList();
#ifdef _WIN32
    testCom([](const DeviceInfo& where) { return Engine::open(where); });
    testCom([](const DeviceInfo& where) { return Device::playback({2, 48000}, kNothing, where); });
#endif
    testDevice<std::int16_t>();
    testDevice<float>();
    testCallbackErrors();
    testAudio<std::int16_t>();
    testAudio<float>();
    testEngine(dir);
    testRunningEngine(dir);

    assert(openContexts == 0);
    fs::remove_all(dir);
    std::printf("ok, %d results compared with raw miniaudio\n", compared);
} catch (const std::exception& e) {
    std::fprintf(stderr, "unexpected exception: %s\n", e.what());
    return 1;
}
