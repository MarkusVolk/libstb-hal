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

    openGL based framebuffer implementation
    based on Carjay's neutrino-hd-dvbapi work, see
        http://gitorious.org/neutrino-hd/neutrino-hd-dvbapi

    TODO: AV-Sync code is "experimental" at best
*/

#include "config.h"
#include <vector>

#include <sys/types.h>
#include <signal.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <errno.h>
#include <inttypes.h>

#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <linux/input.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <climits>
#include <algorithm>
#include <chrono>
#include <mpv/render_gl.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>
extern "C" {
#include <libavutil/hwcontext_drm.h>
}
#include "glfb_priv.h"
#include "platform.h"
#include "video_lib.h"
#include "audio_lib.h"
#include "hardware_caps.h"
#include "pip.h"

#include "hal_debug.h"

#define hal_debug_c(args...) _hal_debug(HAL_DEBUG_INIT, NULL, args)
#define hal_info_c(args...) _hal_info(HAL_DEBUG_INIT, NULL, args)
#define hal_debug(args...) _hal_debug(HAL_DEBUG_INIT, this, args)
#define hal_info(args...) _hal_info(HAL_DEBUG_INIT, this, args)

/* mpv 0.35 renamed the interop that puts DRM PRIME frames on a plane */
#if MPV_CLIENT_API_VERSION >= MPV_MAKE_VERSION(2, 0)
#define DRMPRIME_OVERLAY_INTEROP "drmprime-overlay"
#else
#define DRMPRIME_OVERLAY_INTEROP "drmprime-drm"
#endif

static uint64_t planeProp(int fd, uint32_t plane, const char *name, bool *found)
{
	uint64_t value = 0;
	drmModeObjectProperties *p = drmModeObjectGetProperties(fd, plane, DRM_MODE_OBJECT_PLANE);
	for (uint32_t i = 0; p && i < p->count_props; i++)
	{
		drmModePropertyRes *r = drmModeGetProperty(fd, p->props[i]);
		if (r && !strcmp(r->name, name))
		{
			value = p->prop_values[i];
			if (found)
				*found = true;
		}
		drmModeFreeProperty(r);
	}
	drmModeFreeObjectProperties(p);
	return value;
}

/* A plane that scans out NV12 below the primary one. With that, the window
 * stays on the primary plane; hardware without it has the primary plane at
 * the bottom, and the window goes on an overlay plane above it. The lowest
 * such plane takes the video, the next one up the picture in picture. */
static uint32_t videoPlaneBelowPrimary(int fd, uint32_t *pip)
{
	std::vector<std::pair<uint64_t, uint32_t> > video;
	uint64_t primary_z = 0;
	bool have_primary = false;
	drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);
	drmModePlaneRes *res = drmModeGetPlaneResources(fd);
	for (uint32_t i = 0; res && i < res->count_planes; i++)
	{
		drmModePlane *p = drmModeGetPlane(fd, res->planes[i]);
		if (!p)
			continue;
		bool has_z = false;
		uint64_t type = planeProp(fd, p->plane_id, "type", NULL);
		uint64_t z = planeProp(fd, p->plane_id, "zpos", &has_z);
		if (has_z && type == DRM_PLANE_TYPE_PRIMARY)
		{
			primary_z = z;
			have_primary = true;
		}
		else if (has_z && type == DRM_PLANE_TYPE_OVERLAY)
		{
			for (uint32_t f = 0; f < p->count_formats; f++)
				if (p->formats[f] == DRM_FORMAT_NV12)
				{
					video.push_back(std::make_pair(z, p->plane_id));
					break;
				}
		}
		drmModeFreePlane(p);
	}
	drmModeFreePlaneResources(res);
	std::sort(video.begin(), video.end());
	while (!video.empty() && (!have_primary || video.back().first >= primary_z))
		video.pop_back();
	if (pip)
		*pip = video.size() > 1 ? video[1].second : 0;
	return video.empty() ? 0 : video[0].second;
}

/* before SDL has opened the display */
static uint32_t videoPlaneBelowPrimary(uint32_t *pip)
{
	uint32_t plane = 0;
	for (int i = 0; i < 4 && !plane; i++)
	{
		char dev[32];
		snprintf(dev, sizeof(dev), "/dev/dri/card%d", i);
		int fd = open(dev, O_RDWR | O_CLOEXEC);
		if (fd < 0)
			continue;
		plane = videoPlaneBelowPrimary(fd, pip);
		close(fd);
	}
	return plane;
}

/* a stateless decoder hands its frames to mpv's v4l2request hwdec, which has
 * an overlay interop of its own */
static bool haveStatelessDecoder()
{
	bool found = false;
	for (int i = 0; i < 8 && !found; i++)
	{
		char dev[32];
		snprintf(dev, sizeof(dev), "/dev/video%d", i);
		int fd = open(dev, O_RDWR | O_CLOEXEC | O_NONBLOCK);
		if (fd < 0)
			continue;
		struct v4l2_fmtdesc d;
		memset(&d, 0, sizeof(d));
		d.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
		while (!found && ioctl(fd, VIDIOC_ENUM_FMT, &d) == 0)
		{
			found = d.pixelformat == V4L2_PIX_FMT_H264_SLICE;
			d.index++;
		}
		close(fd);
	}
	return found;
}


extern cVideo *videoDecoder;
extern cAudio *audioDecoder;
extern int sleep_us;
extern bool HAL_live_mpv;

/* the private class that does stuff only needed inside libstb-hal.
 * is used e.g. by cVideo... */
GLFbPC *glfb_priv = NULL;

GLFramebuffer::GLFramebuffer(int x, int y)
{
	Init();
	glfb_priv = new GLFbPC(x, y, osd_buf);
	si = glfb_priv->getScreenInfo();
	start();
	std::unique_lock<std::mutex> lk(glfb_priv->mStateMutex);
	glfb_priv->mStateCond.wait(lk, [] { return glfb_priv->mInitDone.load(); });
}

GLFramebuffer::~GLFramebuffer()
{
	{
		std::lock_guard<std::mutex> lk(glfb_priv->mStateMutex);
		glfb_priv->mShutDown = true;
	}
	glfb_priv->mStateCond.notify_all();
	glfb_priv->wake();
	join();
	delete glfb_priv;
	glfb_priv = NULL;
}

void GLFramebuffer::blit(const int *rect)
{
	glfb_priv->blit(rect);
}

void GLFramebuffer::blitFrom(const uint32_t *pixels, const int *rect)
{
	const int w = si.xres;
	const int x0 = std::max(rect[0], 0), y0 = std::max(rect[1], 0);
	const int x1 = std::min(rect[2], w), y1 = std::min(rect[3], (int)si.yres);
	if (x1 > x0)
	{
		std::lock_guard<std::mutex> lock(glfb_priv->mUploadLock);
		uint32_t *to = (uint32_t *)osd_buf.data();
		for (int y = y0; y < y1; y++)
			memcpy(to + (size_t)y * w + x0, pixels + (size_t)y * w + x0, (x1 - x0) * sizeof(*to));
	}
	blit(rect);
}

bool GLFramebuffer::setSource(int fd)
{
	return glfb_priv->setSource(fd);
}

void GLFramebuffer::setDim(int percent)
{
	glfb_priv->mDimWant = std::max(0, std::min(100, percent));
}

void GLFramebuffer::setFade(int percent)
{
	glfb_priv->mFadeWant = std::max(0, std::min(100, percent));
}

void GLFramebuffer::setTerminalFd(int fd)
{
	glfb_priv->mTermFd = fd;
}

void GLFramebuffer::getOutputSize(int &w, int &h, unsigned &generation)
{
	generation = glfb_priv->mViewGen;
	w = glfb_priv->mViewW;
	h = glfb_priv->mViewH;
}

bool GLFramebuffer::setOSDResolution(int x, int y)
{
	if (!glfb_priv->setOSDResolution(x, y))
		return false;
	si = glfb_priv->getScreenInfo();
	return true;
}

/* the OSD buffer was made for the largest size, so it stays where it is and
 * whoever draws into it keeps its pointer */
bool GLFbPC::setOSDResolution(int x, int y)
{
	if (x <= 0 || y <= 0 || (size_t)x * y * 4 * 2 > osd_buf->size())
		return false;

	mReInitLock.lock();
	mState.width = x;
	mState.height = y;
	si.xres = si.xres_virtual = x;
	si.yres = si.yres_virtual = y;
	mOsdResize = true;
	mReInit = true;
	mReInitLock.unlock();
	hal_info("GLFB::%s: %dx%d\n", __func__, x, y);
	wake();
	return true;
}

void GLFbPC::setHidden(bool hidden)
{
	mHideReq = hidden;
	wake();
}

void GLFbPC::setDisplayMode(int w, int h, float rate)
{
	mReInitLock.lock();
	if (w == mWantW && h == mWantH && rate == mWantRate)
	{
		mReInitLock.unlock();
		return;
	}
	mWantW = w;
	mWantH = h;
	mWantRate = rate;
	mModeChange = true;
	mReInitLock.unlock();
	wake();
}

/* only on the GL thread; false when the window has this mode already */
bool GLFbPC::applyDisplayMode(int w, int h, float rate, const char *who)
{
	SDL_DisplayID display = SDL_GetDisplayForWindow(mWindow);
	SDL_DisplayMode mode;
	if (!SDL_GetClosestFullscreenDisplayMode(display, w, h, rate, false, &mode))
	{
		/* the screen has no mode that large: without a mode of its own the
		 * window's size would pick one, the OSD's, and SDL still reports
		 * the desktop's; so the window takes the desktop's mode */
		const SDL_DisplayMode *desktop = SDL_GetDesktopDisplayMode(display);
		hal_info("GLFB: no display mode for %dx%d at %.2f Hz (%s), the desktop's instead\n", w, h, rate, who);
		if (!desktop)
			return true;
		mode = *desktop;
	}
	/* to set it once more would make new surfaces and show an empty one */
	const SDL_DisplayMode *now = SDL_GetWindowFullscreenMode(mWindow);
	if (mShown && now && now->w == mode.w && now->h == mode.h &&
	    now->refresh_rate_numerator == mode.refresh_rate_numerator &&
	    now->refresh_rate_denominator == mode.refresh_rate_denominator)
		return false;
	if (SDL_SetWindowFullscreenMode(mWindow, &mode))
	{
		SDL_SyncWindow(mWindow);
		hal_info("GLFB: %s asked for %dx%d at %.2f Hz, using %dx%d at %.2f Hz\n", who, w, h, rate,
			 mode.w, mode.h, mode.refresh_rate);
	}
	else
		hal_info("GLFB: display mode %dx%d at %.2f Hz (%s) not set: %s\n", mode.w, mode.h, mode.refresh_rate, who, SDL_GetError());
	return true;
}

GLFbPC::GLFbPC(int x, int y, std::vector<unsigned char> &buf): mReInit(true), mShutDown(false), mInitDone(false), mHideReq(false), mHidden(false)
{
	osd_buf = &buf;
	mState.width = x;
	mState.height = y;
	mX = &_mX[0];
	mY = &_mY[0];
	*mX = x;
	*mY = y;
	av_reduce(&mOA.num, &mOA.den, x, y, INT_MAX);
	mVA = mOA; /* initial aspect ratios are from the FB resolution, those */
	_mVA = mVA; /* will be updated by the videoDecoder functions anyway */
	mVAchanged = true;
	mScreenAR = av_make_q(0, 1);
	mPar = 1.0;
	mCrop = DISPLAY_AR_MODE_PANSCAN;
	zoom = 1.0;
	xscale = 1.0;
	const char *tmp = getenv("GLFB_FULLSCREEN");
	mFullscreen = !!(tmp);

	mState.blit = true;
	last_apts = 0;
	mUserEvent = 0;
	mViewX = mViewY = 0;
	mRender = NULL;
	mVideoFbo = mVideoTex = 0;
	mVideoW = mVideoH = 0;
	mVideoValid = false;
	mFramePending = false;
	mPadKey = 0;
	mTermFd = -1;
	mTermSkipText = false;
	mTextScan = SDL_SCANCODE_UNKNOWN;
	mTextRepeat = false;
	mTextToTerm = true;
	mPadNext = 0;
	memset(mOsdBox, 0, sizeof(mOsdBox));
	mTexStale = false;
	mDirect = false;
	mWinW = mWinH = 0;
	mViewW = mViewH = 0;
	mViewGen = 0;
	mPlaneOK = false;
	mOnPlane = false;
	mExternalVideo = false;
	mPlatformInput = false;
	mDrmFd = -1;
	mVideoPlane = 0;
	mDeintProp = 0;
	memset(mDeintValue, 0, sizeof(mDeintValue));
	mPipPlane = 0;
	mPipCrtc = 0;
	memset(mPipProp, 0, sizeof(mPipProp));
	mPipShown.fb = mPipNext.fb = 0;
	mPipShown.frame = mPipNext.frame = NULL;
	mPipSet = mPipOff = mPipServed = false;
	mPipServedNs = 0;
	memset(mPipWin, 0, sizeof(mPipWin));
	mConnCheckNext = 0;
	mEdidMissing = false;
	mDisplayWait = false;
	mRenderFd = -1;
	mSuspendReq = false;
	mSuspended = false;
	mSourceOK = false;
	mSourceFd = -1;
	mSourceTex = 0;
	mGrabPixels = NULL;
	mEglCreateImage = NULL;
	mEglDestroyImage = NULL;
	mGlImageTarget = NULL;
	mWindow = NULL;
	mContext = NULL;
	mPlaneReq = NULL;
	mPlaneFbo = mPlaneTex = 0;
	mSubFbo = mSubTex = 0;
	mSubShown = false;
	mSubSeen = 0;
	mSubFrames = 0;
	mSubW = mSubH = 0;
	mModeW = mModeH = 0;
	mOsdSum = 0;
	mPlaneRedraw = 1;
	mDimWant = 0;
	mDim = 0;
	mMargins[0] = mMargins[1] = mMargins[2] = mMargins[3] = 0;
	mFit[0] = mFit[1] = 0;
	mDar = 0;
	mOsdW = x;
	mOsdH = y;
	mOsdResize = false;
	mOsdFull = true;
	mWantW = mWantH = 0;
	mWantRate = 0;
	mModeChange = false;
	memset(mLastPig, 0, sizeof(mLastPig));
	mLastDirect = false;
	mLastStill = false;
	mIdleDraws = 0;
	memset(mPadAxis, 0, sizeof(mPadAxis));

	/* linux framebuffer compat mode */
	si.bits_per_pixel = 32;
	si.xres = mState.width;
	si.xres_virtual = si.xres;
	si.yres = mState.height;
	si.yres_virtual = si.yres;
	si.blue.length = 8;
	si.blue.offset = 0;
	si.green.length = 8;
	si.green.offset = 8;
	si.red.length = 8;
	si.red.offset = 16;
	si.transp.length = 8;
	si.transp.offset = 24;

	if (unlink("/tmp/neutrino.input") < 0 && errno != ENOENT)
		hal_info("%s: could not remove /tmp/neutrino.input: %m\n", __func__);
	if (mkfifo("/tmp/neutrino.input", 0600) < 0)
		hal_info("%s: could not create /tmp/neutrino.input FIFO: %m\n", __func__);
	input_fd = open("/tmp/neutrino.input", O_RDWR | O_CLOEXEC | O_NONBLOCK);
	if (input_fd < 0)
		hal_info("%s: could not open /tmp/neutrino.input FIFO: %m\n", __func__);
	initKeys();
}

GLFbPC::~GLFbPC()
{
	mShutDown = true;
	setSource(-1);
	if (input_fd >= 0)
		close(input_fd);
	osd_buf->clear();
}

void GLFbPC::initKeys()
{
	mKeyMap[SDLK_UP]    = KEY_UP;
	mKeyMap[SDLK_DOWN]  = KEY_DOWN;
	mKeyMap[SDLK_LEFT]  = KEY_LEFT;
	mKeyMap[SDLK_RIGHT] = KEY_RIGHT;

	mKeyMap[SDLK_F1]  = KEY_RED;
	mKeyMap[SDLK_F2]  = KEY_GREEN;
	mKeyMap[SDLK_F3]  = KEY_YELLOW;
	mKeyMap[SDLK_F4]  = KEY_BLUE;

	mKeyMap[SDLK_F5]  = KEY_RECORD;
	mKeyMap[SDLK_F6]  = KEY_PLAY;
	mKeyMap[SDLK_F7]  = KEY_PAUSE;
	mKeyMap[SDLK_F8]  = KEY_STOP;

	mKeyMap[SDLK_F9]  = KEY_FORWARD;
	mKeyMap[SDLK_F10] = KEY_REWIND;
	mKeyMap[SDLK_F11] = KEY_NEXT;
	mKeyMap[SDLK_F12] = KEY_PREVIOUS;

	mKeyMap[SDLK_PAGEUP]   = KEY_PAGEUP;
	mKeyMap[SDLK_PAGEDOWN] = KEY_PAGEDOWN;

	mKeyMap[SDLK_RETURN]   = KEY_OK;
	mKeyMap[SDLK_KP_ENTER] = KEY_OK;
	mKeyMap[SDLK_ESCAPE]   = KEY_EXIT;

	mKeyMap[SDLK_0] = KEY_0;
	mKeyMap[SDLK_1] = KEY_1;
	mKeyMap[SDLK_2] = KEY_2;
	mKeyMap[SDLK_3] = KEY_3;
	mKeyMap[SDLK_4] = KEY_4;
	mKeyMap[SDLK_5] = KEY_5;
	mKeyMap[SDLK_6] = KEY_6;
	mKeyMap[SDLK_7] = KEY_7;
	mKeyMap[SDLK_8] = KEY_8;
	mKeyMap[SDLK_9] = KEY_9;
	mKeyMap[SDLK_KP_0] = KEY_0;
	mKeyMap[SDLK_KP_1] = KEY_1;
	mKeyMap[SDLK_KP_2] = KEY_2;
	mKeyMap[SDLK_KP_3] = KEY_3;
	mKeyMap[SDLK_KP_4] = KEY_4;
	mKeyMap[SDLK_KP_5] = KEY_5;
	mKeyMap[SDLK_KP_6] = KEY_6;
	mKeyMap[SDLK_KP_7] = KEY_7;
	mKeyMap[SDLK_KP_8] = KEY_8;
	mKeyMap[SDLK_KP_9] = KEY_9;

	mKeyMap[SDLK_PLUS]     = KEY_VOLUMEUP;
	mKeyMap[SDLK_KP_PLUS]  = KEY_VOLUMEUP;
	mKeyMap[SDLK_MINUS]    = KEY_VOLUMEDOWN;
	mKeyMap[SDLK_KP_MINUS] = KEY_VOLUMEDOWN;
	mKeyMap[SDLK_PERIOD]   = KEY_MUTE;
	/* the media keys of keyboards and remote controls that are keyboards */
	mKeyMap[SDLK_VOLUMEUP]   = KEY_VOLUMEUP;
	mKeyMap[SDLK_VOLUMEDOWN] = KEY_VOLUMEDOWN;
	mKeyMap[SDLK_MUTE]       = KEY_MUTE;
	mKeyMap[SDLK_MEDIA_PLAY]           = KEY_PLAY;
	mKeyMap[SDLK_MEDIA_PAUSE]          = KEY_PAUSE;
	mKeyMap[SDLK_MEDIA_PLAY_PAUSE]     = KEY_PLAYPAUSE;
	mKeyMap[SDLK_MEDIA_STOP]           = KEY_STOP;
	mKeyMap[SDLK_MEDIA_RECORD]         = KEY_RECORD;
	mKeyMap[SDLK_MEDIA_FAST_FORWARD]   = KEY_FORWARD;
	mKeyMap[SDLK_MEDIA_REWIND]         = KEY_REWIND;
	mKeyMap[SDLK_MEDIA_NEXT_TRACK]     = KEY_NEXTSONG;
	mKeyMap[SDLK_MEDIA_PREVIOUS_TRACK] = KEY_PREVIOUSSONG;

	/* keys of PC remote controls, by their evdev code */
	mRawKeyMap[KEY_COMPOSE]  = KEY_MENU;
	mRawKeyMap[KEY_CONFIG]   = KEY_MENU;
	mRawKeyMap[KEY_HOMEPAGE] = KEY_HOME;
	mRawKeyMap[KEY_SEARCH]   = KEY_EPG;
	mRawKeyMap[KEY_MAIL]     = KEY_INFO;
	mRawKeyMap[KEY_WWW]      = KEY_WWW;
	mRawKeyMap[KEY_ZOOMIN]   = KEY_ZOOMIN;
	mRawKeyMap[KEY_ZOOMOUT]  = KEY_ZOOMOUT;
	mRawKeyMap[KEY_MENU]     = KEY_MENU;
	mRawKeyMap[KEY_RED]      = KEY_RED;
	mRawKeyMap[KEY_GREEN]    = KEY_GREEN;
	mRawKeyMap[KEY_YELLOW]   = KEY_YELLOW;
	mRawKeyMap[KEY_BLUE]     = KEY_BLUE;
	/* keys of infrared remote controls, under their own code */
	static const int rc_keys[] = {
		KEY_OK, KEY_EXIT, KEY_BACK, KEY_INFO, KEY_EPG, KEY_HELP, KEY_POWER, KEY_SLEEP,
		KEY_AUDIO, KEY_SUBTITLE, KEY_MODE, KEY_SAT, KEY_TV, KEY_RADIO, KEY_VOD,
		KEY_TEXT, KEY_FAVORITES, KEY_TIME, KEY_SCREEN, KEY_PREVIOUS, KEY_NEXT,
		KEY_CHANNELUP, KEY_CHANNELDOWN, KEY_STOP, KEY_PAUSE, KEY_VIDEO
	};
	for (size_t k = 0; k < sizeof(rc_keys) / sizeof(rc_keys[0]); k++)
		mRawKeyMap[rc_keys[k]] = rc_keys[k];
	mKeyMap[SDLK_A] = KEY_AUDIO;
	mKeyMap[SDLK_E] = KEY_EPG;
	//     [SDLK_F]  is reserved to toggle fullscreen;
	mKeyMap[SDLK_G] = KEY_GAMES;
	mKeyMap[SDLK_H] = KEY_HELP;
	mKeyMap[SDLK_I] = KEY_INFO;
	mKeyMap[SDLK_M] = KEY_MENU;
	mKeyMap[SDLK_P] = KEY_POWER;
	mKeyMap[SDLK_R] = KEY_RADIO;
	mKeyMap[SDLK_S] = KEY_SUBTITLE;
	mKeyMap[SDLK_T] = KEY_TV;
	mKeyMap[SDLK_V] = KEY_VIDEO;
	mKeyMap[SDLK_Z] = KEY_SLEEP;

	/* text editing inside input dialogs: raw codes, turned back into
	 * glyphs and edit actions by neutrino (CRCInput::getUnicodeValue()
	 * and the RC_backspace handlers) */
	mKeyMap[SDLK_BACKSPACE] = KEY_BACKSPACE;
	mKeyMap[SDLK_SPACE]     = KEY_SPACE;

	/* shift keys, they arrive as upper case text */
	mKeyMap['F'] = KEY_FAVORITES;
	mKeyMap['M'] = KEY_MODE;
	mKeyMap['S'] = KEY_SAT;
	mKeyMap['T'] = KEY_TEXT;
	mKeyMap['W'] = KEY_WWW;
}

/* the time of day in the fields the kernel headers give input_event; with
 * 64-bit time_t on 32-bit targets there is no time member any more */
static void stampInputEvent(struct input_event &ev)
{
	struct timeval tv;
	gettimeofday(&tv, NULL);
#ifdef input_event_sec
	ev.input_event_sec = tv.tv_sec;
	ev.input_event_usec = tv.tv_usec;
#else
	ev.time = tv;
#endif
}

/* the window, the GL context and what draws into it; called again after the display was given away */
bool GLFbPC::createDisplay()
{
	int x = mState.width;
	int y = mState.height;
	SDL_SetAppMetadata("Neutrino", NULL, "neutrino");
#ifdef SDL_HINT_KMSDRM_DISPLAY_PLANE
	/* on KMS the window goes to an overlay plane, so that the primary one
	 * below it is free for the video; GLFB_VIDEO_PLANE=0 keeps it all in GL.
	 * An SDL without the hint keeps the window on the primary plane, and
	 * the video stays in GL. */
	const char *plane = getenv("GLFB_VIDEO_PLANE");
	mVideoPlane = 0;
	mPipPlane = 0;
	if (!plane || strcmp(plane, "0"))
	{
		mVideoPlane = videoPlaneBelowPrimary(&mPipPlane);
		if (!mVideoPlane)
			SDL_SetHint(SDL_HINT_KMSDRM_DISPLAY_PLANE, "overlay");
	}
#endif
	if (!SDL_Init(SDL_INIT_VIDEO))
	{
		if (!mDisplayWait)
			hal_info("GLFB: SDL_Init failed: %s\n", SDL_GetError());
		return false;
	}
	/* before there is a window, or the pointer is on the display for a moment */
	if (mFullscreen)
		SDL_HideCursor();
	/* where the platform reads the remote itself, SDL's keys and gamepads
	 * stay unused; else gamepads are opened as they show up, see pollEvents() */
	mPlatformInput = platform_input_start([this](int code, int value) { sendKey(code, value); });
	if (!mPlatformInput && !SDL_InitSubSystem(SDL_INIT_GAMEPAD))
		hal_info("GLFB: no gamepad support: %s\n", SDL_GetError());
	SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
	SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
	SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
	SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
	mWindow = platform_create_window(x, y);
	if (mWindow)
		mFullscreen = true;
	else
	{
		SDL_WindowFlags flags = SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE;
		if (mFullscreen)
			flags |= SDL_WINDOW_FULLSCREEN;
		mWindow = SDL_CreateWindow("Neutrino", x, y, flags);
	}
	if (!mWindow)
	{
		if (!mDisplayWait)
			hal_info("GLFB: SDL_CreateWindow failed: %s\n", SDL_GetError());
		return false;
	}
	/* GLFB_MODE=<width>x<height>[@<rate>] picks the mode of the display for
	 * the fullscreen window; without it the display stays as it is. On KMS
	 * that is what the television prefers, 4K at whatever rate the board can
	 * drive, while broadcasts want 50 Hz far more than they want pixels. */
	const char *want = getenv("GLFB_MODE");
	if (want && mFullscreen)
	{
		int w = 0, h = 0;
		float rate = 0;
		if (sscanf(want, "%dx%d@%f", &w, &h, &rate) >= 2)
			applyDisplayMode(w, h, rate, "GLFB_MODE");
		else
			hal_info("GLFB: GLFB_MODE=%s is not <width>x<height>[@<rate>]\n", want);
	}
	/* the mode the video system asked for, after the display was given away and taken back */
	if (mWantW > 0 && mFullscreen)
		mModeChange = true;
	mContext = SDL_GL_CreateContext(mWindow);
	if (!mContext)
	{
		if (!mDisplayWait)
			hal_info("GLFB: SDL_GL_CreateContext failed: %s\n", SDL_GetError());
		return false;
	}
	SDL_GL_MakeCurrent(mWindow, mContext);
	/* swap in step with the display; on KMS an unthrottled swap queues buffers faster than they are flipped */
	if (!SDL_GL_SetSwapInterval(1))
		hal_info("GLFB: SDL_GL_SetSwapInterval: %s\n", SDL_GetError());
	/* the pointer is hidden in fullscreen only; in a window on a desktop
	 * it would vanish while crossing it */
	mFullscreen ? SDL_HideCursor() : SDL_ShowCursor();
	/* printable keys come in as text, translated with the keyboard layout of
	 * the compositor or, on KMS, of the console */
	SDL_StartTextInput(mWindow);
	if (!setupGLObjects())
	{
		if (!mDisplayWait)
			hal_info("GLFB: could not set up the OpenGL ES 2.0 objects\n");
		return false;
	}
	if (!mUserEvent)
		mUserEvent = SDL_RegisterEvents(1);
	offerDisplayModes();
	setupRender();
	mReInit = true;
	mOsdResize = true;
	mState.blit = true;
	return true;
}

/* what a createDisplay() that failed half way made */
void GLFbPC::abandonDisplay()
{
	if (mContext)
		SDL_GL_DestroyContext(mContext);
	mContext = NULL;
	platform_input_stop();
	if (mWindow)
	{
		platform_release_window();
		SDL_DestroyWindow(mWindow);
	}
	mWindow = NULL;
	SDL_QuitSubSystem(SDL_INIT_GAMEPAD | SDL_INIT_VIDEO);
}

/* A box may start, or get the display back from another program, while the
 * television is off or not plugged in, and KMS then has no display for SDL.
 * Neutrino runs on without one, recording and answering the network, and the
 * display is tried every two seconds. Another program that wants it meanwhile
 * is told at once that there is none to give. True once there is a display. */
bool GLFbPC::waitDisplay()
{
	if (!mDisplayWait)
		hal_info("GLFB: no display, running without one\n");
	mDisplayWait = true;
	abandonDisplay();
	{
		std::unique_lock<std::mutex> lk(mStateMutex);
		if (mSuspendReq)
		{
			mSuspended = true;
			mStateCond.notify_all();
			mStateCond.wait(lk, [this] { return !mSuspendReq || mShutDown; });
			mSuspended = false;
			mStateCond.notify_all();
		}
		mStateCond.wait_for(lk, std::chrono::seconds(2), [this] { return mSuspendReq || mShutDown; });
		if (mSuspendReq || mShutDown)
			return false;
	}
	if (!createDisplay())
		return false;
	mDisplayWait = false;
	hal_info("GLFB: a display is there\n");
	/* a video that started meanwhile found no output and plays without
	 * picture; it gets one now */
	cMpvEngine *engine = cMpvEngine::getInstance();
	if (engine)
	{
		/* mpv dropped the video track when it found no output; choosing it
		 * again opens the output anew */
		mpv_command_string(engine->getHandle(), "set vid no");
		mpv_command_string(engine->getHandle(), "set vid auto");
	}
	return true;
}

/* The 2160p modes are offered where the display has them. */
void GLFbPC::offerDisplayModes()
{
	static const struct { int std; float rate; } uhd[] = {
		{ VIDEO_STD_2160P24, 24 }, { VIDEO_STD_2160P25, 25 }, { VIDEO_STD_2160P30, 30 },
		{ VIDEO_STD_2160P50, 50 }, { VIDEO_STD_2160P60, 60 }
	};
	int n = 0;
	SDL_DisplayMode **modes = SDL_GetFullscreenDisplayModes(SDL_GetDisplayForWindow(mWindow), &n);
	for (int i = 0; modes && i < n; i++)
	{
		if (modes[i]->w != 3840 || modes[i]->h != 2160)
			continue;
		for (size_t j = 0; j < sizeof(uhd) / sizeof(uhd[0]); j++)
			if (fabsf(modes[i]->refresh_rate - uhd[j].rate) < 0.5f)
				get_hwcaps()->video_std_mask |= VIDEO_STD_BIT(uhd[j].std);
	}
	SDL_free(modes);
}

/* everything createDisplay() made: with SDL's video gone, so is its hold on the display and the input devices */
void GLFbPC::releaseDisplay()
{
	teardownRender();
	dropSubtitles();
	if (mPlaneFbo)
		glDeleteFramebuffers(1, &mPlaneFbo);
	if (mPlaneTex)
		glDeleteTextures(1, &mPlaneTex);
	mPlaneFbo = mPlaneTex = 0;
	mPlaneOK = false;
	mOnPlane = false;
	mDrmFd = -1;
	releaseGLObjects();
	SDL_GL_DestroyContext(mContext);
	mContext = NULL;
	platform_input_stop();
	platform_release_window();
	SDL_DestroyWindow(mWindow);
	mWindow = NULL;
	mPadKey = 0;
	memset(mPadAxis, 0, sizeof(mPadAxis));
	SDL_QuitSubSystem(SDL_INIT_GAMEPAD | SDL_INIT_VIDEO);
}

/* Clears the buffer by giving its pages back: only what is drawn on takes
 * memory again, and a 720p OSD needs a quarter of the room for the largest. */
static void dropPages(std::vector<unsigned char> &buf)
{
	const uintptr_t page = sysconf(_SC_PAGESIZE);
	const uintptr_t begin = (uintptr_t)buf.data(), end = begin + buf.size();
	const uintptr_t first = (begin + page - 1) & ~(page - 1), last = end & ~(page - 1);
	if (last <= first || madvise((void *)first, last - first, MADV_DONTNEED))
	{
		std::fill(buf.begin(), buf.end(), 0);
		return;
	}
	memset((void *)begin, 0, first - begin);
	memset((void *)last, 0, end - last);
}

void GLFramebuffer::run()
{
	int x = glfb_priv->mState.width;
	int y = glfb_priv->mState.height;
	hal_info("GLFB: GL thread starting x %d y %d\n", x, y);
	bool shown = glfb_priv->createDisplay();
	/* 32bit FB depth, *2 because tuxtxt uses a shadow buffer */
	/* room for the largest OSD, see setOSDResolution() */
	int fbmem = (x > 1920 ? x : 1920) * (y > 1080 ? y : 1080) * 4 * 2;
	osd_buf.resize(fbmem);
	dropPages(osd_buf);
	hal_info("GLFB: OSD buffer set to %d bytes at 0x%p\n", fbmem, osd_buf.data());
	{
		std::lock_guard<std::mutex> lk(glfb_priv->mStateMutex);
		glfb_priv->mInitDone = true; /* signal that setup is finished */
	}
	glfb_priv->mStateCond.notify_all();

	/* the shutdown joins this thread, so its signal must not land here */
	sigset_t set;
	sigemptyset(&set);
	sigaddset(&set, SIGTERM);
	sigaddset(&set, SIGINT);
	pthread_sigmask(SIG_BLOCK, &set, NULL);
	while (!glfb_priv->mShutDown)
	{
		if (!shown)
		{
			shown = glfb_priv->waitDisplay();
			continue;
		}
		if (glfb_priv->mSuspendReq)
		{
			/* another program has the display until resume() */
			glfb_priv->releaseDisplay();
			hal_info("GLFB: display given away\n");
			{
				std::unique_lock<std::mutex> lk(glfb_priv->mStateMutex);
				glfb_priv->mSuspended = true;
				glfb_priv->mStateCond.notify_all();
				glfb_priv->mStateCond.wait(lk, [] { return !glfb_priv->mSuspendReq || glfb_priv->mShutDown; });
			}
			if (glfb_priv->mShutDown)
				break;
			shown = glfb_priv->createDisplay();
			if (shown)
				hal_info("GLFB: display taken back\n");
			{
				std::lock_guard<std::mutex> lk(glfb_priv->mStateMutex);
				glfb_priv->mSuspended = false;
			}
			glfb_priv->mStateCond.notify_all();
			continue;
		}
		glfb_priv->pollEvents();
		glfb_priv->render();
	}
	if (!shown)
		glfb_priv->abandonDisplay();
	else if (!glfb_priv->mSuspended)
	{
		glfb_priv->teardownRender();
		glfb_priv->releaseGLObjects();
		SDL_GL_DestroyContext(glfb_priv->mContext);
		platform_input_stop();
		platform_release_window();
		SDL_DestroyWindow(glfb_priv->mWindow);
	}
	SDL_Quit();
	hal_info("GLFB: GL thread stopping\n");
}

void GLFramebuffer::suspend()
{
	if (glfb_priv->mSuspended)
		return;
	std::unique_lock<std::mutex> lk(glfb_priv->mStateMutex);
	glfb_priv->mSuspendReq = true;
	glfb_priv->wake();
	glfb_priv->mStateCond.wait(lk, [] { return glfb_priv->mSuspended || glfb_priv->mShutDown; });
	if (glfb_priv->mSuspended)
		dropPages(osd_buf);
}

void GLFramebuffer::resume()
{
	if (!glfb_priv->mSuspended)
		return;
	std::unique_lock<std::mutex> lk(glfb_priv->mStateMutex);
	glfb_priv->mSuspendReq = false;
	glfb_priv->mStateCond.notify_all();
	glfb_priv->mStateCond.wait(lk, [] { return !glfb_priv->mSuspended || glfb_priv->mShutDown; });
}

static const char *vertex_shader =
	"attribute vec2 a_pos;\n"
	"attribute vec2 a_tex;\n"
	"uniform vec2 u_scale;\n"
	"uniform float u_xproj;\n"
	"varying vec2 v_tex;\n"
	"void main()\n"
	"{\n"
	"	gl_Position = vec4(a_pos.x * u_scale.x * u_xproj, a_pos.y * u_scale.y, 0.0, 1.0);\n"
	"	v_tex = a_tex;\n"
	"}\n";

/* the OSD and video buffers are BGRA, the texture is uploaded as RGBA: one
 * program swaps the channels, the other leaves them as they are. A mix() of
 * both in one program costs a Mali-450 twice the time per pixel. */
static const char *fragment_shader[2] = {
	"precision mediump float;\n"
	"uniform sampler2D u_tex;\n"
	"varying vec2 v_tex;\n"
	"void main()\n"
	"{\n"
	"	gl_FragColor = texture2D(u_tex, v_tex);\n"
	"}\n",
	"precision mediump float;\n"
	"uniform sampler2D u_tex;\n"
	"varying vec2 v_tex;\n"
	"void main()\n"
	"{\n"
	"	gl_FragColor = texture2D(u_tex, v_tex).bgra;\n"
	"}\n",
};

static GLuint compileShader(GLenum type, const char *source)
{
	GLuint shader = glCreateShader(type);
	glShaderSource(shader, 1, &source, NULL);
	glCompileShader(shader);
	GLint ok = GL_FALSE;
	glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
	if (!ok)
	{
		char log[1024];
		glGetShaderInfoLog(shader, sizeof(log), NULL, log);
		hal_info_c("GLFB::%s: shader compilation failed: %s\n", __func__, log);
		glDeleteShader(shader);
		return 0;
	}
	return shader;
}

bool GLFbPC::setupGLObjects()
{
	/* both programs take the vertices at the same attribute locations */
	mState.a_pos = 0;
	mState.a_tex = 1;
	for (int i = 0; i < 2; i++)
	{
		GLuint vs = compileShader(GL_VERTEX_SHADER, vertex_shader);
		GLuint fs = compileShader(GL_FRAGMENT_SHADER, fragment_shader[i]);
		if (!vs || !fs)
			return false;
		GLuint p = glCreateProgram();
		mState.program[i] = p;
		glAttachShader(p, vs);
		glAttachShader(p, fs);
		glBindAttribLocation(p, mState.a_pos, "a_pos");
		glBindAttribLocation(p, mState.a_tex, "a_tex");
		glLinkProgram(p);
		glDeleteShader(vs);
		glDeleteShader(fs);
		GLint ok = GL_FALSE;
		glGetProgramiv(p, GL_LINK_STATUS, &ok);
		if (!ok)
		{
			char log[1024];
			glGetProgramInfoLog(p, sizeof(log), NULL, log);
			hal_info("GLFB::%s: program link failed: %s\n", __func__, log);
			return false;
		}
		mState.u_scale[i] = glGetUniformLocation(p, "u_scale");
		mState.u_xproj[i] = glGetUniformLocation(p, "u_xproj");
		glUseProgram(p);
		glUniform1i(glGetUniformLocation(p, "u_tex"), 0);
	}
	mState.xproj = 1.0;
	mState.prog = -1;
	useProgram(true);
	glActiveTexture(GL_TEXTURE0);

	/* non power of two textures need clamping and no mipmaps in GLES2 */
	glGenTextures(1, &mState.osdtex);
	glGenTextures(1, &mState.displaytex);
	glBindTexture(GL_TEXTURE_2D, mState.osdtex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, mState.width, mState.height, 0, GL_RGBA, GL_UNSIGNED_BYTE, 0);
	mOsdFull = true;
	const char *ext = (const char *)glGetString(GL_EXTENSIONS);
	mUnpackRow = ext && strstr(ext, "GL_EXT_unpack_subimage");
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

	/* we do not yet know the size of the video, start with 1 black pixel */
	unsigned char buf[4] = { 0, 0, 0, 0 };
	glBindTexture(GL_TEXTURE_2D, mState.displaytex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, buf);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

	/* for setSource(): a context on EGL that takes dmabufs as textures */
	mEglCreateImage = (void *(*)(EGLDisplay, EGLContext, EGLenum, EGLClientBuffer, const EGLint *))SDL_EGL_GetProcAddress("eglCreateImageKHR");
	mEglDestroyImage = (EGLBoolean (*)(EGLDisplay, EGLImageKHR))SDL_EGL_GetProcAddress("eglDestroyImageKHR");
	mGlImageTarget = (void (*)(GLenum, void *))SDL_GL_GetProcAddress("glEGLImageTargetTexture2DOES");
	mSourceOK = SDL_EGL_GetCurrentDisplay() && mEglCreateImage && mEglDestroyImage && mGlImageTarget &&
		    SDL_GL_ExtensionSupported("GL_OES_EGL_image");

	/* for drawing only what has changed: how old the content of the buffer
	 * is that the next frame goes into, and telling EGL what of it is new */
	mEglQuerySurface = (EGLBoolean (*)(EGLDisplay, EGLSurface, EGLint, EGLint *))SDL_EGL_GetProcAddress("eglQuerySurface");
	mEglCurrentSurface = (EGLSurface (*)(EGLint))SDL_EGL_GetProcAddress("eglGetCurrentSurface");
	mEglSetDamageRegion = NULL;
	EGLDisplay dpy = SDL_EGL_GetCurrentDisplay();
	const char *(*query)(EGLDisplay, EGLint) = (const char *(*)(EGLDisplay, EGLint))SDL_EGL_GetProcAddress("eglQueryString");
	const char *eglext = dpy && query ? query(dpy, EGL_EXTENSIONS) : NULL;
	if (mEglQuerySurface && mEglCurrentSurface && eglext &&
	    strstr(eglext, "EGL_EXT_buffer_age") && strstr(eglext, "EGL_KHR_partial_update"))
		mEglSetDamageRegion = (EGLBoolean (*)(EGLDisplay, EGLSurface, EGLint *, EGLint))SDL_EGL_GetProcAddress("eglSetDamageRegionKHR");
	memset(mDrawn, 0, sizeof(mDrawn));

	/* which GPU draws: a program that renders for setSource() should use the same */
	EGLBoolean (*display_attrib)(EGLDisplay, EGLint, intptr_t *) =
		(EGLBoolean (*)(EGLDisplay, EGLint, intptr_t *))SDL_EGL_GetProcAddress("eglQueryDisplayAttribEXT");
	const char *(*device_string)(void *, EGLint) =
		(const char *(*)(void *, EGLint))SDL_EGL_GetProcAddress("eglQueryDeviceStringEXT");
	intptr_t device = 0;
	const char *node = NULL;
	if (dpy && display_attrib && device_string && display_attrib(dpy, 0x322C /* EGL_DEVICE_EXT */, &device) && device)
		node = device_string((void *)device, 0x3377 /* EGL_DRM_RENDER_NODE_FILE_EXT */);
	hw_caps_t *caps = get_hwcaps();
	snprintf(caps->render_node, sizeof(caps->render_node), "%s", node ? node : "");
	hal_info("%s: render node %s\n", __func__, node ? node : "unknown");
	return true;
}


void GLFbPC::releaseGLObjects()
{
	dropSource();
	glDeleteTextures(1, &mState.osdtex);
	glDeleteTextures(1, &mState.displaytex);
	glDeleteProgram(mState.program[0]);
	glDeleteProgram(mState.program[1]);
}


/* A television that is plugged in again may not give its EDID at once; the
 * kernel then keeps the connector without one and the CEC adapter without a
 * physical address until the owner of the display asks for the modes again,
 * which SDL does not do. */
void GLFbPC::checkConnectors()
{
	uint64_t now = SDL_GetTicks();
	if (now < mConnCheckNext)
		return;
	mConnCheckNext = now + 3000;
	const char *driver = SDL_GetCurrentVideoDriver();
	if (!driver || strcmp(driver, "kmsdrm"))
		return;
	int fd = (int)SDL_GetNumberProperty(SDL_GetWindowProperties(mWindow), SDL_PROP_WINDOW_KMSDRM_DRM_FD_NUMBER, -1);
	if (fd < 0)
		return;
	drmModeRes *res = drmModeGetResources(fd);
	bool missing = false;
	for (int i = 0; res && i < res->count_connectors; i++)
	{
		drmModeConnector *c = drmModeGetConnectorCurrent(fd, res->connectors[i]);
		if (!c)
			continue;
		bool edid = false;
		for (int p = 0; c->connection == DRM_MODE_CONNECTED && p < c->count_props && !edid; p++)
		{
			drmModePropertyRes *prop = drmModeGetProperty(fd, c->props[p]);
			edid = prop && !strcmp(prop->name, "EDID") && c->prop_values[p];
			drmModeFreeProperty(prop);
		}
		if (c->connection == DRM_MODE_CONNECTED && !edid)
		{
			/* asking with the modes reads the EDID again */
			drmModeConnector *probed = drmModeGetConnector(fd, c->connector_id);
			drmModeFreeConnector(probed);
			missing = true;
		}
		drmModeFreeConnector(c);
	}
	drmModeFreeResources(res);
	if (missing != mEdidMissing)
		hal_info("GLFB::%s: %s\n", __func__, missing ? "a connected display gives no EDID, asking again" : "the EDID is back");
	mEdidMissing = missing;
}

/* Without a desktop SDL cannot wait: it sleeps for a millisecond and looks at
 * all input devices, a thousand times a second. Wait for wake() here, and look
 * at the devices less often. */
bool GLFbPC::waitEvent(SDL_Event *ev, int timeout)
{
	const char *driver = SDL_GetCurrentVideoDriver();
	if (!driver || strcmp(driver, "kmsdrm"))
		return SDL_WaitEventTimeout(ev, timeout);
	const uint64_t end = SDL_GetTicks() + timeout;
	while (!SDL_PollEvent(ev))
	{
		const uint64_t now = SDL_GetTicks();
		if (now >= end)
			return false;
		std::unique_lock<std::mutex> lk(mWakeMutex);
		mWakeCond.wait_for(lk, std::chrono::milliseconds(std::min<uint64_t>(end - now, 10)), [this] { return mWoken; });
		mWoken = false;
	}
	return true;
}

void GLFbPC::pollEvents()
{
	SDL_Event ev;
	if (mHideReq != mHidden)
	{
		mHidden = mHideReq.load();
		if (mHidden)
			SDL_HideWindow(mWindow);
		else
			SDL_ShowWindow(mWindow);
		mIdleDraws = 0;
		hal_info("GLFB::%s: window %s\n", __func__, mHidden ? "hidden" : "shown");
	}
	/* the software live TV decoder still paces the loop, everything else just waits */
	int timeout = 250;
	if (!HAL_live_mpv && !mVideoValid && videoDecoder)
		timeout = sleep_us > 1000 ? sleep_us / 1000 : 1;
	if (mFramePending)
		timeout = 5;
	/* a PIP frame that is not due yet */
	if (mPipPlane && timeout > 10 && cPip::getInstance()->pending())
		timeout = 10;
	if (mPadKey)
	{
		uint64_t now = SDL_GetTicks();
		int wait = mPadNext > now ? (int)(mPadNext - now) : 0;
		if (wait < timeout)
			timeout = wait;
	}
	bool got = waitEvent(&ev, timeout);
	padRepeat();
	checkConnectors();
	if (!got)
		return;
	do
	{
		switch (ev.type)
		{
			case SDL_EVENT_GAMEPAD_ADDED:
				if (SDL_OpenGamepad(ev.gdevice.which))
					hal_info("GLFB::%s: gamepad '%s'\n", __func__, SDL_GetGamepadNameForID(ev.gdevice.which));
				break;
			case SDL_EVENT_GAMEPAD_REMOVED:
				SDL_CloseGamepad(SDL_GetGamepadFromID(ev.gdevice.which));
				mPadKey = 0;
				memset(mPadAxis, 0, sizeof(mPadAxis));
				break;
			case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
			case SDL_EVENT_GAMEPAD_BUTTON_UP:
				padButton(ev.gbutton.button, ev.gbutton.down);
				break;
			case SDL_EVENT_GAMEPAD_AXIS_MOTION:
				padAxis(ev.gaxis.axis, ev.gaxis.value);
				break;
			case SDL_EVENT_KEY_DOWN:
				if (mPlatformInput)
					break;
				/* keys of a remote control go to neutrino, which ends the
				 * terminal on menu and hands the others on */
				mTextToTerm = mTermFd >= 0 && !mRawKeyMap.count(ev.key.raw) && fullKeyboard(ev.key.which);
				if (mTextToTerm)
					termKey(ev.key);
				else if (!producesText(ev.key.key))
					handleKey(ev.key.key, ev.key.scancode, ev.key.repeat, ev.key.raw);
				else
				{
					mTextScan = ev.key.scancode;
					mTextRepeat = ev.key.repeat;
				}
				break;
			case SDL_EVENT_KEY_UP:
			{
				if (mPlatformInput)
					break;
				std::map<SDL_Scancode, int>::iterator h = mHeld.find(ev.key.scancode);
				if (h != mHeld.end())
				{
					sendKey(h->second, 0);
					mHeld.erase(h);
				}
				break;
			}
			case SDL_EVENT_TEXT_INPUT:
				if (mPlatformInput)
					break;
				if (mTermFd >= 0 && mTextToTerm)
				{
					termText(ev.text.text);
					break;
				}
				for (const char *c = ev.text.text; c && *c; c++)
				{
					/* only the first character belongs to the key that was pressed */
					SDL_Scancode scan = (c == ev.text.text) ? mTextScan : SDL_SCANCODE_UNKNOWN;
					if (*c > 0x20 && *c < 0x7f)
						handleKey((SDL_Keycode)*c, scan, mTextRepeat);
					else if (*c == ' ')
						handleKey(SDLK_SPACE, scan, mTextRepeat);
				}
				mTextScan = SDL_SCANCODE_UNKNOWN;
				mTextRepeat = false;
				mTextToTerm = true;
				break;
			case SDL_EVENT_KEYBOARD_REMOVED:
				mFullKeyboard.erase(ev.kdevice.which);
				break;
			case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
				mReInit = true;
				break;
			case SDL_EVENT_WINDOW_ENTER_FULLSCREEN:
				mFullscreen = true;
				mReInit = true;
				SDL_HideCursor();
				break;
			case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN:
				mFullscreen = false;
				mReInit = true;
				SDL_ShowCursor();
				break;
			case SDL_EVENT_QUIT:
				/* the window is all there is of neutrino on a desktop, closing
				 * it ends the program. This thread keeps drawing until the
				 * shutdown that follows takes the framebuffer down. SDL makes
				 * a quit event of SIGTERM, too: send it only once. */
				if (mQuitSent)
					break;
				mQuitSent = true;
				hal_info("GLFB::%s: window closed, shutting down\n", __func__);
				kill(getpid(), SIGTERM);
				break;
			default:
				break;
		}
	} while (SDL_PollEvent(&ev));
}

static bool has_key(const unsigned long *bits, unsigned k)
{
	const unsigned n = 8 * sizeof(unsigned long);
	return (bits[k / n] >> (k % n)) & 1;
}

/* SDL's evdev backend names a keyboard by its file descriptor; anything
 * else, as the keyboard of a desktop, counts as a keyboard */
bool GLFbPC::fullKeyboard(SDL_KeyboardID id)
{
	std::map<SDL_KeyboardID, bool>::const_iterator f = mFullKeyboard.find(id);
	if (f != mFullKeyboard.end())
		return f->second;
	bool full = true;
	char link[32], path[64];
	snprintf(link, sizeof(link), "/proc/self/fd/%u", (unsigned)id);
	ssize_t len = readlink(link, path, sizeof(path) - 1);
	if (len > 0)
	{
		path[len] = 0;
		unsigned long bits[KEY_MAX / (8 * sizeof(unsigned long)) + 1];
		memset(bits, 0, sizeof(bits));
		if (!strncmp(path, "/dev/input/event", 16) && ioctl((int)id, EVIOCGBIT(EV_KEY, sizeof(bits)), bits) >= 0)
		{
			for (unsigned k = KEY_Q; k <= KEY_P && full; k++)
				full = has_key(bits, k);
			for (unsigned k = KEY_A; k <= KEY_L && full; k++)
				full = has_key(bits, k);
			for (unsigned k = KEY_Z; k <= KEY_M && full; k++)
				full = has_key(bits, k);
			full = full && has_key(bits, KEY_SPACE) && has_key(bits, KEY_LEFTSHIFT);
			hal_info("GLFB::%s: %s is %s\n", __func__, path, full ? "a keyboard" : "a remote control");
		}
	}
	mFullKeyboard[id] = full;
	return full;
}

void GLFbPC::termWrite(uint32_t code, uint32_t unicode, uint32_t mods)
{
	struct hal_term_key k = { code, unicode, mods };
	if (write(mTermFd, &k, sizeof(k)) != sizeof(k))
		hal_info("GLFB::%s: terminal key lost: %m\n", __func__);
}

static int term_code(SDL_Keycode key)
{
	switch (key)
	{
		case SDLK_RETURN: case SDLK_KP_ENTER: return KEY_ENTER;
		case SDLK_ESCAPE:	return KEY_ESC;
		case SDLK_BACKSPACE:	return KEY_BACKSPACE;
		case SDLK_TAB:		return KEY_TAB;
		case SDLK_UP:		return KEY_UP;
		case SDLK_DOWN:		return KEY_DOWN;
		case SDLK_LEFT:		return KEY_LEFT;
		case SDLK_RIGHT:	return KEY_RIGHT;
		case SDLK_HOME:		return KEY_HOME;
		case SDLK_END:		return KEY_END;
		case SDLK_PAGEUP:	return KEY_PAGEUP;
		case SDLK_PAGEDOWN:	return KEY_PAGEDOWN;
		case SDLK_INSERT:	return KEY_INSERT;
		case SDLK_DELETE:	return KEY_DELETE;
		case SDLK_F1:		return KEY_F1;
		case SDLK_F2:		return KEY_F2;
		case SDLK_F3:		return KEY_F3;
		case SDLK_F4:		return KEY_F4;
		case SDLK_F5:		return KEY_F5;
		case SDLK_F6:		return KEY_F6;
		case SDLK_F7:		return KEY_F7;
		case SDLK_F8:		return KEY_F8;
		case SDLK_F9:		return KEY_F9;
		case SDLK_F10:		return KEY_F10;
		case SDLK_F11:		return KEY_F11;
		case SDLK_F12:		return KEY_F12;
		default:		return 0;
	}
}

/* keys that type something arrive as text; with Ctrl or left Alt held there
 * is no text, so the key itself goes out. AltGr is right Alt and types. */
void GLFbPC::termKey(const SDL_KeyboardEvent &key)
{
	uint32_t mods = 0;
	if (key.mod & SDL_KMOD_SHIFT)
		mods |= HAL_MOD_SHIFT;
	if (key.mod & SDL_KMOD_CTRL)
		mods |= HAL_MOD_CTRL;
	if (key.mod & SDL_KMOD_LALT)
		mods |= HAL_MOD_ALT;
	mTermSkipText = false;
	int code = term_code(key.key);
	if (code)
		termWrite(code, 0, mods);
	else if ((mods & (HAL_MOD_CTRL | HAL_MOD_ALT)) && key.key >= 0x20 && key.key < 0x7f)
	{
		termWrite(0, key.key, mods);
		mTermSkipText = true;
	}
}

void GLFbPC::termText(const char *text)
{
	if (mTermSkipText)
	{
		mTermSkipText = false;
		return;
	}
	const unsigned char *c = (const unsigned char *)text;
	while (c && *c)
	{
		uint32_t cp;
		int n;
		if (*c < 0x80)
			cp = *c, n = 0;
		else if ((*c & 0xe0) == 0xc0)
			cp = *c & 0x1f, n = 1;
		else if ((*c & 0xf0) == 0xe0)
			cp = *c & 0x0f, n = 2;
		else if ((*c & 0xf8) == 0xf0)
			cp = *c & 0x07, n = 3;
		else
		{
			c++;
			continue;
		}
		c++;
		for (; n > 0 && (*c & 0xc0) == 0x80; n--, c++)
			cp = (cp << 6) | (*c & 0x3f);
		if (n == 0)
			termWrite(0, cp, 0);
	}
}

bool GLFbPC::producesText(SDL_Keycode key)
{
	if (key >= 0x20 && key < 0x7f)
		return true;
	switch (key)
	{
		case SDLK_KP_0: case SDLK_KP_1: case SDLK_KP_2: case SDLK_KP_3: case SDLK_KP_4:
		case SDLK_KP_5: case SDLK_KP_6: case SDLK_KP_7: case SDLK_KP_8: case SDLK_KP_9:
		case SDLK_KP_PLUS: case SDLK_KP_MINUS: case SDLK_KP_PERIOD:
			return true;
		default:
			return false;
	}
}

void GLFbPC::handleKey(SDL_Keycode key, SDL_Scancode scan, bool repeat, Uint16 raw)
{
	hal_debug("GLFB::%s: 0x%x raw %u\n", __func__, (unsigned int)key, raw);
	/* on KMS there is no desktop to leave the fullscreen window for */
	const char *driver = SDL_GetCurrentVideoDriver();
	if (key == SDLK_F && !(driver && !strcmp(driver, "kmsdrm")))
	{
		hal_info("GLFB::%s: toggle fullscreen %s\n", __func__, mFullscreen ? "off" : "on");
		/* the compositor answers with ENTER/LEAVE_FULLSCREEN and a new size */
		SDL_SetWindowFullscreen(mWindow, !mFullscreen);
		return;
	}
	int code;
	std::map<SDL_Keycode, int>::const_iterator i = mKeyMap.find(key);
	if (i != mKeyMap.end())
		code = i->second;
	else
	{
		std::map<Uint16, int>::const_iterator r = mRawKeyMap.find(raw);
		if (r == mRawKeyMap.end())
			return;
		code = r->second;
	}
	if (scan == SDL_SCANCODE_UNKNOWN)
	{
		pushKey(code);
		return;
	}
	/* Down, held and up as the keyboard has them: neutrino then repeats
	 * only the keys it repeats on a remote control. Pressing and releasing
	 * at once made every repeat of a held key a press of its own. */
	sendKey(code, repeat ? 2 : 1);
	mHeld[scan] = code;
}

void GLFbPC::sendKey(int code, int value)
{
	struct input_event iev;
	memset(&iev, 0, sizeof(iev));
	iev.code = code;
	iev.value = value;
	iev.type = EV_KEY;
	stampInputEvent(iev);
	hal_debug("GLFB::%s: 0x%x %d\n", __func__, iev.code, value);
	if (write(input_fd, &iev, sizeof(iev)) != sizeof(iev))
		hal_info("GLFB::%s: write: %m\n", __func__);
}

void GLFbPC::pushKey(int code)
{
	struct input_event iev;
	memset(&iev, 0, sizeof(iev));
	iev.code = code;
	iev.value = 1; /* key down */
	iev.type = EV_KEY;
	stampInputEvent(iev);
	hal_debug("GLFB::%s: pushing 0x%x\n", __func__, iev.code);
	if (write(input_fd, &iev, sizeof(iev)) != sizeof(iev))
		hal_info("GLFB::%s: write: %m\n", __func__);
	iev.value = 0; /* neutrino is stupid, so push key up directly after key down */
	if (write(input_fd, &iev, sizeof(iev)) != sizeof(iev))
		hal_info("GLFB::%s: write: %m\n", __func__);
}

/* the first repeat of a held gamepad key comes late, the others quickly */
#define PAD_REPEAT_DELAY	400
#define PAD_REPEAT_RATE		120
/* how far the stick or a trigger has to go, and how far back to let go */
#define PAD_AXIS_ON		20000
#define PAD_AXIS_OFF		12000

static bool pad_repeats(int code)
{
	switch (code)
	{
		case KEY_UP: case KEY_DOWN: case KEY_LEFT: case KEY_RIGHT:
		case KEY_PAGEUP: case KEY_PAGEDOWN:
		case KEY_VOLUMEUP: case KEY_VOLUMEDOWN:
			return true;
		default:
			return false;
	}
}

void GLFbPC::padPress(int code)
{
	pushKey(code);
	if (pad_repeats(code))
	{
		mPadKey = code;
		mPadNext = SDL_GetTicks() + PAD_REPEAT_DELAY;
	}
	else
		mPadKey = 0;
}

void GLFbPC::padRelease(int code)
{
	if (mPadKey == code)
		mPadKey = 0;
}

void GLFbPC::padRepeat()
{
	if (!mPadKey || SDL_GetTicks() < mPadNext)
		return;
	pushKey(mPadKey);
	mPadNext = SDL_GetTicks() + PAD_REPEAT_RATE;
}

/* SDL names the buttons by where they are, so this fits every gamepad it
 * knows. The names here are the ones on a PlayStation pad. */
void GLFbPC::padButton(int button, bool down)
{
	int code;
	switch (button)
	{
		case SDL_GAMEPAD_BUTTON_DPAD_UP:	code = KEY_UP; break;
		case SDL_GAMEPAD_BUTTON_DPAD_DOWN:	code = KEY_DOWN; break;
		case SDL_GAMEPAD_BUTTON_DPAD_LEFT:	code = KEY_LEFT; break;
		case SDL_GAMEPAD_BUTTON_DPAD_RIGHT:	code = KEY_RIGHT; break;
		case SDL_GAMEPAD_BUTTON_SOUTH:		code = KEY_OK; break;	/* cross */
		case SDL_GAMEPAD_BUTTON_WEST:		code = KEY_EXIT; break;	/* square */
		case SDL_GAMEPAD_BUTTON_EAST:		code = KEY_HOME; break;	/* circle */
		case SDL_GAMEPAD_BUTTON_NORTH:		code = KEY_WWW; break;	/* triangle */
		case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER:	code = KEY_RED; break;
		case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER:	code = KEY_GREEN; break;
		case SDL_GAMEPAD_BUTTON_START:		code = KEY_MENU; break;
		case SDL_GAMEPAD_BUTTON_GUIDE:		code = KEY_MENU; break;
		case SDL_GAMEPAD_BUTTON_BACK:		code = KEY_HELP; break;	/* create */
		case SDL_GAMEPAD_BUTTON_RIGHT_STICK:	code = KEY_INFO; break;
		case SDL_GAMEPAD_BUTTON_TOUCHPAD:	code = KEY_MUTE; break;
		default:
			hal_debug("GLFB::%s: button %d is not used\n", __func__, button);
			return;
	}
	hal_debug("GLFB::%s: button %d %s -> 0x%x\n", __func__, button, down ? "down" : "up", code);
	if (down)
		padPress(code);
	else
		padRelease(code);
}

/* the left stick works like the direction pad, the right one sets the volume
 * and pages, and the triggers are the two colours the shoulder buttons lack */
void GLFbPC::padAxis(int axis, int value)
{
	int code = 0;
	switch (axis)
	{
		case SDL_GAMEPAD_AXIS_LEFTX:
			code = value < 0 ? KEY_LEFT : KEY_RIGHT;
			break;
		case SDL_GAMEPAD_AXIS_LEFTY:
			code = value < 0 ? KEY_UP : KEY_DOWN;
			break;
		case SDL_GAMEPAD_AXIS_RIGHTX:
			code = value < 0 ? KEY_PAGEUP : KEY_PAGEDOWN;
			break;
		case SDL_GAMEPAD_AXIS_RIGHTY:
			code = value < 0 ? KEY_VOLUMEUP : KEY_VOLUMEDOWN;
			break;
		case SDL_GAMEPAD_AXIS_LEFT_TRIGGER:
			code = KEY_YELLOW;
			break;
		case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER:
			code = KEY_BLUE;
			break;
		default:
			return;
	}
	if (value < 0)
		value = -value;

	int &held = mPadAxis[axis];
	if (value >= PAD_AXIS_ON)
	{
		if (held != code)
		{
			hal_debug("GLFB::%s: axis %d -> 0x%x\n", __func__, axis, code);
			held = code;
			padPress(code);
		}
	}
	else if (value <= PAD_AXIS_OFF && held)
	{
		padRelease(held);
		held = 0;
	}
}

int sleep_us = 30000;

void GLFbPC::render()
{
	if (mHidden)
		return;
	/* where the time of a frame goes, for the debug output */
	static uint64_t stat_since, stat_video, stat_draw, stat_swap, stat_max;
	static int stat_frames;
	uint64_t t_start = SDL_GetTicksNS();
	/* NULL after shutdown(); fetched once, the helpers below get it passed */
	cMpvEngine *engine = cMpvEngine::getInstance();

	serviceSource();
	serviceGrab();

	mReInitLock.lock();
	if (mModeChange)
	{
		mModeChange = false;
		/* a desktop keeps its mode, the window is scaled there */
		const char *driver = SDL_GetCurrentVideoDriver();
		if (mFullscreen && driver && !strcmp(driver, "kmsdrm"))
		{
			/* the switch waits for the display; the callers of setDisplayMode()
			 * and friends need not wait with it. mWant* are only read under the
			 * lock, a request that comes in meanwhile sets mModeChange again */
			const int w = mWantW, h = mWantH;
			const float rate = mWantRate;
			mReInitLock.unlock();
			if (applyDisplayMode(w, h, rate, "the video system"))
			{
				/* SDL sets the mode while it swaps: the first swap only makes
				 * its new surfaces, the second one shows a picture again */
				mPlaneRedraw = 2;
				mIdleDraws = 0;
			}
			mReInitLock.lock();
		}
	}
	if (mOsdResize)
	{
		mOsdResize = false;
		mOsdW = mState.width;
		mOsdH = mState.height;
		glBindTexture(GL_TEXTURE_2D, mState.osdtex);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, mOsdW, mOsdH, 0, GL_RGBA, GL_UNSIGNED_BYTE, 0);
		memset(mOsdBox, 0, sizeof(mOsdBox));
		mOsdFull = true;
		mState.blit = true;
	}
	const bool reinit = mReInit;
	if (mReInit)
	{
		int xoff = 0;
		int yoff = 0;
		mVAchanged = true;
		mReInit = false;
		mX = &_mX[mFullscreen];
		mY = &_mY[mFullscreen];
		/* the compositor decides the window size, the picture is fitted into it */
		int x = 0, y = 0;
		SDL_GetWindowSizeInPixels(mWindow, &x, &y);
		if (x <= 0 || y <= 0)
		{
			x = mState.width;
			y = mState.height;
		}
		*mX = x;
		*mY = y;
		mWinW = x;
		mWinH = y;
		const SDL_DisplayMode *mode = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(mWindow));
		if (mode)
			hal_info("%s: display mode %dx%d at %.2f Hz\n", __func__, mode->w, mode->h, mode->refresh_rate);
		mModeW = mode ? mode->w : 0;
		mModeH = mode ? mode->h : 0;
		/* the screen stretches the display mode, and the window with it */
		mPar = 1.0;
		if (mScreenAR.num > 0 && mode && mode->w > 0 && mode->h > 0)
		{
			mPar = av_q2d(mScreenAR) * mode->h / mode->w;
			hal_info("%s: the screen shows %d:%d, a pixel is %.3f wide\n", __func__, mScreenAR.num, mScreenAR.den, mPar);
		}
		AVRational a = { x, y };
		AVRational box = mOA;
		if (mScreenAR.num > 0)
		{
			/* the video fills the window, the OSD keeps its shape on the screen */
			av_reduce(&mOA.num, &mOA.den, x, y, INT_MAX);
			box = av_d2q((double)mState.width / mState.height / mPar, 100000);
		}
		if (av_cmp_q(a, box) < 0)
			*mY = x * box.den / box.num;
		else if (av_cmp_q(a, box) > 0)
			*mX = y * box.num / box.den;
		xoff = (x - *mX) / 2;
		yoff = (y - *mY) / 2;
		hal_info("%s: reinit mX:%d mY:%d xoff:%d yoff:%d fs %d\n", __func__, *mX, *mY, xoff, yoff, mFullscreen);
		/* mpv picks the frames to show by the display's rate; without it,
		 * a 50 Hz programme on a 25 Hz display loses more than every other one */
		if (engine && mode && mode->refresh_rate > 0)
			engine->setDisplayFps(mode->refresh_rate);
		mViewX = xoff;
		mViewY = yoff;
		/* in OSD pixels: where the screen stretches the picture, the OSD's
		 * own shape decides the viewport, and a width in window pixels would
		 * make the OSD wider at every turn */
		int view_w = (int) lround(*mX * mPar), view_h = *mY;
		if (mViewW != view_w || mViewH != view_h)
		{
			mViewW = view_w;
			mViewH = view_h;
			mViewGen++;
		}
		glViewport(xoff, yoff, *mX, *mY);
		float aspect = static_cast<float>(*mX) / *mY;
		float osdaspect = static_cast<float>(box.den) / box.num;

		/* glOrtho(aspect * -osdaspect, aspect * osdaspect, -1.0, 1.0, -1.0, 1.0) */
		mState.xproj = 1.0 / (aspect * osdaspect);
		glClearColor(0.0, 0.0, 0.0, 1.0);

		glEnable(GL_BLEND);
		glDisable(GL_DEPTH_TEST);
		glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	}
	mReInitLock.unlock();

	uint64_t flags = mRender ? mpv_render_context_update(mRender) : 0;
	restoreGLState();
	cMpvEngine::VideoParams vp;
	vp.valid = false;
	if (engine)
		vp = engine->getVideoParams();
	if (!vp.valid)
	{
		mVideoValid = false;
		/* mpv lets go of the last frames of a video, and with them of the
		 * decoder's buffers that the next video needs, only in a render
		 * after its output is gone */
		if (mRender && !(flags & MPV_RENDER_UPDATE_FRAME))
		{
			if (engine)
				engine->renderBegin();
			int skip = 1;
			mpv_render_param params[2];
			params[0].type = MPV_RENDER_PARAM_SKIP_RENDERING;
			params[0].data = &skip;
			params[1].type = MPV_RENDER_PARAM_INVALID;
			params[1].data = NULL;
			mpv_render_context_render(mRender, params);
			if (engine)
				engine->renderEnd();
		}
	}
	mDar = vp.valid ? vp.dar : 0;

	/* the video darkened behind the menus: not the picture inside them, and
	 * not behind another program's pictures */
	const bool in_menu = videoDecoder && videoDecoder->pig_x >= 0 && videoDecoder->pig_y >= 0 &&
			     videoDecoder->pig_w > 0 && videoDecoder->pig_h > 0;
	auto take_dim = [&]() {
		const int dim = (in_menu || mSourceTex) ? 0 : mDimTaken;
		if (dim == mDim)
			return false;
		mDim = dim;
		return true;
	};
	auto take_fade = [&]() {
		const bool changed = mFade != mFadeTaken;
		mFade = mFadeTaken;
		return changed;
	};
	const bool dim_late = take_dim();
	if (take_fade() || dim_late)
	{
		/* the whole window, also where the OSD has not changed */
		mPlaneRedraw = std::max(mPlaneRedraw, 1);
		mState.blit = true;
	}

	/* The video on the plane below the window: the GPU only draws the OSD,
	 * and only when it has changed. */
	const bool on_plane = (mPlaneOK && vp.valid && vp.drmprime) || mExternalVideo;
	/* the PIP goes on without the video, through a zap and on a
	 * channel without a picture */
	if (!on_plane)
		pipOnly();
	if (on_plane != mOnPlane)
	{
		mOnPlane = on_plane;
		mState.blit = true; /* the window is drawn anew in either case */
		mPlaneRedraw = 1;
		hal_info("GLFB::%s: the video is %s\n", __func__, on_plane ? "on the plane below the window" : "drawn in the window");
	}
	/* the margins of the picture in the menus are mpv options and stay;
	 * drawn in the window, the GL quad does the positioning alone */
	if (!on_plane && engine && (mMargins[0] != 0 || mMargins[1] != 0 || mMargins[2] != 0 || mMargins[3] != 0))
	{
		mMargins[0] = mMargins[1] = mMargins[2] = mMargins[3] = 0;
		engine->setVideoMargins(0, 0, 0, 0);
	}
	if (on_plane)
	{
		static uint64_t plane_since, plane_time, plane_max;
		static int plane_frames;
		if (flags & MPV_RENDER_UPDATE_FRAME)
		{
			bool draw = engine && engine->renderBegin();
			mFramePending = false;
			if (draw)
			{
				uint64_t t0 = SDL_GetTicksNS();
				renderPlane(engine);
				uint64_t t = SDL_GetTicksNS() - t0;
				mpv_render_context_report_swap(mRender);
				mVideoValid = true;
				mTexStale = true;
				plane_frames++;
				plane_time += t;
				if (t > plane_max)
					plane_max = t;
			}
			else if (mRender)
			{
				int skip = 1;
				mpv_render_param params[2];
				params[0].type = MPV_RENDER_PARAM_SKIP_RENDERING;
				params[0].data = &skip;
				params[1].type = MPV_RENDER_PARAM_INVALID;
				params[1].data = NULL;
				mpv_render_context_render(mRender, params);
				/* or mpv waits for it before the next frame */
				mpv_render_context_report_swap(mRender);
			}
			if (engine)
				engine->renderEnd();
		}
		/* the video carries the PIP; where it has had no frame for two
		 * display frames, the PIP goes on alone */
		if (!mPipServed && SDL_GetTicksNS() - mPipServedNs > 40 * SDL_NS_PER_MS)
			pipOnly();
		mPipServed = false;
		uint64_t now = SDL_GetTicksNS();
		if (now - plane_since >= 10 * SDL_NS_PER_SECOND)
		{
			if (plane_frames)
				hal_debug("GLFB::%s: %d video frames on the plane in %.1f s, %.1f ms per frame until it is up, longest %.1f ms\n",
					  __func__, plane_frames, (now - plane_since) / 1e9,
					  plane_time / 1e6 / plane_frames, plane_max / 1e6);
			plane_since = now;
			plane_frames = 0;
			plane_time = plane_max = 0;
		}
		if (!mState.blit.exchange(false) && !reinit)
			return;

		/* each swap is a flip of the window's plane, and the video flip
		 * that follows has to wait a frame for it: a blit that changed
		 * nothing is left out */
		int box[4];
		const bool damage_known = takeDamage(box);
		const bool dim_changed = take_dim();
		const bool fade_changed = take_fade();
		const bool known = damage_known && !reinit && !mPlaneRedraw && !dim_changed;
		if (known)
		{
			if (!fade_changed && (box[2] <= box[0] || box[3] <= box[1]))
				return;
			/* the sum is not kept up to date meanwhile */
			mOsdSum = 0;
		}
		else
		{
			uint64_t sum = osdScan(box);
			if (sum == mOsdSum && !reinit && !mPlaneRedraw && !dim_changed && !fade_changed)
				return;
			mOsdSum = sum;
		}
		if (mPlaneRedraw)
			mPlaneRedraw--;

		/* the window: transparent where nothing but the video is */
		if (known)
			bltOSDDamage(box);
		else
			bltOSDBuffer(box);
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		glViewport(mViewX, mViewY, *mX, *mY);
		/* only the part that has changed is drawn anew where the buffer
		 * still holds the rest from a frame before */
		mClipOn = damageRegion(known && !fade_changed && !mSourceTex ? box : NULL, mClip);
		if (mClipOn)
		{
			glEnable(GL_SCISSOR_TEST);
			glScissor(mClip[0], mClip[1], mClip[2] - mClip[0], mClip[3] - mClip[1]);
		}
		/* black with an alpha darkens the plane below as much */
		glClearColor(0.0, 0.0, 0.0, mDim / 100.0f);
		glClear(GL_COLOR_BUFFER_BIT);
		glClearColor(0.0, 0.0, 0.0, 1.0);
		drawSubtitles();
		drawOSD();
		if (mClipOn)
			glDisable(GL_SCISSOR_TEST);
		mClipOn = false;
		swapWindow();
		sourceDone();
		return;
	}

	/* Drawing the video into a texture first and that onto the window costs
	 * a pass over every pixel that small GPUs do not have to spare at 50
	 * frames per second. Where the picture fills the window anyway, mpv
	 * draws straight into it, further down. */
	const bool direct = vp.valid && directVideo(vp.w, vp.h);
	bool direct_held = false;
	bool mpv_drew = false;

	/* Nothing has changed since the last swap: leave what is on the screen
	 * alone. A swap waits for the display, and the next video frame would
	 * be late by the time it returns. */
	int pig[4] = { 0, 0, 0, 0 };
	if (videoDecoder)
	{
		pig[0] = videoDecoder->pig_x;
		pig[1] = videoDecoder->pig_y;
		pig[2] = videoDecoder->pig_w;
		pig[3] = videoDecoder->pig_h;
	}
	const bool still_up = videoDecoder && videoDecoder->stillpicture;
	const bool same = !memcmp(pig, mLastPig, sizeof(pig)) && direct == mLastDirect && still_up == mLastStill;
	memcpy(mLastPig, pig, sizeof(pig));
	mLastDirect = direct;
	mLastStill = still_up;
	/* no video, and no still picture that is yet to be shown */
	const bool no_video = HAL_live_mpv && !mVideoValid && !vp.valid && videoDecoder && videoDecoder->buf_num == 0;
	bool osd_new = false, osd_known = false;
	int osd_box[4];
	if (no_video && mState.blit.exchange(false))
	{
		/* a blit that changed nothing is left out, as on the plane */
		const bool full = mOsdFull;
		osd_known = takeDamage(osd_box);
		if (osd_known)
		{
			osd_new = osd_box[2] > osd_box[0] && osd_box[3] > osd_box[1];
			if (osd_new)
				mOsdSum = 0;
		}
		else
		{
			const uint64_t sum = osdScan(osd_box);
			osd_new = full || sum != mOsdSum;
			mOsdSum = sum;
		}
		const bool fade_changed = take_fade();
		if (take_dim() || fade_changed || mSourceTex || mPlaneRedraw)
			osd_new = true;
	}
	const bool unchanged = same && !(flags & MPV_RENDER_UPDATE_FRAME) && !mState.blit && !osd_new &&
			       !reinit && !mVAchanged && !mFramePending;
	/* A few more swaps after the last change bring every buffer up to date,
	 * then the GPU can sleep: in standby, on radio, without a picture. */
	if (unchanged && (mVideoValid || (no_video && mIdleDraws >= 3)))
		return;
	mIdleDraws = unchanged && no_video ? mIdleDraws + 1 : 0;
	if (flags & MPV_RENDER_UPDATE_FRAME)
	{
		bool draw = engine && engine->renderBegin();
		mFramePending = false;
		if (draw && vp.valid && direct)
			direct_held = true;
		else if (draw && vp.valid)
		{
			renderVideo(vp);
			mpv_drew = true;
		}
		else if (draw)
		{
			/* the frame is here before its size is: leave it where it is
			 * and look again in a moment. It may be the only one, of a
			 * file that was loaded paused. */
			mFramePending = true;
		}
		else if (mRender)
		{
			/* a frame of a stream that is being replaced: tell mpv it is
			 * dealt with, it would wait for it otherwise */
			int skip = 1;
			mpv_render_param params[2];
			params[0].type = MPV_RENDER_PARAM_SKIP_RENDERING;
			params[0].data = &skip;
			params[1].type = MPV_RENDER_PARAM_INVALID;
			params[1].data = NULL;
			mpv_render_context_render(mRender, params);
		}
		if (engine && !direct_held)
			engine->renderEnd();
	}
	else if (mVideoValid && !direct && mTexStale && vp.valid)
	{
		/* back from drawing directly, without a new frame: the texture
		 * still has an old one */
		if (engine && engine->renderBegin())
		{
			renderVideo(vp);
			mpv_drew = true;
		}
		if (engine)
			engine->renderEnd();
	}
	uint64_t t_video = SDL_GetTicksNS();
	/* on a screen that stretches the window, mpv narrows the picture by as
	 * much; the GL quad crops it as it does any other */
	if (vp.valid && (mPar != 1.0 || mFit[0] != 0 || mFit[1] != 0))
	{
		double fit[2] = { 0, (mPar != 1.0 && vp.dar > 0) ? vp.dar / mPar : 0 };
		setVideoFit(engine, fit);
	}
	if (mVideoValid)
	{
		AVRational a;
		av_reduce(&a.num, &a.den, vp.w, vp.h, INT_MAX);
		if (av_cmp_q(a, mVA))
		{
			mVA = a;
			mVAchanged = true;
		}
	}
	else
		bltDisplayBuffer(); /* decoded video stream */
	if (osd_new)
	{
		if (osd_known)
			bltOSDDamage(osd_box);
		else
			bltOSDBuffer(osd_box);
	}
	else if (mState.blit.exchange(false))
	{
		/* only blit manually after fb->blit(), this helps to find missed blit() calls */
		hal_debug("GLFB::%s blit!\n", __func__);
		int rect[4];
		mOsdSum = 0;
		if (takeDamage(rect))
		{
			bltOSDDamage(rect);
		}
		else
			bltOSDBuffer(); /* OSD */
		take_dim();
	}

	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	/* on a screen that stretches the window, the video takes all of it and
	 * the OSD only its part; the picture in the menus stays in the OSD's */
	const bool video_full = mScreenAR.num > 0 && !(pig[0] >= 0 && pig[1] >= 0 && pig[2] > 0 && pig[3] > 0);
	if (video_full)
		glViewport(0, 0, mWinW, mWinH);
	else
		glViewport(mViewX, mViewY, *mX, *mY);
	glClear(GL_COLOR_BUFFER_BIT);

	if (mVAchanged)
	{
		mVAchanged = false;
		zoom = 1.0;
		xscale = 1.0;
		int cmp = (mCrop == DISPLAY_AR_MODE_NONE) ? 0 : av_cmp_q(mVA, mOA);
		const AVRational a149 = { 14, 9 };
		switch (cmp)
		{
			default:
			case INT_MIN: /* invalid */
			case 0: /* identical */
				hal_debug("%s: mVA == mOA (or fullscreen mode :-)\n", __func__);
				break;
			case 1: /* mVA > mOA -- video is wider than display */
				hal_debug("%s: mVA > mOA\n", __func__);
				xscale = av_q2d(mVA) / av_q2d(mOA);
				switch (mCrop)
				{
					case DISPLAY_AR_MODE_PANSCAN:
						break;
					case DISPLAY_AR_MODE_LETTERBOX:
						zoom = av_q2d(mOA) / av_q2d(mVA);
						break;
					case DISPLAY_AR_MODE_PANSCAN2:
						zoom = av_q2d(mOA) / av_q2d(a149);
						break;
					default:
						break;
				}
				break;
			case -1: /* mVA < mOA -- video is taller than display */
				hal_debug("%s: mVA < mOA\n", __func__);
				xscale = av_q2d(mVA) / av_q2d(mOA);
				switch (mCrop)
				{
					case DISPLAY_AR_MODE_LETTERBOX:
						break;
					case DISPLAY_AR_MODE_PANSCAN2:
						if (av_cmp_q(a149, mOA) < 0)
						{
							zoom = av_q2d(mVA) * av_q2d(a149) / av_q2d(mOA);
							break;
						}
					/* fallthrough for output format 14:9 */
					case DISPLAY_AR_MODE_PANSCAN:
						zoom = av_q2d(mOA) / av_q2d(mVA);
						break;
					default:
						break;
				}
				break;
		}
	}
	bool drawn = false;
	if (direct && (direct_held || mVideoValid) && vp.valid)
	{
		/* without a new frame mpv draws the one it has again */
		if (!direct_held && engine)
			direct_held = engine->renderBegin() ? true : (engine->renderEnd(), false);
		if (direct_held)
		{
			drawn = renderDirect();
			mpv_drew = true;
		}
	}
	if (direct_held && engine)
		engine->renderEnd();
	if (mVideoValid && drawn != mDirect)
	{
		mDirect = drawn;
		hal_info("GLFB::%s: the video is drawn %s\n", __func__, drawn ? "straight into the window" : "through a texture");
	}
	if (!drawn)
	{
		const bool video = mVideoValid && !mTexStale;
		/* with mpv decoding everything the other texture only ever holds a
		 * still picture; when none is up, the screen stays black between
		 * two channels instead of showing the last one again */
		const bool still = !HAL_live_mpv || (videoDecoder && videoDecoder->stillpicture);
		if (video || still)
		{
			glDisable(GL_BLEND);
			useProgram(!video);
			glBindTexture(GL_TEXTURE_2D, video ? mVideoTex : mState.displaytex);
			drawSquare(zoom, xscale);
			glEnable(GL_BLEND);
		}
	}
	if (mDim)
	{
		/* what is drawn so far times a constant; the texture does not count */
		const float keep = 1.0f - mDim / 100.0f;
		glEnable(GL_BLEND);
		glBlendColor(keep, keep, keep, 1.0f);
		glBlendFunc(GL_ZERO, GL_CONSTANT_COLOR);
		useProgram(true);
		glBindTexture(GL_TEXTURE_2D, mState.osdtex);
		/* all of the viewport, which may be wider than the OSD */
		const float xproj = mState.xproj;
		mState.xproj = 1.0f;
		drawSquare(1.0, -100);
		mState.xproj = xproj;
		glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
	}
	if (video_full)
		glViewport(mViewX, mViewY, *mX, *mY);
	drawOSD();
	damageRegion(NULL, NULL);

	uint64_t t_draw = SDL_GetTicksNS();
	swapWindow();
	if (mPlaneRedraw)
		mPlaneRedraw--;
	sourceDone();
	uint64_t t_swap = SDL_GetTicksNS();
	/* a redraw takes a frame along that arrived in the meantime, so mpv is
	 * told about every swap of something it drew, or it would wait for one */
	if (mpv_drew && mRender)
		mpv_render_context_report_swap(mRender);
	if (flags & MPV_RENDER_UPDATE_FRAME)
	{
		stat_frames++;
		stat_video += t_video - t_start;
		stat_draw += t_draw - t_video;
		stat_swap += t_swap - t_draw;
		if (t_swap - t_start > stat_max)
			stat_max = t_swap - t_start;
	}
	if (t_swap - stat_since >= 10 * SDL_NS_PER_SECOND)
	{
		if (stat_frames)
			hal_debug("GLFB::%s: %d video frames in %.1f s, per frame %.1f ms video, %.1f ms OSD and drawing, %.1f ms swap, longest %.1f ms\n",
				  __func__, stat_frames, (t_swap - stat_since) / 1e9,
				  stat_video / 1e6 / stat_frames, stat_draw / 1e6 / stat_frames,
				  stat_swap / 1e6 / stat_frames, stat_max / 1e6);
		stat_since = t_swap;
		stat_frames = 0;
		stat_video = stat_draw = stat_swap = stat_max = 0;
	}

	GLuint err = glGetError();
	if (err != 0)
		hal_info("GLFB::%s: GLError:%d 0x%04x\n", __func__, err, err);
}

static void *glGetProc(void *, const char *name)
{
	return (void *)SDL_GL_GetProcAddress(name);
}

/* static */ void GLFbPC::renderUpdateCb(void *ctx)
{
	((GLFbPC *)ctx)->wake();
}

/*
 * The pictures of another program in place of the OSD. The program renders
 * with the GPU into buffers of its own and sends them over a SOCK_SEQPACKET
 * socket, one message a packet:
 *
 *   buffer <id> <width> <height> <stride> <fourcc> <modifier>
 *           with the dmabuf of the buffer attached, once for each buffer
 *   frame <id>
 *           the buffer with a finished picture; it must stay untouched
 *           until a later one has been confirmed
 *
 * and gets "done <id>" when that picture is on the display, which is when
 * it may render the next one. The pictures are stretched over the area of
 * the OSD, transparent where the video is to show.
 */
bool GLFbPC::setSource(int fd)
{
	if (mSourceThread.joinable())
	{
		shutdown(mSourceFd, SHUT_RDWR);
		mSourceThread.join();
	}
	{
		std::lock_guard<std::mutex> lk(mSourceMutex);
		if (mSourceFd >= 0)
			close(mSourceFd);
		mSourceFd = -1;
		for (auto &m : mSourceQueue)
			if (m.type == SourceMsg::BUFFER)
				close(m.fd);
		mSourceQueue.clear();
		SourceMsg end = {};
		end.type = SourceMsg::END;
		mSourceQueue.push_back(end);
		if (fd >= 0 && mSourceOK)
			mSourceFd = fd;
	}
	mState.blit = true;
	wake();
	if (fd < 0)
		return true;
	if (mSourceFd < 0)
		return false;
	/* nobody sees the OSD meanwhile */
	dropPages(*osd_buf);
	mSourceThread = std::thread(&GLFbPC::sourceReader, this, fd);
	return true;
}

void GLFbPC::sourceReader(int fd)
{
	char text[128];
	for (;;)
	{
		union
		{
			char buf[CMSG_SPACE(sizeof(int))];
			struct cmsghdr align;
		} control;
		struct iovec iov = { text, sizeof(text) - 1 };
		struct msghdr msg = {};
		msg.msg_iov = &iov;
		msg.msg_iovlen = 1;
		msg.msg_control = control.buf;
		msg.msg_controllen = sizeof(control.buf);
		ssize_t n = recvmsg(fd, &msg, MSG_CMSG_CLOEXEC);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		text[n] = 0;
		int got = -1;
		for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c))
			if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS)
				memcpy(&got, CMSG_DATA(c), sizeof(got));

		SourceMsg m = {};
		m.fd = -1;
		unsigned long long modifier;
		if (got >= 0 && sscanf(text, "buffer %u %d %d %d %u %llu", &m.id, &m.width, &m.height, &m.stride, &m.format, &modifier) == 6)
		{
			m.type = SourceMsg::BUFFER;
			m.fd = got;
			m.modifier = modifier;
		}
		else if (sscanf(text, "frame %u", &m.id) == 1)
			m.type = SourceMsg::FRAME;
		else
		{
			hal_info("GLFB::%s: unknown message '%s'\n", __func__, text);
			if (got >= 0)
				close(got);
			continue;
		}
		if (m.type != SourceMsg::BUFFER && got >= 0)
			close(got);
		{
			std::lock_guard<std::mutex> lk(mSourceMutex);
			mSourceQueue.push_back(m);
		}
		mState.blit = true;
		wake();
	}
	hal_info("GLFB::%s: the source has gone\n", __func__);
}

void GLFbPC::importSource(const SourceMsg &m)
{
	std::vector<EGLint> attr = {
		EGL_WIDTH, m.width,
		EGL_HEIGHT, m.height,
		EGL_LINUX_DRM_FOURCC_EXT, (EGLint)m.format,
		EGL_DMA_BUF_PLANE0_FD_EXT, m.fd,
		EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
		EGL_DMA_BUF_PLANE0_PITCH_EXT, m.stride,
	};
	if (m.modifier != 0x00ffffffffffffffULL) /* DRM_FORMAT_MOD_INVALID */
	{
		attr.push_back(EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT);
		attr.push_back((EGLint)(m.modifier & 0xffffffff));
		attr.push_back(EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT);
		attr.push_back((EGLint)(m.modifier >> 32));
	}
	attr.push_back(EGL_NONE);

	auto old = mSourceBufs.find(m.id);
	if (old != mSourceBufs.end())
	{
		if (mSourceTex == old->second.tex)
			mSourceTex = 0;
		glDeleteTextures(1, &old->second.tex);
		mEglDestroyImage(SDL_EGL_GetCurrentDisplay(), old->second.image);
		mSourceBufs.erase(old);
	}
	SourceBuffer b;
	b.image = mEglCreateImage(SDL_EGL_GetCurrentDisplay(), EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attr.data());
	close(m.fd);
	if (b.image == EGL_NO_IMAGE_KHR)
	{
		hal_info("GLFB::%s: buffer %u (%dx%d, stride %d, format %.4s) is not taken\n", __func__,
			 m.id, m.width, m.height, m.stride, (const char *)&m.format);
		return;
	}
	b.width = m.width;
	b.height = m.height;
	glGenTextures(1, &b.tex);
	glBindTexture(GL_TEXTURE_2D, b.tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	mGlImageTarget(GL_TEXTURE_2D, b.image);
	mSourceBufs[m.id] = b;
	hal_debug("GLFB::%s: buffer %u, %dx%d\n", __func__, m.id, m.width, m.height);
}

void GLFbPC::dropSource()
{
	for (auto &b : mSourceBufs)
	{
		glDeleteTextures(1, &b.second.tex);
		mEglDestroyImage(SDL_EGL_GetCurrentDisplay(), b.second.image);
	}
	mSourceBufs.clear();
	mSourceShown.clear();
	if (mSourceTex)
	{
		/* the OSD again, all of it */
		mSourceTex = 0;
		mOsdFull = true;
		if (!mPlaneRedraw)
			mPlaneRedraw = 1;
	}
}

void GLFbPC::serviceSource()
{
	std::vector<SourceMsg> msgs;
	{
		std::lock_guard<std::mutex> lk(mSourceMutex);
		msgs.swap(mSourceQueue);
	}
	for (auto &m : msgs)
	{
		if (m.type == SourceMsg::END)
			dropSource();
		else if (m.type == SourceMsg::BUFFER)
			importSource(m);
		else
		{
			auto b = mSourceBufs.find(m.id);
			if (b != mSourceBufs.end())
				mSourceTex = b->second.tex;
			/* confirmed in either case, or the program waits for ever;
			 * and drawn in this pass: the reader's request for one may
			 * have been taken by the pass before, which did not know
			 * the picture yet */
			mSourceShown.push_back(m.id);
			mState.blit = true;
			if (!mPlaneRedraw)
				mPlaneRedraw = 1;
		}
	}
}

bool GLFbPC::grabSource(std::vector<unsigned char> &pixels, int &width, int &height)
{
	std::unique_lock<std::mutex> lk(mGrabMutex);
	mGrabPixels = &pixels;
	mGrabDone = false;
	mGrabW = mGrabH = 0;
	wake();
	/* a hidden window draws nothing and never answers */
	mGrabCond.wait_for(lk, std::chrono::milliseconds(500), [this] { return mGrabDone; });
	mGrabPixels = NULL;
	width = mGrabW;
	height = mGrabH;
	return mGrabDone && width > 0;
}

void GLFbPC::serviceGrab()
{
	std::lock_guard<std::mutex> lk(mGrabMutex);
	if (!mGrabPixels || mGrabDone)
		return;
	for (auto &b : mSourceBufs)
	{
		if (b.second.tex != mSourceTex)
			continue;
		GLuint fbo;
		glGenFramebuffers(1, &fbo);
		glBindFramebuffer(GL_FRAMEBUFFER, fbo);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, mSourceTex, 0);
		if (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE)
		{
			mGrabW = b.second.width;
			mGrabH = b.second.height;
			mGrabPixels->resize(mGrabW * mGrabH * 4);
			glPixelStorei(GL_PACK_ALIGNMENT, 1);
			glReadPixels(0, 0, mGrabW, mGrabH, GL_RGBA, GL_UNSIGNED_BYTE, mGrabPixels->data());
			/* the OSD has blue first */
			for (size_t i = 0; i < mGrabPixels->size(); i += 4)
				std::swap((*mGrabPixels)[i], (*mGrabPixels)[i + 2]);
		}
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		glDeleteFramebuffers(1, &fbo);
		break;
	}
	mGrabDone = true;
	mGrabCond.notify_all();
}

void GLFbPC::sourceDone()
{
	if (mSourceShown.empty())
		return;
	std::lock_guard<std::mutex> lk(mSourceMutex);
	for (unsigned id : mSourceShown)
	{
		char text[32];
		int n = snprintf(text, sizeof(text), "done %u", id);
		if (mSourceFd >= 0)
			(void)!send(mSourceFd, text, n, MSG_NOSIGNAL | MSG_DONTWAIT);
	}
	mSourceShown.clear();
}

void GLFbPC::wake()
{
	if (!mUserEvent)
		return;
	SDL_Event ev;
	SDL_zero(ev);
	ev.type = mUserEvent;
	SDL_PushEvent(&ev);
	{
		std::lock_guard<std::mutex> lk(mWakeMutex);
		mWoken = true;
	}
	mWakeCond.notify_one();
}

bool GLFbPC::setupRender()
{
	cMpvEngine *engine = cMpvEngine::getInstance();
	if (!engine)
		return false;
	mpv_opengl_init_params gl = { glGetProc, NULL };
	int advanced = 1;
	/* vaapi needs the native display to create its VADisplay */
	SDL_PropertiesID props = SDL_GetWindowProperties(mWindow);
	void *wl = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, NULL);
	void *x11 = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, NULL);
	mpv_opengl_drm_params_v2 drm = { -1, -1, -1, NULL, -1 };
	mpv_render_param params[5];
	int n = 0;
	params[n].type = MPV_RENDER_PARAM_API_TYPE;
	params[n++].data = const_cast<char *>(MPV_RENDER_API_TYPE_OPENGL);
	params[n].type = MPV_RENDER_PARAM_OPENGL_INIT_PARAMS;
	params[n++].data = &gl;
	params[n].type = MPV_RENDER_PARAM_ADVANCED_CONTROL;
	params[n++].data = &advanced;
	if (wl)
	{
		params[n].type = MPV_RENDER_PARAM_WL_DISPLAY;
		params[n++].data = wl;
	}
	else if (x11)
	{
		params[n].type = MPV_RENDER_PARAM_X11_DISPLAY;
		params[n++].data = x11;
	}
	else
	{
		/* KMS without a display server: vaapi opens the render node itself */
		drm.render_fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
		mRenderFd = drm.render_fd;
#ifdef SDL_HINT_KMSDRM_DISPLAY_PLANE
		const char *driver = SDL_GetCurrentVideoDriver();
		const char *plane = getenv("GLFB_VIDEO_PLANE");
		if (driver && !strcmp(driver, "kmsdrm") && (!plane || strcmp(plane, "0")))
			mPlaneOK = setupPlane(&drm);
#endif
		if (drm.render_fd >= 0 || mPlaneOK)
		{
			params[n].type = MPV_RENDER_PARAM_DRM_DISPLAY_V2;
			params[n++].data = &drm;
		}
	}
	params[n].type = MPV_RENDER_PARAM_INVALID;
	params[n].data = NULL;
	int r = mpv_render_context_create(&mRender, engine->getHandle(), params);
	if (r < 0)
	{
		hal_info("GLFB::%s: mpv_render_context_create failed: %s\n", __func__, mpv_error_string(r));
		mRender = NULL;
		return false;
	}
	mpv_render_context_set_update_callback(mRender, renderUpdateCb, this);
	engine->setVideoWake(renderUpdateCb, this);
	if (mPipPlane)
		cPip::getInstance()->setWake(renderUpdateCb, this);
	hal_info("GLFB::%s: libmpv render context ready (%s)\n", __func__, wl ? "wayland display" : x11 ? "x11 display" : drm.render_fd >= 0 ? "drm render node" : "no native display");
	if (mPlaneOK)
		hal_info("GLFB::%s: DRM PRIME video goes to the %s plane of CRTC %d, the window is above it\n", __func__, mVideoPlane ? "video" : "primary", drm.crtc_id);
	return true;
}

/* The CRTC and connector of the display, which SDL does not tell: the
 * connected connector and the CRTC its encoder drives. */
bool GLFbPC::setupPlane(void *params)
{
	mpv_opengl_drm_params_v2 *drm = (mpv_opengl_drm_params_v2 *)params;
	SDL_PropertiesID props = SDL_GetWindowProperties(mWindow);
	int fd = (int)SDL_GetNumberProperty(props, SDL_PROP_WINDOW_KMSDRM_DRM_FD_NUMBER, -1);
	if (fd < 0)
		return false;

	int crtc = -1, connector = -1;
	drmModeRes *res = drmModeGetResources(fd);
	for (int i = 0; res && i < res->count_connectors && crtc < 0; i++)
	{
		drmModeConnector *c = drmModeGetConnector(fd, res->connectors[i]);
		if (!c)
			continue;
		if (c->connection == DRM_MODE_CONNECTED && (c->encoder_id || c->count_encoders))
		{
			/* before SDL's first frame nothing is lit yet: the CRTC it will take */
			drmModeEncoder *e = drmModeGetEncoder(fd, c->encoder_id ? c->encoder_id : c->encoders[0]);
			if (e && e->crtc_id)
				crtc = e->crtc_id;
			for (int k = 0; e && crtc < 0 && k < res->count_crtcs; k++)
				if (e->possible_crtcs & (1 << k))
					crtc = res->crtcs[k];
			if (crtc >= 0)
				connector = c->connector_id;
			drmModeFreeEncoder(e);
		}
		drmModeFreeConnector(c);
	}
	drmModeFreeResources(res);
	if (crtc < 0)
	{
		hal_info("GLFB::%s: no active CRTC, the video stays in GL\n", __func__);
		return false;
	}

	cMpvEngine *engine = cMpvEngine::getInstance();
	if (!engine)
		return false;
	/* only the overlay interop: the frames are never drawn by the GPU */
	engine->setString("gpu-hwdec-interop", haveStatelessDecoder() ? "v4l2request-overlay" : DRMPRIME_OVERLAY_INTEROP);
	engine->setString("drm-drmprime-video-plane", mVideoPlane ? "overlay" : "primary");
	engine->setString("drm-draw-plane", mVideoPlane ? "primary" : "overlay");

	/* a plane that bobs interlaced frames itself is told about them */
	mDeintProp = 0;
	drmModeObjectProperties *pr = mVideoPlane ? drmModeObjectGetProperties(fd, mVideoPlane, DRM_MODE_OBJECT_PLANE) : NULL;
	for (uint32_t i = 0; pr && i < pr->count_props; i++)
	{
		drmModePropertyRes *r = drmModeGetProperty(fd, pr->props[i]);
		if (r && !strcmp(r->name, "deinterlace"))
		{
			mDeintProp = r->prop_id;
			for (int e = 0; e < r->count_enums; e++)
			{
				if (!strcmp(r->enums[e].name, "off"))
					mDeintValue[0] = r->enums[e].value;
				else if (!strcmp(r->enums[e].name, "top first"))
					mDeintValue[1] = r->enums[e].value;
				else if (!strcmp(r->enums[e].name, "bottom first"))
					mDeintValue[2] = r->enums[e].value;
			}
		}
		drmModeFreeProperty(r);
	}
	drmModeFreeObjectProperties(pr);

	/* the picture in picture is put on its plane property by property */
	static const char *const pip_props[10] = {
		"FB_ID", "CRTC_ID", "SRC_X", "SRC_Y", "SRC_W", "SRC_H",
		"CRTC_X", "CRTC_Y", "CRTC_W", "CRTC_H"
	};
	memset(mPipProp, 0, sizeof(mPipProp));
	pr = mPipPlane ? drmModeObjectGetProperties(fd, mPipPlane, DRM_MODE_OBJECT_PLANE) : NULL;
	for (uint32_t i = 0; pr && i < pr->count_props; i++)
	{
		drmModePropertyRes *r = drmModeGetProperty(fd, pr->props[i]);
		for (int k = 0; r && k < 10; k++)
			if (!strcmp(r->name, pip_props[k]))
				mPipProp[k] = r->prop_id;
		drmModeFreeProperty(r);
	}
	drmModeFreeObjectProperties(pr);
	for (int k = 0; mPipPlane && k < 10; k++)
		if (!mPipProp[k])
			mPipPlane = 0;
	mPipCrtc = crtc;

	mDrmFd = fd;
	drm->fd = fd;
	drm->crtc_id = crtc;
	drm->connector_id = connector;
	drm->atomic_request_ptr = &mPlaneReq;
	return true;
}

/* mpv puts the frame on the plane by adding to our atomic request, which
 * is committed here; the GPU does no more than clear the target. The
 * target has the size of the window: mpv places the picture on the plane
 * where it would draw it there. */
bool GLFbPC::renderPlane(cMpvEngine *engine)
{
	int w = mWinW > 0 ? mWinW : 1, h = mWinH > 0 ? mWinH : 1;
	/* mpv clears the target on every frame although nothing of it is shown;
	 * a window-sized one cost a full-screen GPU job with each OSD swap */
	if (!mPlaneFbo)
	{
		unsigned char px[4] = { 0, 0, 0, 0 };
		glGenFramebuffers(1, &mPlaneFbo);
		glGenTextures(1, &mPlaneTex);
		glBindTexture(GL_TEXTURE_2D, mPlaneTex);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
		glBindFramebuffer(GL_FRAMEBUFFER, mPlaneFbo);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, mPlaneTex, 0);
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
	}
	planeMargins(engine);

	mPlaneReq = drmModeAtomicAlloc();
	/* mpv places the plane in the target's coordinates, and the plane is
	 * placed in the display mode's: a window that its own plane scales up
	 * is smaller than that */
	mpv_opengl_fbo fbo = { (int)mPlaneFbo, mModeW > 0 ? mModeW : w, mModeH > 0 ? mModeH : h, 0 };
	/* the subtitle belongs to this frame or to one of the next */
	unsigned changes = engine->subtitleChanges();
	if (changes != mSubSeen)
	{
		mSubSeen = changes;
		mSubFrames = 3;
	}
	bool subtitles = false;
	if (mSubFrames > 0)
	{
		mSubFrames--;
		subtitles = engine->subtitleShown() && subtitleTarget(fbo.w, fbo.h);
		if (subtitles)
			fbo.fbo = mSubFbo;
		if (subtitles || mSubShown)
		{
			mPlaneRedraw = std::max(mPlaneRedraw, 1);
			mState.blit = true;
		}
		mSubShown = subtitles;
	}
	/* mpv would wait for the frame's time and the commit for the vblank
	 * after it, a frame late; the vblank alone keeps the time */
	int block = 0;
	mpv_render_param params[3];
	params[0].type = MPV_RENDER_PARAM_OPENGL_FBO;
	params[0].data = &fbo;
	params[1].type = MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME;
	params[1].data = &block;
	params[2].type = MPV_RENDER_PARAM_INVALID;
	params[2].data = NULL;
	glDisable(GL_BLEND);
	int r = mpv_render_context_render(mRender, params);
	restoreGLState();
	if (mDeintProp && mPlaneReq)
	{
		cMpvEngine::VideoParams vp = engine->getVideoParams();
		drmModeAtomicAddProperty(mPlaneReq, mVideoPlane, mDeintProp, mDeintValue[!vp.interlaced ? 0 : vp.tff ? 1 : 2]);
	}
	if (r >= 0)
	{
		pipPlane();
		mPipServed = true;
		mPipServedNs = SDL_GetTicksNS();
	}
	/* The commit waits for the flip, which paces the frames to the display
	 * and lets the swap that is reported next to mpv be the real one. */
	int c = (r >= 0 && mPlaneReq) ? drmModeAtomicCommit(mDrmFd, mPlaneReq, 0, NULL) : -1;
	pipCommitted(c >= 0);
	if (mPlaneReq)
		drmModeAtomicFree(mPlaneReq);
	mPlaneReq = NULL;
	static bool warned = false;
	if (c < 0 && !warned)
	{
		warned = true;
		hal_info("GLFB::%s: render %d, commit %d: %m\n", __func__, r, c);
	}
	return r >= 0;
}

/* A decoded frame on the PIP plane: its buffers stay the decoder's, the
 * framebuffer only points at them. */
uint32_t GLFbPC::pipImport(AVFrame *f)
{
	const AVDRMFrameDescriptor *d = (const AVDRMFrameDescriptor *)f->data[0];
	if (!d || d->nb_objects < 1 || d->nb_objects > 4 || d->nb_layers < 1)
		return 0;
	uint32_t bo[4] = { 0 }, handles[4] = { 0 }, pitches[4] = { 0 }, offsets[4] = { 0 };
	uint64_t mods[4] = { 0 };
	uint32_t fb = 0, format;
	int n = 0;
	bool ok = true;
	for (int i = 0; i < d->nb_objects && ok; i++)
		ok = drmPrimeFDToHandle(mDrmFd, d->objects[i].fd, &bo[i]) == 0;
	/* NV12 as one layer of two planes, or as an R8 and a GR88 layer */
	format = d->nb_layers == 1 ? d->layers[0].format : DRM_FORMAT_NV12;
	for (int l = 0; l < d->nb_layers && ok; l++)
		for (int p = 0; p < d->layers[l].nb_planes && n < 4; p++, n++)
		{
			const AVDRMPlaneDescriptor *pl = &d->layers[l].planes[p];
			handles[n] = bo[pl->object_index];
			pitches[n] = pl->pitch;
			offsets[n] = pl->offset;
			mods[n] = d->objects[pl->object_index].format_modifier;
		}
	if (ok && format == DRM_FORMAT_NV12 && n == 2)
	{
		bool linear = mods[0] == DRM_FORMAT_MOD_LINEAR || mods[0] == DRM_FORMAT_MOD_INVALID;
		if (linear)
			ok = drmModeAddFB2(mDrmFd, f->width, f->height, format, handles, pitches, offsets, &fb, 0) == 0;
		else
			ok = drmModeAddFB2WithModifiers(mDrmFd, f->width, f->height, format, handles, pitches, offsets, mods, &fb, DRM_MODE_FB_MODIFIERS) == 0;
	}
	else
		ok = false;
	/* the framebuffer holds the buffers, the handles are not needed any more */
	for (int i = 0; i < d->nb_objects; i++)
		if (bo[i])
		{
			struct drm_gem_close gc = { bo[i], 0 };
			drmIoctl(mDrmFd, DRM_IOCTL_GEM_CLOSE, &gc);
		}
	static bool warned = false;
	if (!ok && !warned)
	{
		warned = true;
		hal_info("GLFB::%s: a PIP frame of format %08x in %d planes cannot go on the plane: %m\n", __func__, format, n);
	}
	return ok ? fb : 0;
}

void GLFbPC::pipRelease(PipFb &p)
{
	if (p.fb)
		drmModeRmFB(mDrmFd, p.fb);
	if (p.frame)
		av_frame_free(&p.frame);
	p.fb = 0;
	p.frame = NULL;
}

/* adds what changes on the PIP plane to the request that is committed next */
void GLFbPC::pipPlane()
{
	mPipSet = mPipOff = false;
	mPipNext.fb = 0;
	mPipNext.frame = NULL;
	if (!mPipPlane || !mPlaneReq)
		return;
	cPip::Window w = cPip::getInstance()->window();
	if (!w.on)
	{
		if (mPipShown.fb)
		{
			drmModeAtomicAddProperty(mPlaneReq, mPipPlane, mPipProp[0], 0);
			drmModeAtomicAddProperty(mPlaneReq, mPipPlane, mPipProp[1], 0);
			mPipSet = mPipOff = true;
		}
		return;
	}
	AVFrame *f = cPip::getInstance()->takeFrame();
	if (f)
	{
		mPipNext.fb = pipImport(f);
		if (mPipNext.fb)
			mPipNext.frame = f;
		else
			av_frame_free(&f);
	}
	const PipFb &show = mPipNext.fb ? mPipNext : mPipShown;
	bool moved = w.x != mPipWin[0] || w.y != mPipWin[1] || w.w != mPipWin[2] || w.h != mPipWin[3];
	if (!show.fb || (!mPipNext.fb && !moved))
		return;
	AVFrame *src = show.frame;
	int sx = src->crop_left, sy = src->crop_top;
	int sw = src->width - src->crop_left - src->crop_right;
	int sh = src->height - src->crop_top - src->crop_bottom;
	int mw = mModeW > 0 ? mModeW : mWinW, mh = mModeH > 0 ? mModeH : mWinH;
	uint64_t v[10] = {
		show.fb, mPipCrtc,
		(uint64_t)sx << 16, (uint64_t)sy << 16, (uint64_t)sw << 16, (uint64_t)sh << 16,
		(uint64_t)(int64_t)lround(w.x * mw), (uint64_t)(int64_t)lround(w.y * mh),
		(uint64_t)std::max(2L, lround(w.w * mw)), (uint64_t)std::max(2L, lround(w.h * mh))
	};
	for (int k = 0; k < 10; k++)
		drmModeAtomicAddProperty(mPlaneReq, mPipPlane, mPipProp[k], v[k]);
	mPipWin[0] = w.x;
	mPipWin[1] = w.y;
	mPipWin[2] = w.w;
	mPipWin[3] = w.h;
	mPipSet = true;
}

/* once the commit is through, the frame it replaced is no longer read */
void GLFbPC::pipCommitted(bool ok)
{
	if (!mPipSet)
		return;
	mPipSet = false;
	if (!ok)
	{
		pipRelease(mPipNext);
		if (!mPipOff)
			mPipWin[2] = -1; /* placed again with the next frame */
		return;
	}
	if (mPipOff)
	{
		pipRelease(mPipShown);
		memset(mPipWin, 0, sizeof(mPipWin));
	}
	else if (mPipNext.fb)
	{
		pipRelease(mPipShown);
		mPipShown = mPipNext;
		mPipNext.fb = 0;
		mPipNext.frame = NULL;
	}
}

/* a commit of the PIP plane alone, where no video frame took it along */
void GLFbPC::pipOnly()
{
	if (!mPipPlane || mDrmFd < 0 || mPlaneReq)
		return;
	mPlaneReq = drmModeAtomicAlloc();
	pipPlane();
	bool ok = mPipSet && drmModeAtomicCommit(mDrmFd, mPlaneReq, 0, NULL) == 0;
	pipCommitted(ok);
	drmModeAtomicFree(mPlaneReq);
	mPlaneReq = NULL;
}

/* the picture in the menus: what the GL quad got as position, mpv gets as
 * the room it leaves around the video */
void GLFbPC::planeMargins(cMpvEngine *engine)
{
	double m[4] = { 0, 0, 0, 0 };
	if (videoDecoder && videoDecoder->pig_x >= 0 && videoDecoder->pig_y >= 0 &&
	    videoDecoder->pig_w > 0 && videoDecoder->pig_h > 0 && mOsdW > 0 && mOsdH > 0)
	{
		/* the OSD's part of the window */
		double ox = mWinW > 0 ? (double)mViewX / mWinW : 0, ow = mWinW > 0 ? (double)*mX / mWinW : 1;
		double oy = mWinH > 0 ? (double)mViewY / mWinH : 0, oh = mWinH > 0 ? (double)*mY / mWinH : 1;
		m[0] = ox + ow * videoDecoder->pig_x / mOsdW;
		m[1] = oy + oh * videoDecoder->pig_y / mOsdH;
		m[2] = 1.0 - ox - ow * (videoDecoder->pig_x + videoDecoder->pig_w) / mOsdW;
		m[3] = 1.0 - oy - oh * (videoDecoder->pig_y + videoDecoder->pig_h) / mOsdH;
		for (int i = 0; i < 4; i++)
			m[i] = m[i] < 0 ? 0 : (m[i] > 1 ? 1 : m[i]);
	}
	if (engine && memcmp(m, mMargins, sizeof(m)))
	{
		memcpy(mMargins, m, sizeof(m));
		engine->setVideoMargins(m[0], m[1], m[2], m[3]);
	}

	/* the 4:3 modes, as the GL quad does them: letterbox shows all of the
	 * picture, panscan fills the window, 14:9 goes half the way, and
	 * "none" stretches it to the window */
	double fit[2] = { 0, 0 };
	if (m[0] > 0 || m[1] > 0 || m[2] > 0 || m[3] > 0)
	{
		/* the picture in the menus fills its box, as a box with a video
		 * scaler does it */
		double w = (1.0 - m[0] - m[2]) * mWinW, h = (1.0 - m[1] - m[3]) * mWinH;
		if (w > 0 && h > 0)
			fit[1] = w / h;
	}
	else switch (mCrop)
	{
		case DISPLAY_AR_MODE_PANSCAN:
			fit[0] = 1.0;
			break;
		case DISPLAY_AR_MODE_PANSCAN2:
			fit[0] = 0.5;
			break;
		case DISPLAY_AR_MODE_NONE:
			fit[1] = av_q2d(mOA);
			break;
		default:
			break;
	}
	if (fit[1] == 0 && mPar != 1.0 && mDar > 0)
		fit[1] = mDar / mPar;
	setVideoFit(engine, fit);
}

void GLFbPC::setVideoFit(cMpvEngine *engine, const double fit[2])
{
	if (engine && memcmp(fit, mFit, sizeof(mFit)))
	{
		memcpy(mFit, fit, sizeof(mFit));
		engine->setVideoFit(fit[0], fit[1]);
	}
}

void GLFbPC::teardownRender()
{
	if (mRender)
	{
		mpv_render_context_set_update_callback(mRender, NULL, NULL);
		mpv_render_context_free(mRender);
		mRender = NULL;
	}
	if (mRenderFd >= 0)
		close(mRenderFd);
	mRenderFd = -1;
	if (mVideoFbo)
		glDeleteFramebuffers(1, &mVideoFbo);
	if (mVideoTex)
		glDeleteTextures(1, &mVideoTex);
	mVideoFbo = mVideoTex = 0;
	mVideoValid = false;
}

void GLFbPC::renderVideo(const cMpvEngine::VideoParams &vp)
{
	if (!mVideoFbo || vp.w != mVideoW || vp.h != mVideoH)
	{
		if (!mVideoFbo)
			glGenFramebuffers(1, &mVideoFbo);
		if (!mVideoTex)
			glGenTextures(1, &mVideoTex);
		glBindTexture(GL_TEXTURE_2D, mVideoTex);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, vp.w, vp.h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		glBindFramebuffer(GL_FRAMEBUFFER, mVideoFbo);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, mVideoTex, 0);
		GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		if (status != GL_FRAMEBUFFER_COMPLETE)
		{
			hal_info("GLFB::%s: video FBO %dx%d incomplete: 0x%04x\n", __func__, vp.w, vp.h, status);
			return;
		}
		mVideoW = vp.w;
		mVideoH = vp.h;
		hal_info("GLFB::%s: video FBO %dx%d\n", __func__, vp.w, vp.h);
	}
	mpv_opengl_fbo fbo = { (int)mVideoFbo, mVideoW, mVideoH, 0 };
	int flip = 0;
	mpv_render_param params[3];
	params[0].type = MPV_RENDER_PARAM_OPENGL_FBO;
	params[0].data = &fbo;
	params[1].type = MPV_RENDER_PARAM_FLIP_Y;
	params[1].data = &flip;
	params[2].type = MPV_RENDER_PARAM_INVALID;
	params[2].data = NULL;
	/* mpv expects the state a fresh context has, and would blend its
	 * picture with what is there already */
	glDisable(GL_BLEND);
	int r = mpv_render_context_render(mRender, params);
	if (r < 0)
		hal_debug("GLFB::%s: mpv_render_context_render: %s\n", __func__, mpv_error_string(r));
	else
	{
		mVideoValid = true;
		mTexStale = false;
	}
	restoreGLState();
}

/* mpv uses our GL context for its own objects and leaves its state behind */
void GLFbPC::restoreGLState()
{
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	mState.prog = -1;
	useProgram(true);
	glActiveTexture(GL_TEXTURE0);
	glBindBuffer(GL_ARRAY_BUFFER, 0);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
	glDisable(GL_SCISSOR_TEST);
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_CULL_FACE);
	glDisable(GL_STENCIL_TEST);
	glEnable(GL_BLEND);
	/* the alpha that ends up in the window counts where the video plane
	 * below it shows; this keeps it right, premultiplied */
	glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
	glBlendEquation(GL_FUNC_ADD);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
	glClearColor(0.0, 0.0, 0.0, 1.0);
}

/* swap: the one for the BGRA buffers of the CPU, else the one that leaves the
 * colours as they are */
void GLFbPC::useProgram(bool swap)
{
	if (mState.prog == (int)swap)
		return;
	mState.prog = swap;
	glUseProgram(mState.program[swap]);
}

void GLFbPC::drawSquare(float size, float x_factor)
{
	GLfloat vertices[] =
	{
		 1.0f,  1.0f,
		-1.0f,  1.0f,
		-1.0f, -1.0f,
		 1.0f, -1.0f,
	};

	static const GLfloat texcoords[] =
	{
		1.0, 0.0,
		0.0, 0.0,
		0.0, 1.0,
		1.0, 1.0,
	};
	if (x_factor > -99.0) /* x_factor == -100 => OSD */
	{
		if (videoDecoder &&
			videoDecoder->pig_x >= 0 && videoDecoder->pig_y >= 0 &&
			videoDecoder->pig_w > 0 && videoDecoder->pig_h > 0)
		{
			/* these calculations even consider cropping and panscan mode
			 * maybe this could be done with some clever opengl tricks? */
			double w2 = (double)mState.width * 0.5l;
			double h2 = (double)mState.height * 0.5l;
			double x = (double)(videoDecoder->pig_x - w2) / w2 / x_factor / size;
			double y = (double)(h2 - videoDecoder->pig_y) / h2 / size;
			double w = (double)videoDecoder->pig_w / w2;
			double h = (double)videoDecoder->pig_h / h2;
			x += ((1.0l - x_factor * size) / 2.0l) * w / x_factor / size;
			y += ((size - 1.0l) / 2.0l) * h / size;
			vertices[0] = x + w; /* top right x */
			vertices[1] = y; /* top right y */
			vertices[2] = x; /* top left x */
			vertices[3] = y; /* top left y */
			vertices[4] = x; /* bottom left x */
			vertices[5] = y - h; /* bottom left y */
			vertices[6] = vertices[0]; /* bottom right x */
			vertices[7] = vertices[5]; /* bottom right y */
		}
	}
	else
		x_factor = 1.0; /* OSD */

	glUniform2f(mState.u_scale[mState.prog], size * x_factor, size);
	glUniform1f(mState.u_xproj[mState.prog], mState.xproj);
	glEnableVertexAttribArray(mState.a_pos);
	glEnableVertexAttribArray(mState.a_tex);
	glVertexAttribPointer(mState.a_pos, 2, GL_FLOAT, GL_FALSE, 0, vertices);
	glVertexAttribPointer(mState.a_tex, 2, GL_FLOAT, GL_FALSE, 0, texcoords);
	glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
	glDisableVertexAttribArray(mState.a_pos);
	glDisableVertexAttribArray(mState.a_tex);
}


/* The texture gets the rows that show something now or did so at the last
 * blit, and the row on either side that a linear sample at the edge blends
 * with. The rows left out are transparent in the buffer and were so when
 * they were uploaded last, and only ever get sampled next to other such
 * rows: they are never seen. */
void GLFbPC::bltOSDBuffer(const int *box)
{
	int scan[4];
	if (!box)
	{
		osdScan(scan);
		box = scan;
	}
	int y0 = 0, y1 = mOsdH;
	if (!mOsdFull)
	{
		y0 = mOsdH;
		y1 = 0;
		if (box[3] > box[1])
		{
			y0 = box[1] - 1;
			y1 = box[3] + 1;
		}
		if (mOsdBox[3] > mOsdBox[1])
		{
			y0 = std::min(y0, mOsdBox[1] - 1);
			y1 = std::max(y1, mOsdBox[3] + 1);
		}
		y0 = std::max(y0, 0);
		y1 = std::min(y1, mOsdH);
	}
	mOsdFull = false;
	memcpy(mOsdBox, box, sizeof(mOsdBox));
	if (y1 <= y0)
		return;
	uploadOSD(0, y0, mOsdW, y1);
}

/* The part of the buffer in x0, y0 to x1, y1 into the texture. GLES2 takes
 * whole rows only, GL_EXT_unpack_subimage a part of them. */
void GLFbPC::uploadOSD(int x0, int y0, int x1, int y1)
{
	std::lock_guard<std::mutex> lock(mUploadLock);
	glBindTexture(GL_TEXTURE_2D, mState.osdtex);
	if (!mUnpackRow)
	{
		x0 = 0;
		x1 = mOsdW;
	}
	else
		glPixelStorei(GL_UNPACK_ROW_LENGTH_EXT, mOsdW);
	glTexSubImage2D(GL_TEXTURE_2D, 0, x0, y0, x1 - x0, y1 - y0, GL_RGBA, GL_UNSIGNED_BYTE,
			osd_buf->data() + ((size_t)y0 * mOsdW + x0) * 4);
	if (mUnpackRow)
		glPixelStorei(GL_UNPACK_ROW_LENGTH_EXT, 0);
}

/* What blit() was told has changed since the last call; false when that is
 * not known and the whole buffer has to be looked at */
bool GLFbPC::takeDamage(int rect[4])
{
	std::lock_guard<std::mutex> lock(mDamageLock);
	const bool known = !mDamageAll && !mOsdFull;
	memcpy(rect, mDamage, sizeof(mDamage));
	memset(mDamage, 0, sizeof(mDamage));
	mDamageAll = false;
	mDimTaken = mDimBlit;
	mFadeTaken = mFadeBlit;
	return known;
}

/* Only the part that has changed goes into the texture; what the OSD shows
 * grows by it, and shrinks again at the next blit that scans. */
void GLFbPC::bltOSDDamage(const int *rect)
{
	const int x0 = std::max(rect[0], 0), y0 = std::max(rect[1], 0);
	const int x1 = std::min(rect[2], mOsdW), y1 = std::min(rect[3], mOsdH);
	if (x1 <= x0 || y1 <= y0)
		return;
	uploadOSD(x0, y0, x1, y1);
	if (mOsdBox[2] <= mOsdBox[0] || mOsdBox[3] <= mOsdBox[1])
	{
		mOsdBox[0] = x0;
		mOsdBox[1] = y0;
		mOsdBox[2] = x1;
		mOsdBox[3] = y1;
		return;
	}
	mOsdBox[0] = std::min(mOsdBox[0], x0);
	mOsdBox[1] = std::min(mOsdBox[1], y0);
	mOsdBox[2] = std::max(mOsdBox[2], x1);
	mOsdBox[3] = std::max(mOsdBox[3], y1);
}

/* Without a desktop the picture of a boot splash stays up until the first swap,
 * so an empty window does not take its place. */
void GLFbPC::swapWindow()
{
	if (!mShown)
	{
		const char *driver = SDL_GetCurrentVideoDriver();
		mShown = !driver || strcmp(driver, "kmsdrm") || SDL_GetTicks() > 10000 || mVideoValid || mStillShown;
		if (!mShown)
		{
			int box[4];
			osdScan(box);
			mShown = box[2] > box[0];
		}
		if (!mShown)
			return;
	}
	SDL_GL_SwapWindow(mWindow);
}

/* One pass over the OSD. box: where it shows anything at all - nothing else
 * of it has to be drawn, and while a programme is watched that is mostly
 * nothing. The sum is cheap enough for a few times a second, and an
 * unchanged OSD has the same one. */
uint64_t GLFbPC::osdScan(int box[4])
{
	const uint32_t *p = (const uint32_t *)osd_buf->data();
	const int w = mOsdW, h = mOsdH;
	int x0 = w, x1 = -1, y0 = h, y1 = -1;
	uint64_t a = 0, b = 0, i = 0;
	for (int y = 0; y < h; y++, p += w)
	{
		uint32_t any = 0;
		for (int x = 0; x < w; x++, i++)
		{
			const uint64_t v = p[x];
			a += v;
			b ^= v + i;
			any |= p[x];
		}
		if (!(any & 0xff000000))
			continue;
		/* the row is in the cache now, finding its ends is cheap; neutrino
		 * draws into it meanwhile, so the search stays inside the row */
		int l = 0;
		while (l < w && !(p[l] & 0xff000000))
			l++;
		if (l == w)
			continue;
		int r = w - 1;
		while (r > l && !(p[r] & 0xff000000))
			r--;
		if (l < x0)
			x0 = l;
		if (r > x1)
			x1 = r;
		if (y < y0)
			y0 = y;
		y1 = y;
	}
	box[0] = x0;
	box[1] = y0;
	box[2] = x1 + 1;
	box[3] = y1 + 1;
	return a ^ (b << 1) ^ i;
}

/* box in OSD pixels to where it is in the window, in GL's coordinates (y up),
 * with a margin for the linear sampling at its edges */
void GLFbPC::osdToWindow(const int box[4], int win[4])
{
	const float half = *mX / 2.0f;
	const float u0 = (float)box[0] / mOsdW, u1 = (float)box[2] / mOsdW;
	const float v0 = (float)box[1] / mOsdH, v1 = (float)box[3] / mOsdH;
	win[0] = std::max(0, mViewX + (int)(half * (1.0f + mState.xproj * (2.0f * u0 - 1.0f))) - 2);
	win[2] = mViewX + (int)(half * (1.0f + mState.xproj * (2.0f * u1 - 1.0f))) + 3;
	win[1] = std::max(0, mViewY + (int)(*mY * (1.0f - v1)) - 2);
	win[3] = mViewY + (int)(*mY * (1.0f - v0)) + 3;
}

/* With buffer age and partial update, the part of the window this frame has
 * to draw: the OSD box that changed, and what the frames since the buffer
 * was last drawn into have changed. false when the whole window has to be
 * drawn, as always without a box. Each frame is remembered either way. */
bool GLFbPC::damageRegion(const int *box, int clip[4])
{
	int win[4] = { 0, 0, 0, 0 };
	if (box)
		osdToWindow(box, win);
	bool ok = false;
	EGLDisplay dpy = SDL_EGL_GetCurrentDisplay();
	/* the window's: SDL does not give it out on KMS */
	EGLSurface surf = mEglCurrentSurface ? mEglCurrentSurface(EGL_DRAW) : NULL;
	EGLint age = 0;
	if (box && mEglSetDamageRegion && dpy && surf && mEglQuerySurface(dpy, surf, EGL_BUFFER_AGE_EXT, &age) &&
	    age >= 1 && age <= (EGLint)(sizeof(mDrawn) / sizeof(mDrawn[0])) + 1)
	{
		memcpy(clip, win, sizeof(win));
		ok = true;
		for (int i = 0; i < age - 1 && ok; i++)
		{
			/* nothing remembered: what the buffer holds is not known */
			ok = mDrawn[i][2] > mDrawn[i][0];
			clip[0] = std::min(clip[0], mDrawn[i][0]);
			clip[1] = std::min(clip[1], mDrawn[i][1]);
			clip[2] = std::max(clip[2], mDrawn[i][2]);
			clip[3] = std::max(clip[3], mDrawn[i][3]);
		}
		EGLint rect[4] = { clip[0], clip[1], clip[2] - clip[0], clip[3] - clip[1] };
		ok = ok && mEglSetDamageRegion(dpy, surf, rect, 1);
	}
	/* a frame drawn whole counts as the whole window */
	if (!ok)
	{
		win[0] = 0;
		win[1] = 0;
		win[2] = mWinW;
		win[3] = mWinH;
	}
	memmove(mDrawn[1], mDrawn[0], sizeof(mDrawn) - sizeof(mDrawn[0]));
	memcpy(mDrawn[0], win, sizeof(win));
	return ok;
}

void GLFbPC::drawOSD()
{
	if (mSourceTex)
	{
		/* the other program's picture, which has its colours multiplied
		 * with its alpha already */
		glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
		useProgram(false);
		glBindTexture(GL_TEXTURE_2D, mSourceTex);
		drawSquare(1.0, -100);
		glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
		return;
	}
	if (mOsdBox[2] <= mOsdBox[0] || mOsdBox[3] <= mOsdBox[1])
		return;

	/* the quad covers the viewport, the scissor keeps the work to the part
	 * of it that shows something, and to what is drawn anew */
	int s[4];
	osdToWindow(mOsdBox, s);
	if (mClipOn)
	{
		s[0] = std::max(s[0], mClip[0]);
		s[1] = std::max(s[1], mClip[1]);
		s[2] = std::min(s[2], mClip[2]);
		s[3] = std::min(s[3], mClip[3]);
		if (s[2] <= s[0] || s[3] <= s[1])
			return;
	}
	glEnable(GL_SCISSOR_TEST);
	glScissor(s[0], s[1], s[2] - s[0], s[3] - s[1]);
	useProgram(true);
	glBindTexture(GL_TEXTURE_2D, mState.osdtex);
	if (mFade < 100)
	{
		glBlendColor(0.0, 0.0, 0.0, mFade / 100.0f);
		glBlendFunc(GL_CONSTANT_ALPHA, GL_ONE_MINUS_CONSTANT_ALPHA);
	}
	drawSquare(1.0, -100);
	if (mFade < 100)
		glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
	glDisable(GL_SCISSOR_TEST);
}

/* what mpv has drawn over the video on the plane, multiplied with its alpha */
void GLFbPC::drawSubtitles()
{
	if (!mSubShown)
		return;
	glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
	useProgram(false);
	glBindTexture(GL_TEXTURE_2D, mSubTex);
	drawSquare(1.0, -100);
	glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
}

void GLFbPC::dropSubtitles()
{
	if (mSubFbo)
		glDeleteFramebuffers(1, &mSubFbo);
	if (mSubTex)
		glDeleteTextures(1, &mSubTex);
	mSubFbo = mSubTex = 0;
	mSubShown = false;
}

bool GLFbPC::subtitleTarget(int w, int h)
{
	if (mSubFbo && w == mSubW && h == mSubH)
		return true;
	dropSubtitles();
	mSubW = w;
	mSubH = h;
	glGenFramebuffers(1, &mSubFbo);
	glGenTextures(1, &mSubTex);
	glBindTexture(GL_TEXTURE_2D, mSubTex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glBindFramebuffer(GL_FRAMEBUFFER, mSubFbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, mSubTex, 0);
	bool ok = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	if (!ok)
		dropSubtitles();
	return ok;
}

/* the video fills the viewport as it is: mpv can draw it there itself. It
 * is given the whole window and centres the picture like the viewport is. */
bool GLFbPC::directVideo(int w, int h)
{
	/* a picture smaller than the window is cheaper the other way round:
	 * mpv's conversion costs per pixel it writes, a plain copy of its
	 * result to the window much less */
	if ((int64_t)w * h < (int64_t)mWinW * mWinH)
		return false;
	if (!mRender || mVAchanged || zoom != 1.0 || xscale != 1.0 || mWinW <= 0 || mWinH <= 0)
		return false;
	if (mState.xproj < 0.999 || mState.xproj > 1.001)
		return false;
	if (av_cmp_q(mVA, mOA))
		return false;
	if (videoDecoder && videoDecoder->pig_x >= 0 && videoDecoder->pig_y >= 0 &&
	    videoDecoder->pig_w > 0 && videoDecoder->pig_h > 0)
		return false;
	return true;
}

bool GLFbPC::renderDirect()
{
	mpv_opengl_fbo fbo = { 0, mWinW, mWinH, 0 };
	int flip = 1;
	mpv_render_param params[3];
	params[0].type = MPV_RENDER_PARAM_OPENGL_FBO;
	params[0].data = &fbo;
	params[1].type = MPV_RENDER_PARAM_FLIP_Y;
	params[1].data = &flip;
	params[2].type = MPV_RENDER_PARAM_INVALID;
	params[2].data = NULL;
	/* mpv expects the state a fresh context has, and would blend its
	 * picture with what is there already */
	glDisable(GL_BLEND);
	int r = mpv_render_context_render(mRender, params);
	restoreGLState();
	glViewport(mViewX, mViewY, *mX, *mY);
	if (r < 0)
	{
		hal_debug("GLFB::%s: mpv_render_context_render: %s\n", __func__, mpv_error_string(r));
		return false;
	}
	mVideoValid = true;
	mTexStale = true;
	return true;
}

void GLFbPC::bltDisplayBuffer()
{
	if (!videoDecoder) /* cannot start yet */
		return;
	static bool warn = true;
	if (HAL_live_mpv && !videoDecoder->stillpicture)
	{
		/* this texture only ever holds a still picture then; once that is
		 * taken down, nothing of it may show up between two channels */
		if (mStillShown)
		{
			static const uint32_t black = 0xff000000;
			glBindTexture(GL_TEXTURE_2D, mState.displaytex);
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &black);
			mStillShown = false;
		}
		return;
	}
	cVideo::SWFramebuffer *buf = videoDecoder->getDecBuf();
	if (!buf)
	{
		if (warn)
			hal_info("GLFB::%s did not get a buffer...\n", __func__);
		warn = false;
		return;
	}
	warn = true;
	int w = buf->width(), h = buf->height();
	if (w == 0 || h == 0)
		return;

	AVRational a = buf->AR();
	if (a.den != 0 && a.num != 0 && av_cmp_q(a, _mVA))
	{
		_mVA = a;
		/* _mVA is the raw buffer's aspect, mVA is the real scaled output aspect */
		av_reduce(&mVA.num, &mVA.den, w * a.num, h * a.den, INT_MAX);
		mVAchanged = true;
	}

	glBindTexture(GL_TEXTURE_2D, mState.displaytex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, &(*buf)[0]);
	mStillShown = true;
	if (HAL_live_mpv)
		return; /* nothing to pace, mpv does its own A/V sync */

	/* "rate control" mechanism starts here...
	 * this implementation is pretty naive and not working too well, but
	 * better this than nothing... :-) */
	int64_t apts = 0;
	/* 18000 is the magic value for A/V sync in my libao->pulseaudio->intel_hda setup */
	int64_t vpts = buf->pts();
	if (audioDecoder)
		apts = audioDecoder->getPts();
	/* skip A/V sync if PTS is invalid (AV_NOPTS_VALUE = INT64_MIN or
	   any negative value) or audio hasn't started yet (apts == 0) -
	   use frame rate based timing instead */
	if (vpts < 0 || apts <= 0)
	{
		int rate, dummy1, dummy2;
		videoDecoder->getPictureInfo(dummy1, dummy2, rate);
		if (rate > 0)
			sleep_us = 1000000 / rate;
		else
			sleep_us = 40000; /* ~25fps fallback */
	}
	else
	{
		vpts += 18000;
		if (apts != last_apts)
		{
			int rate, dummy1, dummy2;
			if (apts < vpts)
				sleep_us = (sleep_us * 2 + (vpts - apts) * 10 / 9) / 3;
			else if (sleep_us > 1000)
				sleep_us -= 1000;
			last_apts = apts;
			videoDecoder->getPictureInfo(dummy1, dummy2, rate);
			if (rate > 0)
				rate = 1000000 / rate; /* limit to frame rate */
			else
				rate = 40000; /* ~25fps fallback */
			if (sleep_us > rate)
				sleep_us = rate;
			else if (sleep_us < 1)
				sleep_us = 1;
		}
	}
	/* drain buffer when it's filling up - reduce sleep to prevent
	   overflow and the stuttering/freezing it causes */
	if (videoDecoder->buf_num > VDEC_MAXBUFS / 2)
		sleep_us /= 2;
	const double av_diff = ((double)buf->pts() - (double)apts) / 90000.0;
	hal_debug("vpts: 0x%" PRIx64 " apts: 0x%" PRIx64 " diff: %6.3f sleep_us %d buf %d\n",
		  buf->pts(), apts, av_diff, sleep_us, videoDecoder->buf_num);
}
