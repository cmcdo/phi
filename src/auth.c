#include "auth.h"

#include "clipboard.h"
#include "http.h"
#include "json.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <termios.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <unistd.h>

#include <openssl/evp.h>

extern char **environ;

constexpr char client_id[] = "app_EMoamEEZ73f0CkXaXp7hrann";
constexpr char auth_host[] = "auth.openai.com";
constexpr char redirect_uri[] = "http://localhost:1455/auth/callback";
constexpr int callback_port = 1455;
constexpr int login_timeout_ms = 5 * 60 * 1000;
constexpr int callback_read_timeout_ms = 5000;
constexpr int network_timeout_ms = 30000;
constexpr long long refresh_margin_s = 5 * 60;
constexpr size_t max_reply_bytes = 64 * 1024;
constexpr size_t max_auth_file_bytes = 64 * 1024;

// ---- Paths and the lock -------------------------------------------------

static bool auth_path(const char *file_name, char *out, size_t out_size)
{
    char directory[4096];
    if (!phi_directory(XDG_CONFIG, directory, sizeof directory)) {
        return false;
    }
    if (!make_directories(directory, 0700)) {
        return false;
    }
    int needed = snprintf(out, out_size, "%s/%s", directory, file_name);
    if (needed < 0 || (size_t)needed >= out_size) {
        report("config path is too long");
        return false;
    }
    return true;
}

// Holds an exclusive lock on auth.lock so only one Phi process at a time
// reads, refreshes and rewrites the tokens. Returns the fd, or -1.
static int lock_credentials(void)
{
    char path[4096];
    if (!auth_path("auth.lock", path, sizeof path)) {
        return -1;
    }
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) {
        report("open %s: %s", path, strerror(errno));
        return -1;
    }
    while (flock(fd, LOCK_EX) != 0) {
        if (errno == EINTR) {
            continue;
        }
        report("lock %s: %s", path, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

static void unlock_credentials(int fd)
{
    // Closing the descriptor releases the lock.
    close(fd);
}

// ---- Token contents -----------------------------------------------------

static bool copy_string(char *out, size_t out_size, const char *text, size_t length, const char *what)
{
    if (length >= out_size) {
        report("%s is longer than %zu bytes", what, out_size - 1);
        return false;
    }
    memcpy(out, text, length);
    out[length] = '\0';
    return true;
}

// Reads the expiry time and account id from the access token's claims.
static bool read_token_claims(Credentials *credentials)
{
    const char *token = credentials->access_token;
    const char *first_dot = strchr(token, '.');
    if (first_dot == nullptr) {
        report("access token is not a JWT");
        return false;
    }
    const char *payload = first_dot + 1;
    const char *second_dot = strchr(payload, '.');
    if (second_dot == nullptr) {
        report("access token is not a JWT");
        return false;
    }
    Buf decoded;
    buf_init(&decoded, 16384);
    if (!base64url_decode(payload, (size_t)(second_dot - payload), &decoded)) {
        buf_free(&decoded);
        return false;
    }
    JsonDoc claims;
    if (!json_parse(decoded.data, decoded.length, &claims)) {
        buf_free(&decoded);
        return false;
    }
    bool ok = true;
    long long expires = 0;
    if (!json_integer_value(&claims, json_get(&claims, 0, "exp"), &expires)) {
        report("access token has no expiry");
        ok = false;
    }
    int auth_claim = json_get(&claims, 0, "https://api.openai.com/auth");
    int account = json_get(&claims, auth_claim, "chatgpt_account_id");
    Buf account_id;
    buf_init(&account_id, sizeof credentials->account_id - 1);
    if (ok && !json_string_value(&claims, account, &account_id)) {
        report("access token has no ChatGPT account id");
        ok = false;
    }
    if (ok) {
        ok = copy_string(credentials->account_id, sizeof credentials->account_id, account_id.data,
                         account_id.length, "account id");
    }
    if (ok) {
        credentials->expires_at_s = expires;
    }
    buf_free(&account_id);
    json_free(&claims);
    buf_free(&decoded);
    return ok;
}

static bool save_credentials(const Credentials *credentials)
{
    char path[4096];
    if (!auth_path("auth.json", path, sizeof path)) {
        return false;
    }
    Buf text;
    buf_init(&text, max_auth_file_bytes);
    bool ok = buf_append_str(&text, "{\"access_token\":");
    ok = ok && json_append_string(&text, credentials->access_token, strlen(credentials->access_token));
    ok = ok && buf_append_str(&text, ",\"refresh_token\":");
    ok = ok && json_append_string(&text, credentials->refresh_token, strlen(credentials->refresh_token));
    ok = ok && buf_append_str(&text, "}\n");
    if (ok) {
        ok = write_file_atomic(path, text.data, text.length, 0600);
    }
    buf_free(&text);
    return ok;
}

// Copies a string field of a JSON object into out. Missing is an error.
static bool take_string(const JsonDoc *doc, const char *key, char *out, size_t out_size)
{
    Buf value;
    buf_init(&value, out_size - 1);
    bool ok = json_string_value(doc, json_get(doc, 0, key), &value);
    if (!ok) {
        report("missing %s", key);
    }
    if (ok) {
        ok = copy_string(out, out_size, value.data, value.length, key);
    }
    buf_free(&value);
    return ok;
}

// Returns false if there is no saved sign-in or it cannot be read.
static bool read_saved(Credentials *out, bool report_missing)
{
    char path[4096];
    if (!auth_path("auth.json", path, sizeof path)) {
        return false;
    }
    if (access(path, F_OK) != 0) {
        if (report_missing) {
            report("not signed in: run `phi login`");
        }
        return false;
    }
    Buf text;
    buf_init(&text, max_auth_file_bytes);
    if (!read_file(path, &text, max_auth_file_bytes)) {
        buf_free(&text);
        return false;
    }
    JsonDoc doc;
    bool ok = json_parse(text.data, text.length, &doc);
    if (ok) {
        ok = take_string(&doc, "access_token", out->access_token, sizeof out->access_token) &&
             take_string(&doc, "refresh_token", out->refresh_token, sizeof out->refresh_token);
        json_free(&doc);
    }
    if (ok) {
        ok = read_token_claims(out);
    }
    if (!ok) {
        report("%s is damaged: run `phi login`", path);
    }
    buf_free(&text);
    return ok;
}

// ---- Talking to the token endpoint -------------------------------------

static bool collect_body(void *context, int status, const char *data, size_t length)
{
    (void)status;
    return buf_append(context, data, length);
}

static bool write_form(void *context, HttpSink *sink)
{
    return http_sink_write_str(sink, context);
}

// POSTs a form to the token endpoint and fills credentials from the reply.
// A reply without a new refresh token keeps the old one.
static bool request_tokens(const char *form, Credentials *credentials)
{
    const char *headers[] = {"Content-Type: application/x-www-form-urlencoded", "Accept: application/json"};
    HttpRequest request = {
        .method = "POST",
        .host = auth_host,
        .path = "/oauth/token",
        .headers = headers,
        .header_count = 2,
        .write_body = write_form,
        .body_context = (void *)form,
        .timeout_ms = network_timeout_ms,
    };
    Buf reply;
    buf_init(&reply, max_reply_bytes);
    int status = 0;
    if (!http_exchange(&request, collect_body, &reply, &status)) {
        buf_free(&reply);
        return false;
    }
    if (status != 200) {
        const char *body = reply.data;
        if (body == nullptr) {
            body = "";
        }
        report("sign-in server answered %d: %.300s", status, body);
        buf_free(&reply);
        return false;
    }
    JsonDoc doc;
    if (!json_parse(reply.data, reply.length, &doc)) {
        buf_free(&reply);
        return false;
    }
    bool ok = take_string(&doc, "access_token", credentials->access_token, sizeof credentials->access_token);
    if (ok && json_get(&doc, 0, "refresh_token") >= 0) {
        ok = take_string(&doc, "refresh_token", credentials->refresh_token, sizeof credentials->refresh_token);
    }
    json_free(&doc);
    buf_free(&reply);
    if (ok) {
        ok = read_token_claims(credentials);
    }
    return ok;
}

static bool refresh_tokens(Credentials *credentials)
{
    Buf form;
    buf_init(&form, 16384);
    bool ok = buf_append_str(&form, "grant_type=refresh_token&client_id=") && url_encode(&form, client_id) &&
              buf_append_str(&form, "&refresh_token=") && url_encode(&form, credentials->refresh_token);
    if (ok) {
        ok = request_tokens(form.data, credentials);
        if (!ok) {
            report("could not refresh the sign-in: run `phi login` if this keeps happening");
        }
    }
    if (ok) {
        ok = save_credentials(credentials);
    }
    buf_free(&form);
    return ok;
}

bool auth_load(Credentials *out)
{
    int lock = lock_credentials();
    if (lock < 0) {
        return false;
    }
    bool ok = read_saved(out, true);
    if (ok && out->expires_at_s - wall_time_s() < refresh_margin_s) {
        ok = refresh_tokens(out);
    }
    unlock_credentials(lock);
    return ok;
}

bool auth_refresh_rejected(Credentials *credentials)
{
    int lock = lock_credentials();
    if (lock < 0) {
        return false;
    }
    Credentials saved;
    bool ok = read_saved(&saved, true);
    if (ok && strcmp(saved.access_token, credentials->access_token) != 0) {
        // Another Phi process refreshed while we were using the old token.
        *credentials = saved;
        unlock_credentials(lock);
        return true;
    }
    if (ok) {
        ok = refresh_tokens(&saved);
    }
    if (ok) {
        *credentials = saved;
    }
    unlock_credentials(lock);
    return ok;
}

// ---- Browser sign-in ----------------------------------------------------

static int listen_for_callback(void)
{
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        report("create callback socket: %s", strerror(errno));
        return -1;
    }
    int yes = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes) != 0) {
        report("configure callback socket: %s", strerror(errno));
        close(fd);
        return -1;
    }
    struct sockaddr_in address;
    memset(&address, 0, sizeof address);
    address.sin_family = AF_INET;
    address.sin_port = htons(callback_port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *)&address, sizeof address) != 0) {
        report("listen on localhost:%d for the sign-in callback: %s (is another sign-in waiting?)", callback_port,
               strerror(errno));
        close(fd);
        return -1;
    }
    if (listen(fd, 4) != 0) {
        report("listen on localhost:%d: %s", callback_port, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

static int hex_digit(char character)
{
    if (character >= '0' && character <= '9') {
        return character - '0';
    }
    if (character >= 'a' && character <= 'f') {
        return character - 'a' + 10;
    }
    if (character >= 'A' && character <= 'F') {
        return character - 'A' + 10;
    }
    return -1;
}

// Finds name=value in a query string (up to the first space) and
// percent-decodes the value into out. Returns false if it is missing.
static bool query_value(const char *query, const char *name, char *out, size_t out_size)
{
    size_t name_length = strlen(name);
    const char *cursor = query;
    while (*cursor != '\0' && *cursor != ' ') {
        bool match = strncmp(cursor, name, name_length) == 0 && cursor[name_length] == '=';
        if (!match) {
            while (*cursor != '\0' && *cursor != ' ' && *cursor != '&') {
                cursor++;
            }
            if (*cursor == '&') {
                cursor++;
            }
            continue;
        }
        const char *value = cursor + name_length + 1;
        size_t length = 0;
        while (*value != '\0' && *value != ' ' && *value != '&') {
            if (length + 1 >= out_size) {
                return false;
            }
            char decoded = *value;
            if (*value == '%' && hex_digit(value[1]) >= 0 && hex_digit(value[2]) >= 0) {
                decoded = (char)(hex_digit(value[1]) * 16 + hex_digit(value[2]));
                value += 2;
            } else if (*value == '+') {
                decoded = ' ';
            }
            out[length] = decoded;
            length++;
            value++;
        }
        out[length] = '\0';
        return true;
    }
    return false;
}

static void send_page(int client, const char *status, const char *message)
{
    char page[1024];
    int length = snprintf(page, sizeof page,
                          "HTTP/1.1 %s\r\nContent-Type: text/html; charset=utf-8\r\nConnection: close\r\n\r\n"
                          "<!doctype html><title>Phi</title><body style=\"font-family:sans-serif;margin:4em\">"
                          "<p>%s</p></body>",
                          status, message);
    if (length < 0 || (size_t)length >= sizeof page) {
        return;
    }
    // The browser page is a courtesy: sign-in continues even if this fails.
    ssize_t ignored = write(client, page, (size_t)length);
    (void)ignored;
}

// Reads the first line of an HTTP request into out. Returns false on timeout.
static bool read_request_line(int client, char *out, size_t out_size)
{
    size_t length = 0;
    long long deadline = monotonic_ms() + callback_read_timeout_ms;
    while (length + 1 < out_size) {
        long long remaining = deadline - monotonic_ms();
        if (remaining <= 0) {
            return false;
        }
        struct pollfd wait = {client, POLLIN, 0};
        int ready = poll(&wait, 1, (int)remaining);
        if (ready < 0 && errno == EINTR) {
            continue;
        }
        if (ready <= 0) {
            return false;
        }
        ssize_t got = read(client, out + length, out_size - 1 - length);
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got <= 0) {
            return false;
        }
        length += (size_t)got;
        out[length] = '\0';
        char *line_end = strstr(out, "\r\n");
        if (line_end != nullptr) {
            *line_end = '\0';
            return true;
        }
    }
    return false;
}

typedef enum {
    CALLBACK_OTHER,
    CALLBACK_CODE,
    CALLBACK_FAILED,
} CallbackResult;

static CallbackResult handle_callback(int client, const char *expected_state, char *code, size_t code_size)
{
    char request[8192];
    if (!read_request_line(client, request, sizeof request)) {
        return CALLBACK_OTHER;
    }
    const char prefix[] = "GET /auth/callback?";
    if (strncmp(request, prefix, sizeof prefix - 1) != 0) {
        send_page(client, "404 Not Found", "Not found.");
        return CALLBACK_OTHER;
    }
    const char *query = request + sizeof prefix - 1;
    char error[256];
    if (query_value(query, "error", error, sizeof error)) {
        send_page(client, "400 Bad Request", "Sign-in failed. You can close this tab and look at the terminal.");
        report("sign-in was refused: %s", error);
        return CALLBACK_FAILED;
    }
    char state[128];
    if (!query_value(query, "state", state, sizeof state) || strcmp(state, expected_state) != 0) {
        send_page(client, "400 Bad Request", "This sign-in link does not match. Start again from the terminal.");
        report("sign-in callback had the wrong state; ignoring it");
        return CALLBACK_OTHER;
    }
    if (!query_value(query, "code", code, code_size) || code[0] == '\0') {
        send_page(client, "400 Bad Request", "Sign-in failed: no code.");
        report("sign-in callback had no code");
        return CALLBACK_FAILED;
    }
    send_page(client, "200 OK", "Signed in to Phi. You can close this tab.");
    return CALLBACK_CODE;
}

// Login uses the normal terminal, not the chat's alternate screen.
static struct termios login_mode;

static void restore_login_tty(int sig)
{
    tcsetattr(STDIN_FILENO, TCSANOW, &login_mode);
    signal(sig, SIG_DFL);
    raise(sig);
}

// Waits for the browser to come back with a code. Returns false on failure or timeout.
static bool wait_for_code(int listener, const char *state, char *code, size_t code_size, const Buf *link)
{
    long long deadline = monotonic_ms() + login_timeout_ms;
    struct pollfd wait[] = {{listener, POLLIN, 0}, {-1, POLLIN, 0}};
    if (link) {
        wait[1].fd = STDIN_FILENO;
        fprintf(stderr, "[c] Copy sign-in link   Ctrl-C Cancel\n");
    }
    while (true) {
        long long remaining = deadline - monotonic_ms();
        if (remaining <= 0) {
            report("gave up waiting for the browser after %d minutes", login_timeout_ms / 60000);
            return false;
        }
        int ready = poll(wait, 2, (int)remaining);
        if (ready < 0 && errno == EINTR) {
            continue;
        }
        if (ready < 0) {
            report("wait for the sign-in callback: %s", strerror(errno));
            return false;
        }
        if (ready == 0) {
            continue;
        }
        if (!wait[0].revents) {
            char key;
            if (!(wait[1].revents & POLLIN) || read(STDIN_FILENO, &key, 1) != 1) {
                wait[1].fd = -1;
            } else if (key == 'c' || key == 'C') {
                if (clipboard_copy(link->data, link->length)) {
                    fprintf(stderr, "Sign-in link copied.\n");
                } else {
                    fprintf(stderr, "Could not copy with wl-copy. Select the link above instead.\n");
                }
            }
            continue;
        }
        int client = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
        if (client < 0) {
            if (errno == EINTR || errno == ECONNABORTED) {
                continue;
            }
            report("accept the sign-in callback: %s", strerror(errno));
            return false;
        }
        CallbackResult result = handle_callback(client, state, code, code_size);
        close(client);
        switch (result) {
        case CALLBACK_OTHER:
            break;
        case CALLBACK_CODE:
            return true;
        case CALLBACK_FAILED:
            return false;
        }
    }
}

static void open_browser(const char *url)
{
    char *arguments[] = {(char *)"xdg-open", (char *)url, nullptr};
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) != 0) {
        return;
    }
    // Keep the browser's chatter out of the terminal.
    bool ready = posix_spawn_file_actions_addopen(&actions, 1, "/dev/null", O_WRONLY, 0) == 0 &&
                 posix_spawn_file_actions_addopen(&actions, 2, "/dev/null", O_WRONLY, 0) == 0;
    if (ready) {
        pid_t child = 0;
        // If xdg-open is missing, the printed link is enough. The child is
        // not waited for: `phi login` exits soon and init reaps it.
        int status = posix_spawnp(&child, "xdg-open", &actions, nullptr, arguments, environ);
        (void)status;
    }
    posix_spawn_file_actions_destroy(&actions);
}

static bool make_pkce(char *verifier, size_t verifier_size, char *challenge, size_t challenge_size)
{
    unsigned char random[32];
    if (!random_bytes(random, sizeof random)) {
        return false;
    }
    if (!base64url_encode(random, sizeof random, verifier, verifier_size)) {
        return false;
    }
    unsigned char digest[32];
    unsigned int digest_length = 0;
    if (EVP_Digest(verifier, strlen(verifier), digest, &digest_length, EVP_sha256(), nullptr) != 1 ||
        digest_length != sizeof digest) {
        report("SHA-256 failed");
        return false;
    }
    return base64url_encode(digest, sizeof digest, challenge, challenge_size);
}

static bool build_authorize_url(Buf *url, const char *challenge, const char *state)
{
    return buf_append_str(url, "https://auth.openai.com/oauth/authorize?response_type=code&client_id=") &&
           url_encode(url, client_id) && buf_append_str(url, "&redirect_uri=") && url_encode(url, redirect_uri) &&
           buf_append_str(url, "&scope=") && url_encode(url, "openid profile email offline_access") &&
           buf_append_str(url, "&code_challenge=") && url_encode(url, challenge) &&
           buf_append_str(url, "&code_challenge_method=S256&state=") && url_encode(url, state) &&
           buf_append_str(url, "&id_token_add_organizations=true&codex_cli_simplified_flow=true&originator=phi");
}

bool auth_login(void)
{
    char verifier[64];
    char challenge[64];
    if (!make_pkce(verifier, sizeof verifier, challenge, sizeof challenge)) {
        return false;
    }
    unsigned char state_bytes[24];
    char state[64];
    if (!random_bytes(state_bytes, sizeof state_bytes) ||
        !base64url_encode(state_bytes, sizeof state_bytes, state, sizeof state)) {
        return false;
    }
    int listener = listen_for_callback();
    if (listener < 0) {
        return false;
    }
    Buf url;
    buf_init(&url, 4096);
    if (!build_authorize_url(&url, challenge, state)) {
        buf_free(&url);
        close(listener);
        return false;
    }
    fprintf(stderr, "Open this link to sign in with your ChatGPT account:\n\n  %s\n\n", url.data);
    open_browser(url.data);
    const int signals[] = {SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGTSTP};
    struct sigaction saved[sizeof signals / sizeof signals[0]];
    size_t installed = 0;
    const Buf *link = nullptr;
    if (isatty(STDERR_FILENO) && tcgetattr(STDIN_FILENO, &login_mode) == 0) {
        struct sigaction action = {.sa_handler = restore_login_tty};
        sigemptyset(&action.sa_mask);
        while (installed < sizeof signals / sizeof signals[0] &&
               sigaction(signals[installed], &action, &saved[installed]) == 0) {
            installed++;
        }
        struct termios mode = login_mode;
        mode.c_lflag &= ~(ICANON | ECHO);
        mode.c_cc[VMIN] = 1;
        mode.c_cc[VTIME] = 0;
        if (installed == sizeof signals / sizeof signals[0] && tcsetattr(STDIN_FILENO, TCSANOW, &mode) == 0) {
            link = &url;
        }
    }
    char code[2048];
    bool ok = wait_for_code(listener, state, code, sizeof code, link);
    if (link) {
        tcsetattr(STDIN_FILENO, TCSANOW, &login_mode);
    }
    while (installed) {
        installed--;
        sigaction(signals[installed], &saved[installed], nullptr);
    }
    buf_free(&url);
    close(listener);
    if (!ok) {
        return false;
    }

    Buf form;
    buf_init(&form, 8192);
    ok = buf_append_str(&form, "grant_type=authorization_code&client_id=") && url_encode(&form, client_id) &&
         buf_append_str(&form, "&code=") && url_encode(&form, code) && buf_append_str(&form, "&code_verifier=") &&
         url_encode(&form, verifier) && buf_append_str(&form, "&redirect_uri=") && url_encode(&form, redirect_uri);
    Credentials credentials;
    memset(&credentials, 0, sizeof credentials);
    if (ok) {
        ok = request_tokens(form.data, &credentials);
    }
    buf_free(&form);
    if (ok && credentials.refresh_token[0] == '\0') {
        report("the sign-in server sent no refresh token");
        ok = false;
    }
    if (!ok) {
        return false;
    }
    int lock = lock_credentials();
    if (lock < 0) {
        return false;
    }
    ok = save_credentials(&credentials);
    unlock_credentials(lock);
    if (ok) {
        fprintf(stderr, "Signed in.\n");
    }
    return ok;
}
