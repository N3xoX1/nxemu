// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstring>
#include <optional>
#include <span>

#include "module_common/assert_format.h"
#include "yuzu_video_core/macro/container_hash.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/macro/macro.h"
#include "yuzu_video_core/macro/macro_hle.h"
#include "yuzu_video_core/macro/macro_interpreter.h"

#if (defined(_M_X64) || defined(__x86_64__) || defined(ARCHITECTURE_x86_64)) && !defined(_M_ARM64EC)
#include "yuzu_video_core/macro/macro_jit_x64.h"
#elif defined(__aarch64__) || defined(_M_ARM64) || defined(ARCHITECTURE_arm64)
#include "yuzu_video_core/macro/macro_jit_arm64.h"
#endif

namespace Tegra {

MacroEngine::MacroEngine(Engines::Maxwell3D& maxwell3d_)
    : hle_macros{std::make_unique<Tegra::HLEMacro>(maxwell3d_)}, maxwell3d{maxwell3d_} {}

MacroEngine::~MacroEngine() = default;

void MacroEngine::AddCode(uint32_t method, uint32_t data) {
    uploaded_macro_code[method].push_back(data);
}

void MacroEngine::ClearCode(uint32_t method) {
    if (method < fast_lookup.size()) {
        fast_lookup[method] = {};
    }
    macro_cache.erase(method);
    uploaded_macro_code.erase(method);
}

const std::vector<uint32_t>& MacroEngine::CompleteParameters(const std::vector<uint32_t>& parameters,
                                                        uint32_t count) {
    if (parameters.size() >= count) [[likely]] {
        return parameters;
    }
    LOG_ERROR(HW_GPU, "Macro called with {} parameters instead of {}", parameters.size(), count);
    // Only the parameters of the call are refreshed later, not the copy
    maxwell3d.FrontRefreshParameters();
    completed_parameters.assign(parameters.begin(), parameters.end());
    completed_parameters.resize(count, 0);
    return completed_parameters;
}

void MacroEngine::Execute(uint32_t method, const std::vector<uint32_t>& parameters) {
    if (method < fast_lookup.size()) {
        const FastEntry entry = fast_lookup[method];
        if (entry.program) [[likely]] {
            if (entry.is_lle) {
                maxwell3d.FrontRefreshParameters();
                entry.program->Execute(parameters, method);
            } else {
                maxwell3d.FrontHLEMacro(
                    entry.program, CompleteParameters(parameters, entry.parameter_count), method);
            }
            return;
        }
    }
    std::unordered_map<uint32_t, CacheInfo>::iterator compiled_macro = macro_cache.find(method);
    if (compiled_macro != macro_cache.end()) {
        const CacheInfo& cache_info = compiled_macro->second;
        if (cache_info.has_hle_program) {
            maxwell3d.FrontHLEMacro(cache_info.hle_program.get(),
                                    CompleteParameters(parameters, cache_info.parameter_count),
                                    method);
        } else {
            maxwell3d.FrontRefreshParameters();
            cache_info.lle_program->Execute(parameters, method);
        }
    } else {
        // Macro not compiled, check if it's uploaded and if so, compile it
        std::optional<uint32_t> mid_method;
        const std::unordered_map<uint32_t, std::vector<uint32_t>>::iterator macro_code = uploaded_macro_code.find(method);
        if (macro_code == uploaded_macro_code.end()) {
            for (const auto& [method_base, code] : uploaded_macro_code) {
                if (method >= method_base && (method - method_base) < code.size()) {
                    mid_method = method_base;
                    break;
                }
            }
            if (!mid_method.has_value()) {
                ASSERT_MSG(false, "Macro 0x{0:x} was not uploaded", method);
                return;
            }
        }
        CacheInfo& cache_info = macro_cache[method];

        if (!mid_method.has_value()) {
            cache_info.lle_program = Compile(macro_code->second);
            cache_info.hash = Common::HashValue(macro_code->second);
        } else {
            const std::vector<uint32_t>& macro_cached = uploaded_macro_code[mid_method.value()];
            const uint32_t rebased_method = method - mid_method.value();
            std::vector<uint32_t>& code = uploaded_macro_code[method];
            code.resize(macro_cached.size() - rebased_method);
            std::memcpy(code.data(), macro_cached.data() + rebased_method,
                        code.size() * sizeof(uint32_t));
            cache_info.hash = Common::HashValue(code);
            cache_info.lle_program = Compile(code);
        }

        std::unique_ptr<CachedMacro> hle_program = hle_macros->GetHLEProgram(cache_info.hash);
        if (hle_program) {
            cache_info.has_hle_program = true;
            cache_info.parameter_count = hle_program->ParameterCount();
            cache_info.hle_program = std::move(hle_program);
        }
        if (method < FAST_LOOKUP_SIZE) {
            if (method >= fast_lookup.size()) {
                fast_lookup.resize(method + 1);
            }
            fast_lookup[method] = cache_info.has_hle_program
                                      ? FastEntry{cache_info.hle_program.get(), false,
                                                  cache_info.parameter_count}
                                      : FastEntry{cache_info.lle_program.get(), true};
        }
        if (cache_info.has_hle_program) {
            maxwell3d.FrontHLEMacro(cache_info.hle_program.get(),
                                    CompleteParameters(parameters, cache_info.parameter_count),
                                    method);
        } else {
            maxwell3d.FrontRefreshParameters();
            cache_info.lle_program->Execute(parameters, method);
        }
    }
}

std::unique_ptr<MacroEngine> GetMacroEngine(Engines::Maxwell3D& maxwell3d) {
#if (defined(_M_X64) || defined(__x86_64__) || defined(ARCHITECTURE_x86_64)) && !defined(_M_ARM64EC)
    return std::make_unique<MacroJITx64>(maxwell3d);
#elif defined(__aarch64__) || defined(_M_ARM64) || defined(ARCHITECTURE_arm64)
    return std::make_unique<MacroJITArm64>(maxwell3d);
#else
    return std::make_unique<MacroInterpreter>(maxwell3d);
#endif
}

} // namespace Tegra
