#!/usr/bin/env bash
# Dev loop for the jailbroken iPad. Over USB, SSH goes through the system
# usbmuxd socket (scripts/usbmux-forward.py), so nothing needs installing.
# Without USB, set IPAD_HOST to the iPad's address to use Wi-Fi instead.
#
#   scripts/ipad.sh deploy     build, install the .deb, relaunch the app
#   scripts/ipad.sh log        follow the app log
#   scripts/ipad.sh ssh [cmd]  shell / run a command as root
#   scripts/ipad.sh push FILE [DEST]  copy a file to the iPad (default /tmp/)
#   scripts/ipad.sh uninstall  remove the app, its log and settings
#
# IPAD_KEY selects the SSH key (default: ssh's usual keys). Both can be set
# in an untracked local.env at the project root, e.g. IPAD_KEY=~/.ssh/ipad.
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
if [[ -f "$root/local.env" ]]; then
    # shellcheck source=/dev/null
    source "$root/local.env"
fi
state="$root/tools/ipad"
mkdir -p "$state"

if [[ -n "${IPAD_HOST:-}" ]]; then
    host=$IPAD_HOST
    port=22
else
    host=127.0.0.1
    port=2222
fi

# The jailbroken iPad's OpenSSH only offers ssh-rsa host keys.
ssh_opts=(-p "$port" -o BatchMode=yes
    -o HostKeyAlgorithms=+ssh-rsa -o PubkeyAcceptedKeyTypes=+ssh-rsa
    -o StrictHostKeyChecking=accept-new -o UserKnownHostsFile="$state/known_hosts"
    -o ConnectTimeout=5)
if [[ -n "${IPAD_KEY:-}" ]]; then
    ssh_opts+=(-i "${IPAD_KEY/#\~/$HOME}" -o IdentitiesOnly=yes)
fi

tunnel() {
    [[ -n "${IPAD_HOST:-}" ]] && return
    local pid
    pid=$(cat "$state/forward.pid" 2>/dev/null || true)
    if ! python3 -I "$root/scripts/usbmux-forward.py" --list 2>/dev/null | grep -q DeviceID; then
        [[ -n $pid ]] && kill "$pid" 2>/dev/null || true
        echo "no iPad on USB; connect it or set IPAD_HOST=<its Wi-Fi address>" >&2
        exit 1
    fi
    # A forwarder from before a replug points at a stale device ID.
    if [[ -n $pid ]] && kill -0 "$pid" 2>/dev/null && ! grep -q "connect failed" "$state/forward.log"; then
        return
    fi
    [[ -n $pid ]] && kill "$pid" 2>/dev/null || true
    nohup python3 -I "$root/scripts/usbmux-forward.py" "$port" 22 >"$state/forward.log" 2>&1 &
    echo $! >"$state/forward.pid"
    sleep 0.5
}

ipad() {
    tunnel
    ssh "${ssh_opts[@]}" "root@$host" "$@"
}

case "${1:-}" in
deploy)
    make -s -C "$root/ios" package 2>&1 | grep -v "built for iOS Simulator" || true
    deb="$(ls -t "$root"/ios/packages/*.deb | head -n1)"
    tunnel
    scp -q -P "$port" "${ssh_opts[@]:2}" "$deb" "root@$host:/tmp/micesink.deb"
    ipad 'dpkg -i /tmp/micesink.deb >/dev/null && rm /tmp/micesink.deb && uicache &&
          (killall MiceSink 2>/dev/null; sleep 1; su mobile -c "uiopen micesink://" || uiopen micesink://)'
    echo "deployed $(basename "$deb")"
    ;;
log)
    # The loop ends at the first write after the SSH session is gone. A
    # shorter file means the app rotated it: start again from its top.
    ipad 'f=/var/mobile/Library/Logs/MiceSink.log; touch $f; n=0;
          while true; do c=$(wc -l <$f 2>/dev/null || grep -c "" $f);
          if [ "$c" -lt "$n" ]; then n=0; fi;
          if [ "$c" -gt "$n" ]; then sed -n "$((n+1)),${c}p" $f || exit; fi; n=$c; sleep 1; done'
    ;;
ssh)
    shift
    ipad "$@"
    ;;
push)
    # push FILE [DEST]: copy a file to the iPad (default /tmp/). Uploads under
    # a temporary name and renames it: overwriting a binary in place keeps the
    # kernel's cached code signature, and iOS kills the new one at launch.
    tunnel
    dest="${3:-/tmp/}"
    [[ "$dest" == */ ]] && dest="$dest$(basename "$2")"
    scp -q -P "$port" "${ssh_opts[@]:2}" "$2" "root@$host:/tmp/.push.$$"
    ipad "mv -f /tmp/.push.$$ '$dest'"
    ;;
uninstall)
    ipad 'killall MiceSink 2>/dev/null; dpkg -r io.github.ivoh95.micesink && uicache;
          rm -f /var/mobile/Library/Logs/MiceSink.log /var/mobile/Library/Logs/MiceSink.log.1 \
                /var/mobile/Library/Preferences/io.github.ivoh95.micesink.plist'
    ;;
*)
    sed -n '2,10p' "$0"
    exit 2
    ;;
esac
