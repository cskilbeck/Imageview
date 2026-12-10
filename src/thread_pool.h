//////////////////////////////////////////////////////////////////////
// noddy thread pool functions

#pragma once

//////////////////////////////////////////////////////////////////////

namespace imageview
{

    struct thread_pool_t
    {
        HRESULT init();
        void cleanup();

        // NOTE: these create_thread... functions pass the args by value!!!

        //////////////////////////////////////////////////////////////////////
        // fire and forget a thread

        template <class FUNC, class... Args> HRESULT create_thread(FUNC function, Args... arguments)
        {
            increment_thread_count();

            auto task = std::make_shared<std::function<void()>>(
                [f = std::move(function), ... a = std::move(arguments)]() mutable { f(std::move(a)...); });

            std::thread([this, task = std::move(task)]() mutable {
                {
                    auto local = std::move(task);
                    (*local)();
                }    // destroy captures/args before signaling thread exit
                decrement_thread_count();
            }).detach();

            return S_OK;
        }

        //////////////////////////////////////////////////////////////////////
        // force a message pump to be created before returning the thread_id
        // so you can PostMessage to it safely as soon as this function returns

        template <class FUNC, class... Args>
        HRESULT create_thread_with_message_pump(uint *thread_id, FUNC function, Args... arguments)
        {
            if(thread_id == null) {
                return E_INVALIDARG;
            }

            struct ready_state
            {
                std::mutex mutex;
                std::condition_variable cv;
                bool ready{ false };
                uint id{ 0 };
            };
            auto state = std::make_shared<ready_state>();

            increment_thread_count();

            auto task = std::make_shared<std::function<void()>>(
                [f = std::move(function), ... a = std::move(arguments)]() mutable { f(std::move(a)...); });

            std::thread([this, state, task = std::move(task)]() mutable {
                // calling PeekMessage causes a message queue to be created for this thread
                MSG msg;
                PeekMessageW(&msg, reinterpret_cast<HWND>(-1), 0, 0, PM_NOREMOVE);

                // publish thread id and notify caller that the message queue exists
                {
                    std::lock_guard lock(state->mutex);
                    state->id = GetCurrentThreadId();
                    state->ready = true;
                    state->cv.notify_all();
                }

                // do the actual thing (and destroy captures before decrementing count)
                {
                    auto local = std::move(task);
                    (*local)();
                }

                decrement_thread_count();
            }).detach();

            {
                std::unique_lock lock(state->mutex);
                state->cv.wait(lock, [&]() { return state->ready; });
                *thread_id = state->id;
            }

            return S_OK;
        }

        //////////////////////////////////////////////////////////////////////
        // background work (e.g. prefetching): at most max_workers items run at once, in the
        // order they were queued. tag identifies an item so it can be promoted (see below)

        HRESULT queue_work(void const *tag, std::function<void()> work);

        // take a queued (not yet started) item out of the queue without running it, returns
        // false if it's not queued (not queued, or already running)
        bool remove_work(void const *tag);

        // for diagnostics
        int queued_work_count();
        int running_work_count();

    private:
        void increment_thread_count();
        void decrement_thread_count();
        void work_loop();

        std::mutex thread_mutex;
        std::condition_variable thread_cv;
        int thread_count{ 0 };

        struct work_item
        {
            void const *tag;
            std::function<void()> work;
        };

        std::mutex work_mutex;
        std::deque<work_item> work_queue;
        int workers_running{ 0 };
        int max_workers{ 2 };
    };
}
