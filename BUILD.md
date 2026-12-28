# Building melonDS

* [Linux](#linux)
* [Windows](#windows)
* [macOS](#macos)

## Linux
1. Install dependencies:
   * Ubuntu:
     * All versions: `sudo apt install cmake extra-cmake-modules libcurl4-gnutls-dev libpcap0.8-dev libsdl2-dev libarchive-dev libenet-dev libzstd-dev libfaad-dev`
     * 24.04: `sudo apt install qt6-{base,base-private,multimedia,svg}-dev`
     * 22.04: `sudo apt install qtbase6-dev qtbase6-private-dev qtmultimedia6-dev libqt6svg6-dev`
     * Older versions: `sudo apt install qtbase5-dev qtbase5-private-dev qtmultimedia5-dev libqt5svg5-dev`  
       Also add `-DUSE_QT6=OFF` to the first CMake command below.
   * Fedora: `sudo dnf install gcc-c++ cmake extra-cmake-modules SDL2-devel libarchive-devel enet-devel libzstd-devel faad2-devel qt6-{qtbase,qtbase-private,qtmultimedia,qtsvg}-devel wayland-devel`
   * Arch Linux: `sudo pacman -S base-devel cmake extra-cmake-modules git libpcap sdl2 qt6-{base,multimedia,svg} libarchive enet zstd faad2`
2. Download the melonDS repository and prepare:
   ```bash
   git clone https://github.com/melonDS-emu/melonDS
   cd melonDS
   ```
3. Compile:
   ```bash
   cmake -B build
   cmake --build build -j$(nproc --all)
   ```

### Experimental Vulkan display on Linux

Vulkan is off by default. In addition to the Linux build dependencies above,
use CMake 3.16 or newer, Vulkan headers 1.3.241 or newer, and a shader
compiler targeting `vulkan1.3`. The Linux frontend needs X11 and EGL
development libraries. Vulkan surface creation also uses the Qt GUI private
headers included in the Ubuntu dependencies above. On Ubuntu 24.04, install
these packages to build with Vulkan and the default Wayland support.

```bash
sudo apt install libx11-dev libegl-dev libwayland-dev libvulkan-dev glslang-tools
cmake -S . -B build-vulkan -DENABLE_VULKAN=ON
cmake --build build-vulkan --parallel
```

Add `-DENABLE_OGLRENDERER=OFF` to disable OpenGL 3D rendering while keeping
the OpenGL display backend and Vulkan support available.

`glslang-tools` provides `glslangValidator`. The `glslc` package is an
alternative. To use a Vulkan SDK, set `VULKAN_SDK` before configuring CMake.

At runtime melonDS opens `libvulkan.so.1` (`libvulkan1` on Ubuntu). Use a
Vulkan 1.3 driver for your GPU and desktop session. On Ubuntu with a
Mesa-supported GPU, install `mesa-vulkan-drivers`. If Vulkan cannot start,
melonDS falls back to native display.

- For X11 or XWayland, run `QT_QPA_PLATFORM=xcb ./build-vulkan/melonDS`.
- For native Wayland, keep `-DENABLE_WAYLAND=ON` (the default). This build
  needs the Wayland client development library. At runtime, install the Qt
  Wayland platform plugin (`qt6-wayland` on Ubuntu, or `qtwayland5` for a Qt 5
  build). From a Wayland session, run
  `QT_QPA_PLATFORM=wayland ./build-vulkan/melonDS`. For an X11-only build,
  configure with `-DENABLE_WAYLAND=OFF`.

In **Config → Video settings**, choose **Software** as the renderer and
**Vulkan (experimental)** as the display backend. Enable additional Vulkan
experiments individually in the same dialog.
[Vulkan setup and tests](VULKAN_RENDERER_PLAN.md#try-the-vulkan-backend)

To build and run the optional `vulkan-2d-test` target, add
`-DENABLE_VULKAN_2D_TESTS=ON` to the configure command and follow the
[offscreen test instructions](tools/vulkan-2d-test/README.md#linux).

## Windows
1. Install [MSYS2](https://www.msys2.org/)
2. Open the MSYS2 terminal from the Start menu:
   * For x64 systems (most common), use **MSYS2 UCRT64**
   * For ARM64 systems, use **MSYS2 CLANGARM64**
3. Update the packages using `pacman -Syu` and reopen the same terminal if it asks you to
4. Install git and clone the repository
   ```bash
   pacman -S git
   git clone https://github.com/melonDS-emu/melonDS
   cd melonDS
   ```
5. Install dependencies:  
   Replace `<prefix>` below with `mingw-w64-ucrt-x86_64` on x64 systems, or `mingw-w64-clang-aarch64` on ARM64 systems.
   ```bash
   pacman -S <prefix>-{toolchain,cmake,SDL2,libarchive,enet,zstd,faad2}
   ```
6. Install Qt and configure the build directory
   * Dynamic builds (with DLLs)
     1. Install Qt: `pacman -S <prefix>-{qt6-base,qt6-svg,qt6-multimedia,qt6-svg,qt6-tools}`
     2. Set up the build directory with `cmake -B build`
   * Static builds (without DLLs, standalone executable)
     1. Install Qt: `pacman -S <prefix>-qt5-static`  
        (Note: As of writing, the `qt6-static` package does not work.)
     2. Set up the build directory with `cmake -B build -DBUILD_STATIC=ON -DUSE_QT6=OFF -DCMAKE_PREFIX_PATH=$MSYSTEM_PREFIX/qt5-static`
7. Compile: `cmake --build build`

If everything went well, melonDS should now be in the `build` folder. For dynamic builds, you may need to run melonDS from the MSYS2 terminal in order for it to find the required DLLs.

### Experimental Vulkan display

On Windows, the Vulkan build option defaults to off. In an MSYS2 terminal
with the dynamic-build dependencies above, install Vulkan headers and the
shader compiler, then configure and build:

```bash
pacman -S "${MINGW_PACKAGE_PREFIX}-vulkan-headers" "${MINGW_PACKAGE_PREFIX}-shaderc"
cmake -B build-vulkan -DENABLE_VULKAN=ON
cmake --build build-vulkan
```

The Vulkan SDK is also supported. Set `VULKAN_SDK` before running CMake so it
can find Vulkan headers 1.3.241 or newer and `glslc`, `glslangValidator` or
`glslang`. A Vulkan 1.3 device is required at runtime. In **Config → Video
settings**, select **Software** and **Vulkan (experimental)**. Enable additional experiments
individually in the same dialog. Vulkan compute 3D requires Vulkan 2D and
defaults to native resolution. For optional 2× 3D supersampling, set
`MELONDS_VULKAN_3D_SCALE=2` before launch. Use the default 1× scale when
checking exact guest capture data. [Vulkan setup and tests](VULKAN_RENDERER_PLAN.md#try-the-vulkan-backend)

The optional offscreen renderer test also needs the Vulkan import library.
Configure with `-DENABLE_VULKAN=ON -DENABLE_VULKAN_2D_TESTS=ON` and build
`vulkan-2d-test` explicitly. [Verification scope](VULKAN_RENDERER_PLAN.md#high-resolution-renderer-verification)

## macOS
1. Install the [Homebrew Package Manager](https://brew.sh)
2. Install dependencies: `brew install git pkg-config cmake sdl2 qt@6 libarchive enet zstd faad2`
3. Download the melonDS repository and prepare:
   ```zsh
   git clone https://github.com/melonDS-emu/melonDS
   cd melonDS
   ```
4. Compile:
   ```zsh
   cmake -B build -DCMAKE_PREFIX_PATH="$(brew --prefix qt@6);$(brew --prefix libarchive)"
   cmake --build build -j$(sysctl -n hw.logicalcpu)
   ```
If everything went well, melonDS.app should now be in the `build` directory.

### Self-contained app bundle
If you want an app bundle that can be distributed to other computers without needing to install dependencies through Homebrew, you can additionally run `
../tools/mac-libs.rb .` after the build is completed, or add `-DMACOS_BUNDLE_LIBS=ON` to the first CMake command.

## Nix (macOS/Linux)

melonDS provides a Nix flake with support for both macOS and Linux. The [Nix package manager](https://nixos.org) needs to be installed to use it.

* To run melonDS, just type `nix run github:melonDS-emu/melonDS`.
* To get a shell for development, clone the melonDS repository and type `nix develop` in its directory.
