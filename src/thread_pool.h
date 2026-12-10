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

            std::thread(

                [this, function](Args... args) {

                    function(args...);

                    decrement_thread_count();
                },
                arguments...)
                .detach();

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

            HANDLE msg_q_created;
            CHK_NULL(msg_q_created = CreateEvent(null, false, false, null));

            DEFER(CloseHandle(msg_q_created));

            increment_thread_count();

            std::thread thread = std::thread(

                [this, function](HANDLE ev, Args... args) {

                    // calling PeekMessage causes a message queue to be created for this thread
                    MSG msg;
                    PeekMessage(&msg, (HWND)-1, 0, 0, PM_NOREMOVE);

                    // set the message_q_created event after creating the message queue
                    SetEvent(ev);

                    // do the actual thing
                    function(args...);

                    // notify main thread that we're done
                    decrement_thread_count();
                },
                msg_q_created,
                arguments...);

            uint id;
            CHK_BOOL(id = GetThreadId(thread.native_handle()));

            // wait for the thread to create its message queue
            if(WaitForSingleObject(msg_q_created, INFINITE) != WAIT_OBJECT_0) {
                return HRESULT_FROM_WIN32(GetLastError());
            }

            thread.detach();

            *thread_id = id;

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
        HRESULT decrement_thread_count();
        void work_loop();

        LONG thread_count{ 0 };
        HANDLE thread_exit_event{ null };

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