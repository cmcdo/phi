#include "models.h"

#include "auth.h"
#include "http.h"
#include "json.h"
#include "util.h"

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

constexpr char models_host[] = "chatgpt.com";
// The server hides models from clients older than it wants, and that
// threshold moves with each Codex release; Phi is not the Codex CLI, so it
// asks as a client from the future to see them all.
constexpr char models_path[] = "/backend-api/codex/models?client_version=999.0.0";
constexpr int models_timeout_ms = 30000;
constexpr size_t max_answer_bytes = 8 * 1024 * 1024;
constexpr size_t max_cache_bytes = 64 * 1024;

// Slugs and effort names: lower-case letters, digits, '.', '-' and '_'.
static bool valid_word(const char *text, size_t length, size_t limit)
{
    if (length == 0 || length >= limit) {
        return false;
    }
    for (size_t i = 0; i < length; i++) {
        char character = text[i];
        bool allowed = (character >= 'a' && character <= 'z') || (character >= '0' && character <= '9') ||
                       character == '.' || character == '-' || character == '_';
        if (!allowed) {
            return false;
        }
    }
    return true;
}

static void add_effort(Model *model, const char *effort, size_t length)
{
    if (model->effort_count == max_model_efforts || !valid_word(effort, length, sizeof model->efforts[0])) {
        return;
    }
    for (int i = 0; i < model->effort_count; i++) {
        if (strlen(model->efforts[i]) == length && memcmp(model->efforts[i], effort, length) == 0) {
            return;
        }
    }
    memcpy(model->efforts[model->effort_count], effort, length);
    model->efforts[model->effort_count][length] = '\0';
    model->effort_count++;
}

bool models_parse(const char *json, size_t length, ModelList *out)
{
    out->count = 0;
    JsonDoc doc;
    if (!json_parse(json, length, &doc)) {
        return false;
    }
    int models = json_get(&doc, 0, "models");
    if (models < 0 || doc.tokens[models].type != JSON_ARRAY) {
        json_free(&doc);
        report("the model list has no \"models\" array");
        return false;
    }
    Buf text;
    buf_init(&text, 4096);
    int model = models + 1;
    int end = (int)doc.tokens[models].next;
    while (model < end && out->count < max_models) {
        int slug = json_get(&doc, model, "slug");
        int visibility = json_get(&doc, model, "visibility");
        bool listed = json_string_is(&doc, visibility, "list");
        buf_clear(&text);
        bool named = slug >= 0 && doc.tokens[slug].type == JSON_STRING && json_string_value(&doc, slug, &text) &&
                     valid_word(text.data, text.length, sizeof out->items[0].slug);
        if (listed && named) {
            Model *entry = &out->items[out->count];
            memset(entry, 0, sizeof *entry);
            memcpy(entry->slug, text.data, text.length);
            int window = json_get(&doc, model, "context_window");
            long long window_tokens = 0;
            if (window >= 0 && json_integer_value(&doc, window, &window_tokens) && window_tokens > 0) {
                entry->context_window = window_tokens;
            }
            // The list is what the Codex app offers, not quite what the API
            // takes: models take "none" though the list leaves it out, and
            // its "ultra" (the app's task delegation) is no API level.
            add_effort(entry, "none", strlen("none"));
            int levels = json_get(&doc, model, "supported_reasoning_levels");
            if (levels >= 0 && doc.tokens[levels].type == JSON_ARRAY) {
                int level = levels + 1;
                int levels_end = (int)doc.tokens[levels].next;
                while (level < levels_end) {
                    int effort = json_get(&doc, level, "effort");
                    buf_clear(&text);
                    bool known = effort >= 0 && doc.tokens[effort].type == JSON_STRING &&
                                 json_string_value(&doc, effort, &text) && strcmp(text.data, "ultra") != 0;
                    if (known) {
                        add_effort(entry, text.data, text.length);
                    }
                    level = (int)doc.tokens[level].next;
                }
            }
            out->count++;
        }
        model = (int)doc.tokens[model].next;
    }
    buf_free(&text);
    json_free(&doc);
    return true;
}

typedef struct {
    Buf answer;
} Download;

static bool collect(void *context, int status, const char *data, size_t length)
{
    (void)status;
    Download *download = context;
    return buf_append(&download->answer, data, length);
}

// One request. Returns the HTTP status (0 if there was none).
static int request_models(const Credentials *credentials, Download *download)
{
    char authorization[sizeof credentials->access_token + 32];
    char account[sizeof credentials->account_id + 32];
    snprintf(authorization, sizeof authorization, "Authorization: Bearer %s", credentials->access_token);
    snprintf(account, sizeof account, "chatgpt-account-id: %s", credentials->account_id);
    const char *headers[] = {
        authorization,
        account,
        "Accept: application/json",
        "originator: phi",
    };
    HttpRequest request = {
        .method = "GET",
        .host = models_host,
        .path = models_path,
        .headers = headers,
        .header_count = sizeof headers / sizeof headers[0],
        .write_body = nullptr,
        .body_context = nullptr,
        .timeout_ms = models_timeout_ms,
    };
    buf_clear(&download->answer);
    int status = 0;
    bool exchanged = http_exchange(&request, collect, download, &status);
    if (!exchanged && status == 200) {
        // The answer was cut off; treat it as no answer.
        return 0;
    }
    return status;
}

bool models_fetch(ModelList *out)
{
    out->count = 0;
    Credentials credentials;
    if (!auth_load(&credentials)) {
        return false;
    }
    Download download;
    buf_init(&download.answer, max_answer_bytes);
    int status = request_models(&credentials, &download);
    if (status == 401 && auth_refresh_rejected(&credentials)) {
        status = request_models(&credentials, &download);
    }
    bool ok = false;
    if (status == 200) {
        ok = models_parse(download.answer.data, download.answer.length, out);
        if (ok && out->count == 0) {
            report("the server listed no models");
            ok = false;
        }
    } else if (status == 401) {
        report("the server rejected the sign-in: run `phi login`");
    } else if (status != 0) {
        const char *text = download.answer.data;
        if (text == nullptr) {
            text = "";
        }
        report("asking for the model list, the server answered %d: %.300s", status, text);
    }
    buf_free(&download.answer);
    return ok;
}

static bool cache_path(char *out, size_t size)
{
    char directory[4096];
    if (!phi_directory(XDG_CACHE, directory, sizeof directory)) {
        return false;
    }
    int needed = snprintf(out, size, "%s/models", directory);
    if (needed < 0 || (size_t)needed >= size) {
        report("the cache path is too long");
        return false;
    }
    return true;
}

bool models_save(const ModelList *list)
{
    char directory[4096];
    char path[4200];
    if (!phi_directory(XDG_CACHE, directory, sizeof directory) || !make_directories(directory, 0700) ||
        !cache_path(path, sizeof path)) {
        return false;
    }
    Buf text;
    buf_init(&text, max_cache_bytes);
    bool ok = true;
    for (int i = 0; ok && i < list->count; i++) {
        const Model *model = &list->items[i];
        ok = buf_appendf(&text, "%s %lld", model->slug, model->context_window);
        for (int j = 0; ok && j < model->effort_count; j++) {
            ok = buf_appendf(&text, " %s", model->efforts[j]);
        }
        ok = ok && buf_append_str(&text, "\n");
    }
    ok = ok && write_file_atomic(path, text.data, text.length, 0600);
    buf_free(&text);
    return ok;
}

// A context window as written in the cache; 0 if it is not a number.
static long long read_window(const char *text, size_t length)
{
    long long tokens = 0;
    if (length == 0 || length > 12) {
        return 0;
    }
    for (size_t i = 0; i < length; i++) {
        if (text[i] < '0' || text[i] > '9') {
            return 0;
        }
        tokens = tokens * 10 + (text[i] - '0');
    }
    return tokens;
}

bool models_load(ModelList *out)
{
    out->count = 0;
    char path[4200];
    if (!cache_path(path, sizeof path)) {
        return false;
    }
    struct stat info;
    if (stat(path, &info) != 0) {
        // No list yet: it comes with the first fetch.
        return false;
    }
    Buf text;
    buf_init(&text, max_cache_bytes);
    if (!read_file(path, &text, max_cache_bytes)) {
        buf_free(&text);
        return false;
    }
    size_t start = 0;
    while (start < text.length && out->count < max_models) {
        size_t end = buf_line_end(&text, start);
        Model *model = &out->items[out->count];
        memset(model, 0, sizeof *model);
        // Words separated by single spaces: the slug, the context window,
        // then the efforts.
        size_t word = start;
        int position = 0;
        while (word < end) {
            const char *space = memchr(text.data + word, ' ', end - word);
            size_t word_end = end;
            if (space != nullptr) {
                word_end = (size_t)(space - text.data);
            }
            size_t length = word_end - word;
            if (position == 0) {
                if (valid_word(text.data + word, length, sizeof model->slug)) {
                    memcpy(model->slug, text.data + word, length);
                }
            } else if (position == 1) {
                model->context_window = read_window(text.data + word, length);
            } else {
                add_effort(model, text.data + word, length);
            }
            position++;
            word = word_end + 1;
        }
        // A damaged line is skipped; the next fetch rewrites the file.
        if (model->slug[0] != '\0') {
            out->count++;
        }
        start = end + 1;
    }
    buf_free(&text);
    return true;
}

bool models_stale(void)
{
    char path[4200];
    if (!cache_path(path, sizeof path)) {
        return true;
    }
    struct stat info;
    if (stat(path, &info) != 0) {
        return true;
    }
    return (long long)time(nullptr) - (long long)info.st_mtime > models_max_age_s;
}

const Model *models_find(const ModelList *list, const char *slug)
{
    for (int i = 0; i < list->count; i++) {
        if (strcmp(list->items[i].slug, slug) == 0) {
            return &list->items[i];
        }
    }
    return nullptr;
}
