#ifndef AUDIO_RENDERER_H
#define AUDIO_RENDERER_H

#include <windows.h>
#include <stdbool.h>
#include "Limelight.h"

/*
 * Audio playback for the stream. Opus packets from the host are decoded and
 * handed to DirectSound or waveOut, whichever the user selected.
 */

#ifdef __cplusplus
extern "C" {
#endif

extern AUDIO_RENDERER_CALLBACKS g_AudioCallbacks;

void audio_renderer_set_hwnd(HWND hwnd);

// Output backend chosen in the Settings dialog.
#define AUDIO_PREF_AUTO    0
#define AUDIO_PREF_DSOUND  1
#define AUDIO_PREF_WAVEOUT 2
#define AUDIO_PREF_NONE    3
void audio_renderer_set_enabled(bool enabled);
void audio_renderer_set_backend(int preference);
// Playback volume as a percentage: 0 is silent, 100 is full scale.
void audio_renderer_set_volume(int volume);

#ifdef __cplusplus
}
#endif

#endif // AUDIO_RENDERER_H
