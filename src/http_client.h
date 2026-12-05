#ifndef HTTP_CLIENT_H
#define HTTP_CLIENT_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Small blocking HTTP client for the GameStream web API (pairing, app list,
 * launch/resume/quit). TLS is provided by mbedTLS, so the same code works
 * against Sunshine and the older NVIDIA hosts.
 */

typedef struct {
    int status_code;
    char* body;
    size_t body_len;
} HttpResponse;

void http_response_free(HttpResponse* resp);

// Scale every request timeout (100 = normal). Slow networks can raise this
// from the Settings dialog without changing the individual call sites.
void http_client_set_timeout_scale(int percent);

// Set the client certificate and key used for mutual TLS. Both strings must
// stay alive for as long as requests are made.
bool http_client_set_tls_identity(const char* cert_pem, const char* key_pem);

// Send a GET request and wait for the complete response. The caller owns
// out_resp->body and must free it with http_response_free().
bool http_get(const char* host, int port, const char* path, bool use_https, HttpResponse* out_resp, int timeout_ms);

// Send a POST request with the given body and content type. Returns false if
// the connection could not be established or the response could not be read.
bool http_post(const char* host, int port, const char* path, const char* post_data, size_t post_data_len, const char* content_type, bool use_https, HttpResponse* out_resp, int timeout_ms);

#ifdef __cplusplus
}
#endif

#endif // HTTP_CLIENT_H
