// Vitruvian has no way to read one window, nor to list the windows with their tokens (that is Haiku's private app_server
// interface): the source list is "Desktop" and "Audio only", and the screen is read the ordinary way (BScreen::ReadBitmap).
#ifndef HRECORD_VITRUVIAN_WINDOW_CAPTURE_H
#define HRECORD_VITRUVIAN_WINDOW_CAPTURE_H

#include <Bitmap.h>
#include <InterfaceDefs.h>
#include <OS.h>
#include <Rect.h>
#include <Point.h>
#include <Screen.h>

#include <stdint.h>
#include <stdlib.h>

struct client_window_info {
	int32		team;
	int32		server_token;
	int32		feel;
	uint32		workspaces;
	int32		show_hide_level;
	bool		is_mini;
	float		border_size, tab_height;
	int32		window_left, window_top, window_right, window_bottom;
	char		name[256];
};

static inline bool IsCompositedDesktop() { return false; }
static inline int32* get_token_list(team_id, int32* count) { *count = 0; return NULL; }
static inline client_window_info* get_window_info(int32) { return NULL; }

static inline BRect
WindowOuterRect(const client_window_info& info)
{
	return BRect(info.window_left, info.window_top, info.window_right, info.window_bottom);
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
