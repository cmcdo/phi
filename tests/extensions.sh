#!/bin/sh
# Run from the source root. Exercise real rebuilds without touching ./phi.
set -eu
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cp -r Makefile src "$work/"
mkdir -p "$work/tests" "$work/extensions/place"
sed -n '/^```c$/,/^```$/ { /^```/!p; }' docs/extensions.md > "$work/extensions/place/place.c"
cd "$work"
export XDG_STATE_HOME="$work/state" XDG_CONFIG_HOME="$work/config"
mkdir extensions/note
cat > extensions/note/note.c <<'C'
#include "extensions.h"
static bool note(const char *cwd, Buf *instructions)
{
    (void)cwd;
    return buf_append_str(instructions, "\nFrozen note.");
}
static void paint(const WidgetFrame *frame)
{
    frame->cells[0].codepoint = 'X';
    frame->cells[frame->stride + 2].codepoint = 'Y';
}
static const WidgetSize sizes[] = {{3, 2}};
static const ExtensionWidget stamp = {.sizes = sizes, .size_count = 1, .draw = paint};
static bool enabled;
static bool prompt(const Chat *chat, const char *text, Buf *context)
{
    (void)chat; (void)context;
    enabled = *text == '+';
    return true;
}
static bool active(const Chat *chat)
{
    return enabled && !chat->temporary;
}
static bool read_note(const JsonDoc *args, const char *cwd, const char *id, Buf *out)
{
    (void)args; (void)cwd; (void)id;
    return buf_append_str(out, "prompt tool ran");
}
static const ExtensionTool tools[] = {{"read_note", "Read", "{\"type\":\"object\"}", read_note}};
const Extension extension_note = {.local_model = "demo", .local_port = 8080,
    .local_context_window = 250112,
    .instructions = note, .widget = &stamp, .prompt = prompt,
    .tools = tools, .tool_count = 1, .tools_active = active};
C
cat > tests/unit.c <<'C'
#include "agent.h"
#include "extensions.h"
#include "transcript.h"
#include "tools.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv)
{
    static ModelList models = {.count = 1, .items = {{.slug = "cloud"}}};
    extensions_add_models(&models);
    extensions_add_models(&models);
    assert(models.count == (argc == 1 ? 2 : 1));
    assert(models_find(&models, "cloud"));
    if (argc == 1) assert(models.items[1].context_window == 250112);
    static Completion menu;
    const char query[] = "/model local:";
    complete(query, strlen(query), strlen(query), &models, "cloud", ".", &menu);
    assert(menu.count == (argc == 1 ? 1 : 0));
    if (argc == 1) assert(strcmp(menu.items[0].text, "local:demo") == 0);
    Chat chat;
    Buf out, attach;
    buf_init(&out, 4096);
    buf_init(&attach, 4096);
    Theme theme;
    assert(theme_builtin(&theme));
    const char settings[] = "welcome.renderer note\n";
    assert(theme_parse(&theme, settings, strlen(settings), &out));
    assert((theme.welcome_widget != nullptr) == (argc == 1));
    Rows rows;
    rows_init(&rows, 10);
    int interval = -1;
    WelcomeFrame frame = {.available_rows = 2, .interval_ms = &interval};
    assert(transcript_welcome(&theme, nullptr, 0, "", nullptr, 0, frame, &rows));
    assert(interval == 0);
    if (argc == 1) {
        assert(rows.count == 2 && rows_at(&rows, 0)[1].codepoint == 'X');
        assert(rows_at(&rows, 1)[3].codepoint == 'Y');
    } else {
        assert(rows.count == 0);
    }
    rows_free(&rows);
    theme_free(&theme);
    if (argc == 1) {
        if (!agent_new_chat(&chat, "test", "low", false)) {
            return 1;
        }
        assert(strstr(chat.instructions_json.data, "docs/agent.md"));
        assert(strstr(chat.instructions_json.data, "docs/extensions.md"));
        assert(strstr(chat.instructions_json.data, "src/extensions.h"));
        assert(strstr(chat.instructions_json.data, "Frozen note."));
        assert(tool_run("place", "{}", 2, chat.cwd.data, chat.id, "[]", &out, &attach, nullptr));
        assert(strstr(out.data, "not available"));
        assert(tool_run("place", "{}", 2, chat.cwd.data, chat.id, chat.tools_json.data, &out, &attach, nullptr));
        assert(strcmp(out.data, chat.cwd.data) == 0);
        assert(!strstr(chat.tools_json.data, "read_note"));
        assert(extensions_prompt(&chat, "+", &out));
        assert(strstr(chat_tools(&chat)->data, "place"));
        assert(tool_run("read_note", "{}", 2, chat.cwd.data, chat.id, chat_tools(&chat)->data, &out, &attach, nullptr));
        assert(!strcmp(out.data, "prompt tool ran"));
        assert(!strstr(chat.tools_json.data, "read_note"));
        assert(extensions_prompt(&chat, "-", &out));
        assert(!strcmp(chat_tools(&chat)->data, chat.tools_json.data));
        assert(tool_run("read_note", "{}", 2, chat.cwd.data, chat.id, chat_tools(&chat)->data, &out, &attach, nullptr));
        assert(strstr(out.data, "not available"));
        assert(!strstr(chat_tools(&chat)->data, "\"name\":\"restart\""));
        chat.can_restart = true;
        assert(extensions_prompt(&chat, "+", &out));
        assert(strstr(chat_tools(&chat)->data, "\"name\":\"restart\""));
        assert(strstr(chat_tools(&chat)->data, "read_note"));
        assert(!strstr(chat.tools_json.data, "\"name\":\"restart\""));
        chat.can_restart = false;
        assert(extensions_prompt(&chat, "-", &out));
        assert(!strcmp(chat_tools(&chat)->data, chat.tools_json.data));
        puts(chat.id);
    } else {
        assert(chat_open(&chat, argv[1]));
        assert(strstr(chat.instructions_json.data, "Frozen note."));
        assert(strstr(chat.tools_json.data, "\"place\""));
        assert(tool_run("place", "{}", 2, chat.cwd.data, chat.id, chat.tools_json.data, &out, &attach, nullptr));
        assert(strstr(out.data, "disabled or removed"));
        chat_close(&chat);
        assert(agent_new_chat(&chat, "test", "low", false));
        assert(!strstr(chat.instructions_json.data, "Frozen note."));
        assert(strcmp(chat.tools_json.data, tools_definitions_json()) == 0);
    }
    chat_close(&chat);
    buf_free(&out);
    buf_free(&attach);
}
C
make -s phi build/unit
id=$(./build/unit)
mkdir extensions/copy
sed 's/extension_place/extension_copy/' extensions/place/place.c > extensions/copy/copy.c
make -s phi build/unit
if ./build/unit 2>errors; then exit 1; fi
grep -q 'duplicate tool: place' errors
# Disabled code must not even compile. Both the old chat and a brand new
# one should behave exactly as if those directories had been removed.
mkdir -p "$XDG_CONFIG_HOME/phi2"
rc="$XDG_CONFIG_HOME/phi2/phi.config"
printf 'theme phi\n  disable copy\ndisable note\ndisable place\n' > "$rc"
echo '#error disabled extension compiled' > extensions/copy/broken.c
make -s phi build/unit
./build/unit "$id"
printf 'disable copy\n' > "$rc"
make -s phi build/unit
./build/unit >/dev/null
rm -r extensions
make -s phi build/unit
./build/unit "$id"
