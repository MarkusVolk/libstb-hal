#include <time.h>
#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/prctl.h>
#include <inttypes.h>
#include <cstdio>
#include <cstring>

#include <pthread.h>
#include <aio.h>

#include "record_lib.h"
#include "hal_debug.h"
#define hal_debug(args...) _hal_debug(HAL_DEBUG_RECORD, this, args)
#define hal_info(args...) _hal_info(HAL_DEBUG_RECORD, this, args)

/* helper function to call the cpp thread loop */
void *execute_record_thread(void *c)
{
	cRecord *obj = (cRecord *)c;
	obj->RecordThread();
	return NULL;
}

cRecord::cRecord(int num, int bs_dmx, int bs)
{
	dmx = NULL;
	record_thread_running = false;
	file_fd = -1;
	exit_flag = RECORD_STOPPED;
	state = REC_STATUS_OK;
	dmx_num = num;
	bufsize = bs;
	bufsize_dmx = bs_dmx;
	failureCallback = NULL;
	failureData = NULL;
	hal_info("%s %d\n", __func__, num);
}

cRecord::~cRecord()
{
	hal_info("%s: calling ::Stop()\n", __func__);
	Stop();
	hal_info("%s: end\n", __func__);
}

bool cRecord::Open(void)
{
	hal_info("%s\n", __func__);
	exit_flag = RECORD_STOPPED;
	return true;
}

#if 0
// unused
void cRecord::Close(void)
{
	hal_info("%s: \n", __func__);
}
#endif

bool cRecord::Start(int fd, unsigned short vpid, unsigned short *apids, int numpids, uint64_t)
{
	hal_info("%s: fd %d, vpid 0x%03x\n", __func__, fd, vpid);
	int i;

	if (!dmx)
		dmx = new cDemux(dmx_num);

	if (!dmx->Open(DMX_TP_CHANNEL, NULL, bufsize_dmx))
	{
		hal_info("%s: cannot open the demux\n", __func__);
		delete dmx;
		dmx = NULL;
		return false;
	}
	/* radio has no video; PID 0 would be the PAT of the whole multiplex */
	i = 0;
	if (vpid == 0 && numpids > 0)
		vpid = apids[i++];
	dmx->pesFilter(vpid);

	for (; i < numpids; i++)
		dmx->addPid(apids[i]);

	file_fd = fd;
	exit_flag = RECORD_RUNNING;
	state = REC_STATUS_OK;
	if (posix_fadvise(file_fd, 0, 0, POSIX_FADV_DONTNEED))
		perror("posix_fadvise");

	i = pthread_create(&record_thread, 0, execute_record_thread, this);
	if (i != 0)
	{
		exit_flag = RECORD_FAILED_READ;
		errno = i;
		hal_info("%s: error creating thread! (%m)\n", __func__);
		delete dmx;
		dmx = NULL;
		return false;
	}
	record_thread_running = true;
	return true;
}

bool cRecord::Stop(void)
{
	hal_info("%s\n", __func__);

	if (exit_flag != RECORD_RUNNING)
		hal_info("%s: status not RUNNING? (%d)\n", __func__, exit_flag);

	exit_flag = RECORD_STOPPED;
	if (record_thread_running)
		pthread_join(record_thread, NULL);
	record_thread_running = false;

	/* We should probably do that from the destructor... */
	if (!dmx)
		hal_info("%s: dmx == NULL?\n", __func__);
	else
		delete dmx;
	dmx = NULL;

	if (file_fd != -1)
		close(file_fd);
	else
		hal_info("%s: file_fd not open??\n", __func__);
	file_fd = -1;
	return true;
}

bool cRecord::ChangePids(unsigned short /*vpid*/, unsigned short *apids, int numapids)
{
	std::vector<pes_pids> pids;
	int j;
	bool found;
	unsigned short pid;
	hal_info("%s\n", __func__);
	if (!dmx)
	{
		hal_info("%s: DMX = NULL\n", __func__);
		return false;
	}
	pids = dmx->pesfds;
	/* the first PID is the video pid, so start with the second PID... */
	for (std::vector<pes_pids>::const_iterator i = pids.begin() + 1; i != pids.end(); ++i)
	{
		found = false;
		pid = (*i).pid;
		for (j = 0; j < numapids; j++)
		{
			if (pid == apids[j])
			{
				found = true;
				break;
			}
		}
		if (!found)
			dmx->removePid(pid);
	}
	for (j = 0; j < numapids; j++)
	{
		found = false;
		for (std::vector<pes_pids>::const_iterator i = pids.begin() + 1; i != pids.end(); ++i)
		{
			if ((*i).pid == apids[j])
			{
				found = true;
				break;
			}
		}
		if (!found)
			dmx->addPid(apids[j]);
	}
	return true;
}

bool cRecord::AddPid(unsigned short pid)
{
	std::vector<pes_pids> pids;
	hal_info("%s: \n", __func__);
	if (!dmx)
	{
		hal_info("%s: DMX = NULL\n", __func__);
		return false;
	}
	pids = dmx->pesfds;
	for (std::vector<pes_pids>::const_iterator i = pids.begin(); i != pids.end(); ++i)
	{
		if ((*i).pid == pid)
			return true; /* or is it an error to try to add the same PID twice? */
	}
	return dmx->addPid(pid);
}

/* a timeshift plays from just behind the end of the file, which must not
 * grow in steps longer than the decoder can bridge */
static const int WRITE_INTERVAL_MS = 250;

static int64_t monotonic_ms()
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

void cRecord::RecordThread()
{
	hal_info("%s: begin\n", __func__);
	char threadname[17];
	strncpy(threadname, "RecordThread", sizeof(threadname));
	threadname[16] = 0;
	prctl(PR_SET_NAME, (unsigned long)&threadname);
	int readsize = bufsize / 16;
	int buf_pos = 0;
	int count = 0;
	int queued = 0;
	bool queued_aio = false; /* a is submitted and not yet collected */
	uint8_t *buf;
	struct aiocb a;

	buf = (uint8_t *)malloc(bufsize);
	hal_info("BUFSIZE=0x%x READSIZE=0x%x\n", bufsize, readsize);
	if (!buf)
	{
		exit_flag = RECORD_FAILED_MEMORY;
		hal_info("%s: unable to allocate buffer! (out of memory)\n", __func__);
		if (failureCallback)
			failureCallback(failureData);
		hal_info("%s: end\n", __func__);
		pthread_exit(NULL);
	}

	int val = fcntl(file_fd, F_GETFL);
	if (fcntl(file_fd, F_SETFL, val | O_APPEND))
		hal_info("%s: O_APPEND? (%m)\n", __func__);

	memset(&a, 0, sizeof(a));
	a.aio_fildes = file_fd;
	a.aio_sigevent.sigev_notify = SIGEV_NONE;

	dmx->Start();
	int overflow_count = 0;
	bool overflow = false;
	int64_t full_since = 0;
	int64_t written_at = 0;
	int r = 0;
	while (exit_flag == RECORD_RUNNING)
	{
		if (buf_pos < bufsize)
		{
			if (overflow_count)
			{
				hal_info("%s: Overflow cleared after %d iterations, %d ms\n", __func__, overflow_count,
					 (int)(monotonic_ms() - full_since));
				overflow_count = 0;
			}
			int toread = bufsize - buf_pos;
			if (toread > readsize)
				toread = readsize;
			ssize_t s = dmx->Read(buf + buf_pos, toread, 50);
			hal_debug("%s: buf_pos %6d s %6d / %6d\n", __func__, buf_pos, (int)s, bufsize - buf_pos);
			if (s < 0)
			{
				if (errno != EAGAIN && (errno != EOVERFLOW || !overflow))
				{
					hal_info("%s: read failed: %m\n", __func__);
					exit_flag = RECORD_FAILED_READ;
					state = REC_STATUS_OVERFLOW;
					break;
				}
				/* the demux could not bridge the full buffer: data is lost,
				 * the medium was too slow, not just a short stall */
				if (errno == EOVERFLOW)
				{
					hal_info("%s: demux overflow after a full buffer, data lost\n", __func__);
					state = REC_STATUS_SLOW;
				}
			}
			else
			{
				overflow = false;
				buf_pos += s;
				if (count > 100)
				{
					if (buf_pos < bufsize / 2 && monotonic_ms() - written_at < WRITE_INTERVAL_MS)
						continue;
				}
				else
				{
					count += 1;
				}
			}
		}
		else
		{
			if (!overflow)
			{
				overflow_count = 0;
				full_since = monotonic_ms();
			}
			overflow = true;
			if (!(overflow_count++ % 20))
				hal_info("%s: buffer full! Overflow? (%d)\n", __func__, overflow_count);
		}
		r = 0;
		if (queued_aio)
		{
			r = aio_error(&a);
			if (r == EINPROGRESS)
			{
				hal_debug("%s: aio in progress, free: %d\n", __func__, bufsize - buf_pos);
				/* nothing to read into either: wait for the write */
				if (overflow)
				{
					const struct aiocb *list[1] = { &a };
					const struct timespec wait = { 0, 50000000 };
					aio_suspend(list, 1, &wait);
				}
				continue;
			}
			int aio_err = r; /* the errno of the finished write */
			// not calling aio_return causes a memory leak --martii
			r = aio_return(&a);
			queued_aio = false;
			if (r < 0)
			{
				exit_flag = RECORD_FAILED_FILE;
				hal_info("%s: aio_return = %d (%s)\n", __func__, r, strerror(aio_err));
				break;
			}
			else
				hal_debug("%s: aio_return = %d, free: %d\n", __func__, r, bufsize - buf_pos);
			if (posix_fadvise(file_fd, 0, 0, POSIX_FADV_DONTNEED))
				perror("posix_fadvise");
		}
		/* what the write did not take (a short write) is submitted again */
		if (r > 0)
		{
			memmove(buf, buf + r, buf_pos - r);
			buf_pos -= r;
		}
		queued = buf_pos;
		a.aio_buf = buf;
		a.aio_nbytes = queued;
		r = aio_write(&a);
		if (r)
		{
			hal_info("%s: aio_write %d (%m)\n", __func__, r);
			exit_flag = RECORD_FAILED_FILE;
			break;
		}
		queued_aio = true;
		written_at = monotonic_ms();
	}
	dmx->Stop();
	while (exit_flag != RECORD_FAILED_FILE) /* write out the unwritten buffer content */
	{
		hal_debug("%s: run-out write, buf_pos %d\n", __func__, buf_pos);
		r = 0;
		if (queued_aio)
		{
			r = aio_error(&a);
			if (r == EINPROGRESS)
			{
				usleep(50000);
				continue;
			}
			int aio_err = r;
			r = aio_return(&a);
			queued_aio = false;
			if (r < 0)
			{
				exit_flag = RECORD_FAILED_FILE;
				hal_info("%s: aio_result: %d (%s)\n", __func__, r, strerror(aio_err));
				break;
			}
		}
		if (r > 0)
		{
			memmove(buf, buf + r, buf_pos - r);
			buf_pos -= r;
		}
		if (!buf_pos)
			break;
		queued = buf_pos;
		a.aio_buf = buf;
		a.aio_nbytes = queued;
		r = aio_write(&a);
		if (r)
		{
			hal_info("%s: aio_write %d (%m)\n", __func__, r);
			exit_flag = RECORD_FAILED_FILE;
			break;
		}
		queued_aio = true;
	}
	free(buf);

#if 0
	// TODO: do we need to notify neutrino about failing recording?
	CEventServer eventServer;
	eventServer.registerEvent2(NeutrinoMessages::EVT_RECORDING_ENDED, CEventServer::INITID_NEUTRINO, "/tmp/neutrino.sock");
	stream2file_status2_t s;
	s.status = exit_flag;
	strncpy(s.filename, basename(myfilename), 512);
	s.filename[511] = '\0';
	strncpy(s.dir, dirname(myfilename), 100);
	s.dir[99] = '\0';
	eventServer.sendEvent(NeutrinoMessages::EVT_RECORDING_ENDED, CEventServer::INITID_NEUTRINO, &s, sizeof(s));
	printf("[stream2file]: pthreads exit code: %i, dir: '%s', filename: '%s' myfilename: '%s'\n", exit_flag, s.dir, s.filename, myfilename);
#endif

	if ((exit_flag != RECORD_STOPPED) && failureCallback)
		failureCallback(failureData);
	hal_info("%s: end\n", __func__);
	pthread_exit(NULL);
}

int cRecord::GetStatus()
{
	int status = state;
	switch (exit_flag)
	{
		case RECORD_RUNNING:
			break;
		case RECORD_FAILED_READ:
		case RECORD_FAILED_OVERFLOW:
			status |= REC_STATUS_OVERFLOW;
			/* fall through */
		default: /* RECORD_STOPPED and the other RECORD_FAILED_* */
			status |= REC_STATUS_STOPPED;
			break;
	}
	return status;
}

void cRecord::ResetStatus()
{
	state = REC_STATUS_OK;
}
