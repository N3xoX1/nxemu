# NxEmu

NxEmu is a free, open-source Nintendo Switch emulator for Windows, Linux and macOS, written in C++.

## Installation

The latest stable releases are available [here](https://www.nxemu.com/downloads.html).

## Building

```bash
git clone --recursive https://github.com/N3xoX1/nxemu.git
```

On Windows, install Visual Studio 2022 with Desktop development with C++ and the Vulkan SDK.
Open the repository's `nxemu.sln` to use the maintained Visual Studio projects, or run
`src\script\build.cmd Release`. These projects remain checked in and are maintained alongside CMake.

Alternatively, build the RmlUi frontend with CMake:

```powershell
./src/script/build_windows.ps1 Release
```

On Linux, use `sh src/script/build_linux.sh Release`.
On macOS with Xcode installed, use `sh src/script/build_macos.sh Release`.
For Android, use `sh src/script/build_android.sh Release` with JDK 17, Android SDK 36 and NDK 30.0.16248370.
Each script accepts a build directory after the configuration; the desktop scripts also accept extra CMake options.

### Profile guided optimization (Windows)

The released Windows builds optimize the CPU, video and OS modules with MSVC profile guided optimization (PGO).
To build the same way, with the published profiles (downloaded on first use):

```powershell
./src/script/build_windows.ps1 Release build/windows-x64-ninja -DNXEMU_PGO=USE
```

To train new profiles, build the instrumented modules, play each game long enough to reach real gameplay, then build with the result:

```powershell
./src/script/build_windows.ps1 Release build/windows-x64-ninja -DNXEMU_PGO=GENERATE
./src/script/pgo_train.ps1 -Game <game file> -Seconds 900
./src/script/build_windows.ps1 Release build/windows-x64-ninja -DNXEMU_PGO=USE -DNXEMU_PGO_DIR=build/windows-x64-ninja/pgo
```

Inputs that were recorded once can replace playing by hand, see [recorded inputs](docs/input-movies.md).

Linking GENERATE again resets the profiles, so keep a copy of trained ones.
To publish them, pack the `.pgd` files with `cmake -E tar cJf windows-x64.tar.xz nxemu-cpu.pgd nxemu-video.pgd nxemu-os.pgd`,
attach the archive to a new release of [nxemu_pgo](https://github.com/N3xoX1/nxemu_pgo), and update the URL and SHA256 in `src/cmake/modules/nxemu_pgo.cmake`.

To generate a separate Visual Studio 2022 solution manually, run:

```powershell
cmake --preset windows-x64
```

Open `build/windows-x64/nxemu.sln`, or build it with `cmake --build --preset windows-x64-release`.
Run the configure command again to regenerate this solution after changing CMake files.
The generated projects stay in the build directory; they do not replace the checked-in solution.
Changes to sources, dependencies or build options must be reflected in both maintained build systems.

### Code formatting

Building a module that has been formatted checks the files changed since they last passed against `src/.clang-format`, and fails if one does not match.
The Visual Studio solution uses the clang-format that ships with Visual Studio, and skips the check if it is older than version 19.
CMake downloads version 19.1.5 on first use.
Turn the check off with the MSBuild property `CheckFormat=false` or the CMake option `-DNXEMU_CHECK_FORMAT=OFF`.
Pull requests check every file in these modules.

To add a module, format it, then add it to `FORMATTED_MODULES` in `.github/workflows/format.yml`, import `property_sheets/clang_format.targets`
in its `.vcxproj`, and call `nxemu_check_format` in its `CMakeLists.txt`.

GitHub Actions builds Windows x64, Linux x64 and arm64, macOS arm64 and Android arm64 on pull requests and pushes to master.
Desktop jobs run the frontend-settings compatibility test; Android runs its Gradle unit tests and checks native libraries in the APK.
The jobs publish desktop archives or an APK and cache compiler outputs (sccache on Windows, ccache elsewhere).
The macOS job also caches the pinned MoltenVK runtime; Linux, macOS and Android retain supported ThinLTO caches.
Each Linux job packages the same Release build as both a tarball and an AppImage, then checks
the AppImage's resources, modules and shared-library dependencies without recompiling.

To build an AppImage locally, run `bash src/script/build-appimage.sh`.
To package an existing Release build, run `bash src/script/build-appimage.sh --skip-build`.
The output is `build/appimage/NxEmu-<arch>.AppImage`.

To run the desktop settings test locally, configure with `-DNXEMU_BUILD_UI_SETTINGS_TESTS=ON`,
build `nxemu_ui_settings_tests`, then run `ctest --test-dir <build-directory> -C Release --output-on-failure`.

## Contributing

Contributions are welcome via pull requests.

## Links

- [Website](https://www.nxemu.com)
- [About](https://www.nxemu.com/about.html)
- [Discord](https://discord.gg/hEa4hNyFWU)

## License

NxEmu is licensed under the [GNU General Public License v3.0](./license.txt).
