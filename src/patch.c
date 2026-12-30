#include "patch.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

constexpr size_t max_patch_files = 64;
constexpr size_t max_lines = 1000000;
constexpr size_t max_file_bytes = 16 * 1024 * 1024;
// Every new content is held until the whole patch is known to apply.
constexpr size_t max_new_bytes = 64 * 1024 * 1024;
constexpr size_t max_shown_path = 1024;

static const char add_prefix[] = "*** Add File: ";
static const char delete_prefix[] = "*** Delete File: ";
static const char update_prefix[] = "*** Update File: ";
static const char move_prefix[] = "*** Move to: ";
static const char end_of_file[] = "*** End of File";

// ---- Lines --------------------------------------------------------------

typedef struct {
    const char *data;
    size_t length;
} Line;

typedef struct {
    Line *items;
    size_t count;
    // Lines end in \r\n (as the first one does); the \r is not in them.
    bool crlf;
} Lines;

static size_t count_lines(const char *text, size_t length)
{
    size_t count = 0;
    for (size_t i = 0; i < length; i++) {
        if (text[i] == '\n') {
            count++;
        }
    }
    if (length > 0 && text[length - 1] != '\n') {
        count++;
    }
    return count;
}

// One replacement is one hunk. Keep two neighbours and at most six rows
// per side. Never reread a file to display an old edit.
static bool preview_lines(Buf *diff, char sign, const char *s, size_t length, size_t number, size_t limit)
{
    while (length > 0 && limit > 0) {
        const char *end = memchr(s, '\n', length);
        size_t n = length;
        if (end != nullptr) {
            n = (size_t)(end - s);
        }
        size_t keep = n;
        if (keep > 480) {
            keep = 480;
            while (keep > 0 && (s[keep] & 0xc0) == 0x80) {
                keep--;
            }
        }
        if (!buf_appendf(diff, "%c%zu ", sign, number++) || !buf_append(diff, s, keep) ||
            (keep < n && !buf_append_str(diff, "…")) || !buf_append_str(diff, "\n")) {
            return false;
        }
        if (end == nullptr) {
            return true;
        }
        s = end + 1;
        length -= n + 1;
        limit--;
    }
    return length == 0 || sign == ' ' || buf_append_str(diff, "…\n");
}

bool edit_preview(Buf *diff, const Buf *before, const Buf *after, size_t first, size_t old, size_t replacement)
{
    const char *a = before->data;
    const char *b = after->data;
    if (a == nullptr) {
        a = "";
    }
    if (b == nullptr) {
        b = "";
    }
    size_t left = first + old;
    size_t right = first + replacement;
    while (first < left && first < right && a[first] == b[first]) {
        first++;
    }
    if (left == first && right == first) {
        return true;
    }
    while (left > first && right > first && a[left - 1] == b[right - 1]) {
        left--;
        right--;
    }
    // Round the differing bytes out to complete lines, including a shared
    // newline unless both sides already end on a line boundary.
    while (first > 0 && a[first - 1] != '\n') {
        first--;
    }
    while (left < before->length && ((left && a[left - 1] != '\n') || (right && b[right - 1] != '\n'))) {
        left++;
        right++;
    }
    size_t context = first;
    for (int i = 0; i < 2 && context > 0; i++) {
        context--;
        while (context > 0 && a[context - 1] != '\n') {
            context--;
        }
    }
    size_t line = count_lines(a, first) + 1;
    size_t removed = count_lines(a + first, left - first);
    size_t added = count_lines(b + first, right - first);
    return buf_appendf(diff, "+%zu -%zu\n", added, removed) &&
           preview_lines(diff, ' ', a + context, first - context, line - count_lines(a + context, first - context), 2) &&
           preview_lines(diff, '-', a + first, left - first, line, 6) &&
           preview_lines(diff, '+', b + first, right - first, line, 6) &&
           preview_lines(diff, ' ', b + right, after->length - right, line + added, 2);
}

// Splits text into lines without their line breaks; a final line break
// starts no further line. A patch drops a \r before any \n; a file drops
// them only if its first line ends in \r\n, so that other \r stay. The
// caller checks count_lines against max_lines first.
static bool split_lines(const char *text, size_t length, bool patch, Lines *out)
{
    out->items = nullptr;
    out->count = 0;
    out->crlf = false;
    const char *first_break = memchr(text, '\n', length);
    if (!patch && first_break != nullptr && first_break > text && first_break[-1] == '\r') {
        out->crlf = true;
    }
    bool drop_cr = patch || out->crlf;
    size_t count = count_lines(text, length);
    if (count == 0) {
        return true;
    }
    out->items = calloc(count, sizeof *out->items);
    if (out->items == nullptr) {
        report("out of memory for %zu lines", count);
        return false;
    }
    size_t start = 0;
    for (size_t i = 0; i < length; i++) {
        bool last = i + 1 == length;
        if (text[i] != '\n' && !last) {
            continue;
        }
        size_t end = i;
        if (text[i] != '\n') {
            end = length;
        }
        if (drop_cr && end > start && text[end - 1] == '\r') {
            end--;
        }
        out->items[out->count] = (Line){text + start, end - start};
        out->count++;
        start = i + 1;
    }
    return true;
}

static bool starts_with(Line line, const char *prefix)
{
    size_t length = strlen(prefix);
    return line.length >= length && memcmp(line.data, prefix, length) == 0;
}

static Line after(Line line, size_t skip)
{
    return (Line){line.data + skip, line.length - skip};
}

static bool is_blank(char character)
{
    return character == ' ' || character == '\t';
}

static Line trim(Line line, bool left, bool right)
{
    while (left && line.length > 0 && is_blank(line.data[0])) {
        line.data++;
        line.length--;
    }
    while (right && line.length > 0 && is_blank(line.data[line.length - 1])) {
        line.length--;
    }
    return line;
}

static bool line_is(Line line, const char *text)
{
    Line trimmed = trim(line, false, true);
    return trimmed.length == strlen(text) && memcmp(trimmed.data, text, trimmed.length) == 0;
}

static bool line_is_empty(Line line)
{
    return trim(line, true, true).length == 0;
}

// How strictly lines must match: exactly, then ignoring spaces at the end,
// then at both ends.
typedef enum {
    MATCH_EXACT,
    MATCH_END_SPACES,
    MATCH_BOTH_SPACES,
} MatchMode;

static bool lines_match(Line file_line, Line patch_line, MatchMode mode)
{
    switch (mode) {
    case MATCH_EXACT:
        break;
    case MATCH_END_SPACES:
        file_line = trim(file_line, false, true);
        patch_line = trim(patch_line, false, true);
        break;
    case MATCH_BOTH_SPACES:
        file_line = trim(file_line, true, true);
        patch_line = trim(patch_line, true, true);
        break;
    }
    return file_line.length == patch_line.length && memcmp(file_line.data, patch_line.data, file_line.length) == 0;
}

static bool match_at(const Lines *file, size_t start, const Line *pattern, size_t count, MatchMode mode)
{
    for (size_t i = 0; i < count; i++) {
        if (!lines_match(file->items[start + i], pattern[i], mode)) {
            return false;
        }
    }
    return true;
}

// The first place at or after from where pattern's lines appear, trying
// each match mode in turn. A hunk tied to the end of the file tries there
// first.
static bool find_lines(const Lines *file, size_t from, const Line *pattern, size_t count, bool at_end, size_t *out)
{
    if (count > file->count) {
        return false;
    }
    const MatchMode modes[] = {MATCH_EXACT, MATCH_END_SPACES, MATCH_BOTH_SPACES};
    for (size_t m = 0; m < sizeof modes / sizeof modes[0]; m++) {
        size_t last_start = file->count - count;
        if (at_end && last_start >= from && match_at(file, last_start, pattern, count, modes[m])) {
            *out = last_start;
            return true;
        }
        for (size_t start = from; start <= last_start; start++) {
            if (match_at(file, start, pattern, count, modes[m])) {
                *out = start;
                return true;
            }
        }
    }
    return false;
}

// ---- Reading the patch --------------------------------------------------

typedef enum {
    CHANGE_ADD,
    CHANGE_DELETE,
    CHANGE_UPDATE,
} ChangeKind;

typedef struct {
    ChangeKind kind;
    // As the patch wrote it, and resolved against the working directory.
    char shown[max_shown_path];
    char path[4096];
    bool moves;
    char move_shown[max_shown_path];
    char move_path[4096];
    // The new content (added and updated files).
    Buf content;
} Change;

typedef struct {
    const Lines *lines;
    // The line being read, and the *** End Patch line.
    size_t at;
    size_t end;
    const char *cwd;
    Change *changes;
    size_t change_count;
    size_t new_bytes;
    Buf *diff;
    size_t hunks;
    // Why the patch cannot apply, for the model.
    char message[2048];
    // Phi itself failed (out of memory); already reported.
    bool phi_failed;
} Parser;

[[gnu::format(printf, 2, 3)]] static bool fail(Parser *parser, const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(parser->message, sizeof parser->message, format, arguments);
    va_end(arguments);
    return false;
}

static bool out_of_memory(Parser *parser)
{
    parser->phi_failed = true;
    return fail(parser, "Phi ran out of memory");
}

// Reads the path after prefix on the current line.
static bool read_path(Parser *parser, const char *prefix, char *shown, char *full, size_t full_size)
{
    Line line = parser->lines->items[parser->at];
    Line path = trim(after(line, strlen(prefix)), true, true);
    if (path.length == 0) {
        return fail(parser, "line %zu: \"%s\" needs a path after it", parser->at + 1, prefix);
    }
    if (path.length >= max_shown_path || memchr(path.data, '\0', path.length) != nullptr) {
        return fail(parser, "line %zu: the path is too long", parser->at + 1);
    }
    memcpy(shown, path.data, path.length);
    shown[path.length] = '\0';
    if (!resolve_path(parser->cwd, shown, full, full_size)) {
        return fail(parser, "line %zu: the path is too long", parser->at + 1);
    }
    for (size_t i = 0; i < parser->change_count; i++) {
        const Change *other = &parser->changes[i];
        bool same = strcmp(other->path, full) == 0 || (other->moves && strcmp(other->move_path, full) == 0);
        if (same) {
            return fail(parser, "%s appears twice in the patch; give all its changes in one place", shown);
        }
    }
    return true;
}

// Adds bytes to a new content, within the limits.
static bool add_content(Parser *parser, Change *change, const char *data, size_t length)
{
    if (change->content.length + length > max_file_bytes) {
        return fail(parser, "the new %s would be over 16 MiB", change->shown);
    }
    if (parser->new_bytes + length > max_new_bytes) {
        return fail(parser, "the patch makes over 64 MiB of new content; split it up");
    }
    if (length > 0 && !buf_append(&change->content, data, length)) {
        return out_of_memory(parser);
    }
    parser->new_bytes += length;
    return true;
}

static bool add_line(Parser *parser, Change *change, Line line, const char *line_break)
{
    return add_content(parser, change, line.data, line.length) &&
           add_content(parser, change, line_break, strlen(line_break));
}

// The lines after *** Add File:, each after a +. An empty line counts as
// an empty line of the file, unless only empty lines follow it.
static bool parse_add(Parser *parser, Change *change)
{
    const Lines *lines = parser->lines;
    parser->at++;
    while (parser->at < parser->end) {
        Line line = lines->items[parser->at];
        if (starts_with(line, "*** ")) {
            break;
        }
        if (line.length == 0) {
            size_t next = parser->at + 1;
            while (next < parser->end && lines->items[next].length == 0) {
                next++;
            }
            if (next == parser->end || starts_with(lines->items[next], "*** ")) {
                parser->at = next;
                break;
            }
            if (!add_line(parser, change, line, "\n")) {
                return false;
            }
            parser->at++;
            continue;
        }
        if (line.data[0] != '+') {
            return fail(parser, "line %zu: in an added file, every line starts with +", parser->at + 1);
        }
        if (!add_line(parser, change, after(line, 1), "\n")) {
            return false;
        }
        parser->at++;
    }
    return true;
}

// Writes up to a few of the lines a hunk looked for, for the model.
static void describe_lines(const Line *lines, size_t count, char *out, size_t size)
{
    size_t used = 0;
    out[0] = '\0';
    constexpr size_t shown_lines = 6;
    for (size_t i = 0; i < count && i < shown_lines && used < size; i++) {
        int length = (int)lines[i].length;
        if (length > 120) {
            length = 120;
        }
        int wrote = snprintf(out + used, size - used, "\n  %.*s", length, lines[i].data);
        if (wrote < 0) {
            return;
        }
        used += (size_t)wrote;
    }
    if (count > shown_lines && used < size) {
        snprintf(out + used, size - used, "\n  (and %zu more)", count - shown_lines);
    }
}

// The hunks of an *** Update File:, applied to file's lines in order.
static bool apply_hunks(Parser *parser, Change *change, const Lines *file, Line *old_lines, Line *new_lines)
{
    const Lines *lines = parser->lines;
    const char *line_break = "\n";
    if (file->crlf) {
        line_break = "\r\n";
    }
    // The file's lines before this one are settled; the last hunk began at
    // last_start.
    size_t position = 0;
    size_t last_start = 0;
    size_t hunks = 0;
    while (parser->at < parser->end) {
        Line line = lines->items[parser->at];
        if (starts_with(line, "*** ") && !starts_with(line, end_of_file)) {
            break;
        }
        size_t hunk_line = parser->at + 1;
        Line header = {nullptr, 0};
        bool has_header = false;
        if (starts_with(line, "@@")) {
            Line text = trim(after(line, 2), true, true);
            // "@@ -1,4 +1,5 @@", from a unified diff, has nothing to find.
            bool numbers = text.length >= 2 && memcmp(text.data + text.length - 2, "@@", 2) == 0;
            if (text.length > 0 && !numbers) {
                header = text;
                has_header = true;
            }
            parser->at++;
        }
        size_t old_count = 0;
        size_t new_count = 0;
        bool at_end = false;
        while (parser->at < parser->end) {
            Line hunk = lines->items[parser->at];
            if (starts_with(hunk, "@@")) {
                break;
            }
            if (starts_with(hunk, end_of_file)) {
                at_end = true;
                parser->at++;
                break;
            }
            if (starts_with(hunk, "*** ")) {
                break;
            }
            if (hunk.length == 0) {
                // An empty context line that lost its space.
                old_lines[old_count] = hunk;
                old_count++;
                new_lines[new_count] = hunk;
                new_count++;
            } else if (hunk.data[0] == ' ') {
                old_lines[old_count] = after(hunk, 1);
                old_count++;
                new_lines[new_count] = after(hunk, 1);
                new_count++;
            } else if (hunk.data[0] == '-') {
                old_lines[old_count] = after(hunk, 1);
                old_count++;
            } else if (hunk.data[0] == '+') {
                new_lines[new_count] = after(hunk, 1);
                new_count++;
            } else {
                return fail(parser, "line %zu: a hunk line starts with a space, - or +", parser->at + 1);
            }
            parser->at++;
        }
        if (old_count == 0 && new_count == 0) {
            return fail(parser, "line %zu: an empty hunk in %s", hunk_line, change->shown);
        }
        size_t search_from = position;
        if (has_header) {
            // The @@ line may be one the last hunk already took as context.
            size_t found = 0;
            if (!find_lines(file, last_start, &header, 1, false, &found)) {
                int length = (int)header.length;
                if (length > 200) {
                    length = 200;
                }
                return fail(parser, "%s: cannot find the line \"%.*s\" named after @@ (line %zu)", change->shown,
                            length, header.data, hunk_line);
            }
            if (found + 1 > position) {
                search_from = found + 1;
            }
        }
        // Lines only added go after the @@ line, or else at the end.
        size_t match = file->count;
        if (has_header) {
            match = search_from;
        }
        if (old_count > 0 && !find_lines(file, search_from, old_lines, old_count, at_end, &match)) {
            char expected[1200];
            describe_lines(old_lines, old_count, expected, sizeof expected);
            const char *where = "";
            if (hunks > 0 || has_header) {
                where = " after the previous hunk";
            }
            return fail(parser, "%s: the hunk at line %zu does not match the file%s. It looks for:%s\nRead the "
                                "file again and make the patch from what it holds now.",
                        change->shown, hunk_line, where, expected);
        }
        for (size_t i = position; i < match; i++) {
            if (!add_line(parser, change, file->items[i], line_break)) {
                return false;
            }
        }
        for (size_t i = 0; i < new_count; i++) {
            if (!add_line(parser, change, new_lines[i], line_break)) {
                return false;
            }
        }
        last_start = match;
        position = match + old_count;
        hunks++;
        parser->hunks++;
    }
    if (hunks == 0 && !change->moves) {
        return fail(parser, "%s: *** Update File: needs at least one hunk", change->shown);
    }
    for (size_t i = position; i < file->count; i++) {
        if (!add_line(parser, change, file->items[i], line_break)) {
            return false;
        }
    }
    return true;
}

static bool parse_update(Parser *parser, Change *change)
{
    parser->at++;
    if (parser->at < parser->end && starts_with(parser->lines->items[parser->at], move_prefix)) {
        if (!read_path(parser, move_prefix, change->move_shown, change->move_path, sizeof change->move_path)) {
            return false;
        }
        change->moves = true;
        parser->at++;
    }
    struct stat info;
    if (stat(change->path, &info) != 0) {
        return fail(parser, "%s: %s", change->shown, strerror(errno));
    }
    if (!S_ISREG(info.st_mode)) {
        return fail(parser, "%s is not a regular file", change->shown);
    }
    if ((size_t)info.st_size > max_file_bytes) {
        return fail(parser, "%s is over 16 MiB", change->shown);
    }
    Buf old;
    buf_init(&old, max_file_bytes);
    if (!read_file(change->path, &old, max_file_bytes)) {
        buf_free(&old);
        return fail(parser, "cannot read %s", change->shown);
    }
    bool ok = true;
    const char *text = old.data;
    if (text == nullptr) {
        text = "";
    }
    if (count_lines(text, old.length) > max_lines) {
        ok = fail(parser, "%s has over %zu lines", change->shown, max_lines);
    }
    Lines file = {nullptr, 0, false};
    if (ok && !split_lines(text, old.length, false, &file)) {
        ok = out_of_memory(parser);
    }
    // No hunk is longer than the rest of the patch.
    size_t room = parser->end - parser->at + 1;
    Line *old_lines = nullptr;
    Line *new_lines = nullptr;
    if (ok) {
        old_lines = calloc(room, sizeof *old_lines);
        new_lines = calloc(room, sizeof *new_lines);
        if (old_lines == nullptr || new_lines == nullptr) {
            ok = out_of_memory(parser);
        }
    }
    if (ok) {
        ok = apply_hunks(parser, change, &file, old_lines, new_lines);
        if (ok && parser->diff != nullptr && parser->change_count == 0 && parser->at == parser->end &&
            parser->hunks == 1 && !change->moves &&
            !edit_preview(parser->diff, &old, &change->content, 0, old.length, change->content.length)) {
            buf_clear(parser->diff);
        }
    }
    free(old_lines);
    free(new_lines);
    free(file.items);
    buf_free(&old);
    return ok;
}

static bool parse_patch(Parser *parser)
{
    const Lines *lines = parser->lines;
    size_t first = 0;
    while (first < lines->count && line_is_empty(lines->items[first])) {
        first++;
    }
    size_t last = lines->count;
    while (last > first && line_is_empty(lines->items[last - 1])) {
        last--;
    }
    if (first == last) {
        return fail(parser, "the patch is empty");
    }
    if (!line_is(lines->items[first], "*** Begin Patch")) {
        return fail(parser, "the patch must start with *** Begin Patch");
    }
    if (last - 1 == first || !line_is(lines->items[last - 1], "*** End Patch")) {
        return fail(parser, "the patch must end with *** End Patch");
    }
    parser->at = first + 1;
    parser->end = last - 1;
    while (parser->at < parser->end) {
        Line line = lines->items[parser->at];
        if (line_is_empty(line)) {
            parser->at++;
            continue;
        }
        if (parser->change_count == max_patch_files) {
            return fail(parser, "a patch changes at most %zu files", max_patch_files);
        }
        Change *change = &parser->changes[parser->change_count];
        bool ok = true;
        if (starts_with(line, add_prefix)) {
            change->kind = CHANGE_ADD;
            ok = read_path(parser, add_prefix, change->shown, change->path, sizeof change->path) &&
                 parse_add(parser, change);
            struct stat info;
            if (ok && parser->diff && !parser->change_count && parser->at == parser->end &&
                lstat(change->path, &info) < 0 && errno == ENOENT &&
                !edit_preview(parser->diff, &(Buf){}, &change->content, 0, 0, change->content.length)) {
                buf_clear(parser->diff);
            }
        } else if (starts_with(line, delete_prefix)) {
            change->kind = CHANGE_DELETE;
            ok = read_path(parser, delete_prefix, change->shown, change->path, sizeof change->path);
            struct stat info;
            if (ok && stat(change->path, &info) != 0) {
                ok = fail(parser, "%s: %s", change->shown, strerror(errno));
            } else if (ok && !S_ISREG(info.st_mode)) {
                ok = fail(parser, "%s is not a regular file", change->shown);
            }
            parser->at++;
        } else if (starts_with(line, update_prefix)) {
            change->kind = CHANGE_UPDATE;
            ok = read_path(parser, update_prefix, change->shown, change->path, sizeof change->path) &&
                 parse_update(parser, change);
        } else {
            int length = (int)line.length;
            if (length > 120) {
                length = 120;
            }
            ok = fail(parser,
                      "line %zu: expected *** Add File:, *** Delete File: or *** Update File:, but found \"%.*s\"",
                      parser->at + 1, length, line.data);
        }
        if (!ok) {
            return false;
        }
        parser->change_count++;
    }
    if (parser->change_count == 0) {
        return fail(parser, "the patch changes no files");
    }
    return true;
}

// ---- Writing ------------------------------------------------------------

// The letter for a change in the summary: A, M or D.
static char change_letter(const Change *change)
{
    switch (change->kind) {
    case CHANGE_ADD:
        return 'A';
    case CHANGE_DELETE:
        return 'D';
    case CHANGE_UPDATE:
        return 'M';
    }
    return 'M';
}

static const char *final_shown(const Change *change)
{
    if (change->moves) {
        return change->move_shown;
    }
    return change->shown;
}

// Writes one change. On failure says why in message.
static bool write_change(const Change *change, char *message, size_t size)
{
    const char *content = change->content.data;
    if (content == nullptr) {
        content = "";
    }
    switch (change->kind) {
    case CHANGE_ADD: {
        if (!make_parent_directories(change->path)) {
            snprintf(message, size, "cannot create the folders for %s", change->shown);
            return false;
        }
        const char *failure = overwrite_file(change->path, content, change->content.length, message, size);
        return failure == nullptr;
    }
    case CHANGE_DELETE:
        if (unlink(change->path) != 0) {
            snprintf(message, size, "deleting %s failed: %s", change->shown, strerror(errno));
            return false;
        }
        return true;
    case CHANGE_UPDATE: {
        const char *target = change->path;
        if (change->moves) {
            target = change->move_path;
            if (!make_parent_directories(target)) {
                snprintf(message, size, "cannot create the folders for %s", change->move_shown);
                return false;
            }
        }
        const char *failure = overwrite_file(target, content, change->content.length, message, size);
        if (failure != nullptr) {
            return false;
        }
        if (change->moves && unlink(change->path) != 0) {
            snprintf(message, size, "%s was written, but removing %s failed: %s", change->move_shown,
                     change->shown, strerror(errno));
            return false;
        }
        return true;
    }
    }
    return false;
}

static bool write_changes(const Parser *parser, Buf *output)
{
    for (size_t i = 0; i < parser->change_count; i++) {
        // Two paths and an error fit.
        char message[2 * max_shown_path + 512];
        if (write_change(&parser->changes[i], message, sizeof message)) {
            continue;
        }
        buf_clear(output);
        bool ok = buf_appendf(output, "error: %s.", message);
        if (i == 0) {
            return ok && buf_append_str(output, " Nothing was changed.");
        }
        ok = ok && buf_append_str(output, " These were changed already:");
        for (size_t j = 0; ok && j < i; j++) {
            const Change *done = &parser->changes[j];
            ok = buf_appendf(output, "\n%c %s", change_letter(done), final_shown(done));
        }
        return ok;
    }
    bool ok = buf_append_str(output, "Success. Updated the following files:");
    for (size_t i = 0; ok && i < parser->change_count; i++) {
        const Change *change = &parser->changes[i];
        ok = buf_appendf(output, "\n%c %s", change_letter(change), final_shown(change));
    }
    return ok && buf_append_str(output, "\n");
}

bool patch_apply(const char *patch, size_t length, const char *cwd, Buf *output, Buf *diff)
{
    buf_clear(output);
    if (diff != nullptr) {
        buf_clear(diff);
    }
    if (count_lines(patch, length) > max_lines) {
        return buf_appendf(output, "error: the patch has over %zu lines. Nothing was changed.", max_lines);
    }
    Lines lines;
    if (!split_lines(patch, length, true, &lines)) {
        return false;
    }
    Change *changes = calloc(max_patch_files, sizeof *changes);
    if (changes == nullptr) {
        report("out of memory for a patch");
        free(lines.items);
        return false;
    }
    for (size_t i = 0; i < max_patch_files; i++) {
        buf_init(&changes[i].content, max_file_bytes);
    }
    Parser *parser = calloc(1, sizeof *parser);
    bool phi_ok = parser != nullptr;
    if (parser == nullptr) {
        report("out of memory for a patch");
    } else {
        parser->lines = &lines;
        parser->diff = diff;
        parser->cwd = cwd;
        parser->changes = changes;
        if (!parse_patch(parser)) {
            phi_ok = !parser->phi_failed &&
                     buf_appendf(output, "error: %s\nNothing was changed.", parser->message);
        } else {
            phi_ok = write_changes(parser, output);
            if (diff != nullptr && (!phi_ok || strncmp(output->data, "error:", 6) == 0)) {
                buf_clear(diff);
            }
        }
    }
    for (size_t i = 0; i < max_patch_files; i++) {
        buf_free(&changes[i].content);
    }
    free(changes);
    free(parser);
    free(lines.items);
    return phi_ok;
}

bool patch_paths(const char *patch, size_t length, Buf *out)
{
    buf_clear(out);
    constexpr size_t max_named = 8;
    const char *prefixes[] = {add_prefix, delete_prefix, update_prefix};
    size_t named = 0;
    size_t more = 0;
    size_t start = 0;
    bool ok = true;
    while (ok && start < length) {
        const char *newline = memchr(patch + start, '\n', length - start);
        size_t end = length;
        if (newline != nullptr) {
            end = (size_t)(newline - patch);
        }
        Line line = {patch + start, end - start};
        for (size_t i = 0; i < sizeof prefixes / sizeof prefixes[0]; i++) {
            if (!starts_with(line, prefixes[i])) {
                continue;
            }
            if (named == max_named) {
                more++;
                break;
            }
            Line path = trim(after(line, strlen(prefixes[i])), true, true);
            if (path.length > 0 && path.data[path.length - 1] == '\r') {
                path.length--;
            }
            if (named > 0) {
                ok = buf_append_str(out, ", ");
            }
            ok = ok && buf_append(out, path.data, path.length);
            named++;
            break;
        }
        start = end + 1;
    }
    if (ok && more > 0) {
        ok = buf_appendf(out, " and %zu more", more);
    }
    if (ok && named == 0) {
        ok = buf_append_str(out, "(no files)");
    }
    return ok;
}
