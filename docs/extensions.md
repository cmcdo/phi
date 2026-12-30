# Writing a Phi extension

Phi ships without extensions. Create `extensions/` at the repository root
for your own trusted C code. Extensions are
compiled into the executable. Git ignores extension folders by default.

## A working example

Put ordinary C in `extensions/NAME/`. Use a C identifier for NAME. Make
compiles every `.c` directly in enabled folders, including in sanitizer builds.
Define one `const Extension extension_NAME` per folder. The generated list
in `build/extensions.inc` is sorted by folder name. No other registration.

Save this as `extensions/place/place.c` to give the model a `place` tool.
`make check` builds this example in a temporary directory, so you can test
it without installing it.

```c
#include "extensions.h"

static bool place(const JsonDoc *args, const char *cwd, const char *chat_id, Buf *output)
{
    (void)args;
    (void)chat_id;
    return buf_append_str(output, cwd);
}

static const ExtensionTool tools[] = {
    {
        .name = "place",
        .description = "Show this chat's working directory.",
        .parameters = "{\"type\":\"object\",\"properties\":{},\"additionalProperties\":false}",
        .run = place,
    },
};

const Extension extension_place = {
    .description = "Show the chat's working directory.",
    .tools = tools,
    .tool_count = sizeof tools / sizeof tools[0],
};
```

## Choosing an integration point

[src/extensions.h](../src/extensions.h) declares the callbacks Phi invokes.
Extensions can also call exposed core functions. For where to add a missing
callback, see the [agent guide](agent.md). Choose only what you need:

- `.instructions` appends text (including its own separator) once at chat
  creation. Return false to fail creation. Don't depend on a UI being open.
- `.tools` adds ordinary model tools. Use unique names and a single-line JSON
  object schema. Validate arguments in `run`. Return true for ordinary tool
  errors with `error: ...` in output, false for internal failures. Runs in the
  worker, not the UI; keep persistent state on disk, not in globals.
- `.tools_active` makes just this extension's tools prompt-scoped. The worker
  calls it after all `.prompt` callbacks, including on steering. True offers
  the current definitions; false hides them. These replace any older definitions
  with the same names in the request, not the saved header. Requests and tool
  dispatch share that selection until the next prompt. Check revocable permissions
  again in `run`; a command may change them during a turn.
- `.command` and `.command_run` add a slash command for the user.
- For a text conversation mode, set `.command`, `.mode_command` and `.mode_run`
  instead of `.command_run`. The UI commits `ExtensionMode` on success. A
  nonempty label routes subsequent editor submissions from this window until
  the command clears it, the chat changes or the window exits. `.mode_complete`
  can adjust end-of-input completions; `.mode_validate` can reject submissions
  without losing the draft. No attachments. Each submission queues a separate
  worker turn with the one-line state captured at send time. `.mode_run` owns
  persistence and events instead of the agent loop (no steering, retraction,
  compaction, prompt or response hooks). It must revalidate the input; returning
  false or removing the handler fails the turn, never sends it to another model.
  `chat_append_tagged` and `chat_item_tag` can identify a mode's committed
  messages without changing the model item. Branches copy content but not tags.
- `.prompt` adds context once the user message enters the worker’s context.
  Phi saves nonempty output as a developer message. Quote retrieved text
  and label its source so the model can distinguish data from instructions.
  It can run before a prompt is retracted; avoid irreversible side effects.
  `.response` observes
  newly saved assistant items before tool dispatch. Both run in the worker.
- `.before_tool(chat, name, arguments)` runs before each model-requested
  tool in the normal agent loop, including built-ins, extension tools and
  restart. Return true to allow the next check, false to
  skip execution and return an error for that call. Other calls continue.
  This isn't a sandbox: it doesn't intercept shell internals, direct C
  calls or custom modes.
- `.compact(chat, focus, summary)` runs for manual and automatic compaction.
  `focus` is the user's topic or an empty string. Read the active items from
  `chat->context_start` to `chat->count` (exclusive). Return true with plain
  text in `summary` to replace the model-generated notes, true with an empty
  buffer to defer, or false to abort. The first nonempty result in folder
  order wins. If all defer, Phi asks the model as usual. Phi still appends
  recent replies, saves the compaction and manages the context boundary.
- `.local_model` and `.local_port` register a loopback Responses server.
  For example, `.local_model = "loyal", .local_port = 8080` adds `local:loyal`
  to `/model ` completion and `phi models` after rebuild. No server probe is
  needed. Local entries are not saved in the cloud model cache. The first
  linked provider wins; a zero port disables that name.
  Set `.local_context_window` in tokens to enable automatic compaction;
  leave it zero if the server limit is unknown.
- `.widget` draws a [theme widget](#theme-widgets).
- `.style_row` decorates visible transcript rows after layout, before selection
  and overlays. Only change `cells[i].style`, not characters or widths. Cells
  are borrowed for the call; keep it fast and free of I/O. Wrapped lines are
  separate rows. This also runs in offline previews.

## Building and disabling

Run `make check` and `/restart`. Use `/extensions` to inspect the linked
descriptors and toggle folders. `/extensions disable place` adds `disable place`
to [phi.config](configuration.md); `/extensions enable place` removes it.
Rebuild with `/restart` to apply. Disabled folders need not compile.

Only new chats get new instructions and ordinary tool schemas. Old chats use their original header and the running worker's code;
keep existing tool names compatible. A removed tool returns a tool error.
Active runners finish on their existing binary. To remove a feature, delete
its folder and rebuild, without cleaning or editing core. This doesn't erase
its data or chat history.

These are trusted parts of Phi. Use ordinary core headers, not another
extension. Keep request construction, transport and TLS in core.

## Theme widgets

Set `.widget` to an `ExtensionWidget` and select it by folder name with
`welcome.renderer NAME` (`art` and `inscription` are reserved). See
[the widget types](../src/extensions.h) and [theme settings](themes.md#the-welcome).
The welcome picture is the first placement. No terminal writes, event loop
or model tools are needed.

List sizes in preference order. Phi chooses the first that fits with the
caption, or shows just the caption. `draw` runs synchronously on the UI
thread and in offline previews. It can run more than once per frame: keep
it fast, deterministic and free of I/O. Draw into the blank rectangle only;
row `y` starts at `frame->cells + y * frame->stride` and has `frame->columns`
cells. Don't retain pointers. Use `frame->theme` for colours, `now_ms` for
monotonic time, `elapsed_ms` for time since the welcome opened and `collapse` (0–1000) for an optional in-place exit. Set `interval_ms`
to zero for a static widget; a positive interval requests redraws while visible.
For a one-shot animation, set `duration_ms` to stop requesting redraws after
the final frame. Keep drawing that frame on later resizes.
