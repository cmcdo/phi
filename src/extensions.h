// Ordinary C compiled into Phi. extensions/NAME/ defines extension_NAME.
#pragma once

#include "json.h"
#include "chat.h"
#include "complete.h"
#include "theme.h"

// Borrowed for a single foreground draw (also in offline previews).
// Only write columns cells per row, starting at cells + row * stride.
typedef struct {
    Cell *cells;
    int stride;
    int columns;
    int rows;
    const Theme *theme;
    long long now_ms;
    int collapse; // 0 at rest, up to 1000 during the optional exit.
} WidgetFrame;

typedef struct {
    int columns;
    int rows;
} WidgetSize;

typedef struct ExtensionWidget {
    const WidgetSize *sizes; // In preference order. First fitting size wins.
    size_t size_count;
    int interval_ms; // Zero requests no animation timer.
    void (*draw)(const WidgetFrame *frame);
} ExtensionWidget;

typedef struct {
    const char *name;
    const char *description;
    const char *parameters; // JSON object schema, on one line
    // Worker only. As for tool_run, ordinary errors are text in output.
    bool (*run)(const JsonDoc *arguments, const char *cwd, const char *chat_id, Buf *output);
} ExtensionTool;

typedef struct {
    // Append only at chat creation, never on resume or compaction.
    bool (*instructions)(const char *cwd, Buf *instructions);
    // Worker resolves local:NAME before each turn or compaction. First linked
    // match wins. Zero/missing port fails closed; no cloud credentials or fallback.
    // Only loopback Responses servers are supported.
    const char *local_model;
    unsigned short local_port;
    unsigned int local_context_window; // Tokens for listing and auto-compaction; zero if unknown.
    const ExtensionTool *tools;
    size_t tool_count;
    // Optional: these tools belong to the prompt instead of the saved header.
    // Worker, once after prompt callbacks (including steering). True offers
    // this extension's current schemas; false omits them. Recheck revocable
    // permissions at execution time. No callback means ordinary frozen tools.
    bool (*tools_active)(const Chat *chat);
    const char *description; // Optional summary for /extensions.
    const ExtensionWidget *widget; // Selected by folder name in a theme.
    // Optional UI command. Called in the foreground with an open chat.
    // Write a local notice; false styles it as an error.
    Command command;
    bool (*command_run)(const Chat *chat, const char *argument, Buf *notice);
    // Worker: once per new user message, including steering. The message
    // is in the live context but may still be retracted before publication.
    // Append context for the next request; never rewrite existing items.
    // False aborts work; handle recoverable errors within the callback.
    bool (*prompt)(const Chat *chat, const char *text, Buf *context);
    // Worker: observe newly saved assistant response items, before tool dispatch.
    void (*response)(const Chat *chat, size_t first);
} Extension;

typedef struct {
    char name[256];
    const Extension *active; // null when not linked into this binary
    bool installed;
    bool disabled; // requested in phi.config for the next build
} ExtensionEntry;

typedef struct {
    ExtensionEntry entries[128];
    size_t count;
} ExtensionList;

[[nodiscard]] bool extensions_list(ExtensionList *list, const char *executable);
[[nodiscard]] bool extension_disable(ExtensionEntry *entry, bool disabled);

[[nodiscard]] bool extensions_new_chat(const char *cwd, Buf *instructions, Buf *tools);
[[nodiscard]] bool extensions_run(const char *name, const JsonDoc *arguments, const char *cwd,
                                  const char *chat_id, const char *frozen_tools, Buf *output);

// Append enabled local models to an in-memory list, never the server cache.
void extensions_add_models(ModelList *list);
unsigned short extensions_local_port(const char *model);
const ExtensionWidget *extensions_widget(const char *name, size_t length);
const Extension *extensions_command_at(size_t index);
[[nodiscard]] bool extensions_prompt(Chat *chat, const char *text, Buf *context);
void extensions_response(const Chat *chat, size_t first);
