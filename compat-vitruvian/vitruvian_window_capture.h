// Vitruvian can list the windows and say where each one is (app_server's private window calls, in WindowInfo.h, as the Deskbar
// uses them) but has no way to read one window's own picture: a window is recorded as the part of the screen it covers
// (BScreen::ReadBitmap), so whatever covers it is recorded too.
#ifndef HRECORD_VITRUVIAN_WINDOW_CAPTURE_H
#define HRECORD_VITRUVIAN_WINDOW_CAPTURE_H

#include <Bitmap.h>
#include <InterfaceDefs.h>
#include <OS.h>
#include <Rect.h>
#include <Point.h>
#include <Screen.h>

#include <WindowInfo.h>

#include <math.h>
#include <stdint.h>
#include <stdlib.h>

static inline bool IsCompositedDesktop() { return false; }

// The part of the screen a window covers, its border and tab with it.
static inline BRect
WindowOuterRect(const client_window_info& info)
{
	const float border = ceilf(info.border_size);
	const float tab = ceilf(info.tab_height);
	return BRect(info.window_left - border, info.window_top - border - tab, info.window_right + border,
		info.window_bottom + border);
}

class WindowPicture {
public:
	bool Available() const { return false; }
	status_t Read(int32, int32, int32) { return B_ERROR; }
	const uint8* Bits() const { return NULL; }
	int32 BytesPerRow() const { return 0; }
	int32 Width() const { return 0; }
	int32 Height() const { return 0; }
};

class PictureOrigin {
public:
	BPoint Get(const client_window_info&, const uint8*, int32, int32, int32) { return BPoint(0, 0); }
};

#endif
