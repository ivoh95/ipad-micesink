#!/usr/bin/env python3
"""Forward a local TCP port to a port on a USB-attached iOS device through the
system usbmuxd socket (what libimobiledevice's iproxy does, stdlib only).

  python3 -I scripts/usbmux-forward.py 2222 22      # then: ssh -p 2222 root@127.0.0.1
  python3 -I scripts/usbmux-forward.py --list
"""
import argparse
import plistlib
import select
import socket
import struct
import sys
import threading

USBMUXD = "/var/run/usbmuxd"


def mux_request(sock, msg, tag=1):
    payload = plistlib.dumps(msg)
    sock.sendall(struct.pack("<IIII", 16 + len(payload), 1, 8, tag) + payload)
    header = b""
    while len(header) < 16:
        chunk = sock.recv(16 - len(header))
        if not chunk:
            raise ConnectionError("usbmuxd closed the connection")
        header += chunk
    length = struct.unpack("<IIII", header)[0]
    body = b""
    while len(body) < length - 16:
        chunk = sock.recv(length - 16 - len(body))
        if not chunk:
            raise ConnectionError("usbmuxd closed the connection")
        body += chunk
    return plistlib.loads(body)


def mux_socket():
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.connect(USBMUXD)
    return s


def base_msg(kind):
    return {"MessageType": kind, "ClientVersionString": "usbmux-forward", "ProgName": "usbmux-forward"}


def list_devices():
    with mux_socket() as s:
        reply = mux_request(s, base_msg("ListDevices"))
    return [d for d in reply.get("DeviceList", []) if d.get("Properties", {}).get("ConnectionType") == "USB"]


def connect(device_id, port):
    s = mux_socket()
    msg = base_msg("Connect")
    msg["DeviceID"] = device_id
    msg["PortNumber"] = socket.htons(port)
    reply = mux_request(s, msg)
    if reply.get("Number") != 0:
        s.close()
        raise ConnectionError(f"device refused port {port} (usbmuxd result {reply.get('Number')})")
    return s


def pipe(a, b):
    try:
        while True:
            r, _, _ = select.select([a, b], [], [])
            for src in r:
                data = src.recv(65536)
                if not data:
                    return
                (b if src is a else a).sendall(data)
    except OSError:
        pass
    finally:
        a.close()
        b.close()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("local_port", type=int, nargs="?")
    ap.add_argument("device_port", type=int, nargs="?")
    ap.add_argument("--list", action="store_true", help="list USB devices and exit")
    args = ap.parse_args()

    devices = list_devices()
    if args.list or args.local_port is None:
        for d in devices:
            p = d["Properties"]
            print(f"DeviceID {d['DeviceID']}  serial {p.get('SerialNumber')}  product 0x{p.get('ProductID', 0):04x}")
        return
    if not devices:
        sys.exit("no USB iOS device found")
    device_id = devices[0]["DeviceID"]

    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", args.local_port))
    srv.listen(4)
    print(f"forwarding 127.0.0.1:{args.local_port} -> device {device_id} port {args.device_port}",
          file=sys.stderr, flush=True)
    while True:
        client, _ = srv.accept()
        try:
            remote = connect(device_id, args.device_port)
        except (OSError, ConnectionError) as e:
            print(f"connect failed: {e}", file=sys.stderr, flush=True)
            client.close()
            continue
        threading.Thread(target=pipe, args=(client, remote), daemon=True).start()


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        pass
