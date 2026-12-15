#pragma once

#include "chat.h"
#include "json.h"

// The queue contains absolute image paths; this tag distinguishes explicit
// video attachments. Never infer consent from a filename in the prompt.
#define VIDEO_PATH "video:"
#define VIDEO_REF "{\"type\":\"input_video_reference\",\"execution\":\"client\",\"video_id\":\""

[[nodiscard]] bool video_tag_path(char *path, size_t capacity);
bool video_supported(const Chat *chat);
bool video_native(const Chat *chat);
[[nodiscard]] bool video_frames(Chat *chat, const char *id, size_t length, const Buf *arguments);
bool video_active(const Chat *chat);
[[nodiscard]] bool video_attach(const Chat *chat, const char *path, Buf *parts);
const char *video_call(const JsonDoc *doc);
[[nodiscard]] bool video_answer(Chat *chat, const JsonDoc *doc, bool interrupted);
