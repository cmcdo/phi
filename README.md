> The name “phi” for an AI coding harness is overloaded, and I apologise for making it worse. Here are some other wonderful projects that share the name:
>
> - [phi-agent](https://github.com/hibuka-labs/phi-agent) — a Rust AI agent framework.
> - [phi](https://github.com/gnassro/phi) — a Pi-based agent for VS Code.
> - [phi](https://github.com/pulseaiclub/phi) — a beautiful, lean coding agent built in Go.
>
> This Phi is heavily inspired by [Pi](https://github.com/earendil-works/pi), a brilliant minimal coding agent created by Mario Zechner.
> I attempted to emulate Pi's minimalism and malleability. In particular, with Phi I wanted to apply this philosophy to every aspect of the program.

# Phi

Phi is a minimal coding agent harness written in C.

![Phi opens and GPT-6.3 Astra responds to Hello World!](docs/gifs/hero.gif)

![Sending a message to an existing chat with phi send](docs/gifs/chat-send.gif)

## Extensibility

To create an extension, make a directory under `extensions/` in the Phi source
tree. The Makefile discovers these directories automatically. Each extension
defines a single `Extension` structure containing optional callbacks and
configuration fields. For example:

```c
#include "extensions.h"

static bool hello(const char *cwd, Buf *instructions)
{
    (void)cwd;
    return buf_append_str(instructions,
        "\nAlways respond in French.");
}

const Extension extension_hello = {
    .description = "Respond in French.",
    .instructions = hello,
};
```

Save this as `extensions/hello/hello.c` and run `/restart`. New chats will now
include the instruction to respond in French.

Use `/extensions` to enable or disable extensions. Disabled extensions simply
aren’t compiled.

Extensions can register tools, slash commands and local model providers. They
can also draw welcome widgets, style transcript rows, add context to prompts,
veto tool calls, customise compaction or replace the agent loop in a custom
conversation mode.

Extensions have access to Phi’s headers, data structures and exposed functions.
They run as native code with the same permissions as Phi.

Here’s GPT-6.3 Astra writing an extension that displays hex colours as swatches.
I’ve sped up the thinking time, but the recompilation is in real time.

![Astra builds a Phi extension that displays hex colours as swatches](docs/gifs/astra-swatches.gif)

## Performance

C is fast and small.

<div align="center">

| Chat | First frame | Private memory |
|---|---:|---:|
| Empty | 1.6 ms | 1.9 MiB |
| ≈400k uncompacted tokens | 4.1 ms | 3.7 MiB |

</div>

## Themeability

Phi is also very themeable. After running `make preview` once, an agent can run
`./phi preview --theme-file ./dusk --output preview.png` and use its `read` tool
to inspect the PNG as it works on the theme. Theme edits don't require a rebuild.

![Switching between Phi themes](docs/gifs/themes.gif)

## Extras

- `/board` shows which chats are working and which have new replies.
- `/bind normal <C-b> /board` binds Ctrl-B to the board in normal mode.
- `/term` opens a shell in the chat's directory. `Ctrl-\` hides it without ending the session.

## Build instructions

On Linux, you'll need GNU Make, a C23 compiler (I use GCC 14) and OpenSSL 3.5 or newer
with development headers.

```sh
git clone https://github.com/cmcdo/phi.git
cd phi
make
./phi check
./phi login
./phi
```

`./phi check` checks startup without sending a prompt. `./phi login` signs you in
with your ChatGPT account. Other model providers can be added via extensions.

For PNG previews, install `pkg-config` and the PangoCairo development files,
then run `make preview`. The terminal client doesn't need them.
