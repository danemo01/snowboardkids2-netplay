SNOWBOARD KIDS 2 - NETPLAY ON LINUX, 2 TO 4 PLAYERS, ONE PLAYER PER PC
This is a release candidate (the file game/VERSION names it). Playing on a real Linux graphics card has NOT been tested by us: every Linux test so far ran on a
software renderer. If something does not work, the logs (last section) tell us why.
EVERYBODY needs THIS version, on Linux and on Windows. A game from the previous package cannot join: its screen says that
the host's game is "another version".

WHAT YOU NEED
 - Your own Snowboard Kids 2 ROM (NTSC-U). All players need the same version. No ROM is in this package.
 - A 64-bit (x86-64) Linux with glibc 2.38 or newer. Check with:   ldd --version
     Works:          Ubuntu 24.04, Linux Mint 22, Debian 13, Fedora 39, a current Arch / Manjaro / openSUSE Tumbleweed, or newer.
     Does NOT work:  Ubuntu 22.04, Linux Mint 21, Debian 12 and older (netplay.sh tells you so and stops).
 - A graphics card with a Vulkan driver, and these libraries: SDL2 (2.26 or newer), GTK 3, the Vulkan loader.
     Ubuntu / Mint / Debian:  sudo apt install libsdl2-2.0-0 libgtk-3-0 libvulkan1 mesa-vulkan-drivers
     Fedora:                  sudo dnf install SDL2 gtk3 vulkan-loader mesa-vulkan-drivers
     Arch / Manjaro:          sudo pacman -S sdl2 gtk3 vulkan-icd-loader   (plus the Vulkan driver of your card)
   With an NVIDIA card use NVIDIA's own driver instead of mesa-vulkan-drivers.

START
 Unpack the archive anywhere (spaces in the path are fine):   tar xzf sk2-netplay-<version>-linux.tar.gz
 Open a terminal in the folder sk2-netplay-linux and run:      ./netplay.sh
 It checks what is missing and says so.
 The FIRST time no ROM is stored yet, so the NORMAL start screen opens: choose "Select ROM" and pick YOUR ROM file, then
 choose "Netplay" on that screen. From then on ./netplay.sh goes straight to the Netplay screen.
 (You can also simply start the game, game/SnowboardKids2Recompiled from inside the game folder, and choose Netplay.)
 Set up your controller or keys under Controls first.

HOW TO PLAY TOGETHER - TWO WAYS
 A. DIRECTLY (one player can be reached by the others: same network, Tailscale or another VPN, or a forwarded port)
   1. One player (the host) clicks "Host a game". The screen shows the address to give to the others (a Tailscale address
      is listed first if you have one).
   2. Each other player clicks "Join a game", types or pastes (Ctrl+V) that address and clicks Connect.
   3. When everybody is in the host's list, the host clicks Start (2 to 4 players).
   Only the host needs to be reachable by everyone (UDP, the port the host screen shows).

 B. THROUGH THE SERVER (the usual way: nobody has to set up a router)
   1. Everybody clicks "Through a server". The address of the server this package came with is already filled in.
      "Check the server" tells you whether your PC reaches it; it opens no game. Another server's address may be typed.
   2. One player clicks "Host a game". The screen shows a ROOM CODE like K7Q2-M9XD (there is a "Copy code" button).
      He tells the others the code.
   3. The others click "Join a game", type or paste the code and click Connect. Small letters, blanks and the dash do not
      matter.
   4. When everybody is in the list, the host clicks Start.
   The list says for every pair of players whether they talk "directly" or "through the server". Both are fine; through the
   server is a little slower.
   If the game says that no relay server answered: the address is wrong, the server is off, or a firewall blocks UDP.

 In both ways everybody lands on the Battle character select screen, and each player sees only their own screen, full size.

WINDOWS AND LINUX TOGETHER
 A Windows and a Linux player can be in one lobby; nothing has to be set, on either system. The list marks the player whose
 game is another build ("Windows build" / "Linux build") and the screen says that mixed builds are less tested. A Windows
 game and a Linux game have played one scripted two-player race against each other on one PC and agreed at every check.
 If the games ever disagree, the game stops with a "desync" message: please send both players' logs then.

IF IT DOES NOT START - FIRST THINGS TO TRY
 1. Run   ./netplay.sh --check   and read what it says (too old a system, or a missing library with the install command).
 2. No window, or it closes at once: your Vulkan driver. Try   vulkaninfo --summary   (package vulkan-tools); it must list
    your graphics card. Install the driver for your card, then try again.
 3. Start it from a terminal and copy what it prints; send that with the logs.
 4. No sound: check that other programs play sound; the game uses the system's SDL2 audio.
 5. The ROM dialog does not open or the ROM is refused: tell us (no workaround is known yet).

WHAT THE MESSAGES MEAN
 - "no answer yet": the host has not opened the lobby, the address is wrong, or a firewall blocks the game.
 - "The host's game is another version": one of you uses an older or newer package. Everybody needs this one.
 - "This game and the game of player N are not set up the same": most likely a different ROM.
 - "There is no room with that code on that server": the code is mistyped, or the host left, or the game already started.
 - "The two games no longer agree (desync)": the game stops. Please send the logs of every player.
 - "Player N left the session": that player quit or lost the connection. Press Esc, then Quit.

DURING A RACE
 - Rider sounds are those of the player on your screen. Music and the course's sounds are the same for everybody.
 - When your finish is confirmed, tap Z to watch the next player who is still racing; release and press again for the next.

WHAT THE OTHERS CAN SEE
 The games talk to each other directly where they can, as in most online games. So every player in your room can see your
 public internet address (IP), the lobby shows the addresses, and the server sees them too. Share room codes only with
 people you want to play with. Nothing is encrypted.

HOW TO QUIT
 Esc -> Quit -> Quit. If one player quits, the session ends for everybody.

AFTER A SESSION - THE LOGS
 Every session writes a folder:   game/netplay-runs/run-<date>-<time>/   inside this folder. When something went wrong, pack
 the NEWEST one (tar or zip) and send it to whoever gave you this package, and tell us: your distribution and graphics
 card; did the game window open; did the ROM dialog work; did the session start on all PCs; picture and sound during the
 race; any message or freeze and about when. The folder contains the internet addresses of the players in that session and
 paths on your PC: do not post it in public.

LICENSE
 This program is free software under the GNU General Public License, version 3 (file game/LICENSE). The source code is
 available from whoever gave you this package. Snowboard Kids 2 belongs to its owners; this package contains none of the
 game's data.
