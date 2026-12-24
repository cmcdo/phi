# Phi

Phi is a minimal coding agent for the terminal, written in C.

![The blue drains from Phi’s splash screen, leaving the letters in bone white.](docs/gifs/splash.gif)

I borrowed a lot from [Pi](https://pi.dev/), Mario Zechner’s wonderfully minimal coding agent. My favourite thing about Pi is that when something about the agent bothers you, you can ask the agent to fix it. I wanted that to extend all the way down to the C source of the program I was running.

Incidentally, “Phi” was already a fairly crowded name for a coding agent, and I apologise for making it worse. There’s also [phi-agent](https://github.com/hibuka-labs/phi-agent), a Rust agent framework, [Phi for VS Code](https://github.com/gnassro/phi), built on Pi, and [a lovely, lean Phi written in Go](https://github.com/pulseaiclub/phi).

[Build and run](#build-and-run) · [The board](#extras) · [Configuration](docs/configuration.md) · [Writing an extension](docs/extensions.md)

## Transcript first

**The transcript is the chat.** The window is just one way of looking at it.

I can start a job on my desktop, close the terminal, SSH in from my laptop and pick it up there. Or I can leave both windows open and watch the same answer arrive in both. Opening a second window doesn’t fork the conversation. If I actually want a fork, there’s `/branch`.

A saved chat lives in a [JSONL file](src/chat.c). While there’s work to do, a [runner](src/runner.c) holds a lock for that chat and processes its queue. The windows follow along. They need to be looking at the same state on the same host; copying the file between computers isn’t synchronisation.

That also makes it quite cheap to open a chat:

![Empty chat: 1.7 ms to first frame, 2.0 MiB private memory. Approximately 400k text tokens: 4.1 ms, 3.8 MiB.](docs/images/opening.svg)

<details>
<summary>What did I measure?</summary>

I timed `./phi --resume ID` from launch to the first complete frame written to a 100×32 pseudoterminal, then sampled private memory from `/proc/PID/smaps_rollup` 40 ms later. These are medians of 11 launches on a Ryzen 9 9900X running Linux, with warm files, a local model list and no extensions. No model request is involved.

The empty chat has just a header. The other is 400 synthetic turns of repeated English text, about 100 tokens per question and 900 per answer, or 1.77 MB on disk. Neither is compacted. The token count is an estimate for the message text, not a provider’s context meter. A session full of tool output, images and reasoning can look quite different.

</details>

### One chat can talk to another

`phi send` puts a prompt in another chat’s queue. If that chat is busy, the prompt waits its turn. It’s a shell command, so the agent can use it too.

![Two chats side by side. The design agent sends a link colour to the site chat, which uses it in CSS.](docs/gifs/chat-send.gif)

*Illustrated example with two sample chats. The long string after `send` is the destination chat’s ID, not its title.*

```sh
./phi ls
./phi send 20261212-104203-a81c0d 'Use #8DA4FF for links.'
```

Substitute an ID from `./phi ls`. To watch that chat, run `./phi --resume ID`.

## Changing Phi from inside Phi

Here’s the bit I built it for. I asked for a colour palette, then asked Phi to write an extension that would give hex codes matching backgrounds. Watch the **original answer** when Phi restarts.

![Astra writes a C extension, Phi restarts, and the six hex codes already in the transcript light up in their own colours.](docs/gifs/astra-swatches.gif)

*An actual GPT-6.3 Astra session on a development build, sped up. The tool display differs a little from the public build. The extension didn’t exist when the chat started.*

I like being able to change anything. I’m less keen on remembering, three months later, which bits are Phi and which bits I added on a Tuesday afternoon.

So I keep personal changes in `extensions/NAME/`. An extension is ordinary C, compiled into the same executable. For the one above, the interesting question was **when should Phi call it?** After laying out a row of the transcript, just before drawing it. That’s the `style_row` hook. Nothing had to rewrite the old messages.

If the [hook you want](src/extensions.h) doesn’t exist, ask the agent to add a call where it belongs. Or just edit Phi. It’s all the same program.

I stuck to C23 and kept the dependencies small partly because I wanted that loop to be quick. On the machine above, a clean build took **0.92 s**. Changing `keys.c` and relinking took **0.14 s**. `/restart` runs `make`, checks the new binary and reopens the chat.

Git ignores `extensions/`. To undo an extension, remove its directory and rebuild. Only build code you trust: extensions run with the same permissions as Phi.

[Write your first extension](docs/extensions.md) · [A map of the source for coding agents](docs/agent.md)

## Themes

![Switching themes in Phi, from the Gothic wordmark to a spinning wireframe, a pixel terminal theme, a koi pond and a black hole.](docs/gifs/themes.gif)

`/theme` lists installed themes. `/theme phi` gets you back to the built-in one. The others in the GIF are from my own setup. Themes live in `~/.config/phi2/themes/`.

The useful bit for a multimodal agent is that it can **see what it’s making**. It can render a draft to a PNG, read the image, notice that the composer looks odd at 80 columns and try again. The preview uses the same layout and drawing code as the terminal.

```sh
make preview
./phi preview --scene welcome --time 1800 --output splash.png
./phi preview --scene tools --size 80x24 --output narrow.png
./phi preview --scene board --size 120x36 --output board.png
```

Add `--theme-file ./dusk` to try a draft without installing it. The preview helper needs `pkg-config` and the PangoCairo development files. The terminal client doesn’t.

[Theme settings](docs/themes.md) · [Preview scenes and animation timing](docs/preview.md)

## Build and run

On Linux you’ll need GNU Make, a C23 compiler (I use GCC 14) and OpenSSL **3.5 or newer** with development headers and `X25519MLKEM768` support.

```sh
git clone https://github.com/cmcdo/phi.git
cd phi
make
./phi check
./phi login
./phi
```

`./phi login` signs in with your ChatGPT account. `./phi check` tests startup without sending a prompt. `make check` runs the test suite.

Phi can run shell commands and change files as your user. Start it in a project you trust.

## Extras

**The board.** `./phi board` from a shell, or `/board` from a chat. Leave it open in a second terminal to see which agents are working and which have something new for you.

![Phi’s board with sample chats grouped under Starred, Working, Inbox and Saved.](docs/images/board.png)

Use `j` and `k` to move, `/` to filter, `s` to star, `r` to rename and Enter to open a chat.

**Background agents.** `--bg` prints the new chat’s ID, so you can do this:

```sh
id=$(./phi --bg 'Find the slowest test and explain why it is slow.')
./phi send "$id" 'Suggest a smaller test that catches the same bug.'
./phi --resume "$id"
```

**Bindings.** Put `bind <C-b> /board` in `~/.config/phi2/phi.config` and restart. Now Ctrl-B opens the board without replacing your draft. `/bind` lists your bindings.

**Terminal.** On builds with [terminal support](docs/configuration.md#board-and-terminal), `/term` opens a shell over the chat. `Ctrl-\` hides it without killing it. `/term` brings it back.

**One prompt, no UI.** `./phi -p 'What changed in the last commit?'` prints the answer to stdout.

[Configuration and keys](docs/configuration.md) · [MIT licence](LICENSE)
