#ifndef MYAMP_MEDIA_CONTROLS_H
#define MYAMP_MEDIA_CONTROLS_H

#include <windows.h>

/* Values from Windows.Media.MediaPlaybackStatus and SystemMediaTransportControlsButton. */
typedef enum {
    MEDIA_CLOSED = 0, MEDIA_STOPPED = 2, MEDIA_PLAYING = 3, MEDIA_PAUSED = 4
} MediaStatus;
enum { MEDIA_PLAY = 0, MEDIA_PAUSE = 1, MEDIA_NEXT = 6, MEDIA_PREVIOUS = 7 };
#define WM_MYAMP_MEDIA_BUTTON (WM_APP + 2)

void media_controls_update(HWND window, MediaStatus status);
void media_controls_close(void);

#endif
