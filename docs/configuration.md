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

`/bind` lists bindings. `/bind [MODE] CHORD` inspects one. Add an action to
create or replace it; `/unbind [MODE] CHORD` removes it. These changes are
immediate. Modes are `insert`, `normal`, `replace` and `visual` (including
line and block). Omit the mode for a global binding. A mode-specific binding
takes precedence over a global one with the same chord.

A slash command runs directly, without typing over your draft. Any other
action is a non-recursive key sequence. Use `<Esc>`, `<Space>`, `<CR>`,
`<C-j>` (newline), `<Tab>`, `<BS>`, `<Del>`, `<Left>`, `<Right>`, `<Up>`,
`<Down>`, `<Home>`, `<End>`, `<PageUp>`, `<PageDown>`, `<C-b>` and other
Ctrl letters. `<lt>` types a literal `<`. Chords can contain up to eight
keys. An incomplete chord returns to ordinary input after 650 ms.

## Extensions

`/extensions` lists [extension folders](../extensions/README.md) beside
the executable and shows which are linked into the running binary. Move with
`j`/`k` or arrows, Enter for details, Space to toggle, Esc to go back. Or use
`/extensions info NAME`, `/extensions enable NAME`, `/extensions disable NAME`.

Folders are enabled by default. Each `disable NAME` excludes one folder from
compilation and linking on the next build. Run `/restart` to apply in a source
checkout. A prebuilt executable without a Makefile needs an external rebuild.
Linked extensions are trusted native code, not sandboxed plugins. Existing
chats keep their original instructions and tool schemas, and running workers
finish on the binary they started with.
