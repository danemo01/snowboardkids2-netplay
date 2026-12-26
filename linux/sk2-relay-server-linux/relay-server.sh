#!/bin/sh
# relay-server.sh - runs the Snowboard Kids 2 relay server (rooms with codes for netplay). Leave it running while you play.
#   ./relay-server.sh              listen on UDP port 7480
#   ./relay-server.sh --port 9000  another port;  --help lists every option
# Stop it with Ctrl+C. Everything it prints is also appended to relay-server.log next to this file.
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd -P) || { echo "Cannot find my own folder."; exit 2; }
PROG="$HERE/sk2-relay-server"
if [ ! -f "$PROG" ]; then echo "The program is missing: $PROG was not found. Unpack the whole archive."; exit 2; fi
[ -x "$PROG" ] || chmod +x "$PROG" 2>/dev/null
LDD=$(ldd "$PROG" 2>&1)
if echo "$LDD" | grep -q "GLIBC_[0-9.]*' not found"; then
  echo "This system's C library (glibc) is too old for this build: it needs glibc 2.38 or newer"
  echo "(Ubuntu 24.04, Debian 13, Fedora 39 or newer; check with: ldd --version)."; exit 2
fi
if echo "$LDD" | grep -q "GLIBCXX_[0-9.]*' not found"; then
  echo "This system's C++ library (libstdc++) is too old for this build: it needs the one of GCC 13 or newer"
  echo "(Ubuntu 24.04, Debian 13, Fedora 39 or newer)."; exit 2
fi
MISSING=$(echo "$LDD" | awk '/not found/ {print $1}' | sort -u | tr '\n' ' ')
if [ -n "$MISSING" ]; then
  echo "These libraries are missing on this system: $MISSING"
  echo "Install the C++ runtime, for example:  sudo apt install libstdc++6   (Fedora: sudo dnf install libstdc++)"; exit 2
fi
case " $* " in
  *" --help "*) exec "$PROG" --help ;;
esac
echo "relay-server.sh runs from: $HERE"
echo "This is the relay server. Leave it running while you and your friends play. Stop it with Ctrl+C."
echo
exec "$PROG" --log "$HERE/relay-server.log" "$@"
