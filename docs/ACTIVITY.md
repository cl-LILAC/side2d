# Read-only activity

Use the desktop daemon's existing local and Fleet view to check which
agents are working or asking for input. This feature is off by default.
Set `SIDE2_ACTIVITY=1` in the daemon environment and restart it. Run
`side2ctl activity` to read one JSON document. The usual `--socket PATH`
option selects the underlying daemon.

The new interface is a separate mode-0600 Unix socket at the daemon
socket path with `.activity` appended. The server checks the connecting
user, writes one newline-terminated document and closes. It does not
read requests. Clients must reject truncated responses. There is no
TCP listener or change to the control protocol. A user with access to
the main socket still has full control. Give observers access only to
the activity socket or the filtered HTTPS output.

```json
{"hosts":["desktop"],"offline":1,"agents":[{"host":"desktop","project":"Orchid","task":"Init","state":"working","needs_input":false}]}
```

* Each active agent pane appears with a host label, space name, pane
  name or tab title, state and input flag. Use short, non-sensitive names.
  Unsafe or overly long labels fall back to generic names. The view
  excludes prompt text, terminal buffers, commands, paths, source details,
  connection targets and session identifiers.
* An open Side2 prompt, a visible inline question or a blocked agent sets `needs_input`. Reported
  states are `working`, `idle`, `blocked` and `unknown`. The observer uses
  published state, so accuracy depends on harness reporting and detection.
  A label alone cannot establish the contents of a task.
* Disconnected peers and peers last seen over 30 seconds ago count
  toward `offline` and contribute no agent data. Only cached peer state
  is read. A read never reconnects a host or acknowledges a prompt.
* One snapshot supports 64 hosts and 256 agents. A larger view is
  unavailable to avoid silently omitting input requests.

## Atom Matrix display

The [Atom Matrix bridge](../tools/atom-matrix/README.md) reads this
socket to light one pixel per agent over USB or paired Wi-Fi. It needs
no access to the control socket. The firmware and host tools live
together and build independently of the daemon.

## Optional HTTPS delivery

To feed an authenticated consumer such as Familiar, configure the
daemon's environment with all four values. The packaged user unit
reads `~/.config/side2/daemon.env`. Use absolute paths.

```sh
SIDE2_ACTIVITY=1
SIDE2_ACTIVITY_URL=https://assistant.example/v1/agents
SIDE2_ACTIVITY_CA_FILE=/absolute/path/to/server.pem
SIDE2_ACTIVITY_TOKEN_FILE=/absolute/path/to/publish-only.token
```

The token file must be an owner-only regular file containing one bearer
token. Configure a dedicated credential with only the publish permission.
Keep full-control credentials out of this configuration. Restart the daemon
after changing environment variables. Replacing a token file takes effect on
the next transfer.

The daemon sends the same document in an HTTPS PUT every ten seconds.
It runs at most one short-lived `/usr/bin/curl` transfer with a five-second
timeout. It uses the configured trust file, bypasses proxies, ignores user
curl settings, never follows redirects and discards response bodies.
Anonymous file descriptors carry the request body and authorization header.
Network failures leave local reads available. No second daemon, SSH
credential or remote command channel is needed. Consumers should expire
missing updates within 30 seconds. Remove the delivery variables and
restart to keep only the socket.

Run the CTest `activity` case to check the default-off behavior, socket
permissions, state transitions and data minimization on a disposable daemon.
