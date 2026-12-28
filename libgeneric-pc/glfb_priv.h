/*
    Copyright 2010 Carsten Juttner <carjay@gmx.net>
    Copyright 2012,2013,2016 Stefan Seyfried <seife@tuxboxcvs.slipkontur.de>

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

    ********************************************************************
    private stuff of the GLFB thread that is only used inside libstb-hal
    and not exposed to the application.
*/

#ifndef __glfb_priv__
#define __glfb_priv__
#include <stdint.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <OpenThreads/Mutex>
#include <vector>
#include <map>
#include <SDL3/SDL.h>
#include <SDL3/SDL_egl.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <linux/fb.h> /* for screeninfo etc. */
#include "glfb.h"
#include "mpv_player.h"
struct mpv_render_context;
extern "C" {
#include <libavutil/rational.h>
}

class GLFbPC
{
	public:
		GLFbPC(int x, int y, std::vector<unsigned char> &buf);
		~GLFbPC();
		std::vector<unsigned char> *getOSDBuffer()
		{
			return osd_buf; /* pointer to OSD bounce buffer */
		}
		/* the source's picture as the OSD has its own, for a screenshot;
		 * false while the OSD is shown */
		bool grabSource(std::vector<unsigned char> &pixels, int &width, int &height);
		int getOSDWidth()
		{
			return mState.width;
		}
		int getOSDHeight()
		{
			return mState.height;
		}
		void blit(const int *rect)
		{
			{
				std::lock_guard<std::mutex> lock(mDamageLock);
				if (!rect)
					mDamageAll = true;
				else if (rect[2] > rect[0] && rect[3] > rect[1])
				{
					if (mDamage[2] <= mDamage[0] || mDamage[3] <= mDamage[1])
						memcpy(mDamage, rect, sizeof(mDamage));
					else
					{
						mDamage[0] = std::min(mDamage[0], rect[0]);
						mDamage[1] = std::min(mDamage[1], rect[1]);
						mDamage[2] = std::max(mDamage[2], rect[2]);
						mDamage[3] = std::max(mDamage[3], rect[3]);
					}
				}
				mDimBlit = mDimWant.load();
				mFadeBlit = mFadeWant.load();
			}
			mState.blit = true;
			wake();
		};
		/* the TV's media pipeline plays on the plane below the window:
		 * the window is cleared transparent and only the OSD drawn */
		void setExternalVideo(bool on)
		{
			mExternalVideo = on;
			mState.blit = true;
			wake();
		};
		fb_var_screeninfo getScreenInfo()
		{
			return si;
		}
		bool setOSDResolution(int x, int y);
		/* the mode of the display, where the window owns it */
		void setDisplayMode(int w, int h, float rate);
		/* the window leaves the desktop in standby and comes back on wakeup */
		void setHidden(bool hidden);
		/* stretched: the screen shows the whole signal at this aspect
		 * ratio, as a 21:9 TV does with a 16:9 mode */
		void setOutputFormat(AVRational a, int h, int c, bool stretched = false)
		{
			mReInitLock.lock();
			mOA = a;
			mScreenAR = stretched ? a : av_make_q(0, 1);
			*mY = h;
			mCrop = c;
			mReInit = true;
			mReInitLock.unlock();
		}
		/* just make everything public for simplicity - this is only used inside libstb-hal anyway
		private:
		*/
		fb_var_screeninfo si;
		int *mX;
		int *mY;
		int _mX[2]; /* output window size */
		int _mY[2]; /* [0] = normal, [1] = fullscreen */
		AVRational mOA; /* output window aspect ratio */
		AVRational mVA; /* video aspect ratio */
		AVRational mScreenAR; /* aspect ratio of a screen that stretches the window */
		double mPar; /* width of a window pixel on that screen */
		AVRational _mVA; /* for detecting changes in mVA */
		bool mVAchanged;
		float zoom; /* for cropping */
		float xscale; /* and aspect ratio */
		int mCrop; /* DISPLAY_AR_MODE */

		bool mFullscreen; /* fullscreen? */
		bool mQuitSent = false; /* the shutdown is on its way */
		bool mReInit; /* setup things for GL */
		OpenThreads::Mutex mReInitLock;
		std::atomic<bool> mShutDown; /* if set main loop is left */
		std::atomic<bool> mInitDone; /* condition predicate */
		std::atomic<bool> mHideReq; /* setHidden(): the window is wanted hidden */
		std::atomic<bool> mHidden; /* the window is hidden */
		/* the flags above and the suspend flags change under this mutex, the
		 * condition tells the waiting thread */
		std::mutex mStateMutex;
		std::condition_variable mStateCond;
		std::mutex mWakeMutex;
		std::condition_variable mWakeCond;
		bool mWoken = false; /* an event waits, see wake() */

		std::vector<unsigned char> *osd_buf; /* silly bounce buffer */

		std::map<SDL_Keycode, int> mKeyMap;
		std::map<Uint16, int> mRawKeyMap; /* evdev codes of keys SDL has no keycode for */
		SDL_Window *mWindow;
		SDL_GLContext mContext;
		uint32_t mUserEvent; /* wakes the GL thread: blit() and mpv frames */
		int mViewX; /* viewport offset in fullscreen mode */
		int mViewY;
		mpv_render_context *mRender;
		GLuint mVideoFbo; /* mpv renders the video into this FBO ... */
		GLuint mVideoTex; /* ... whose texture is drawn below the OSD */
		int mVideoW;
		int mVideoH;
		bool mVideoValid; /* mpv has drawn a frame since the last video-params change */
		bool mFramePending;
		int input_fd;
		std::atomic<int> mTermFd;
		bool mTermSkipText; /* the character of a key with Ctrl or Alt went out already */
		int64_t last_apts;
		void run();

		void render(); /* actual render function */
		bool waitEvent(SDL_Event *ev, int timeout);
		bool mShown = false; /* there was something to see in the window */
		bool mStillShown = false; /* a still picture is in its texture */
		void swapWindow();
		void pollEvents(); /* waits for SDL window, keyboard and wakeup events */
		void checkConnectors(); /* on KMS: reads the EDID again where it is missing */
		void handleKey(SDL_Keycode key, SDL_Scancode scan = SDL_SCANCODE_UNKNOWN, bool repeat = false, Uint16 raw = 0);
		void pushKey(int code);
		void sendKey(int code, int value);
		/* keys of the keyboard that neutrino was told are down, released
		 * when the keyboard releases them; a held key repeats as held */
		std::map<SDL_Scancode, int> mHeld;
		SDL_Scancode mTextScan; /* the key whose character comes as text input next */
		bool mTextRepeat;
		/* whether a keyboard has letters, so its keys are typed rather than
		 * those of a remote control */
		std::map<SDL_KeyboardID, bool> mFullKeyboard;
		bool fullKeyboard(SDL_KeyboardID id);
		bool mTextToTerm; /* the text of the last key goes to the terminal */
		void termKey(const SDL_KeyboardEvent &key);
		void termText(const char *text);
		void termWrite(uint32_t code, uint32_t unicode, uint32_t mods);
		int mOsdBox[4]; /* x0, y0, x1, y1 of what the OSD shows; empty when x1 <= x0 */
		/* what has changed in the OSD buffer since the GL thread last took it,
		 * as blit() was told; mDamageAll when anything may have */
		std::mutex mDamageLock;
		std::mutex mUploadLock; /* the OSD buffer goes into the texture, or blitFrom() writes to it */
		int mDamage[4] = { 0, 0, 0, 0 };
		bool mDamageAll = true;
		bool takeDamage(int rect[4]);
		bool mUnpackRow = false; /* GL_EXT_unpack_subimage: the texture takes a part of a row */
		void uploadOSD(int x0, int y0, int x1, int y1);
		void bltOSDDamage(const int *rect);
		bool mDirect; /* what the log said last about how the video is drawn */
		int mLastPig[4]; /* what the last picture on the screen was drawn with */
		bool mLastDirect;
		bool mLastStill;
		int mIdleDraws; /* swaps in a row without a picture and without a change */
		int mOsdW; /* the size the OSD texture has, the GL thread's copy */
		int mOsdH;
		bool mOsdResize;
		bool mOsdFull; /* the next blit uploads the whole texture */
		int mWantW; /* display mode asked for with setDisplayMode() */
		int mWantH;
		float mWantRate;
		bool mModeChange;
		bool applyDisplayMode(int w, int h, float rate, const char *who);
		/* the video on a plane of the display controller, below the window
		 * that then only carries the OSD (Raspberry Pi and other KMS
		 * hardware that scans DRM PRIME frames itself) */
		bool mPlaneOK; /* set up: mpv hands its frames to a plane below the window */
		uint32_t mVideoPlane; /* a plane for the video below the primary one, the window stays there */
		uint32_t mDeintProp; /* its bob deinterlacer, where it has one */
		uint64_t mDeintValue[3]; /* off, top field first, bottom field first */
		int mRenderFd; /* the render node mpv was given */
		std::atomic<bool> mSuspendReq; /* suspend(): give the display away */
		std::atomic<bool> mSuspended; /* the display is given away */
		bool mOnPlane; /* the video that is playing is on the plane */
		volatile bool mExternalVideo; /* the TV's pipeline plays on the plane below the window */
		bool mPlatformInput; /* the platform reads the remote, SDL's keys stay unused */
		int mDrmFd;
		struct _drmModeAtomicReq *mPlaneReq; /* mpv adds the plane's properties here */
		GLuint mPlaneFbo; /* mpv wants a target, only the size it is told matters */
		GLuint mPlaneTex;
		/* with the video on the plane, the subtitles mpv draws; only drawn
		 * anew when another one is shown */
		GLuint mSubFbo;
		GLuint mSubTex;
		int mSubW;
		int mSubH;
		bool mSubShown;
		unsigned mSubSeen; /* the engine's count of changes */
		int mSubFrames; /* that many frames still draw them */
		bool subtitleTarget(int w, int h);
		void dropSubtitles();
		void drawSubtitles();
		int mModeW; /* the display mode, which a scaled window is smaller than */
		int mModeH;
		double mMargins[4];
		double mFit[2]; /* panscan and stretched aspect sent to mpv */
		double mDar; /* of the video, as decoded */
		/* the picture in picture on the next video plane up */
		uint32_t mPipPlane;
		uint32_t mPipCrtc;
		uint32_t mPipProp[10]; /* FB_ID, CRTC_ID, SRC_X/Y/W/H, CRTC_X/Y/W/H */
		struct PipFb
		{
			uint32_t fb;
			struct AVFrame *frame;
		};
		PipFb mPipShown; /* on the plane */
		PipFb mPipNext; /* in the request that is committed next */
		bool mPipSet; /* that request changes the plane */
		bool mPipOff; /* it takes the picture off */
		double mPipWin[4]; /* where the shown one is, as a share of the screen */
		uint32_t pipImport(struct AVFrame *f);
		void pipRelease(PipFb &p);
		void pipPlane();
		void pipCommitted(bool ok);
		void pipOnly();
		bool mPipServed; /* a video frame took the PIP along */
		uint64_t mPipServedNs; /* when one did last */
		bool setupPlane(void *drm_params);
		bool renderPlane(cMpvEngine *engine);
		void planeMargins(cMpvEngine *engine);
		void setVideoFit(cMpvEngine *engine, const double fit[2]);
		int mWinW; /* the window in pixels, the viewport may be smaller */
		int mWinH;
		/* the viewport the OSD is fitted into, in pixels, and a count of its changes */
		std::atomic<int> mViewW;
		std::atomic<int> mViewH;
		std::atomic<unsigned> mViewGen;
		bool mTexStale; /* the video was drawn directly, mVideoTex has an old frame */
		void drawOSD();
		/* the pictures of another program in place of the OSD, see setSource() */
		struct SourceMsg
		{
			enum { BUFFER, FRAME, END } type;
			unsigned id;
			int fd;
			int width;
			int height;
			int stride;
			uint32_t format;
			uint64_t modifier;
		};
		struct SourceBuffer
		{
			EGLImageKHR image;
			GLuint tex;
			int width;
			int height;
		};
		bool setSource(int fd);
		void serviceGrab();
		void sourceReader(int fd);
		void serviceSource();
		void importSource(const SourceMsg &m);
		void dropSource();
		void sourceDone();
		std::atomic<bool> mSourceOK; /* the GL context can import dmabufs */
		std::thread mSourceThread; /* reads the socket */
		std::mutex mSourceMutex; /* the queue and the socket */
		int mSourceFd;
		std::vector<SourceMsg> mSourceQueue; /* from the reader to the GL thread */
		std::map<unsigned, SourceBuffer> mSourceBufs; /* the GL thread's */
		GLuint mSourceTex; /* the picture that is shown, 0 for the OSD */
		std::vector<unsigned> mSourceShown; /* pictures to confirm after the next swap */
		std::mutex mGrabMutex; /* a screenshot asks the GL thread for the picture */
		std::condition_variable mGrabCond;
		std::vector<unsigned char> *mGrabPixels;
		bool mGrabDone;
		int mGrabW;
		int mGrabH;
		void *(*mEglCreateImage)(EGLDisplay, EGLContext, EGLenum, EGLClientBuffer, const EGLint *);
		EGLBoolean (*mEglDestroyImage)(EGLDisplay, EGLImageKHR);
		void (*mGlImageTarget)(GLenum, void *);
		EGLBoolean (*mEglQuerySurface)(EGLDisplay, EGLSurface, EGLint, EGLint *);
		EGLSurface (*mEglCurrentSurface)(EGLint);
		EGLBoolean (*mEglSetDamageRegion)(EGLDisplay, EGLSurface, EGLint *, EGLint);
		int mDrawn[3][4]; /* in the window: what the last frames drew, newest first */
		int mClip[4]; /* while mClipOn: the part of the window that is drawn anew */
		bool mClipOn = false;
		void osdToWindow(const int box[4], int win[4]);
		bool damageRegion(const int *box, int clip[4]);
		uint64_t osdScan(int box[4]); /* one pass: where the OSD shows anything, and a sum of it */
		uint64_t mOsdSum; /* of the OSD that is on the window's plane */
		int mPlaneRedraw; /* swaps the window needs although the OSD did not change */
		std::atomic<int> mDimWant; /* see GLFramebuffer::setDim() */
		/* mDimWant as the last blit() found it, under mDamageLock, and as the
		 * GL thread took it with that blit's damage: the picture gets dark in
		 * the frame that draws the menu, not one before or after it */
		int mDimBlit = 0;
		int mDimTaken = 0;
		std::atomic<int> mFadeWant { 100 }; /* see GLFramebuffer::setFade(); the others as with mDim */
		int mFadeBlit = 100;
		int mFadeTaken = 100;
		int mFade = 100;
		int mDim; /* what of it is on the screen */
		bool directVideo(int w, int h);
		bool renderDirect();
		/* a gamepad as remote control: what is held down repeats */
		int mPadKey; /* the key that repeats, 0 for none */
		uint64_t mPadNext; /* SDL ticks of its next repeat */
		uint64_t mConnCheckNext; /* SDL ticks of the next look at the connectors */
		bool mEdidMissing; /* what the log said last */
		bool mDisplayWait; /* waiting for a display, its failures are not logged each time */
		int mPadAxis[SDL_GAMEPAD_AXIS_COUNT]; /* the key each stick axis and trigger holds */
		void padPress(int code);
		void padRelease(int code);
		void padButton(int button, bool down);
		void padAxis(int axis, int value);
		void padRepeat();
		static bool producesText(SDL_Keycode key);
		void wake();
		bool setupRender(); /* the libmpv render context, needs the GL context */
		void teardownRender();
		void renderVideo(const cMpvEngine::VideoParams &vp);
		void restoreGLState();
		static void renderUpdateCb(void *ctx);
		bool setupGLObjects(); /* shaders, textures and stuff */
		void releaseGLObjects();
		bool createDisplay();
		bool waitDisplay();
		void abandonDisplay();
		void offerDisplayModes();
		void releaseDisplay();
		void drawSquare(float size, float x_factor = 1); /* do not be square */

		void initKeys(); /* setup key bindings for window */

		struct
		{
			int width; /* width and height, fixed for a framebuffer instance */
			int height;
			std::atomic<bool> blit; /* set by any thread, taken by the GL thread */
			GLuint osdtex; /* holds the OSD texture */
			GLuint displaytex; /* holds the display texture */
			GLuint program[2]; /* the shader programs: [1] swaps BGRA, [0] does not */
			int prog; /* the one in use, -1 when another may be */
			GLint a_pos; /* vertex attribute: position */
			GLint a_tex; /* vertex attribute: texture coordinate */
			GLint u_scale[2]; /* uniform: zoom / aspect scaling */
			GLint u_xproj[2]; /* uniform: orthographic x scaling */
			float xproj;
		} mState;

		void bltOSDBuffer(const int *box = NULL); /* box: what osdScan() found, NULL scans */
		void useProgram(bool swap);
		void bltDisplayBuffer();
};
#endif
