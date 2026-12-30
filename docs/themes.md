# Themes

Try a draft without installing it: `make preview` then
`./phi preview --theme-file ./dusk --output build/dusk.png`.
See [offline previews](preview.md) for scenes and animation timing.

A theme is a plain text file, one setting per line:

```
# A comment.
accent        #ff9e64
glyph.user    "> "
spinner.word  Pondering…
spinner.word  Brewing…
```

- The value is the rest of the line, with spaces at either end removed.
  Put it in double quotes to keep them; inside quotes, `\"` is a quote
  and `\\` a backslash.
- Themes live in `~/.config/phi2/themes/NAME`. A name uses `a-z`, `0-9`,
  `-` and `_`. Each file starts from the shared base described in the tables
  below. Without a file named `phi`, the default `/theme phi` applies
  [Inscription](../src/default_theme.inc) over that base. Custom themes do not inherit
  the animated Gothic wordmark, colours or layout.
- `/theme` names the themes there are. `/theme NAME` switches to one and
  updates `theme NAME` in `~/.config/phi2/phi.config`. You can also put any
  setting below in that file with a `set` prefix, e.g. `set accent #ff9e64`.
  Inline settings apply on top of the selected theme. See [phi.config](configuration.md).
- A list (marked *list* below) is given by repeating its key. The first
  item in a file replaces the built-in list.
- Any other setting may appear once. An unknown key, a bad value or a
  setting given twice is an error. The error names the line, and Phi will
  not start (or `/theme` keeps the current theme).

## Colours

Use `#rrggbb`, a decimal terminal palette index (`0`–`255`), or `default`
for the terminal's own colour. Indexed colours are sent to the terminal as
indices, not converted to RGB. Offline previews use the xterm palette, so
custom terminal palettes can look different.

| key | colours | built in |
|-----|---------|----------|
| `background` | every empty cell | `#161918` |
| `text` | the answer, the prompt's text | `#e6e7df` |
| `muted` | notices, the status line, the welcome's lines, quotes | `#a0a9a3` |
| `faint` | rules, the time a turn took | `#717c77` |
| `accent` | headings, bullets, the welcome's title | `#efad86` |
| `panel` | the raised layer behind the prompt and your messages | `#282e2c` |
| `user_text` | your messages | `#f2eee6` |
| `user_glyph` | the glyph (rail) before your messages | `#efad86` |
| `reasoning` | thinking (in italics) | `#94a098` |
| `code` | `code` and code blocks | `#c9bbef` |
| `code_background` | behind code | `#1c211f` |
| `tool` | tool call titles | `#c4cdc6` |
| `tool_text` | tool output | `#99a69e` |
| `success` | the mark and glyph of a call that worked | `#98d2a3` |
| `error` | errors, and the mark and glyph of a call that failed | `#ff9189` |
| `spinner` | the spinner | `#efad86` |
| `insert`, `normal`, `visual` | the prompt's glyph in each mode, and `{mode}` | `#efad86`, `#a1ccbc`, `#c9bbef` |
| `selection` | behind the text selected in visual mode | `#43544e` |
| `art` | the welcome picture | `#efad86` |

### Optional colour overrides

Set only the roles you want to change. An omitted role follows the base
colour even when you change that colour later in `phi.config`. For example,
`syntax_function` follows `accent` until you give it its own value. Setting
it to `default` explicitly asks for the terminal foreground instead.

| Key | What changes | When omitted |
|---|---|---|
| `border` | prompt rules, Markdown rules and quote bars | `faint` |
| `user_background` | message band and edges (`user.panel on`) | `panel` |
| `prompt_background` | editor band and edges (`prompt.panel on`) | `panel` |
| `prompt_text` | editor text | `text` |
| `prompt_command` | slash commands and selected completion labels | `accent` |
| `replace` | Replace mode glyph and coloured mode indicator | `accent` |
| `footer_text`, `footer_background` | status line | `muted`, `background` |
| `reply_glyph` | mark before the answer | `text` |
| `heading`, `bullet` | Markdown headings and list markers | `accent` |
| `quote` | quoted text | `muted` |
| `table_border` | Markdown table grid | `faint` |
| `inline_code`, `inline_code_background` | backtick spans | `code`, `code_background` |
| `code_text` | ordinary text in fenced blocks | `text` with a language, otherwise `code` |
| `code_label` | language name | `muted` |
| `syntax_keyword`, `syntax_function` | keywords and calls | `accent` |
| `syntax_number`, `syntax_string` | literals | `code` |
| `syntax_comment` | comments | `muted` |
| `syntax_operator` | operators | ordinary code text |
| `diff_added`, `diff_removed` | changed lines and counts | `success`, `error` |
| `diff_context` | unchanged lines | `muted` in edits, ordinary code text in fences |
| `diff_added_background`, `diff_removed_background`, `diff_context_background` | line fills in edits and fenced `diff`/`patch` blocks | surrounding tool or code background |
| `tool_heading` | call titles and edit labels | `tool` for calls, `text` for edits |
| `tool_background` | calls, output, summaries, jobs and edits | `background` |
| `tool_success`, `tool_error` | tool status marks and glyphs | `success`, `error` |
| `tool_rule` | tool output gutter | `faint` |
| `tool_summary` | compact activity summaries | `muted` |
| `tool_hover` | hovered group background | `panel` |
| `welcome_title_color`, `welcome_text` | welcome title and lines | `accent`, `muted` |

For example, give code and edits their own colours without changing status
marks, the board or the rest of the palette:

```text
syntax_keyword          #ddb8ff
syntax_function         #87d8d4
syntax_number           #ffc692
syntax_operator         #ef96b0
diff_added              #9fe0c3
diff_added_background   #1e3636
diff_removed            #ffb1b9
diff_removed_background #402631
```

## Glyphs

At most four columns each; `""` for none.

| key | where | built in |
|-----|-------|----------|
| `glyph.prompt` | before the prompt, in `accent` in insert mode and the mode colour otherwise | `❯` |
| `glyph.user` | before your messages | `❯` |
| `glyph.reply` | before each answer | `●` |
| `glyph.tool` | before tool calls; green or red once the call has worked or failed | `•` |
| `glyph.output` | before tool output | `↳` |
| `glyph.bullet` | list items | `•` |
| `glyph.done` | before the time a turn took | `✧` |
| `glyph.notice` | before notices | `·` |
| `glyph.ok`, `glyph.fail` | at the right of a call, once it has finished | both empty |

## Layout

The shared base uses fine rules above and below the composer. Inscription keeps
those rules, removes the prompt and message glyphs, and uses two columns of internal padding.

| key | values | built in |
|-----|--------|----------|
| `layout.anchor` | `bottom`: the chat sits on the prompt. `top`: it hangs from the top until it fills the screen | bottom |
| `layout.margin` | columns kept free left and right, 0–8 | 1 |
| `layout.gap` | blank rows between blocks and above the prompt panel, 0–2; no extra gap before a direct reply | 1 |
| `transcript.max_width` | centre the transcript within this many columns, including padding; 0–2000, 0 uses all available space | 0 |
| `user.padding`, `answer.padding`, `tool.padding`, `prompt.padding` | extra columns inside each side, 0–8 | 0 |
| `user.padding_y`, `answer.padding_y`, `tool.padding_y`, `prompt.padding_y` | extra rows above and below each block, 0–3 | 0 |
| `tool.spacing` | blank rows between consecutive tool blocks, 0–3; never splits a call from its result | consecutive expanded calls touch, otherwise `layout.gap` |
| `scroll.lines` | rows per mouse wheel notch, 1–50 | 3 |
| `user.panel` | your messages sit on the panel | on |
| `user.bold` | your messages in bold | off |
| `prompt.panel` | the prompt sits on the panel | off |
| `panel.edges` | half-height rows of the panel above and below it, so it looks padded | off |
| `panel.rail` | the user and prompt glyphs run down every row, not just the first | off |
| `prompt.border` | rules: `none`, `above` the prompt, or `both` above and below | both |
| `prompt.border_style` | `single`, `heavy` or `double` horizontal rules | single |
| `prompt.min_rows` | preferred number of text rows even for an empty draft, 1–50 | 1 |
| `prompt.max_rows` | maximum text rows, 1–50 | 10 |
| `prompt.max_percent` | cap text rows at this percentage of screen height, 1–90; 0 means exactly one third | 0 |

Height caps take precedence over the minimum. Extra horizontal padding drops
away on narrow screens. The width cap does not shrink the composer or status lines.

## Board

`board.padding` adds 0–8 columns inside each margin (default 0). `board.gap`
puts 0–2 rows between groups (default 1). `board.new` is the new-chat mark
(`●`); `board.failed` falls back to `glyph.fail` and then `✗`. Marks have
two visible columns. Working chats use the existing animated spinner.

| colour | inherits |
|---|---|
| `board_title`, `board_selected`, `board_new_color` | `accent` |
| `board_heading` | `muted` |
| `board_highlight` (selected row background) | `panel` |
| `board_failed_color` | `error` |

## Header and status line

| key | | built in |
|-----|-|----------|
| `header.left`, `header.right` | templates at the top of the chat; leave both empty to hide the header | empty |
| `header_text`, `header_background` | header colours | `muted`, `background` |
| `footer.left` | template, from the left | `{mode}` |
| `footer.right` | template, against the right | `{model} · {effort}` |
| `footer.mode` | how `{mode}` looks: `plain` (muted like the rest), `color` (the mode's colour, bold) or `badge` (reversed) | plain |
| `footer.gap` | blank rows between the prompt and the status line, 0–2 | 0 |

Templates in the header, status line and welcome take `{mode}`
(INSERT/NORMAL), `{model}`, `{effort}`, `{path}` (the working directory),
`{chat}` (its id), `{usage}` ("12.3k context · 80% cached") and
`{elapsed}` (how long the running turn has taken). Any other `{name}` is
an error.

## Tools

| key | | built in |
|-----|-|----------|
| `tool.title` | template for a call's title: `{name}`, `{Name}` (capitalised, underscores as spaces: `Apply patch`), `{detail}` (the command, the path, the files of a patch, the job, or for other tools their first text argument) | `{Name}  {detail}` |
| `tool.title.NAME` | the title for one tool, e.g. `tool.title.bash "$ {detail}"` | |
| `tool.output_rows` | the last rows of output shown, 0–20 (0 hides all) | 1 |
| `tool.compact` | group successful reads and shell commands, counting failures; keep file changes and jobs separate; `off` for individual calls | on |
| `tool.hide_output` | *list*: tools whose output is not shown | |
| `thinking` | show the model's reasoning summaries | off |

In compact mode, click a summary to inspect the commands and their exit codes.
File changes made with `write`, `edit` and `apply_patch` keep their own titles.
Where a preview was recorded, the title includes line counts; click to see the
preview. Shell commands are not treated as evidence of which files changed.
Successful jobs show their duration, not their last log line. Click to see
the command and output. Ctrl-O switches between compact and expanded views.

Compaction summaries start folded in the transcript. Click one to open or
close it. Folding doesn't change what the model sees.

The leading tool dot changes colour on completion. Themes can also set
`glyph.ok` or `glyph.fail` for an extra mark at the right.
A closing `[exit code 0]` is not shown, since the mark says it; the line
above it is. What is hidden is only not drawn: the whole output stays in
the chat for the model.

## The spinner and the done line

While a turn runs, the last row of the chat shows a spinner: `⠋ 12s · bash
3s`, or with words, `⠋ Working… (12s · bash 3s)`. After the turn, the time
it took stays at the left: `12s`, or with words, `Baked for 12s`.

| key | | built in |
|-----|-|----------|
| `spinner.frames` | the frames, one character each | `⠋⠙⠹⠸⠼⠴⠦⠧⠇⠏` |
| `spinner.summaries` | The hex pair sweeps back between summary lines and after a tool action. Actions appear immediately. While an answer streams, only the pair and optional timer remain. On in Inscription; `thinking` separately controls transcript visibility. | off |
| `spinner.fragments` | `on` shows two changing hex digits in `spinner` colour. The pair travels right, revealing each new summary behind it. With `spinner.pulse`, a highlight moves across the intact text at one column per three intervals (on in Inscription) | off |
| `spinner.interval` | milliseconds per frame, 16–5000 | 80 |
| `spinner.word` | *list*: words; each turn starts at a random one | none |
| `spinner.rotate` | seconds before the next word, 0 to keep one word | 0 |
| `spinner.pulse` | peak colour of a rolling bold highlight, replacing the frame and shimmer. It moves one letter per interval. A trailing `…` or `...` cycles through one, two and three dots | none |
| `spinner.shimmer` | a bright spot that runs across the word | on |
| `spinner.stats` | the elapsed time, and the tool running | on |
| `done.word` | *list*: "WORD for 12s", one at random | none |
| `done.clock` | add the time the turn ended: "· 13:57" | off |
| `done.rules` | Keep a muted `── 1m 12s ──` under successful turns lasting at least one minute. On in Inscription. | off |
| `done.fade` | Override the permanent success line with a three-second duration that fades over 400 ms. | off |
| `done.align` | `left` or `right` | left |

## The welcome

The first block of the chat: a title and lines, with a picture beside
them if the theme has one (below it if the window is too narrow). While nothing else is on the
screen it sits in the middle of it; when the chat begins, it slides to its
place with the chat below it.

| key | | built in |
|-----|-|----------|
| `welcome` | show it | on |
| `welcome.renderer` | `art` for theme pictures, `inscription` for Gothic PHI with a one-time drain from `accent` to `art` (Ebb), or a linked widget's extension name | art |
| `welcome.position` | vertical position while alone: `top`, `center`, `bottom` | center |
| `welcome.title` | template | `φ  phi` |
| `welcome.line` | *list* of templates | the path |
| `welcome.art` | *list*: the picture's rows | none |
| `welcome.glint` | colour of a single light moving down the centre of the art before the intro and every fourth idle turn when gestures or blinks are present | none |
| `welcome.blink` | *list*: the rows shown for a moment now and then | none |
| `welcome.keep` | keep it above the chat; `off` makes it go at the first prompt | off |
| `welcome.transition` | `none`, `slide`, `dissolve` or `collapse` | dissolve |
| `welcome.transition.ms` | how long that takes, 50–5000 | 400 |

If the named extension isn't linked or has no widget, Phi uses the theme's
ordinary artwork and caption instead. This lets you disable an extension
without first switching themes. See [widget hooks](extensions.md#theme-widgets).

With `welcome.keep off`, `collapse` lets the widget animate its own exit
in place; `dissolve` also stays put for widgets. Neither delays sending
the prompt. For ordinary artwork `collapse` dissolves in place.

The `art` picture can also move. A *gesture* is a few frames shown at an
interval:

```
# Two frames, 120 milliseconds each.
welcome.gesture 120
welcome.frame
welcome.row "(o o)"
welcome.row " \\_/ "
welcome.frame
welcome.row "(- o)"
welcome.row " \\_/ "
# Play gesture 1 when Phi opens.
welcome.intro 1
```

After the intro, the picture rests for a few seconds, then plays a gesture
two times in three and blinks the third. Phi wakes only when the picture
changes. Limits: 16 gestures, 128 frames, 1,024 frame rows, 16 rows a
picture.

## An example

```
# ~/.config/phi2/themes/dusk
background      #1a1b26
text            #c0caf5
accent          #ff9e64
panel           #24283b
glyph.user      ""
glyph.reply     ●
layout.anchor   top
prompt.border   both
footer.mode     badge
footer.left     "{mode}  {path}"
footer.right    "{model} · {effort}  {usage}"
spinner.word    Pondering…
spinner.word    Brewing…
spinner.rotate  4
done.word       Baked
done.word       Simmered
done.clock      on
welcome.keep    off
welcome.transition dissolve
```
