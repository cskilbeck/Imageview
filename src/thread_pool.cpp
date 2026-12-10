//////////////////////////////////////////////////////////////////////

#include "pch.h"

//////////////////////////////////////////////////////////////////////

namespace imageview
{

    void thread_pool_t::increment_thread_count()
    {
        InterlockedIncrement(&thread_count);
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT thread_pool_t::decrement_thread_count()
    {
        // The _ONLY_ thing you can do after decrementing thread_count is set thread_exit_event
        InterlockedDecrement(&thread_count);

        // also can't really check if this fails because that would involve other things
        // happening in case of failure. Also, it won't fail. FLW.
        SetEvent(thread_exit_event);
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT thread_pool_t::init()
    {
        CHK_NULL(thread_exit_event = CreateEventW(null, false, false, null));

        // leave cores for the UI thread and the requested load
        max_workers = std::clamp(static_cast<int>(std::thread::hardware_concurrency()) / 2, 2, 4);

        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////
    // workers are transient: they run until the queue is empty then exit

    HRESULT thread_pool_t::queue_work(void const *tag, std::function<void()> work)
    {
        bool start_worker = false;
        {
            std::lock_guard lock(work_mutex);
            work_queue.push_back({ tag, std::move(work) });
            if(workers_running < max_workers) {
                workers_running += 1;
                start_worker = true;
            }
        }
        if(start_worker) {
            return create_thread([this]() { work_loop(); });
        }
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    void thread_pool_t::work_loop()
    {
        while(true) {
            work_item item;
            {
                std::lock_guard lock(work_mutex);
                if(work_queue.empty()) {
                    workers_running -= 1;
                    return;
                }
                item = std::move(work_queue.front());
                work_queue.pop_front();
            }
            item.work();
        }
    }

    //////////////////////////////////////////////////////////////////////

    bool thread_pool_t::remove_work(void const *tag)
    {
        std::lock_guard lock(work_mutex);
        auto it = std::find_if(work_queue.begin(), work_queue.end(), [=](work_item const &w) { return w.tag == tag; });
        if(it == work_queue.end()) {
            return false;
        }
        work_queue.erase(it);
        return true;
    }

    //////////////////////////////////////////////////////////////////////

    int thread_pool_t::queued_work_count()
    {
        std::lock_guard lock(work_mutex);
        return static_cast<int>(work_queue.size());
    }

    int thread_pool_t::running_work_count()
    {
        std::lock_guard lock(work_mutex);
        return workers_running;
    }

    //////////////////////////////////////////////////////////////////////

    void thread_pool_t::cleanup()
    {
        // don't start any more queued work, just wait for what's running
        {
            std::lock_guard lock(work_mutex);
            work_queue.clear();
        }

        while(InterlockedCompareExchange(&thread_count, 0, 0) != 0) {

            WaitForSingleObject(thread_exit_event, INFINITE);
        }

        CloseHandle(thread_exit_event);
    }
}
