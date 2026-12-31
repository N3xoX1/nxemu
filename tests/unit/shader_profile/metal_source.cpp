// SPDX-License-Identifier: GPL-2.0-or-later
#include "yuzu_video_core/renderer_metal/mtl_shader_source.h"

#include <array>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string_view>
#include <thread>

namespace {
void Check(bool ok) {
    if (!ok) throw std::runtime_error("shared MSL source mismatch");
}
void TestSource() {
    std::string text(65536, 'm');
    text.replace(100, 8, "texture0");
    text[32] = '\0';
    const uint64_t hash = Common::CityHash64(text.data(), text.size());
    Metal::MslSource cached{text};
    const char* original = cached.Text().data();
    Check(cached.Text() == text && cached.Hash() == hash);
    std::array<std::jthread, 4> workers;
    for (std::jthread& worker : workers) {
        worker = std::jthread([copy = cached, original, &text, hash] {
            for (int i = 0; i < 100; ++i) {
                Metal::MslSource job = copy;
                Check(job.Text().data() == original && job.Text() == text && job.Hash() == hash);
            }
        });
    }
    cached = {};
    Check(cached.Text().empty() && cached.Hash() == Common::CityHash64("", 0));
    cached = Metal::MslSource{"replacement"};
    Check(cached.Text() == "replacement");
}

template<class Source, class Hash>
void Measure(const char* label, const Source& cached, Hash hash) {
    constexpr size_t count = 10000;
    uint64_t result = 0;
    const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    for (size_t i = 0; i < count; ++i) {
        Source stage = cached;
        Source job = stage;
        result += hash(job);
    }
    const std::chrono::steady_clock::duration elapsed = std::chrono::steady_clock::now() - start;
    Check(result == hash(cached) * count);
    std::printf("%s %.2f ns/job\n", label,
                std::chrono::duration<double, std::nano>(elapsed).count() / count);
}
} // namespace

int main(int argc, char** argv) {
    TestSource();
    if (argc == 2 && std::string_view{argv[1]} == "--benchmark") {
        const std::string text(65536, 's');
        const Metal::MslSource cached{text};
        Measure("copy + hash", text, [](const auto& s) { return Common::CityHash64(s.data(), s.size()); });
        Measure("shared", cached, [](const auto& s) { return s.Hash(); });
    }
}
