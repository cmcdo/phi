// The agent loop: send the context, run the tools the model calls, add
// their results, and repeat until the model answers without calling tools.
#pragma once

#include "chat.h"
#include "events.h"

constexpr size_t max_prompt_images = 16;
constexpr char default_model[] = "gpt-6-luna";
constexpr char default_effort[] = "low";
constexpr long long compact_percent = 90;
// What a compaction's summary item says before the summary itself.
constexpr char summary_heading[] = "Here are your notes from earlier in this conversation:\n\n";

// Append recent user-visible assistant words to the generated notes.
[[nodiscard]] bool agent_append_reply_context(const Chat *chat, Buf *notes);

// Has the model summarise the chat so far, focusing on focus if it is not
// empty, and appends the summary as a compaction: later requests send the
// summary instead of everything before it.
[[nodiscard]] bool agent_compact(Chat *chat, const char *focus, Events *events);

// A chat stopped during a tool (Ctrl-C, a crash) has a call with no output,
// which the server would reject. Answers such calls, which can only be
// among the items after the last user message. The runner does this when
// work ends badly; agent_run and agent_compact again on starting, for a
// runner that was itself killed.
[[nodiscard]] bool agent_close_calls(Chat *chat);

// Starts a chat in the working directory, with Phi's instructions and tools.
// A temporary chat is marked so, and deleted when its terminal UI quits.
[[nodiscard]] bool agent_new_chat(Chat *chat, const char *model, const char *effort, bool temporary);

// Adds prompt, with any images, as a user message and runs the loop until
// the model is done, reporting progress as events. When the context passes
// compact_percent of the model's window, it is compacted first (before the
// prompt, or between rounds of tool calls).
[[nodiscard]] bool agent_run(Chat *chat, const char *prompt, const char *const *image_paths, size_t image_count,
                             Events *events, const char *steering_token);
