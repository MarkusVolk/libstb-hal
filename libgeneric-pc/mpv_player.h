/*
	libmpv based playback engine for the generic PC backend

	Copyright 2026-2027 Markus Volk <f_l_k@t-online.de>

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

#ifndef __MPV_PLAYER_H__
#define __MPV_PLAYER_H__

#include <stdint.h>
#include <atomic>
#include <string>
#include <vector>
#include <map>
#include <OpenThreads/Thread>
#include <OpenThreads/Mutex>
#include <OpenThreads/Condition>

struct mpv_handle;
struct mpv_node;
struct mpv_event;
struct mpv_event_end_file;
struct mpv_event_log_message;

class cMpvEngine : public OpenThreads::Thread
{
	public:
		struct Track
		{
			int64_t id;
			int64_t srcId; /* the PID for MPEG-TS */
			std::string type; /* video, audio, sub */
			std::string codec;
			std::string lang;
			std::string title;
			bool external;
			bool selected;
			bool visualImpaired; /* audio description */
			bool dependent; /* to be mixed with another track */
		};
		struct Chapter
		{
			double time;
			std::string title;
		};
		struct Edition
		{
			int64_t id;
			std::string title;
			bool current;
		};
		struct VideoParams
		{
			bool valid;
			int w; /* display size, aspect ratio applied */
			int h;
			int sw; /* size of the coded picture */
			int sh;
			double aspect;
			double dar; /* as decoded, without video-aspect-override */
			double fps;
			bool drmprime; /* the frames stay in the decoder's memory */
			bool interlaced; /* two woven fields per frame */
			bool tff; /* the top one first */
		};
		struct AudioParams
		{
			std::string codec;
			int samplerate;
			int channels;
		};
		/* what a live TV session is made of, a PID of 0 means "none" */
		struct LiveParams
		{
			int vpid;
			int vtype; /* VIDEO_FORMAT */
			int apid;
			int atype; /* CZapitAudioChannel::ZapitAudioChannelType */
			int pcrpid;
		};

		static cMpvEngine *getInstance(); /* created by hal_api_init() */
		static void shutdown();

		mpv_handle *getHandle() { return mpv; }

		/* loads a file or URL paused, blocks until mpv has it open or failed;
		 * an abort() after abortGeneration() returned abort_gen ends it */
		bool load(const std::string &url, const std::vector<std::string> &headers,
			  const std::string &userAgent, const std::string &audioFile, double start,
			  int abort_gen = -1);
		void stop();
		void abort();
		int abortGeneration();
		bool isLoaded();
		bool isIdle();
		bool eofReached();
		int getLastError(std::string &message);

		bool setFlag(const char *name, bool v);
		bool setInt(const char *name, int64_t v);
		bool setDouble(const char *name, double v);
		/* the refresh rate of the display, which mpv cannot see through the
		 * render API; asynchronous, so the GL thread may call it */
		void setDisplayFps(double fps);
		/* the share of the window left free around the video, 0 for none */
		void setVideoMargins(double left, double top, double right, double bottom);
		/* how a picture of another aspect ratio fills the window: panscan
		 * from 0 (all of it) to 1 (all of the window), aspect > 0 stretches
		 * it to that ratio */
		void setVideoFit(double panscan, double aspect);
		bool setString(const char *name, const std::string &v);
		/* selects audio track id, see there for streams mpv cannot seek in */
		bool switchAudio(int64_t id);
		bool getFlag(const char *name, bool &v);
		void playStats();
		int64_t mStatsTime;
		bool getInt(const char *name, int64_t &v);
		bool getDouble(const char *name, double &v);
		bool getString(const char *name, std::string &v);
		bool command(const char *const *args);

		bool getTracks(std::vector<Track> &tracks);
		bool getChapters(std::vector<Chapter> &chapters);
		bool getEditions(std::vector<Edition> &editions);
		bool getMetadata(std::map<std::string, std::string> &meta);

		/* cached by the event thread, read by the GL thread */
		VideoParams getVideoParams();
		/* the picture waits for its sound */
		bool isHeld();
		/* a subtitle is on the screen, and how often that has changed */
		bool subtitleShown() const { return mSubtitleShown; }
		unsigned subtitleChanges() const { return mSubtitleChanges; }
		/* the event thread calls wake(ctx) when the video comes or goes */
		void setVideoWake(void (*wake)(void *), void *ctx);
		/* The GL thread brackets every mpv_render_context_render() with these.
		 * renderBegin() says whether the frame may be drawn: not while the file
		 * it belongs to is being replaced, its decoder is torn down by then and
		 * a hardware surface must not be touched any more. */
		bool renderBegin();
		void renderEnd();
		bool getAudioParams(AudioParams &a);

		/* Live TV. The video and the audio decoder report when they are started
		 * and stopped, the PIDs come from the demuxes zapit has set up. Nothing
		 * here waits for mpv, a zap must not block. */
		void liveDecoder(bool video, bool on);
		bool liveActive();
		/* hold the picture of a live session while it reads on into its
		 * buffer; playing on keeps the delay that built up */
		bool livePause(bool on);
		/* drop that delay: play on at the newest of what was read */
		bool liveCatchUp();
		int liveBufferedMs();
		/* presentation time of what is played, in 90 kHz units as in the stream */
		int64_t livePts();
		/* for the stream callbacks */
		bool liveParams(int serial, LiveParams &p);

		void run();

	private:
		cMpvEngine();
		~cMpvEngine();
		void handleEvent(mpv_event *ev);
		void handleEndFile(mpv_event_end_file *ef);
		void handleLog(mpv_event_log_message *msg);
		void updateVideoParams(mpv_node *node);
		int mapError(int error);
		void liveStart(const LiveParams &p);
		void liveStop();
		void renderBlock();
		void queueStop();
		void waitForStops();
		bool loadFile(const char *url, const char *options, int64_t *entry = NULL, bool hold = false);
		bool mayDraw() const;

		OpenThreads::Mutex mLoadLock;
		OpenThreads::Mutex mRenderLock;
		int64_t mWantEntry;	/* playlist entry that was asked for last, 0: none */
		int64_t mStartedEntry;
		int64_t mLoadedEntry;
		int64_t mRunningEntry;	/* its picture and sound have started together */
		bool mHold;		/* draw the wanted entry only once it is running */
		void liveClock(double buffered);
		void liveReport();

		enum Owner { OWNER_NONE, OWNER_PLAYBACK, OWNER_LIVE };
		OpenThreads::Mutex mLiveLock;
		Owner mOwner;
		LiveParams mLive;
		int mLiveSerial;
		bool mLiveVideoOn;
		bool mLiveAudioOn;
		double mLiveSpeed;
		double mLiveTarget;	/* seconds the clock keeps buffered */
		bool mLivePaused;
		int64_t mLiveClockTime;
		int mLiveClockTicks;
		double mTimePos;
		bool mNoDeinterlace;
		void (*mVideoWake)(void *);
		void *mVideoWakeCtx;

		static cMpvEngine *instance;
		static bool instanceGone; /* shut down, failed or HAL_NOMPV: getInstance() stays NULL */
		mpv_handle *mpv;
		bool mQuit;

		OpenThreads::Mutex mStateLock;
		OpenThreads::Condition mStateCond;
		bool mLoaded;
		bool mFailed;
		int64_t mStateLoaded;	/* playlist entries of the last FILE_LOADED and END_FILE */
		int64_t mStateEnded;
		bool mAborted;
		int mAbortGen;
		std::atomic<bool> mSubtitleShown{false};
		std::atomic<unsigned> mSubtitleChanges{0};
		std::atomic<int> mStopsQueued;	/* stops that mpv has not run yet */
		bool mEof;
		bool mIdle;
		int mLastError;
		std::string mLastErrorMsg;
		std::string mLastLogLine;

		OpenThreads::Mutex mVideoLock;
		VideoParams mVideo;

		/* the track-list as read last; mpv reports changes to it, and
		 * what is asked of mpv here that may change it drops the copy */
		OpenThreads::Mutex mTracksLock;
		std::vector<Track> mTracks;
		bool mTracksValid;
		unsigned mTracksGen;
		void tracksChanged();
};

#endif // __MPV_PLAYER_H__
