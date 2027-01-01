/*
 * Widevine for the player. The CDM is in a process of its own,
 * widevine-host, one for every cWidevine: it takes about 60 MB, cannot be
 * unloaded reliably, and is no reason for Neutrino to end if it fails.
 *
 * Copyright (C) 2026-2027 Markus Volk
 *
 * License: GPL-2.0-or-later
 */

#include <config.h>

#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern "C" {
#include <libavcodec/packet.h>
#include <libavutil/encryption_info.h>
#include <libavutil/macros.h>
}

#include "hal_debug.h"
#include "messages.h"
#include "widevine_hal.h"

#define hal_info(args...) _hal_info(HAL_DEBUG_PLAYER, NULL, args)

using namespace widevine;

extern char **environ;

static const char HOST[] = "widevine-host";

struct cWidevine::Session
{
	pid_t pid = -1;
	int fd = -1;
	bool is_open = false;

	/* false with the reason in error */
	bool start(std::string &error)
	{
		int fds[2];
		if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) < 0)
		{
			error = std::string("socketpair: ") + strerror(errno);
			return false;
		}
		posix_spawn_file_actions_t files;
		posix_spawn_file_actions_init(&files);
		posix_spawn_file_actions_adddup2(&files, fds[1], STDIN_FILENO);
		posix_spawn_file_actions_addclosefrom_np(&files, STDERR_FILENO + 1);
		posix_spawnattr_t attr;
		posix_spawnattr_init(&attr);
		sigset_t none;
		sigemptyset(&none);
		posix_spawnattr_setsigmask(&attr, &none);
		posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK);
		std::string dir = cWidevine::directory();
		char *argv[] = { (char *)HOST, dir.data(), NULL };
		int r = posix_spawnp(&pid, HOST, &files, &attr, argv, environ);
		posix_spawnattr_destroy(&attr);
		posix_spawn_file_actions_destroy(&files);
		close(fds[1]);
		if (r)
		{
			pid = -1;
			close(fds[0]);
			error = std::string(HOST) + ": " + strerror(r);
			return false;
		}
		fd = fds[0];
		return true;
	}

	/* the answer takes the place of the question; false if the host has gone */
	bool ask(Message &m)
	{
		return fd >= 0 && m.sendTo(fd) && m.receiveFrom(fd);
	}

	/* a question that is answered with success and a text */
	bool ask(Message &m, std::string &text)
	{
		uint32_t ok = 0;
		if (!ask(m) || !m.getValue(ok) || !m.get(text))
		{
			text = std::string(HOST) + " has ended";
			return false;
		}
		return ok;
	}

	~Session()
	{
		if (fd >= 0)
			close(fd);
		if (pid <= 0)
			return;
		/* the session is a temporary one, nothing is to be kept */
		kill(pid, SIGKILL);
		while (waitpid(pid, NULL, 0) < 0 && errno == EINTR)
			;
	}
};

std::string cWidevine::directory()
{
	const char *dir = getenv("NEUTRINO_WIDEVINE_DIR");
	return dir && *dir ? dir : NEUTRINO_WIDEVINE_DIR;
}

bool cWidevine::probe(std::string &version, std::string &error)
{
	Session s;
	if (!s.start(error))
		return false;
	Message m;
	m.putValue(VERSION);
	std::string text;
	bool ok = s.ask(m, text);
	(ok ? version : error) = text;
	return ok;
}

cWidevine::cWidevine() : s(new Session) {}

cWidevine::~cWidevine()
{
	delete s;
}

bool cWidevine::open(const std::vector<uint8_t> &init_data, const std::string &license_url,
		     const std::string &headers, const std::vector<uint8_t> &certificate, std::string &error)
{
	if (s->pid > 0)
	{
		error = "the session is open already";
		return false;
	}
	if (!s->start(error))
		return false;
	Message m;
	m.putValue(OPEN);
	m.put(init_data);
	m.put(license_url);
	m.put(headers);
	m.put(certificate);
	std::string text;
	s->is_open = s->ask(m, text);
	if (!s->is_open)
		error = text;
	return s->is_open;
}

cWidevine::Result cWidevine::decrypt(AVPacket *pkt)
{
	size_t size = 0;
	uint8_t *side = av_packet_get_side_data(pkt, AV_PKT_DATA_ENCRYPTION_INFO, &size);
	if (!side)
		return CLEAR;
	if (!s->is_open)
		return NO_KEY;
	AVEncryptionInfo *info = av_encryption_info_get_side_data(side, size);
	if (!info)
		return FAILED;

	/* the encrypted parts of the sample, all of it without subsamples */
	struct Part
	{
		uint32_t offset;
		uint32_t size;
	};
	std::vector<Part> parts;
	uint64_t end = 0;
	for (uint32_t i = 0; i < info->subsample_count; i++)
	{
		end += info->subsamples[i].bytes_of_clear_data;
		if (info->subsamples[i].bytes_of_protected_data)
			parts.push_back({ (uint32_t)end, info->subsamples[i].bytes_of_protected_data });
		end += info->subsamples[i].bytes_of_protected_data;
	}
	if (!info->subsample_count)
	{
		parts.push_back({ 0, (uint32_t)pkt->size });
		end = pkt->size;
	}

	Result result = DECRYPTED;
	if (end > (uint64_t)pkt->size || av_packet_make_writable(pkt) < 0)
		result = FAILED;
	else if (parts.empty())
		result = CLEAR;
	else
	{
		/* the CDM decrypts only a single subsample without clear bytes:
		 * the encrypted parts of a cenc sample go to it as one block,
		 * those of a cbcs sample one by one, as inputstream.adaptive
		 * does it */
		bool cbcs = info->scheme == MKBETAG('c', 'b', 'c', 's');
		Block block = {};
		memcpy(block.iv, info->iv, FFMIN(info->iv_size, sizeof(block.iv)));
		memcpy(block.key_id, info->key_id, FFMIN(info->key_id_size, sizeof(block.key_id)));
		block.cbcs = cbcs;
		block.crypt_blocks = info->crypt_byte_block;
		block.skip_blocks = info->skip_byte_block;
		block.timestamp = pkt->pts;
		for (size_t first = 0; first < parts.size() && result == DECRYPTED;)
		{
			size_t last = cbcs ? first + 1 : parts.size();
			std::vector<uint8_t> data;
			for (size_t i = first; i < last; i++)
				data.insert(data.end(), pkt->data + parts[i].offset, pkt->data + parts[i].offset + parts[i].size);

			Message m;
			m.putValue(DECRYPT);
			m.putValue(block);
			m.put(data);
			const uint8_t *clear;
			uint32_t clear_size;
			if (!s->ask(m) || !m.getValue(result) || !m.get(clear, clear_size))
			{
				hal_info("widevine: %s has ended\n", HOST);
				result = LOST;
				break;
			}
			if (result != DECRYPTED)
				break;
			if (clear_size != data.size())
			{
				result = FAILED;
				break;
			}
			for (size_t i = first; i < last; i++)
			{
				memcpy(pkt->data + parts[i].offset, clear, parts[i].size);
				clear += parts[i].size;
			}
			first = last;
		}
	}
	av_encryption_info_free(info);
	if (result == DECRYPTED || result == CLEAR)
		av_packet_side_data_remove(pkt->side_data, &pkt->side_data_elems, AV_PKT_DATA_ENCRYPTION_INFO);
	return result;
}
