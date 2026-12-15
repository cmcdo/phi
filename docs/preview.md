# Offline UI previews

From the source checkout, run `make preview` after changing C code. This
builds Phi and a separate `build/preview` helper using `pkg-config` and the
PangoCairo development files. Regular builds and `/restart` do not build
the helper or require graphics libraries. Theme edits need no rebuild.

```sh
./phi preview --output build/current.png
./phi preview --theme phi --size 80x24 --output build/narrow.png
./phi preview --theme-file ./dusk --size 120x40 --output build/wide.png
./phi preview --scene tools --expanded --output build/tools.png
./phi preview --scene editor --mode block --output build/block.png
./phi preview --scene stream --time 4200 --output build/stream.png
./phi preview --scene board --output build/board.png
./phi preview --scene welcome --time 120 --output build/frame.png
./phi preview --scene departure --time 200 --output build/departure.png
```

The default is `conversation` at 100×36, using the selected theme, writing
`preview.png` in the current directory. `--theme NAME` includes inline
`phi.config` settings. `--theme-file FILE` instead applies a standalone draft
to the built-in defaults, ignoring personal overrides. Nothing is installed.
`--time` is milliseconds from scene start, not a delay. `departure` starts
at the first turn to preview the welcome exit without sending a prompt. Use the same theme,
font, dimensions and time to compare frames. Run `./phi preview --help` for
all options and `make check-preview` for the offline smoke tests.

The scenes use sample data, not the real board, and never send a prompt or
run a tool. To inspect a particular **saved** transcript, use
`./phi preview --chat ID --scroll 10 --output build/chat.png`. Scroll is in
rows above the bottom. This reads committed messages, not the live editor
or streaming buffer. It doesn't mark a chat seen or rebuild its index. The
PNG can contain private data; it is written with mode 0600.

The helper runs Phi's actual layout and drawing code on an in-memory screen.
It renders 10×20 pixel cells using a 16 px monospace font (`--font FAMILY`).
Font fallback, terminal default colours and cursor style can differ from a
particular terminal. Check interactive input and animation in a terminal too.
