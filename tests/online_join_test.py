#!/usr/bin/env python3
"""Online-mode login integration test for +MC (protocol 776 / 26.2).

Spawns a fake Yggdrasil session server (plain HTTP via PLUSMC_AUTH_URL) and a
plusmc instance in --online-mode, then acts as a raw Minecraft client that
speaks the full encryption handshake:

  1. premium join: Login Start -> Encryption Request -> Encryption Response
     (RSA-encrypted shared secret + verify token) -> AES/CFB8 stream -> Set
     Compression + Login Success with the Mojang profile -> configuration ->
     play. The fake server's hasJoined is queried with the correct server hash.
  2. bad verify token: the connection is closed silently (vanilla behaviour).
  3. not-joined player: hasJoined returns 204, the client receives an
     *encrypted* Login Disconnect ("Failed to verify username!").

Requires the python 'cryptography' package for client-side RSA + AES/CFB8
(the vanilla client would otherwise do this). Skips when it is unavailable.

Usage: online_join_test.py /path/to/plusmc
"""
import base64
import http.server
import json
import os
import pathlib
import re
import socket
import struct
import subprocess
import sys
import threading
import time
import zlib

import join_test as JT  # login/config decoding helpers (same dir)

try:
    from cryptography.hazmat.primitives import serialization
    from cryptography.hazmat.primitives.asymmetric import padding
    from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
    HAVE_CRYPTO = True
except ImportError:  # pragma: no cover - environment dependent
    HAVE_CRYPTO = False

BIN = pathlib.Path(sys.argv[1]).resolve()
HOST = "127.0.0.1"
PROTO = 776
PREMIUM_UUID = "069a79f4-44e9-4726-a5be-fca90e38aaf5"


def varint(n: int) -> bytes:
    out = bytearray()
    while True:
        b = n & 0x7F
        n >>= 7
        if n:
            b |= 0x80
        out.append(b)
        if not n:
            return bytes(out)


def rd_varint(b: bytes, i: int = 0):
    v = 0
    for k in range(5):
        byte = b[i]
        v |= (byte & 0x7F) << (7 * k)
        i += 1
        if not (byte & 0x80):
            return v, i
    raise ValueError("bad varint")


def rd_string(b: bytes, i: int = 0):
    ln, i = rd_varint(b, i)
    return b[i:i + ln].decode("utf-8"), i + ln


def make_frame(payload: bytes, threshold: int) -> bytes:
    if threshold < 0:
        return varint(len(payload)) + payload
    if len(payload) < threshold:
        body = varint(0) + payload
    else:
        body = varint(len(payload)) + zlib.compress(payload)
    return varint(len(body)) + body


# ---------------------------------------------------------------------------
# Fake Yggdrasil session server
# ---------------------------------------------------------------------------

def fake_profile(name: str):
    texture_value = base64.b64encode(
        json.dumps({"timestamp": 0, "profileId": PREMIUM_UUID.replace("-", ""),
                    "profileName": name, "textures": {}}).encode()).decode()
    return {"id": PREMIUM_UUID.replace("-", ""), "name": name,
            "properties": [{"name": "textures", "value": texture_value,
                            "signature": base64.b64encode(b"fake-sig").decode()}]}


class FakeSessionServer:
    """Serves /session/minecraft/hasJoined: 200 for the premium name, else 204."""

    def __init__(self):
        self.requests = []
        handler = self._make_handler()
        self.httpd = http.server.ThreadingHTTPServer((HOST, 0), handler)
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)

    @property
    def port(self):
        return self.httpd.server_address[1]

    def _make_handler(self):
        owner = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                owner.requests.append(self.path)
                if "PremiumBob" in self.path:
                    body = json.dumps(fake_profile("PremiumBob")).encode()
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(body)))
                    self.end_headers()
                    self.wfile.write(body)
                else:
                    self.send_response(204)
                    self.send_header("Content-Length", "0")
                    self.end_headers()

            def log_message(self, *args):  # silence
                pass

        return Handler

    def start(self):
        self.thread.start()

    def stop(self):
        self.httpd.shutdown()
        self.httpd.server_close()


# ---------------------------------------------------------------------------
# Encryption-capable raw client
# ---------------------------------------------------------------------------

class Enc:
    """AES-128-CFB8 with the secret as both key and IV; state persists."""

    def __init__(self, secret: bytes):
        self._dec = Cipher(algorithms.AES(secret), modes.CFB8(secret)).decryptor()
        self._enc = Cipher(algorithms.AES(secret), modes.CFB8(secret)).encryptor()

    def decrypt(self, data: bytes) -> bytes:
        return self._dec.update(data)

    def encrypt(self, data: bytes) -> bytes:
        return self._enc.update(data)


class Client:
    def __init__(self, name: str, port: int):
        self.name = name
        self.sock = socket.create_connection((HOST, port), timeout=10)
        self.sock.settimeout(10)
        self.threshold = -1
        self.enc = None
        self._plain = b""

    def _feed(self, n: int) -> bytes:
        while len(self._plain) < n:
            raw = self.sock.recv(65536)
            if not raw:
                raise EOFError("connection closed")
            data = self.enc.decrypt(raw) if self.enc else raw
            self._plain += data
        out, self._plain = self._plain[:n], self._plain[n:]
        return out

    def _read_varint(self):
        raw = b""
        for _ in range(5):
            raw += self._feed(1)
            if not (raw[-1] & 0x80):
                v, _ = rd_varint(raw)
                return v
        raise ValueError("varint too long")

    def send_pkt(self, pkt_id: int, body: bytes = b""):
        frame = make_frame(varint(pkt_id) + body, self.threshold)
        if self.enc:
            frame = self.enc.encrypt(frame)
        self.sock.sendall(frame)

    def read_pkt(self):
        ln = self._read_varint()
        if self.threshold < 0:
            data = self._feed(ln)
        else:
            dl = self._read_varint()
            data = self._feed(ln - len(varint(dl)))
            if dl != 0:
                data = zlib.decompress(data)
        pid, off = rd_varint(data)
        return pid, data[off:]

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


class EncryptedClient(Client):
    def enable_encryption(self, secret: bytes):
        self.enc = Enc(secret)


def handshake_and_login_start(client: Client):
    hs = (varint(0) + varint(PROTO) + varint(len(HOST)) + HOST.encode() +
          struct.pack(">H", 0) + varint(2))
    client.sock.sendall(make_frame(hs, -1))
    client.send_pkt(0x00, varint(len(client.name)) + client.name.encode() + b"\x00" * 16)


def expect_encryption_request(client: EncryptedClient):
    pid, body = client.read_pkt()
    assert pid == 0x01, f"expected Encryption Request, got 0x{pid:02x}"
    i = 0
    server_id, i = rd_string(body, i)
    (pk_len, i) = rd_varint(body, i)
    pub_der = body[i:i + pk_len]
    i += pk_len
    (tok_len, i) = rd_varint(body, i)
    token = body[i:i + tok_len]
    i += tok_len
    assert server_id == "" and body[i] in (0, 1)
    return pub_der, token


def send_encryption_response(client: EncryptedClient, pub_der: bytes, token: bytes) -> bytes:
    pub = serialization.load_der_public_key(pub_der)
    secret = b"\x5e" * 16  # fixed secret makes failures reproducible
    ct_secret = pub.encrypt(secret, padding.PKCS1v15())
    ct_token = pub.encrypt(token, padding.PKCS1v15())
    client.send_pkt(0x01, varint(len(ct_secret)) + ct_secret + varint(len(ct_token)) + ct_token)
    client.enable_encryption(secret)
    return secret


def finish_login(client: Client) -> tuple:
    """After encryption is on (or not), finish login and return (uuid, name, nprops)."""
    saw_compression = False
    while True:
        pid, body = client.read_pkt()
        if pid == 0x03:  # Set Compression
            threshold, _ = rd_varint(body)
            client.threshold = threshold
            saw_compression = True
        elif pid == 0x02:  # Login Success
            u = body[:16]
            name, i = rd_string(body, 16)
            (nprops, i) = rd_varint(body, i)
            for _ in range(nprops):
                pn, i = rd_string(body, i)
                pv, i = rd_string(body, i)
                has_sig = body[i]
                i += 1
                if has_sig:
                    _, i = rd_string(body, i)
            client.send_pkt(0x03)  # login acknowledged
            return u, name, nprops, saw_compression
        elif pid == 0x00:  # Login Disconnect
            msg, _ = rd_string(body)
            raise AssertionError(f"login rejected: {msg}")
        else:
            raise AssertionError(f"unexpected login packet 0x{pid:02x}")


def decode_add_properties(body: bytes):
    """Parses a Player Info Update (0x46) body and returns [(name, [(prop_name,
    value, has_signature, signature), ...]), ...] for its add-player actions."""
    actions = body[0]
    count, i = rd_varint(body, 1)
    out = []
    for _ in range(count):
        i += 16  # uuid
        if actions & 0x01:
            name, i = rd_string(body, i)
            nprops, i = rd_varint(body, i)
            props = []
            for _ in range(nprops):
                pn, i = rd_string(body, i)
                pv, i = rd_string(body, i)
                has = body[i]
                i += 1
                ps = ""
                if has:
                    ps, i = rd_string(body, i)
                props.append((pn, pv, has, ps))
            out.append((name, props))
        # skip the remaining per-action payloads (masks in wiki order)
        if actions & 0x02:
            i += 1
        if actions & 0x04:
            _, i = rd_varint(body, i)
        if actions & 0x08:
            i += 1
        if actions & 0x10:
            _, i = rd_varint(body, i)
        if actions & 0x20:
            i += 1
            if body[i - 1]:
                ln, i = rd_varint(body, i)
                i += ln
        if actions & 0x40:
            _, i = rd_varint(body, i)
        if actions & 0x80:
            i += 1
    return out


def enter_play(client: Client):
    """Runs configuration and consumes play packets until Join Game (0x31)."""
    flags = {"packs": False, "registry": 0, "tags": False}
    while True:
        pid, body = client.read_pkt()
        if pid == 0x01:
            ch, i = rd_string(body)
            assert ch == "minecraft:brand"
            # BrandPayload body is writeUtf: [varint length][UTF-8]. Decode the
            # whole thing so a raw brand (which the client reads as a bogus
            # string length) fails here instead of on a real client.
            brand, i = rd_string(body, i)
            assert brand and i == len(body), f"bad brand payload: {body.hex()}"
        elif pid == 0x0C:
            nfeat, i = rd_varint(body)
            feats = []
            for _ in range(nfeat):
                feat, i = rd_string(body, i)
                feats.append(feat)
            assert "minecraft:vanilla" in feats, f"feature flags: {feats}"
            assert i == len(body), f"feature flags: {len(body) - i} trailing byte(s)"
        elif pid == 0x0E:  # known packs -> echo
            npacks, i = rd_varint(body)
            packs = []
            for _ in range(npacks):
                ns, i = rd_string(body, i)
                pk, i = rd_string(body, i)
                ver, i = rd_string(body, i)
                packs.append((ns, pk, ver))
            out = varint(len(packs))
            for ns, pk, ver in packs:
                out += (varint(len(ns)) + ns.encode() + varint(len(pk)) + pk.encode() +
                        varint(len(ver)) + ver.encode())
            client.send_pkt(0x07, out)
            flags["packs"] = True
        elif pid == 0x07:
            flags["registry"] += 1
        elif pid == 0x0D:
            flags["tags"] = len(body) > 100
        elif pid == 0x03:  # Finish Configuration
            client.send_pkt(0x03)
        elif pid == 0x31:  # Join Game
            # The server just authenticated us through Yggdrasil, so Login's
            # online-mode byte (vanilla: server.usesAuthentication()) must say
            # so. It used to be a hardcoded 0, so the client was told it was on
            # an offline server right after being authenticated.
            info = JT.decode_login_body(body)
            assert info["online_mode"] == 1, (
                f"premium join: login online-mode byte is {info['online_mode']}, "
                "expected 1")
            assert info["enforces_secure_chat"] == 0, info
            assert info["entity_id"] > 0 and info["chunk_radius"] > 0, info
            flags["login"] = info
            return flags
        elif pid == 0x20:
            raise AssertionError("play disconnect during join")
        # chunk batches, spawn position, abilities, ... are ignored


def premium_join(port: int) -> tuple:
    c = EncryptedClient("PremiumBob", port)
    handshake_and_login_start(c)
    pub_der, token = expect_encryption_request(c)
    secret = send_encryption_response(c, pub_der, token)
    uuid_raw, name, nprops, comp = finish_login(c)
    flags = enter_play(c)
    # Presence: the joining player receives its own tab entry (0x46) after the
    # chunk batch; online mode must carry the hasJoined "textures" property so
    # a real client can render the skin.
    # Budget for the whole spawn burst plus slack: the tab entry arrives after
    # it, and the burst covers the full advertised view distance.
    textures = None
    for _ in range(2000):
        pid, body = c.read_pkt()
        if pid == 0x2C:
            c.send_pkt(0x1C, body[:8])  # ack keep-alive
            continue
        if pid == 0x46:
            for pname, props in decode_add_properties(body):
                for pn, pv, has, ps in props:
                    if pn == "textures":
                        textures = (pv, has, ps)
        if textures:
            break
    assert textures, "premium join: own tab entry did not carry the textures property"
    fake_tex = fake_profile("PremiumBob")["properties"][0]
    assert textures == (fake_tex["value"], True, fake_tex["signature"]), \
        f"textures property mismatch: {textures[:2]}..."
    print("premium join: textures property relayed in tab entry")
    c.close()
    return uuid_raw, name, nprops, comp, flags, pub_der, secret


def mc_hexdigest(secret: bytes, pub_der: bytes) -> str:
    """Reference implementation of the Java-style signed SHA-1 hexdigest."""
    import hashlib

    d = hashlib.sha1(b"" + secret + pub_der).digest()
    value = int.from_bytes(d, "big", signed=True)
    return ("-" + format(-value, "x")) if value < 0 else format(value, "x")


def bad_token_join(port: int):
    c = EncryptedClient("BadToken", port)
    handshake_and_login_start(c)
    pub_der, token = expect_encryption_request(c)
    pub = serialization.load_der_public_key(pub_der)
    secret = b"\x99" * 16
    ct_secret = pub.encrypt(secret, padding.PKCS1v15())
    ct_token = pub.encrypt(b"\x00" * len(token), padding.PKCS1v15())  # wrong token
    c.send_pkt(0x01, varint(len(ct_secret)) + ct_secret + varint(len(ct_token)) + ct_token)
    c.enable_encryption(secret)
    try:
        c.read_pkt()  # server must close without sending anything
        raise AssertionError("server did not close on a bad verify token")
    except EOFError:
        pass
    finally:
        c.close()


def not_joined(port: int) -> str:
    c = EncryptedClient("NotJoined", port)
    handshake_and_login_start(c)
    pub_der, token = expect_encryption_request(c)
    send_encryption_response(c, pub_der, token)
    pid, body = c.read_pkt()
    assert pid == 0x00, f"expected an encrypted Login Disconnect, got 0x{pid:02x}"
    msg, _ = rd_string(body)
    text = json.loads(msg)["text"]
    c.close()
    return text


def wait_for_listen_line(proc, deadline):
    assert proc.stdout is not None
    while time.time() < deadline:
        line = proc.stdout.readline()
        if not line:
            if proc.poll() is not None:
                raise AssertionError("plusmc exited before listening")
            continue
        m = re.search(rb"listening on [\d.]+:(\d+)", line)
        if m:
            return int(m.group(1))
    raise AssertionError("plusmc did not report a listening port in time")


def main() -> None:
    if not HAVE_CRYPTO:
        print("SKIP: python 'cryptography' not importable")
        return
    data_root = pathlib.Path(__file__).resolve().parent.parent / "data" / "vanilla"
    assert data_root.is_dir(), "no data/vanilla extraction present; run tools/vanilla-data"

    fake = FakeSessionServer()
    fake.start()
    env = dict(os.environ)
    env["PLUSMC_AUTH_URL"] = f"http://{HOST}:{fake.port}/session/minecraft/hasJoined"
    # --view-distance 1 keeps the spawn burst at 3x3: this test is about the
    # premium auth/encryption path, not chunk volume (world_join_test covers
    # the full-radius burst).
    proc = subprocess.Popen(
        [str(BIN), "--host", HOST, "--port", "0", "--online-mode", "--view-distance", "1",
         "--data", str(data_root)],
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        env=env,
    )
    try:
        port = wait_for_listen_line(proc, time.time() + 15)
        deadline = time.time() + 10
        while True:
            try:
                s = socket.create_connection((HOST, port), timeout=3)
                s.close()
                break
            except OSError:
                if proc.poll() is not None:
                    raise AssertionError("plusmc exited early")
                if time.time() > deadline:
                    raise AssertionError("could not reach plusmc")
                time.sleep(0.05)

        uuid_raw, name, nprops, comp, flags, pub_der, secret = premium_join(port)
        expected = bytes.fromhex("069a79f444e94726a5befca90e38aaf5")
        assert uuid_raw == expected, f"uuid {uuid_raw.hex()} != Mojang profile uuid"
        assert name == "PremiumBob" and nprops >= 1, (name, nprops)
        assert comp and flags["packs"] and flags["registry"] >= 20 and flags["tags"]
        print("premium join: OK (encrypted login -> config -> play)")

        bad_token_join(port)
        print("bad verify token: OK (silently closed)")

        reason = not_joined(port)
        assert "Failed to verify username!" in reason, reason
        print("not-joined player: OK (encrypted disconnect: \"", reason, "\")")

        # The fake server must have seen a hasJoined query carrying the auth
        # digest. Cross-check the digest against an independent Python
        # implementation of the Java-style signed hex SHA-1.
        hits = [p for p in fake.requests if "PremiumBob" in p and "serverId=" in p]
        assert len(hits) == 1, f"expected one hasJoined hit, saw {fake.requests}"
        assert "username=PremiumBob" in hits[0]
        import urllib.parse

        sent_hash = urllib.parse.parse_qs(hits[0].split("?", 1)[1])["serverId"][0]
        expect_hash = mc_hexdigest(secret, pub_der)
        assert sent_hash == expect_hash, f"digest {sent_hash} != reference {expect_hash}"
        print("hasJoined digest: OK (", sent_hash[:24], "...)")

        proc.terminate()
        rc = proc.wait(timeout=5)
        assert rc == 0, f"expected clean exit on SIGTERM, got {rc}"
        print("graceful shutdown: OK")
    except BaseException:
        if proc.poll() is None:
            proc.kill()
            proc.wait()
        raise
    finally:
        fake.stop()

    print("PASS")


if __name__ == "__main__":
    main()
