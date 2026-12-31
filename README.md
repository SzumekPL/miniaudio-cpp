<p align="center">
  <img width="694" src="docs/logo.svg" alt="miniaudio-cpp: sound for modern C++">
</p>

<p align="center">
  <img src="https://img.shields.io/badge/C%2B%2B-17%20%7C%2023-6366f1?style=flat-square" alt="C++17 and C++23">
  <img src="https://img.shields.io/badge/miniaudio-0.11.26-f0abfc?style=flat-square" alt="miniaudio 0.11.26">
  <img src="https://img.shields.io/badge/wrapper-one%20header-0ea5e9?style=flat-square" alt="the wrapper is one header">
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-3fb950?style=flat-square" alt="MIT license"></a>
</p>

<p align="center">
  <a href="#-quick-start">Quick start</a> ·
  <a href="#-api">API</a> ·
  <a href="#-errors">Errors</a> ·
  <a href="#-differences-from-the-c-api">Differences from C</a>
</p>

<h1></h1>

<img align="right" width="50%" src="docs/typed.svg" alt="The same job: 25 lines in C, 4 with miniaudio-cpp">

**The miniaudio you know, without the pain of C.**

A small C++17/C++23 wrapper for [miniaudio](https://github.com/mackron/miniaudio) 0.11.26, the C library that plays, records and decodes sound without other libraries.

- **Easy:** load a file, press play; samples are `std::int16_t` or `float`, not `void*`.
- **Safe:** C objects free themselves in any order, and you can move them while they play.
- **Clear:** errors are values (`std::expected`), or exceptions with `miniaudio::orThrow`.
- **Small:** one header, C++17 or C++23.

<br clear="right">

## 🚀 Quick start

### Step 1. Add it to your project

<details>
<summary><b>As a subfolder</b></summary>
<br>

```cmake
add_subdirectory(miniaudio-cpp)
target_link_libraries(my_app PRIVATE miniaudio_cpp::miniaudio_cpp)
```

</details>

<details>
<summary><b>As an installed package</b></summary>
<br>

First `cmake --install build --prefix <folder>`, then:

```cmake
find_package(miniaudio_cpp CONFIG REQUIRED) # with -DCMAKE_PREFIX_PATH=<folder>
target_link_libraries(my_app PRIVATE miniaudio_cpp::miniaudio_cpp)
```

The install puts `miniaudio.h`, the library and the two C++17 headers in `miniaudio_cpp` subfolders, so it does not overwrite another copy of miniaudio.

</details>

### Step 2. Use it

Play a file:

```cpp
#include <miniaudio.hpp>
#include <chrono>
#include <iostream>
#include <thread>

int main()
try {
    using miniaudio::orThrow;
    auto engine = orThrow(miniaudio::Engine::open());   // the default sound card
    auto sound = orThrow(engine.load("music.mp3"));    // WAV, FLAC or MP3
    orThrow(sound.setVolume(0.5f));
    orThrow(sound.play());
    while (sound.isPlaying())
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
```

Convert a file to WAV, here without exceptions:

```cpp
bool toWav(const std::filesystem::path& from, const std::filesystem::path& to)
{
    auto in = miniaudio::Decoder<std::int16_t>::open(from);
    if (!in) {
        std::cerr << "read: " << in.error().message << '\n';
        return false;
    }
    auto audio = in->readAll(3600 * in->format().sampleRate); // at most an hour
    if (!audio)
        return false;
    auto out = miniaudio::Encoder<std::int16_t>::create(to, audio->format);
    return out && out->write(audio->samples) && out->close(); // close() tells you that the disk is full
}
```

Your own sound, from a function that the sound card calls:

```cpp
double phase = 0;
auto device = miniaudio::orThrow(miniaudio::Device::playback({2, 48000}, [&](miniaudio::span<float> out) {
    for (std::size_t i = 0; i < out.size(); i += 2) { // samples in turns: left, right
        out[i] = out[i + 1] = static_cast<float>(0.2 * std::sin(phase));
        phase += 2 * 3.14159265358979 * 440 / 48000;
    }
}));
miniaudio::orThrow(device.start());
```

## 📖 API

Everything is in the namespace `miniaudio`. `Result<T>` is `std::expected<T, miniaudio::Error>`, `Format` is `{channels, sampleRate}`, and `Audio<Sample>` is `samples` (one sample from each channel in turns) and `format`. A frame is one sample from each channel.

| Function | What it does |
|---|---|
| `Decoder<S>::open(path)`, `fromMemory(bytes)` | reads WAV, FLAC or MP3 as `std::int16_t` or `float` samples; copies the bytes |
| `read(buffer)` | the next samples; returns the filled part of the buffer, an empty one at the end |
| `readAll(maxFrames)` | the rest of the sound as `Audio<S>`, at most `maxFrames` frames |
| `seek(frame)`, `position()`, `length()`, `format()` | the place, the length in frames, the channels and the sample rate |
| `Encoder<S>::create(path, format)`, `write(samples)`, `close()` | writes a WAV file: 16 bits or `float` |
| `Device::playback(format, function)`, `capture(format, function)` | a sound card; the function gets a `span<S>` to fill or a `span<const S>` with the recording |
| `start()`, `stop()`, `isRunning()`, `failed()` | controls the device |
| `Engine::open()`, `load(path)`, `load(audio)`, `setVolume(v)` | a mixer: many sounds at the same time on one card |
| `Sound`: `play()`, `stop()`, `rewind()`, `setVolume(v)`, `setPitch(p)`, `setLooping(b)`, `isPlaying()` | one sound of the mixer |
| `devices()` | the lists `playback` and `capture`; you can give an element of a list to `Device` and `Engine` as the last parameter |
| `silentDevice()` | a device without a sound card, for tests and servers: time goes on, you hear nothing |

You can move the objects also while they play. C structures that must not move after initialization are on the heap. The order of destroying does not matter: a `Sound` keeps its `Engine` and its samples. `native()` gives the C object for things that the wrapper does not have. Do not use one object from two threads at the same time.

Paths are `std::filesystem::path`, so letters outside ASCII work on Windows too. But a literal `"zażółć.wav"` is read there in the code page of the system: write `L"zażółć.wav"`, or `u8"zażółć.wav"` in C++20.

## 🎛️ The function called by the sound card

It works in a thread that cannot wait: no allocating memory, no files and no locks, or the sound breaks. The wrapper itself does nothing like this on the way.

- An exception does not go through C. The device goes on playing silence, `failed()` returns `true`, and the next `stop()` or `start()` throws this exception.
- `start()` and `stop()` inside this function return `errc::deadlock`. In C the program then waits for itself without end.
- You can even destroy the device in it: another thread closes it when the function ends.

## 🚨 Errors

`Error` has a `code` (`std::error_code`) and a `message`. The end of the data is not an error.

| Code | When |
|---|---|
| `miniaudio::errc::invalid_file`, `no_backend` from a decoder | this is not WAV, FLAC or MP3, or the start is damaged |
| `miniaudio::errc::no_backend`, `no_device` from a device | there is no working sound system or no card |
| `miniaudio::errc::too_big` | a sound longer than the limit; a WAV bigger than 4 GiB |
| `miniaudio::errc::bad_seek` | a jump past the end |
| `miniaudio::errc::deadlock` | `start()` or `stop()` in the device's own function |
| `miniaudio::errc::invalid_args` | a wrong number of channels, sample rate, volume...; an object after a move |
| `std::errc::no_such_file_or_directory`, `permission_denied`, `no_space_on_device`... | errors of files |

## 🔍 Differences from the C API

These differences from C are there on purpose:

<details>
<summary><b>Show all 9 differences</b></summary>
<br>

1. `seek` past the end is the error `bad_seek`, and the position does not change. C stops at the end, returns success and gives a position that does not exist. In an MP3 with a LAME tag C also does not move when it jumps to one of the frames in the middle.
2. A full disk is an error of writing a WAV. C returns success and ignores the result of closing the file.
3. Writing a WAV with more than 254 channels, over 384000 Hz or over 4 GiB is an error. C cuts the numbers in the header or writes a file that it cannot open later.
4. Without a sound card `open()` returns an error. C then opens a device that nobody hears, and returns success.
5. A sample rate of a device outside 8000..384000 Hz is an error. Below 100 Hz C starts a fake device that never calls the function.
6. Samples from memory play with their own sample rate. C leaves zero in `ma_audio_buffer_ref` and plays them at a wrong speed.
7. A volume outside 0..1000 and a pitch outside 0.001..100 are errors. C ignores some of them, and makes infinity from others.
8. You can repair and load a file that once could not be loaded to an `Engine`. In C this path does not work any more until the end of the engine. For this reason a FLAC file with a sample rate of 0 Hz is rejected at once.
9. `stop()` waits until the function of the device ends. C returns too early when the system itself stopped the device before.

</details>

## 🔧 For developers

<details>
<summary><b>Build and test</b></summary>
<br>

You need CMake 3.24 or newer, a C++17 compiler (MSVC 2022, GCC, Clang) and Git. CMake downloads miniaudio (git, the release tag from the first `GIT_TAG` in `CMakeLists.txt`) and builds a static library from `miniaudio.c`. The libraries of the sound system (WASAPI, ALSA, PulseAudio...) are loaded only when the program runs, so you do not need them to build. It also downloads two headers that replace missing types in C++17: [tl::expected](https://github.com/TartanLlama/expected) v1.3.1 and [span-lite](https://github.com/martinmoene/span-lite) v0.11.0. C++23 does not use them.

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
```

```powershell
cmake --build build --config Release
```

```powershell
ctest --test-dir build -C Release --output-on-failure
```

The test does not open a real sound card and downloads nothing: it makes the WAV, FLAC and MP3 files itself.

</details>

<details>
<summary><b>CI</b></summary>
<br>

- **CI** (`.github/workflows/ci.yml`) builds the project and runs the tests on every push to `main` and every PR: GCC and Clang on Ubuntu, MSVC on Windows, in Debug and Release (C++23), GCC in C++17, and GCC with ASan and UBSan (leaks, double free, access outside a buffer, undefined behavior). After the tests it installs the package and builds `test/consumer` with `find_package`, like another project would.
- **Upstream** (`.github/workflows/upstream.yml`) checks every Monday if there is a newer miniaudio release tag. If yes, it updates the first `GIT_TAG`, builds, runs the tests and opens an issue `Upstream <tag>: tests passed/failed` with the result and a ready change for `CMakeLists.txt` (one issue for each release). You can also start it by hand (Actions → Upstream → Run workflow).

</details>

## 🚧 Limits

- A cut or damaged file gives the samples that can be read and ends without an error, as in C. `length()` shows what is missing for a FLAC that knows its length and an MP3 with a Xing or LAME tag, but not for a normal WAV (PCM or `float`): there C shortens the length to what is left. For an MP3 without a tag it counts the length by decoding the whole file. A FLAC that does not know its length gives 0.
- In a damaged file, a failed `seek` and a `readAll` over the limit do not always go back exactly to where they were.
- Not supported: the node graph, 3D sound, latency settings, your own backends and decoders, converters and filters. You still have `native()`.
- `Engine::load(path)` keeps the whole encoded file in memory and decodes it while playing.
- After `rewind()` you still hear the old place, as in C: up to one period of the device, counted in frames of the sound. Usually this is 10 ms, but with `setPitch(0.01f)` a hundred times longer.
- On Windows C turns on COM (MTA) in the thread that opens an `Engine` or a `Device`, and turns it off when closing. When another thread closes it, COM stays on in the first one. So in a window thread call your `OleInitialize` before `open()`.
- miniaudio recognizes files loaded to an `Engine` by a 32-bit hash of the path. Two different paths with the same hash are very unlikely, but the second one then plays the sound of the first.
- Writing only to WAV: miniaudio does not write other formats.

## 📄 License

miniaudio is in the public domain or, if you prefer, under the MIT No Attribution license, and it is linked statically here. The wrapper itself uses the MIT license (file `LICENSE`). The two C++17 headers installed with the package have their own licenses: tl::expected CC0, span-lite Boost Software License 1.0.

---

🤖 AI model used: Claude Opus 5.6 eXtra
