#!/usr/bin/env python3
"""Fake Miracast-over-Infrastructure source for testing the sink headless.

Speaks MS-MICE and the Wi-Fi Display RTSP exchange the way GNOME Network
Displays does (see its src/wfd/wfd-client.c), then streams an ffmpeg test
pattern as RTP/MPEG-TS (H.264 baseline + AAC). Optional random packet loss
exercises the sink's IDR-request path. With --uibc it also offers a User
Input Back Channel like Windows does, switches it off and on again halfway
(M15) and decodes the touch input the sink sends, as Generic touch or mouse
messages or as HID touchscreen reports, whichever it selected.

  python3 -I linux/fake_source.py --sink 127.0.0.1 --seconds 10 [--loss 0.02]
                                  [--uibc [generic-touch|generic-mouse|hidc]]
"""
import argparse
import random
import re
import socket
import struct
import subprocess
import sys
import threading
import time


def log(*args):
    print("[fake-source]", *args, file=sys.stderr, flush=True)


def source_ready(name, rtsp_port):
    """SOURCE_READY as built by GNOME Network Displays' nd-wfd-mice-sink.c."""
    name16 = ("﻿" + name).encode("utf-16-le")
    tlvs = struct.pack(">BH", 0x00, len(name16)) + name16
    tlvs += struct.pack(">BHH", 0x02, 2, rtsp_port)
    tlvs += struct.pack(">BH", 0x03, 16) + b"FakeMICESource!!"
    return struct.pack(">HBB", 4 + len(tlvs), 0x01, 0x01) + tlvs


class Rtsp:
    def __init__(self, sock):
        self.sock = sock
        self.buf = b""
        self.cseq = 0

    def read_msg(self, timeout=10.0):
        self.sock.settimeout(timeout)
        while b"\r\n\r\n" not in self.buf:
            data = self.sock.recv(4096)
            if not data:
                raise EOFError("sink closed the RTSP connection")
            self.buf += data
        head, rest = self.buf.split(b"\r\n\r\n", 1)
        lines = head.decode().split("\r\n")
        headers = {}
        for line in lines[1:]:
            key, _, value = line.partition(":")
            headers[key.strip().lower()] = value.strip()
        length = int(headers.get("content-length", "0"))
        while len(rest) < length:
            data = self.sock.recv(4096)
            if not data:
                raise EOFError("sink closed the RTSP connection")
            rest += data
        body, self.buf = rest[:length].decode(), rest[length:]
        log("<-", lines[0], ("| " + body.strip().replace("\r\n", " | ")) if body else "")
        return lines[0], headers, body

    def send(self, text):
        log("->", text.split("\r\n")[0])
        self.sock.sendall(text.encode())

    def request(self, method, uri="rtsp://localhost/wfd1.0", headers=(), body=""):
        self.cseq += 1
        msg = f"{method} {uri} RTSP/1.0\r\nCSeq: {self.cseq}\r\n" + "".join(h + "\r\n" for h in headers)
        if body:
            msg += f"Content-Type: text/parameters\r\nContent-Length: {len(body)}\r\n"
        self.send(msg + "\r\n" + body)
        return self.cseq

    def reply(self, cseq, headers=()):
        self.send(f"RTSP/1.0 200 OK\r\nCSeq: {cseq}\r\n" + "".join(h + "\r\n" for h in headers) + "\r\n")

    def expect_response(self, cseq):
        first, headers, body = self.read_msg()
        if not first.startswith("RTSP/"):
            raise RuntimeError(f"expected a response, got {first!r}")
        if int(headers.get("cseq", "-1")) != cseq:
            raise RuntimeError(f"CSeq mismatch: wanted {cseq}, got {headers.get('cseq')}")
        status = int(first.split()[1])
        if status != 200:
            raise RuntimeError(f"sink answered {status}")
        return headers, body

    def expect_request(self, method):
        first, headers, body = self.read_msg()
        if not first.startswith(method + " "):
            raise RuntimeError(f"expected {method}, got {first!r}")
        return headers, body


def parse_params(body):
    out = {}
    for line in body.splitlines():
        key, sep, value = line.partition(":")
        if sep:
            out[key.strip()] = value.strip()
    return out


def hid_input_layout(desc):
    """Walk a HID report descriptor: {report_id: [(usage_page, usage, bits), ...]}
    for its input items, in report order (enough for a touchscreen)."""
    layout, glob, usages, i, rid = {}, {"page": 0, "size": 0, "count": 0}, [], 0, 0
    while i < len(desc):
        prefix = desc[i]
        n = [0, 1, 2, 4][prefix & 3]
        val = int.from_bytes(desc[i + 1:i + 1 + n], "little")
        tag = prefix & 0xFC
        i += 1 + n
        if tag == 0x04:
            glob["page"] = val
        elif tag == 0x74:
            glob["size"] = val
        elif tag == 0x94:
            glob["count"] = val
        elif tag == 0x84:
            rid = val
        elif tag == 0x08:
            usages.append((val >> 16, val & 0xFFFF) if n == 4 else (glob["page"], val))
        elif tag == 0x80:  # Input: one field per usage, padding if none
            for k in range(glob["count"]):
                u = usages[k] if k < len(usages) else (usages[-1] if usages and k else (0, 0))
                layout.setdefault(rid, []).append((u[0], u[1] if usages else 0, glob["size"]))
        if tag in (0x80, 0x90, 0xB0, 0xA0, 0xC0):
            usages = []
    return layout


def hid_fields(layout, report):
    """Decode an input report into [(usage_page, usage, value), ...]."""
    bits = int.from_bytes(report, "little")
    out, pos = [], 0
    for page, usage, size in layout:
        out.append((page, usage, (bits >> pos) & ((1 << size) - 1)))
        pos += size
    return out, pos


def uibc_receiver(srv, stop, counts):
    """Accept the sink's UIBC connections and decode its input, checking the
    framing of every packet (Wi-Fi Display 4.11): Generic touch/mouse
    messages, or HIDC with a touchscreen descriptor and its reports."""
    names = {0: "down", 1: "up", 2: "move"}
    srv.settimeout(0.2)
    while not stop.is_set():
        try:
            conn, _ = srv.accept()
        except socket.timeout:
            continue
        counts["connections"] += 1
        conn.settimeout(0.2)
        buf, layout, down = b"", {}, set()
        while not stop.is_set():
            try:
                data = conn.recv(4096)
            except socket.timeout:
                continue
            if not data:
                break
            buf += data
            while len(buf) >= 4:
                length = buf[2] << 8 | buf[3]
                category = buf[1] & 0x0F
                if buf[0] >> 5 or buf[0] & 0x10 or category > 1 or length < 8 or length % 2:
                    counts["bad"] += 1
                    log("UIBC bad header", buf[:8].hex())
                    buf = b""
                    break
                if len(buf) < length:
                    break
                pkt, buf = buf[:length], buf[length:]
                if category == 1:  # HIDC: path, type, usage, length, value
                    path, hid_type, usage, size = pkt[4], pkt[5], pkt[6], pkt[7] << 8 | pkt[8]
                    value = pkt[9:9 + size]
                    if 9 + size > length or len(value) != size:
                        counts["bad"] += 1
                        log("UIBC bad HIDC message", pkt.hex())
                        continue
                    if usage == 1:
                        layout = hid_input_layout(value)
                        counts["hid descriptors"] += 1
                        log(f"UIBC HID descriptor (path {path}, type {hid_type}): {size} bytes, input reports "
                            + ", ".join(f"id {r}: {sum(b for _, _, b in f) // 8} bytes" for r, f in layout.items()))
                        continue
                    rid, report = value[0], value[1:]
                    if rid not in layout:
                        log(f"UIBC HID report {rid} (not an input report): {report.hex()}")
                        continue
                    fields, used = hid_fields(layout[rid], report)
                    if used != len(report) * 8:
                        counts["bad"] += 1
                        log(f"UIBC HID report of {len(report)} bytes, descriptor says {used // 8}")
                        continue
                    count = next(v for p, u, v in fields if (p, u) == (0x0D, 0x54))
                    fingers, cur = [], {}
                    for p, u, v in fields:
                        if (p, u) == (0x0D, 0x42):
                            cur = {"tip": v}
                            fingers.append(cur)
                        elif (p, u) == (0x0D, 0x51):
                            cur["id"] = v
                        elif (p, u) == (0x01, 0x30):
                            cur["x"] = v
                        elif (p, u) == (0x01, 0x31):
                            cur["y"] = v
                    fingers = fingers[:count]
                    for f in fingers:
                        if f["tip"] and f["id"] not in down:
                            counts["down"] += 1
                        elif not f["tip"] and f["id"] in down:
                            counts["up"] += 1
                        elif f["tip"]:
                            counts["move"] += 1
                    down = {f["id"] for f in fingers if f["tip"]}
                    log("UIBC HID touch", " ".join(f"#{f['id']}{'' if f['tip'] else '^'}({f['x']},{f['y']})"
                                                   for f in fingers) or "(no contacts)")
                    continue
                kind, size, n = pkt[4], pkt[5] << 8 | pkt[6], pkt[7]
                if size != 1 + 5 * n or 7 + size > length or kind not in names:
                    counts["bad"] += 1
                    log("UIBC bad message", pkt.hex())
                    continue
                pts = [struct.unpack_from(">BHH", pkt, 8 + 5 * i) for i in range(n)]
                counts[names[kind]] += 1
                log(f"UIBC touch {names[kind]}", " ".join(f"#{p}({x},{y})" for p, x, y in pts))
        conn.close()


def impairing_forwarder(listen_sock, dest, loss, outage, stop, counters):
    """Forward RTP to the sink with random loss and periodic dropouts.

    outage = (hold_ms, every_ms): every `every_ms` hold all packets for
    `hold_ms`, then release them in one burst, like a router that queued them
    while the receiver's radio was away."""
    listen_sock.settimeout(0.05)
    out = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    held = []
    start = time.monotonic()
    while not stop.is_set():
        try:
            data = listen_sock.recv(65536)
        except socket.timeout:
            data = None
        in_outage = False
        if outage:
            hold_ms, every_ms = outage
            in_outage = ((time.monotonic() - start) * 1000) % every_ms < hold_ms
        if not in_outage and held:
            counters["bursts"] += 1
            for pkt in held:
                out.sendto(pkt, dest)
            held = []
        if data is None:
            continue
        counters["total"] += 1
        if random.random() < loss:
            counters["dropped"] += 1
        elif in_outage:
            held.append(data)
        else:
            out.sendto(data, dest)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--sink", default="127.0.0.1", help="sink address")
    ap.add_argument("--mice-port", type=int, default=7250)
    ap.add_argument("--rtsp-port", type=int, default=17236, help="local RTSP port (GND itself uses 7236)")
    ap.add_argument("--name", default="Fake MICE source")
    ap.add_argument("--seconds", type=float, default=10)
    ap.add_argument("--size", default="1920x1080")
    ap.add_argument("--fps", type=int, default=30)
    ap.add_argument("--bitrate", default="6M")
    ap.add_argument("--keepalive", type=float, default=25, help="seconds between keep-alive GET_PARAMETERs")
    ap.add_argument("--loss", type=float, default=0.0, help="random RTP packet loss ratio, e.g. 0.02")
    ap.add_argument("--outage", default=None, metavar="HOLD_MS/EVERY_MS",
                    help="hold all RTP for HOLD_MS every EVERY_MS, then burst it, e.g. 400/3000")
    ap.add_argument("--uibc", nargs="?", const="generic-touch", choices=["generic-touch", "generic-mouse", "hidc"],
                    help="enable touch input (UIBC), selecting this from the sink's offer, and decode what it sends")
    args = ap.parse_args()

    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("", args.rtsp_port))
    srv.listen(1)
    srv.settimeout(10)

    mice = socket.create_connection((args.sink, args.mice_port), timeout=5)
    mice.sendall(source_ready(args.name, args.rtsp_port))
    log(f"sent SOURCE_READY to {args.sink}:{args.mice_port}")

    conn, peer = srv.accept()
    log(f"sink connected from {peer[0]}:{peer[1]}")
    r = Rtsp(conn)

    # M1: source OPTIONS
    headers, _ = r.expect_response(r.request("OPTIONS", "*", ["Require: org.wfa.wfd1.0"]))
    assert "org.wfa.wfd1.0" in headers.get("public", ""), "sink did not advertise org.wfa.wfd1.0"
    # M2: sink OPTIONS
    headers, _ = r.expect_request("OPTIONS")
    assert "org.wfa.wfd1.0" in headers.get("require", ""), "M2 lacks Require: org.wfa.wfd1.0"
    r.reply(headers["cseq"], ["Public: org.wfa.wfd1.0, GET_PARAMETER, SET_PARAMETER, SETUP, PLAY, PAUSE, TEARDOWN"])
    # M3: capability query (same list as GND)
    query = "wfd_client_rtp_ports\r\nwfd_audio_codecs\r\nwfd_video_formats\r\nwfd_display_edid\r\n" \
            "wfd_idr_request_capability\r\nmicrosoft_cursor\r\n" + ("wfd_uibc_capability\r\n" if args.uibc else "")
    _, body = r.expect_response(r.request("GET_PARAMETER", body=query))
    params = parse_params(body)
    for key in ("wfd_client_rtp_ports", "wfd_audio_codecs", "wfd_video_formats"):
        assert key in params, f"M3 reply lacks {key}"
    ports = params["wfd_client_rtp_ports"].split()
    assert ports[0] == "RTP/AVP/UDP;unicast" and ports[3] == "mode=play", "bad wfd_client_rtp_ports"
    assert "AAC 00000001" in params["wfd_audio_codecs"], "sink must offer AAC 48k stereo for GND"
    assert params.get("wfd_idr_request_capability") == "1"
    rtp_port = int(ports[1])
    if args.uibc:
        cap = params.get("wfd_uibc_capability", "")
        assert "input_category_list=GENERIC" in cap and "port=none" in cap, f"bad wfd_uibc_capability {cap!r}"
        # The UIBC connection comes in on the RTSP listening port too: one
        # port to open in the firewall when testing against an iPad.
        uibc_srv, uibc_port = srv, args.rtsp_port

    # M4: GND always picks 1920x1080p30 constrained baseline + AAC.
    local_ip = conn.getsockname()[0]
    url = f"rtsp://{local_ip}:{args.rtsp_port}/wfd1.0/streamid=0"
    body = (
        "wfd_video_formats: 00 00 01 08 00000080 00000000 00000000 00 0000 0000 00 none none\r\n"
        "wfd_audio_codecs: AAC 00000001 00\r\n"
        f"wfd_presentation_URL: {url} none\r\n"
        f"wfd_client_rtp_ports: RTP/AVP/UDP;unicast {rtp_port} {rtp_port + 1} mode=play\r\n"
    )
    if args.uibc:
        choice = {"generic-touch": "GENERIC;generic_cap_list=SingleTouch, MultiTouch;hidc_cap_list=none",
                  "generic-mouse": "GENERIC;generic_cap_list=Mouse;hidc_cap_list=none",
                  "hidc": "HIDC;generic_cap_list=none;hidc_cap_list=MultiTouch/USB"}[args.uibc]
        body += (f"wfd_uibc_capability: input_category_list={choice};port={uibc_port}\r\n"
                 "wfd_uibc_setting: enable\r\n")
    r.expect_response(r.request("SET_PARAMETER", body=body))
    # M5: trigger SETUP
    r.expect_response(r.request("SET_PARAMETER", body="wfd_trigger_method: SETUP\r\n"))
    # M6: SETUP
    headers, _ = r.expect_request("SETUP")
    m = re.search(r"client_port=(\d+)", headers.get("transport", ""))
    assert m, "SETUP lacks client_port"
    client_port = int(m.group(1))
    session = "8BADF00D"
    r.reply(headers["cseq"], [f"Session: {session};timeout=30",
                              f"Transport: RTP/AVP/UDP;unicast;client_port={client_port}-{client_port + 1};server_port=19000-19001"])
    # M7: PLAY
    headers, _ = r.expect_request("PLAY")
    assert headers.get("session") == session, f"PLAY has wrong session {headers.get('session')!r}"
    r.reply(headers["cseq"], [f"Session: {session}"])
    log("negotiation OK, streaming")

    sink_ip = conn.getpeername()[0]
    stop = threading.Event()
    touches = {"connections": 0, "hid descriptors": 0, "down": 0, "move": 0, "up": 0, "bad": 0}
    if args.uibc:
        threading.Thread(target=uibc_receiver, args=(uibc_srv, stop, touches), daemon=True).start()
    counters = {"total": 0, "dropped": 0, "bursts": 0}
    outage = tuple(int(x) for x in args.outage.split("/")) if args.outage else None
    fwd_thread = None
    dest_host, dest_port = sink_ip, client_port
    if args.loss > 0 or outage:
        fwd = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        fwd.bind(("127.0.0.1", 0))
        dest_host, dest_port = "127.0.0.1", fwd.getsockname()[1]
        fwd_thread = threading.Thread(target=impairing_forwarder, daemon=True,
                                      args=(fwd, (sink_ip, client_port), args.loss, outage, stop, counters))
        fwd_thread.start()

    ffmpeg = subprocess.Popen([
        "ffmpeg", "-hide_banner", "-loglevel", "error", "-re",
        "-f", "lavfi", "-i", f"testsrc2=size={args.size}:rate={args.fps}",
        "-f", "lavfi", "-i", "sine=frequency=440:sample_rate=48000",
        "-c:v", "libx264", "-profile:v", "baseline", "-preset", "ultrafast", "-tune", "zerolatency",
        "-g", str(args.fps), "-pix_fmt", "yuv420p", "-b:v", args.bitrate, "-maxrate", args.bitrate,
        "-bufsize", args.bitrate,
        "-c:a", "aac", "-ac", "2", "-ar", "48000", "-b:a", "128k",
        # One AAC frame per PES and no mux delay, like GStreamer's mpegtsmux;
        # ffmpeg's defaults bundle ~170 ms of audio per PES.
        "-pes_payload_size", "0", "-muxdelay", "0", "-muxpreload", "0",
        "-f", "rtp_mpegts", f"rtp://{dest_host}:{dest_port}?pkt_size=1328",
    ], stdin=subprocess.DEVNULL)

    idr_requests = 0
    keepalives = 0
    pending_keepalive = None
    next_keepalive = time.monotonic() + args.keepalive
    end = time.monotonic() + args.seconds
    uibc_toggle = [time.monotonic() + args.seconds / 2, time.monotonic() + args.seconds / 2 + 1] if args.uibc else []
    try:
        while time.monotonic() < end:
            if uibc_toggle and time.monotonic() >= uibc_toggle[0]:  # M15
                setting = "disable" if len(uibc_toggle) == 2 else "enable"
                r.request("SET_PARAMETER", body=f"wfd_uibc_setting: {setting}\r\n")
                uibc_toggle.pop(0)
            if time.monotonic() >= next_keepalive:
                pending_keepalive = r.request("GET_PARAMETER")
                next_keepalive += args.keepalive
            try:
                first, headers, body = r.read_msg(timeout=0.2)
            except socket.timeout:
                continue
            if first.startswith("RTSP/"):
                if pending_keepalive is not None and int(headers.get("cseq", "-1")) == pending_keepalive:
                    keepalives += 1
                    pending_keepalive = None
            elif first.startswith("SET_PARAMETER"):
                if "wfd_idr_request" in body:
                    idr_requests += 1
                r.reply(headers["cseq"])
            else:
                r.reply(headers["cseq"])

        # Teardown the way GND's sink does: trigger, then expect TEARDOWN.
        r.request("SET_PARAMETER", body="wfd_trigger_method: TEARDOWN\r\n")
        while True:
            first, headers, body = r.read_msg(timeout=5)
            if first.startswith("TEARDOWN"):
                r.reply(headers["cseq"])
                break
            if not first.startswith("RTSP/"):
                r.reply(headers["cseq"])
    finally:
        ffmpeg.terminate()
        ffmpeg.wait()
        stop.set()
        conn.close()
        mice.close()

    log(f"done: keep-alives answered {keepalives}, IDR requests {idr_requests}"
        + (f", dropped {counters['dropped']}/{counters['total']} RTP packets" if args.loss > 0 else "")
        + (f", {counters['bursts']} dropout bursts" if outage else ""))
    if args.uibc:
        log(f"UIBC ({args.uibc}): {touches['connections']} connection(s), {touches['hid descriptors']} HID "
            f"descriptor(s), touch down {touches['down']}, move {touches['move']}, up {touches['up']}, "
            f"malformed {touches['bad']}")


if __name__ == "__main__":
    try:
        main()
    except (AssertionError, RuntimeError, EOFError, OSError) as e:
        log("FAILED:", e)
        sys.exit(1)
