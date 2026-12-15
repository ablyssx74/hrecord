/*
 * Vitruvian has no BSpinner. This is the little of it that hrecord_mixer uses: a text box that holds a whole number between a
 * minimum and a maximum. (The box is read when Value() is asked: a number out of range is brought into it.)
 */
#ifndef HRECORD_VITRUVIAN_SPINNER_H
#define HRECORD_VITRUVIAN_SPINNER_H

#include <TextControl.h>

#include <stdio.h>
#include <stdlib.h>

class BSpinner : public BTextControl {
public:
	BSpinner(const char* name, const char* label, BMessage* message)
		:
		BTextControl(name, label, "0", message),
		fMin(0),
		fMax(100)
	{
		for (int c = 0; c < 256; c++)
			TextView()->DisallowChar(c);
		for (int c = '0'; c <= '9'; c++)
			TextView()->AllowChar(c);
		TextView()->SetMaxBytes(9);
	}

	void SetRange(int32 minimum, int32 maximum)
	{
		fMin = minimum;
		fMax = maximum;
	}

	void SetValue(int32 value)
	{
		if (value < fMin)
			value = fMin;
		if (value > fMax)
			value = fMax;
		char text[16];
		snprintf(text, sizeof(text), "%d", (int)value);
		SetText(text);
	}

	int32 Value() const
	{
		int32 value = atoi(Text());
		if (value < fMin)
			value = fMin;
		if (value > fMax)
			value = fMax;
		return value;
	}

private:
	int32 fMin, fMax;
};

#endif
