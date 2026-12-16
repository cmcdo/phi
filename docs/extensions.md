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
- `.prompt` adds context once the user message enters the worker’s context.
  It can run before a prompt is retracted; avoid irreversible side effects.
  `.response` observes
  newly saved assistant items before tool dispatch. Both run in the worker.
- `.local_model` and `.local_port` register a loopback Responses server.
  For example, `.local_model = "loyal", .local_port = 8080` adds `local:loyal`
  to `/model ` completion and `phi models` after rebuild. No server probe is
  needed. Local entries are not saved in the cloud model cache. The first
  linked provider wins; a zero port disables that name.
  Set `.local_context_window` in tokens to enable automatic compaction;
  leave it zero if the server limit is unknown.
- `.widget` draws a [theme widget](#theme-widgets).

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
`welcome.renderer NAME` (`art` is reserved for built-in pictures). See
[the widget types](../src/extensions.h) and [theme settings](themes.md#the-welcome).
The welcome picture is the first placement. No terminal writes, event loop
or model tools are needed.

List sizes in preference order. Phi chooses the first that fits with the
caption, or shows just the caption. `draw` runs synchronously on the UI
thread and in offline previews. It can run more than once per frame: keep
it fast, deterministic and free of I/O. Draw into the blank rectangle only;
row `y` starts at `frame->cells + y * frame->stride` and has `frame->columns`
cells. Don't retain pointers. Use `frame->theme` for colours, `now_ms` for
motion and `collapse` (0–1000) for an optional in-place exit. Set `interval_ms`
to zero for a static widget; a positive interval requests redraws while visible.
