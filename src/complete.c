#include "complete.h"
#include "extensions.h"

#include "theme.h"
#include "util.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

const Command commands[] = {
    {"/model", "NAME", "the model for the next turn"},
    {"/effort", "LEVEL", "how hard it thinks"},
    {"/video", "FILE", "attach a recording to the next prompt (Astra)"},
    {"/image", "FILE", "attach an image to the next prompt"},
    {"/theme", "NAME", "change the look"},
    {"/compact", "FOCUS", "summarise the chat so far, to free up context"},
    {"/copy", "", "copy the last answer as Markdown"},
    {"/branch", "", "branch here, or /branch N to omit the last N prompts"},
    {"/queue", "TEXT", "send a separate follow-up instead of steering"},
    {"/resume", "", "run pending work left by a lost runner"},
    {"/new", "", "start a new chat (this one goes on if it is working)"},
    {"/term", "", "open or resume a local shell · Ctrl-\\ hides it"},
    {"/board", "", "the chats: open one, or see what they are doing"},
    {"/extensions", "", "view extensions, or /extensions enable|disable|info NAME"},
    {"/restart", "", "rebuild Phi and start again on it, in this chat"},
    {"/bind", "", "list bindings, or /bind [mode] CHORD [command or macro]"},
    {"/unbind", "[mode] CHORD", "remove a binding"},
    {"/help", "", "keys and commands"},
    {"/quit", "", "leave; the chat can be resumed"},
};
const int command_count = (int)(sizeof commands / sizeof commands[0]);

static bool starts_with(const char *text, const char *prefix, size_t prefix_length)
{
    return strncmp(text, prefix, prefix_length) == 0;
}

static void add(Completion *completion, const char *text, const char *label, const char *detail, bool final)
{
    if (completion->count == max_candidates) {
        return;
    }
    Candidate *candidate = &completion->items[completion->count];
    snprintf(candidate->text, sizeof candidate->text, "%s", text);
    snprintf(candidate->label, sizeof candidate->label, "%s", label);
    snprintf(candidate->detail, sizeof candidate->detail, "%s", detail);
    candidate->final = final;
    completion->count++;
}

static void complete_command(const char *word, size_t length, Completion *completion)
{
    const Command *command;
    for (size_t i = 0; (command = command_at(i)); i++) {
        if (!starts_with(command->name, word, length)) {
            continue;
        }
        char label[128];
        snprintf(label, sizeof label, "%s %s", command->name, command->argument);
        char text[128];
        // A command that takes an argument leaves a space for it.
        if (command->argument[0] != '\0') {
            snprintf(text, sizeof text, "%s ", command->name);
        } else {
            snprintf(text, sizeof text, "%s", command->name);
        }
        add(completion, text, label, command->description, true);
    }
}

static void complete_models(const ModelList *models, const char *word, size_t length, Completion *completion)
{
    for (int i = 0; i < models->count; i++) {
        const char *slug = models->items[i].slug;
        if (starts_with(slug, word, length)) {
            add(completion, slug, slug, "", true);
        }
    }
}

static void complete_efforts(const Model *model, const char *word, size_t length, Completion *completion)
{
    if (model == nullptr) {
        return;
    }
    for (int i = 0; i < model->effort_count; i++) {
        if (starts_with(model->efforts[i], word, length)) {
            add(completion, model->efforts[i], model->efforts[i], "", true);
        }
    }
}

static void complete_themes(const char *word, size_t length, Completion *completion)
{
    Buf names;
    buf_init(&names, 64 * 1024);
    if (!theme_list(&names)) {
        // The reason is reported; there is just nothing to offer.
        buf_free(&names);
        return;
    }
    size_t start = 0;
    while (start < names.length) {
        char *newline = memchr(names.data + start, '\n', names.length - start);
        if (newline == nullptr) {
            break;
        }
        *newline = '\0';
        const char *name = names.data + start;
        if (starts_with(name, word, length)) {
            add(completion, name, name, "", true);
        }
        start = (size_t)(newline - names.data) + 1;
    }
    buf_free(&names);
}

static bool has_image_extension(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (dot == nullptr) {
        return false;
    }
    const char *extensions[] = {".png", ".jpg", ".jpeg", ".gif", ".webp"};
    for (size_t i = 0; i < sizeof extensions / sizeof extensions[0]; i++) {
        if (strcasecmp(dot, extensions[i]) == 0) {
            return true;
        }
    }
    return false;
}

static int compare_candidates(const void *a, const void *b)
{
    const Candidate *left = a;
    const Candidate *right = b;
    return strcmp(left->text, right->text);
}

// Directories and images whose path starts with word.
static void complete_path(const char *word, size_t length, const char *cwd, bool images, Completion *completion)
{
    char typed[max_completed_path + 1];
    if (length > max_completed_path) {
        return;
    }
    memcpy(typed, word, length);
    typed[length] = '\0';
    // The folder part as typed ("shots/", "~/", "") and the name part.
    const char *slash = strrchr(typed, '/');
    char folder[max_completed_path + 1];
    const char *name = typed;
    folder[0] = '\0';
    if (slash != nullptr) {
        size_t folder_length = (size_t)(slash - typed) + 1;
        memcpy(folder, typed, folder_length);
        folder[folder_length] = '\0';
        name = slash + 1;
    }
    // Where to look: ~ is the home folder, nothing is the working folder.
    char look[4096];
    const char *home = getenv("HOME");
    if (folder[0] == '~' && (folder[1] == '/' || folder[1] == '\0') && home != nullptr) {
        int needed = snprintf(look, sizeof look, "%s%s", home, folder + 1);
        if (needed < 0 || (size_t)needed >= sizeof look) {
            return;
        }
    } else if (!resolve_path(cwd, folder, look, sizeof look)) {
        return;
    }
    DIR *directory = opendir(look);
    if (directory == nullptr) {
        // A folder that does not exist (yet) offers nothing.
        return;
    }
    size_t name_length = strlen(name);
    while (completion->count < max_candidates) {
        errno = 0;
        struct dirent *entry = readdir(directory);
        if (entry == nullptr) {
            if (errno != 0) {
                report("reading directory: %s", strerror(errno));
            }
            break;
        }
        const char *entry_name = entry->d_name;
        if (strcmp(entry_name, ".") == 0 || strcmp(entry_name, "..") == 0) {
            continue;
        }
        // Hidden entries only when asked for with a dot.
        if (entry_name[0] == '.' && name[0] != '.') {
            continue;
        }
        if (!starts_with(entry_name, name, name_length)) {
            continue;
        }
        char full[8192];
        snprintf(full, sizeof full, "%s/%s", look, entry_name);
        struct stat info;
        if (stat(full, &info) != 0) {
            continue;
        }
        char text[sizeof completion->items[0].text];
        if (strlen(folder) + strlen(entry_name) + 2 > sizeof text) {
            continue;
        }
        bool is_folder = S_ISDIR(info.st_mode);
        if (is_folder) {
            snprintf(text, sizeof text, "%s%s/", folder, entry_name);
            char label[sizeof completion->items[0].label];
            snprintf(label, sizeof label, "%s/", entry_name);
            add(completion, text, label, "", false);
        } else if (S_ISREG(info.st_mode) && (!images || has_image_extension(entry_name))) {
            snprintf(text, sizeof text, "%s%s", folder, entry_name);
            add(completion, text, entry_name, "", true);
        }
    }
    closedir(directory);
    qsort(completion->items, (size_t)completion->count, sizeof completion->items[0], compare_candidates);
}

void complete(const char *text, size_t length, size_t cursor, const ModelList *models, const char *model,
              const char *cwd, Completion *completion)
{
    completion->count = 0;
    completion->start = 0;
    completion->end = length;
    if (length == 0 || cursor != length) {
        return;
    }
    size_t at = length;
    while (at > 0 && text[at - 1] != ' ' && text[at - 1] != '\n' && text[at - 1] != '\t') {
        at--;
    }
    if (at < length && text[at] == '@') {
        completion->start = at + 1;
        complete_path(text + at + 1, length - at - 1, cwd, false, completion);
        return;
    }
    if (text[0] != '/' || memchr(text, '\n', length) != nullptr) {
        return;
    }
    const char *space = memchr(text, ' ', length);
    if (space == nullptr) {
        complete_command(text, length, completion);
        return;
    }
    size_t name_length = (size_t)(space - text);
    size_t argument_start = name_length + 1;
    const char *argument = text + argument_start;
    size_t argument_length = length - argument_start;
    completion->start = argument_start;
    bool one_word = memchr(argument, ' ', argument_length) == nullptr;
    if (name_length == strlen("/theme") && starts_with(text, "/theme", name_length) && one_word) {
        complete_themes(argument, argument_length, completion);
    } else if (name_length == strlen("/model") && starts_with(text, "/model", name_length) && one_word) {
        complete_models(models, argument, argument_length, completion);
    } else if (name_length == strlen("/effort") && starts_with(text, "/effort", name_length) && one_word) {
        complete_efforts(models_find(models, model), argument, argument_length, completion);
    } else if (name_length == strlen("/image") && starts_with(text, "/image", name_length)) {
        complete_path(argument, argument_length, ".", true, completion);
    } else if (name_length == strlen("/video") && starts_with(text, "/video", name_length)) {
        complete_path(argument, argument_length, ".", false, completion);
    }
}

const Command *command_at(size_t index)
{
    if (index < (size_t)command_count) return &commands[index];
    const Extension *ext = extensions_command_at(index - (size_t)command_count);
    return ext ? &ext->command : nullptr;
}

size_t known_command_length(const char *text, size_t length)
{
    const Command *command;
    for (size_t i = 0; (command = command_at(i)); i++) {
        size_t name_length = strlen(command->name);
        bool ends = length == name_length || (length > name_length && text[name_length] == ' ');
        if (length >= name_length && memcmp(text, command->name, name_length) == 0 && ends) {
            return name_length;
        }
    }
    return 0;
}
