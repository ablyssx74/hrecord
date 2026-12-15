// hrecord_mixer's preview: a thread of its own that reads what a recording would show, a few times a second, and hands the
// window small pictures of it.
#ifndef HRECORD_PREVIEW_H
#define HRECORD_PREVIEW_H

#include <Bitmap.h>
#include <Message.h>
#include <Messenger.h>
#include <Screen.h>

#include <algorithm>
#include <atomic>
#include <vector>

#include "cursor_overlay.h"
#include "window_capture.h"


// what is recorded: the app_server token of a window, or one of these
static const int32 kSourceDesktop = -1;
static const int32 kSourceAudioOnly = -2;

static const uint32 kMsgPreview = 'prv!';


// The screen of a composited desktop, followed with app_server's screen observer (as hrecord's own capture does): only what has
// changed is copied.
#ifdef HRECORD_VITRUVIAN
class ScreenFollower {
public:
	const uint8* Read(int32, int32) { return NULL; }
	void Stop() {}
};
#else
class ScreenFollower {
public:
	~ScreenFollower() { Stop(); }

	const uint8* Read(int32 width, int32 height)
	{
		if (fFailed || !IsCompositedDesktop())
			return NULL;
		if (fArea >= 0 && (width != fWidth || height != fHeight))
			Stop();
		if (fArea < 0) {
			const size_t size = ((size_t)width * 4 * height + B_PAGE_SIZE - 1) & ~((size_t)B_PAGE_SIZE - 1);
			fArea = create_area("preview screen observer", (void**)&fBits, B_ANY_ADDRESS, size, B_NO_LOCK,
				B_READ_AREA | B_WRITE_AREA | B_CLONEABLE_AREA);
			if (fArea < 0)
				return NULL;
			fWidth = width;
			fHeight = height;
			BPrivate::AppServerLink link;
			link.StartMessage('RSos');
			int32 code = B_ERROR;
			if (link.FlushWithReply(code) != B_OK || code != B_OK) {
				fFailed = true;
				delete_area(fArea);
				fArea = -1;
				return NULL;
			}
		}
		bool good = false;
		{
			BPrivate::AppServerLink link;
			link.StartMessage('RSor');
			link.Attach<area_id>(fArea);
			link.Attach<int32>(fWidth * 4);
			int32 code = B_ERROR;
			if (link.FlushWithReply(code) == B_OK && code == B_OK) {
				int32 screenWidth = 0;
				link.Read<int32>(&screenWidth);
				good = screenWidth == fWidth;
			}
		}
		if (!good) {
			Stop();
			return NULL;
		}
		return fBits;
	}

	void Stop()
	{
		if (fArea < 0)
			return;
		{
			BPrivate::AppServerLink link;
			link.StartMessage('RSoe');
			int32 code;
			link.FlushWithReply(code);
		}
		delete_area(fArea);
		fArea = -1;
	}

private:
	area_id	fArea = -1;
	uint8*	fBits = NULL;
	int32	fWidth = 0, fHeight = 0;
	bool	fFailed = false;
};
#endif


class Preview {
public:
	// set by the window
	std::atomic<int32>	source { kSourceDesktop };
	std::atomic<bool>	enabled { true };
	std::atomic<bool>	recording { false };
	std::atomic<bool>	cursor { true };	// the mouse pointer is part of the picture
	std::atomic<bool>	visible { true };
	std::atomic<int32>	width { 640 };		// the room there is for the picture
	std::atomic<int32>	height { 360 };
	std::atomic<bool>	pending { false };	// a picture is on its way to the window

	void Start(const BMessenger& target)
	{
		fTarget = target;
		fThread = spawn_thread(_Entry, "preview", B_LOW_PRIORITY, this);
		if (fThread >= 0)
			resume_thread(fThread);
	}

	void Stop()
	{
		fQuit = true;
		if (fThread >= 0) {
			status_t result;
			wait_for_thread(fThread, &result);
			fThread = -1;
		}
	}

private:
	static int32 _Entry(void* data)
	{
		((Preview*)data)->_Run();
		return 0;
	}

	// Waits, but not past a quit or a change of source.
	void _Wait(bigtime_t time, int32 shown)
	{
		const bigtime_t until = system_time() + time;
		while (!fQuit && system_time() < until && source.load() == shown)
			snooze(50000);
	}

	// A copy of 32-bit pixels, made smaller to fit the room there is (never larger), four samples to a pixel.
	BBitmap* _Shrink(const uint8* bits, int32 bytesPerRow, int32 sourceWidth, int32 sourceHeight)
	{
		const double scale = std::min(1.0, std::min((double)width.load() / sourceWidth,
			(double)height.load() / sourceHeight));
		const int32 w = std::max((int32)1, (int32)(sourceWidth * scale));
		const int32 h = std::max((int32)1, (int32)(sourceHeight * scale));
		BBitmap* bitmap = new BBitmap(BRect(0, 0, w - 1, h - 1), B_RGB32);
		if (bitmap->InitCheck() != B_OK) {
			delete bitmap;
			return NULL;
		}
		const int64 stepX = ((int64)sourceWidth << 16) / w, stepY = ((int64)sourceHeight << 16) / h;
		for (int32 y = 0; y < h; y++) {
			uint32* to = (uint32*)((uint8*)bitmap->Bits() + (size_t)y * bitmap->BytesPerRow());
			const uint8* first = bits + (size_t)((y * stepY + stepY / 4) >> 16) * bytesPerRow;
			const uint8* second = bits + (size_t)((y * stepY + stepY * 3 / 4) >> 16) * bytesPerRow;
			for (int32 x = 0; x < w; x++) {
				const int32 a = (int32)((x * stepX + stepX / 4) >> 16), b = (int32)((x * stepX + stepX * 3 / 4) >> 16);
				// the average of four pixels, two at a time and byte by byte
				const uint32 p = ((const uint32*)first)[a], q = ((const uint32*)first)[b];
				const uint32 r = ((const uint32*)second)[a], s = ((const uint32*)second)[b];
				const uint32 top = (p & q) + (((p ^ q) >> 1) & 0x7f7f7f7f);
				const uint32 bottom = (r & s) + (((r ^ s) >> 1) & 0x7f7f7f7f);
				to[x] = ((top & bottom) + (((top ^ bottom) >> 1) & 0x7f7f7f7f)) | 0xff000000;
			}
		}
		return bitmap;
	}

	// The mouse pointer in a picture that shows "area" of the screen, where it is part of what a recording shows.
	BBitmap* _AddCursor(BBitmap* bitmap, BRect area)
	{
		if (bitmap != NULL && cursor) {
			const int32 w = bitmap->Bounds().IntegerWidth() + 1;
			CursorOverlay overlay;
			overlay.Draw((uint8*)bitmap->Bits(), bitmap->BytesPerRow(), w, bitmap->Bounds().IntegerHeight() + 1,
				area.left, area.top, (float)w / (area.IntegerWidth() + 1));
		}
		return bitmap;
	}

	// Reads a part of the screen into "pixels" (a picture of the whole screen), a few rows at a time. Without a compositor the
	// screen is read from the video card's memory, which can be very slow (400 ms for 1920x1080 on one), and app_server holds
	// the mouse pointer still for as long as one read lasts: so each read is short, with a pause as long after it. The pointer
	// is taken out where the driver has it in the screen's memory (it moves while the parts are read). False when the picture
	// is not wanted any more, with "error" left B_OK, or could not be read.
	bool _ReadInParts(BScreen& screen, std::vector<uint8>& pixels, int32 screenWidth, int32 screenHeight, BRect part,
		int32 shown, PointerEraser& eraser, status_t& error)
	{
		const int32 kRows = 8;
		const int32 left = (int32)part.left, top = (int32)part.top;
		const int32 right = (int32)part.right + 1, bottom = (int32)part.bottom + 1;
		const int32 bytesPerRow = screenWidth * 4;
		pixels.resize((size_t)bytesPerRow * screenHeight);
		BBitmap rows(BRect(0, 0, right - left - 1, kRows - 1), B_RGB32);
		error = rows.InitCheck();
		for (int32 y = top; error == B_OK && y < bottom; y += kRows) {
			if (fQuit || source.load() != shown || !enabled || !visible || recording)
				return false;
			const int32 end = std::min(y + kRows, bottom);
			bigtime_t took = 0;
			eraser.Around(pixels.data(), bytesPerRow, screenWidth, screenHeight, left, y, right, end, [&]() {
				BRect area(left, y, right - 1, end - 1);
				const bigtime_t began = system_time();
				error = screen.ReadBitmap(&rows, false, &area);
				took = system_time() - began;
				for (int32 row = y; error == B_OK && row < end; row++) {
					memcpy(pixels.data() + (size_t)row * bytesPerRow + (size_t)left * 4,
						(const uint8*)rows.Bits() + (size_t)(row - y) * rows.BytesPerRow(), (size_t)(right - left) * 4);
				}
			});
			snooze(std::min((bigtime_t)8000, took));
		}
		return error == B_OK;
	}

	void _Send(BBitmap* bitmap, const char* note)
	{
		BMessage message(kMsgPreview);
		message.AddPointer("bitmap", bitmap);
		message.AddString("note", note);
		message.AddInt32("source", source.load());
		pending = true;
		if (fTarget.SendMessage(&message, (BHandler*)NULL, 200000) != B_OK) {
			pending = false;
			delete bitmap;
		}
	}

	void _Run()
	{
		WindowPicture window;
		ScreenFollower follower;
		PictureOrigin origin;
		PointerEraser eraser;
		std::vector<uint8> pixels;		// the screen as read without a compositor
		while (!fQuit) {
			const int32 shown = source.load();
			if (!enabled || !visible || shown == kSourceAudioOnly || pending) {
				if (!enabled || !visible || shown == kSourceAudioOnly) {
					follower.Stop();
					eraser.Stop();
				}
				_Wait(100000, shown);
				continue;
			}
			BScreen screen;
			const BRect frame = screen.Frame();
			const int32 screenWidth = frame.IntegerWidth() + 1, screenHeight = frame.IntegerHeight() + 1;
			const bool composited = IsCompositedDesktop();
			bigtime_t rest = recording ? 200000 : 100000;
			BRect part = frame;
			client_window_info windowInfo = {};
			bool haveInfo = false;

			if (shown >= 0) {
				follower.Stop();
				client_window_info* info = get_window_info(shown);
				if (info == NULL) {
					_Send(NULL, "The window has been closed.");
					_Wait(500000, shown);
					continue;
				}
				const bool hidden = info->is_mini || info->show_hide_level > 0
					|| (info->workspaces & (1u << current_workspace())) == 0;
				part = WindowOuterRect(*info) & frame;
				windowInfo = *info;
				haveInfo = true;
				free(info);
				if (hidden) {
					const char* note = "The window is minimized or on another workspace. A recording keeps its last picture.";
					// app_server keeps a small picture of such a window
					if (window.Available() && window.Read(shown, width.load(), height.load()) == B_OK)
						_Send(_Shrink(window.Bits(), window.BytesPerRow(), window.Width(), window.Height()), note);
					else
						_Send(NULL, note);
					_Wait(1000000, shown);
					continue;
				}
				// (with the pointer the picture is read in its own size, which placing the pointer in it needs)
				const bool pointer = cursor;
				if (window.Available() && window.Read(shown, pointer ? screenWidth + 128 : width.load(),
						pointer ? screenHeight + 128 : height.load()) == B_OK) {
					BBitmap* picture = _Shrink(window.Bits(), window.BytesPerRow(), window.Width(), window.Height());
					if (pointer && haveInfo) {
						const BPoint at = origin.Get(windowInfo, window.Bits(), window.BytesPerRow(), window.Width(),
							window.Height());
						_AddCursor(picture, BRect(at.x, at.y, at.x + window.Width() - 1, at.y + window.Height() - 1));
					}
					_Send(picture, "");
					_Wait(rest, shown);
					continue;
				}
				if (!part.IsValid()) {
					_Send(NULL, "The window is off the screen.");
					_Wait(500000, shown);
					continue;
				}
			} else if (composited) {
				const uint8* bits = follower.Read(screenWidth, screenHeight);
				if (bits != NULL) {
					_Send(_AddCursor(_Shrink(bits, screenWidth * 4, screenWidth, screenHeight), frame), "");
					_Wait(rest, shown);
					continue;
				}
			}

			// Reading the screen the ordinary way is slow on some drivers, and a recording needs the time.
			if (recording) {
				_Send(NULL, "The preview rests while recording.");
				_Wait(1000000, shown);
				continue;
			}
			const char* note = shown >= 0 ? "Seen from the screen: what covers the window is recorded too." : "";
			if (!composited) {
				status_t error;
				if (_ReadInParts(screen, pixels, screenWidth, screenHeight, part, shown, eraser, error)) {
					const uint8* first = pixels.data() + (size_t)part.top * screenWidth * 4 + (size_t)part.left * 4;
					_Send(_AddCursor(_Shrink(first, screenWidth * 4, part.IntegerWidth() + 1, part.IntegerHeight() + 1), part),
						note);
					_Wait(500000, shown);
				} else if (error != B_OK) {
					_Send(NULL, "No preview of this screen.");
					_Wait(1000000, shown);
				}
				continue;
			}
			BBitmap* whole = NULL;
			if (screen.GetBitmap(&whole, false, &part) == B_OK && whole != NULL
				&& (whole->ColorSpace() == B_RGB32 || whole->ColorSpace() == B_RGBA32)) {
				const int32 w = std::min(whole->Bounds().IntegerWidth() + 1, part.IntegerWidth() + 1);
				const int32 h = std::min(whole->Bounds().IntegerHeight() + 1, part.IntegerHeight() + 1);
				// (on some video drivers the screen's picture has the pointer in it)
				if (cursor)
					eraser.Stop();
				else
					eraser.Erase((uint8*)whole->Bits(), whole->BytesPerRow(), w, h, part.LeftTop());
				_Send(_AddCursor(_Shrink((const uint8*)whole->Bits(), whole->BytesPerRow(), w, h),
						BRect(part.left, part.top, part.left + w - 1, part.top + h - 1)),
					note);
			} else
				_Send(NULL, "No preview of this screen.");
			delete whole;
			_Wait(1000000, shown);
		}
	}

	BMessenger			fTarget;
	thread_id			fThread = -1;
	std::atomic<bool>	fQuit { false };
};


#endif	// HRECORD_PREVIEW_H
