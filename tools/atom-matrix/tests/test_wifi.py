import json
import os
import socket
import ssl
import tempfile
import threading
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

import atom
import atom_wifi as wifi


class Pairing(unittest.TestCase):
    def test_message(self):
        example = wifi.usb_message("10.0.0.7", 8789, b"x" * 32, b"test", b"example only")
        self.assertEqual(len(example), 278)
        self.assertTrue(example.startswith(b"P10A0000072255"))
        self.assertFalse(b"example" in example)
        for bad in ("0.0.0.0", "127.0.0.1", "::", "224.1.2.3", "8.8.8.8"):
            with self.assertRaises(ValueError):
                wifi.usb_message(bad, 8789, b"x" * 32, b"test", b"example only")
        for name, secret in ((b"X" * 33, b"valid-input"), (b"test", b"short"), (b"a\0", b"s" * 8)):
            with self.assertRaises(ValueError):
                wifi.usb_message("10.0.0.7", 8789, b"x" * 32, name, secret)

    def test_no_password_saved(self):
        with tempfile.TemporaryDirectory() as d:
            saved = Path(d) / "wifi.json"
            with (
                patch.object(wifi, "SAVED", saved),
                patch.object(wifi, "MODE", Path(d) / "mode"),
                patch.object(wifi, "listen"),
                patch.object(wifi, "server_context"),
                patch.object(wifi, "control", side_effect=[b"unpaired", b"saved"]),
            ):
                wifi.provision(Mock(), "10.0.0.7", 8789, b"test", b"example only")
                self.assertEqual(saved.stat().st_mode & 0o777, 0o600)
                self.assertEqual(set(json.loads(saved.read_text())), {"key", "bind", "port"})
                self.assertNotIn("example", saved.read_text())
                saved.chmod(0o644)
                with self.assertRaises(ValueError):
                    wifi.config()

    def test_auto_preserves_wifi(self):
        with (
            patch.object(atom, "preference", return_value="wifi") as mode,
            patch.object(wifi, "SAVED") as saved,
            patch.object(wifi, "Receiver") as receiver,
        ):
            saved.exists.return_value = True
            link = Mock()
            receiver.return_value.take.side_effect = [link, None]
            display = atom.Display(None)
            display.connect()
            mode.return_value = "auto"
            display.connect()
            self.assertIs(display.board, link)
            link.close.assert_not_called()
            receiver.return_value.close.assert_not_called()
            display.close()
            link.close.assert_called_once()

    def test_policy_failover(self):
        with (
            patch.object(atom, "preference", return_value="auto") as mode,
            patch.object(wifi, "SAVED") as saved,
            patch.object(wifi, "Receiver") as receiver,
            patch.object(atom, "open_board") as op,
            patch.object(atom, "exchange"),
            patch.object(atom.time, "sleep"),
        ):
            saved.exists.return_value = True
            recv = receiver.return_value
            link = Mock()
            recv.take.side_effect = [None, link, None, None]
            display = atom.Display("dummy")
            display.connect()
            self.assertEqual(display.transport, "usb")
            display.connect()
            op.return_value.close.assert_called_once()
            self.assertEqual(display.transport, "wifi")
            display.disconnect()
            link.close.assert_called_once()
            display.connect()
            self.assertEqual(display.transport, "usb")
            mode.return_value = "wifi"
            with self.assertRaises(ConnectionError):
                display.connect()
            self.assertIsNone(display.board)
            self.assertEqual(op.call_count, 2)
            display.close()


@unittest.skipUnless(getattr(ssl, "HAS_PSK", False), "TLS PSK support required")
class AuthenticatedLink(unittest.TestCase):
    def try_link(self, good):
        key = os.urandom(32)
        server = wifi.server_context(key)
        client = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        client.check_hostname = False
        client.verify_mode = ssl.CERT_NONE  # PSK-only test peer, no certificates
        client.maximum_version = client.minimum_version = ssl.TLSVersion.TLSv1_2
        client.set_ciphers(wifi.CIPHER)
        client.set_psk_client_callback(
            lambda hint: (wifi.IDENTITY, key if good else os.urandom(32))
        )
        received = []
        a, b = socket.socketpair()
        a.settimeout(2)
        b.settimeout(2)

        def receive():
            try:
                with server.wrap_socket(a, server_side=True) as peer:
                    received.append(peer.recv(40))
            except ssl.SSLError:
                received.append(None)

        worker = threading.Thread(target=receive)
        worker.start()
        try:
            with client.wrap_socket(b) as link:
                self.assertTrue(good)
                self.assertEqual(link.cipher()[0], wifi.CIPHER)
                link.sendall(b"test")
        except ssl.SSLError:
            self.assertFalse(good)
        finally:
            worker.join(3)
            a.close()
            b.close()
        self.assertEqual(received, [b"test" if good else None])

    def test_authenticated(self):
        self.try_link(True)

    def test_mismatched(self):
        self.try_link(False)
