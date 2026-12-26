SNOWBOARD KIDS 2 - RELAY SERVER (Linux)
Only needed if nobody in your group can host a game directly (nobody has a Tailscale/VPN address and the routers block
direct connections). One person runs this small program, at home or on a rented server; the games then meet through it
("Through a server" in the game's Netplay screen, with room codes). It is a console program: no installation, no game
files, no ROM, no graphics. It needs a 64-bit (x86-64) Linux with glibc 2.38 and the C++ runtime of GCC 13 or newer
(Ubuntu 24.04, Debian 13, Fedora 39 or newer; relay-server.sh tells you if the system is too old).

HOW TO RUN IT
 1. Unpack anywhere:  tar xzf sk2-relay-server-linux.tar.gz   then, in the folder sk2-relay-server-linux:   ./relay-server.sh
    Leave it running while you play. It prints the port (7480 by default) and this machine's addresses.
    Another port:  ./relay-server.sh --port 9000        All options:  ./relay-server.sh --help
 2. Let UDP reach it:
      - at home: forward UDP port 7480 on your router to this PC (the program prints which address);
      - on a rented server: open UDP 7480 in the provider's firewall / security group;
      - if this machine has its own firewall, allow the port there too, for example:   sudo ufw allow 7480/udp
 3. Tell the players the PUBLIC address: of your router (a "what is my IP" web site shows it), or of the rented server.
    If the port is not 7480, tell them "address:port".
 4. In the game everybody chooses Netplay, then "Through a server", and types that public address. Only a player on the SAME
    PC as the server types 127.0.0.1 instead. One player chooses Host a game and tells the others the ROOM CODE; the
    others choose Join a game and type the code. The host presses Start. Nobody else has to forward anything.

IS IT WORKING?
 - The program says "room ... opened" when the host is in, "player N joined" for each friend, then "the game started".
 - If a player sees "the server does not answer": check the port forward or firewall (UDP, the right port, to the right
   machine), that he typed the PUBLIC address (not 192.168... or 10...), and that your internet provider gives you an
   address of your own (some share one address between many customers; then a forward cannot work and somebody else, or a
   rented server, has to run it).
 - A line of totals appears every minute while something changes; "refused" counts datagrams the server turned away.
 - Windows and Linux players can use the same server and the same room.

HOW TO STOP IT
 Ctrl+C in its terminal: it prints the totals and "Stopped.". Everything it printed is also in relay-server.log next to it.

SECURITY
 Nothing is encrypted. Anybody who knows the address and the port can open rooms on your server and use its bandwidth
 (there is a limit on the number of rooms, --max-rooms, 64 by default). Stop the program when you are done, and do not leave
 the port open for weeks. The server never sees a ROM or a save; it only passes on the small input messages of the games.
 Do not run it as root; any ordinary user account will do.

THE PROGRAM FILE
 sk2-relay-server   sha256 5fd473bea3e493f048d3a6e462877fb5194057faaf339b712195e249f93d1ab4
