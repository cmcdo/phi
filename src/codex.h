// The Codex backend of a ChatGPT account: the Responses API, streamed.
#pragma once

#include "chat.h"
#include "events.h"

// Writes exactly the request body. question, if present, is already JSON.
[[nodiscard]] bool codex_write_body(const Chat *chat, const char *question, HttpSink *sink);

// Sends the chat's context, streams the answer and reasoning summary as
// events and, once the response is complete, appends the model's output
// items to the chat and records the context's size from the usage. Nothing
// is appended if the response fails or is cut short. Transient failures are
// retried while nothing has been shown yet; rejected credentials are
// refreshed once.
[[nodiscard]] bool codex_turn(Chat *chat, Events *events);

// Sends the chat's context with one more item after it (question, a JSON
// item that is not kept) and puts the text of the answer in answer. The
// chat is not changed. Everything before the question is sent as for a
// turn, so the server's prompt cache still applies.
[[nodiscard]] bool codex_ask(Chat *chat, const char *question, Events *events, Buf *answer);
