#!/bin/sh
# Optional: run with make check-preview, without a terminal or model access.
set -eu
root=$PWD
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
export HOME="$work" XDG_CONFIG_HOME="$work/config" XDG_STATE_HOME="$work/state" XDG_CACHE_HOME="$work/cache"
cd "$work"
preview() { "$root/phi" preview "$@" >/dev/null; }
for scene in conversation tools board stream welcome editor; do
    preview --scene "$scene" --size 80x24 --output "$scene.png"
    # PNG signature and 800 x 480 IHDR, without requiring an image tool.
    test "$(od -An -tx1 -N24 "$scene.png" | tr -d ' \n')" = 89504e470d0a1a0a0000000d4948445200000320000001e0
done
test ! -e "$XDG_STATE_HOME"
preview --size 80x24
cmp preview.png conversation.png
cat > layout <<'EOF'
transcript.max_width 38
user.padding 2
user.padding_y 1
answer.padding 2
tool.padding 1
tool.padding_y 1
tool.spacing 2
prompt.min_rows 2
prompt.max_percent 50
prompt.padding_y 1
prompt.border_style double
header.left "φ  {path}"
header.right {model}
welcome.position top
board.gap 2
board.new ◆
board_highlight #154530
EOF
for scene in conversation tools board welcome editor; do
    preview --scene "$scene" --size 80x24 --theme-file layout
    if cmp -s preview.png "$scene.png"; then exit 1; fi
    preview --scene "$scene" --size 1x1 --theme-file layout
done
case " $* " in
*" blackhole "*)
    hole=blackhole.theme
    printf 'welcome.renderer blackhole\nwelcome.transition collapse\nwelcome.transition.ms 680\n' > "$hole"
    preview --theme-file "$hole" --scene welcome --output sky.png
    preview --theme-file "$hole" --scene welcome --time 320
    if cmp -s preview.png sky.png; then exit 1; fi
    preview --theme-file "$hole" --scene departure --time 320 --output shrinking.png
    if cmp -s preview.png shrinking.png; then exit 1; fi
    preview --theme-file "$hole" --scene departure --time 620
    if cmp -s preview.png shrinking.png; then exit 1; fi
    preview --theme-file "$hole" --scene departure --size 1x1
    ;;
esac
printf 'reply_glyph 116\nuser_background 235\nsyntax_operator 13\n' > indexed
printf 'reply_glyph #87d7d7\nuser_background #262626\nsyntax_operator #ff00ff\n' > rgb
preview --theme-file indexed --output indexed.png
preview --theme-file rgb --output rgb.png
cmp indexed.png rgb.png
preview --scene stream --size 80x24 --time 1500
if cmp -s preview.png stream.png; then exit 1; fi
preview --scene tools --expanded --size 80x24
if cmp -s preview.png tools.png; then exit 1; fi
for mode in insert normal visual line block replace; do
    preview --scene editor --size 40x10 --mode "$mode" --output "$mode.png"
done
test "$(sha256sum insert.png normal.png visual.png line.png block.png replace.png | cut -d' ' -f1 | sort -u | wc -l)" -eq 6
mkdir -p config/phi2/themes
cat > config/phi2/themes/sample <<'EOF'
background #102030
welcome.gesture 100
welcome.frame
welcome.row "(-_-)"
welcome.frame
welcome.row "(o_o)"
welcome.intro 1
EOF
preview --scene welcome --theme-file config/phi2/themes/sample --output intro.png
preview --scene welcome --theme sample
cmp preview.png intro.png
preview --scene welcome --theme sample --time 100
if cmp -s preview.png intro.png; then exit 1; fi
test ! -e config/phi2/phi.config
mkdir -p state/phi2/chats
cp "$root/tests/preview/conversation.jsonl" state/phi2/chats/preview.jsonl
preview --chat preview --size 64x16 --output saved.png
preview --chat preview --size 64x16 --scroll 12
if cmp -s preview.png saved.png; then exit 1; fi
if preview --chat preview --output state/phi2/chats/preview.jsonl 2>/dev/null; then exit 1; fi
cmp state/phi2/chats/preview.jsonl "$root/tests/preview/conversation.jsonl"
test "$(find state -type f | wc -l)" -eq 1
for bad in '--size 0x8' '--size 80x24z' '--scene bad' '--time -1' '--chat ../bad' '--theme missing'; do
    if preview $bad 2>/dev/null; then exit 1; fi
done
echo 'Preview checks passed'
