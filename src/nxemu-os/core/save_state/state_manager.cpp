// SPDX-FileCopyrightText: Copyright 2026 NXEmu contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/save_state/state_manager.h"

#include <chrono>
#include <span>
#include <thread>
#include <vector>

#include "common/random_seed.h"
#include "common/scope_exit.h"
#include "common/state_block.h"
#include "common/state_file.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hardware_properties.h"
#include "core/hle/kernel/k_auto_object_container.h"
#include "core/hle/kernel/k_hardware_timer.h"
#include "core/hle/kernel/k_memory_manager.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_resource_limit.h"
#include "core/hle/kernel/k_scheduler.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/am/applet_manager.h"
#include "core/hle/service/am/window_system.h"
#include "core/hle/service/nvdrv/nvdrv.h"
#include "core/hle/service/nvdrv/nvdrv_interface.h"
#include "core/hle/service/sm/sm.h"
#include "core/save_state/archive.h"
#include "core/save_state/memory_image.h"
#include "core/save_state/object_graph.h"
#include "core/save_state/quiet_scope.h"
#include "hid_core/hid_core.h"
#include "hid_core/movie/movie_input.h"
#include "module_common/log.h"
#include <nxemu-module-spec/system_loader.h>

namespace SaveState
{

namespace
{
// Raise it when anything in a state changes, so that the states of other builds are refused while the game
// still runs. The parts that have a version of their own (Archive::Section) can do without.
constexpr std::uint32_t StateFormat = 5;

// The streams of the file, next to the pages of the memory (see MemoryImage)
constexpr const char * HeaderStream = "header";
constexpr const char * KernelStream = "kernel";
constexpr const char * MemoryMapStream = "memory map";
constexpr const char * PagesStream = "used pages";
constexpr const char * ObjectsStream = "objects";
constexpr const char * ProcessStream = "process";
constexpr const char * SaveDataStream = "save data";
} // namespace

Manager::Manager(Core::System & system) :
    m_system(system)
{
}

void Manager::SerializeHeader(Common::StateArchive & ar)
{
    ar.Section("game", StateFormat, [&](std::uint32_t format) {
        if (format != StateFormat)
        {
            throw Common::StateError("An older version of NXEmu made this state");
        }
        ar.Expect(m_system.GetApplicationProcessProgramID(), "it is a state of another game");
        const Core::System::CurrentBuildProcessID & build = m_system.GetApplicationProcessBuildID();
        ar.Expect(std::vector<std::uint8_t>(build.begin(), build.end()), "the version of the game changed");
        // This code is in the memory of the game, but the branches to it are in its modules, which a state leaves out.
        ar.Expect(m_system.GetSystemloader().AddedCodeHash(), "the mods changed, or a setting that patches the game");
        // A phone or a Mac can run the code of the game with patches, and have larger memory pages.
        ar.Expect(m_system.ApplicationProcess()->GetCodeSize(), "it is a state of another kind of device, or the mods changed");
        ar.Expect(Kernel::KMemoryManager::GuestPagesPerHostPage(), "it is a state of another kind of device");
        ar.Expect(static_cast<std::uint64_t>(m_system.Kernel().MemoryManager().GetSize(m_system.ApplicationProcess()->GetMemoryPool())), "the console had another amount of memory");
        // Threads keep the cores they ran on.
        ar.Expect(Hardware::EmulatedCoreCount(), "the console had another number of cores");
        // Games keep the number of their process.
        ar.Expect(m_system.ApplicationProcess()->GetProcessId(), "number of the process");
        m_system.ApplicationProcess()->ExpectLayout(ar);
        const Core::HID::Movie::MovieSession & session = m_system.HIDCore().MovieInput().Session();
        Core::HID::Movie::StateMovie movie;
        if (ar.IsSaving())
        {
            movie = session.MovieOfState();
        }
        ar(movie.movie, movie.is_start);
        if (ar.IsLoading() && !session.AcceptsState(movie))
        {
            throw Common::StateError("The save state is not the one of the recording");
        }
    });
}

void Manager::SerializeTime(Common::StateArchive & ar)
{
    ar.Section("time", 1, [&](std::uint32_t) {
        Core::Timing::CoreTiming & timing = m_system.CoreTiming();
        const std::int64_t now = timing.GetGlobalTimeNs().count();
        std::int64_t time = now;
        std::int64_t game_time_offset = timing.GameTimeOffset().count();
        ar(time, game_time_offset);
        if (ar.IsLoading())
        {
            timing.SetTime(std::chrono::nanoseconds{time});
            timing.SetGameTimeOffset(std::chrono::nanoseconds{game_time_offset});
            Kernel::KernelCore & kernel = m_system.Kernel();
            kernel.HardwareTimer().ShiftTime(time - now);
            // Each service thread has the time when it can take its next request. When the time goes back,
            // the service would answer nothing until then.
            Kernel::KScopedSchedulerLock lock{kernel};
            kernel.ObjectListContainer().Visit([](Kernel::KAutoObjectWithList & object) {
                if (Kernel::KThread * const thread = object.DynamicCast<Kernel::KThread *>())
                {
                    thread->hle_available_time = 0;
                }
            });
        }
    });
}

void Manager::SerializeKernel(Common::StateArchive & ar)
{
    ar.Section("kernel", 1, [&](std::uint32_t) {
        m_system.Kernel().SerializeNumbers(ar);
        m_system.ApplicationProcess()->GetResourceLimit()->Serialize(ar);
    });
}

// The place in the inputs that are recorded or replayed. They can also begin here.
void Manager::SerializeInputMovie(Common::StateArchive & ar)
{
    ar.Section("input movie", 1, [&](std::uint32_t) {
        Core::HID::Movie::MovieSession & session = m_system.HIDCore().MovieInput().Session();
        Core::HID::Movie::Mark mark;
        if (ar.IsSaving())
        {
            mark = session.OnStateSaved(m_system.CoreTiming().GetGameTimeNs());
        }
        std::int64_t now = mark.clock.now.count();
        std::int64_t last_frame = mark.clock.last_frame.count();
        std::int64_t frame_start = mark.clock.frame_start.count();
        ar(mark.movie, mark.position.frame, mark.position.idle, mark.checksum, now, last_frame, frame_start);
        if (ar.IsLoading())
        {
            mark.clock = {std::chrono::nanoseconds{now}, std::chrono::nanoseconds{last_frame}, std::chrono::nanoseconds{frame_start}};
            session.OnStateLoaded(mark);
        }
        if (mark.movie != 0 && mark.position == Core::HID::Movie::Position{})
        {
            // From the first frame on, a replay has the random numbers of its recording.
            Common::RandomEngines::Instance().Seed(session.RandomSeed());
        }
    });
}

// What the game changed in its own save and has not committed yet. The rest of it is not in a state.
void Manager::SerializeSaveData(Common::StateArchive & ar)
{
    IFileSystemController & files = m_system.GetSystemloader().FileSystemController();
    Common::SerializeStateBlock(
        ar, [&](auto... arguments) { return files.SaveUncommittedSaveData(arguments...); },
        [&](auto... arguments) { return files.LoadUncommittedSaveData(arguments...); });
}

void Manager::Save(const std::filesystem::path & path)
{
    m_system.RegisterHostThread();
    // Such a state would hold no game, and take the place of a good one.
    if (m_system.ApplicationProcess()->IsWaitingForState())
    {
        throw Common::StateError("The last load failed, so no game is running. Load another state, or restart the game.");
    }

    using Clock = std::chrono::steady_clock;
    const auto milliseconds = [](Clock::duration time) { return std::chrono::duration_cast<std::chrono::milliseconds>(time).count(); };
    Common::StateFileWriter file;
    const Clock::time_point start = Clock::now();
    Clock::time_point stopped;
    {
        QuietScope quiet{m_system};
        stopped = Clock::now();
        Kernel::KProcess & process = *m_system.ApplicationProcess();
        ObjectGraph graph{m_system, process};

        Common::StateArchive header;
        SerializeHeader(header);
        file.Add(HeaderStream, header.TakeData());

        // The process says what it uses, then the graph saves that. When loading, the order is the reverse.
        Archive process_state{graph};
        process.Serialize(process_state);
        Common::StateArchive objects;
        graph.Save(objects);
        Archive memory{graph};
        process.SerializeMemory(memory);
        Common::StateArchive kernel;
        SerializeTime(kernel);
        SerializeKernel(kernel);
        Common::StateArchive save_data;
        SerializeSaveData(save_data);
        SerializeInputMovie(kernel);

        // The GPU has written its results to the memory of the game by now, so the pages go last.
        Common::StateArchive pages;
        MemoryImage{m_system}.Save(pages, file);

        file.Add(KernelStream, kernel.TakeData());
        file.Add(MemoryMapStream, memory.TakeData());
        file.Add(PagesStream, pages.TakeData());
        file.Add(ObjectsStream, objects.TakeData());
        file.Add(ProcessStream, process_state.TakeData());
        file.Add(SaveDataStream, save_data.TakeData());
    }
    const Clock::time_point resumed = Clock::now();
    // The game goes on while the file is written.
    file.Write(path);
    LOG_INFO(Core, "State saved: {} ms to come to rest, {} ms to save, {} ms to write the file", milliseconds(stopped - start), milliseconds(resumed - stopped), milliseconds(Clock::now() - resumed));
}

void Manager::Load(const std::filesystem::path & path)
{
    m_system.RegisterHostThread();

    const Common::StateFileReader file{path};
    const std::vector<std::uint8_t> header = file.Read(HeaderStream);
    Common::StateArchive header_archive{std::span{header}};
    SerializeHeader(header_archive);
    // While the game still runs: after Reset there is no way back to it.
    file.Verify();

    QuietScope quiet{m_system};
    SCOPE_EXIT
    {
        m_system.GetSystemloader().FileSystemController().ForgetUncommittedSaveData();
    };
    // The game gets its changes back when it opens its save again, which MakeHandlers does.
    const std::vector<std::uint8_t> save_data = file.Read(SaveDataStream);
    Common::StateArchive changes{std::span{save_data}};
    SerializeSaveData(changes);
    try
    {
        Reset(quiet);
        Restore(quiet, file);
    }
    catch (const std::exception & error)
    {
        // Nothing is left of the game that ran, but a load that works brings one back.
        throw Common::StateError(std::string(error.what()) + ". Load another state, or restart the game.");
    }
}

void Manager::Reset(QuietScope & quiet)
{
    // Such a window is another program, or a dialog of the interface. The state has none.
    Service::AM::WindowSystem & windows = m_system.GetAppletManager().GetWindowSystem();
    const std::chrono::steady_clock::time_point end = std::chrono::steady_clock::now() + std::chrono::seconds{3};
    while (!windows.CloseLibraryApplets())
    {
        if (std::chrono::steady_clock::now() > end)
        {
            throw Common::StateError("A window of the console does not close");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    m_system.ApplicationProcess()->ResetToLoad();
    quiet.Settle();
    // The devices outlive the objects that the game had. They give back its memory, so they go before it.
    m_system.ServiceManager().GetService<Service::Nvidia::NVDRV>("nvdrv:s", true)->GetModule()->ResetToLoad();
}

void Manager::Restore(QuietScope & quiet, const Common::StateFileReader & file)
{
    Kernel::KProcess & process = *m_system.ApplicationProcess();
    ObjectGraph graph{m_system, process};

    // Services start timers while they load, so the time goes first.
    const std::vector<std::uint8_t> kernel_data = file.Read(KernelStream);
    Common::StateArchive kernel{std::span{kernel_data}};
    SerializeTime(kernel);

    const std::vector<std::uint8_t> memory_data = file.Read(MemoryMapStream);
    Archive memory{graph, memory_data};
    process.SerializeMemory(memory);
    const std::vector<std::uint8_t> objects_data = file.Read(ObjectsStream);
    Common::StateArchive objects{std::span{objects_data}};
    graph.MakeHandlers(objects);
    const std::vector<std::uint8_t> pages_data = file.Read(PagesStream);
    Common::StateArchive pages{std::span{pages_data}};
    MemoryImage{m_system}.Load(pages, file);

    graph.LoadHandlers();
    const std::vector<std::uint8_t> process_data = file.Read(ProcessStream);
    Archive process_state{graph, process_data};
    process.Serialize(process_state);
    if (!process_state.IsAtEnd())
    {
        LOG_ERROR(Core, "The state has more about the process than this build reads: raise StateFormat");
    }
    graph.LoadObjects();
    SerializeKernel(kernel);
    SerializeInputMovie(kernel);

    process.StartLoadedThreads();
    quiet.Settle();
    process.FinishLoadingThreads();
}

} // namespace SaveState
