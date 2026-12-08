// SPDX-License-Identifier: GPL-2.0-or-later
#include "../fast_copy/fixture.h"
#include "nxemu-video/video_settings.h"
#include "yuzu_video_core/engines/maxwell_3d.h"
#include "yuzu_video_core/gpu_thread.h"
#include "yuzu_video_core/host1x/syncpoint_manager.h"
#include <cstdio>
#include <cstring>
#include <stdexcept>

IModuleSettings * g_settings{};
IModuleNotification * g_notify{};

namespace {

using Maxwell3D = Tegra::Engines::Maxwell3D;
using Regs = Maxwell3D::Regs;
using Operation = Regs::ReportSemaphore::Operation;
using Report = Regs::ReportSemaphore::Report;

constexpr u64 Base = 0x100000;
constexpr u64 Size = 0x10000;
constexpr GPUVAddr Semaphore = Base + 0x40;

unsigned checks{};

void Check(bool ok, const char * what)
{
    ++checks;
    if (!ok)
    {
        throw std::runtime_error(what);
    }
}

struct Rasterizer : TestRasterizer
{
    u32 queries{};
    u32 references{};
    void Query(GPUVAddr, VideoCommon::QueryType, VideoCommon::QueryPropertiesFlags, u32, u32) override
    {
        ++queries;
    }
    void SignalReference() override
    {
        ++references;
    }
};

struct Fixture
{
    TestMemory physical;
    Rasterizer rasterizer;
    Tegra::MaxwellDeviceMemoryManager device{physical};
    Tegra::MemoryManager gpu{device, 32, 1ULL << 32};
    VideoCommon::GPUThread::BackQueue queue;
    Tegra::Host1x::SyncpointManager syncpoints;
    Maxwell3D maxwell{gpu};
    Core::Asid asid{};

    explicit Fixture(bool fences_at_decode)
    {
        device.BindInterface(&rasterizer);
        asid = device.RegisterProcess(&physical);
        device.Map(Base, Base, Size, asid, true);
        gpu.BindRasterizer(&rasterizer);
        gpu.Map(Base, Base, Size);
        maxwell.BindRasterizer(&rasterizer);
        maxwell.SetBackQueue(&queue);
        if (fences_at_decode)
        {
            maxwell.SignalFencesAtDecode(syncpoints);
        }
    }

    void Write(Operation operation, Report report, bool short_query, u32 payload, GPUVAddr address = Semaphore)
    {
        Regs::ReportSemaphore semaphore{};
        semaphore.query.operation.Assign(operation);
        semaphore.query.report.Assign(report);
        semaphore.query.short_query.Assign(short_query ? 1 : 0);
        maxwell.CallMethod(MAXWELL3D_REG_INDEX(report_semaphore.address_high), static_cast<u32>(address >> 32), true);
        maxwell.CallMethod(MAXWELL3D_REG_INDEX(report_semaphore.address_low), static_cast<u32>(address), true);
        maxwell.CallMethod(MAXWELL3D_REG_INDEX(report_semaphore.payload), payload, true);
        maxwell.CallMethod(MAXWELL3D_REG_INDEX(report_semaphore.query), semaphore.query.raw, true);
    }

    u32 Word(GPUVAddr address = Semaphore) const
    {
        u32 value;
        std::memcpy(&value, physical.bytes.data() + address, sizeof(value));
        return value;
    }
};

void TestReleaseAtDecode()
{
    Fixture f{true};
    f.Write(Operation::Release, Report::Payload, true, 5);
    Check(f.Word() == 5, "decode writes a short payload release");
    f.maxwell.DrainStream();
    Check(f.rasterizer.queries == 0, "the GPU thread does not write the release again");
    Check(f.rasterizer.references == 1, "the GPU thread still submits the work before the fence");

    f.Write(Operation::Release, Report::Payload, true, 6);
    Check(f.Word() == 6, "decode writes the next release to the same address");

    f.Write(Operation::Release, Report::Payload, false, 7, Semaphore + 0x100);
    f.maxwell.DrainStream();
    Check(f.rasterizer.queries == 1 && f.rasterizer.references == 2,
          "a long report after a release written at decode reaches the query cache");
}

void TestOtherReportsOnGpuThread()
{
    Fixture f{true};
    f.Write(Operation::Release, Report::Payload, false, 7);
    f.Write(Operation::Release, Report::ZPassPixelCount64, true, 8, Semaphore + 0x100);
    f.Write(Operation::ReportOnly, Report::Payload, true, 9, Semaphore + 0x200);
    Check(f.Word() == 0 && f.Word(Semaphore + 0x100) == 0 && f.Word(Semaphore + 0x200) == 0,
          "decode leaves the other reports");
    f.maxwell.DrainStream();
    Check(f.rasterizer.queries == 3 && f.rasterizer.references == 0, "the GPU thread writes the other reports");
}

void TestReleaseAfterGpuThreadReport()
{
    Fixture f{true};
    f.Write(Operation::Release, Report::Payload, false, 1);
    f.Write(Operation::Release, Report::Payload, true, 2);
    Check(f.Word() == 0, "a release after a long report to its address waits for the GPU thread");
    f.maxwell.DrainStream();
    Check(f.rasterizer.queries == 2 && f.rasterizer.references == 0, "the GPU thread writes both in order");

    // The GPU and device addresses are the same here
    f.queue.KeepReleasesOnGpuThread(Semaphore + 0x108, Semaphore + 0x10C);
    f.Write(Operation::Release, Report::Payload, true, 3, Semaphore + 0x100);
    Check(f.Word(Semaphore + 0x100) == 0, "a release into a long report's bytes waits for the GPU thread");
    f.Write(Operation::Release, Report::Payload, true, 4, Semaphore + 0x110);
    Check(f.Word(Semaphore + 0x110) == 4, "a release next to them is written at decode");
}

void TestReleaseAfterQueuedWrite()
{
    Fixture f{true};
    f.maxwell.CallMethod(MAXWELL3D_REG_INDEX(const_buffer.size), 0x100, true);
    f.maxwell.CallMethod(MAXWELL3D_REG_INDEX(const_buffer.address_high), static_cast<u32>(Semaphore >> 32), true);
    f.maxwell.CallMethod(MAXWELL3D_REG_INDEX(const_buffer.address_low), static_cast<u32>(Semaphore), true);
    f.maxwell.CallMethod(MAXWELL3D_REG_INDEX(const_buffer.offset), 0, true);
    f.maxwell.CallMethod(MAXWELL3D_REG_INDEX(const_buffer.buffer), 0x77, true);
    f.Write(Operation::Release, Report::Payload, true, 21);
    Check(f.Word() == 0, "decode leaves a release behind a queued write to its address");
    f.maxwell.DrainStream();
    Check(f.Word() == 21, "the GPU thread writes the release after the queued write");
    Check(f.rasterizer.queries == 0 && f.rasterizer.references == 1,
          "the GPU thread writes the release itself and submits the work before it");

    f.Write(Operation::Release, Report::Payload, true, 22);
    Check(f.Word() == 22, "decode writes a release with nothing queued at its address");
}

void TestReleaseAfterInlineUpload()
{
    Fixture f{true};
    f.maxwell.CallMethod(MAXWELL3D_REG_INDEX(upload.line_length_in), 4, true);
    f.maxwell.CallMethod(MAXWELL3D_REG_INDEX(upload.line_count), 1, true);
    f.maxwell.CallMethod(MAXWELL3D_REG_INDEX(upload.dest.address_high), static_cast<u32>(Semaphore >> 32), true);
    f.maxwell.CallMethod(MAXWELL3D_REG_INDEX(upload.dest.address_low), static_cast<u32>(Semaphore), true);
    f.maxwell.CallMethod(MAXWELL3D_REG_INDEX(upload.dest.pitch), 4, true);
    f.maxwell.CallMethod(MAXWELL3D_REG_INDEX(launch_dma), static_cast<u32>(Regs::LaunchDMA::Layout::Pitch), true);
    f.maxwell.CallMethod(MAXWELL3D_REG_INDEX(inline_data), 0x55, true);
    f.Write(Operation::Release, Report::Payload, true, 31);
    Check(f.Word() == 0, "decode leaves a release behind an upload");
    f.maxwell.DrainStream();
    Check(f.Word() == 31 && f.rasterizer.queries == 0 && f.rasterizer.references == 1,
          "the GPU thread writes the release after the upload");

    f.Write(Operation::Release, Report::Payload, true, 32);
    Check(f.Word() == 32, "decode writes a release once the upload ran");
}

void TestAliasedRelease()
{
    Fixture f{true};
    f.device.Map(Base + Size, Base, Size, f.asid, true);
    f.Write(Operation::Release, Report::Payload, true, 41);
    Check(f.Word() == 0, "decode leaves a release to aliased memory");
    f.maxwell.DrainStream();
    Check(f.rasterizer.queries == 1, "the query cache writes a release to aliased memory");
}

void TestFencesWaitForGpuThread()
{
    Fixture f{false};
    f.Write(Operation::Release, Report::Payload, true, 11);
    Check(f.Word() == 0, "decode leaves the release when fences wait for the GPU thread");
    f.maxwell.DrainStream();
    Check(f.rasterizer.queries == 1 && f.rasterizer.references == 0, "the GPU thread writes the release");
}

void TestExactReadback()
{
    videoSettings.exact_gpu_readback = true;
    Fixture f{true};
    f.Write(Operation::Release, Report::Payload, true, 12);
    videoSettings.exact_gpu_readback = false;
    Check(f.Word() == 0, "decode leaves the release with exact readback");
    f.maxwell.DrainStream();
    Check(f.rasterizer.queries == 1, "the GPU thread writes the release with exact readback");
}

} // namespace

int main()
{
    try
    {
        TestReleaseAtDecode();
        TestOtherReportsOnGpuThread();
        TestReleaseAfterGpuThreadReport();
        TestReleaseAfterQueuedWrite();
        TestReleaseAfterInlineUpload();
        TestAliasedRelease();
        TestFencesWaitForGpuThread();
        TestExactReadback();
    }
    catch (const std::exception & e)
    {
        std::printf("FAILED: %s\n", e.what());
        return 1;
    }
    std::printf("release_at_decode: %u checks passed\n", checks);
    return 0;
}
