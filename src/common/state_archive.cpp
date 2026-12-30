// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/state_archive.h"

#include <cstring>

namespace Common
{

void StateArchive::Bytes(void * data, std::size_t size)
{
    if (size == 0)
    {
        return;
    }
    if (!m_loading)
    {
        const std::uint8_t * const bytes = static_cast<const std::uint8_t *>(data);
        m_output.insert(m_output.end(), bytes, bytes + size);
        return;
    }
    if (size > m_end - m_position)
    {
        throw StateError("The state is damaged");
    }
    std::memcpy(data, m_input.data() + m_position, size);
    m_position += size;
}

std::size_t StateArchive::Count(std::size_t count, std::size_t element_size)
{
    std::uint64_t value = count;
    Bytes(&value, sizeof(value));
    if (m_loading && value > (m_end - m_position) / element_size)
    {
        throw StateError("The state is damaged");
    }
    return static_cast<std::size_t>(value);
}

StateArchive::SectionScope StateArchive::BeginSection(std::string_view name, std::uint32_t version)
{
    std::string saved_name(name);
    std::uint32_t saved_version = version;
    std::uint64_t size = 0;
    Value(saved_name);
    if (saved_name != name)
    {
        throw StateError("The state has \"" + saved_name + "\" where this version of NXEmu expects \"" + std::string(name) + "\"");
    }
    Bytes(&saved_version, sizeof(saved_version));
    if (saved_version > version)
    {
        throw StateError("A newer version of NXEmu made this state (" + std::string(name) + ")");
    }
    Bytes(&size, sizeof(size));
    if (!m_loading)
    {
        return {m_output.size(), 0, version};
    }
    if (size > m_end - m_position)
    {
        throw StateError("The state is damaged (" + std::string(name) + ")");
    }
    const std::size_t outer_end = m_end;
    m_end = m_position + static_cast<std::size_t>(size);
    return {m_position, outer_end, saved_version};
}

void StateArchive::EndSection(std::string_view name, const SectionScope & scope)
{
    if (!m_loading)
    {
        const std::uint64_t size = m_output.size() - scope.start;
        std::memcpy(m_output.data() + scope.start - sizeof(size), &size, sizeof(size));
        return;
    }
    if (m_position != m_end)
    {
        throw StateError("This version of NXEmu cannot read this part of the state: " + std::string(name));
    }
    m_end = scope.outer_end;
}

} // namespace Common
