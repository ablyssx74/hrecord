// On a 32-bit Haiku a program of the newer compiler (the mixer and the engine) is built with gcc 13, and when the application
// object is made, the Interface Kit tries the system's control look. With SnakeTracker's look chosen that is a gcc 2 add-on,
// which cannot be loaded into it: the loader writes `resolve symbol "__tiQ28BPrivate16HaikuControlLook" returned: ...` on stderr
// and Haiku's own look is used, as it should be. This keeps that one line from the terminal and the mixer's log while the
// application object is made; stderr is as it was after Restore().
#ifndef HRECORD_QUIET_STDERR_H
#define HRECORD_QUIET_STDERR_H

#include <fcntl.h>
#include <unistd.h>

class QuietStderr {
public:
	QuietStderr() : fSaved(-1)
	{
#if defined(__i386__)
		const int null = open("/dev/null", O_WRONLY);
		if (null >= 0) {
			fSaved = dup(2);
			if (fSaved >= 0)
				dup2(null, 2);
			close(null);
		}
#endif
	}

	~QuietStderr() { Restore(); }

	void Restore()
	{
		if (fSaved >= 0) {
			dup2(fSaved, 2);
			close(fSaved);
			fSaved = -1;
		}
	}

private:
	int fSaved;
};

#endif	// HRECORD_QUIET_STDERR_H
