/*
    Copyright 2010 Carsten Juttner <carjay@gmx.net>
    Copyright 2012,2013 Stefan Seyfried <seife@tuxboxcvs.slipkontur.de>

    This program is free software; you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation; either version 2 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program. If not, see <http://www.gnu.org/licenses/>.
*/

#ifndef __GLFB_H__
#define __GLFB_H__

#include <OpenThreads/Thread>
#include <stdint.h>
#include <vector>
#include <linux/fb.h> /* for screeninfo etc. */

#include "init.h" /* hal_term_key and HAL_MOD_* */

class GLFramebuffer : public OpenThreads::Thread
{
	public:
		GLFramebuffer(int x, int y);
		~GLFramebuffer();
		std::vector<unsigned char> *getOSDBuffer() { return &osd_buf; } /* pointer to OSD bounce buffer */
		/* the OSD buffer has changed; rect is { x0, y0, x1, y1 } of the part
		 * that has, in OSD pixels, NULL when that is not known */
		void blit(const int *rect = NULL);
		/* the part rect of a picture as large as the OSD goes into the buffer
		 * and is blitted; unlike a write to the buffer it is never on the
		 * screen by halves */
		void blitFrom(const uint32_t *pixels, const int *rect);
		fb_var_screeninfo getScreenInfo() { return si; }
		/* another size for the OSD, up to 1920x1080; the buffer stays where it is */
		bool setOSDResolution(int x, int y);
		/* the area of the window or screen the OSD is shown in, in pixels (0x0
		 * before the first picture), and a count that goes up when it changes */
		void getOutputSize(int &w, int &h, unsigned &generation);
		/* while fd is not -1, the keyboard writes hal_term_key to it
		 * instead of sending remote control keys */
		void setTerminalFd(int fd);
		/* gives the display and the input devices away to another program
		 * and takes them back; the OSD buffer stays where it is, but empty */
		void suspend();
		void resume();
		/* shows the pictures of another program in place of the OSD until
		 * the same with -1. It sends them over the socket fd, which is the
		 * framebuffer's from then on; glfb.cpp has what it sends. false
		 * where the display cannot take such pictures */
		bool setSource(int fd);
		/* how dark the video is behind the OSD, 0 to 100, for the menus to
		 * stand out; it shows with the next blit() */
		void setDim(int percent);
		/* how much there is of an OSD that hides all behind it, 0 to 100,
		 * for it to fade away without being drawn anew; it shows with the
		 * next blit(), whose rect may be empty */
		void setFade(int percent);

	private:
		fb_var_screeninfo si;
		std::vector<unsigned char> osd_buf; /* silly bounce buffer */
		void run(); /* for OpenThreads::Thread */
		void setup();
		void blit_osd();
		void *pdata; /* not yet used */
};

#endif // __GLFB_H__
