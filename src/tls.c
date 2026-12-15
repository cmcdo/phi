#include "tls.h"

#include "util.h"

#include <errno.h>
#include <netdb.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509_vfy.h>
#include <openssl/x509v3.h>

// Offer exactly this hybrid and check it again before any application data.
constexpr char required_group[] = "X25519MLKEM768";
constexpr char certificate_directory[] = "/etc/ssl/certs";

bool tls_group_allowed(const char *group)
{
    return group != nullptr && strcmp(group, required_group) == 0;
}

// One context for the life of the process, created on first use.
static SSL_CTX *shared_context = nullptr;

static void report_openssl(const char *what)
{
    unsigned long code = ERR_get_error();
    if (code == 0) {
        report("%s failed", what);
        return;
    }
    char text[256];
    ERR_error_string_n(code, text, sizeof text);
    report("%s failed: %s", what, text);
    // Older queued errors describe the same failure; drop them.
    ERR_clear_error();
}

static bool ensure_context(void)
{
    if (shared_context != nullptr) {
        return true;
    }
    // Skip reading openssl.cnf: Phi sets everything it needs below. Error
    // strings stay loaded so failures can say what went wrong.
    uint64_t options = OPENSSL_INIT_NO_LOAD_CONFIG;
    if (OPENSSL_init_ssl(options, nullptr) != 1) {
        report_openssl("OpenSSL initialisation");
        return false;
    }
    SSL_CTX *context = SSL_CTX_new(TLS_client_method());
    if (context == nullptr) {
        report_openssl("creating the TLS context");
        return false;
    }
    // Certificates are looked up one at a time from the hashed directory,
    // instead of parsing the whole bundle into memory.
    if (SSL_CTX_load_verify_dir(context, certificate_directory) != 1) {
        report_openssl("using the certificate directory");
        SSL_CTX_free(context);
        return false;
    }
    if (SSL_CTX_set_min_proto_version(context, TLS1_3_VERSION) != 1) {
        report_openssl("requiring TLS 1.3");
        SSL_CTX_free(context);
        return false;
    }
    if (SSL_CTX_set1_groups_list(context, required_group) != 1) {
        report_openssl("requiring X25519MLKEM768");
        SSL_CTX_free(context);
        return false;
    }
    SSL_CTX_set_verify(context, SSL_VERIFY_PEER, nullptr);
    SSL_CTX_set_mode(context, SSL_MODE_RELEASE_BUFFERS | SSL_MODE_AUTO_RETRY);
    shared_context = context;
    return true;
}

static int connect_tcp(const char *host, int timeout_ms)
{
    struct addrinfo hints;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo *addresses = nullptr;
    int status = getaddrinfo(host, "443", &hints, &addresses);
    if (status != 0) {
        report("look up %s: %s", host, gai_strerror(status));
        return -1;
    }
    struct timeval timeout;
    timeout.tv_sec = timeout_ms / 1000;
    timeout.tv_usec = (timeout_ms % 1000) * 1000;
    int connected = -1;
    int last_errno = 0;
    for (struct addrinfo *address = addresses; address != nullptr; address = address->ai_next) {
        int fd = socket(address->ai_family, address->ai_socktype | SOCK_CLOEXEC, address->ai_protocol);
        if (fd < 0) {
            last_errno = errno;
            continue;
        }
        // On Linux the send timeout also bounds connect().
        bool configured = setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout) == 0 &&
                          setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) == 0;
        if (!configured) {
            last_errno = errno;
            close(fd);
            continue;
        }
        if (connect(fd, address->ai_addr, address->ai_addrlen) != 0) {
            last_errno = errno;
            close(fd);
            continue;
        }
        connected = fd;
        break;
    }
    freeaddrinfo(addresses);
    if (connected < 0) {
        report("connect to %s: %s", host, strerror(last_errno));
    }
    return connected;
}

bool tls_connect(Tls *connection, const char *host, int timeout_ms)
{
    connection->ssl = nullptr;
    connection->fd = -1;
    if (!ensure_context()) {
        return false;
    }
    int fd = connect_tcp(host, timeout_ms);
    if (fd < 0) {
        return false;
    }
    SSL *ssl = SSL_new(shared_context);
    if (ssl == nullptr) {
        report_openssl("creating the TLS connection");
        close(fd);
        return false;
    }
    if (SSL_set_fd(ssl, fd) != 1) {
        report_openssl("attaching the socket to TLS");
        SSL_free(ssl);
        close(fd);
        return false;
    }
    if (SSL_set_tlsext_host_name(ssl, host) != 1) {
        report_openssl("setting the server name");
        SSL_free(ssl);
        close(fd);
        return false;
    }
    // SSL_set1_host is deprecated in OpenSSL 4.0 and its replacement is not
    // in 3.x; this lower-level call is current in both.
    X509_VERIFY_PARAM *verify_param = SSL_get0_param(ssl);
    X509_VERIFY_PARAM_set_hostflags(verify_param, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
    if (X509_VERIFY_PARAM_set1_host(verify_param, host, 0) != 1) {
        report_openssl("setting the host to verify");
        SSL_free(ssl);
        close(fd);
        return false;
    }
    if (SSL_connect(ssl) != 1) {
        long verify = SSL_get_verify_result(ssl);
        if (verify != X509_V_OK) {
            report("TLS handshake with %s failed: certificate %s", host, X509_verify_cert_error_string(verify));
            ERR_clear_error();
        } else {
            report_openssl("TLS handshake");
        }
        SSL_free(ssl);
        close(fd);
        return false;
    }
    const char *group = SSL_get0_group_name(ssl);
    if (!tls_group_allowed(group)) {
        const char *shown = "unknown";
        if (group != nullptr) {
            shown = group;
        }
        report("%s negotiated key exchange %s, refusing: %s is required", host, shown, required_group);
        SSL_free(ssl);
        close(fd);
        return false;
    }
    connection->ssl = ssl;
    connection->fd = fd;
    return true;
}

bool tls_write_all(Tls *connection, const void *data, size_t length)
{
    const char *bytes = data;
    size_t done = 0;
    while (done < length) {
        size_t written = 0;
        if (SSL_write_ex(connection->ssl, bytes + done, length - done, &written) != 1) {
            report_openssl("sending over TLS");
            return false;
        }
        done += written;
    }
    return true;
}

ssize_t tls_read(Tls *connection, void *out, size_t size)
{
    size_t got = 0;
    if (SSL_read_ex(connection->ssl, out, size, &got) == 1) {
        return (ssize_t)got;
    }
    int error = SSL_get_error(connection->ssl, 0);
    if (error == SSL_ERROR_ZERO_RETURN) {
        return 0;
    }
    if (error == SSL_ERROR_SYSCALL && ERR_peek_error() == 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            report("timed out waiting for the server");
        } else if (errno == 0) {
            report("the server closed the connection without finishing TLS");
        } else {
            report("reading from the server: %s", strerror(errno));
        }
        return -1;
    }
    report_openssl("receiving over TLS");
    return -1;
}

void tls_close(Tls *connection)
{
    if (connection->ssl != nullptr) {
        // close_notify is a courtesy; the socket closes below either way.
        SSL_shutdown(connection->ssl);
        SSL_free(connection->ssl);
        connection->ssl = nullptr;
    }
    if (connection->fd >= 0) {
        close(connection->fd);
        connection->fd = -1;
    }
}
