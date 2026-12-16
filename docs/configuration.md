# phi.config

Phi reads `~/.config/phi2/phi.config` (or `$XDG_CONFIG_HOME/phi2/phi.config` when
that variable is an absolute path). No file is required. For example:

```text
# Start from a named theme, then override individual settings.
theme phi
set accent #efad86
set glyph.prompt "❯"

bind <C-b> /board
bind <C-e> /extensions
bind insert jj <Esc>
bind normal <Space>a ggVG

disable notes
```

Use one directive per line, without a leading slash. Comments go on their
own lines. This file is data: no shell expansion or startup commands.
Use `/restart` after editing by hand. Phi's own commands update individual
lines, leaving comments and unrelated settings alone.

If `phi.config` doesn't exist, Phi still reads the old `theme` and `bindings`
files. The first settings change copies those values into `phi.config` without
modifying the old files. Once `phi.config` exists it takes precedence, even if empty.

## Appearance

`theme NAME` selects a theme from `themes/` or the built-in `phi`. `/theme NAME`
changes it immediately. `set KEY VALUE` applies any [theme setting](themes.md)
after that theme loads. To keep everything in one file, omit `theme` and use
`set` lines over the built-in defaults.

## Keys

Enter sends immediately. With an empty composer, press `Esc` or `Ctrl-C`
to take back a prompt that started a turn. This restores the text, cursor
and attachments without adding the prompt to saved history. There's no timer:
retraction ends at the first visible reply, tool work or compaction. A request
may already have reached the provider. Queued messages and steering sent
during another turn are separate. After output starts, `Esc` in normal mode
or `Ctrl-C` stops the turn as usual.

Drag to select transcript text. Hold at the top or bottom edge to scroll,
move back inside to pause, and release to copy the entire selection.

`/bind` lists bindings. `/bind [MODE] CHORD` inspects one. Add an action to
create or replace it; `/unbind [MODE] CHORD` removes it. These changes are
immediate. Modes are `insert`, `normal`, `replace` and `visual` (including
line and block). Omit the mode or use `chat` for all editor modes. A more
specific mode takes precedence. `board` applies while browsing chats, not
while typing a search or name. Only `term` bindings intercept shell input.

```text
bind normal <C-b> /board
bind board <C-b> /board
bind board <C-f> <Slash>
bind chat <C-t> /term
bind term <C-t> /term
```

Here Ctrl-B opens the board from normal mode and closes it on the board.
Ctrl-F starts a search there. Ctrl-T toggles the shell without losing a draft.

A slash command runs directly, without typing over your draft. Any other
action is a non-recursive key sequence. Use `<Esc>`, `<Space>`, `<CR>`,
`<C-j>` (newline), `<Tab>`, `<BS>`, `<Del>`, `<Left>`, `<Right>`, `<Up>`,
`<Down>`, `<Home>`, `<End>`, `<PageUp>`, `<PageDown>`, `<C-b>` and other
Ctrl letters. `<lt>` types a literal `<`, `<Slash>` a literal `/`. Chords can contain up to eight
keys. An incomplete chord returns to ordinary input after 650 ms.

## Board and terminal

`/board` groups chats under Starred, Working (including background turns),
New and Saved. Use `j`/`k` or arrows to move, Enter to open, `s` to star,
and Space to fold a section. `/` filters the listed chats by title, directory
or ID, including folded sections. Enter keeps the filter; Esc clears it.
`r` sets a replacement title. Enter saves, an empty name restores the original,
and Esc cancels. Names are stored separately from conversation history.

`/term` opens a centered terminal over the chat. Each Phi window has one
interactive `$SHELL`, started in the current chat's directory. Ctrl-\ hides it; `/term` resumes it, even after switching chats.
Type `exit` to close it. Shell input and output are not added to the chat.
The shell lasts only until it exits or Phi quits or restarts.

Terminal support is optional. Build Soot's `build/libsoot-core.a` in `~/soot`
then `/restart`, or use `make SOOT_DIR=/path/to/soot`. `make SOOT_CORE=`
builds without the terminal.

## Extensions

`/extensions` lists [extension folders](extensions.md) beside
the executable and shows which are linked into the running binary. Move with
`j`/`k` or arrows, Enter for details, Space to toggle, Esc to go back. Or use
`/extensions info NAME`, `/extensions enable NAME`, `/extensions disable NAME`.

Folders are enabled by default. Each `disable NAME` excludes one folder from
compilation and linking on the next build. Run `/restart` to apply in a source
checkout. A prebuilt executable without a Makefile needs an external rebuild.
Linked extensions are trusted native code, not sandboxed plugins. Existing
chats keep their original instructions and ordinary tool schemas. Extensions can
opt into [prompt-scoped tools](extensions.md). Running workers finish on the
binary they started with.
