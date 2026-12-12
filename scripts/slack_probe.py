#!/usr/bin/env python3
"""
Zero-dependency Slack Socket Mode probe for #dot-station.
Logs raw events + inter-event timing to design ResponseAssembler.

Usage:
  SLACK_APP_TOKEN=xapp-... python3 scripts/slack_probe.py
"""
import base64
import json
import os
import socket
import ssl
import struct
import sys
import time
import urllib.parse
import urllib.request


def open_socket_mode_url(app_token: str) -> str:
    req = urllib.request.Request(
        "https://slack.com/api/apps.connections.open",
        data=b"",
        headers={
            "Authorization": f"Bearer {app_token}",
            "Content-Type": "application/x-www-form-urlencoded",
        },
        method="POST",
    )
    with urllib.request.urlopen(req, timeout=15) as resp:
        data = json.loads(resp.read().decode("utf-8"))
    if not data.get("ok"):
        raise RuntimeError(f"apps.connections.open failed: {data}")
    return data["url"]


def recv_exact(sock: ssl.SSLSocket, n: int) -> bytes:
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise EOFError("WebSocket closed")
        buf.extend(chunk)
    return bytes(buf)


def ws_connect(wss_url: str) -> ssl.SSLSocket:
    parsed = urllib.parse.urlparse(wss_url)
    host = parsed.hostname
    port = parsed.port or 443
    path = parsed.path + (f"?{parsed.query}" if parsed.query else "")

    raw = socket.create_connection((host, port), timeout=30)
    ctx = ssl.create_default_context()
    sock = ctx.wrap_socket(raw, server_hostname=host)

    key = base64.b64encode(os.urandom(16)).decode("ascii")
    handshake = (
        f"GET {path} HTTP/1.1\r\n"
        f"Host: {host}\r\n"
        f"Upgrade: websocket\r\n"
        f"Connection: Upgrade\r\n"
        f"Sec-WebSocket-Key: {key}\r\n"
        f"Sec-WebSocket-Version: 13\r\n\r\n"
    )
    sock.sendall(handshake.encode("ascii"))

    resp = b""
    while b"\r\n\r\n" not in resp:
        resp += sock.recv(4096)
    status_line = resp.split(b"\r\n", 1)[0].decode("ascii", errors="replace")
    if "101" not in status_line:
        raise RuntimeError(f"WebSocket handshake failed: {status_line}")
    sock.settimeout(None)
    return sock


def ws_send(sock: ssl.SSLSocket, opcode: int, payload: bytes) -> None:
    mask = os.urandom(4)
    header = bytearray([0x80 | opcode])
    length = len(payload)
    if length < 126:
        header.append(0x80 | length)
    elif length < 65536:
        header.append(0x80 | 126)
        header.extend(struct.pack("!H", length))
    else:
        header.append(0x80 | 127)
        header.extend(struct.pack("!Q", length))
    header.extend(mask)
    masked = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
    sock.sendall(bytes(header) + masked)


def ws_recv_frame(sock: ssl.SSLSocket):
    b1, b2 = recv_exact(sock, 2)
    opcode = b1 & 0x0F
    masked = bool(b2 & 0x80)
    length = b2 & 0x7F
    if length == 126:
        length = struct.unpack("!H", recv_exact(sock, 2))[0]
    elif length == 127:
        length = struct.unpack("!Q", recv_exact(sock, 8))[0]
    mask = recv_exact(sock, 4) if masked else None
    payload = recv_exact(sock, length)
    if mask:
        payload = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
    return opcode, payload


def main() -> None:
    app_token = os.environ.get("SLACK_APP_TOKEN", "").strip()
    if not app_token.startswith("xapp-"):
        print("Usage: SLACK_APP_TOKEN=xapp-... python3 scripts/slack_probe.py", file=sys.stderr)
        sys.exit(1)

    url = open_socket_mode_url(app_token)
    sock = ws_connect(url)
    print("Connected to Slack Socket Mode. Send a message to #dot-station and watch events...\n", flush=True)

    last_ts = time.monotonic()
    while True:
        opcode, payload = ws_recv_frame(sock)
        if opcode == 0x9:  # ping
            ws_send(sock, 0xA, payload)
            continue
        if opcode == 0x8:  # close
            print("WebSocket closed by server.", flush=True)
            break
        if opcode != 0x1:  # non-text
            continue

        now = time.monotonic()
        delta_ms = int((now - last_ts) * 1000)
        last_ts = now

        msg = json.loads(payload.decode("utf-8"))
        env_id = msg.get("envelope_id")
        if env_id:
            ws_send(sock, 0x1, json.dumps({"envelope_id": env_id}).encode("utf-8"))

        msg_type = msg.get("type")
        if msg_type != "events_api":
            print(f"[+{delta_ms}ms] SYSTEM type={msg_type}: {json.dumps(msg, ensure_ascii=False)}", flush=True)
            continue

        event = msg.get("payload", {}).get("event", {})
        inner = event.get("message", {}) if isinstance(event.get("message"), dict) else {}
        summary = {
            "delta_ms": delta_ms,
            "event_id": msg.get("payload", {}).get("event_id"),
            "type": event.get("type"),
            "subtype": event.get("subtype"),
            "channel": event.get("channel"),
            "user": event.get("user") or inner.get("user"),
            "bot_id": event.get("bot_id") or inner.get("bot_id"),
            "ts": event.get("ts"),
            "inner_ts": inner.get("ts"),
            "thread_ts": event.get("thread_ts") or inner.get("thread_ts"),
            "text": event.get("text") if event.get("text") is not None else inner.get("text"),
            "edited": inner.get("edited"),
            "metadata": event.get("metadata") or inner.get("metadata"),
        }
        print(json.dumps(summary, ensure_ascii=False), flush=True)


if __name__ == "__main__":
    main()
