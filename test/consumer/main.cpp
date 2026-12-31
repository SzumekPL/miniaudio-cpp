#ifdef _WIN32
#include <windows.h> // without NOMINMAX on purpose: its min/max macros must not break miniaudio.hpp
#endif
#include <miniaudio.hpp>

#include <filesystem>
#include <vector>

int main()
{
    const std::filesystem::path file = "consumer.wav";
    const std::vector<float> samples(960, 0.5f);
    {
        auto wav = miniaudio::Encoder<float>::create(file, {2, 48000});
        if (!wav || !wav->write(samples) || !wav->close())
            return 1;
    }
    auto decoder = miniaudio::Decoder<float>::open(file);
    if (!decoder)
        return 1;
    auto audio = decoder->readAll(1000);
    if (!audio || audio->samples != samples)
        return 1;

    auto engine = miniaudio::Engine::open(miniaudio::silentDevice());
    if (!engine)
        return 1;
    auto sound = engine->load(std::move(*audio));
    return sound && sound->play() ? 0 : 1;
}
