// The models the Codex backend offers, and the effort levels each takes.
// The list is fetched from the server and kept in ~/.cache/phi2/models,
// one model per line: "SLUG CONTEXT_WINDOW EFFORT EFFORT ...".
#pragma once

#include <stddef.h>

constexpr int max_models = 64;
constexpr int max_model_efforts = 8;
// A cached list older than this is fetched again.
constexpr long long models_max_age_s = 24 * 60 * 60;

typedef struct {
    char slug[64];
    // In tokens; 0 if the server did not say.
    long long context_window;
    char efforts[max_model_efforts][16];
    int effort_count;
} Model;

typedef struct {
    Model items[max_models];
    int count;
} ModelList;

// Reads the server's answer: the models it lists (not hidden ones), with
// their effort levels as the API takes them.
[[nodiscard]] bool models_parse(const char *json, size_t length, ModelList *out);

// Asks the server for the list. Needs a sign-in.
[[nodiscard]] bool models_fetch(ModelList *out);

// The cache: save writes it whole; load reads it, and is false (quietly,
// count 0) if there is none yet.
[[nodiscard]] bool models_save(const ModelList *list);
bool models_load(ModelList *out);

// Whether the cache is missing or older than models_max_age_s.
bool models_stale(void);

// The model named slug, or nullptr.
const Model *models_find(const ModelList *list, const char *slug);
