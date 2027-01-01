// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

namespace Common
{
class StateArchive;
}

namespace Tegra
{
class GPU;
class MemoryManagerRegistry;

// Saves or loads the state that the GPU has for the game: its mappings, its channels and its syncpoints.
// Saving also writes back to the memory of the game what only the caches held. Nothing of the caches is
// saved: after loading they fill again from that memory. The GPU has to be idle. Throws StateError.
void SerializeGpuState(GPU & gpu, MemoryManagerRegistry & address_spaces, Common::StateArchive & ar);

} // namespace Tegra
