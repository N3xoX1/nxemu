// SPDX-FileCopyrightText: Copyright 2026 NXEmu Project
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// The cases of workload.inc, in the order of the table in the guest image
#define WORK_LIST(X) \
    X(Actors) X(Skeleton) X(Names) X(Draws) X(Script) X(Managed) X(Scene) X(Clips) X(Pool) X(Text) X(Tree) X(Particles)
