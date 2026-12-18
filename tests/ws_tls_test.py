"""Isolated TLS, parallel WS listener, idle liveness and revocation checks."""
from pathlib import Path
import os
import json
import socket
import ssl
import subprocess
import sys
import tempfile

from phase3_auth_mesh_test import (WsClient, clean_env, free_tcp_port,
                                   start_daemon, stop_proc, wait_for_tcp)


def identity(root, prefix):
    key = root / (prefix + ".key")
    cert = root / (prefix + ".crt")
    subprocess.run(["openssl", "req", "-config", os.devnull, "-x509", "-days", "1",
                    "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256",
                    "-nodes", "-keyout", key, "-out", cert,
                    "-subj", "/CN=not-a-route", "-addext",
                    "subjectAltName=DNS:localhost,IP:127.0.0.1",
                    "-addext", "extendedKeyUsage=serverAuth"],
                   check=True, capture_output=True, timeout=10)
    key.chmod(0o600)
    return cert, key


def run(binary, root):
    sock = root / "daemon.sock"
    ws = root / "ws.sock"
    state = root / "state"
    cert, key = identity(root, "local")
    _, wrong = identity(root, "different")
    addr = "127.0.0.1"
    env = clean_env({"HOME": str(root), "XDG_CONFIG_HOME": str(root)})
    port, secure = free_tcp_port(), free_tcp_port()
    while secure == port:
        secure = free_tcp_port()
    plain = ["--ws-v2-listen", f"{addr}:{port}"]
    extra = ["--ws-v2-tls-listen", f"{addr}:{secure}", "--ws-v2-tls-cert", cert]

    # A configuration error cannot turn the requested listener into HTTP.
    public_key = root / "permissive.key"
    public_key.write_bytes(key.read_bytes())
    public_key.chmod(0o644)
    link = root / "link"
    link.symlink_to(key)
    for bad in ([], ["--ws-v2-tls-key", root / "absent"], ["--ws-v2-tls-key", wrong],
                ["--ws-v2-tls-key", public_key], ["--ws-v2-tls-key", link]):
        result = subprocess.run([binary, "--socket", sock, "--state-dir", state,
                                 *plain, *extra, *bad], env=env, capture_output=True, timeout=5)
        assert result.returncode > 0
        assert b"BEGIN PRIVATE" not in result.stderr

    context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    context.load_verify_locations(cafile=str(cert))
    context.hostname_checks_common_name = False
    proc = start_daemon(binary, sock, state, [*plain, *extra, "--ws-v2-tls-key", key,
                                             "--ws-v2-idle-ping-ms", "600"], env)
    clients = []
    try:
        wait_for_tcp(secure)
        admin = WsClient(unix_path=ws)
        clients.append(admin)
        listeners = admin.recv_json()["listeners"]
        assert {row["address"]: row["tls"] for row in listeners} == {
            f"{addr}:{port}": False, f"{addr}:{secure}": True}
        # No request is emitted before the TLS handshake succeeds.
        for ctx, name in ((context, "not-a-route"), (context, "127.0.0.2"),
                          (ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT), addr)):
            try:
                WsClient(tcp_port=secure, tls=ctx, hostname=name)
            except ssl.SSLCertVerificationError:
                continue
            raise AssertionError("unexpectedly trusted wrong identity")
        with socket.create_connection((addr, secure), timeout=2) as raw:
            raw.sendall(b"GET /v2 HTTP/1.1\r\nHost: localhost\r\n\r\n")
            try:
                assert not raw.recv(128).startswith(b"HTTP")
            except ConnectionResetError:
                pass
        no_token = WsClient(tcp_port=secure, tls=context)
        assert no_token.status == 401
        no_token.close()
        grant = admin.call("token.issue", {"label": "fixture",
                          "scopes": "workspace:read,term:meta,term:read,fleet:read"})
        assert grant["ok"]
        record = grant["payload"]
        active = []
        for endpoint, tls, name in ((port, None, addr), (secure, context, "localhost"),
                                    (secure, context, addr)):
            client = WsClient(tcp_port=endpoint, tls=tls, hostname=name, bearer=record["token"])
            clients.append(client)
            assert client.status == 101
            if tls:
                assert client.sock.version() == "TLSv1.3"
            welcome = client.recv_json()
            assert welcome["type"] == "welcome" and "listeners" not in welcome
            assert client.call("ping")["ok"] and client.call("terminal.list")["ok"]
            assert client.call("terminal.create")["error"]["code"] == "permission_denied"
            active.append(client)
        assert admin.call("token.revoke", {"token_id": record["token_id"]})["ok"]
        for client in active:
            assert client.recv_json(timeout=3).get("code") == 1008
            client.close()
        denied = WsClient(tcp_port=secure, tls=context, bearer=record["token"])
        assert denied.status == 401
        denied.close()

        record = admin.call("token.issue", {"label": "idle", "scopes": "workspace:read"})["payload"]
        live = WsClient(tcp_port=secure, tls=context, bearer=record["token"])
        clients.append(live)
        live.recv_json()
        assert live.recv_frame(timeout=3) == (9, b"")
        live.send_frame(10, b"")
        assert live.call("ping")["ok"]
        assert live.recv_frame(timeout=3) == (9, b"")
        # A silent peer times out while a local operator stays connected.
        live.sock.settimeout(3)
        assert live.sock.recv(64) == b""
        assert admin.call("ping")["ok"]
    finally:
        for client in clients:
            client.close()
        stop_proc(proc)
    # A service opt-in works after rollback/restart. The same environment
    # cannot add a TCP listener to a Unix-only test instance.
    env.update(SIDE2_WS_V2_TLS_LISTEN=f"{addr}:{secure}",
               SIDE2_WS_V2_TLS_CERT=str(cert), SIDE2_WS_V2_TLS_KEY=str(key))
    for opts, expected in ((plain, 2), ([], 0)):
        proc = start_daemon(binary, sock, state, opts, env)
        try:
            admin = WsClient(unix_path=ws)
            assert len(admin.recv_json()["listeners"]) == expected
            admin.close()
        finally:
            stop_proc(proc)


    # The per-host installation enables WSS in place on BOTH original
    # ports. The key never belongs to the client or mesh trust database.
    env = clean_env({"HOME": str(root), "XDG_CONFIG_HOME": str(root)})
    ctl = binary.with_name("side2ctl")
    legacy = root / "phone"
    legacy.write_text(os.urandom(32).hex())
    legacy.chmod(0o600)
    bridge_args = [ctl, "--socket", sock, "ws-serve", "--token-file", legacy,
                   "--state-dir", state, "--listen"]
    for cmd in ([binary, "--socket", sock, "--state-dir", state, "--ws-v2-listen"],
                bridge_args):
        result = subprocess.run([*cmd, "0.0.0.0:0"], env=env, capture_output=True, timeout=5)
        assert result.returncode > 0 and b"require WSS" in result.stderr
    installed = root / "side2/wss"
    installed.mkdir(mode=0o700, parents=True)
    (installed / "chain.pem").write_bytes(cert.read_bytes())
    for cmd in ([binary, "--socket", sock, "--state-dir", state, "--ws-v2-listen"],
                bridge_args):
        result = subprocess.run([*cmd, f"{addr}:{port}"], env=env,
                                capture_output=True, timeout=5)
        assert result.returncode > 0 and b"private key" in result.stderr
    (installed / "key.pem").write_bytes(key.read_bytes())
    (installed / "key.pem").chmod(0o600)
    proc = start_daemon(binary, sock, state, plain, env)
    bridge = None
    try:
        wait_for_tcp(port)  # A rejected configuration may leave stale Unix socket names.
        admin = WsClient(unix_path=ws)
        assert admin.recv_json()["listeners"] == [{"address": f"{addr}:{port}", "tls": True}]
        record = admin.call("token.issue", {"label": "wss", "scopes": "workspace:read"})["payload"]
        admin.close()
        peer = WsClient(tcp_port=port, tls=context, bearer=record["token"])
        assert peer.status == 101 and peer.recv_json()["type"] == "welcome"
        assert peer.call("ping")["ok"]
        peer.close()
        bridge = subprocess.Popen([*bridge_args, f"{addr}:{secure}", "--fleet"],
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
        wait_for_tcp(secure)
        report = subprocess.check_output(
            [binary, "doctor", "--ws-socket", ws, "--json"], env=env,
            timeout=10, text=True)
        assert record["token"] not in report and legacy.read_text().strip() not in report
        info = json.loads(report)
        assert info["listeners"] == [{"address": f"{addr}:{port}", "tls": True}]
        assert info["credentials"]["active"] >= 1 and info["mesh_pins"]["active"] == 0
        assert info["recovery"]["pending"] == 0
        assert info["v1_local_same_binary"]["matching_processes"] >= 1
        for tcp in (port, secure):
            with socket.create_connection((addr, tcp), timeout=2) as raw:
                raw.sendall(b"GET /v1 HTTP/1.1\r\nHost: localhost\r\n\r\n")
                try:
                    assert not raw.recv(128).startswith(b"HTTP")
                except ConnectionResetError:
                    pass
        for token, status in ((None, 401), (record["token"], 401), (legacy.read_text(), 101)):
            phone = WsClient(tcp_port=secure, tls=context, path="/v1",
                             protocol="side2.phone.v1", bearer=token)
            try:
                assert phone.status == status
                if status == 101:
                    assert phone.sock.version() == "TLSv1.3"
                    assert phone.recv_json()["type"] == "welcome"
                    assert phone.call("ping")["ok"]
                    legacy.write_text(os.urandom(32).hex())
                    assert phone.recv_json(timeout=3).get("code") == 1008
            finally:
                phone.close()
    finally:
        stop_proc(bridge)
        stop_proc(proc)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="side2-wss-") as path:
        run(Path(sys.argv[1]).resolve(), Path(path))
    print("ws_tls_test: verified TLS 1.3, identity, fail-closed keys, grants, revocation and liveness")
