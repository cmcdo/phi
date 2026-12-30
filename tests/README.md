# Testing Phi

Run from the checkout root. For a normal change:

```sh
make check
make -s phi
./phi check
```

`make check` runs the C suite with AddressSanitizer and UndefinedBehaviorSanitizer,
then [rebuilds with sample extensions](extensions.sh) in a temporary checkout.
Some tests deliberately feed Phi damaged data. Expect diagnostics on stderr;
check the exit status of **the whole command**, not just the C suite's count.
The count can vary with linked extensions. `./phi check` checks startup with
your configuration without sending a prompt.

## Where to add a regression

| Behaviour | File |
| --- | --- |
| Buffers, JSON, HTTP, SSE, TLS settings | [protocol.c](unit/protocol.c) |
| Saved chats, refresh, history index, run records | [chat.c](unit/chat.c) |
| Branching, steering, runner lifetime, publication, events | [runner.c](unit/runner.c) |
| Tools, patches, background jobs | [tools.c](unit/tools.c) |
| Saved request bytes, replay, images, legacy attachments | [media.c](unit/media.c) |
| Theme parsing, palette, animation | [theme.c](unit/theme.c) |
| Transcript blocks, wrapping, tables, tool output | [transcript.c](unit/transcript.c) |
| UI frames, terminal diffs, cursor state | [screen.c](unit/screen.c) |
| Key decoding, configuration, board, bindings, completion | [input.c](unit/input.c) |
| Editor motions, selection, operators, repeat | [editor.c](unit/editor.c) |

Use `CHECK` from [test.h](unit/test.h). Keep helpers local unless more than
one file needs them. The Makefile compiles each `tests/unit/*.c` separately;
it does **not** discover test functions. Declare a new test in `test.h` and
call it from [the harness](unit.c). Put filesystem tests after
`make_test_directory()`, which redirects HOME and the XDG directories.
Keep the `job` and `run` entry points: the suite launches itself as a child.

## Additional checks

- **Layout or animation:** `make check-preview` uses PangoCairo and `pkg-config`.
  See [offline previews](../docs/preview.md) for comparing frames. The preview
  and terminal share `ui_state.c` and `ui_draw.c`; the preview does not run the
  terminal input loop.
- **Chat benchmark:** `make build/bench_chat` only builds the diagnostic.
  Running it requires a saved chat and opens a real
  TLS connection. It is not part of `make check`.
- **Terminal:** after `make phi`, run `python3 tests/shell.py ./phi` to test
  `/term` in a real PTY.
- **Offline UI benchmark:** `python3 tests/bench_ui.py` measures startup time
  and memory on Linux using synthetic chats with 0 and 400 turns.
