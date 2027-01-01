/*
 * widevine-host: the Widevine CDM for one stream. Neutrino starts it with
 * the directory of the CDM and a socket as standard input, asks it for a
 * license and has the samples decrypted; see common/widevine. Only the
 * decrypt path is used, the frames go to the player's own decoders.
 *
 * Copyright (C) 2026-2027 Markus Volk
 *
 * License: GPL-2.0-or-later
 */

#include <config.h>

#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <mutex>
#include <thread>

#include <curl/curl.h>

#include "hal_debug.h"
#include "widevine/cdm/content_decryption_module.h"
#include "widevine/messages.h"
#include "widevine_hal.h"

#define hal_debug(args...) _hal_debug(HAL_DEBUG_PLAYER, NULL, args)
#define hal_info(args...) _hal_info(HAL_DEBUG_PLAYER, NULL, args)

extern int debuglevel;

static const char KEY_SYSTEM[] = "com.widevine.alpha";

namespace
{

struct Module
{
	cdm::ContentDecryptionModule_10 *(*create)(int, const char *, uint32_t, GetCdmHostFunc, void *) = nullptr;
	const char *(*version)() = nullptr;

	/* false with the reason in error */
	bool load(const std::string &dir, std::string &error)
	{
		std::string path = dir + "/libwidevinecdm.so";
		void *handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
		if (!handle)
		{
			const char *e = dlerror();
			error = e ? e : path + ": cannot be loaded";
			return false;
		}
		auto init = (void (*)())dlsym(handle, "InitializeCdmModule_4");
		create = (decltype(create))dlsym(handle, "CreateCdmInstance");
		version = (decltype(version))dlsym(handle, "GetCdmVersion");
		if (!init || !create || !version)
		{
			error = path + ": not a CDM of module version 4";
			return false;
		}
		init();
		return true;
	}
};

class Buffer : public cdm::Buffer
{
	std::vector<uint8_t> data;
	uint32_t size = 0;
public:
	explicit Buffer(uint32_t capacity) : data(capacity) {}
	void Destroy() override { delete this; }
	uint32_t Capacity() const override { return data.size(); }
	uint8_t *Data() override { return data.data(); }
	void SetSize(uint32_t s) override { size = s; }
	uint32_t Size() const override { return size; }
};

class DecryptedBlock : public cdm::DecryptedBlock
{
	cdm::Buffer *buffer = nullptr;
	int64_t timestamp = 0;
public:
	~DecryptedBlock() { if (buffer) buffer->Destroy(); }
	void SetDecryptedBuffer(cdm::Buffer *b) override { buffer = b; }
	cdm::Buffer *DecryptedBuffer() override { return buffer; }
	void SetTimestamp(int64_t t) override { timestamp = t; }
	int64_t Timestamp() const override { return timestamp; }
};

/* the CDM asks for storage even without persistent state; it lives as
 * long as the session */
class MemoryFile : public cdm::FileIO
{
	std::map<std::string, std::vector<uint8_t>> &files;
	cdm::FileIOClient *client;
	std::string name;
public:
	MemoryFile(std::map<std::string, std::vector<uint8_t>> &f, cdm::FileIOClient *c) : files(f), client(c) {}
	void Open(const char *n, uint32_t size) override
	{
		name.assign(n, size);
		client->OnOpenComplete(cdm::FileIOClient::Status::kSuccess);
	}
	void Read() override
	{
		std::vector<uint8_t> &d = files[name];
		client->OnReadComplete(cdm::FileIOClient::Status::kSuccess, d.data(), d.size());
	}
	void Write(const uint8_t *data, uint32_t size) override
	{
		files[name].assign(data, data + size);
		client->OnWriteComplete(cdm::FileIOClient::Status::kSuccess);
	}
	void Close() override { delete this; }
};

size_t append(char *p, size_t size, size_t n, void *out)
{
	((std::string *)out)->append(p, size * n);
	return size * n;
}

/* the license request: a POST of the challenge, raw */
bool http_post(const std::string &url, const std::string &headers, const std::string &body,
	       std::string &answer, std::string &error)
{
	static std::once_flag once;
	std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
	CURL *curl = curl_easy_init();
	if (!curl)
	{
		error = "curl_easy_init failed";
		return false;
	}
	curl_slist *list = nullptr;
	bool content_type = false;
	size_t begin = 0;
	while (begin < headers.size())
	{
		size_t end = headers.find('\n', begin);
		std::string line = headers.substr(begin, end == std::string::npos ? std::string::npos : end - begin);
		begin = end == std::string::npos ? headers.size() : end + 1;
		if (!line.empty() && line.back() == '\r')
			line.pop_back();
		if (line.empty())
			continue;
		if (!strncasecmp(line.c_str(), "content-type:", 13))
			content_type = true;
		list = curl_slist_append(list, line.c_str());
	}
	if (!content_type)
		list = curl_slist_append(list, "Content-Type: application/octet-stream");
	curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
	curl_easy_setopt(curl, CURLOPT_HTTPHEADER, list);
	curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.data());
	curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)body.size());
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, append);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, &answer);
	curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
	curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
	curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
	curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
	CURLcode r = curl_easy_perform(curl);
	long status = 0;
	curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
	curl_slist_free_all(list);
	curl_easy_cleanup(curl);
	if (r != CURLE_OK)
	{
		error = std::string("license request: ") + curl_easy_strerror(r);
		return false;
	}
	if (status != 200)
	{
		error = "license request: HTTP " + std::to_string(status) + " " + answer.substr(0, 200);
		return false;
	}
	return true;
}

struct Session : public cdm::Host_10
{
	cdm::ContentDecryptionModule_10 *cdm = nullptr;
	/* every call into the CDM; its callbacks come on the calling thread */
	std::recursive_mutex cdm_lock;

	/* what the callbacks report */
	std::mutex lock;
	std::condition_variable cond;
	std::string session_id;
	std::string challenge;
	uint32_t usable = 0;
	std::string rejected;

	std::mutex timer_lock;
	std::condition_variable timer_cond;
	std::multimap<std::chrono::steady_clock::time_point, void *> timers;

	std::map<std::string, std::vector<uint8_t>> files;

	static void *host(int version, void *self)
	{
		return version == cdm::Host_10::kVersion ? static_cast<cdm::Host_10 *>((Session *)self) : nullptr;
	}

	bool wait(const std::function<bool()> &done, int ms)
	{
		std::unique_lock<std::mutex> l(lock);
		return cond.wait_for(l, std::chrono::milliseconds(ms), [&] { return done() || !rejected.empty(); }) && rejected.empty();
	}

	void runTimers()
	{
		std::unique_lock<std::mutex> l(timer_lock);
		while (true)
		{
			if (timers.empty())
			{
				timer_cond.wait(l);
				continue;
			}
			auto first = timers.begin();
			if (timer_cond.wait_until(l, first->first) == std::cv_status::no_timeout)
				continue;
			first = timers.begin();
			if (first == timers.end() || first->first > std::chrono::steady_clock::now())
				continue;
			void *context = first->second;
			timers.erase(first);
			l.unlock();
			{
				std::lock_guard<std::recursive_mutex> c(cdm_lock);
				cdm->TimerExpired(context);
			}
			l.lock();
		}
	}

	/* cdm::Host_10 */
	cdm::Buffer *Allocate(uint32_t capacity) override { return new Buffer(capacity); }
	void SetTimer(int64_t delay_ms, void *context) override
	{
		{
			std::lock_guard<std::mutex> l(timer_lock);
			timers.emplace(std::chrono::steady_clock::now() + std::chrono::milliseconds(delay_ms), context);
		}
		timer_cond.notify_all();
	}
	cdm::Time GetCurrentWallTime() override
	{
		timespec t;
		clock_gettime(CLOCK_REALTIME, &t);
		return t.tv_sec + t.tv_nsec / 1e9;
	}
	void OnInitialized(bool success) override
	{
		if (!success)
			hal_info("widevine: the CDM did not initialise\n");
	}
	void OnResolveKeyStatusPromise(uint32_t, cdm::KeyStatus) override {}
	void OnResolveNewSessionPromise(uint32_t, const char *id, uint32_t size) override
	{
		std::lock_guard<std::mutex> l(lock);
		session_id.assign(id, size);
		cond.notify_all();
	}
	void OnResolvePromise(uint32_t) override {}
	void OnRejectPromise(uint32_t promise, cdm::Exception e, uint32_t code, const char *msg, uint32_t size) override
	{
		std::lock_guard<std::mutex> l(lock);
		rejected = "CDM promise " + std::to_string(promise) + " rejected (" + std::to_string((unsigned)e) + "/" +
			   std::to_string(code) + "): " + std::string(msg, size);
		cond.notify_all();
	}
	void OnSessionMessage(const char *, uint32_t, cdm::MessageType type, const char *msg, uint32_t size) override
	{
		std::lock_guard<std::mutex> l(lock);
		if (type == cdm::kLicenseRequest)
			challenge.assign(msg, size);
		else
			hal_info("widevine: session message of type %u not handled\n", (unsigned)type);
		cond.notify_all();
	}
	void OnSessionKeysChange(const char *, uint32_t, bool, const cdm::KeyInformation *keys, uint32_t count) override
	{
		std::lock_guard<std::mutex> l(lock);
		usable = 0;
		for (uint32_t i = 0; i < count; i++)
		{
			if (keys[i].status == cdm::kUsable)
			{
				usable++;
				continue;
			}
			char kid[33] = "";
			for (uint32_t k = 0; k < keys[i].key_id_size && k < 16; k++)
				snprintf(kid + 2 * k, 3, "%02x", keys[i].key_id[k]);
			hal_debug("widevine: key %s is not usable (%u)\n", kid, (unsigned)keys[i].status);
		}
		hal_debug("widevine: %u keys, %u usable\n", count, usable);
		cond.notify_all();
	}

	void OnExpirationChange(const char *, uint32_t, cdm::Time) override {}
	void OnSessionClosed(const char *, uint32_t) override {}
	void SendPlatformChallenge(const char *, uint32_t, const char *, uint32_t) override
	{
		cdm::PlatformChallengeResponse none = {};
		cdm->OnPlatformChallengeResponse(none);
	}
	void EnableOutputProtection(uint32_t) override {}
	void QueryOutputProtectionStatus() override
	{
		cdm->OnQueryOutputProtectionStatus(cdm::kQuerySucceeded, 0, 0);
	}
	void OnDeferredInitializationDone(cdm::StreamType, cdm::Status) override {}
	cdm::FileIO *CreateFileIO(cdm::FileIOClient *client) override { return new MemoryFile(files, client); }
	void RequestStorageId(uint32_t version) override { cdm->OnStorageId(version, nullptr, 0); }

	bool create(const Module &m, std::string &error)
	{
		cdm = m.create(cdm::ContentDecryptionModule_10::kVersion, KEY_SYSTEM, strlen(KEY_SYSTEM), host, this);
		if (!cdm)
			error = "the CDM offers no instance of interface 10";
		return cdm;
	}

	bool open(const std::string &init_data, const std::string &license_url, const std::string &headers,
		  const std::vector<uint8_t> &certificate, std::string &error);
	cWidevine::Result decrypt(const widevine::Block &block, const uint8_t *data, uint32_t size, DecryptedBlock &out);
};

bool Session::open(const std::string &init_data, const std::string &license_url, const std::string &headers,
		   const std::vector<uint8_t> &certificate, std::string &error)
{
	std::thread(&Session::runTimers, this).detach();
	{
		std::lock_guard<std::recursive_mutex> c(cdm_lock);
		cdm->Initialize(false, false, false);
		if (!certificate.empty())
			cdm->SetServerCertificate(1, certificate.data(), certificate.size());
		cdm->CreateSessionAndGenerateRequest(2, cdm::kTemporary, cdm::kCenc, (const uint8_t *)init_data.data(), init_data.size());
	}
	if (!wait([this] { return !challenge.empty() && !session_id.empty(); }, 5000))
	{
		error = rejected.empty() ? "the CDM made no license request" : rejected;
		return false;
	}
	std::string license;
	if (!http_post(license_url, headers, challenge, license, error))
		return false;
	{
		std::lock_guard<std::recursive_mutex> c(cdm_lock);
		cdm->UpdateSession(3, session_id.data(), session_id.size(), (const uint8_t *)license.data(), license.size());
	}
	if (!wait([this] { return usable > 0; }, 5000))
	{
		error = rejected.empty() ? "the license holds no usable key" : rejected;
		return false;
	}
	hal_info("widevine: session %s, %u usable keys\n", session_id.c_str(), usable);
	return true;
}

cWidevine::Result Session::decrypt(const widevine::Block &block, const uint8_t *data, uint32_t size, DecryptedBlock &out)
{
	cdm::SubsampleEntry whole = { 0, size };
	cdm::InputBuffer_2 in = {};
	in.data = data;
	in.data_size = size;
	in.encryption_scheme = block.cbcs ? cdm::EncryptionScheme::kCbcs : cdm::EncryptionScheme::kCenc;
	in.key_id = block.key_id;
	in.key_id_size = sizeof(block.key_id);
	in.iv = block.iv;
	in.iv_size = sizeof(block.iv);
	in.subsamples = &whole;
	in.num_subsamples = 1;
	in.pattern = { block.crypt_blocks, block.skip_blocks };
	in.timestamp = block.timestamp;

	cdm::Status status;
	{
		std::lock_guard<std::recursive_mutex> c(cdm_lock);
		status = cdm->Decrypt(in, &out);
	}
	if (status == cdm::kSuccess && out.DecryptedBuffer() && out.DecryptedBuffer()->Size() == size)
		return cWidevine::DECRYPTED;
	static int reported;
	if (reported++ < 5)
		hal_info("widevine: decrypt of %u bytes failed, status %u\n", size, (unsigned)status);
	return status == cdm::kNoKey ? cWidevine::NO_KEY : cWidevine::FAILED;
}

/* false if it is not understood */
bool answer(widevine::Message &m, const Module &module, const std::string &broken, Session &session)
{
	uint32_t question;
	if (!m.getValue(question))
		return false;
	widevine::Message reply;
	std::string error = broken;
	switch (question)
	{
	case widevine::VERSION:
	{
		bool ok = error.empty() && session.create(module, error);
		reply.putValue((uint32_t)ok);
		reply.put(ok ? std::string(module.version()) : error);
		break;
	}
	case widevine::OPEN:
	{
		std::string init_data, url, headers;
		std::vector<uint8_t> certificate;
		if (session.cdm || !m.get(init_data) || !m.get(url) || !m.get(headers) || !m.get(certificate))
			return false;
		if (!error.empty())
			error = "no Widevine CDM: " + error;
		bool ok = error.empty() && session.create(module, error) &&
			  session.open(init_data, url, headers, certificate, error);
		reply.putValue((uint32_t)ok);
		reply.put(error);
		break;
	}
	case widevine::DECRYPT:
	{
		widevine::Block block;
		const uint8_t *data;
		uint32_t size;
		if (!session.cdm || !m.getValue(block) || !m.get(data, size))
			return false;
		DecryptedBlock out;
		cWidevine::Result result = session.decrypt(block, data, size, out);
		reply.putValue(result);
		reply.put(result == cWidevine::DECRYPTED ? out.DecryptedBuffer()->Data() : data, result == cWidevine::DECRYPTED ? size : 0);
		break;
	}
	default:
		return false;
	}
	return reply.sendTo(STDIN_FILENO);
}

} // namespace

int main(int argc, char **argv)
{
	if (argc != 2)
	{
		fprintf(stderr, "%s is started by Neutrino\n", argv[0]);
		return 1;
	}
	const char *debug = getenv("HAL_DEBUG");
	debuglevel = debug ? strtol(debug, NULL, 0) : 0;

	Module module;
	std::string broken;
	if (module.load(argv[1], broken))
		hal_info("widevine: CDM %s from %s\n", module.version(), argv[1]);
	Session session;
	widevine::Message m;
	while (m.receiveFrom(STDIN_FILENO) && answer(m, module, broken, session))
		;
	/* threads of the CDM may still run */
	_exit(0);
}
