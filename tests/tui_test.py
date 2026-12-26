"""Integration test for `side2d tui` / `side2d ui --tui` over a real PTY."""
import fcntl
import os
from pathlib import Path
import pty
import select
import signal
import struct
import subprocess
import sys
import tempfile
import termios
import time


def wait_sock(sock, timeout=5.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if sock.exists():
            return
        time.sleep(0.01)
    raise AssertionError(f"daemon socket did not appear: {sock}")


def run_ctl(ctl, sock, *args):
    res = subprocess.run(
        [str(ctl), "--socket", str(sock), *map(str, args)],
        capture_output=True,
        text=True,
        timeout=10,
        check=True,
    )
    return res.stdout.strip()


def read_until(fd, needle, buf, timeout=4.0, start=0):
    deadline = time.monotonic() + timeout
    while needle not in buf[start:] and time.monotonic() < deadline:
        r, _, _ = select.select([fd], [], [], 0.05)
        if r:
            try:
                chunk = os.read(fd, 65536)
            except OSError:
                break
            if not chunk:
                break
            buf += chunk.decode("utf-8", errors="replace")
    assert needle in buf[start:], f"did not observe {needle!r} in TUI output (len={len(buf)}):\n{buf[-600:]}"
    return buf


def run(daemon_path):
    daemon = Path(daemon_path).resolve()
    ctl = daemon.with_name("side2ctl")

    # 1. Help flags work via both `side2d tui --help` and `side2d ui --tui --help`
    for args in (["tui", "--help"], ["ui", "--tui", "--help"]):
        h = subprocess.run([str(daemon), *args], capture_output=True, text=True, timeout=5, check=True)
        assert "SIDE2 Console TUI" in h.stdout, h.stdout

    with tempfile.TemporaryDirectory(prefix="side2-tui-test-") as td:
        tmp = Path(td).resolve()
        sock = tmp / "run/side2d.sock"
        state = tmp / "state"
        env = dict(os.environ, SIDE2_NO_HOLDERS="1")
        proc = subprocess.Popen(
            [str(daemon), "--socket", str(sock), "--state-dir", str(state)],
            cwd=tmp,
            env=env,
        )
        try:
            wait_sock(sock)
            sp1 = int(run_ctl(ctl, sock, "space", "new", "console-alpha", "--cwd", str(tmp)))
            run_ctl(
                ctl, sock, "tab", "new", "--space", sp1, "--title", "AlphaTab", "--cwd", str(tmp),
                "--cmd", "/bin/sh", "-c",
                "printf 'TUI_ALPHA_READY\\n'; while IFS= read -r line; do printf 'ECHO:%s\\n' \"$line\"; done"
            )
            run_ctl(
                ctl, sock, "tab", "new", "--space", sp1, "--title", "BetaTab", "--cwd", str(tmp),
                "--cmd", "/bin/sh", "-c",
                "i=1; while [ $i -le 600 ]; do echo LINE_$i; i=$((i+1)); done; "
                "printf 'TUI_BETA_READY\\n'; sleep 30"
            )
            # Re-create/select so AlphaTab & BetaTab both exist; find AlphaTab's session_id
            terms = run_ctl(ctl, sock, "term-list")
            sids = [int(line.split()[0]) for line in terms.splitlines() if line.strip()]
            assert len(sids) == 2, terms

            # An explicit peer and session must never select a local PTY on a bind error.
            for flags in ([], ["--readonly"]):
                result = subprocess.run(
                    [daemon, "tui", "--socket", sock, "--host", "missing-tui-peer",
                     "--session", str(sids[0]), *flags],
                    input=b"\x1dd", capture_output=True, timeout=6, env=env,
                )
                assert result.returncode == 1, result
                assert b"unknown fleet peer" in result.stderr, result
                assert not result.stdout, result
                assert run_ctl(ctl, sock, "term-list") == terms

            # 2. Launch `side2d tui` in a real PTY simulating bare Linux console (TERM=linux)
            master_fd, slave_fd = pty.openpty()
            slave_check_fd = os.dup(slave_fd)
            fcntl.ioctl(slave_fd, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 100, 0, 0))
            tui_env = dict(os.environ, TERM="linux", LANG="C")
            tui = subprocess.Popen(
                [str(daemon), "tui", "--socket", str(sock), "--ascii"],
                stdin=slave_fd,
                stdout=slave_fd,
                stderr=slave_fd,
                env=tui_env,
                close_fds=True,
            )
            os.close(slave_fd)
            try:
                buf = ""
                # Active tab is BetaTab (most recently created); sidebar + PTY output appear
                buf = read_until(master_fd, "SPACES @local", buf)
                buf = read_until(master_fd, "console-alpha", buf)
                buf = read_until(master_fd, "AlphaTab", buf)
                buf = read_until(master_fd, "BetaTab", buf)
                buf = read_until(master_fd, "TUI_BETA_READY", buf)

                # Scroll mode shows the rows just above the live screen, even
                # when the history is longer than one read returns. Arrow and
                # paging keys are escape sequences and must not leave the mode.
                assert "LINE_560" not in buf, "history row visible before scrolling"
                os.write(master_fd, b"\x1d[")
                buf = read_until(master_fd, "[SCROLL", buf)
                # The rows arrive shortly after the mode is entered, and a
                # page up before then has nothing to move over.
                for attempt in range(20):
                    os.write(master_fd, b"\x1b[5~")
                    try:
                        buf = read_until(master_fd, "LINE_560", buf, timeout=0.25)
                        break
                    except AssertionError:
                        if attempt == 19:
                            raise
                mark = len(buf)
                os.write(master_fd, b"\x1b[A")
                buf = read_until(master_fd, "[SCROLL", buf, start=mark)
                os.write(master_fd, b"q")

                # Switch to AlphaTab via Ctrl+] p
                os.write(master_fd, b"\x1dp")
                buf = read_until(master_fd, "TUI_ALPHA_READY", buf)

                # Type directly into AlphaTab's live PTY via TUI passthrough
                os.write(master_fd, b"hello_console_tui\r")
                buf = read_until(master_fd, "ECHO:hello_console_tui", buf)

                # Open help overlay via Ctrl+] ? and dismiss with space
                os.write(master_fd, b"\x1d?")
                buf = read_until(master_fd, "SIDE2 TUI Shortcuts", buf)
                os.write(master_fd, b" ")

                # Detach cleanly via Ctrl+] d
                os.write(master_fd, b"\x1dd")
                rc = tui.wait(timeout=5)
                assert rc == 0, f"TUI exited with {rc}"
                # Drain final restore sequence (TERM=linux also clears screen)
                buf = read_until(master_fd, "\x1b[?1049l\x1b[2J\x1b[H", buf, timeout=1.0)
                # Ensure O_NONBLOCK was restored on the console TTY fd
                flags = fcntl.fcntl(slave_check_fd, fcntl.F_GETFL)
                assert not (flags & os.O_NONBLOCK), f"O_NONBLOCK leaked on console TTY: {flags:#x}"
            finally:
                os.close(slave_check_fd)
                os.close(master_fd)
                if tui.poll() is None:
                    tui.terminate()
                    tui.wait(timeout=5)

            # A signal ends the TUI through the same restore path as a detach.
            master_fd, slave_fd = pty.openpty()
            slave_check_fd = os.dup(slave_fd)
            fcntl.ioctl(slave_fd, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 100, 0, 0))
            cooked = termios.tcgetattr(slave_check_fd)
            tui_sig = subprocess.Popen(
                [str(daemon), "tui", "--socket", str(sock), "--ascii"],
                stdin=slave_fd, stdout=slave_fd, stderr=slave_fd, env=tui_env, close_fds=True,
            )
            os.close(slave_fd)
            try:
                sbuf = read_until(master_fd, "SPACES @local", "")
                assert termios.tcgetattr(slave_check_fd)[3] != cooked[3], "TUI did not enter raw mode"
                tui_sig.send_signal(signal.SIGTERM)
                rc = tui_sig.wait(timeout=5)
                assert rc == 128 + signal.SIGTERM, f"TUI exited with {rc} after SIGTERM"
                read_until(master_fd, "\x1b[?1049l", sbuf, timeout=1.0)
                assert termios.tcgetattr(slave_check_fd)[3] == cooked[3], "terminal left in raw mode"
                flags = fcntl.fcntl(slave_check_fd, fcntl.F_GETFL)
                assert not (flags & os.O_NONBLOCK), f"O_NONBLOCK leaked after SIGTERM: {flags:#x}"
            finally:
                os.close(slave_check_fd)
                os.close(master_fd)
                if tui_sig.poll() is None:
                    tui_sig.kill()
                    tui_sig.wait(timeout=5)

            # Daemon and both PTYs must still be running after detach!
            after = run_ctl(ctl, sock, "term-list")
            assert len(after.splitlines()) == 2 and all("running" in ln for ln in after.splitlines()), after

            # 3. Direct single-session attach via `side2d ui --tui --session <sid>`
            master_fd, slave_fd = pty.openpty()
            fcntl.ioctl(slave_fd, termios.TIOCSWINSZ, struct.pack("HHHH", 24, 80, 0, 0))
            tui2 = subprocess.Popen(
                [str(daemon), "ui", "--tui", "--socket", str(sock), "--session", str(sids[0]), "--no-resize"],
                stdin=slave_fd,
                stdout=slave_fd,
                stderr=slave_fd,
                env=dict(os.environ, TERM="xterm-256color"),
                close_fds=True,
            )
            os.close(slave_fd)
            try:
                buf2 = read_until(master_fd, "ECHO:hello_console_tui", "")
                assert "[NO-RESIZE]" in buf2, buf2[-400:]
                os.write(master_fd, b"\x1dq")
                assert tui2.wait(timeout=5) == 0
            finally:
                os.close(master_fd)
                if tui2.poll() is None:
                    tui2.terminate()
                    tui2.wait(timeout=5)

            print("tui_test: console TUI sidebar, tab switching, PTY I/O, help overlay, no-resize, and clean detach verified")
        finally:
            if proc.poll() is None:
                proc.terminate()
                proc.wait(timeout=5)


if __name__ == "__main__":
    run(sys.argv[1])
