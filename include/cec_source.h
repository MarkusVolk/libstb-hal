#ifndef __CEC_SOURCE_H__
#define __CEC_SOURCE_H__

/*
    What the box knows over HDMI CEC about the television and the source it
    shows, and what follows from it when the television switches its input,
    comes on or goes to standby.

    Copyright (C) 2026 TangoCash, Thilo Graf

    License: GPLv2

    This program is free software; you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation;

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program; if not, write to the Free Software
    Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA.
*/

#include <mutex>

/* What the television asks of the box, handed to the callback set with
   cVideo::SetCECEventCallback. It runs on the CEC thread; the receiver decides
   by its own settings whether to act, and before it acts asks
   cVideo::IsCECEventCurrent whether the request still holds. */
typedef enum
{
	VIDEO_HDMI_CEC_EVENT_NONE = 0,
	VIDEO_HDMI_CEC_EVENT_WAKEUP = 1,	/* the television switched to the box or came on showing it */
	VIDEO_HDMI_CEC_EVENT_SLEEP = 2,		/* the television switched away or went to standby */
	VIDEO_HDMI_CEC_EVENT_POWER = 3		/* power key on the television's remote */
} VIDEO_HDMI_CEC_EVENT;

/* Asked and told by the CEC thread and by the thread that changes standby.
   Physical addresses are the 16 bit of the bus, four levels of one digit. */
class cec_source
{
	public:
		/* the box goes to standby or leaves it; true if the television is to
		   go to standby with it: tv_follows is set and it shows no other source */
		bool setStandby(bool on, bool tv_follows);
		bool asleep();
		/* the box announced itself as the active source */
		void announced();
		/* the active source is asked for; answer is set if the box is to name itself */
		VIDEO_HDMI_CEC_EVENT requested(bool by_tv, bool &answer);
		/* path is shown now. route: a stream path or routing change, which a
		   device on the way to the box, a receiver, passes on to its own input */
		VIDEO_HDMI_CEC_EVENT switched(unsigned int path, unsigned int own, bool route, bool &answer);
		/* the television goes to standby */
		VIDEO_HDMI_CEC_EVENT tvStandby();
		/* whether a request still holds when the receiver gets to it */
		bool current(int event);
	private:
		std::mutex lock;
		bool standby = false;
		bool shown = false;	/* the box is the source shown, as far as it knows */
		bool other = false;	/* another device is known to be */
		bool tv_slept = false;	/* the television went to standby and was not seen on since */
};

#endif // __CEC_SOURCE_H__
