# SIDE2 on an Atom Matrix

A USB and Wi-Fi display for the ESP32 M5Stack Atom Matrix. The host
reads the [read-only activity socket](../../docs/ACTIVITY.md) once a second.
It sends anonymous host letters, state codes, brightness and a partial-feed
flag over USB or an authenticated Wi-Fi link. The board runs the LED animations.
The bridge doesn't read terminal contents or operate any sessions.

For a new device, read [installation and recovery](#install-and-recovery)
and [host setup](#host-setup) before [pairing](#wi-fi-setup).

## Reading the grid

Read left to right across each row, starting at the top left. Each LED
is one live agent pane. The order comes from the daemon, with at most
25 lights per view. Opening, moving or closing panes can shift positions.
There are no persistent session IDs in this feed.

| Light | Meaning |
| --- | --- |
| Cyan breathing | Working |
| Steady blue | Idle |
| Amber double pulse | Blocked or waiting for an answer, regardless of reported state |
| Green for about 2.4 seconds | An unambiguous working-to-idle transition. The outcome is unknown. |
| Violet | Unknown state |
| Dark | Unused |
| Amber rim every 6 seconds | A request lies outside this view |
| Brief red bottom corners every 8 seconds | One or more peers are offline |
| Red X | No valid update in 5 seconds, or waiting for the first one |

Tap the face to group requests from anywhere in the feed, including
agent 26 and beyond. A blank request view means there are no known
requests. Tap again to return. Double tap to cycle through hosts with
agents. Both filters return to the fleet after 10 seconds. Hold for
0.8 seconds to toggle dim mode. On supported boards, resting face up
arms face-down blanking. Lift to wake. All gestures affect only the display.

The read-only feed includes up to 256 entries. A transition is matched
using unique host, project and task labels on consecutive samples. For
duplicate names the light goes straight to idle. Changes between polls
can be missed. Host letters are assigned in snapshot order.

## On the workstation

Run these commands as the desktop user. The bridge reconnects after a
power cycle. In automatic mode it prefers a paired Wi-Fi link and uses
USB while waiting. Read the first line of the status to see the active
transport. The display indicates a stale feed independently of the PC.

```sh
side2-atom             # last acknowledged grid and local row/column labels
side2-atom demo        # synthetic 29-agent scene for 15 seconds
side2-atom live        # cancel the sample early
side2-atom transport   # show the selected policy (auto, wifi or usb)
side2-atom brightness 70  # 10 to 100 percent of the capped range, saved locally
side2-atom stop
side2-atom start
```

The local status file is private under XDG_RUNTIME_DIR/side2-atom. No
labels go to the serial port or journal. A reply comes after FastLED.show()
and describes the requested pixels. It cannot measure emitted light.

## Wi-Fi setup

Pair over USB once. The Atom can then run from an ordinary USB power
supply anywhere that can reach your desktop on the same LAN. The PC
needs to stay awake with SIDE2 and the bridge running.

1. Use a Python 3.13 or newer build with OpenSSL PSK support. The USB
   path also works on Python 3.10 and newer without PSK.
2. Find the desktop's private IPv4 address on the LAN. Reserve that
   address in DHCP if possible. Allow the board to reach TCP port 8789
   on that address. A guest network with device isolation can prevent this.
3. Connect the Atom by USB. Set `LAN_IP` to the desktop's LAN address.
   Run the installed command in a terminal and enter the 2.4 GHz network
   name and passphrase at the prompts. A new random pairing key is created
   each time. The wrapper stops a running bridge while using the port and
   restarts it on exit.

```sh
side2-atom pair --bind "$LAN_IP"
side2-atom transport wifi
side2-atom status
```

Allow a few seconds for the board to reboot and connect. Check that the
status reads **LIVE · Wi-Fi**. A forced Wi-Fi session
never opens the USB serial port. To test the lights, run `side2-atom demo`.
Use `side2-atom transport auto` to prefer Wi-Fi and fall back to USB if
available. The next authenticated Wi-Fi connection takes over automatically.
Use `side2-atom transport usb` to close the LAN listener and use USB only.
A paired Atom will keep trying to connect. To remove its network settings,
reconnect by USB and run `side2-atom forget`.

Pair again if the PC's LAN address, port or network credentials change.
The optional `--listen-port` argument accepts ports 1024 through 65535.
For startup with your login, use
`systemctl --user enable --now side2-atom.service`.

### What crosses the network

The board connects out to one private address. The bridge binds only that
IPv4 address. A dedicated random 256-bit pre-shared key authenticates TLS
1.2 with PSK-AES128-GCM-SHA256. A pairing belongs to one board. The PSK
is independent of the Wi-Fi password and any SIDE2 credentials. This
PSK suite does not provide forward secrecy.

The network carries display state, group codes, brightness and frame
acknowledgements. Labels stay on the desktop. Wi-Fi cannot configure
the board, send commands to SIDE2, or read terminal text. USB is trusted
for provisioning. The host file in `~/.config/side2-atom/wifi.json`
contains the pairing key and endpoint, with owner-only permissions.
The Atom stores both secrets in its own unencrypted NVS partition.
Treat physical access and any flash dumps as sensitive. Forgetting a
pairing removes the active settings but does not securely erase flash.

## Development

Use pyserial 3.5 and PlatformIO Core 6.2.0. Both are available in a
local environment through uv. The first command creates a separate build
environment. The native tests also require a C++11 compiler.

```sh
uv venv --python 3.14 .venv
uv pip install --python .venv/bin/python pyserial==3.5 platformio==6.2.0
. .venv/bin/activate
./check.sh
pio run -e atom-matrix -j 2
```

For a hardware smoke test, leave the display face up at normal
brightness in fleet view and stop the bridge. Choose one command
below. Both exercise the LEDs, brightness and overflow, then finish
with a real snapshot. The wired test also checks invalid frames and
the stale red X. The wireless test accepts only a paired board.
Restart the bridge afterwards.

```sh
python3 smoke.py "$ATOM_PORT"  # USB
python3 smoke.py --wifi         # Wi-Fi
```

The [M5Stack pin map](https://docs.m5stack.com/en/core/Atom-Matrix) uses
GPIO 27 for 25 WS2812 LEDs and GPIO 39 for the face button. Output is
bounded to 20 per channel. The accelerometer is optional.

## Install and recovery

The custom partition table is specific to an inspected single-app
4 MiB board. A generic upload could overwrite the original app. The
PlatformIO upload target is disabled. Check the original layout and
back up and verify all flash with esptool before any changes.

The tested board had a 3 MiB OTA0 partition starting at 0x10000,
the initial OTA0 selector at 0xe000, and an app ending below
0x200000. The whole range 0x200000 through 0x30ffff was erased.
The new table keeps the original app at its location as the factory
fallback. The selected OTA0 image now lives at 0x200000, with its own
NVS at 0x300000. The bootloader and OTA selector stay in place.
Do not apply this layout to a board with a different image or flash map.

For this layout only, with the bridge stopped, the device idle and the
stable USB path in ATOM_PORT, verify the saved board identity and
backup first. The examples below assume esptool 5.7.0 in your PATH.
Keep the USB port free and leave power connected throughout the write.

```sh
esp32_atom() { esptool --chip esp32 --port "$ATOM_PORT" --baud 115200 "$@"; }
esp32_atom read-mac
image=.pio/build/atom-matrix
test "$(stat -c %s "$image/firmware.bin")" -le 1048576 &&
  esp32_atom write-flash 0x200000 "$image/firmware.bin" &&
  esp32_atom verify-flash 0x200000 "$image/firmware.bin"
```

First installation only, after the application verifies, write and
verify the corresponding partitions.bin at 0x8000. For subsequent
updates, compare the existing table with the generated one and
update the PoC application only. Use 115200 baud with an FTDI adapter.

To return to the original application, stop the bridge, check the
backup hashes and device identity, then write and verify the original
4096-byte partition table sector at 0x8000. The Atom settings remain in flash
when restoring just the table. Before handing the board to someone
else, restore the complete verified pre-pairing image to remove those
settings. Store backups privately.

## Host setup

Install the runtime separately from build dependencies. For a Linux
user service with a working SIDE2 activity socket, run the following
from this directory after setting ATOM_PORT to the exact USB by-id
path. Prefer the default user runtime directory. If SIDE2 uses a
different socket, also set SIDE2_SOCKET in usb.env to its base path.

```sh
umask 077
base="$HOME/.local/share/side2-atom"
test -c "$ATOM_PORT"
install -d -m 700 "$base" "$HOME/.config/side2-atom"
uv venv --python 3.14 "$base/tools"
uv pip install --python "$base/tools/bin/python" pyserial==3.5 esptool==5.7.0
install -m 600 atom.py atom_wifi.py "$base/"
install -D -m 755 side2-atom "$HOME/.local/bin/side2-atom"
install -D -m 644 side2-atom.service "$HOME/.config/systemd/user/side2-atom.service"
printf 'ATOM_PORT=%s\n' "$ATOM_PORT" > "$HOME/.config/side2-atom/usb.env"
systemctl --user daemon-reload
side2-atom start
```

When updating an existing host installation, reuse the environment.
Update both Python files, the launcher and the service file. Run
`systemctl --user daemon-reload` followed by `side2-atom restart`.
This integration needs no daemon restart when activity is already on.
