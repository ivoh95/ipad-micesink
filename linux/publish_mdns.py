#!/usr/bin/env python3
"""Advertise a MICE sink (_display._tcp) through the local Avahi daemon until
killed. Uses the system Avahi D-Bus API, so nothing needs installing."""
import argparse
import signal
import sys

import dbus


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--name", required=True)
    ap.add_argument("--port", type=int, default=7250)
    args = ap.parse_args()

    bus = dbus.SystemBus()
    server = dbus.Interface(bus.get_object("org.freedesktop.Avahi", "/"), "org.freedesktop.Avahi.Server")
    group = dbus.Interface(
        bus.get_object("org.freedesktop.Avahi", server.EntryGroupNew()), "org.freedesktop.Avahi.EntryGroup"
    )
    # interface/protocol -1 = unspecified, flags 0, default domain and host.
    group.AddService(
        dbus.Int32(-1), dbus.Int32(-1), dbus.UInt32(0), args.name, "_display._tcp", "", "", dbus.UInt16(args.port), []
    )
    group.Commit()
    print(f'mdns: advertising "{args.name}" as _display._tcp port {args.port}', file=sys.stderr, flush=True)

    # The entry group lives as long as this D-Bus connection.
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))
    try:
        signal.pause()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
