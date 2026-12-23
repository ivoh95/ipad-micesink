# MiceSink — Miracast over Infrastructure receiver for jailbroken iPads

A generic Miracast receiver for jailbroken iPads on iOS 9–10, developed on an iPad mini 1
(A5, 1024×768, iOS 9.3.5). It supports only Miracast over Infrastructure (MS-MICE: discovery
via mDNS `_display._tcp`, session over the normal LAN). Optionally it also answers Wi-Fi
Direct searches with its network address, which is how Windows finds MS-MICE receivers (see
below); the Wi-Fi Direct connection itself is not supported. Tested with GNOME Network
Displays and Windows 10 as sources; nothing on the iPad is specific to either.

## Layout

| Path | What |
|---|---|
| `core/` | Portable C core: MS-MICE listener (tcp/7250), Wi-Fi Display RTSP sink, RTP reorder, MPEG-TS demux, H.264/AAC framing, UIBC touch input. Builds on Linux and iOS. |
| `ios/` | Theos app: `AVSampleBufferDisplayLayer` (hardware H.264), AAC/LPCM through a RemoteIO jitter buffer, Bonjour advertisement, Wi-Fi link stats. `ios/core` is a symlink to `core/`. |
| `ios/p2p/` | `p2ptool`: the app's Wi-Fi Direct discovery helper, talking to the Wi-Fi firmware. |
| `linux/` | Test harness: `sinktest` (dumps/plays the stream), `fake_source.py` (GND-like source driven by ffmpeg, with loss/dropout simulation), `publish_mdns.py`, `run-sink.sh`. |
| `scripts/` | `setup-toolchain.sh`, `ipad.sh` (deploy/log/ssh/push/uninstall), `usbmux-forward.py` (iproxy replacement using the system usbmuxd socket). |
| `tools/` | Toolchain and SDK the setup script downloads, and logs (git-ignored). |

Everything the scripts download stays inside this folder; see `MACHINE_CHANGES.md`.

## Requirements

- **iPad**: on iOS 9 or 10 (see Devices), jailbroken, with dpkg and uikittools (`uicache`,
  `uiopen`), and OpenSSH or a file manager such as Filza to install the package.
- **PC**, only to build from source (Linux):
  - app: git, curl, xz, make and the host packages from
    [Theos' Linux guide](https://theos.dev/docs/installation-linux);
  - deploying: an OpenSSH client, and usbmuxd for USB;
  - Linux tests: a C compiler, Python 3, ffmpeg/ffplay, avahi-daemon and python3-dbus.

## Devices

Only tested on an iPad mini 1 with iOS 9.3.5. The app is a 32-bit iPad app for iOS 9.0 and
later, so it should run on any jailbroken iPad on iOS 9 or 10, including the 64-bit models,
which run 32-bit apps until iOS 11. iPhones and iPod touches cannot run iPad-only apps.
Expected differences on other models:

- Wi-Fi Direct discovery talks to the Broadcom Wi-Fi firmware directly and may not work with
  other chips, firmware, drivers or jailbreaks. The switch then shows "Unavailable"; sources
  still find the iPad over the network (MS-MICE).
- The receiver describes itself as a 1024×768 display on every model, so Retina iPads scale
  the picture up.
- The Wi-Fi line of the stats overlay comes from a private framework and may stay empty.

If you try it on another iPad, please open an issue with the device report form, whether
it works or not.

## Install

No build tools are needed: download the `.deb` from the
[Releases](https://github.com/ivoh95/ipad-micesink/releases) page and install it on the iPad,
with a file manager such as Filza, or over SSH from any computer (Windows 10 and later
include `ssh` and `scp`). Change the jailbreak's default root password first; the option is
needed because the iPad's OpenSSH only offers `ssh-rsa` host keys:

```sh
scp -o HostKeyAlgorithms=+ssh-rsa io.github.ivoh95.micesink_0.1.0_iphoneos-arm.deb root@<ipad-ip>:/tmp/
ssh -o HostKeyAlgorithms=+ssh-rsa root@<ipad-ip> dpkg -i /tmp/io.github.ivoh95.micesink_0.1.0_iphoneos-arm.deb
```

The app then appears as "Wireless Display" on the home screen. To remove it, uninstall it in
Cydia or run `dpkg -r io.github.ivoh95.micesink`.

## Build from source

```sh
scripts/setup-toolchain.sh  # Theos + Linux iOS toolchain + iOS 10.3 SDK into tools/theos
make -C ios package         # ios/packages/io.github.ivoh95.micesink_*.deb (FINALPACKAGE=1: release build)
```

Give root on the iPad your SSH key (change the jailbreak's default root password first; the
iPad's OpenSSH only offers `ssh-rsa` host keys):

```sh
ssh-copy-id -o HostKeyAlgorithms=+ssh-rsa -o PubkeyAcceptedKeyTypes=+ssh-rsa root@<ipad-ip>
```

Then put the key (and optionally the iPad's Wi-Fi address) in an untracked `local.env`:

```sh
IPAD_KEY=~/.ssh/ipad
#IPAD_HOST=<ipad-ip>        # use Wi-Fi instead of USB
```

## Linux: test the core

```sh
make -C linux                                  # linux/build/sinktest and sinktest-asan
linux/build/sinktest-asan -x -o /tmp/v.h264 &  # sink, exits when the session ends
python3 -I linux/fake_source.py --seconds 10   # add --loss 0.02 to exercise IDR recovery
# touch input: the sink sends gestures, the source offers UIBC and decodes them
# (--uibc generic-touch, generic-mouse or hidc: what the source selects)
linux/build/sinktest-asan -x -T -o /dev/null & python3 -I linux/fake_source.py --uibc hidc
```

With GNOME Network Displays as the source, watching the result in ffplay:

```sh
linux/run-sink.sh --play    # then pick "micesink test" in Network Displays
```

## iPad

Needs the iPad on the same Wi-Fi as the source. Deploying uses USB (through the system
usbmuxd) or, with `IPAD_HOST` set, SSH over Wi-Fi.

```sh
scripts/ipad.sh deploy      # build .deb, install it, relaunch the app
scripts/ipad.sh log         # follow /var/mobile/Library/Logs/MiceSink.log
scripts/ipad.sh push FILE   # copy a file to /tmp on the iPad
scripts/ipad.sh uninstall   # remove the app, its log and its settings
```

The app is called "Wireless Display" on the home screen and advertises itself under the
iPad's name. Three-finger tap toggles the stats overlay.
To test the iPad without the desktop UI, use the fake source against it (the PC's firewall
must let the iPad connect to TCP 7236):

```sh
python3 -I linux/fake_source.py --sink <ipad-ip> --rtsp-port 7236 --seconds 20
```

Add `--uibc` and touch the iPad's screen to see the touch input arrive, decoded; it comes in
on the same port.

## Touch input

Touches on the picture go to the source over the User Input Back Channel (Wi-Fi Display
4.11) when it offers a UIBC port and enables input, in the form it selects: reports of a HID
touchscreen (HIDC, five fingers), Generic touch messages, or Generic mouse events (first
finger only). Windows 10 enables no input when only Generic touch is offered, so the offer
also lists HIDC; Windows then uses the touchscreen, and tap, drag, scroll, pinch-zoom and
press-and-hold (right click) work. While fingers are down the report repeats (~50 Hz), as a
real touchscreen's does; press-and-hold needs that. A three-finger tap reaches the source as
a brief touch before it toggles the stats overlay.

## Wi-Fi Direct discovery

Windows lists Miracast receivers it finds with Wi-Fi Direct searches; a receiver that adds
the MS-MICE vendor extension to its answers (capability, host name, IP address; MS-MICE
2.2.8) is then reached over the network instead. The switch on the waiting screen (on by
default) does this: the app runs `p2ptool serve`, installed setuid root next to the app
binary, which turns on the Broadcom firmware's P2P discovery through IO80211's firmware
passthrough and has the firmware answer probe requests with P2P, Wi-Fi Display and WSC
(MS-MICE) elements. It pauses during a session and in the background, and the firmware is
reverted when the switch goes off or the app quits. The mDNS record also carries the
`container_id` TXT key from MS-MICE 3.1.3 and, while discovery is on, `p2pMAC` (the Wi-Fi
Direct device address): GNOME Network Displays uses it to show the two ways it finds the
iPad as one entry, and connects through MS-MICE.

The firmware can only listen on the channel of the network the iPad is on (no multi-channel),
so sources only find it if their search covers that channel; it works on 2.4 and 5 GHz.
Windows 10 (MSMiracastSource 10.0.19041) lists the iPad under Cast (Win+K) and connects over
the network, with video and audio. It only continues past the capability query (M3) when the
sink reports a connector type and an EDID, not `none`; the app sends HDMI and a generated
1024×768 EDID.

A real Wi-Fi Direct connection (needed for Android, which has no MS-MICE) does not work with
the stock driver: the firmware receives and acknowledges a source's GO Negotiation Request,
but the driver passes no action frames to userland, so nothing can answer it. With the
firmware's P2P and action-frame events enabled, neither the kernel event socket (where
IO80211 publishes the messages `wifid` consumes) nor BPF on `en0` saw any of them, and BPF
offers no 802.11 or radiotap link types there. The remaining route would be hosting an
autonomous group (soft AP with P2P elements plus a WPS registrar; iOS's own hostapd 0.7.2
has no WPS).

## GNOME Network Displays

GNOME Network Displays works as a source: pick the iPad in its list. It always sends
1920×1080@30, letterboxed on the 4:3 screen, with a 500 ms pipeline latency; using the
sink's native resolution or a lower latency would need changes in GNOME Network Displays.

## Stream handling

- On packet loss only the damaged frame is skipped; later frames keep decoding (brief artifacts)
  and a keyframe is requested at once to repair them. `ms_config.freeze_on_loss` (`sinktest -f`)
  freezes until that keyframe instead. If the decoder falls behind, its backlog is flushed.
- Audio plays from a ~60–90 ms jitter buffer: gaps play silence and re-buffer, a backlog over
  200 ms is dropped, and a buffer that stays fuller than needed for a second is trimmed, so
  audio never lags behind to catch up. Sources that bundle many AAC frames per PES (ffmpeg's
  default) will underrun with this; `linux/fake_source.py --outage 400/3000` simulates dropouts.
- The stats overlay shows two lines: the stream, and the Wi-Fi link (band/channel, signal,
  SNR, link rate from the private MobileWiFi framework) plus the longest pause between packets
  in the last second. ~33 ms is one frame interval; much more means the radio dropped out.
  The same lines go to the app log every 5 s.

## Build notes

- `ios/Makefile` links against the 10.3 SDK with a 9.0 deployment target and
  `-Wunguarded-availability`, so any API newer than iOS 9 is flagged at compile time.
  Theos' 9.3 SDK has incomplete link stubs.
- The SDK stubs lack the public names of a few libc string functions (`memcpy`, `strcmp`, …);
  those are bound at load time with `-Wl,-U` (see `PLATFORM_SYMBOLS`).
- `clock_gettime` does not exist before iOS 10; `core/util.c` uses `mach_absolute_time`.

## What it exposes on the network

- The iPad app accepts sessions from any device on the LAN: TCP 7250 (MS-MICE), UDP
  15550–15551 (RTP/RTCP), and it advertises the iPad's device name via Bonjour, with a random
  `container_id` and, while Wi-Fi Direct discovery is on, its Wi-Fi Direct address. MS-MICE's
  PIN pairing is not implemented, so anyone on the network can cast to it while it runs.
- With Wi-Fi Direct discovery on, anyone in radio range who searches gets the device name,
  host name and IP address in the answer (only while the app waits in the foreground).
  `p2ptool` is setuid root and only runs `serve`, which reads "start NAME"/"stop" on stdin.
- `linux/run-sink.sh` and `linux/fake_source.py` listen on the same ports (and 17236 for
  the fake source's RTSP) only while they run. `scripts/usbmux-forward.py` binds to
  127.0.0.1 only.

## Known limitations

- GNOME Network Displays has no UIBC support, so touch only works with Windows; it would
  need changes in GNOME Network Displays.
- Windows picks the largest mode offered, 1920×1080@30, which the iPad scales down; choosing
  1024×768 in Windows' display settings switches the stream mid-session. Offering only the
  native mode would avoid the scaling (not implemented).
- MS-MICE PIN / DTLS security handshakes are not implemented.
- No Wi-Fi Direct sessions, only Wi-Fi Direct discovery for MS-MICE (see above).
- Audio and video are each presented as soon as they arrive; there is no A/V sync.

## Cleanup

Everything on the PC lives in this folder; see `MACHINE_CHANGES.md` for the full list,
including what was installed on the iPad.

## License

MIT; see `LICENSE`.
