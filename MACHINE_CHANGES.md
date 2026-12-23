# Footprint outside this folder

## PC

Nothing is installed system-wide. Everything the scripts download or create stays in
this folder and is git-ignored:

- `tools/theos/` – Theos, its Linux iOS toolchain and the iOS 10.3 SDK
  (`scripts/setup-toolchain.sh`).
- `tools/ipad/` – known_hosts for SSH to the iPad, the USB forwarder's pid and log.
- `local.env` – your own settings for `scripts/ipad.sh` (optional).

`~/.ssh` is only read. The USB forwarder (`scripts/usbmux-forward.py`, 127.0.0.1:2222)
runs only while needed; stop it with `pkill -f '^python3 -I .*usbmux-forward'`.

The PC's firewall must let the iPad connect to TCP 7236 (the RTSP port of the source).

## iPad

- Package `io.github.ivoh95.micesink` → `/Applications/MiceSink.app` (includes the
  setuid-root helper `p2ptool` for Wi-Fi Direct discovery)
- Log files `/var/mobile/Library/Logs/MiceSink.log` and `MiceSink.log.1` (rotated at 1 MB, so
  at most about 2 MB)
- Preferences `/var/mobile/Library/Preferences/io.github.ivoh95.micesink.plist` (discovery
  switch, the mDNS container ID)

Remove them with `scripts/ipad.sh uninstall`. Copies pushed for experiments
(`scripts/ipad.sh push`) go to `/tmp` and are gone after a reboot.
