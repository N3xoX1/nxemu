# Save states

A save state keeps a running game in a file, and puts it back later in the same or in a new run of the
same game. This page says how it works and what to do when you change the emulator.

## The idea

A state does not copy the memory of the emulator. It holds:

- the memory of the game, page by page;
- the values that the emulated console has at that moment, written field by field;
- the list of the requests that gave the game its service objects. A load sends them again, so these
  objects are made by the same code as in a normal run.

What does not depend on the moment stays out: the compiled CPU code, the shaders, the pipelines, the
textures in the graphics card. That is why a load is fast, and why most changes of the emulator do not
touch save states at all.

## If you add a member to a class

Each class with a state has one function that both saves and loads:

```cpp
void Serialize(SaveState::Archive & ar)
{
    ar(m_volume, m_is_muted);
}
```

Add the member there. There is no second function to keep in step. If the member can be computed again
from the others, compute it after the call when `ar.IsLoading()`.

- `ar(a, b)` handles numbers, enums, strings, the standard containers, and classes with a `Serialize`.
- `ar.Object(pointer)` is for a kernel object, `ar.Handler(pointer)` for a service object. Each object
  is saved once, however many pointers there are to it.
- `ar.Shared(object)` is for a part that several services share.
- `ar.Own(event)` is for an event of a service that the game can hold a handle to.
- `ar.Refuse("reason")` says that the present situation cannot be saved. The user reads the reason.
- A struct with only values can opt in with `Common::IsStatePlain`.

## If you add a service

Give it a `Serialize`, even an empty one. Without it the game still runs, but saving is refused with
"The game uses a service that cannot be saved yet" and its name. A service is never skipped silently.

A command that returns an object must not start a job by itself, because a load sends it again.

A thread that waits in a request is saved as "send the request again". This includes the requests that a
service puts off until something happens (a buffer of the screen, a fence of the GPU). A service that
keeps something for such a request drops it in `ForgetRequest`.

## If you add a state to the GPU emulation

The registers of the engines are saved as they are (`VideoCapture::StateAccess`, shared with the GPU
captures). What the renderer keeps from them has to be set again there after a load: a game may set a
register once and never again. The uniform buffers are an example.

## Versions

`ar.Section("name", version, body)` starts a part with its own version. When its content changes, raise
the version and read the old layout if it is worth it:

```cpp
ar.Section("hid", 2, [&](std::uint32_t version) {
    ar(m_a);
    if (version >= 2)
    {
        ar(m_b);
    }
});
```

The parts without a version of their own (the content of the kernel objects, the services and the
process) share `StateFormat` in `state_manager.cpp`. **Raise it when you change what one of them saves.**
A state with another number is refused while the game still runs. If you forget it, the log says
"raise StateFormat" when a state holds more than the build reads.

A state that does not fit the running build is refused with a reason, before or while it is loaded.
States are for a short time: the normal saves of the game are the ones to keep.

## Saving

`SaveState::Manager::Save` in `src/nxemu-os/core/save_state`:

1. `QuietScope` brings the console to rest. The threads of the game stop at a point where all their
   registers are known, the services finish their requests, the GPU finishes its work, and the time
   stops. The requests that a service put off wait too: some end with the clock of the host, and an
   answer in the middle of a save would give a state that is half before and half after it. If this
   takes more than 3 seconds the save is refused, and the game goes on. This can be
   done at any moment, also on a loading screen.
2. The GPU caches write their results to the memory of the game.
3. The process, its objects, the services and the GPU state are written to small streams.
4. The pages of the game that are not empty are compressed on all the cores.
5. The game goes on, and the file is written. It gets its final name only when it is complete.

## Loading

`SaveState::Manager::Load`:

1. The header is checked: same game, same version, same mods that add code, as much memory, at the same addresses. Then the console
   comes to rest and the changes of the save data are read. Nothing is lost yet if this fails.
2. The threads, handles and devices of the running game end. The
   process stays, with its compiled code.
3. The time, the memory map, the service objects, the pages, then the content of all objects are loaded.
4. The threads start where they were.

If a load fails after step 2, the game cannot go on. The user can load another state, or restart it. No
state can be saved until then (`KProcess::IsWaitingForState`): it would hold no game.

## Recorded inputs

A state keeps the place in the inputs that are recorded or replayed ([input-movies.md](input-movies.md)), and a
recording can begin with a state.

## The save data of the game

The files that the game writes with its own save are not in a state: a load does not bring back an
older save, as on a console where only the memory would go back in time.

The console keeps the changes of a game to its save data apart until the game commits them. A state holds
those changes (`SaveStore::SerializeChanges`), so it can be taken between two of them: after a load the
game goes on and commits all of them. Files that the game had not changed keep the content of the last
commit. A load drops the changes that the running game has not committed. What the game committed after
the state was made stays: only the files, and the empty directories, that the state removed are removed.
When it made a file where the state has a directory, or the other way round, the newer one is kept.

A game that has files open in its temporary storage can only be loaded in the run that saved the state,
because this storage is emptied at each start.

## The file

`Common::StateFileWriter` and `StateFileReader` in `src/common/state_file.h`. A file is a list of named
streams, cut in blocks of 1 MiB that are compressed with zstd, with a checksum. The blocks are
independent, so all the cores read and decompress at the same time, straight into the memory of the
game.

A load gives up the running game, so the whole file is read and checked before that (`Verify`), while the
game still runs. On Windows nobody can change the file between the check and the load.

The fastest level of zstd is used on purpose. Most of the data is textures that are already compressed:
on a state of Super Mario Odyssey, level 12 makes the file only 8 % smaller than level 1 and takes much
longer. Storing the pages that are equal only once, with level 3, was measured too: 8 to 15 % smaller on
three states of Mario Kart 8, Zelda and Odyssey, so the layout stays simple.

## Phones and Macs

There the code of the game can run as it is on the processor (NCE), with a few instructions replaced by
patches. A state never depends on the patches:

- A thread is not held inside a patch, where its registers can hold addresses of the emulator.
  `StopPoint::Hold` lets it run a little more.
- The code of the game itself is never saved. A module that the game loads (NRO) is saved as the game made
  it: its native code is taken off, then made again when the save or the load ends (`NroInfo::Serialize`).
- The game reads the clock of the processor directly, and that clock cannot be moved. The patch adds
  `NativeExecutionParameters::clock_offset` to it, which a load changes.
- The addresses of the game are addresses of the emulator, and the game keeps them in its memory. So on
  Macs `NceDirectMap::Reserve` takes the same range in each run, away from what macOS places at random. If
  that range is in use, the game runs in another one and the states of other runs are refused.
- Macs have memory pages of 16 KiB, four times those of the console. The kernel then keeps the pages that
  must not share a host page in blocks of their own (`KPageTableBase::SerializeHostAlignedAliases`).

A state can only be loaded on a device with the same kind of code and the same size of pages. A phone
refuses a state made on a PC, and says why.

## What cannot be saved yet

The save is refused, with a reason, when the game:

- is connected to another machine, or in local play. A socket that is only open, as in many Unity games, is
  made again;
- keeps a window of the console open (keyboard, error, Mii editor). It is another program, and a state holds
  only the game. Some games keep the keyboard open and hidden all the time, such as Monster Hunter Rise;
- reads an amiibo, uses the infrared camera or an accessory plugged on a controller;
- makes its own CPU code while it runs.

A load also works while such a window is open: it is closed first (`WindowSystem::CloseLibraryApplets`).

Videos: where the decoder is in its commands is saved, but not the images that it keeps to build the next
ones, so a video can show wrong blocks until its next full image.

## Tests

- `tests/unit/state_archive` checks the archive and the file: every type, damaged and cut files.
