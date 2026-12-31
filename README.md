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

## Philosophy


In Phi, we completely copy Pi's core philosophy. We stay out of the agent's way, YOLO by default,
minimal core agent tools, we 
leave it to the user to implement their desired features.
we stick to minimalism and malleability, as defined in Pi.

Pi had the correct idea of a 
program that is aware of its own implementation, 
and on request can modify itself. Pi does this through a very capable
plugin system. 

With the explosion of model capability, what we really want is the agent to edit
the source of the program itself. However there are some downsides to this approach,
it can be difficult to untangle, or disable extensions, 
and this would require a recompilation.

If we write the program in beautiful C, and be very conservative about our 
dependencies, we get very fast compilation, a tiny binary size and low RAM usage.
Recompiling is then quick enough that we can write extensions in C, give them a small callback interface
and link them statically. That is exactly what we do in Phi.

Phi attempts to be as lean as possible, and as simple
as possible, at every level. I also adopt the new age concept, living software philosophy, 
and Phi will be continually redeveloped by an increasing level of intelligence, 
not to add features, but to master the core, and code of Phi.

## Transcript first

In other coding-agents I ran into 
this constant problem of being unable
to open the same conversation in more than one terminal simultaneously.  This matters, 
because often I ssh into my desktop with my phone or laptop, and if I left 
terminal open on my desk, I may accidentally fork my Claude session! insanity!

In Phi we change the relation between the transcript and the agent. Here, a
transcript has exactly one agent, and Phi acts more as a text editor of the
transcript. Of course, this means there is no distinction between foreground
and background agents. It also allows for other agents to manipulate a
transcript, and for that change to appear in Phi without reloading, and we get
cute interactions like this with `phi send`.

![Sending a message to an existing chat with phi send](docs/gifs/chat-send.gif)

Phi's transcript-first architecture isn't a gimmick. It's fundamental to how
the program works, letting agents coordinate through the transcript with
`phi send`, `phi queue`, and the `board` tool.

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

If an extension requires an integration point that doesn't exist, just ask the
agent to add one. This often takes only a handful of lines of C.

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
An agent can inspect its theme across different scenes, terminal sizes, and
animation frames as it develops it.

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
