#!/bin/sh
# setup.sh DEST - makes the source tree of this version in the new folder DEST:
# upstream snowboardkids2-recomp at the commit BASES.md names, all submodules, then tree/ on top.
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd -P)
[ $# -eq 1 ] || { echo "usage: $0 DEST   (a folder that does not exist yet)" >&2; exit 2; }
dest=$1
[ ! -e "$dest" ] || { echo "$dest already exists" >&2; exit 2; }

line=$(grep -F '| `.` |' "$here/BASES.md")
url=$(printf '%s\n' "$line" | cut -d'|' -f3 | tr -d ' ')
base=$(printf '%s\n' "$line" | cut -d'|' -f4 | tr -d ' `')
case "$base" in
  *[!0-9a-f]*|"") echo "BASES.md names no base commit for the top-level repository" >&2; exit 1 ;;
esac

git clone "$url" "$dest"
git -C "$dest" checkout --detach "$base"
git -C "$dest" submodule update --init --recursive
cp -a "$here/tree/." "$dest/"
dest=$(CDPATH= cd -- "$dest" && pwd -P)
(cd "$dest" && sha256sum --check --quiet "$here/snap/release-s4.sha256")
echo "Source tree of $(cat "$here/VERSION") is in $dest"
