# Changing Phi: a guide for coding agents

First ask **what should happen, and when should Phi call it?** Those are
different questions. Extensions are ordinary C23 linked into Phi. They can
call exposed core functions, but linking alone doesn't make core call them.
An absent callback means a missing integration point, not an impossible
feature. Conversely, don't promise a folder-only change until you've found
the call site.

## What reaches the model

Phi is the harness. The model answering a turn can change during a chat.
`build_instructions` in [agent.c](../src/agent.c) gives it the working
directory, chat start date and a few working instructions. It points here
when changing Phi, but core doesn't load this guide, `AGENTS.md` or other
project files into the prompt automatically.

`/new` builds fresh instructions and tool definitions. `/branch` copies
the saved ones. To see what goes out on a turn, follow `codex_write_body`
in [codex.c](../src/codex.c), including the current tool selection.

Unless a `.compact` hook supplies notes, compaction sends a temporary
developer request for a summary. Phi appends
the last assistant reply in the active context and any newer progress update
directly from the transcript (last 12 KiB and 4 KiB respectively). Each is
labelled as before or after the latest user message. Phi saves the combined
notes as a labelled user-role item, not a message typed by the user.
Later requests start there. Earlier items stay in the saved chat.

## Choose the smallest change

| User wants | Start here |
| --- | --- |
| Different appearance or a shortcut for existing behavior | [phi.config](configuration.md), [themes](themes.md), `/bind` |
| A tool the **model** can call | `.tools` in [the extension descriptor](../src/extensions.h); [working example](extensions.md) |
| Instructions added once to **new** chats | `.instructions` in that same descriptor |
| A welcome widget | `.widget` on the extension descriptor, selected by `welcome.renderer NAME`. See [theme widgets](extensions.md#theme-widgets). |
| A command the **user** types or automatic recall | Check the current descriptor for a matching callback. If absent, use the map below to find where core would call it. |
| A change to how Phi itself works for everyone | Edit the owning core module directly. |

Prefer `extensions/NAME/` for personal features. The descriptor and its
call sites in [extensions.c](../src/extensions.c) are authoritative. A
proposal, an old Phi SDK example, or a similarly named tool is not a hook.
If asked **not to edit core**, respect that: identify the missing call site,
explain the trade-off and distinguish a partial port from feature parity.

## Find the right call site

These are places to **inspect**, not a list of registered callbacks.

| When | Where to look |
| --- | --- |
| Chat creation | `agent_new_chat` → `extensions_new_chat`. Not run on resume. |
| Once per submitted prompt | `agent_run` in [agent.c](../src/agent.c) calls `.prompt` after adding the new user message to the worker’s context. A retractable submission is staged until publication, so this hook can run even if the user takes the prompt back. `steer` does the same for a steering message. |
| After a normal model response | `agent_run` calls `.response` with the new item range before tools run. Not called for compaction. |
| Each model request | The loop around `codex_turn`; see [codex.c](../src/codex.c) for request writing and streaming. Check `agent_compact` separately. |
| A model tool executes | `run_calls` checks `.before_tool` before dispatching restart or `tool_run`. Extension tools go through `extensions_run`. |
| Manual or automatic compaction | `agent_compact` calls `.compact` after closing outstanding calls and before asking the model. |
| A run ends, including cancellation | `run_work` in [runner.c](../src/runner.c). A killed worker cannot run its own cleanup callback. |
| Slash command | `.command` and `.command_run`; `run_command` in [ui.c](../src/ui.c) dispatches, and `command_at` in [complete.c](../src/complete.c) exposes it to completion, help and binding validation. |
| Input, drawing, animation | `dispatch_key` and `wait_ms` in [ui.c](../src/ui.c), event handling in [ui_state.c](../src/ui_state.c), `ui_draw` in [ui_draw.c](../src/ui_draw.c). Headless runs have no UI. |
| Prompt wrapping, cursor or completion menu | `src/composer.c` draws from the editor and theme. Clipboard transfers live in `src/clipboard.c`. |
| Chat board | `src/board.c` owns ordering, search, folds, rename and drawing. `board_key` in `src/ui.c` switches chats. |
| Local shell | `src/shell.c` connects the built-in PTY and grid (`src/shell_builtin.h`) to the screen and poll loop. |

For example, a `memory_lookup` tool lets the model **choose** to look up
notes. It doesn't run automatically. For recall once per prompt, look outside
the model-request loop: putting recall inside it could repeat the same notes
after every tool call. A `/memory` command is a third, UI-side concern.

## When a hook is missing and core edits are in scope

1. Trace one real action from entry to completion. Pick the process that
   owns the state. The foreground UI, detached runner and per-work worker
   do not share mutable globals. A chat can run without a viewer.
2. Add a small optional typed callback to `Extension` and dispatch it from
   `src/extensions.c`. Keep feature-specific logic in the extension. Core
   must build and behave normally with the folder deleted.
3. Document **when, which process, how often, what can change, and what a
   return value means** beside the declaration. Observers don't take over.
   For an interceptor, define who wins, what counts as handled and what
   happens on error. Don't confuse failure with permission to skip core.
4. Test the behavior with the extension enabled, disabled, and absent.
   Check multiple extensions if order matters. [tests/extensions.sh](../tests/extensions.sh)
   demonstrates isolated builds without changing the user's configuration.

## Verify and explain activation

See the [test map](../tests/README.md) for subsystem coverage and optional checks.

- For visual changes, run `make preview` and [render the real UI](preview.md)
  at two widths. Inspect the PNGs with the read tool before and after changes.
  Use sample scenes unless the user specifically wants a saved chat preview.
- Run `make check`, `make -s phi` and `./phi check`. Test the actual behavior,
  not just compilation. Don't send live model requests just to test loading.
- `/extensions` distinguishes linked code from changes pending a rebuild.
  In a source checkout `/restart` rebuilds, checks and replaces the foreground
  process, reopening the chat. Already-running runners keep their old code.
- New instructions or ordinary tools require a **new chat**. Use `.tools_active`
  for tools explicitly scoped to a prompt, including on resume. Resuming or
  branching keeps the saved header. Never rewrite prior items or frozen
  instructions/tools to make a port appear to work. Preserve the exact
  request prefix and keep transport and TLS policy in core.
