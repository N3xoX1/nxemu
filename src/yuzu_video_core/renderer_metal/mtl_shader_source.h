// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include "common/cityhash.h"

namespace Metal {

// Publish only the final source, after all MSL rewrites. The translation
// cache, stage cache and queued pipeline jobs share the same immutable bytes
// and library key, even if a cache evicts the stage before a worker runs.
class MslSource {
    struct Data {
        explicit Data(std::string source)
            : text{std::move(source)}, hash{Common::CityHash64(text.data(), text.size())} {}
        std::string text;
        uint64_t hash;
    };

public:
    MslSource() = default;
    explicit MslSource(std::string source)
        : data{std::make_shared<const Data>(std::move(source))} {}

    [[nodiscard]] const std::string& Text() const {
        static const std::string empty;
        return data ? data->text : empty;
    }

    [[nodiscard]] uint64_t Hash() const {
        return data ? data->hash : Common::CityHash64("", 0);
    }

private:
    std::shared_ptr<const Data> data;
};

} // namespace Metal
