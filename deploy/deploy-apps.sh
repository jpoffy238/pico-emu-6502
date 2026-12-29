#!/usr/bin/env bash
# Pushes changed CP/M apps onto the Pi's disk image via the disk_server
# drop box (disk_server.py --incoming). Needs only scp access - no shell,
# no sudo on the Pi.
#
# Usage: deploy-apps.sh [--force] NAME=host-file [NAME=host-file ...]
#   e.g. deploy-apps.sh CCP.COM=/path/ccp.bin EDIT.COM=/path/edit.bin
#
# Flow: pull the Pi's live image (so files saved from CP/M on the Pi are
# kept) -> apply apps whose binary changed since the last deploy with the
# Java CpmDiskTool -> upload image, then its .sha256 (the "complete"
# marker) into the drop box. disk_server verifies, validates and swaps it
# in at the next SELECT. Reset the Pico afterwards.
#
# Config (deploy/deploy.conf, git-ignored, or environment):
#   PI_HOST       ssh target, e.g. deploy@raspberrypi.local
#   PI_IMAGE      remote live image, e.g. /home/pi/disk-images/drive0.img
#   PI_INCOMING   remote drop box, e.g. /home/pi/incoming
#   PI_SSH_KEY    (optional) identity file
#   SIMPLECPU_DIR (optional) default ~/git/simpleCPU
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
[ -f "$here/deploy.conf" ] && . "$here/deploy.conf"
: "${PI_HOST:?set PI_HOST in deploy/deploy.conf}"
: "${PI_IMAGE:?set PI_IMAGE in deploy/deploy.conf}"
: "${PI_INCOMING:?set PI_INCOMING in deploy/deploy.conf}"
SIMPLECPU_DIR="${SIMPLECPU_DIR:-$HOME/git/simpleCPU}"

force=0
if [ "${1:-}" = "--force" ]; then force=1; shift; fi
[ "$#" -gt 0 ] || { echo "no apps given" >&2; exit 1; }

work="$here/../build/deploy"
mkdir -p "$work"
state="$work/deployed.sums"   # "<name> <sha256>" per app, last successful deploy
touch "$state"

ssh_opts=(-o BatchMode=yes -o StrictHostKeyChecking=yes)
[ -n "${PI_SSH_KEY:-}" ] && ssh_opts+=(-i "$PI_SSH_KEY" -o IdentitiesOnly=yes)

changed=()
for spec in "$@"; do
	name="${spec%%=*}"; file="${spec#*=}"
	[ -f "$file" ] || { echo "missing build output: $file" >&2; exit 1; }
	sum="$(sha256sum "$file" | cut -d' ' -f1)"
	if [ "$force" = 1 ] || ! grep -qx "$name $sum" "$state"; then
		changed+=("$name=$file=$sum")
	fi
done
if [ "${#changed[@]}" -eq 0 ]; then
	echo "No app changes - nothing to deploy (use FORCE=1 to redeploy anyway)."
	exit 0
fi

image="$work/$(basename "$PI_IMAGE")"
echo "Pulling live image from $PI_HOST:$PI_IMAGE"
scp -s -q "${ssh_opts[@]}" "$PI_HOST:$PI_IMAGE" "$image"

for c in "${changed[@]}"; do
	IFS== read -r name file sum <<<"$c"
	"$SIMPLECPU_DIR/scripts/disk-redeploy.sh" "$image" "$file" "$name"
done

( cd "$work" && sha256sum "$(basename "$image")" > "$(basename "$image").sha256" )
echo "Uploading to $PI_HOST:$PI_INCOMING (image first, checksum last)"
scp -s -q "${ssh_opts[@]}" "$image" "$PI_HOST:$PI_INCOMING/"
scp -s -q "${ssh_opts[@]}" "$image.sha256" "$PI_HOST:$PI_INCOMING/"

for c in "${changed[@]}"; do
	IFS== read -r name file sum <<<"$c"
	grep -v "^$name " "$state" > "$state.tmp" || true
	echo "$name $sum" >> "$state.tmp"
	mv "$state.tmp" "$state"
done
echo "Done. disk_server swaps the image in at the next SELECT - reset the Pico to pick it up."
