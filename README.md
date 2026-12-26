# Snowboard Kids 2 rollback netplay

Rollback netplay for Battle mode of [Snowboard Kids 2: Recompiled](https://github.com/cdlewis/snowboardkids2-recomp): 2 to 4 players, one player per PC, Windows and Linux. Players connect directly, or through a small relay server with room codes, so nobody has to set up a router.

**You need your own Snowboard Kids 2 ROM (NTSC-U).** This repository and its releases contain no game data, no code generated from the ROM and no extracted assets.

The current version is in [VERSION](VERSION). It is a release candidate.

## Playing

Download the package for your system from the Releases page, unpack it and read the `README` inside. In short:

- Windows: start `SnowboardKids2Recompiled.exe`, Select ROM, then Netplay. The program is not signed, so Windows asks once ("More info", "Run anyway").
- Linux (glibc 2.38 or newer): run `./netplay.sh`.
- Choose **Through a server**. The address of a public relay server is filled in; **Check the server** says whether your PC reaches it. One player hosts and tells the others the room code.

Everybody in a lobby needs the same version and the same ROM.

### What other players can see

The games talk to each other directly where they can, as in most peer-to-peer games. Every player in a room can see the others' public IP addresses, and the relay server sees them too. Nothing is encrypted. Share room codes only with people you want to play with. The folder `netplay-runs` beside the game holds a log of each session with those addresses: do not post it in public.

## What is tested

- The test programs under `tree/tests` on Linux and on Windows (two of them do not compile on Windows; they are tests only).
- Scripted races between two and three copies of the game through the public relay server, and between a Windows and a Linux copy, each ending with equal game state on every copy.

Not tested yet: long sessions between players in different homes, and the Linux build on a real graphics card (the Linux tests ran on a software renderer).

## This repository

It is not a fork with history. The netplay work changes the game's top-level repository and three of its libraries, so the changed and new files are kept here as plain files that go on top of the upstream repositories.

| Path | Content |
| --- | --- |
| `tree/` | Every file of the top-level repository in its modified state, and under `tree/lib/` of the three modified libraries: `N64ModernRuntime`, `RecompFrontend`, `rt64`. |
| `BASES.md`, `bases.json` | Upstream URL and commit of the top-level repository and of all its submodules. |
| `setup.sh` | Clones upstream at those commits and copies `tree/` over it. |
| `snap/release-s4.sha256` | SHA-256 of every changed or new source file of this version. |
| `VERSION`, `release-version.cmake` | The version the game and its logs show. |
| `windows/`, `linux/` | What goes into the packages besides the built game: players' README, start script, default settings. |
| [BUILDING.md](BUILDING.md) | How to build the game and the packages. |
| [RELAY-SERVER.md](RELAY-SERVER.md) | How to run your own relay server. |

`tree/README.md` and `tree/ROLLBACK.md` describe the design, the diagnostics and the test programs.

## Credits

All of this sits on [Snowboard Kids 2: Recompiled](https://github.com/cdlewis/snowboardkids2-recomp) by Chris Lewis and its contributors, on [N64: Recompiled](https://github.com/N64Recomp/N64Recomp), N64ModernRuntime, RecompFrontend and [RT64](https://github.com/rt64/rt64). `BASES.md` names every upstream repository.

This project is not affiliated with or endorsed by the owners of Snowboard Kids.

## License

GNU General Public License, version 3: see [LICENSE](LICENSE). The vendored libraries keep their own license files under `tree/lib/`. The Windows package includes SDL2 under the zlib license.
