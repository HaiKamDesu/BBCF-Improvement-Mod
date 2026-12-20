#include "BackgroundIo.h"

#include <Windows.h>

#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace BackgroundIo
{
namespace
{
	struct Queue
	{
		std::mutex mutex;
		std::condition_variable wake;
		std::deque<std::function<void()>> jobs;
		bool started = false;
	};
	Queue g_io;         // background priority
	Queue g_pictures;   // normal priority

	void Worker(Queue* q, bool background)
	{
		// Low I/O and CPU priority for the shared thread (the game's own reads are served first).
		if (background)
			SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
		for (;;)
		{
			std::function<void()> job;
			{
				std::unique_lock<std::mutex> lock(q->mutex);
				q->wake.wait(lock, [q] { return !q->jobs.empty(); });
				job = std::move(q->jobs.front());
				q->jobs.pop_front();
			}
			try
			{
				job();
			}
			catch (...)
			{
			}
		}
	}

	void PostTo(Queue& q, bool background, std::function<void()> job, bool first)
	{
		std::lock_guard<std::mutex> lock(q.mutex);
		if (first)
			q.jobs.push_front(std::move(job));
		else
			q.jobs.push_back(std::move(job));
		if (!q.started)
		{
			q.started = true;
			std::thread(Worker, &q, background).detach();
		}
		q.wake.notify_one();
	}
}

void Post(std::function<void()> job, bool first)
{
	PostTo(g_io, true, std::move(job), first);
}

void PostPictures(std::function<void()> job, bool first)
{
	PostTo(g_pictures, false, std::move(job), first);
}
}
