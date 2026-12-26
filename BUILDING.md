# Building

These are the steps the released packages were built with: Ubuntu 24.04 with clang 18 and CMake 3.28 for Linux, Visual Studio 2022 with clang-cl for Windows. `<repo>` is this repository, `<src>` the source tree `setup.sh` makes. Use absolute paths where a command takes one.

You need your own Snowboard Kids 2 ROM (NTSC-U), SHA-256 `8af426d05af66033ab6ba8e643aaf3ea4eee329a642440600821f6faf6618ebd`.

## 1. Source tree

```bash
<repo>/setup.sh <src>
```

It clones the upstream repository at the commit `BASES.md` names, fetches all submodules, copies `tree/` over the clone and checks the result against `snap/release-s4.sha256`.

## 2. Linux

```bash
sudo apt-get install cmake ninja-build make python3 python3-yaml libsdl2-dev libgtk-3-dev lld llvm clang
```

Build the recompiler, copy it into the source tree (the game's build runs `./N64Recomp` there once more) and generate the game's C code from your ROM. Generate it anew for this version: output of an earlier version does not fit.

```bash
cd <src>
cmake -S lib/N64ModernRuntime/N64Recomp -B ../recomp-build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
ninja -C ../recomp-build N64Recomp RSPRecomp
cp ../recomp-build/N64Recomp ../recomp-build/RSPRecomp .
cp <your ROM> snowboardkids2.z64
./N64Recomp us.toml
./RSPRecomp aspMain.us.toml
```

Build the game. The relay server `sk2-relay-server` and the test programs are built with it.

```bash
cmake -S . -B ../build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
  -DCMAKE_SKIP_RPATH=ON -DSK2_BUILD_DIAGNOSTIC_TESTS=ON \
  -DCMAKE_PROJECT_SnowboardKids2Recompiled_INCLUDE:FILEPATH=<repo>/release-version.cmake
ninja -C ../build
```

The game is `../build/SnowboardKids2Recompiled`. It needs the `assets` folder of the build directory beside it.

### Linux package

```
sk2-netplay-linux/
  netplay.sh, README-NET-LINUX.txt      from <repo>/linux/sk2-netplay-linux/
  game/
    SnowboardKids2Recompiled, assets/, recompcontrollerdb.txt   from the build directory
    LICENSE                                                     from <src>
    VERSION                                                     from <repo>
    mods.json, portable.txt, netplay-defaults.json              from <repo>/windows/player-defaults/
```

## 3. Windows

Install Visual Studio 2022 with "Desktop development with C++", "C++ Clang Compiler for Windows" and "C++ CMake tools for Windows". Download `SDL2-devel-2.30.3-VC.zip` from the SDL releases and keep it outside the source tree.

Windows has no GNU make and no MIPS linker for the game patches, so the Windows build takes three generated things from a Linux build of the same source: copy `RecompiledFuncs/`, `RecompiledPatches/`, `patches/patches.bin` and `rsp/aspMain.cpp` from the Linux `<src>` into the Windows one after step 2.

In a "x64 Native Tools" prompt, with a build directory that does not exist yet:

```bat
cmake -G Ninja -S <src> -B <build> -DCMAKE_BUILD_TYPE=RelWithDebInfo ^
  -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl ^
  -DSK2_USE_PREBUILT_PATCHES=ON -DSK2_BUILD_DIAGNOSTIC_TESTS=ON ^
  -DCMAKE_CXX_FLAGS="-Xclang -fexceptions -Xclang -fcxx-exceptions" ^
  -DSK2_SDL_ARCHIVE:FILEPATH=<SDL2-devel-2.30.3-VC.zip> -C <repo>/windows/s4-release.cmake
cmake --build <build> --target SnowboardKids2Recompiled
```

`-DSK2_SDL_ARCHIVE` must come before `-C`. `s4-release.cmake` checks the source files, the shader compiler and the SDL archive against known hashes and sets the version.

The relay server for Windows:

```bat
cmake -G Ninja -S <src>\tests\net -B <build-net> -DCMAKE_BUILD_TYPE=Release ^
  -DCMAKE_CXX_COMPILER=clang-cl -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded
ninja -C <build-net> sk2-relay-server
```

### Windows package

One flat folder, zipped: from the build directory `SnowboardKids2Recompiled.exe`, `SDL2.dll`, `dxcompiler.dll`, `dxil.dll`, `assets/`, `recompcontrollerdb.txt`; `LICENSE` from `<src>`; `VERSION` from `<repo>`; `SDL2-COPYING.txt` (SDL's `COPYING.txt` from the SDL archive); and `README.txt`, `mods.json`, `portable.txt`, `netplay-defaults.json` from `<repo>/windows/player-defaults/`. No `.pdb`, no logs, no ROM.

`snap/windows-s4-runtime.sha256` lists the files other than the game program. Check a finished ZIP without unpacking it:

```bash
python windows/review-player.py <package.zip> --exe-sha256 <SHA-256 of your SnowboardKids2Recompiled.exe>
```

## 4. The relay server address in a package

`windows/player-defaults/netplay-defaults.json` names the relay server the "Through a server" screen offers. Set `server_address` to a name or `a.b.c.d` (add `:port` only when it is not 7480; no `https://`) before packaging. Empty: players type an address.

## 5. Tests

`-DSK2_BUILD_DIAGNOSTIC_TESTS=ON` builds the `sk2-*-test` programs into the build directory. Run without arguments, each exits 0 when it passes, except `sk2-hidden-frames-test`, which takes arguments. `tree/README.md` describes them.
