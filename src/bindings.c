#include "bindings.h"

#include "complete.h"
#include "screen.h"
#include "rc.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

static const struct {
    const char *name;
    KeyKind kind;
} named[] = {
    {"Esc", KEY_ESCAPE}, {"CR", KEY_ENTER}, {"Enter", KEY_ENTER}, {"Tab", KEY_TAB},
    {"BS", KEY_BACKSPACE}, {"Del", KEY_DELETE}, {"Up", KEY_UP}, {"Down", KEY_DOWN},
    {"Left", KEY_LEFT}, {"Right", KEY_RIGHT}, {"Home", KEY_HOME}, {"End", KEY_END},
    {"PageUp", KEY_PAGE_UP}, {"PageDown", KEY_PAGE_DOWN},
};

bool binding_key(const char **text, Key *key)
{
    const char *at = *text;
    *key = (Key){.kind = KEY_CHARACTER};
    if (*at != '<') {
        if ((unsigned char)*at < 32) {
            return false;
        }
        size_t used = utf8_decode(at, strlen(at), &key->codepoint);
        *text += used;
        return key->codepoint != 0xfffd;
    }
    const char *end = strchr(at, '>');
    if (end == nullptr) {
        return false;
    }
    *text = end + 1;
    at++;
    size_t n = (size_t)(end - at);
    if (n == 5 && strncasecmp(at, "Space", n) == 0) {
        key->codepoint = ' ';
        return true;
    }
    if (n == 5 && strncasecmp(at, "Slash", n) == 0) {
        key->codepoint = '/';
        return true;
    }
    if (n == 2 && strncasecmp(at, "lt", n) == 0) {
        key->codepoint = '<';
        return true;
    }
    if (n == 3 && strncasecmp(at, "C-", 2) == 0) {
        key->kind = KEY_CONTROL;
        key->letter = at[2];
        if (key->letter >= 'A' && key->letter <= 'Z') {
            key->letter += 'a' - 'A';
        }
        return (key->letter >= 'a' && key->letter <= 'z') || key->letter == '\\';
    }
    for (size_t i = 0; i < sizeof named / sizeof named[0]; i++) {
        if (strlen(named[i].name) == n && strncasecmp(at, named[i].name, n) == 0) {
            key->kind = named[i].kind;
            return true;
        }
    }
    return false;
}

static bool prefix(const Binding *binding, const Key *keys, size_t count)
{
    for (size_t i = 0; i < count && i < binding->count; i++) {
        const Key *a = &binding->chord[i];
        const Key *b = &keys[i];
        if (a->kind != b->kind || a->codepoint != b->codepoint || a->letter != b->letter || b->alt) {
            return false;
        }
    }
    return true;
}

const char *bindings_match(const Bindings *bindings, unsigned mode, const Key *keys, size_t count)
{
    const char *match = nullptr;
    for (size_t i = 0; i < bindings->count; i++) {
        const Binding *entry = &bindings->entries[i];
        if (!(entry->modes & (1u << mode)) || count > entry->count || !prefix(entry, keys, count)) {
            continue;
        }
        if (count < entry->count) {
            return "";
        }
        match = entry->line + entry->action;
        if (entry->modes != bind_chat_mask) {
            break;
        }
    }
    return match;
}

static const struct {
    const char *name;
    unsigned mask;
} scopes[] = {
    {"board ", 1u << bind_board}, {"term ", 1u << bind_term}, {"chat ", bind_chat_mask},
    {"normal ", 1u << MODE_NORMAL}, {"insert ", 1u << MODE_INSERT}, {"replace ", 1u << MODE_REPLACE},
    {"visual ", (1u << MODE_VISUAL) | (1u << MODE_VISUAL_LINE) | (1u << MODE_VISUAL_BLOCK)},
};

static bool parse(Binding *entry, const char *line)
{
    if (strlen(line) >= sizeof entry->line || strpbrk(line, "\r\n") != nullptr) {
        return false;
    }
    strcpy(entry->line, line);
    entry->modes = bind_chat_mask;
    const char *at = line;
    for (size_t i = 0; i < sizeof scopes / sizeof scopes[0]; i++) {
        size_t n = strlen(scopes[i].name);
        if (strncmp(at, scopes[i].name, n) == 0) {
            entry->modes = scopes[i].mask;
            at += n;
            at += strspn(at, " ");
            break;
        }
    }
    while (*at && *at != ' ') {
        if (entry->count == max_chord || !binding_key(&at, &entry->chord[entry->count])) {
            return false;
        }
        entry->count++;
    }
    at += strspn(at, " ");
    entry->action = (size_t)(at - line);
    if (!entry->count) {
        return false;
    }
    if (*at == '/') {
        return known_command_length(at, strlen(at)) > 0;
    }
    while (*at) {
        Key key;
        if (!binding_key(&at, &key)) {
            return false;
        }
    }
    return true;
}

// Disallow ambiguous prefixes, but let a mode override a global chord.
static bool find(const Bindings *bindings, const Binding *entry, size_t *index)
{
    *index = bindings->count;
    for (size_t i = 0; i < bindings->count; i++) {
        const Binding *other = &bindings->entries[i];
        if ((other->modes & entry->modes) && prefix(other, entry->chord, entry->count)) {
            if (entry->count != other->count) {
                return false;
            }
            if (other->modes == entry->modes) {
                *index = i;
            }
        }
    }
    return true;
}

bool bindings_load(Bindings *bindings)
{
    bindings->count = 0;
    Buf file;
    buf_init(&file, max_bindings * max_binding_bytes);
    bool ok = rc_values("bind", &file);
    for (size_t at = 0; ok && at < file.length;) {
        size_t end = buf_line_end(&file, at);
        file.data[end] = '\0';
        Binding entry = {0};
        size_t index;
        ok = bindings->count < max_bindings && strlen(file.data + at) == end - at &&
             parse(&entry, file.data + at) && entry.line[entry.action] && find(bindings, &entry, &index) &&
             index == bindings->count;
        if (ok) {
            bindings->entries[index] = entry;
            bindings->count++;
        }
        at = end + 1;
    }
    buf_free(&file);
    if (!ok) {
        bindings->count = 0;
    }
    return ok;
}

static bool describe(const Bindings *bindings, Buf *out)
{
    for (size_t i = 0; i < bindings->count; i++) {
        if (!buf_appendf(out, "%s\n", bindings->entries[i].line)) {
            return false;
        }
    }
    return true;
}

static bool error(Buf *notice, const char *message)
{
    bool written = buf_append_str(notice, message);
    (void)written;
    return false;
}

static bool command(Bindings *bindings, const char *arguments, bool remove, Buf *notice)
{
    if (!bindings_load(bindings)) {
        return error(notice, "cannot read bindings; check phi.config for invalid or conflicting lines");
    }
    if (!*arguments && !remove) {
        if (!bindings->count) {
            return buf_append_str(notice, "no bindings yet; try /bind <C-b> /board");
        }
        return describe(bindings, notice);
    }
    Binding entry = {0};
    if (!parse(&entry, arguments) || (remove && entry.line[entry.action])) {
        return error(notice, "expected [mode] CHORD [command or macro]; try /bind normal <Space>b /board");
    }
    size_t index;
    if (!find(bindings, &entry, &index)) {
        return error(notice, "chord conflicts with a shorter or longer binding");
    }
    if (!entry.line[entry.action]) {
        if (index == bindings->count) {
            return error(notice, "no such binding");
        }
        if (!remove) {
            return buf_append_str(notice, bindings->entries[index].line);
        }
    } else if (index == max_bindings) {
        return error(notice, "too many bindings");
    }
    const char *old = entry.line;
    if (index < bindings->count) {
        old = bindings->entries[index].line;
    }
    const char *value = entry.line;
    if (remove) {
        value = nullptr;
    }
    if (!rc_update("bind", old, value) || !bindings_load(bindings)) {
        return error(notice, "could not update bindings in phi.config");
    }
    if (remove) {
        return buf_appendf(notice, "unbound %s", arguments);
    }
    return buf_appendf(notice, "bound %s", arguments);
}

bool bindings_command(Bindings *bindings, const char *arguments, bool remove, Buf *notice)
{
    Bindings *updated = malloc(sizeof *updated);
    if (updated == nullptr) {
        return error(notice, "out of memory");
    }
    bool ok = command(updated, arguments, remove, notice);
    if (ok) {
        bindings->count = updated->count;
        memcpy(bindings->entries, updated->entries, updated->count * sizeof(Binding));
    }
    free(updated);
    return ok;
}
