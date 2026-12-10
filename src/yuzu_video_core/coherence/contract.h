// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// Types of the memory coherency contract (docs/gpu-ir-coherence-contract.md, section 5).
// Nothing decides from them yet: the observer uses them to describe what it sees.

#include <cstdint>

namespace VideoCommon::Coherence {

/// Canonical identity of guest memory: a physical range. Device, GPU and CPU addresses are views.
struct PhysRange {
    std::uint64_t address = 0;
    std::uint64_t size = 0;
};

/// Bumped when a view of a range is mapped, unmapped or remapped
using MappingGeneration = std::uint64_t;

/// Who reads or writes guest memory (section 5.2)
enum class Agent : std::uint8_t {
    GuestCpu,
    HleService,
    DmaEngine,
    Gpu,
    QueryUnit,
    InlineToMemory,
    NvnHle,
    Presentation,
};

/// Lifecycle of a write (section 5.3). Visibility is per consumer.
enum class WriteState : std::uint8_t {
    Declared,
    Submitted,
    Completed,
    Visible,
};

/// State of one representation of a range (section 5.4)
enum class RepresentationState : std::uint8_t {
    Valid,
    Stale,
    Pending,
};

} // namespace VideoCommon::Coherence
