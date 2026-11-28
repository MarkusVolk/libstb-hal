/*
    Copyright (C) 2026 TangoCash, Thilo Graf

    License: GPLv2, see cec_source.h
*/

#include "cec_source.h"

#define PHYS_ADDR_INVALID 0xffff

typedef std::lock_guard<std::mutex> guard;

bool cec_source::setStandby(bool on, bool tv_follows)
{
	guard g(lock);
	standby = on;
	if (!on || !tv_follows || other)
		return false;
	tv_slept = true;
	return true;
}

bool cec_source::asleep()
{
	guard g(lock);
	return standby;
}

void cec_source::announced()
{
	guard g(lock);
	shown = true;
	other = false;
	tv_slept = false;
}

/* Any device may ask to learn the source, and a television that stayed on
   asks as well: the box wakes only when the television asks after it went to
   standby, as it does when it comes on, and showed the box last. The answer
   makes the television switch to the box, so only the source shown gives it. */
VIDEO_HDMI_CEC_EVENT cec_source::requested(bool by_tv, bool &answer)
{
	guard g(lock);
	const bool wake = standby && by_tv && tv_slept && shown;
	if (by_tv)
		tv_slept = false;
	answer = !standby && shown;
	return wake ? VIDEO_HDMI_CEC_EVENT_WAKEUP : VIDEO_HDMI_CEC_EVENT_NONE;
}

/* Whether the device at a lies on the way from the television to the one at
   b: b's address goes on where a's ends. The television, 0.0.0.0, does not
   count, a route to it is its own source. */
static bool on_path_to(unsigned int a, unsigned int b)
{
	unsigned int mask = 0xf000;
	if (a == 0 || a == b)
		return false;
	while (a & ~mask & 0xffff)
		mask = mask >> 4 | 0xf000;
	return (b & mask) == a;
}

VIDEO_HDMI_CEC_EVENT cec_source::switched(unsigned int path, unsigned int own, bool route, bool &answer)
{
	answer = false;
	/* without an address on the bus nothing is about the box */
	if (own == PHYS_ADDR_INVALID || (route && on_path_to(path, own)))
		return VIDEO_HDMI_CEC_EVENT_NONE;

	guard g(lock);
	const bool was_shown = shown;
	shown = answer = path == own;
	other = !shown;
	tv_slept = false; /* switching inputs, the television is on */
	if (shown && standby)
		return VIDEO_HDMI_CEC_EVENT_WAKEUP;
	if (other && was_shown && !standby)
		return VIDEO_HDMI_CEC_EVENT_SLEEP;
	return VIDEO_HDMI_CEC_EVENT_NONE;
}

VIDEO_HDMI_CEC_EVENT cec_source::tvStandby()
{
	guard g(lock);
	tv_slept = true;
	return standby ? VIDEO_HDMI_CEC_EVENT_NONE : VIDEO_HDMI_CEC_EVENT_SLEEP;
}

bool cec_source::current(int event)
{
	guard g(lock);
	switch (event)
	{
		case VIDEO_HDMI_CEC_EVENT_WAKEUP:
			return shown && !tv_slept;
		case VIDEO_HDMI_CEC_EVENT_SLEEP:
			return other || tv_slept;
		default:
			return true; /* the power key */
	}
}
