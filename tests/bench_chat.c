// Measures Phi's memory with a chat loaded: opens the chat, makes a real
// TLS connection to the Codex host (no request is sent), and writes the
// chat's items, images expanded, through the request-body sink to
// /dev/null. Prints RSS after each step.
//
// usage: bench_chat CHAT_ID   (with XDG_STATE_HOME pointing at the chats)

#include "chat.h"
#include "http.h"
#include "tls.h"
#include "util.h"

#include <fcntl.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static long status_kib(const char *field)
{
    FILE *file = fopen("/proc/self/status", "r");
    if (file == nullptr) {
        return -1;
    }
    char line[256];
    long value = -1;
    size_t field_length = strlen(field);
    while (fgets(line, sizeof line, file) != nullptr) {
        if (strncmp(line, field, field_length) == 0) {
            value = strtol(line + field_length, nullptr, 10);
            break;
        }
    }
    fclose(file);
    return value;
}

static void show(const char *stage)
{
    malloc_trim(0);
    printf("%-18s rss %6ld  private %6ld  peak %6ld KiB\n", stage, status_kib("VmRSS:"), status_kib("RssAnon:"),
           status_kib("VmHWM:"));
}

static size_t bytes_sent = 0;

static bool send_to_fd(void *context, const void *data, size_t length)
{
    bytes_sent += length;
    int fd = *(int *)context;
    const char *bytes = data;
    size_t done = 0;
    while (done < length) {
        ssize_t written = write(fd, bytes + done, length - done);
        if (written <= 0) {
            return false;
        }
        done += (size_t)written;
    }
    return true;
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: %s CHAT_ID\n", argv[0]);
        return 2;
    }
    show("start");
    Chat chat;
    if (!chat_open(&chat, argv[1])) {
        return 1;
    }
    printf("%zu items, %zu bytes in live context\n", chat.count, chat.items.length);
    show("chat loaded");
    Tls connection;
    if (!tls_connect(&connection, "chatgpt.com", 15000)) {
        chat_close(&chat);
        return 1;
    }
    show("TLS connected");
    int null_fd = open("/dev/null", O_WRONLY | O_CLOEXEC);
    HttpSink *sink = malloc(sizeof *sink);
    if (null_fd < 0 || sink == nullptr) {
        return 1;
    }
    http_sink_init(sink, send_to_fd, &null_fd);
    bool ok = true;
    for (size_t i = chat.context_start; ok && i < chat.count; i++) {
        ok = chat_write_item(&chat, i, sink) && http_sink_write(sink, ",", 1);
    }
    ok = ok && http_sink_finish(sink);
    show("request written");
    printf("request body: %zu bytes\n", bytes_sent);
    free(sink);
    close(null_fd);
    tls_close(&connection);
    chat_close(&chat);
    if (!ok) {
        return 1;
    }
    return 0;
}
