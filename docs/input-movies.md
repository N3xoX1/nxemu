# Recorded inputs

NXEmu can record what the player does in a game and play it back later, frame by frame. This is meant for
automated runs, such as the training of the [PGO profiles](../README.md), for comparing two builds on the same
scene, and for tool-assisted runs.

## Use

The **Emulation** menu, at the top of the window, has:

- **Record inputs**: records the running game from now on, without a restart. To begin at another place, load a
  [save state](save-states.md) first. **Stop the recording**, or the end of the game, finishes the file.
- **Restart and record inputs**: starts the game again and records it from its first frame.
- **Replay inputs**: the last ten recordings of the game, newest first. **Choose a file...** plays any other one. The
  game goes back to where the recording began, or restarts when it began with the game.

With the debug settings on, the context menu of a game in the list can also start it with a recording or a replay.

The recordings are in the folder `inputs/<title ID>` of the user data, named after the time they were made. A file
that is renamed stays in the list, with its new name. The status bar shows that a recording or a replay is running.
The player gets the controls back when a replay ends, with the same controllers as before it.

A recording made in a running game is two files: `<name>.nxmovie`, and the save state that it began with,
`<name>.nxstate`. Keep them together, with the same name. The state can take 1 GiB for a large game, and NXEmu never
removes it by itself. Such a recording has the limits of the save states: another version of the game, of its mods or of
NXEmu can refuse it. To replay it when the game does not run, NXEmu starts the game, then loads the state at its first
image.

From the command line:

```sh
nxemu --record-inputs run.nxmovie game.nx
nxemu --replay-inputs run.nxmovie game.nx
nxemu --replay-inputs run.nxmovie --stop-after-replay --exit-on-stop --exit-on-error game.nx
```

The last one is for scripts: NXEmu closes at the end of the replay with code 0, or with code 1 when the replay
could not start or stopped before its end.

A recording can be made at the speed of the console and replayed with the speed unlocked, or the other way round.

### Fixed clock

A game that follows the time instead of its frames does not play the same twice: the time at a given frame depends on
the speed of the emulator. With the setting `nxemu-os.system.input_movie_fixed_clock`, which is off by default, the
time that the game reads follows its frames in a new recording and in the replays of it:

```sh
nxemu --set nxemu-os.system.input_movie_fixed_clock=true --record-inputs run.nxmovie game.nx
```

The recording remembers the choice, so a replay needs no option. This does not make every game play the same: the
opponents of Mario Kart 8 still change from one replay to the next. See [the limits](#limits).

### Before a replay

A replay gives a game its inputs again, not the state it was in. These have to be as they were when the recording
began:

- the save data, the user profile and the game settings, also for a recording that begins with a save state, because the
  files that the game has saved are not in the state. `--user-dir` with a copy of a folder is the simple way;
- the version of the game, its mods and its cheats;
- docked or handheld mode.

NXEmu refuses the recording of another game, of another version of it or of the other console mode. It does not
check the rest. The seed of the random numbers comes from the recording. The clock of the console and the addresses that
the kernel gives to the game come from the recording too, or from its save state.

### Training PGO profiles with several games

`pgo_train.ps1` takes a recording and a user data folder, which it copies for each run. With a `training.csv` of
the columns `Game,Inputs,UserDir,Weight`:

```powershell
Import-Csv training.csv | ForEach-Object {
    ./src/script/pgo_train.ps1 -Game $_.Game -Inputs $_.Inputs -UserDir $_.UserDir -Weight $_.Weight -Seconds 3600
}
```

## How it works

The clock of a recording is the number of frames that the game has given to the display. It is not the time, so the
speed of the emulator does not matter. While a recording or a replay runs, the game sees one sample of the inputs
from the end of a frame to the end of the next one:

- the recording takes a sample when a frame ends, writes it, and shows it to the game;
- the replay shows the same sample to the game after the same frame.

So the game reads the same values in both. A press that is shorter than a frame is kept for the next sample. When a
game shows no frame for 100 ms, as on some loading screens, *idle steps* of 100 ms take the place of the frames.

`MovieInput` (`src/nxemu-os/hid_core/movie`) does this between the input module and the emulated controllers.
Services, applets and games need no change for it. `MovieSession` has the logic, and does not depend on the rest of
the emulator. The interface of NXEmu reads the input module directly, so its menus still work.

### The fixed clock

`MovieClock` gives the counter of the processor (`CNTPCT_EL0`, `svcGetSystemTick`), the clocks that derive from it
(the date too) and the counter of the GPU. It stands still during a frame. At the end of one it moves by the time
that the display shows it, 1/60 s times the swap interval.

It also moves with the idle steps, because a game can wait for a time before its next frame. The number of steps before
a frame depends on the host, so the recording writes it with the frame (`idle`). A replay waits at the time of the
recording if it needs more steps, and jumps to it if it needs fewer. After 2 seconds more than in the recording it
goes on, because the game may be waiting for it, and stands still later until the recording has caught up.

The timers of the kernel, the audio and the display keep to the host. The emulator runs as fast as before, and the
sound plays as before.

### Save states

A save state keeps the place in the recording or in the replay that it was made in (`Mark`, from
`MovieSession::OnStateSaved`):

- to load it during the same recording goes back there. What was recorded after it is replaced;
- to load it during a replay of the same recording goes on from there;
- to load any other state ends the recording, which keeps what it has, or the replay.

The mark has a checksum of the lines before it, so that a state of a part that was replaced since then counts as
another one.

**Record inputs** saves a state while the recording waits for it (`start state`), so both begin while the game is at
rest. The replay loads that state in the same way.

### Limits

- NXEmu runs the cores of the console in parallel, on the time of the host. A game does not always do the same work
  in the same frame, so a replay can drift: after a loading screen of another length, or in a game whose simulation
  follows the time instead of the frames. Short recordings that start near the scene of interest are the most
  reliable.
- The fixed clock removes one cause of this, the time. The order in which the threads of a game run still depends on
  the host. A game that measures short times gets zero, one that waits for less than a frame by reading the clock waits
  for the next frame. It does not work with native code execution on ARM (NCE), where the game reads the counter of the
  host itself.
- Not recorded: the mouse, amiibo, the infrared camera, and the answers in windows of NXEmu itself (software
  keyboard, controller choice, errors, Mii editor).
- Motion is sampled once per frame, although a console measures it more often.
- Touch reaches the game with the next update of the touch screen, a few milliseconds after the frame.
- A recording adds up to one frame of latency.
- A game that starts another program ends the recording or the replay.

## File format

A `.nxmovie` file is UTF-8 text, so that it can be edited, compared and merged. The header has one `key value` per
line and ends with an empty line:

```
nxmovie 1
id 5f0c3a9be1d24477
start boot
program 0100000000010000
version 65536
seed 2948120331
time 1798370000
docked yes
clock host

```

| Key | Value |
|---|---|
| `nxmovie` | Version of the format |
| `id` | Random number of the recording, hexadecimal. Save states use it to know the recording they were made in |
| `start` | `boot`: with the game. `state`: with a save state |
| `program`, `version` | Title ID (hexadecimal) and version of the game |
| `seed` | Seed of the random numbers |
| `time` | Clock of the console at the start, in seconds since 1970. Not used with `start state` |
| `docked` | `yes` or `no` |
| `clock` | `host`, or `fixed`: the time that the game reads follows its frames |

Unknown keys are ignored. Each line after the header has a position, a device and what changed for it:

```
0 p1 connected=yes
412 p1 buttons=A
415 p1 buttons=none left=0,32767
# Text after a # at the start of a line is a comment.
430.12 touch1 at=640,360
900 end
```

The position is a number of frames, with the number of idle steps after a dot when there are any. Positions never go
back. A value stays until another line changes it.

| Device | Values |
|---|---|
| `p1` to `p8`, `handheld`, `other` | `connected`, `type`, `buttons`, `left` and `right` (sticks, -32767 to 32767), `triggers`, `debug`, `ring`, `motion1`, `motion2` |
| `touch1` to `touch16` | `at` in pixels of the 1280x720 screen or `none`, `id` |
| `keyboard` | `keys` (HID usages), `modifiers` |
| `console` | `motion`, `idle` (idle steps before the last frame, with the fixed clock) |

Buttons are joined with `+`: `A`, `B`, `X`, `Y`, `L`, `R`, `ZL`, `ZR`, `Plus`, `Minus`, `Left`, `Up`, `Right`,
`Down`, `LStick`, `RStick`, `LeftSL`, `LeftSR`, `RightSL`, `RightSR`, `Home`, `Capture`; `LStickUp` and the like are
the directions that the console derives from a stick. Motion and ring values are the bits of the floats in
hexadecimal, so nothing is rounded.

`end` marks a recording that was finished. The file is written every second: after a crash it has no `end`, and plays
up to its last complete line.
