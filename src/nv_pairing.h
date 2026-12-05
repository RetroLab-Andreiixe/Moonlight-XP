#ifndef NV_PAIRING_H
#define NV_PAIRING_H

/*
 * GameStream control API: pairing, server information, app list, launch,
 * resume and quit. The same requests are used by Sunshine and Wolf, which
 * implement the NVIDIA HTTPS protocol.
 */

#include <stdbool.h>
#include <stddef.h>

#define MAX_APPS 128
#define MAX_APP_NAME 128

typedef struct {
    int id;
    char name[MAX_APP_NAME];
    bool is_hdr;
} NvApp;

typedef struct {
    char hostname[128];
    char address[128];
    int https_port;
    int http_port;
    char server_version[32];
    bool is_paired;
    int app_count;
    NvApp apps[MAX_APPS];
} NvServerInfo;

typedef struct {
    char unique_id[64];
    char cert_path[260];
    char key_path[260];
    char* cert_pem;
    char* key_pem;
} NvClientIdentity;

// Load the client certificate and key, generating them on first run if needed.
bool nv_init_client_identity(NvClientIdentity* ident, const char* cert_dir);

// Ask the host who it is and whether this client is already paired.
bool nv_get_server_info(const char* host, int https_port, NvServerInfo* out_info);

// Run the four-step PIN pairing handshake. The PIN is typed by the user in
// the Sunshine web UI or the GeForce Experience pairing dialog.
bool nv_pair_server(const char* host, int https_port, const NvClientIdentity* ident, const char* pin);

// Download the host's application list into server_info->apps.
bool nv_get_app_list(const char* host, int https_port, const NvClientIdentity* ident, NvServerInfo* server_info);

// Start an app (or the desktop) and return the RTSP URL the media session
// should connect to.
bool nv_launch_app(const char* host, int https_port, const NvClientIdentity* ident, int app_id, int width, int height, int fps, int bitrate_kbps, char* out_session_url, size_t session_url_len);

// Reconnect to a session that is already running and get a fresh RTSP URL.
bool nv_resume_app(const char* host, int https_port, const NvClientIdentity* ident, char* out_session_url, size_t session_url_len);

// Tell the host to close the running app instead of leaving it paused.
bool nv_quit_app(const char* host, int https_port, const NvClientIdentity* ident);

#endif // NV_PAIRING_H
