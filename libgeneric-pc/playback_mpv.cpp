/*
	cPlayback on top of libmpv for the generic PC backend

	Copyright 2026 Markus Volk <f_l_k@t-online.de>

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

#include "config.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <map>
#include <sys/stat.h>
#include <time.h>
extern "C" {
#include <libavcodec/avcodec.h>
}

#include "playback_hal.h"
#include "mpv_player.h"
#include "hal_debug.h"
#include "hw_player.h"
#include "platform.h"
#if HAVE_WIDEVINE
#include "cenc_stream.h"
#endif

#define hal_debug(args...) _hal_debug(HAL_DEBUG_PLAYBACK, this, args)
#define hal_info(args...) _hal_info(HAL_DEBUG_PLAYBACK, this, args)

/* neutrino's arrays in CMoviePlayerGui are MAX_PLAYBACK_PIDS long */
#define MAX_TRACKS 40

OpenThreads::Mutex cPlayback::mutex;

cPlayback::cPlayback(int)
{
	hal_info("%s\n", __func__);
	engine = cMpvEngine::getInstance();
	hw = platform_player();
	hwActive = false;
	playing = false;
	first = false;
	nPlaybackSpeed = 0;
	mAudioStream = 0;
	mSubtitleStream = -1;
	mTeletextStream = -1;
	pm = PLAYMODE_FILE;
	begun_ms = 0;
	init_jump = -1;
	abort_gen = -1;
	trick_active = false;
	trick_speed = 0;
	pthread_mutex_init(&trick_lock, NULL);
	pthread_cond_init(&trick_cond, NULL);
}

cPlayback::~cPlayback()
{
	hal_info("%s\n", __func__);
	Close();
	delete hw;
	pthread_cond_destroy(&trick_cond);
	pthread_mutex_destroy(&trick_lock);
}

bool cPlayback::Open(playmode_t PlayMode)
{
	hal_info("%s: mode %d\n", __func__, PlayMode);
	pm = PlayMode;
	fn_ts = "";
	fn_xml = "";
	begun_ms = 0;
	init_jump = -1;
	abort_gen = engine ? engine->abortGeneration() : 0;
	drm_license_url.clear();
	drm_license_headers.clear();
	drm_certificate_url.clear();
	cenc_url.clear();
	if (hw)
		hw->reset();
	return engine != NULL;
}

void cPlayback::Close(void)
{
	hal_info("%s\n", __func__);
	Stop();
}

bool cPlayback::Stop(void)
{
	if (hwActive)
	{
		trickStop();
		hw->stop();
		hwActive = false;
		playing = false;
		nPlaybackSpeed = 0;
		return true;
	}
	if (!engine)
		return false;
	trickStop();
	engine->stop();
	playing = false;
	nPlaybackSpeed = 0;
	return true;
}

std::string cPlayback::extractParam(const std::string &hdrs, const std::string &paramName)
{
	size_t paramPos = hdrs.find(paramName);
	if (paramPos == std::string::npos)
		return "";
	size_t valuePos = paramPos + paramName.length();
	size_t valueEndPos = hdrs.find('&', valuePos);
	if (valueEndPos == std::string::npos)
		valueEndPos = hdrs.length();
	std::string value = hdrs.substr(valuePos, valueEndPos - valuePos);
	size_t trailingSpacePos = value.find_last_not_of(" \t\r\n");
	if (trailingSpacePos != std::string::npos)
		value.erase(trailingSpacePos + 1);
	return value;
}

/* neutrino hands over HTTP header lines ("Key: value\n"); some channel
 * lists append "&User-Agent=...&Referer=..." to the URL instead */
void cPlayback::parseHeaders(const std::string &headers, std::vector<std::string> &fields, std::string &userAgent)
{
	size_t pos = 0;
	while (pos < headers.size())
	{
		size_t end = headers.find('\n', pos);
		if (end == std::string::npos)
			end = headers.size();
		std::string line = headers.substr(pos, end - pos);
		pos = end + 1;
		while (!line.empty() && (line[line.size() - 1] == '\r' || line[line.size() - 1] == ' '))
			line.erase(line.size() - 1);
		if (line.empty())
			continue;
		size_t colon = line.find(':');
		if (colon == std::string::npos)
			continue;
		if (!strncasecmp(line.c_str(), "User-Agent:", 11))
		{
			userAgent = line.substr(colon + 1);
			size_t s = userAgent.find_first_not_of(' ');
			userAgent = (s == std::string::npos) ? "" : userAgent.substr(s);
			continue;
		}
		fields.push_back(line);
	}
}

bool cPlayback::SetDrm(const std::string &license_url, const std::string &license_headers,
		       const std::string &certificate_url)
{
#if HAVE_WIDEVINE
	drm_license_url = license_url;
	drm_license_headers = license_headers;
	drm_certificate_url = certificate_url;
	return true;
#else
	(void)license_url;
	(void)license_headers;
	(void)certificate_url;
	return false;
#endif
}

/* when a file was written to last, 0 without the file */
static int64_t writtenMs(const std::string &file)
{
	struct stat64 s;
	if (stat64(file.c_str(), &s))
		return 0;
	return (int64_t)s.st_mtim.tv_sec * 1000 + s.st_mtim.tv_nsec / 1000000;
}

bool cPlayback::Start(std::string filename, std::string headers, std::string filename2)
{
	return Start((char *)filename.c_str(), 0, 0, 0, 0, 0, headers, filename2);
}

bool cPlayback::Start(char *filename, int /*vpid*/, int /*vtype*/, int apid, int /*ac3*/, int /*duration*/, std::string headers, std::string filename2)
{
	if (!engine)
		return false;
	std::string file(filename);
	std::string url(file);
	bool isHTTP = file.compare(0, 7, "http://") == 0 || file.compare(0, 8, "https://") == 0;
	hal_info("%s: %s%s\n", __func__, filename, filename2.empty() ? "" : " (with second file)");

	if (file.compare(0, 7, "file://") == 0)
	{
		file = file.substr(7);
		url = file;
	}
	/* the timeshift, or a recording that was written to a moment ago */
	int64_t age = (int64_t)time(NULL) * 1000 - writtenMs(file);
	if (!isHTTP && file.size() > 3 && file.compare(file.size() - 3, 3, ".ts") == 0
	    && (pm == PLAYMODE_TS || (age > -10000 && age < 10000)))
	{
		/* it may still be growing */
		fn_ts = file;
		fn_xml = file.substr(0, file.size() - 2) + "xml";
		url = "appending://" + file;
	}

	std::vector<std::string> fields;
	std::string userAgent;
	if (isHTTP && headers.empty())
	{
		size_t amp = file.find('&');
		if (amp != std::string::npos)
		{
			std::string hdrs = file.substr(amp + 1);
			std::string val = extractParam(hdrs, "User-Agent=");
			if (!val.empty())
				headers += "User-Agent: " + val + "\n";
			val = extractParam(hdrs, "Referer=");
			if (!val.empty())
				headers += "Referer: " + val + "\n";
			if (!headers.empty())
				url = file.substr(0, amp);
		}
	}
	parseHeaders(headers, fields, userAgent);

	if (hwActive)
		Stop();
#if HAVE_WIDEVINE
	/* the platform's decoder takes no protected stream, mpv gets it
	 * decrypted from cenc:// */
	if (!drm_license_url.empty())
	{
		cCencParams p;
		p.manifest = url;
		p.headers = fields;
		p.user_agent = userAgent;
		p.license_url = drm_license_url;
		p.license_headers = drm_license_headers;
		p.certificate_url = drm_certificate_url;
		p.start_ms = init_jump > 0 ? init_jump : 0;
		init_jump = -1;
		drm_license_url.clear();
		cenc_url = cenc::add(p);
		playing = engine->load(cenc_url, std::vector<std::string>(), "", "", 0, abort_gen);
		first = true;
		nPlaybackSpeed = 0;
		return playing;
	}
#endif
	cenc_url.clear();
	/* the platform's decoder first; what it cannot take goes on through mpv */
	if (hw)
	{
		int err = 0;
		bool growing = url.compare(0, 12, "appending://") == 0;
		cHwPlayer::Result r = hw->start(growing ? url.substr(12) : url, filename2, userAgent, fields, err,
						init_jump > 0 ? init_jump : 0, growing);
		if (r == cHwPlayer::OK)
		{
			init_jump = -1;
			hwActive = true;
			playing = true;
			first = true;
			nPlaybackSpeed = 0;
			mAudioStream = hw->audioTrack();
			return true;
		}
		if (r == cHwPlayer::ABORTED)
			return false;
		hal_info("%s: %s, playing through mpv\n", __func__, r == cHwPlayer::UNSUPPORTED ? "not for the platform's decoder" : "the platform's decoder failed");
	}

	double start = (init_jump > 0) ? init_jump / 1000.0 : 0;
	init_jump = -1;
	playing = engine->load(url, fields, userAgent, filename2, start, abort_gen);
	first = true;
	nPlaybackSpeed = 0;
	if (playing && apid > 0)
		SetAPid(apid, false);
	return playing;
}

/* neutrino hands over mpv track ids it got from FindAllPids(), but the
 * PIDs from a recording's .xml for MPEG-TS; map a PID onto its track */
static int64_t trackForPid(cMpvEngine *engine, const char *type, int pid)
{
	std::vector<cMpvEngine::Track> tracks;
	engine->getTracks(tracks);
	for (size_t i = 0; i < tracks.size(); i++)
		if (tracks[i].type == type && tracks[i].id == pid)
			return pid;
	for (size_t i = 0; i < tracks.size(); i++)
		if (tracks[i].type == type && tracks[i].srcId == pid)
			return tracks[i].id;
	return -1;
}

bool cPlayback::SetAPid(int pid, bool /*ac3*/)
{
	hal_info("%s: %d\n", __func__, pid);
	if (hwActive)
		return pid == mAudioStream;
	if (!engine)
		return false;
	int64_t id = trackForPid(engine, "audio", pid);
	if (id < 0)
	{
		hal_info("%s: no audio track for %d\n", __func__, pid);
		return false;
	}
	if (!engine->switchAudio(id))
		return false;
	mAudioStream = pid;
	return true;
}

bool cPlayback::SetSubtitlePid(int pid)
{
	return SelectSubtitles(pid);
}

bool cPlayback::SetTeletextPid(int /*pid*/)
{
	return false;
}

void cPlayback::SuspendSubtitle(bool suspend)
{
	if (engine)
		engine->setFlag("sub-visibility", !suspend);
}

bool cPlayback::SetSpeed(int speed)
{
	hal_info("%s: %d\n", __func__, speed);
	if (hwActive)
	{
		bool ok = true;
		if (speed == 0 || speed == 1)
		{
			trickStop();
			hw->setTrick(false);
			ok = hw->setPaused(speed == 0);
		}
		else
		{
			/* as with mpv, jump from keyframe to keyframe; the decoder
			 * plays on without sound and shows where it lands */
			hw->setPaused(false);
			hw->setTrick(true);
			trickStart(speed);
		}
		nPlaybackSpeed = speed;
		return ok;
	}
	if (!engine || !playing)
		return false;
	if (speed == 0)
	{
		trickStop();
		engine->setFlag("pause", true);
	}
	else if (speed == 1)
	{
		trickStop();
		engine->setFlag("pause", false);
	}
	else
	{
		/* Playing at many times the speed, or backwards, makes mpv decode
		 * every frame, which neither the hardware decoders nor a growing
		 * recording keep up with. Like the receivers, stay paused and jump
		 * from keyframe to keyframe instead. */
		engine->setFlag("pause", true);
		trickStart(speed);
	}
	nPlaybackSpeed = speed;
	return true;
}

#define TRICK_INTERVAL_MS 500

void *cPlayback::trickLoop(void *arg)
{
	cPlayback *p = (cPlayback *)arg;
	pthread_mutex_lock(&p->trick_lock);
	while (p->trick_active)
	{
		struct timespec ts;
		clock_gettime(CLOCK_REALTIME, &ts);
		ts.tv_nsec += TRICK_INTERVAL_MS * 1000000L;
		ts.tv_sec += ts.tv_nsec / 1000000000L;
		ts.tv_nsec %= 1000000000L;
		pthread_cond_timedwait(&p->trick_cond, &p->trick_lock, &ts);
		if (!p->trick_active)
			break;
		int speed = p->trick_speed;
		pthread_mutex_unlock(&p->trick_lock);

		if (p->hwActive)
		{
			int position = 0, duration = 0;
			if (p->GetPosition(position, duration))
			{
				int64_t target = position + speed * TRICK_INTERVAL_MS;
				if (duration > 0 && target > duration - 1000)
					target = duration - 1000;
				if (target < 0)
					target = 0;
				if (target != position)
					p->hw->seek(target, true);
			}
		}
		else
		{
			double pos = 0, dur = 0;
			p->engine->getDouble("time-pos", pos);
			p->engine->getDouble("duration", dur);
			double target = pos + speed * TRICK_INTERVAL_MS / 1000.0;
			/* stop short of the end of a growing recording, and at its start */
			if (dur > 0 && target > dur - 1.0)
				target = dur - 1.0;
			if (target < 0)
				target = 0;
			if (target != pos)
			{
				char buf[32];
				snprintf(buf, sizeof(buf), "%.3f", target);
				const char *cmd[] = { "seek", buf, "absolute+keyframes", NULL };
				p->engine->command(cmd);
			}
		}
		pthread_mutex_lock(&p->trick_lock);
	}
	pthread_mutex_unlock(&p->trick_lock);
	return NULL;
}

void cPlayback::trickStart(int speed)
{
	pthread_mutex_lock(&trick_lock);
	trick_speed = speed;
	bool running = trick_active;
	trick_active = true;
	pthread_mutex_unlock(&trick_lock);
	if (!running && pthread_create(&trick_thread, NULL, trickLoop, this) != 0)
	{
		hal_info("%s: no thread for fast forward and rewind\n", __func__);
		trick_active = false;
	}
}

void cPlayback::trickStop(void)
{
	pthread_mutex_lock(&trick_lock);
	bool running = trick_active;
	trick_active = false;
	pthread_cond_signal(&trick_cond);
	pthread_mutex_unlock(&trick_lock);
	if (running)
		pthread_join(trick_thread, NULL);
}

bool cPlayback::GetSpeed(int &speed) const
{
	speed = nPlaybackSpeed;
	return true;
}

bool cPlayback::GetPosition(int &position, int &duration, bool isWebChannel)
{
	if (hwActive)
	{
		int64_t pos, dur;
		if (!hw->position(pos, dur))
			return false;
		position = (int)pos;
		duration = (int)dur;
		/* a recording in progress: its duration from the file times, as
		 * below for mpv */
		struct stat64 st, sx;
		if (pm == PLAYMODE_TS && !fn_ts.empty() && !stat64(fn_ts.c_str(), &st) && !stat64(fn_xml.c_str(), &sx))
			duration = (st.st_mtime - sx.st_mtime) * 1000;
		if (hw->eof())
		{
			if (!isWebChannel)
				return false;
			if (duration <= position)
				duration = position + 1000;
			position = duration - 1000;
		}
		return true;
	}
	if (!engine)
		return false;

	/* a recording in progress grows while it is played; until the player
	 * knows its duration it comes from the file times */
	int64_t written = fn_ts.empty() ? 0 : writtenMs(fn_ts);
	int64_t noted = written ? writtenMs(fn_xml) : 0;
	if (noted)
		duration = (int)(written - noted);

	if (!playing)
		return noted != 0;

	double pos = 0, dur = 0;
	engine->getDouble("time-pos", pos);
	position = (int)(pos * 1000);
	if (engine->getDouble("duration", dur))
	{
		duration = (int)(dur * 1000);
		/* mpv knows the end of the file as it was when it opened it and
		 * what it has read since, not what was written meanwhile */
		if (written)
		{
			if (!begun_ms)
				begun_ms = written - duration;
			duration = std::max(duration, (int)(written - begun_ms));
		}
	}
	else if (!noted)
		duration = 0;
#if HAVE_WIDEVINE
	if (!cenc_url.empty())
	{
		/* the stream starts anew at each seek and mpv counts from there;
		 * what mpv takes for the duration is only what it has buffered of
		 * the stream, the manifest knows the whole */
		cCencParams cp;
		if (cenc::params(cenc_url, cp))
			position += (int)cp.start_ms;
		int whole = (int)cenc::durationMs(cenc_url);
		if (whole > 0)
			duration = whole;
	}
#endif

	if (engine->eofReached())
	{
		hal_info("%s: end of stream\n", __func__);
		if (isWebChannel)
		{
			position = duration - 1000;
			return true;
		}
		return false;
	}
	return true;
}

void cPlayback::GetPts(uint64_t &pts)
{
	double pos = 0;
	if (engine && engine->getDouble("time-pos", pos))
		pts = (uint64_t)(pos * 90000);
	else
		pts = 0;
}

bool cPlayback::SetPosition(int position, bool absolute)
{
	hal_info("%s: %d %s\n", __func__, position, absolute ? "absolute" : "relative");
	if (hwActive)
		return hw->seek(position, absolute);
	if (!engine)
		return false;
	if (!playing)
	{
		init_jump = absolute ? position : -1;
		return false;
	}
#if HAVE_WIDEVINE
	/* mpv cannot seek in what cenc:// hands it; the stream starts anew
	 * at the position */
	cCencParams p;
	if (!cenc_url.empty() && cenc::params(cenc_url, p))
	{
		int pos = 0, dur = 0;
		if (!absolute && GetPosition(pos, dur))
			position += pos;
		p.start_ms = position > 0 ? position : 0;
		cenc_url = cenc::add(p);
		playing = engine->load(cenc_url, std::vector<std::string>(), "", "", 0, abort_gen);
		/* the load leaves mpv paused */
		if (playing && nPlaybackSpeed != 0)
			engine->setFlag("pause", false);
		return playing;
	}
#endif
	char buf[32];
	snprintf(buf, sizeof(buf), "%.3f", position / 1000.0);
	const char *cmd[] = { "seek", buf, absolute ? "absolute" : "relative", NULL };
	return engine->command(cmd);
}

static unsigned int ac3flagFromCodec(const std::string &codec)
{
	if (codec == "ac3" || codec == "eac3")
		return 1;
	if (codec == "mp3")
		return 4;
	if (codec.compare(0, 3, "aac") == 0)
		return 5;
	if (codec == "dts" || codec == "dca")
		return 6;
	return 0;
}

static std::string trackLanguage(const cMpvEngine::Track &t)
{
	if (!t.lang.empty())
		return t.lang;
	if (!t.title.empty())
		return t.title;
	return "unk";
}

void cPlayback::FindAllPids(int *apids, unsigned int *ac3flags, unsigned int *numpida, std::string *language)
{
	*numpida = 0;
	if (hwActive)
	{
		std::vector<cHwPlayer::Track> tracks;
		hw->audioTracks(tracks);
		unsigned int n = 0;
		for (size_t i = 0; i < tracks.size() && n < MAX_TRACKS; i++, n++)
		{
			apids[n] = tracks[i].id;
			ac3flags[n] = tracks[i].ac3flag;
			language[n] = tracks[i].language;
		}
		*numpida = n;
		return;
	}
	if (!engine)
		return;
	std::vector<cMpvEngine::Track> tracks;
	engine->getTracks(tracks);
	unsigned int n = 0;
	for (size_t i = 0; i < tracks.size() && n < MAX_TRACKS; i++)
	{
		if (tracks[i].type != "audio")
			continue;
		apids[n] = (int)tracks[i].id;
		ac3flags[n] = ac3flagFromCodec(tracks[i].codec);
		language[n] = trackLanguage(tracks[i]);
		if (tracks[i].selected)
			mAudioStream = apids[n];
		hal_debug("%s: audio %d codec %s lang %s flags %u\n", __func__, apids[n], tracks[i].codec.c_str(), language[n].c_str(), ac3flags[n]);
		n++;
	}
	*numpida = n;
}

unsigned int cPlayback::GetAudioFlags(int pid)
{
	if (hwActive || !engine)
		return 0;
	int64_t id = trackForPid(engine, "audio", pid);
	std::vector<cMpvEngine::Track> tracks;
	engine->getTracks(tracks);
	for (size_t i = 0; i < tracks.size(); i++)
		if (tracks[i].type == "audio" && tracks[i].id == id)
			return (tracks[i].visualImpaired ? PLAYBACK_AUDIO_DESCRIPTION : 0) |
			       (tracks[i].dependent ? PLAYBACK_AUDIO_DEPENDENT : 0);
	return 0;
}

void cPlayback::FindAllPids(uint16_t *apids, unsigned short *ac3flags, uint16_t *numpida, std::string *language)
{
	int ipids[MAX_TRACKS];
	unsigned int iflags[MAX_TRACKS];
	unsigned int n = 0;
	FindAllPids(ipids, iflags, &n, language);
	for (unsigned int i = 0; i < n; i++)
	{
		apids[i] = ipids[i];
		ac3flags[i] = iflags[i];
	}
	*numpida = n;
}

/* teletext, for one, only has a decoder where FFmpeg was built with libzvbi */
static bool canDecode(const std::string &codec)
{
	const AVCodecDescriptor *d = avcodec_descriptor_get_by_name(codec.c_str());
	return !d || avcodec_find_decoder(d->id);
}

void cPlayback::FindAllSubs(int *pids, unsigned int *supported, unsigned int *numpida, std::string *language)
{
	*numpida = 0;
	if (!engine)
		return;
	std::vector<cMpvEngine::Track> tracks;
	engine->getTracks(tracks);
	unsigned int n = 0;
	for (size_t i = 0; i < tracks.size() && n < MAX_TRACKS; i++)
	{
		if (tracks[i].type != "sub")
			continue;
		pids[n] = (int)tracks[i].id;
		supported[n] = canDecode(tracks[i].codec);
		language[n] = trackLanguage(tracks[i]);
		n++;
	}
	*numpida = n;
}

void cPlayback::FindAllSubs(uint16_t *pids, unsigned short *supported, uint16_t *numpida, std::string *language)
{
	int ipids[MAX_TRACKS];
	unsigned int isup[MAX_TRACKS];
	unsigned int n = 0;
	FindAllSubs(ipids, isup, &n, language);
	for (unsigned int i = 0; i < n; i++)
	{
		pids[i] = ipids[i];
		supported[i] = isup[i];
	}
	*numpida = n;
}

void cPlayback::FindAllSubtitlePids(int *pids, unsigned int *numpids, std::string *language)
{
	unsigned int supported[MAX_TRACKS];
	FindAllSubs(pids, supported, numpids, language);
}

void cPlayback::FindAllTeletextsubtitlePids(int * /*pids*/, unsigned int *numpidt, std::string * /*tlanguage*/, int * /*mags*/, int * /*pages*/)
{
	*numpidt = 0;
}

bool cPlayback::SelectSubtitles(int pid, std::string charset)
{
	hal_info("%s: %d %s\n", __func__, pid, charset.c_str());
	if (!engine)
		return false;
	if (!charset.empty())
		engine->setString("sub-codepage", charset);
	bool ok;
	if (pid < 0)
		ok = engine->setString("sid", "no");
	else
	{
		int64_t id = trackForPid(engine, "sub", pid);
		ok = id >= 0 && engine->setInt("sid", id);
	}
	if (ok)
		mSubtitleStream = pid;
	return ok;
}

void cPlayback::RequestAbort(void)
{
	hal_info("%s\n", __func__);
	if (hw)
		hw->abort();
	if (engine)
		engine->abort();
}

bool cPlayback::IsPlaying(void)
{
	if (hwActive)
		return playing && hw->isPlaying();
	return playing && engine && engine->isLoaded();
}

uint64_t cPlayback::GetReadCount(void)
{
	if (hwActive)
		return hw->readCount();
	int64_t pos = 0;
	if (engine && engine->getInt("stream-pos", pos) && pos > 0)
		return (uint64_t)pos;
	return 0;
}

int cPlayback::GetBufferedMs(void)
{
	if (hwActive)
		return hw->bufferedMs();
	double d = 0;
	if (!engine || !playing || !engine->getDouble("demuxer-cache-duration", d))
		return 0;
	return (int)(d * 1000);
}

bool cPlayback::GetLastOpenError(int &code, std::string &message)
{
	code = 0;
	message.clear();
	if (!engine)
		return false;
	code = engine->getLastError(message);
	return code != 0;
}

void cPlayback::GetTitles(std::vector<int> &playlists, std::vector<std::string> &titles, int &current)
{
	playlists.clear();
	titles.clear();
	current = -1;
	if (!engine)
		return;
	std::vector<cMpvEngine::Edition> editions;
	engine->getEditions(editions);
	int64_t cur = -1;
	engine->getInt("current-edition", cur);
	for (size_t i = 0; i < editions.size(); i++)
	{
		playlists.push_back((int)editions[i].id);
		titles.push_back(editions[i].title);
		if (editions[i].id == cur)
			current = (int)editions[i].id;
	}
}

void cPlayback::SetTitle(int title)
{
	if (engine)
		engine->setInt("edition", title);
}

void cPlayback::GetChapters(std::vector<int> &positions, std::vector<std::string> &titles)
{
	positions.clear();
	titles.clear();
	if (!engine)
		return;
	std::vector<cMpvEngine::Chapter> chapters;
	engine->getChapters(chapters);
	for (size_t i = 0; i < chapters.size(); i++)
	{
		positions.push_back((int)(chapters[i].time * 1000));
		titles.push_back(chapters[i].title);
	}
}

void cPlayback::GetMetadata(std::vector<std::string> &keys, std::vector<std::string> &values)
{
	keys.clear();
	values.clear();
	if (hwActive)
	{
		hw->metadata(keys, values);
		return;
	}
	if (!engine)
		return;
	std::map<std::string, std::string> meta;
	engine->getMetadata(meta);
	if (meta.find("title") == meta.end() && meta.find("icy-title") != meta.end())
		meta["title"] = meta["icy-title"];
	for (std::map<std::string, std::string>::const_iterator i = meta.begin(); i != meta.end(); ++i)
	{
		keys.push_back(i->first);
		values.push_back(i->second);
	}
}
