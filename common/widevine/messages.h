/*
 * What Neutrino and widevine-host say to each other over a socket: a
 * question has one answer. Both are of the same build.
 *
 * Copyright (C) 2026-2027 Markus Volk
 *
 * License: GPL-2.0-or-later
 */
#ifndef __WIDEVINE_MESSAGES_H__
#define __WIDEVINE_MESSAGES_H__

#include <errno.h>
#include <string.h>
#include <sys/socket.h>

#include <cstdint>
#include <string>
#include <type_traits>
#include <vector>

namespace widevine
{

enum Question : uint32_t { VERSION, OPEN, DECRYPT };

/* the encrypted parts of a sample as one block */
struct Block
{
	uint8_t key_id[16];
	uint8_t iv[16];
	uint32_t cbcs;
	uint32_t crypt_blocks;
	uint32_t skip_blocks;
	int64_t timestamp;
};

/* more than that is no message */
const uint32_t MESSAGE_MAX = 64 << 20;

class Message
{
	std::vector<uint8_t> data;
	size_t at = 0;

	static bool transfer(int fd, uint8_t *p, size_t size, bool out)
	{
		while (size)
		{
			ssize_t n = out ? send(fd, p, size, MSG_NOSIGNAL) : recv(fd, p, size, 0);
			if (n < 0 && errno == EINTR)
				continue;
			if (n <= 0)
				return false;
			p += n;
			size -= n;
		}
		return true;
	}
public:
	void put(const void *p, uint32_t size)
	{
		const uint8_t *s = (const uint8_t *)&size, *d = (const uint8_t *)p;
		data.insert(data.end(), s, s + sizeof(size));
		data.insert(data.end(), d, d + size);
	}
	void put(const std::string &s) { put(s.data(), s.size()); }
	void put(const std::vector<uint8_t> &v) { put(v.data(), v.size()); }
	template <typename T> void putValue(const T &v)
	{
		static_assert(std::is_trivially_copyable<T>::value, "only plain data");
		put(&v, sizeof(v));
	}

	/* in the order they were put; false if there is no such part */
	bool get(const uint8_t *&p, uint32_t &size)
	{
		if (data.size() - at < sizeof(size))
			return false;
		memcpy(&size, data.data() + at, sizeof(size));
		if (data.size() - at - sizeof(size) < size)
			return false;
		p = data.data() + at + sizeof(size);
		at += sizeof(size) + size;
		return true;
	}
	template <typename C> bool get(C &c)
	{
		const uint8_t *p;
		uint32_t size;
		if (!get(p, size))
			return false;
		c.assign(p, p + size);
		return true;
	}
	template <typename T> bool getValue(T &v)
	{
		const uint8_t *p;
		uint32_t size;
		if (!get(p, size) || size != sizeof(v))
			return false;
		memcpy(&v, p, sizeof(v));
		return true;
	}

	/* false if the other side has gone */
	bool sendTo(int fd)
	{
		uint32_t size = data.size();
		return transfer(fd, (uint8_t *)&size, sizeof(size), true) && transfer(fd, data.data(), size, true);
	}
	bool receiveFrom(int fd)
	{
		uint32_t size;
		at = 0;
		if (!transfer(fd, (uint8_t *)&size, sizeof(size), false) || size > MESSAGE_MAX)
			return false;
		data.resize(size);
		return transfer(fd, data.data(), size, false);
	}
};

} // namespace widevine

#endif // __WIDEVINE_MESSAGES_H__
