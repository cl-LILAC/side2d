# SIDE2 — Simon's Integrated Develop Environment 2

*Working specification, 2026-12-09.*

SIDE2 is a personal native IDE for editing code, working in terminals, and collaborating with agents. The work IDE that inspired it is proprietary and stays on the secure work laptop. SIDE2 starts from Simon’s home workflows. Herdr is a reference point for managing running sessions. The ambition here is to also have an editor, terminal, and programmable interface that Simon can change while using them.

## Desktop and live development

The desktop should feel fast when typing, scrolling through code, and interacting with terminal programs. The intended direction is a native C++ or Rust core with a Vulkan backend. macOS and Metal are possible later targets. The core language, rendering stack, and measurable performance targets are open.

SIDE2 should support all three scales of live development discussed:

| Change made from inside SIDE2 | Desired experience |
| --- | --- |
| Write a command and bind it to a key | Try it immediately on the current session, for example to open a file and line mentioned in terminal output. |
| Write or revise a pane | Change its drawing and input behavior and use it beside the current editor or terminal as soon as the script reloads. |
| Change native editor or renderer code and rebuild | Return to the same running agent, unsaved buffer, cursor, and layout. Reopening the desktop window is acceptable in the proposed workflow. |

A proposed early test is to rebuild SIDE2 from a terminal inside SIDE2 while an agent is waiting and a file contains unsaved edits. After reopening the desktop, answer the original prompt and continue typing at the same position. This would exercise two distinct requirements: keeping a process alive and recovering the user’s editing context. Which process owns each piece of state is still open.

## Programmable GUI

Simon prefers a custom GUI. ImGui worked well in the work prototype, and off-the-shelf options are still open for discussion. The preferred scripting experience is to author unusual panes directly. A script should be able to measure and draw text precisely, draw shapes, clip a region, define hit targets, handle input, and embed a working editor or terminal view. Lua is a candidate for the embedded language.

One example from the discussion was a session timeline. The script draws a mark for each session, handles clicks on those marks, and gives the selected terminal a rectangle below the timeline. The embedded terminal needs keyboard focus, cell rendering, and a connection to the running process. A proposed division gives the native core those responsibilities and lets the script control placement and interaction. Reloading the timeline script should leave the selected session alive.

## Editing with agents

The desktop includes a custom text editor. Agents continue to run in their native harnesses, including `codex`, `agy`, and `claude`, inside ordinary terminals. SIDE2 should expose editor operations through an ergonomic API and MCP. Simon wants to support two editing workflows, with the choice guided by what is efficient for the agent and the task.

- **Work from the editor selection.** Suppose an unsaved function is selected and Simon asks an agent to handle an empty file. The agent should be able to read the selected text, including unsaved edits, and propose an inline diff for Simon to accept or adjust. One API proposal is to return the text and buffer revision together, then attach that revision to the proposal so SIDE2 can detect intervening edits.
- **Work through files on disk.** For a change such as a repository-wide rename, the agent can use its existing search and file-editing tools. SIDE2 should surface the resulting diff and help reconcile it with unsaved edits where the changes overlap.

A proposed comparison is to try the same small edit both ways and measure tool calls, how much text the agent needs, and the review work left to Simon.

## Phone companion

The phone should support checking on and interacting with both agents and ordinary local terminals. The clearest interaction discussed was an agent waiting on a three-option question. Simon wants to see the question and three large tap targets immediately, with the full live terminal one action away for context or direct input.

A proposed card would identify the session and the particular prompt. If Simon has already answered at the desktop, tapping the old card should never send a keystroke to the next prompt. How to discover prompts and associate answers with them needs investigation for each harness. The full terminal is also the fallback for an unfamiliar prompt. Phone terminal sizing and the workflow for ordinary shell sessions remain open.

## Terminal implementation

The last proposal discussed was to try **libghostty-vt** for terminal emulation. It consumes terminal output, maintains the grid, cursor, modes, and scrollback, and exposes changes for rendering. In this design, SIDE2 would own the pseudoterminal connection, Vulkan drawing, input routing, and desktop and phone interactions. A busy terminal could redraw changed rows without a Lua call for every cell. [Terminal API](https://lib.ghostty.org/vt/group__terminal.html) · [Rendering guide](https://lib.ghostty.org/vt/guide-rendering.html)

**The terminal boundary is undecided.** The conversation paused before Simon answered whether this division fits, whether scripts should also annotate output or add controls to terminal regions, and whether implementing emulation itself is part of the appeal. These choices can be revisited independently. The GUI preference for custom drawing is already clear.
