#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
# Copyright (C) 2026 fm1-base contributors
"""The host simulator's WebSocket server (host/ws_host.c, `NAME_host --ws PORT`): a page as the FM-1's USB computer.

With the template: a key on the page plays the app (a note out to every page), MIDI in plays it, running status,
a message in WebSocket fragments, a JSON message, the page's hands on the panel, the state `expect` reads, two pages
at once. With tests/sysex_app: a SysEx frame in is a frame out, whole across WebSocket messages and fragments; one
over the device's 640-byte buffer is dropped, and the next still goes.

  tests/host_ws_test.py TEMPLATE_HOST SXTEST_HOST OUTDIR"""
import base64
import hashlib
import json
import os
import signal
import socket
import struct
import subprocess
import sys
import time
from pathlib import Path

GUID = b"258EAFA5-E914-47DA-95CA-C5AB0DC85B11"


class WS:
    """the page's side: RFC 6455, no TLS (as the simulator's)"""

    def __init__(self, port: int, timeout: float = 3.0):
        self.s = socket.create_connection(("127.0.0.1", port), timeout=timeout)
        self.s.settimeout(timeout)
        key = base64.b64encode(os.urandom(16)).decode()
        self.s.sendall((f"GET / HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nUpgrade: websocket\r\n"
                        f"Connection: Upgrade\r\nSec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n").encode())
        resp = b""
        while b"\r\n\r\n" not in resp:
            b = self.s.recv(4096)
            if not b:
                raise AssertionError("the handshake closed")
            resp += b
        head = resp.decode("latin-1")
        assert head.startswith("HTTP/1.1 101 "), head
        want = base64.b64encode(hashlib.sha1(key.encode() + GUID).digest()).decode()
        assert f"Sec-WebSocket-Accept: {want}" in head, head

    def send(self, data: bytes, op: int = 2, fin: bool = True) -> None:
        mask = os.urandom(4)
        n = len(data)
        h = bytes([(0x80 if fin else 0) | op])
        if n < 126:
            h += bytes([0x80 | n])
        elif n < 65536:
            h += bytes([0x80 | 126]) + struct.pack(">H", n)
        else:
            h += bytes([0x80 | 127]) + struct.pack(">Q", n)
        self.s.sendall(h + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(data)))

    def text(self, obj) -> None:
        self.send(json.dumps(obj, separators=(",", ":")).encode(), 1)

    def recv(self, timeout: float = 3.0):
        self.s.settimeout(timeout)

        def rd(n: int) -> bytes:
            b = b""
            while len(b) < n:
                x = self.s.recv(n - len(b))
                if not x:
                    raise EOFError("the server closed")
                b += x
            return b

        h = rd(2)
        op, n = h[0] & 15, h[1] & 127
        if n == 126:
            n = struct.unpack(">H", rd(2))[0]
        elif n == 127:
            n = struct.unpack(">Q", rd(8))[0]
        assert not (h[1] & 0x80), "a server frame is masked"
        return op, rd(n)

    def wait(self, pred, timeout: float = 3.0):
        """the first frame pred(op, data) lets through (text frames on the way are skipped)"""
        end = time.time() + timeout
        while time.time() < end:
            try:
                op, d = self.recv(max(0.05, end - time.time()))
            except socket.timeout:
                break
            if pred(op, d):
                return op, d
        raise AssertionError("no frame matched in time")

    def close(self) -> None:
        try:
            self.send(b"\x03\xe8", 8)
        except OSError:
            pass
        try:
            self.s.close()
        except OSError:
            pass


def free_port() -> int:
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


class Server:
    def __init__(self, exe: Path, out: Path, tag: str, port: int, script: Path | None = None):
        self.port = port
        self.log_path = out / f"{tag}.log"
        self.log = open(self.log_path, "w")
        args = [str(exe.resolve()), "--ws", str(port)] if script is None else \
            [str(exe.resolve()), "--ws", str(port), str(script.resolve()), str(out.resolve())]
        self.p = subprocess.Popen(args, cwd=out, stdout=self.log, stderr=subprocess.STDOUT, text=True)
        end = time.time() + 5
        while time.time() < end:
            if self.p.poll() is not None:
                raise AssertionError(f"{exe} ended: {self.log_path.read_text()}")
            try:
                socket.create_connection(("127.0.0.1", port), timeout=0.05).close()
                return
            except OSError:
                time.sleep(0.02)
        raise AssertionError(f"{exe} did not listen: {self.log_path.read_text()}")

    def stop(self) -> str:
        if self.p.poll() is None:
            self.p.send_signal(signal.SIGINT)
        try:
            rc = self.p.wait(5)
        except subprocess.TimeoutExpired:
            self.p.kill()
            raise AssertionError(f"{self.log_path.name}: no exit on SIGINT")
        self.log.close()
        text = self.log_path.read_text()
        assert rc == 0, f"{self.log_path.name}: exit {rc}\n{text}"
        return text


def state(w: WS, what: str) -> int:
    w.text({"t": "expect", "what": what})
    _, d = w.wait(lambda op, d: op == 1 and json.loads(d).get("t") == "state")
    m = json.loads(d)
    assert m["ok"], m
    return int(m["value"])


def state_until(w: WS, what: str, want: int, timeout: float = 2.0) -> None:
    """the app runs a millisecond at a time: a message just sent may not have been read yet"""
    end = time.time() + timeout
    got = None
    while time.time() < end:
        got = state(w, what)
        if got == want:
            return
        time.sleep(0.02)
    raise AssertionError(f"{what} is {got}, wanted {want}")


def is_midi(*want: int):
    return lambda op, d: op == 2 and d[:1] == bytes([want[0]]) and len(d) >= len(want) and list(d[:len(want)]) == list(want)


def test_template(exe: Path, out: Path) -> None:
    srv = Server(exe, out, "template", free_port())
    try:
        w = WS(srv.port)
        op, d = w.recv()
        assert op == 1, (op, d)
        hello = json.loads(d)
        assert hello["app"] == "TEMPLATE" and hello["protocol"] == 1, hello
        state_until(w, "note", -1)
        assert state(w, "ws_clients") == 1
        # the page's key: the app's note goes out to it
        w.text({"t": "key", "k": 7, "down": 1, "v": 100})
        _, note = w.wait(is_midi(0x90, 60))
        assert note[2] > 0, note
        state_until(w, "note", 60)
        w.text({"t": "key", "k": 7, "down": 0})
        w.wait(lambda op, d: op == 2 and d[0] == 0x80 and d[1] == 60)
        state_until(w, "note", -1)
        # MIDI in from the page, as from its USB port
        w.send(bytes([0x90, 60, 100]))
        state_until(w, "note", 60)
        w.send(bytes([0x80, 60, 0]))
        state_until(w, "note", -1)
        # running status: two notes from one status byte; the last wins
        w.send(bytes([0x90, 62, 100, 64, 100]))
        state_until(w, "note", 64)
        # one message split over two WebSocket frames
        w.send(bytes([0x90]), 2, fin=False)
        w.send(bytes([65, 100]), 0, fin=True)
        state_until(w, "note", 65)
        # JSON MIDI
        w.text({"t": "midi", "d": [0x90, 67, 100]})
        state_until(w, "note", 67)
        # ping and pong
        w.send(b"hi", 9)
        op, d = w.wait(lambda op, d: op == 0xA)
        assert d == b"hi", d
        # a second page: both hear the FM-1
        b = WS(srv.port)
        b.recv()
        assert state(b, "ws_clients") == 2
        w.text({"t": "key", "k": 9, "down": 1, "v": 100})
        w.wait(lambda op, d: op == 2 and d[0] == 0x90 and d[1] == 62)
        b.wait(lambda op, d: op == 2 and d[0] == 0x90 and d[1] == 62)
        w.text({"t": "key", "k": 9, "down": 0})
        w.wait(lambda op, d: op == 2 and d[0] == 0x80)
        b.wait(lambda op, d: op == 2 and d[0] == 0x80)
        b.close()
        w.close()
        text = srv.stop()
        assert "ws: listening" in text and "ws: stopped" in text, text
        print("  ok host WebSocket: the template's MIDI both ways, the page's keys, running status, one message in "
              "fragments, JSON MIDI, ping, two pages, a clean stop")
    except BaseException:
        if srv.p.poll() is None:
            srv.p.kill()
        raise


def test_script(exe: Path, out: Path) -> None:
    """--ws PORT SCRIPT OUTDIR: the script runs first, then the run goes on, live"""
    script = out / "start.txt"
    script.write_text("wait 50\nmaster 3000\n")
    srv = Server(exe, out, "script", free_port(), script)
    try:
        w = WS(srv.port)
        w.recv()
        state_until(w, "master", 3000)
        w.close()
        text = srv.stop()
        assert "ws: stopped" in text, text
        print("  ok host WebSocket after a script: its MASTER stayed, the run went on")
    except BaseException:
        if srv.p.poll() is None:
            srv.p.kill()
        raise


def test_sysex(exe: Path, out: Path) -> None:
    srv = Server(exe, out, "sysex", free_port())
    try:
        w = WS(srv.port)
        w.recv()
        frame = bytes([0xF0, 0x7D, 0x53, 0x58, 0x01, 0x11, 0x22, 0x33, 0xF7])
        w.send(frame)
        _, echo = w.wait(lambda op, d: op == 2)
        assert echo == frame, echo
        # the same frame across two WebSocket messages, and across two fragments of one
        w.send(frame[:3])
        w.send(frame[3:])
        _, echo = w.wait(lambda op, d: op == 2)
        assert echo == frame, echo
        w.send(frame[:4], 2, fin=False)
        w.send(frame[4:], 0, fin=True)
        _, echo = w.wait(lambda op, d: op == 2)
        assert echo == frame, echo
        state_until(w, "frames", 3)
        # over the device's 640 bytes between F0 and F7: seen by app_sysex_byte, not offered as a frame
        big = bytes([0xF0, 0x7D, 0x53, 0x58, 0x02]) + bytes(641) + bytes([0xF7])
        w.send(big)
        time.sleep(0.15)
        assert state(w, "frames") == 3, "the long frame is not the app's"
        state_until(w, "bytes", 3 * len(frame) + len(big))
        w.send(frame)
        _, echo = w.wait(lambda op, d: op == 2)
        assert echo == frame, echo
        w.close()
        text = srv.stop()
        assert "ws: stopped" in text, text
        print("  ok host WebSocket SysEx: whole across messages and fragments, the app's echo, over 640 bytes "
              "dropped and the next still through")
    except BaseException:
        if srv.p.poll() is None:
            srv.p.kill()
        raise


def main() -> int:
    template, sysex, out = Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3])
    out.mkdir(parents=True, exist_ok=True)
    test_template(template, out)
    test_script(template, out)
    test_sysex(sysex, out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
