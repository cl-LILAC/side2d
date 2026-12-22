# Nanocoder terminals

Start `nanocoder` in a SIDE2 shell, select **Nanocoder** in Mission Control or
SIDE2 Remote, or pass `"template": "nanocoder"` to an MCP workspace operation.
The starter runs `["nanocoder"]` on the selected host. Install the program and
its Node runtime on that host first. Use a trusted service PATH with absolute
entries. An alias or a version manager loaded by a login shell may work in a
shell while the starter reports a missing executable. A new daemon checks
for the program before creating the terminal. An older daemon can reject
the template or let the process exit immediately.

## Optional user configuration

The screen indicators work without hooks. For very fast turns and SIDE2
questions, run the following as the user who runs Nanocoder, in the intended
project directory. Use the installed SIDE2 client from a stable path.

```sh
~/.local/bin/side2ctl hook-install nanocoder --dry-run
~/.local/bin/side2ctl mcp-install nanocoder --dry-run
```

Review the target paths, warnings and command. Repeat without `--dry-run` to
install. Restart Nanocoder to load the files. The preview omits unrelated
settings and credentials. Keep a private backup if you want to reverse a
migration later.

- On Linux the directory is `NANOCODER_CONFIG_DIR` when set, then
  `$XDG_CONFIG_HOME/nanocoder` or `~/.config/nanocoder`. Use absolute paths.
  `--config-path` overrides the file for one installer. It does not change
  where Nanocoder reads settings.
- `hook-install` updates `nanocoder.hooks` in `agents.config.json`. It
  recognizes the original generated `side2-<event>` hooks by both name and
  command. It preserves other hooks, providers, permissions and execution
  mode. A custom hook with the same name needs review. New files are private
  and replacements limit access to the owning user.
- `session-start`, `user-prompt-submit`, `pre-tool-use` and `session-end`
  report only activity. Hooks silently succeed outside SIDE2 or when the
  daemon cannot be reached. They use `/usr/bin/timeout` with a one-second
  deadline inside the longer hook timeout. They never forward a prompt,
  tool payload or conversation ID as a report.
- `mcp-install` merges a `side2` stdio server in `.mcp.json`. Its optional
  `--profile` selects a SIDE2 MCP connection profile. Existing disabled
  settings and permission lists are preserved. A conflicting command,
  profile or static session route requires review. The installer grants no
  project trust or tool approvals.
- The explicit `env` mapping with `XDG_RUNTIME_DIR` lets Nanocoder 1.32.0
  pass the calling terminal's `SIDE2_SOCKET` and `SIDE2_SESSION_ID` through
  to the MCP child. This client forwards other parent variables too. Keep
  the command trusted. Never save a fixed session or socket in a shared
  configuration.
- A valid project hook block can replace the global hooks. Project
  `.mcp.json` and `NANOCODER_MCPSERVERS` or `NANOCODER_MCPSERVERS_FILE` can
  override the global server. Inspect these if a hook or tool is missing.
  The installer checks the current directory and warns about possible
  overrides. It does not change project files on a default installation.

## Reading status and answering questions

The classifier targets the published Nanocoder 1.32.0 terminal UI. SIDE2
checks for a foreground executable or a Node launcher resolving to
`@nanocollective/nanocoder/dist/cli.js`. An unrelated `cli.js` and text in
terminal history are insufficient. A version using a different launcher or
layout can show Unknown.

| Display | What to do |
| --- | --- |
| Idle | The input box and mode line are visible. A draft can already be present. |
| Working | A spinner or a brief prompt or tool hook signals activity. Wait for the next state. |
| Blocked with a SIDE2 card | Answer the matching live card in Mission Control or Agent Inbox. |
| Blocked without a card | Open Term to handle folder trust, a tool approval, Plan or Architect review, or a native question. |
| Unknown | Inspect the PTY. The evidence is incomplete. Returning to a live shell clears Nanocoder's identity. |

A native question sets `question_pending` without creating an answerable
SIDE2 card. A live MCP card can cover underlying Working activity. Resolving
the last card reveals the latest activity again. A terminal's attention
flag can outlast a prompt. Use the live prompt list for actions.

For a structured question, call `side2_ask_user` from the Nanocoder
terminal without a session ID. In normal mode the user may first have to
approve the tool **in the terminal**. Check for an open card before
retrying. The published 1.32.0 client times out after **60 seconds**.
Its `timeout` covers connection setup. It ignores the `toolTimeout` value
that the installer supplies for clients with per-call timeout support.
Interrupting Nanocoder can leave a card briefly visible. A resolved card
alone cannot prove that the model received the answer.

## Boundaries

Use Term for input. The [agent API](agent-v1.md) can observe activity and
round changes. `can_message` stays false. The foreground check and Idle
indicator never authorize input. Nanocoder 1.32.0 has no reliable
turn-finished hook. An observed round ending can mean success, cancellation
or an error. The outcome remains unset.

Chat, managed launch profiles and automatic conversation resume are
unavailable for Nanocoder. Its hook session key can differ from the saved
conversation ID, and switching conversations need not replace the process.
A live PTY holder can survive a daemon restart independently of conversation
recovery. Existing profile lists need no changes.
