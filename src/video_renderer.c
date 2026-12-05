#include "video_renderer.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <windows.h>
#include <d3d9.h>

#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>

/*
 * Software H.264 decoding and presentation.
 *
 * Two presentation paths are supported:
 *   - Direct3D 9: frames are written to a lockable SYSTEMMEM surface, copied
 *     to a DEFAULT-pool surface and stretched onto the back buffer. Recent
 *     drivers can accept YV12 directly, which keeps colour conversion on the
 *     GPU; older ones get a CPU conversion to BGRA.
 *   - GDI: the frame is converted to 32-bit BGRA and stretched with
 *     StretchDIBits. Slower, but it works on any XP install.
 *
 * The decode callback runs on the network/decoder thread, so the render path
 * is protected by a critical section that the paint handler also takes.
 */

VideoRendererContext g_VideoContext = {0};

// d3d9.dll is loaded dynamically; the client still runs (with the GDI
// backend) on systems where Direct3D 9 is missing or broken.
typedef IDirect3D9* (WINAPI *LPDIRECT3DCREATE9)(UINT);

static HMODULE g_hD3D9Lib = NULL;
static LPDIRECT3DCREATE9 pfnDirect3DCreate9 = NULL;

typedef enum {
    RENDER_BACKEND_D3D9,
    RENDER_BACKEND_GDI
} RenderBackend;

static RenderBackend g_Backend = RENDER_BACKEND_GDI;
static int g_PreferredBackend = VIDEO_BACKEND_AUTO;
static bool g_RenderLogging = true;

void video_renderer_set_backend(int backend) {
    if (backend < VIDEO_BACKEND_AUTO || backend > VIDEO_BACKEND_GDI) backend = VIDEO_BACKEND_AUTO;
    g_PreferredBackend = backend;
}

void video_renderer_set_logging(bool enabled) {
    g_RenderLogging = enabled;
}

static LPDIRECT3D9 g_pD3D = NULL;
static LPDIRECT3DDEVICE9 g_pd3dDevice = NULL;
// Frames are assembled in a lockable system-memory surface, then copied to a
// DEFAULT-pool surface that StretchRect can read.
static IDirect3DSurface9* g_pSysSurface = NULL;
static IDirect3DSurface9* g_pOffscreenSurface = NULL;
static IDirect3DSurface9* g_pBackBuffer = NULL;
static bool g_bUseHardwareYV12 = false;

// GDI fallback state: one top-down BGRA buffer and the matching DIB info.
static uint8_t* g_pGdiRgbBuffer = NULL;
static int g_GdiRgbBufferSize = 0;
static int g_GdiWidth = 0;
static int g_GdiHeight = 0;
static BITMAPINFO g_Bmi;
static bool g_GdiHasFrame = false;

// Decoder state. One context and one reusable packet/frame pair are kept for
// the lifetime of the stream; reconnecting reuses them after cleanup.
static const AVCodec* g_pCodec = NULL;
static AVCodecContext* g_pCodecCtx = NULL;
static AVFrame* g_pFrame = NULL;
static AVPacket* g_pPacket = NULL;
static struct SwsContext* g_pSwsCtx = NULL;
static int g_SwsSrcW = 0, g_SwsSrcH = 0, g_SwsSrcFmt = -1;

static CRITICAL_SECTION g_RenderLock;
static bool g_RenderLockInit = false;

static FILE* g_Log = NULL;
static bool g_LogOpened = false;
// Written by the decode thread and sampled by the stream watchdog, hence the
// interlocked access.
static volatile LONG g_DecodedFrames = 0;
static int g_RenderedFrames = 0;
static int g_FirstFrameLogged = 0;

int video_renderer_frames_decoded(void) {
    return (int)InterlockedCompareExchange(&g_DecodedFrames, 0, 0);
}

// Stall and keyframe recovery state. If packets keep arriving but no frame
// leaves the decoder, the reference chain is broken and the host has to send
// a new IDR frame.
static DWORD g_StreamStartTick = 0;
static DWORD g_LastOutputTick = 0;
static DWORD g_LastIdrRequestTick = 0;
static int g_DecodeErrors = 0;
static bool g_StreamActive = false;

static void vlog(const char* fmt, ...) {
    // Video logging is optional: it is switched off unless the user enabled
    // detailed logs in the Settings dialog.
    if (!g_Log || !g_RenderLogging) return;
    fprintf(g_Log, "[%8lu] ", (unsigned long)GetTickCount());
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_Log, fmt, ap);
    va_end(ap);
    fflush(g_Log);
}

static void open_log(void) {
    if (g_Log) return;
    char path[MAX_PATH];
    GetModuleFileNameA(NULL, path, sizeof(path));
    char* slash = strrchr(path, '\\');
    if (slash) *(slash + 1) = '\0';
    strncat(path, "ml-video.log", sizeof(path) - strlen(path) - 1);
    // First session in this process truncates the log; later sessions (after an
    // automatic reconnect) append so that nothing is lost.
    g_Log = fopen(path, g_LogOpened ? "a" : "w");
    g_LogOpened = true;
}

#define FOURCC_YV12 0x32315659 // 'YV12'

static bool create_surfaces(D3DFORMAT fmt, int width, int height) {
    // SYSTEMMEM is required for LockRect; DEFAULT is required for StretchRect.
    // Both must exist before the frame can be presented.
    HRESULT hr = IDirect3DDevice9_CreateOffscreenPlainSurface(
        g_pd3dDevice, width, height, fmt, D3DPOOL_SYSTEMMEM, &g_pSysSurface, NULL);
    if (FAILED(hr) || !g_pSysSurface) {
        vlog("d3d9: SYSTEMMEM surface create failed (fmt=%08X hr=%08X)\n", (unsigned)fmt, (unsigned)hr);
        return false;
    }

    hr = IDirect3DDevice9_CreateOffscreenPlainSurface(
        g_pd3dDevice, width, height, fmt, D3DPOOL_DEFAULT, &g_pOffscreenSurface, NULL);
    if (FAILED(hr) || !g_pOffscreenSurface) {
        vlog("d3d9: DEFAULT surface create failed (fmt=%08X hr=%08X)\n", (unsigned)fmt, (unsigned)hr);
        IDirect3DSurface9_Release(g_pSysSurface);
        g_pSysSurface = NULL;
        return false;
    }

    return true;
}

static void release_d3d(void) {
    // Release in reverse creation order: back buffer, device, then the
    // Direct3D object and the DLL.
    if (g_pSysSurface) { IDirect3DSurface9_Release(g_pSysSurface); g_pSysSurface = NULL; }
    if (g_pOffscreenSurface) { IDirect3DSurface9_Release(g_pOffscreenSurface); g_pOffscreenSurface = NULL; }
    if (g_pBackBuffer) { IDirect3DSurface9_Release(g_pBackBuffer); g_pBackBuffer = NULL; }
    if (g_pd3dDevice) { IDirect3DDevice9_Release(g_pd3dDevice); g_pd3dDevice = NULL; }
    if (g_pD3D) { IDirect3D9_Release(g_pD3D); g_pD3D = NULL; }
    if (g_hD3D9Lib) { FreeLibrary(g_hD3D9Lib); g_hD3D9Lib = NULL; }
    pfnDirect3DCreate9 = NULL;
    g_bUseHardwareYV12 = false;
}

// Returns false if the D3D9 path cannot be used at runtime.
static bool render_frame_d3d9(AVFrame* frame) {
    if (!g_pd3dDevice || !g_pSysSurface || !g_pOffscreenSurface) return false;

    D3DLOCKED_RECT lockedRect;
    if (FAILED(IDirect3DSurface9_LockRect(g_pSysSurface, &lockedRect, NULL, 0))) {
        vlog("d3d9: LockRect(SYSTEMMEM) failed\n");
        return false;
    }

    bool ok = true;

    if (g_bUseHardwareYV12 && frame->format == AV_PIX_FMT_YUV420P) {
        // YV12 stores Y, then V, then U. The decoder gives us Y, U, V, so the
        // chroma planes are copied in V-U order.
        unsigned char* dst = (unsigned char*)lockedRect.pBits;
        int pitch = lockedRect.Pitch;

        for (int y = 0; y < frame->height; y++) {
            memcpy(dst + y * pitch, frame->data[0] + y * frame->linesize[0], frame->width);
        }

        unsigned char* dstV = dst + pitch * frame->height;
        int uvPitch = pitch / 2;
        for (int y = 0; y < frame->height / 2; y++) {
            memcpy(dstV + y * uvPitch, frame->data[2] + y * frame->linesize[2], frame->width / 2);
        }

        unsigned char* dstU = dstV + uvPitch * (frame->height / 2);
        for (int y = 0; y < frame->height / 2; y++) {
            memcpy(dstU + y * uvPitch, frame->data[1] + y * frame->linesize[1], frame->width / 2);
        }
    } else {
        // No GPU colour conversion: sws_scale writes BGRA straight into the
        // locked surface. The pitch comes from Direct3D, not from the width.
        uint8_t* dstData[4] = { (uint8_t*)lockedRect.pBits, 0, 0, 0 };
        int dstLinesize[4] = { lockedRect.Pitch, 0, 0, 0 };

        sws_scale(g_pSwsCtx, (const uint8_t* const*)frame->data, frame->linesize,
                  0, frame->height, dstData, dstLinesize);
    }

    IDirect3DSurface9_UnlockRect(g_pSysSurface);

    if (FAILED(IDirect3DDevice9_UpdateSurface(g_pd3dDevice, g_pSysSurface, NULL, g_pOffscreenSurface, NULL))) {
        vlog("d3d9: UpdateSurface failed\n");
        return false;
    }

    if (FAILED(IDirect3DDevice9_BeginScene(g_pd3dDevice))) {
        vlog("d3d9: BeginScene failed\n");
        return false;
    }

    if (g_pBackBuffer) {
        RECT srcRect = { 0, 0, frame->width, frame->height };
        RECT dstRect;
        GetClientRect(g_VideoContext.hwnd, &dstRect);

        // Some XP-era drivers refuse linear filtering for RGB StretchRect, so
        // retry with point sampling before giving up on D3D9 entirely.
        HRESULT srh = IDirect3DDevice9_StretchRect(g_pd3dDevice, g_pOffscreenSurface, &srcRect,
                                                   g_pBackBuffer, &dstRect, D3DTEXF_LINEAR);
        if (FAILED(srh)) {
            srh = IDirect3DDevice9_StretchRect(g_pd3dDevice, g_pOffscreenSurface, &srcRect,
                                               g_pBackBuffer, &dstRect, D3DTEXF_NONE);
        }
        if (FAILED(srh)) {
            ok = false;
            vlog("d3d9: StretchRect failed hr=%08X\n", (unsigned)srh);
        }
    }

    IDirect3DDevice9_EndScene(g_pd3dDevice);
    IDirect3DDevice9_Present(g_pd3dDevice, NULL, NULL, NULL, NULL);

    return ok;
}

static void gdi_blit_locked(void) {
    // Called with the render lock held. Stretch the latest BGRA frame to the
    // current client size; COLORONCOLOR is the fastest mode on XP drivers.
    if (!g_GdiHasFrame || !g_pGdiRgbBuffer || !g_VideoContext.hwnd) return;

    HDC hdc = GetDC(g_VideoContext.hwnd);
    if (!hdc) return;

    RECT clientRect;
    GetClientRect(g_VideoContext.hwnd, &clientRect);
    int clientW = clientRect.right - clientRect.left;
    int clientH = clientRect.bottom - clientRect.top;

    if (clientW > 0 && clientH > 0) {
        SetStretchBltMode(hdc, COLORONCOLOR);
        StretchDIBits(
            hdc,
            0, 0, clientW, clientH,
            0, 0, g_GdiWidth, g_GdiHeight,
            g_pGdiRgbBuffer,
            &g_Bmi,
            DIB_RGB_COLORS,
            SRCCOPY);
    }

    ReleaseDC(g_VideoContext.hwnd, hdc);
}

static bool ensure_gdi_buffers(AVFrame* frame) {
    if (g_GdiWidth == frame->width && g_GdiHeight == frame->height && g_pGdiRgbBuffer) {
        return true;
    }

    // Four bytes per pixel, top-down so row zero is the top of the image.
    int needed = frame->width * frame->height * 4;
    uint8_t* buf = (uint8_t*)realloc(g_pGdiRgbBuffer, needed);
    if (!buf) return false;

    g_pGdiRgbBuffer = buf;
    g_GdiRgbBufferSize = needed;
    g_GdiWidth = frame->width;
    g_GdiHeight = frame->height;

    memset(&g_Bmi, 0, sizeof(g_Bmi));
    g_Bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    g_Bmi.bmiHeader.biWidth = frame->width;
    g_Bmi.bmiHeader.biHeight = -frame->height; // top-down
    g_Bmi.bmiHeader.biPlanes = 1;
    g_Bmi.bmiHeader.biBitCount = 32;
    g_Bmi.bmiHeader.biCompression = BI_RGB;

    vlog("gdi: buffers resized to %dx%d\n", frame->width, frame->height);
    return true;
}

static bool ensure_sws(AVFrame* frame) {
    int fmt = frame->format;
    // Recreate the scaler only when the source geometry or pixel format
    // changes; sws_getContext is relatively expensive.
    if (g_pSwsCtx && g_SwsSrcW == frame->width && g_SwsSrcH == frame->height && g_SwsSrcFmt == fmt) {
        return true;
    }

    if (g_pSwsCtx) {
        sws_freeContext(g_pSwsCtx);
        g_pSwsCtx = NULL;
    }

    g_pSwsCtx = sws_getContext(
        frame->width, frame->height, (enum AVPixelFormat)fmt,
        frame->width, frame->height, AV_PIX_FMT_BGRA,
        SWS_FAST_BILINEAR, NULL, NULL, NULL);

    if (!g_pSwsCtx) {
        vlog("sws: getContext failed for %dx%d fmt=%s\n",
             frame->width, frame->height, av_get_pix_fmt_name((enum AVPixelFormat)fmt));
        return false;
    }

    g_SwsSrcW = frame->width;
    g_SwsSrcH = frame->height;
    g_SwsSrcFmt = fmt;
    vlog("sws: context %dx%d %s -> BGRA\n", frame->width, frame->height,
         av_get_pix_fmt_name((enum AVPixelFormat)fmt));
    return true;
}

static bool render_frame_gdi(AVFrame* frame) {
    if (!g_VideoContext.hwnd) return false;
    if (!ensure_gdi_buffers(frame)) return false;
    if (!ensure_sws(frame)) return false;

    uint8_t* dstData[4] = { g_pGdiRgbBuffer, 0, 0, 0 };
    int dstLinesize[4] = { frame->width * 4, 0, 0, 0 };

    sws_scale(g_pSwsCtx, (const uint8_t* const*)frame->data, frame->linesize,
              0, frame->height, dstData, dstLinesize);

    g_GdiHasFrame = true;
    gdi_blit_locked();
    return true;
}

static void render_frame(AVFrame* frame) {
    if (!frame) return;

    EnterCriticalSection(&g_RenderLock);

    bool rendered = false;
    if (g_Backend == RENDER_BACKEND_D3D9) {
        if (!ensure_sws(frame)) {
            LeaveCriticalSection(&g_RenderLock);
            return;
        }
        rendered = render_frame_d3d9(frame);
        if (!rendered) {
            // The driver accepted the device but cannot present frames. Drop
            // to GDI for the rest of the session instead of retrying forever.
            vlog("d3d9: falling back to GDI\n");
            g_Backend = RENDER_BACKEND_GDI;
            release_d3d();
        }
    }

    if (!rendered && g_Backend == RENDER_BACKEND_GDI) {
        rendered = render_frame_gdi(frame);
    }

    if (rendered) {
        g_RenderedFrames++;
    }

    LeaveCriticalSection(&g_RenderLock);
}

static bool init_d3d9_backend(int width, int height) {
    // Create a windowed device with an immediate swap interval: vsync would
    // add up to one refresh of latency, which is exactly what a stream client
    // cannot afford. MULTITHREADED is required because rendering happens on
    // the decoder thread while the window lives on the UI thread.
    g_hD3D9Lib = LoadLibraryA("d3d9.dll");
    if (!g_hD3D9Lib) return false;

    pfnDirect3DCreate9 = (LPDIRECT3DCREATE9)GetProcAddress(g_hD3D9Lib, "Direct3DCreate9");
    if (!pfnDirect3DCreate9) return false;

    g_pD3D = pfnDirect3DCreate9(D3D_SDK_VERSION);
    if (!g_pD3D) return false;

    D3DPRESENT_PARAMETERS d3dpp;
    memset(&d3dpp, 0, sizeof(d3dpp));
    d3dpp.Windowed = TRUE;
    d3dpp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    d3dpp.hDeviceWindow = g_VideoContext.hwnd;
    d3dpp.BackBufferFormat = D3DFMT_X8R8G8B8;
    d3dpp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;

    HRESULT hr = IDirect3D9_CreateDevice(
        g_pD3D, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, g_VideoContext.hwnd,
        D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_MULTITHREADED,
        &d3dpp, &g_pd3dDevice);

    if (FAILED(hr)) {
        // Some XP drivers advertise hardware vertex processing but fail to
        // create the device with it; software processing is slow but works.
        hr = IDirect3D9_CreateDevice(
            g_pD3D, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, g_VideoContext.hwnd,
            D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_MULTITHREADED,
            &d3dpp, &g_pd3dDevice);
    }

    if (FAILED(hr) || !g_pd3dDevice) {
        vlog("d3d9: CreateDevice failed hr=%08X\n", (unsigned)hr);
        return false;
    }

    IDirect3DDevice9_GetBackBuffer(g_pd3dDevice, 0, 0, D3DBACKBUFFER_TYPE_MONO, &g_pBackBuffer);

    // YV12 conversion is done by the GPU when supported; both surfaces must be
    // created in pools that allow locking (SYSTEMMEM) and StretchRect (DEFAULT).
    if (create_surfaces((D3DFORMAT)FOURCC_YV12, width, height)) {
        g_bUseHardwareYV12 = true;
        vlog("d3d9: YV12 surfaces created (%dx%d)\n", width, height);
        return true;
    }

    if (create_surfaces(D3DFMT_X8R8G8B8, width, height)) {
        g_bUseHardwareYV12 = false;
        vlog("d3d9: X8R8G8B8 surfaces created (%dx%d), CPU colour conversion\n", width, height);
        return true;
    }

    vlog("d3d9: could not create any usable surface pair\n");
    return false;
}

static int dr_setup(int videoFormat, int width, int height, int redrawRate, void* context, int drFlags) {
    // Called once per connection, before the first packet. Everything that is
    // not stream-specific is reused across reconnects.
    open_log();
    vlog("setup: format=%d %dx%d@%d\n", videoFormat, width, height, redrawRate);

    g_VideoContext.stream_width = width;
    g_VideoContext.stream_height = height;
    g_VideoContext.stream_fps = redrawRate;

    if (!g_RenderLockInit) {
        InitializeCriticalSection(&g_RenderLock);
        g_RenderLockInit = true;
    }

    g_pCodec = avcodec_find_decoder_by_name("h264");
    if (!g_pCodec) {
        g_pCodec = avcodec_find_decoder(AV_CODEC_ID_H264);
    }
    if (!g_pCodec) {
        vlog("setup: no H.264 decoder\n");
        return -1;
    }

    g_pCodecCtx = avcodec_alloc_context3(g_pCodec);
    if (!g_pCodecCtx) return -1;

    // The bitstream carries its own SPS/PPS (Sunshine sends them in-band), so
    // no extradata is needed here.
    // Two decoder threads are enough for 720p30 on the target hardware and
    // keep latency below the point where slices would have to be buffered.
    g_pCodecCtx->width = width;
    g_pCodecCtx->height = height;
    g_pCodecCtx->pix_fmt = AV_PIX_FMT_YUV420P;
    g_pCodecCtx->thread_count = 2;
    g_pCodecCtx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    g_pCodecCtx->flags2 |= AV_CODEC_FLAG2_FAST;

    if (avcodec_open2(g_pCodecCtx, g_pCodec, NULL) < 0) {
        vlog("setup: avcodec_open2 failed\n");
        return -1;
    }

    g_pFrame = av_frame_alloc();
    g_pPacket = av_packet_alloc();

    g_GdiRgbBufferSize = width * height * 4;
    g_pGdiRgbBuffer = (uint8_t*)malloc(g_GdiRgbBufferSize);
    g_GdiWidth = width;
    g_GdiHeight = height;
    g_GdiHasFrame = false;

    memset(&g_Bmi, 0, sizeof(g_Bmi));
    g_Bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    g_Bmi.bmiHeader.biWidth = width;
    g_Bmi.bmiHeader.biHeight = -height;
    g_Bmi.bmiHeader.biPlanes = 1;
    g_Bmi.bmiHeader.biBitCount = 32;
    g_Bmi.bmiHeader.biCompression = BI_RGB;

    g_DecodedFrames = 0;
    g_RenderedFrames = 0;
    g_FirstFrameLogged = 0;
    g_DecodeErrors = 0;
    g_LastOutputTick = 0;
    g_LastIdrRequestTick = 0;
    g_StreamStartTick = GetTickCount();
    g_StreamActive = false;

    // Software colour conversion is always initialised, because it is also the
    // fallback if the GPU path fails at runtime.
    AVFrame* tmp = av_frame_alloc();
    if (tmp) {
        tmp->width = width;
        tmp->height = height;
        tmp->format = AV_PIX_FMT_YUV420P;
        ensure_sws(tmp);
        av_frame_free(&tmp);
    }

    bool d3dReady = false;
    if (g_PreferredBackend != VIDEO_BACKEND_GDI) {
        d3dReady = init_d3d9_backend(width, height);
    }
    if (d3dReady) {
        g_Backend = RENDER_BACKEND_D3D9;
        vlog("setup: backend=D3D9 (preference=%d)\n", g_PreferredBackend);
    } else {
        g_Backend = RENDER_BACKEND_GDI;
        release_d3d();
        if (g_PreferredBackend == VIDEO_BACKEND_D3D9) {
            vlog("setup: D3D9 requested but unavailable - using GDI fallback\n");
        } else {
            vlog("setup: backend=GDI (preference=%d)\n", g_PreferredBackend);
        }
    }

    return DR_OK;
}

static void dr_start(void) {
    g_StreamActive = true;
    g_LastOutputTick = GetTickCount();
    vlog("start\n");
}

static void dr_stop(void) {
    g_StreamActive = false;
    vlog("stop: decoded=%d rendered=%d errors=%d uptime=%lums\n",
         (int)g_DecodedFrames, g_RenderedFrames, g_DecodeErrors,
         (unsigned long)(GetTickCount() - g_StreamStartTick));
}

static void dr_release(void) {
    if (g_RenderLockInit) EnterCriticalSection(&g_RenderLock);

    g_StreamActive = false;
    release_d3d();

    if (g_pGdiRgbBuffer) {
        free(g_pGdiRgbBuffer);
        g_pGdiRgbBuffer = NULL;
    }
    g_GdiHasFrame = false;

    if (g_pSwsCtx) {
        sws_freeContext(g_pSwsCtx);
        g_pSwsCtx = NULL;
    }
    g_SwsSrcW = g_SwsSrcH = 0;
    g_SwsSrcFmt = -1;

    if (g_pFrame) av_frame_free(&g_pFrame);
    if (g_pPacket) av_packet_free(&g_pPacket);
    if (g_pCodecCtx) avcodec_free_context(&g_pCodecCtx);

    if (g_RenderLockInit) {
        LeaveCriticalSection(&g_RenderLock);
        DeleteCriticalSection(&g_RenderLock);
        g_RenderLockInit = false;
    }

    vlog("release\n");
    if (g_Log) {
        fclose(g_Log);
        g_Log = NULL;
    }
}

static int dr_submit_decode_unit(PDECODE_UNIT du) {
    if (!g_pCodecCtx || !du || du->fullLength == 0) return DR_OK;

    DWORD now = GetTickCount();
    bool need_idr = false;

    // Frames keep arriving but nothing has come out of the decoder for a
    // while: the reference chain is broken (packet loss on Wi-Fi). Ask the
    // host for a keyframe, otherwise the picture stays frozen forever.
    if (g_LastOutputTick != 0 && (now - g_LastOutputTick) > 1000) {
        need_idr = true;
    }

    AVPacket* pkt = g_pPacket;
    av_packet_unref(pkt);

    // A decode unit is usually a single buffer. If the depacketizer split it,
    // copy the fragments into one contiguous packet because libavcodec parses
    // Annex-B data as a single buffer.
    if (du->bufferList && du->bufferList->next == NULL) {
        pkt->data = (uint8_t*)du->bufferList->data;
        pkt->size = du->bufferList->length;
    } else {
        if (av_new_packet(pkt, du->fullLength) < 0) return DR_OK;
        int offset = 0;
        for (PLENTRY entry = du->bufferList; entry != NULL; entry = entry->next) {
            memcpy(pkt->data + offset, entry->data, entry->length);
            offset += entry->length;
        }
    }

    int ret = avcodec_send_packet(g_pCodecCtx, pkt);
    if (ret < 0) {
        g_DecodeErrors++;
        vlog("decode: send_packet failed %d (frame %d type %d)\n",
             ret, du->frameNumber, du->frameType);
        need_idr = true;
    } else {
        // Drain every frame the decoder can produce for this packet. A single
        // packet normally yields one frame, but flushing after an IDR can
        // yield more.
        for (;;) {
            ret = avcodec_receive_frame(g_pCodecCtx, g_pFrame);
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
                break;
            } else if (ret < 0) {
                g_DecodeErrors++;
                vlog("decode: receive_frame failed %d\n", ret);
                need_idr = true;
                break;
            }

            g_DecodedFrames++;
            g_LastOutputTick = GetTickCount();

            if (!g_FirstFrameLogged) {
                const char* name = av_get_pix_fmt_name((enum AVPixelFormat)g_pFrame->format);
                vlog("decode: first frame %dx%d fmt=%s after %lums\n",
                     g_pFrame->width, g_pFrame->height, name ? name : "?",
                     (unsigned long)(g_LastOutputTick - g_StreamStartTick));
                g_FirstFrameLogged = 1;
            }

            render_frame(g_pFrame);
        }
    }

    if (need_idr && g_StreamActive &&
        (g_LastIdrRequestTick == 0 || (now - g_LastIdrRequestTick) > 500)) {
        // Do not flood the host: at most one refresh request every 500 ms
        // until video comes back.
        g_LastIdrRequestTick = now;
        vlog("stall: requesting IDR (no output for %lums, errors=%d)\n",
             g_LastOutputTick ? (unsigned long)(now - g_LastOutputTick) : 0,
             g_DecodeErrors);
        // The depacketizer turns DR_NEED_IDR into a decoder refresh request.
        return DR_NEED_IDR;
    }

    return DR_OK;
}

void video_renderer_repaint(void) {
    // The GDI frame lives in our buffer, so a WM_PAINT can redraw it at any
    // time. D3D9 presents its own back buffer and needs no repaint here.
    if (!g_RenderLockInit || !g_VideoContext.hwnd) return;
    EnterCriticalSection(&g_RenderLock);
    if (g_Backend == RENDER_BACKEND_GDI) {
        gdi_blit_locked();
    }
    LeaveCriticalSection(&g_RenderLock);
}

DECODER_RENDERER_CALLBACKS g_VideoCallbacks = {
    .setup = dr_setup,
    .start = dr_start,
    .stop = dr_stop,
    .cleanup = dr_release,
    .submitDecodeUnit = dr_submit_decode_unit,
    .capabilities = 0,
};
