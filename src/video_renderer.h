#ifndef VIDEO_RENDERER_H
#define VIDEO_RENDERER_H

#include <windows.h>
#include <stdbool.h>
#include "Limelight.h"

/*
 * Video decoding and presentation. H.264 frames are decoded in software and
 * drawn with Direct3D 9 when available, or with a plain GDI StretchDIBits
 * fallback for machines without usable 3D drivers.
 */

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    HWND hwnd;
    int stream_width;
    int stream_height;
    int stream_fps;
    bool fullscreen;
    bool quit_requested;
} VideoRendererContext;

extern DECODER_RENDERER_CALLBACKS g_VideoCallbacks;
extern VideoRendererContext g_VideoContext;

bool video_renderer_init(HWND parent_hwnd, int width, int height, int fps, bool fullscreen);
void video_renderer_destroy(void);

// Frames decoded since the stream started. The watchdog samples this counter
// to notice a channel that is connected but no longer delivering video.
int video_renderer_frames_decoded(void);

// Renderer preference from the Settings dialog. Auto tries D3D9 first, then
// falls back to GDI if the device cannot be created.
#define VIDEO_BACKEND_AUTO 0
#define VIDEO_BACKEND_D3D9 1
#define VIDEO_BACKEND_GDI  2
void video_renderer_set_backend(int backend);
void video_renderer_set_logging(bool enabled);

#ifdef __cplusplus
}
#endif

#endif // VIDEO_RENDERER_H
