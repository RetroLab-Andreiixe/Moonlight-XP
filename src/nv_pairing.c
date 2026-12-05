#include "nv_pairing.h"
#include "http_client.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <windows.h>
#include <shlobj.h>

#include <mbedtls/x509_crt.h>
#include <mbedtls/x509_csr.h>
#include <mbedtls/pk.h>
#include <mbedtls/rsa.h>
#include <mbedtls/sha256.h>
#include <mbedtls/aes.h>
#include <mbedtls/entropy.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/error.h>
#include <psa/crypto.h>

/*
 * GameStream pairing and control requests.
 *
 * Pairing follows the NVIDIA protocol:
 *   1. getservercert  - exchange a random salt and the client certificate
 *   2. clientchallenge - prove the PIN by encrypting a random challenge
 *   3. serverchallengeresp - answer the server challenge with a signature
 *   4. clientpairingsecret - send our signed secret
 *   5. pairchallenge - confirm over HTTPS that the certificate is trusted
 *
 * The AES key is SHA-256(salt || PIN) truncated to 128 bits, which is the
 * format Sunshine and GFE both expect. Everything is ECB because that is what
 * the protocol uses for these fixed-size blocks.
 */

static void hex_encode(const unsigned char* src, size_t len, char* dst) {
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        dst[i * 2]     = hex[(src[i] >> 4) & 0x0F];
        dst[i * 2 + 1] = hex[src[i] & 0x0F];
    }
    dst[len * 2] = '\0';
}

static bool hex_decode(const char* src, unsigned char* dst, size_t max_dst_len, size_t* out_len) {
    size_t slen = strlen(src);
    if (slen % 2 != 0 || (slen / 2) > max_dst_len) return false;
    size_t count = slen / 2;
    for (size_t i = 0; i < count; i++) {
        char buf[3] = { src[i * 2], src[i * 2 + 1], '\0' };
        dst[i] = (unsigned char)strtoul(buf, NULL, 16);
    }
    if (out_len) *out_len = count;
    return true;
}

static bool extract_xml_tag(const char* xml, const char* tag, char* out_buf, size_t out_size) {
    // Deliberately tiny XML reader: the GameStream replies are flat documents
    // with a known set of tags, so a full parser would only add size.
    if (!xml || !tag || !out_buf || out_size == 0) return false;
    out_buf[0] = '\0';

    size_t tag_len = strlen(tag);
    const char* p = xml;

    while (*p) {
        if (*p == '<') {
            p++;
            if (strncasecmp(p, tag, tag_len) == 0) {
                char next_char = p[tag_len];
                if (next_char == '>' || next_char == ' ' || next_char == '\t' || next_char == '\r' || next_char == '\n' || next_char == '/') {
                    const char* tag_end = strchr(p, '>');
                    if (!tag_end) return false;
                    if (*(tag_end - 1) == '/') {
                        return true;
                    }
                    const char* content_start = tag_end + 1;

                    const char* content_end = NULL;
                    for (const char* c = content_start; *c; c++) {
                        if (*c == '<' && *(c + 1) == '/' && strncasecmp(c + 2, tag, tag_len) == 0) {
                            char close_next = c[2 + tag_len];
                            if (close_next == '>' || close_next == ' ' || close_next == '\t' || close_next == '\r' || close_next == '\n') {
                                content_end = c;
                                break;
                            }
                        }
                    }

                    if (content_end) {
                        size_t len = (size_t)(content_end - content_start);
                        if (len >= out_size) len = out_size - 1;
                        memcpy(out_buf, content_start, len);
                        out_buf[len] = '\0';
                        return true;
                    }
                }
            }
        }
        p++;
    }
    return false;
}

static void aes_ecb_encrypt(const unsigned char* key, const unsigned char* in, unsigned char* out, size_t len) {
    // The protocol encrypts whole 16-byte blocks only.
    mbedtls_aes_context ctx;
    mbedtls_aes_init(&ctx);
    mbedtls_aes_setkey_enc(&ctx, key, 128);
    for (size_t i = 0; i < len; i += 16) {
        mbedtls_aes_crypt_ecb(&ctx, MBEDTLS_AES_ENCRYPT, in + i, out + i);
    }
    mbedtls_aes_free(&ctx);
}

static void aes_ecb_decrypt(const unsigned char* key, const unsigned char* in, unsigned char* out, size_t len) {
    mbedtls_aes_context ctx;
    mbedtls_aes_init(&ctx);
    mbedtls_aes_setkey_dec(&ctx, key, 128);
    for (size_t i = 0; i < len; i += 16) {
        mbedtls_aes_crypt_ecb(&ctx, MBEDTLS_AES_DECRYPT, in + i, out + i);
    }
    mbedtls_aes_free(&ctx);
}

static void parse_host_port(const char* input, char* out_host, size_t host_size, int* out_port) {
    // Accept "host", "host:port" and IPv4 text. IPv6 literals are not part of
    // the GameStream discovery format, so the last colon is the port.
    strncpy(out_host, input, host_size);
    char* colon = strrchr(out_host, ':');
    if (colon) {
        *colon = '\0';
        int p = atoi(colon + 1);
        if (p > 0 && out_port) *out_port = p;
    }
}

// Resolve the host and port pair. A "host:port" value is the HTTP base port,
// because Sunshine always derives HTTPS as HTTP - 5. Without an explicit port
// the standard GameStream ports are used, preferring the hint when given.
static void resolve_http_ports(const char* input_host, int https_hint,
                               char* out_host, size_t host_size,
                               int* out_http_port, int* out_https_port) {
    int specified = 0;
    parse_host_port(input_host, out_host, host_size, &specified);
    if (specified > 5) {
        *out_http_port = specified;
        *out_https_port = specified - 5;
        return;
    }
    *out_http_port = 47989;
    *out_https_port = (https_hint > 0) ? https_hint : 47984;
}

bool nv_init_client_identity(NvClientIdentity* ident, const char* app_data_dir) {
    if (!ident) return false;
    memset(ident, 0, sizeof(NvClientIdentity));

    psa_crypto_init();

    // The unique id identifies this client to the host. A stable value keeps
    // the existing pairing valid across restarts.
    snprintf(ident->unique_id, sizeof(ident->unique_id), "0123456789ABCDEF");

    char app_data[MAX_PATH];
    if (app_data_dir) {
        strncpy(app_data, app_data_dir, sizeof(app_data));
    } else {
        GetModuleFileNameA(NULL, app_data, sizeof(app_data));
        char* last_slash = strrchr(app_data, '\\');
        if (last_slash) *last_slash = '\0';
    }

    snprintf(ident->cert_path, sizeof(ident->cert_path), "%s\\client.crt", app_data);
    snprintf(ident->key_path, sizeof(ident->key_path), "%s\\client.key", app_data);

    // Reuse the identity from a previous run. Losing these files means the
    // host has to be paired again.
    FILE* fc = fopen(ident->cert_path, "rb");
    FILE* fk = fopen(ident->key_path, "rb");
    if (fc && fk) {
        fseek(fc, 0, SEEK_END);
        size_t csz = ftell(fc);
        fseek(fc, 0, SEEK_SET);

        fseek(fk, 0, SEEK_END);
        size_t ksz = ftell(fk);
        fseek(fk, 0, SEEK_SET);

        ident->cert_pem = (char*)malloc(csz + 1);
        fread(ident->cert_pem, 1, csz, fc);
        ident->cert_pem[csz] = '\0';
        fclose(fc);

        ident->key_pem = (char*)malloc(ksz + 1);
        fread(ident->key_pem, 1, ksz, fk);
        ident->key_pem[ksz] = '\0';
        fclose(fk);

        http_client_set_tls_identity(ident->cert_pem, ident->key_pem);
        return true;
    }
    if (fc) fclose(fc);
    if (fk) fclose(fk);

    // First run: create a 2048-bit RSA key and a self-signed certificate. The
    // host pins this certificate during pairing, so it must be generated once
    // and then kept.
    mbedtls_pk_context key;
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context ctr_drbg;
    mbedtls_x509write_cert crt;
    mbedtls_mpi serial;

    mbedtls_pk_init(&key);
    mbedtls_entropy_init(&entropy);
    mbedtls_ctr_drbg_init(&ctr_drbg);
    mbedtls_x509write_crt_init(&crt);
    mbedtls_mpi_init(&serial);

    const char* pers = "moonlight_xp_client";
    if (mbedtls_ctr_drbg_seed(&ctr_drbg, mbedtls_entropy_func, &entropy, (const unsigned char*)pers, strlen(pers)) != 0) {
        goto error;
    }

    if (mbedtls_pk_setup(&key, mbedtls_pk_info_from_type(MBEDTLS_PK_RSA)) != 0) {
        goto error;
    }

    if (mbedtls_rsa_gen_key(mbedtls_pk_rsa(key), mbedtls_ctr_drbg_random, &ctr_drbg, 2048, 65537) != 0) {
        goto error;
    }

    mbedtls_x509write_crt_set_version(&crt, MBEDTLS_X509_CRT_VERSION_3);
    mbedtls_x509write_crt_set_md_alg(&crt, MBEDTLS_MD_SHA256);

    mbedtls_mpi_read_string(&serial, 10, "1");
    mbedtls_x509write_crt_set_serial(&crt, &serial);

    mbedtls_x509write_crt_set_subject_name(&crt, "CN=NVIDIA GameStream Client,O=NVIDIA Corporation,C=US");
    mbedtls_x509write_crt_set_issuer_name(&crt, "CN=NVIDIA GameStream Client,O=NVIDIA Corporation,C=US");

    mbedtls_x509write_crt_set_validity(&crt, "20200101000000", "20401231235959");

    mbedtls_x509write_crt_set_subject_key(&crt, &key);
    mbedtls_x509write_crt_set_issuer_key(&crt, &key);

    unsigned char key_pem_buf[4096];
    if (mbedtls_pk_write_key_pem(&key, key_pem_buf, sizeof(key_pem_buf)) != 0) {
        goto error;
    }
    ident->key_pem = strdup((char*)key_pem_buf);

    unsigned char cert_pem_buf[4096];
    if (mbedtls_x509write_crt_pem(&crt, cert_pem_buf, sizeof(cert_pem_buf), mbedtls_ctr_drbg_random, &ctr_drbg) != 0) {
        goto error;
    }
    ident->cert_pem = strdup((char*)cert_pem_buf);

    // Save the key first. If the certificate write fails, keeping the key
    // still lets the next run regenerate a matching certificate.
    fk = fopen(ident->key_path, "wb");
    if (fk) {
        fwrite(ident->key_pem, 1, strlen(ident->key_pem), fk);
        fclose(fk);
    }

    fc = fopen(ident->cert_path, "wb");
    if (fc) {
        fwrite(ident->cert_pem, 1, strlen(ident->cert_pem), fc);
        fclose(fc);
    }

    http_client_set_tls_identity(ident->cert_pem, ident->key_pem);

    mbedtls_x509write_crt_free(&crt);
    mbedtls_mpi_free(&serial);
    mbedtls_pk_free(&key);
    mbedtls_ctr_drbg_free(&ctr_drbg);
    mbedtls_entropy_free(&entropy);
    return true;

error:
    mbedtls_x509write_crt_free(&crt);
    mbedtls_mpi_free(&serial);
    mbedtls_pk_free(&key);
    mbedtls_ctr_drbg_free(&ctr_drbg);
    mbedtls_entropy_free(&entropy);
    return false;
}

bool nv_get_server_info(const char* input_host, int https_port, NvServerInfo* out_info) {
    if (!input_host || !out_info) return false;
    memset(out_info, 0, sizeof(NvServerInfo));

    char host[128];
    int specified_port = 0;
    parse_host_port(input_host, host, sizeof(host), &specified_port);

    strncpy(out_info->address, host, sizeof(out_info->address));

    // Step 1: ask the HTTP port for metadata and the real HTTPS port. This
    // request is unauthenticated, so it also tells us whether the host answers
    // at all before we try TLS.
    int http_port = 0;
    int https_port_val = 0;
    resolve_http_ports(input_host, https_port, host, sizeof(host), &http_port, &https_port_val);

    // The host may advertise a non-standard HTTPS port, but an explicit port
    // given by the user always wins.
    out_info->http_port = http_port;
    out_info->https_port = https_port_val;

    HttpResponse resp;
    char path[256];
    snprintf(path, sizeof(path), "/serverinfo?uniqueid=0123456789ABCDEF");

    // Step 1: Query the HTTP port for general server metadata & actual HTTPS port
    memset(&resp, 0, sizeof(resp));
    bool ok = http_get(host, out_info->http_port, path, false, &resp, 3000);
    if (ok && resp.body) {
        extract_xml_tag(resp.body, "hostname", out_info->hostname, sizeof(out_info->hostname));
        extract_xml_tag(resp.body, "appversion", out_info->server_version, sizeof(out_info->server_version));

        char https_port_str[16] = {0};
        if (extract_xml_tag(resp.body, "HttpsPort", https_port_str, sizeof(https_port_str))) {
            int hp = atoi(https_port_str);
            if (hp > 0 && specified_port == 0) out_info->https_port = hp;
        }
        http_response_free(&resp);
    }

    // Step 2: Query HTTPS port with client certificate for authenticated PairStatus
    HttpResponse s_resp;
    memset(&s_resp, 0, sizeof(s_resp));
    ok = http_get(host, out_info->https_port, path, true, &s_resp, 5000);

    if (ok && s_resp.body && s_resp.status_code == 200) {
        char pair_status[16] = {0};
        char paired_tag[16] = {0};
        extract_xml_tag(s_resp.body, "PairStatus", pair_status, sizeof(pair_status));
        extract_xml_tag(s_resp.body, "paired", paired_tag, sizeof(paired_tag));
        out_info->is_paired = (atoi(pair_status) == 1 || atoi(paired_tag) == 1);

        if (strlen(out_info->hostname) == 0) {
            extract_xml_tag(s_resp.body, "hostname", out_info->hostname, sizeof(out_info->hostname));
            extract_xml_tag(s_resp.body, "appversion", out_info->server_version, sizeof(out_info->server_version));
        }
        http_response_free(&s_resp);
    } else {
        if (ok) http_response_free(&s_resp);
        out_info->is_paired = false;
    }

    return (strlen(out_info->hostname) > 0 || out_info->is_paired);
}

bool nv_pair_server(const char* input_host, int https_port, const NvClientIdentity* ident, const char* pin) {
    if (!input_host || !ident || !pin || !ident->cert_pem || !ident->key_pem) {
        return false;
    }

    char host[128];
    int specified_port = 0;
    int http_port = 0;
    int https_port_val = 0;
    resolve_http_ports(input_host, https_port, host, sizeof(host), &http_port, &https_port_val);
    (void)specified_port;

    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context ctr_drbg;
    mbedtls_x509_crt client_crt;
    mbedtls_x509_crt server_crt;
    mbedtls_pk_context client_key;

    mbedtls_entropy_init(&entropy);
    mbedtls_ctr_drbg_init(&ctr_drbg);
    mbedtls_x509_crt_init(&client_crt);
    mbedtls_x509_crt_init(&server_crt);
    mbedtls_pk_init(&client_key);

    bool success = false;
    unsigned char* client_cert_hex = NULL;
    char* path = NULL;
    HttpResponse resp;
    memset(&resp, 0, sizeof(resp));

    unsigned char salt[16];
    unsigned char aes_key[16];
    unsigned char client_challenge[16];
    unsigned char client_secret[16];
    unsigned char server_challenge[16];
    unsigned char server_secret[16];

    const char* pers = "moonlight_pair";
    if (mbedtls_ctr_drbg_seed(&ctr_drbg, mbedtls_entropy_func, &entropy, (const unsigned char*)pers, strlen(pers)) != 0) {
        goto cleanup;
    }

    if (mbedtls_x509_crt_parse(&client_crt, (const unsigned char*)ident->cert_pem, strlen(ident->cert_pem) + 1) != 0) {
        goto cleanup;
    }

    if (mbedtls_pk_parse_key(&client_key, (const unsigned char*)ident->key_pem, strlen(ident->key_pem) + 1, NULL, 0,
                             mbedtls_ctr_drbg_random, &ctr_drbg) != 0) {
        goto cleanup;
    }

    mbedtls_ctr_drbg_random(&ctr_drbg, salt, 16);
    char salt_hex[33];
    hex_encode(salt, 16, salt_hex);

    client_cert_hex = (char*)malloc(strlen(ident->cert_pem) * 2 + 1);
    if (!client_cert_hex) {
        goto cleanup;
    }
    hex_encode((const unsigned char*)ident->cert_pem, strlen(ident->cert_pem), client_cert_hex);

    size_t path_len = strlen(ident->unique_id) + strlen(salt_hex) + strlen(client_cert_hex) + 320;
    path = (char*)malloc(path_len);
    if (!path) {
        goto cleanup;
    }
    snprintf(path, path_len,
             "/pair?uniqueid=%s&devicename=ROOT&updateState=1&phrase=getservercert&salt=%s&clientcert=%s",
             ident->unique_id, salt_hex, client_cert_hex);

    int pair_ports[2];
    int port_count = 0;
    pair_ports[port_count++] = http_port;
    if (http_port == 47989) {
        // Legacy GameStream pairing port for very old hosts
        pair_ports[port_count++] = 37989;
    }

    bool ok = false;
    int active_port = 0;
    bool use_https = false;

    for (int i = 0; i < port_count; i++) {
        int p = pair_ports[i];
        bool https_try = (p == https_port_val && p != http_port);

        ok = http_get(host, p, path, https_try, &resp, 180000);
        if (ok && resp.body && resp.status_code == 200) {
            active_port = p;
            use_https = https_try;
            break;
        }
        if (ok) {
            http_response_free(&resp);
        }
        ok = false;
    }

    if (!ok) {
        goto cleanup;
    }

    char plaincert_hex[8192] = {0};
    extract_xml_tag(resp.body, "plaincert", plaincert_hex, sizeof(plaincert_hex));
    http_response_free(&resp);

    if (strlen(plaincert_hex) == 0) {
        goto cleanup;
    }

    size_t server_cert_pem_max = strlen(plaincert_hex) / 2 + 1;
    unsigned char* server_cert_pem = (unsigned char*)malloc(server_cert_pem_max);
    if (!server_cert_pem) {
        goto cleanup;
    }
    size_t server_cert_pem_len = 0;
    if (!hex_decode(plaincert_hex, server_cert_pem, server_cert_pem_max, &server_cert_pem_len)) {
        free(server_cert_pem);
        goto cleanup;
    }
    server_cert_pem[server_cert_pem_len] = '\0';
    if (mbedtls_x509_crt_parse(&server_crt, server_cert_pem, server_cert_pem_len + 1) != 0) {
        free(server_cert_pem);
        goto cleanup;
    }
    free(server_cert_pem);

    // GameStream gen7+ derives the AES key as SHA-256(salt || PIN)[0..15]
    unsigned char salt_pin[64];
    size_t pin_len = strlen(pin);
    if (pin_len > 48) {
        pin_len = 48;
    }
    memcpy(salt_pin, salt, 16);
    memcpy(salt_pin + 16, pin, pin_len);

    unsigned char sha_key[32];
    mbedtls_sha256(salt_pin, 16 + pin_len, sha_key, 0);

    memcpy(aes_key, sha_key, 16);

    // Phase 2: clientchallenge
    mbedtls_ctr_drbg_random(&ctr_drbg, client_challenge, 16);

    unsigned char enc_client_challenge[16];
    aes_ecb_encrypt(aes_key, client_challenge, enc_client_challenge, 16);

    char enc_client_challenge_hex[33];
    hex_encode(enc_client_challenge, 16, enc_client_challenge_hex);

    char path_buf[1024];
    snprintf(path_buf, sizeof(path_buf), "/pair?uniqueid=%s&devicename=ROOT&updateState=1&clientchallenge=%s",
             ident->unique_id, enc_client_challenge_hex);

    memset(&resp, 0, sizeof(resp));
    ok = http_get(host, active_port, path_buf, use_https, &resp, 30000);
    if (!ok || !resp.body || resp.status_code != 200) {
        if (ok) http_response_free(&resp);
        ok = false;
        goto cleanup;
    }

    char challenge_response_hex[256] = {0};
    extract_xml_tag(resp.body, "challengeresponse", challenge_response_hex, sizeof(challenge_response_hex));
    http_response_free(&resp);

    if (strlen(challenge_response_hex) == 0) {
        goto cleanup;
    }

    unsigned char enc_challenge_resp[128];
    size_t enc_resp_len = 0;
    if (!hex_decode(challenge_response_hex, enc_challenge_resp, sizeof(enc_challenge_resp), &enc_resp_len) || enc_resp_len < 48) {
        goto cleanup;
    }

    unsigned char dec_challenge_resp[128];
    aes_ecb_decrypt(aes_key, enc_challenge_resp, dec_challenge_resp, enc_resp_len);

    // Layout: SHA-256 response hash (32 bytes) followed by the server challenge (16 bytes)
    memcpy(server_challenge, dec_challenge_resp + 32, 16);

    // Phase 3: serverchallengeresp
    mbedtls_ctr_drbg_random(&ctr_drbg, client_secret, 16);

    size_t client_sig_len = client_crt.MBEDTLS_PRIVATE(sig).len;
    unsigned char* client_sig_ptr = client_crt.MBEDTLS_PRIVATE(sig).p;

    size_t hash_input_len = 16 + client_sig_len + 16;
    unsigned char* hash_input = (unsigned char*)malloc(hash_input_len);
    if (!hash_input) {
        goto cleanup;
    }

    memcpy(hash_input, server_challenge, 16);
    memcpy(hash_input + 16, client_sig_ptr, client_sig_len);
    memcpy(hash_input + 16 + client_sig_len, client_secret, 16);

    unsigned char client_hash[32];
    mbedtls_sha256(hash_input, hash_input_len, client_hash, 0);
    free(hash_input);

    unsigned char enc_client_hash[32];
    aes_ecb_encrypt(aes_key, client_hash, enc_client_hash, 32);

    char enc_client_hash_hex[65];
    hex_encode(enc_client_hash, 32, enc_client_hash_hex);

    snprintf(path_buf, sizeof(path_buf), "/pair?uniqueid=%s&devicename=ROOT&updateState=1&serverchallengeresp=%s",
             ident->unique_id, enc_client_hash_hex);

    memset(&resp, 0, sizeof(resp));
    ok = http_get(host, active_port, path_buf, use_https, &resp, 30000);
    if (!ok || !resp.body || resp.status_code != 200) {
        if (ok) http_response_free(&resp);
        ok = false;
        goto cleanup;
    }

    char pairing_secret_hex[2048] = {0};
    extract_xml_tag(resp.body, "pairingsecret", pairing_secret_hex, sizeof(pairing_secret_hex));
    http_response_free(&resp);

    if (strlen(pairing_secret_hex) == 0) {
        goto cleanup;
    }

    unsigned char pairing_secret[1024];
    size_t pairing_secret_len = 0;
    if (!hex_decode(pairing_secret_hex, pairing_secret, sizeof(pairing_secret), &pairing_secret_len) || pairing_secret_len <= 16) {
        goto cleanup;
    }

    memcpy(server_secret, pairing_secret, 16);

    // Verify the server's signature over its secret before trusting it.
    // mbedtls_pk_verify takes the *digest* of the signed message, so hash first.
    {
        unsigned char secret_digest[32];
        mbedtls_sha256(server_secret, 16, secret_digest, 0);

        if (mbedtls_pk_verify(&server_crt.pk, MBEDTLS_MD_SHA256, secret_digest, 32,
                              pairing_secret + 16, pairing_secret_len - 16) != 0) {
            goto cleanup;
        }
    }

    // Verify the PIN: hash(clientChallenge || serverCertSignature || serverSecret)
    size_t server_cert_sig_len = server_crt.MBEDTLS_PRIVATE(sig).len;
    size_t verify_len = 16 + server_cert_sig_len + 16;
    unsigned char* verify_buf = (unsigned char*)malloc(verify_len);
    if (!verify_buf) {
        goto cleanup;
    }

    memcpy(verify_buf, client_challenge, 16);
    memcpy(verify_buf + 16, server_crt.MBEDTLS_PRIVATE(sig).p, server_cert_sig_len);
    memcpy(verify_buf + 16 + server_cert_sig_len, server_secret, 16);

    unsigned char expected_hash[32];
    mbedtls_sha256(verify_buf, verify_len, expected_hash, 0);
    free(verify_buf);

    if (memcmp(expected_hash, dec_challenge_resp, 32) != 0) {
        // Wrong PIN entered on the server
        goto cleanup;
    }

    // Phase 4: clientpairingsecret (RSA-SHA256 over the raw client secret;
    // mbedtls_pk_sign expects the message digest, so hash it first)
    unsigned char client_secret_digest[32];
    mbedtls_sha256(client_secret, 16, client_secret_digest, 0);

    unsigned char client_secret_sig[512];
    size_t secret_sig_len = 0;
    if (mbedtls_pk_sign(&client_key, MBEDTLS_MD_SHA256, client_secret_digest, 32,
                        client_secret_sig, sizeof(client_secret_sig), &secret_sig_len,
                        mbedtls_ctr_drbg_random, &ctr_drbg) != 0) {
        goto cleanup;
    }

    size_t client_pairing_secret_len = 16 + secret_sig_len;
    unsigned char* client_pairing_secret = (unsigned char*)malloc(client_pairing_secret_len);
    if (!client_pairing_secret) {
        goto cleanup;
    }

    memcpy(client_pairing_secret, client_secret, 16);
    memcpy(client_pairing_secret + 16, client_secret_sig, secret_sig_len);

    char* client_pairing_secret_hex = (char*)malloc(client_pairing_secret_len * 2 + 1);
    if (!client_pairing_secret_hex) {
        free(client_pairing_secret);
        goto cleanup;
    }

    hex_encode(client_pairing_secret, client_pairing_secret_len, client_pairing_secret_hex);
    free(client_pairing_secret);

    size_t p4_path_len = strlen(ident->unique_id) + strlen(client_pairing_secret_hex) + 160;
    char* p4_path = (char*)malloc(p4_path_len);
    if (!p4_path) {
        free(client_pairing_secret_hex);
        goto cleanup;
    }

    snprintf(p4_path, p4_path_len, "/pair?uniqueid=%s&devicename=ROOT&updateState=1&clientpairingsecret=%s",
             ident->unique_id, client_pairing_secret_hex);
    free(client_pairing_secret_hex);

    memset(&resp, 0, sizeof(resp));
    ok = http_get(host, active_port, p4_path, use_https, &resp, 30000);
    free(p4_path);

    if (!ok || !resp.body) {
        if (ok) http_response_free(&resp);
        ok = false;
        goto cleanup;
    }

    char paired_str[16] = {0};
    extract_xml_tag(resp.body, "paired", paired_str, sizeof(paired_str));
    http_response_free(&resp);

    if (atoi(paired_str) != 1) {
        goto cleanup;
    }

    // Phase 5: pairchallenge over HTTPS authenticates the newly paired certificate
    {
        char path5[512];
        snprintf(path5, sizeof(path5), "/pair?uniqueid=%s&devicename=ROOT&updateState=1&phrase=pairchallenge",
                 ident->unique_id);

        int https_p = (https_port > 0) ? https_port : ((https_port_val > 0) ? https_port_val : 47984);
        memset(&resp, 0, sizeof(resp));
        bool p5ok = http_get(host, https_p, path5, true, &resp, 30000);
        if (p5ok && resp.body) {
            char paired5[16] = {0};
            extract_xml_tag(resp.body, "paired", paired5, sizeof(paired5));
            http_response_free(&resp);
            if (atoi(paired5) == 1) {
                success = true;
            }
        } else if (resp.body) {
            http_response_free(&resp);
        }
    }

cleanup:
    free(client_cert_hex);
    free(path);
    mbedtls_x509_crt_free(&server_crt);
    mbedtls_x509_crt_free(&client_crt);
    mbedtls_pk_free(&client_key);
    mbedtls_ctr_drbg_free(&ctr_drbg);
    mbedtls_entropy_free(&entropy);
    return success;
}

bool nv_get_app_list(const char* input_host, int https_port, const NvClientIdentity* ident, NvServerInfo* server_info) {
    if (!input_host || !ident || !server_info) return false;

    char host[128];
    int http_port = 0;
    int port = 0;
    resolve_http_ports(input_host, https_port, host, sizeof(host), &http_port, &port);

    HttpResponse resp;
    char path[256];
    snprintf(path, sizeof(path), "/applist?uniqueid=%s", ident->unique_id);

    memset(&resp, 0, sizeof(resp));
    bool ok = http_get(host, port, path, true, &resp, 5000);
    if (!ok || !resp.body) {
        // Legacy GFE fallback port, only for the standard GameStream setup
        if (http_port == 47989) {
            port = 37984;
            ok = http_get(host, port, path, true, &resp, 5000);
        }
    }

    if (!ok || !resp.body) {
        if (ok) http_response_free(&resp);
        return false;
    }

    server_info->app_count = 0;
    const char* cur = resp.body;
    while (cur && *cur && server_info->app_count < 32) {
        const char* app_start = NULL;
        for (const char* c = cur; *c; c++) {
            if (*c == '<' && strncasecmp(c + 1, "App", 3) == 0 && (c[4] == '>' || c[4] == ' ' || c[4] == '\t' || c[4] == '\r' || c[4] == '\n')) {
                app_start = c;
                break;
            }
        }
        if (!app_start) break;

        const char* app_end = NULL;
        for (const char* c = app_start; *c; c++) {
            if (*c == '<' && *(c + 1) == '/' && strncasecmp(c + 2, "App", 3) == 0 && (c[5] == '>' || c[5] == ' ' || c[5] == '\t' || c[5] == '\r' || c[5] == '\n')) {
                const char* close_bracket = strchr(c, '>');
                if (close_bracket) {
                    app_end = close_bracket + 1;
                    break;
                }
            }
        }
        if (!app_end) break;

        size_t app_block_len = app_end - app_start;
        char* app_block = (char*)malloc(app_block_len + 1);
        memcpy(app_block, app_start, app_block_len);
        app_block[app_block_len] = '\0';

        char title[128] = {0};
        char id_str[32] = {0};

        if ((extract_xml_tag(app_block, "AppTitle", title, sizeof(title)) ||
             extract_xml_tag(app_block, "title", title, sizeof(title)) ||
             extract_xml_tag(app_block, "Name", title, sizeof(title))) &&
            (extract_xml_tag(app_block, "ID", id_str, sizeof(id_str)) ||
             extract_xml_tag(app_block, "id", id_str, sizeof(id_str)))) {
            int idx = server_info->app_count;
            strncpy(server_info->apps[idx].name, title, sizeof(server_info->apps[idx].name));
            server_info->apps[idx].id = atoi(id_str);
            server_info->app_count++;
        }

        free(app_block);
        cur = app_end;
    }

    http_response_free(&resp);
    return (server_info->app_count > 0);
}

bool nv_launch_app(const char* input_host, int https_port, const NvClientIdentity* ident,
                  int app_id, int width, int height, int fps, int bitrate_kbps,
                  char* out_rtsp_session_url, size_t out_url_size) {
    if (!input_host || !ident || !out_rtsp_session_url) return false;

    char host[128];
    int http_port = 0;
    int port = 0;
    resolve_http_ports(input_host, https_port, host, sizeof(host), &http_port, &port);

    HttpResponse resp;
    char path[1024];
    snprintf(path, sizeof(path),
             "/launch?uniqueid=%s&appid=%d&mode=%dx%dx%d&additionalStates=1&sops=0&rikey=30313233343536373839414243444546&rikeyid=0&localAudioPlayMode=0",
             ident->unique_id, app_id, width, height, fps);

    memset(&resp, 0, sizeof(resp));
    bool ok = http_get(host, port, path, true, &resp, 10000);
    if (!ok || !resp.body) {
        if (http_port == 47989) {
            port = 37984;
            ok = http_get(host, port, path, true, &resp, 10000);
        }
    }

    if (!ok || !resp.body) {
        if (ok) http_response_free(&resp);
        return false;
    }

    char session_url[256] = {0};
    if (extract_xml_tag(resp.body, "sessionUrl0", session_url, sizeof(session_url))) {
        strncpy(out_rtsp_session_url, session_url, out_url_size);
    } else {
        out_rtsp_session_url[0] = '\0';
    }

    http_response_free(&resp);
    return true;
}

bool nv_resume_app(const char* input_host, int https_port, const NvClientIdentity* ident,
                  char* out_rtsp_session_url, size_t out_url_size) {
    if (!input_host || !ident || !out_rtsp_session_url) return false;

    char host[128];
    int http_port = 0;
    int port = 0;
    resolve_http_ports(input_host, https_port, host, sizeof(host), &http_port, &port);

    HttpResponse resp;
    char path[512];
    snprintf(path, sizeof(path),
             "/resume?uniqueid=%s&rikey=30313233343536373839414243444546&rikeyid=0",
             ident->unique_id);

    memset(&resp, 0, sizeof(resp));
    bool ok = http_get(host, port, path, true, &resp, 10000);
    if (!ok || !resp.body) {
        if (http_port == 47989) {
            port = 37984;
            ok = http_get(host, port, path, true, &resp, 10000);
        }
    }

    if (!ok || !resp.body) {
        if (ok) http_response_free(&resp);
        return false;
    }

    char session_url[256] = {0};
    if (extract_xml_tag(resp.body, "sessionUrl0", session_url, sizeof(session_url))) {
        strncpy(out_rtsp_session_url, session_url, out_url_size);
    }

    http_response_free(&resp);
    return true;
}

bool nv_quit_app(const char* input_host, int https_port, const NvClientIdentity* ident) {
    if (!input_host || !ident) return false;

    char host[128];
    int http_port = 0;
    int port = 0;
    resolve_http_ports(input_host, https_port, host, sizeof(host), &http_port, &port);

    HttpResponse resp;
    char path[256];
    snprintf(path, sizeof(path), "/cancel?uniqueid=%s", ident->unique_id);

    memset(&resp, 0, sizeof(resp));
    bool ok = http_get(host, port, path, true, &resp, 5000);
    if (!ok || !resp.body) {
        if (http_port == 47989) {
            port = 37984;
            ok = http_get(host, port, path, true, &resp, 5000);
        }
    }

    if (!ok || !resp.body) {
        if (ok) http_response_free(&resp);
        return false;
    }

    http_response_free(&resp);
    return true;
}
