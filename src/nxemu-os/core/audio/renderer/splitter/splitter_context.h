// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2022 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>

#include "core/audio/renderer/splitter/splitter_destinations_data.h"
#include "core/audio/renderer/splitter/splitter_info.h"
#include <cstdint>

namespace Common {
class StateArchive;
}

namespace AudioCore {
struct AudioRendererParameterInternal;
class WorkbufferAllocator;

namespace Renderer {
class BehaviorInfo;

/**
 * The splitter allows much more control over how sound is mixed together.
 * Previously, one mix can only connect to one other, and you may need
 * more mixes (and duplicate processing) to achieve the same result.
 * With the splitter, many-to-one and one-to-many mixing is possible.
 * This was added in revision 2.
 * Had a bug with incorrect numbers of destinations, fixed in revision 5.
 */
class SplitterContext {
    struct InParameterHeader {
        /* 0x00 */ uint32_t magic; // 'SNDH'
        /* 0x04 */ int32_t info_count;
        /* 0x08 */ int32_t destination_count;
        /* 0x0C */ char unk0C[0x14];
    };
    static_assert(sizeof(InParameterHeader) == 0x20,
                  "SplitterContext::InParameterHeader has the wrong size!");

public:
    /**
     * Get a destination mix from the given splitter and destination index.
     *
     * @param splitter_id    - Splitter index to get from.
     * @param destination_id - Destination index within the splitter.
     * @return Pointer to the found destination. May be nullptr.
     */
    SplitterDestinationData* GetDestinationData(int32_t splitter_id, int32_t destination_id);

    /**
     * Get a splitter from the given index.
     *
     * @param index    - Index of the desired splitter.
     * @return Splitter requested.
     */
    SplitterInfo& GetInfo(int32_t index);

    /**
     * Get the total number of splitter destinations.
     *
     * @return Number of destinations.
     */
    uint32_t GetDataCount() const;

    /**
     * Get the total number of splitters.
     *
     * @return Number of splitters.
     */
    uint32_t GetInfoCount() const;

    /**
     * Get a specific global destination.
     *
     * @param index - Index of the desired destination.
     * @return The requested destination.
     */
    SplitterDestinationData& GetData(uint32_t index);

    /**
     * Check if the splitter is in use.
     *
     * @return True if any splitter or destination is in use, otherwise false.
     */
    bool UsingSplitter() const;

    /**
     * Mark all splitters as having new connections.
     */
    void ClearAllNewConnectionFlag();

    /**
     * Initialize the context.
     *
     * @param behavior - Used to check for splitter support.
     * @param params    - Input parameters.
     * @param allocator - Allocator used to allocate workbuffer memory.
     */
    bool Initialize(const BehaviorInfo& behavior, const AudioRendererParameterInternal& params,
                    WorkbufferAllocator& allocator);

    /**
     * Update the context.
     *
     * @param input - The splitter section of the input buffer, starting with an
     *                InParameterHeader. Nothing outside it is read.
     * @return False if the section is invalid or too short.
     */
    bool Update(std::span<const uint8_t> input);

    /**
     * Update the splitters.
     *
     * @param input          - The splitter section of the input buffer.
     * @param offset         - Current offset within the section,
     *                         input + offset should point to a SplitterInfo::InParameter.
     * @param splitter_count - Number of splitters in the input buffer.
     * @return The offset after the last splitter read.
     */
    uint32_t UpdateInfo(std::span<const uint8_t> input, uint32_t offset, uint32_t splitter_count);

    /**
     * Update the splitters.
     *
     * @param input             - The splitter section of the input buffer.
     * @param offset            - Current offset within the section,
     *                            input + offset should point to a
     *                            SplitterDestinationData::InParameter.
     * @param destination_count - Number of destinations in the input buffer.
     * @return The offset after the last destination read.
     */
    uint32_t UpdateData(std::span<const uint8_t> input, uint32_t offset, uint32_t destination_count);

    /**
     * Update the state of all destinations in all splitters.
     */
    void UpdateInternalState();

    /**
     * Replace the given splitter's destinations with new ones.
     *
     * @param out_info    - Splitter to recompose.
     * @param info_header - Input parameters containing new destination ids.
     */
    void RecomposeDestination(SplitterInfo& out_info, const SplitterInfo::InParameter* info_header);

    /**
     * Old calculation for destinations, this is the thing the splitter bug fixes.
     * Left for compatibility, and now min'd with the actual count to not bug.
     *
     * @return Number of splitter destinations.
     */
    uint32_t GetDestCountPerInfoForCompat() const;

    /**
     * Calculate the size of the required workbuffer for splitters and destinations.
     *
     * @param behavior - Used to check splitter features.
     * @param params    - Input parameters with splitter/destination counts.
     * @return Required buffer size.
     */
    static uint64_t CalcWorkBufferSize(const BehaviorInfo& behavior,
                                  const AudioRendererParameterInternal& params);

    void Serialize(Common::StateArchive& ar);

private:
    /**
     * Setup the context.
     *
     * @param splitter_infos        - Workbuffer for splitters.
     * @param splitter_info_count   - Number of splitters in the workbuffer.
     * @param splitter_destinations - Workbuffer for splitter destinations.
     * @param destination_count     - Number of destinations in the workbuffer.
     * @param splitter_bug_fixed    - Is the splitter bug fixed?
     * @param behavior               - Behavior info for feature support.
     */
    void Setup(std::span<SplitterInfo> splitter_infos, uint32_t splitter_info_count,
               SplitterDestinationData* splitter_destinations, uint32_t destination_count,
               bool splitter_bug_fixed, const BehaviorInfo& behavior);

    /// Workbuffer for splitters
    std::span<SplitterInfo> splitter_infos{};
    /// Number of splitters in buffer
    int32_t info_count{};
    /// Workbuffer for destinations
    SplitterDestinationData* splitter_destinations{};
    /// Number of destinations in buffer
    int32_t destinations_count{};
    /// Is the splitter bug fixed?
    bool splitter_bug_fixed{};
    /// Is explicit previous mix volume reset supported?
    bool splitter_prev_volume_reset_supported{};
    /// Is biquad filter parameter for splitter (REV12) supported?
    bool splitter_biquad_param_supported{};
    /// Is float coefficient/biquad filter v2b parameter supported?
    bool splitter_float_coeff_supported{};
};

} // namespace Renderer
} // namespace AudioCore
