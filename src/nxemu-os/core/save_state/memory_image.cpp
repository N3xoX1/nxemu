// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/save_state/memory_image.h"

#include <algorithm>
#include <cstring>
#include <utility>

#include "common/parallel_for.h"
#include "common/state_archive.h"
#include "common/state_file.h"
#include "core/core.h"
#include "core/device_memory.h"
#include "core/hle/kernel/k_memory_manager.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"

namespace SaveState
{

namespace
{

// The unit in which the host gives memory
constexpr std::size_t PieceSize = 64 * 1024;
constexpr const char * StreamName = "memory";

struct NoContext
{
};

bool IsZero(std::span<const std::uint8_t> data)
{
    // Equal to itself one byte further, and the first byte is zero
    return data[0] == 0 && std::memcmp(data.data(), data.data() + 1, data.size() - 1) == 0;
}

} // namespace

MemoryImage::MemoryImage(Core::System & system) :
    m_memory(system.DeviceMemory())
{
    Kernel::KProcess & process = *system.ApplicationProcess();
    using Range = std::pair<std::size_t, std::size_t>;
    const auto to_range = [](Kernel::KPhysicalAddress address, std::size_t num_pages) {
        const std::size_t begin = address.GetValue() - Core::DramMemoryMap::Base;
        return Range{begin, begin + num_pages * Kernel::PageSize};
    };

    // What stays as it is in the running game: the code, which the emulator may have patched, and
    // memory that holds objects of the emulator.
    std::vector<Range> kept;
    for (const auto & [address, num_pages] : process.MemoryOutsideStates())
    {
        kept.push_back(to_range(address, num_pages));
    }
    std::ranges::sort(kept);

    system.Kernel().MemoryManager().VisitUsedPages(process.GetMemoryPool(), [&](Kernel::KPhysicalAddress address, std::size_t num_pages) {
        auto [begin, end] = to_range(address, num_pages);
        for (const auto & [kept_begin, kept_end] : kept)
        {
            if (kept_end > begin && kept_begin < end)
            {
                AddUsed(begin, std::max(begin, kept_begin));
                begin = std::min(kept_end, end);
            }
        }
        AddUsed(begin, end);
    });
}

void MemoryImage::AddUsed(std::size_t begin, std::size_t end)
{
    while (begin < end)
    {
        const std::size_t piece_end = std::min(end, (begin / PieceSize + 1) * PieceSize);
        m_pieces.push_back({begin, piece_end - begin});
        begin = piece_end;
    }
}

std::span<std::uint8_t> MemoryImage::Data(const Piece & piece) const
{
    return {m_memory.GetPointerFromRaw<std::uint8_t>(piece.offset), piece.size};
}

void MemoryImage::Save(Common::StateArchive & ar, Common::StateFileWriter & file)
{
    std::vector<std::uint8_t> has_data(m_pieces.size());
    Common::ParallelFor<NoContext>(m_pieces.size(), [&](std::size_t i, NoContext &) {
        const Piece & piece = m_pieces[i];
        has_data[i] = !m_memory.buffer.IsUntouched(piece.offset, piece.size) && !IsZero(Data(piece));
    });
    // On Windows the read gave RAM to the pages that the game never used. This gives it back later.
    m_memory.NotifyTrimActivity();
    ar(has_data);

    std::vector<std::span<const std::uint8_t>> pieces;
    for (std::size_t i = 0; i < m_pieces.size(); ++i)
    {
        if (has_data[i])
        {
            pieces.push_back(Data(m_pieces[i]));
        }
    }
    file.Add(StreamName, pieces);
}

void MemoryImage::Load(Common::StateArchive & ar, const Common::StateFileReader & file)
{
    std::vector<std::uint8_t> has_data;
    ar(has_data);
    if (has_data.size() != m_pieces.size())
    {
        throw Common::StateError("The state is damaged: the size of the memory is wrong");
    }
    std::vector<std::span<std::uint8_t>> pieces;
    std::vector<Piece> zeros;
    for (std::size_t i = 0; i < m_pieces.size(); ++i)
    {
        if (has_data[i])
        {
            pieces.push_back(Data(m_pieces[i]));
        }
        else if (!zeros.empty() && zeros.back().offset + zeros.back().size == m_pieces[i].offset)
        {
            zeros.back().size += m_pieces[i].size;
        }
        else
        {
            zeros.push_back(m_pieces[i]);
        }
    }
    file.Read(StreamName, pieces);
    Common::ParallelFor<NoContext>(zeros.size(), [&](std::size_t i, NoContext &) {
        m_memory.buffer.ClearBackingRegion(zeros[i].offset, zeros[i].size, 0);
    });
    m_memory.NotifyTrimActivity();
}

} // namespace SaveState
