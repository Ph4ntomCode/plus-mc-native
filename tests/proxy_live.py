#!/usr/bin/env python3
"""A minimal forwarding proxy, for the server to be tested *behind* (item 7).

`tests/proxy_forward_test.py` pins the proxy protocols from the client's side of
the wire: the raw client builds the forwarded handshake itself, which is the
format but not the traffic.  A real proxy terminates the client's connection,
writes the handshake the backend sees, and then relays the session; this module
is that proxy, small enough to read in one sitting:

  * ``bungeecord`` mode rewrites the handshake's server-address field to
    ``<host>\\0<client ip>\\0<uuid hex>[\\0<properties JSON>]`` -- the layout
    ``src/server/proxy.cpp`` parses (three or four NUL-separated fields) -- and
    then relays bytes in both directions;
  * ``velocity`` mode relays the client's own handshake and answers the
    backend's ``velocity:player_info`` Login Plugin Request with the signed blob
    (``[32-byte HMAC-SHA256][version][address][uuid][username][properties]``,
    the HMAC covering everything after itself), which is what
    ``server/proxy.cpp`` verifies.

Deliberately minimal: no compression handling past Set Compression, no
keep-alive, no reconnect, no plugin messages.  Its job is a second real TCP hop
with a real handshake rewrite -- not to be a product.  Used from
`tests/proxy_forward_test.py`; runnable by hand:

    python3 tests/proxy_live.py --backend-port 25565 --mode bungeecord --uuid aabb...
    python3 tests/proxy_live.py --backend-port 25565 --mode velocity --secret s3cret
"""
import argparse
import hashlib
import hmac
import socket
import struct
import sys
import threading
import time

# --- the protocol subset a proxy needs ---------------------------------------


def varint(value):
    out = bytearray()
    while True:
        byte = value & 0x7F
        value >>= 7
        if value:
            byte |= 0x80
        out.append(byte)
        if not value:
            return bytes(out)


def rd_varint(buf, i=0):
    value = 0
    for k in range(5):
        if i >= len(buf):
            raise ValueError("varint past end")
        byte = buf[i]
        value |= (byte & 0x7F) << (7 * k)
        i += 1
        if not (byte & 0x80):
            return value, i
    raise ValueError("varint too long")


def mc_string(text):
    raw = text.encode("utf-8")
    return varint(len(raw)) + raw


def rd_string(buf, i=0):
    length, i = rd_varint(buf, i)
    return buf[i:i + length].decode("utf-8"), i + length


def read_exact(sock, count):
    """Exactly `count` bytes, or raise EOFError/OSError: a relay cannot guess."""
    chunks = []
    while count:
        chunk = sock.recv(count)
        if not chunk:
            raise EOFError("peer closed")
        chunks.append(chunk)
        count -= len(chunk)
    return b"".join(chunks)


def read_packet(sock):
    """One uncompressed frame's payload (the varint length is consumed)."""
    length = 0
    for k in range(5):
        byte = read_exact(sock, 1)[0]
        length |= (byte & 0x7F) << (7 * k)
        if not (byte & 0x80):
            break
    else:
        raise ValueError("frame length is not a varint")
    return read_exact(sock, length)


def frame(payload):
    return varint(len(payload)) + payload


def parse_handshake(payload):
    """`(protocol, address, port, next_state)`; raises ValueError on a non-0x00."""
    packet_id, i = rd_varint(payload)
    if packet_id != 0x00:
        raise ValueError(f"first packet is 0x{packet_id:02x}, not a handshake")
    protocol, i = rd_varint(payload, i)
    address, i = rd_string(payload, i)
    port = struct.unpack(">H", payload[i:i + 2])[0]
    i += 2
    next_state, i = rd_varint(payload, i)
    return protocol, address, port, next_state


def build_handshake(protocol, address, port, next_state):
    return (varint(0) + varint(protocol) + mc_string(address)
            + struct.pack(">H", port) + varint(next_state))


def velocity_response(secret, address, player_uuid, username, props):
    """The `velocity:player_info` payload `server/proxy.cpp` verifies."""
    rest = varint(1) + mc_string(address) + player_uuid + mc_string(username)
    rest += varint(len(props))
    for name, value, signature in props:
        rest += mc_string(name) + mc_string(value)
        rest += (b"\x01" + mc_string(signature)) if signature else b"\x00"
    mac = hmac.new(secret.encode("utf-8"), rest, hashlib.sha256).digest()
    return mac + rest


class Proxy:
    """A listening proxy in front of `backend`, one thread per connection.

    `mode` is ``"bungeecord"`` or ``"velocity"``.  In legacy mode `uuid_hex` is
    the 32-char undashed UUID the proxy vouches for and `properties_json` is the
    game-profile array BungeeCord appends (optional).  In velocity mode `secret`
    is the shared secret, `uuid` is 16 raw bytes, `username` is the name the
    proxy authenticates, and `props` is a list of `(name, value, signature)`
    triples.  `client_address` overrides the forwarded client IP (default: the
    address the proxy really sees the client at).

    `split_handshake` writes the backend handshake in two TCP segments -- the
    first byte, a pause, then the rest -- so a backend that assumes one read per
    handshake is caught rather than excused.
    """

    def __init__(self, backend, mode="bungeecord", uuid_hex=None, properties_json=None,
                 secret=None, uuid=None, username=None, props=(), client_address=None,
                 split_handshake=False):
        self.backend = backend
        self.mode = mode
        self.uuid_hex = uuid_hex
        self.properties_json = properties_json
        self.secret = secret
        self.uuid = uuid
        self.username = username
        self.props = list(props)
        self.client_address = client_address
        self.split_handshake = split_handshake
        # How many connections really got the split write: the arm that asks for
        # it asserts this moved, so a split that silently took the other branch
        # cannot pass as coverage.
        self.splits = 0
        self.port = None
        self.address = "127.0.0.1"
        self._listener = None
        self._sockets = []
        self._lock = threading.Lock()
        self._closed = False

    # --- lifecycle -----------------------------------------------------------

    def start(self):
        """Bind, listen and accept in a thread; returns the listening port."""
        listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        listener.bind((self.address, 0))
        listener.listen(8)
        self._listener = listener
        self.port = listener.getsockname()[1]
        threading.Thread(target=self._accept_loop, daemon=True).start()
        return self.port

    def close(self):
        self._closed = True
        if self._listener is not None:
            try:
                self._listener.close()
            except OSError:
                pass
        with self._lock:
            for sock in self._sockets:
                try:
                    sock.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass
                try:
                    sock.close()
                except OSError:
                    pass
            self._sockets.clear()

    def _track(self, sock):
        with self._lock:
            self._sockets.append(sock)

    def _accept_loop(self):
        while not self._closed:
            try:
                conn, _ = self._listener.accept()
            except OSError:
                return
            conn.settimeout(15.0)
            threading.Thread(target=self._handle, args=(conn,), daemon=True).start()

    # --- one connection ------------------------------------------------------

    def _handle(self, client):
        backend = None
        try:
            payload = read_packet(client)
            protocol, address, port, next_state = parse_handshake(payload)
            backend = socket.create_connection(self.backend, timeout=15.0)
            backend.settimeout(15.0)
            self._track(backend)
            self._track(client)

            if self.mode == "bungeecord":
                client_ip = self.client_address or client.getpeername()[0]
                address += "\x00" + client_ip + "\x00" + self.uuid_hex
                if self.properties_json:
                    address += "\x00" + self.properties_json
                payload = build_handshake(protocol, address, port, next_state)

            out = frame(payload)
            if self.split_handshake and len(out) > 1:
                backend.sendall(out[:1])
                time.sleep(0.05)
                backend.sendall(out[1:])
                self.splits += 1
            else:
                backend.sendall(out)

            if self.mode == "velocity":
                # Login Start follows in its own frame; the proxy relays it and
                # keeps the name so it can answer the plugin request with the
                # identity it authenticated (which may differ from the client's
                # own claim -- that is the substitution under test).
                login_start = read_packet(client)
                backend.sendall(frame(login_start))
                observed = self._login_name(login_start)
                backend_to_client = threading.Thread(
                    target=self._login_phase, args=(backend, client, observed), daemon=True)
                backend_to_client.start()
                self._relay(client, backend)
                backend_to_client.join(timeout=15.0)
            else:
                up = threading.Thread(target=self._relay, args=(client, backend), daemon=True)
                up.start()
                self._relay(backend, client)
                up.join(timeout=15.0)
        except (OSError, EOFError, ValueError, struct.error):
            pass
        finally:
            for sock in (client, backend):
                if sock is not None:
                    try:
                        sock.close()
                    except OSError:
                        pass

    @staticmethod
    def _login_name(login_start):
        """Login Start's username (``[name][uuid]``), or "" if unreadable."""
        try:
            packet_id, i = rd_varint(login_start)
            if packet_id != 0x00:
                return ""
            name, _ = rd_string(login_start, i)
            return name
        except (ValueError, UnicodeDecodeError):
            return ""

    def _login_phase(self, backend, client, observed):
        """Backend -> client during login: answer the Velocity request, else relay.

        Once Login Success (0x02) or Set Compression (0x03) goes by, the exchange
        is past the one packet this proxy understands, so the rest of the session
        is relayed verbatim -- including anything compressed.
        """
        try:
            while True:
                payload = read_packet(backend)
                packet_id, i = rd_varint(payload)
                if packet_id == 0x04:  # Login Plugin Request
                    msg_id, i = rd_varint(payload, i)
                    channel, i = rd_string(payload, i)
                    if channel == "velocity:player_info":
                        name = self.username or observed
                        data = velocity_response(self.secret, self.client_address or "127.0.0.1",
                                                 self.uuid, name, self.props)
                        body = varint(msg_id) + b"\x01" + varint(len(data)) + data
                        backend.sendall(frame(varint(0x02) + body))
                        continue
                client.sendall(frame(payload))
                if packet_id in (0x00, 0x02, 0x03):
                    return
        except (OSError, EOFError, ValueError, struct.error):
            return
        finally:
            self._relay(backend, client)

    @staticmethod
    def _relay(src, dst):
        """Copy bytes until either end closes."""
        try:
            while True:
                data = src.recv(65536)
                if not data:
                    return
                dst.sendall(data)
        except OSError:
            return


# --- runnable by hand --------------------------------------------------------

def main():
    ap = argparse.ArgumentParser(description="a minimal forwarding proxy for plusmc")
    ap.add_argument("--backend-host", default="127.0.0.1")
    ap.add_argument("--backend-port", type=int, required=True)
    ap.add_argument("--mode", choices=("bungeecord", "velocity"), default="bungeecord")
    ap.add_argument("--uuid", required=True,
                    help="legacy: 32-char undashed hex; velocity: dashed or undashed")
    ap.add_argument("--properties-json", default=None,
                    help="legacy: the game-profile JSON array BungeeCord appends")
    ap.add_argument("--secret", default=None, help="velocity: the shared secret")
    ap.add_argument("--username", default=None, help="velocity: the authenticated name")
    ap.add_argument("--client-address", default=None,
                    help="the client IP the backend is told (default: the real peer)")
    ap.add_argument("--split-handshake", action="store_true",
                    help="write the backend handshake in two TCP segments")
    args = ap.parse_args()

    legacy = args.uuid.replace("-", "")
    if len(legacy) != 32:
        print("--uuid must be 16 bytes (32 hex chars, dashed or not)", file=sys.stderr)
        return 2
    if args.mode == "velocity" and not args.secret:
        print("--mode velocity needs --secret", file=sys.stderr)
        return 2

    proxy = Proxy((args.backend_host, args.backend_port), mode=args.mode,
                  uuid_hex=legacy, properties_json=args.properties_json,
                  secret=args.secret, uuid=bytes.fromhex(legacy),
                  username=args.username, client_address=args.client_address,
                  split_handshake=args.split_handshake)
    port = proxy.start()
    print(f"proxy: {args.mode} on 127.0.0.1:{port} -> "
          f"{args.backend_host}:{args.backend_port}", flush=True)
    try:
        while True:
            time.sleep(1.0)
    except KeyboardInterrupt:
        pass
    finally:
        proxy.close()
    return 0


if __name__ == "__main__":
    sys.exit(main() or 0)
