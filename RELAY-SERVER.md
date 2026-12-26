# Running a relay server

The relay server gives players room codes and forwards the traffic of those pairs of players whose routers do not let them talk directly. It is one small program, `sk2-relay-server`, that listens on one UDP port (7480 unless told otherwise). It needs no game files and no ROM.

Build it as [BUILDING.md](BUILDING.md) describes. `linux/sk2-relay-server-linux/` holds a start script and a README for running it by hand.

```
sk2-relay-server [options]
  --port N             the UDP port to listen on (default 7480)
  --max-rooms N        rooms at the same time, 1 to 4096 (default 64); a room holds up to 4 players
  --log FILE           also append every line to FILE
  --summary-seconds N  a summary line every N seconds while something changes (default 60; 0: none)
```

## On a server with a public address

Any small Linux server with glibc 2.38 or newer works (Ubuntu 24.04, Debian 13). The server must be reachable on its UDP port from the internet; a machine with its own public address needs no port forward.

```bash
useradd --system --create-home --home-dir /opt/sk2-relay sk2relay
install -o sk2relay -g sk2relay -m 755 sk2-relay-server /opt/sk2-relay/
```

`/etc/systemd/system/sk2-relay.service`:

```ini
[Unit]
Description=Snowboard Kids 2 relay
After=network-online.target
Wants=network-online.target

[Service]
User=sk2relay
WorkingDirectory=/opt/sk2-relay
ExecStart=/opt/sk2-relay/sk2-relay-server
Restart=on-failure
RestartSec=2

[Install]
WantedBy=multi-user.target
```

```bash
systemctl daemon-reload
systemctl enable --now sk2-relay
ufw allow 22/tcp
ufw allow 7480/udp
ufw default deny incoming
ufw enable
```

Give players the server's address, or put it into `netplay-defaults.json` of a package. If you give it a DNS name, the name must resolve straight to the server (with Cloudflare: "DNS only"); an HTTP proxy does not carry UDP. In the game, "Check the server" on the "Through a server" screen says whether a PC reaches it.

## What the server sees

The server sees the public IP address of every player who opens or joins a room, and its log (`journalctl -u sk2-relay`, or the `--log` file) records them. It forwards game traffic without reading it; nothing is encrypted. Decide how long you keep the log.
