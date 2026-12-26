SNOWBOARD KIDS 2 - NETPLAY, 2 TO 4 PLAYERS, ONE PLAYER PER PC
Battle mode over the internet with rollback. This is a release candidate: please report what goes wrong.
EVERYBODY in a lobby needs THIS version (the file VERSION names it), on Windows and on Linux.

WHAT YOU NEED
 - Your own Snowboard Kids 2 ROM (NTSC-U). No ROM is in this package. All players need the same ROM.
 - 64-bit Windows 10 or 11 and a graphics card with a current driver.

START
 1. Unpack the ZIP into a folder of its own (not inside Program Files).
 2. Start SnowboardKids2Recompiled.exe. Windows may ask first, because the program is not signed: "More info", then
    "Run anyway".
 3. The first time: choose "Select ROM" and pick YOUR ROM file. Then choose "Netplay".
 4. Set up your controller or keys under Controls first.

HOW TO PLAY TOGETHER
 A. THROUGH THE SERVER (the usual way: nobody has to set up a router)
   1. Everybody clicks "Through a server". The address of the server this package came with is already filled in.
      "Check the server" tells you whether your PC reaches it; it opens no game.
   2. One player clicks "Host a game". The screen shows a ROOM CODE like K7Q2-M9XD (there is a "Copy code" button).
      He tells the others the code.
   3. The others click "Join a game", type or paste (Ctrl+V) the code and click Connect. Small letters, blanks and the
      dash do not matter.
   4. When everybody is in the list, the host clicks Start (2 to 4 players).
   The list says for every pair of players whether they talk "directly" or "through the server". Both are fine; through
   the server is a little slower. Another server's address may be typed instead of the one filled in.

 B. DIRECTLY (one player can be reached by the others: same network, a VPN, or a forwarded port)
   1. One player clicks "Host a game" on the first Netplay screen. The screen shows the address to give to the others.
   2. Each other player clicks "Join a game", types or pastes that address and clicks Connect.
   3. When everybody is in the host's list, the host clicks Start.

 Everybody lands on the Battle character select screen, and each player sees only their own screen, full size.

DURING A RACE
 - Rider sounds are those of the player on your screen. Music and the course's sounds are the same for everybody.
 - When your finish is confirmed, tap Z to watch the next player who is still racing; release and press again for the
   next one.
 - Quit: Esc -> Quit -> Quit. If one player quits, the session ends for everybody.

WHAT THE OTHERS CAN SEE
 The games talk to each other directly where they can, as in most online games. So every player in your room can see
 your public internet address (IP), the lobby shows the addresses, and the server sees them too. Share room codes only
 with people you want to play with. Nothing is encrypted.

WHAT THE MESSAGES MEAN
 - "No relay server answered": the address is wrong, the server is off, or a firewall blocks UDP.
 - "The host's game is another version": one of you uses an older or newer package. Everybody needs this one.
 - "This game and the game of player N are not set up the same": most likely a different ROM.
 - "There is no room with that code on that server": the code is mistyped, the host left, or the game already started.
 - "The two games no longer agree (desync)": the game stops. Please send the logs of every player.
 - "Player N left the session": that player quit or lost the connection. Press Esc, then Quit.

LOGS
 Every session writes a folder netplay-runs\run-<date>-<time> beside the game. When something went wrong, zip the newest
 one and send it to whoever gave you this package. It contains the internet addresses of the players in that session
 and paths on your PC: do not post it in public.

LICENSE
 This program is free software under the GNU General Public License, version 3 (file LICENSE); SDL2 under the zlib
 license (file SDL2-COPYING.txt). The source code is available from whoever gave you this package. Snowboard Kids 2
 belongs to its owners; this package contains none of the game's data.
