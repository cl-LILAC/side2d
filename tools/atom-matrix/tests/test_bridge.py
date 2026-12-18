import io
import unittest
from unittest.mock import Mock, patch

import atom


class Bridge(unittest.TestCase):
    def test_codes(self):
        d = atom.validate(atom.demo())
        model = atom.Transitions()
        rows = model.rows(d, 1)
        self.assertEqual(len(atom.visible(rows, "*")), 25)
        self.assertEqual([r[-1] for r in atom.visible(rows, "?")], ["Agent 4", "Agent 26"])
        self.assertEqual(len(atom.visible(rows, "B")), 14)
        d["agents"][0]["needs_input"] = True
        d["agents"][1]["state"] = "blocked"
        self.assertEqual([r[1] for r in model.rows(d, 2)[:2]], ["a", "a"])

    def test_transition(self):
        d = atom.demo()
        model = atom.Transitions()
        model.rows(d, 1)
        d["agents"][0]["state"] = "idle"
        d["agents"].reverse()
        self.assertEqual(model.rows(d, 2)[-1][1], "g")
        self.assertEqual(model.rows(d, 4)[-1][1], "g")
        self.assertEqual(model.rows(d, 5)[-1][1], "i")
        d["agents"][-1]["state"] = "working"
        model.rows(d, 6)
        d["agents"][-1]["state"] = "idle"
        d["agents"].append(d["agents"][-1])
        self.assertEqual(model.rows(d, 7)[-1][1], "i")

    def test_link(self):
        self.assertEqual(
            atom.packet(3, [("A", x) for x in "wwwiiu"] + [("C", x) for x in "iw"], False),
            b"S2000364LAwAwAwAiAiAuCiCw*216A\n",
        )
        rows = atom.Transitions().rows(atom.demo(), 1)
        wire = atom.packet(1, rows, True)
        self.assertNotIn(b"Agent", wire)
        self.assertNotIn(b"Demo", wire)
        self.assertNotIn(b"Example", wire)
        self.assertEqual(wire[8:9], b"P")

    def test_brightness(self):
        self.assertEqual(atom.packet(1, [], False, 80)[6:8], b"50")
        for invalid in (-1, 0, 101):
            with self.assertRaises(ValueError):
                atom.packet(0, [], False, invalid)

    def test_reject(self):
        for bad in (None, [], {}, {"hosts": [], "offline": 0, "agents": []}):
            with self.assertRaises(ValueError):
                atom.validate(bad)
        for k, v in [
            ("task", "a\nb"),
            ("host", "missing"),
            ("state", "other"),
            ("state", []),
            ("needs_input", "false"),
        ]:
            d = atom.demo()
            d["agents"][0][k] = v
            with self.assertRaises(ValueError):
                atom.validate(d)
        d = atom.demo()
        d["agents"] *= 10
        with self.assertRaises(ValueError):
            atom.validate(d)

    def test_hidden_duplicate(self):
        row = ["A", "a", "local", "same", "label"]
        rows = [row] * 26
        shown = atom.visible(rows, "*")
        self.assertEqual(list(atom.hidden_requests(rows, shown)), [row])

    def test_ack(self):
        p = Mock()
        data = b"A2 0004 * 0 0 2 16000 12 " + b"i" * 25 + b" " + b"010314" * 25 + b" 100\n"
        p.read_until.side_effect = [b"boot log\r\n", data.replace(b"0004", b"0003"), data]
        reply = atom.exchange(p, b"?\n", 4)
        self.assertEqual(reply["imu"], "BMI270")
        self.assertEqual(reply["brightness"], 100)
        self.assertEqual(reply["lights"], "i" * 25)
        p.read_until.side_effect = [data.replace(b"010314", b"FFFFFF")]
        with self.assertRaises(ValueError):
            atom.exchange(p, b"?\n", 4)

    def test_truncation(self):
        with patch("atom.socket.socket") as factory:
            sock = factory.return_value.__enter__.return_value
            sock.makefile.return_value = io.BytesIO(b'{"agents":[],"hosts":["pc"],"offline":0}')
            with self.assertRaisesRegex(ValueError, "truncated"):
                atom.read_activity("unused")
