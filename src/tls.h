// TLS 1.3 client connections. Require X25519MLKEM768 or refuse the connection.
//
// All TLS code lives behind this header. OpenSSL is used dynamically linked
// so distribution security updates reach Phi without a rebuild; keeping it
// behind four functions means another library could replace it in one file.
#pragma once

#include <stddef.h>
#include <sys/types.h>

typedef struct ssl_st SSL;

typedef struct {
    SSL *ssl;
    int fd;
} Tls;

// Connects to host:443, verifies its certificate and the key exchange.
// timeout_ms bounds the connection and each later read or write.
[[nodiscard]] bool tls_connect(Tls *connection, const char *host, int timeout_ms);
[[nodiscard]] bool tls_write_all(Tls *connection, const void *data, size_t length);
// Returns bytes read, 0 at the end of the stream, or -1 after reporting an error.
ssize_t tls_read(Tls *connection, void *out, size_t size);
void tls_close(Tls *connection);

// True only for the exact OpenSSL group name Phi requires.
bool tls_group_allowed(const char *group);
