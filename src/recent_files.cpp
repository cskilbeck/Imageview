#include "pch.h"

LOG_CONTEXT("recent_files");

//////////////////////////////////////////////////////////////////////

namespace
{
    //////////////////////////////////////////////////////////////////////

    struct recent_file_t
    {
        std::wstring file_path;
        FILETIME file_time;

        bool operator<(recent_file_t const &o) const
        {
            int cmp = CompareFileTime(&file_time, &o.file_time);
            if(cmp != 0) {
                return cmp > 0;    // reverse so newest first
            }
            return _wcsicmp(file_path.c_str(), o.file_path.c_str()) < 0;
        };
    };

    // set when the scan of the Recent folder is complete (or abandoned)
    HANDLE recent_files_event;

    // set to abandon the scan (at exit)
    std::atomic<bool> cancel_scan{ false };

    // protects all_files - only ever held briefly, never during the scan itself
    std::mutex recent_files_mutex;
    std::set<recent_file_t> all_files;

    void insert_or_update_recent_file(std::set<recent_file_t> &files,
                                      std::wstring const &full_path,
                                      FILETIME const &time)
    {
        for(auto it = files.begin(); it != files.end(); ++it) {
            if(_wcsicmp(it->file_path.c_str(), full_path.c_str()) == 0) {
                if(CompareFileTime(&time, &it->file_time) > 0) {
                    files.erase(it);
                    files.emplace(full_path, time);
                }
                return;
            }
        }
        files.emplace(full_path, time);
    }

#if IMAGEVIEW_AUTOMATION
    // test hook: IMAGEVIEW_TEST_SLOW_RECENT_SCAN=<ms> simulates slow shortcut resolution
    // (e.g. shortcuts to files on dead network shares)
    void test_slow_scan_delay()
    {
        if(!imageview::automation::enabled()) {
            return;
        }
        wchar_t buf[32]{};
        if(GetEnvironmentVariableW(L"IMAGEVIEW_TEST_SLOW_RECENT_SCAN", buf, _countof(buf)) == 0) {
            return;
        }
        int ms = _wtoi(buf);
        LOG_INFO(L"TEST: slowing recent files scan by {}ms", ms);
        for(int t = 0; t < ms && !cancel_scan; t += 10) {
            Sleep(10);
        }
    }
#endif
}

namespace imageview::recent_files
{
    //////////////////////////////////////////////////////////////////////

    void init()
    {
        recent_files_event = CreateEventW(null, true, false, null);

        if(recent_files_event == null) {
            fatal_error(std::format(L"Can't create event: {}", windows_error_message(GetLastError())));
        }

        std::thread([]() {

            DEFER(SetEvent(recent_files_event));
            HRESULT com_hr = CoInitialize(null);
            DEFER({
                if(SUCCEEDED(com_hr)) {
                    CoUninitialize();
                }
            });

            PWSTR recent_file_path = null;

            HRESULT folder_hr = SHGetKnownFolderPath(FOLDERID_Recent, KF_FLAG_DEFAULT, null, &recent_file_path);
            DEFER(CoTaskMemFree(recent_file_path));

            if(FAILED(folder_hr)) {
                LOG_ERROR(L"Can't get Recent folder: {}", windows_error_message(folder_hr));
                return;
            }

            wchar *wild_path;
            HRESULT hr = PathAllocCombine(recent_file_path, L"*.lnk", PATHCCH_NONE, &wild_path);
            if(FAILED(hr)) {
                LOG_ERROR(L"Can't PathAllocCombine? {}", windows_error_message(hr));
                return;
            }
            DEFER(LocalFree(wild_path));

            // build the list without holding the lock: resolving shortcuts can be very slow
            // (e.g. targets on network shares) and the UI thread calls add() for every image shown
            std::set<recent_file_t> found_files;

#if IMAGEVIEW_AUTOMATION
            test_slow_scan_delay();
#endif

            WIN32_FIND_DATAW find_data;
            HANDLE f = FindFirstFileExW(
                wild_path, FindExInfoBasic, &find_data, FindExSearchNameMatch, null, FIND_FIRST_EX_LARGE_FETCH);

            if(f != INVALID_HANDLE_VALUE) {

                DEFER(FindClose(f));

                do {

                    if(cancel_scan) {
                        LOG_INFO(L"Recent files scan cancelled");
                        return;
                    }

                    // this is a bit hacky
                    // assume that the .lnk filename is {original_filename.ext}.lnk
                    // check the file extension before resolving the shortcut (which is slow)
                    // seems to be ok...

                    std::wstring name = make_lowercase(std::wstring(find_data.cFileName));

                    if(!name.ends_with(L".lnk")) {
                        continue;
                    }

                    name = name.substr(0, name.size() - 4);

                    std::wstring extension;
                    if(FAILED(file::get_extension(name, extension))) {
                        continue;
                    }

                    bool supported;
                    if(FAILED(image::can_load_file_extension(extension, supported)) || !supported) {
                        continue;
                    }

                    // we can _probably_ load the file that this shortcut points at, but check for sure

                    std::wstring path = std::format(L"{}\\{}", recent_file_path, find_data.cFileName);

                    std::wstring full_path;
                    if(FAILED(file::path_from_shortcut(path, full_path)) || !file::exists(full_path)) {
                        continue;
                    }

                    if(FAILED(file::get_extension(full_path, extension))) {
                        continue;
                    }

                    if(FAILED(image::can_load_file_extension(extension, supported)) || !supported) {
                        continue;
                    }

                    // it's a supported file type, get access time (or fail if file no longer exists)

                    FILETIME create_time;
                    FILETIME access_time;
                    FILETIME write_time;

                    if(FAILED(file::get_time(full_path, create_time, access_time, write_time))) {
                        LOG_DEBUG(L"Missing recent file shortcut {}", name);
                        continue;
                    }

                    // ok, it exists, add it to the list of recent files using the most recent
                    // of the target file's access time or the shortcut's modification time

                    LOG_DEBUG(L"RECENT FILE: {}", name);

                    FILETIME recent_time = (CompareFileTime(&access_time, &find_data.ftLastWriteTime) > 0)
                                               ? access_time
                                               : find_data.ftLastWriteTime;

                    insert_or_update_recent_file(found_files, full_path, recent_time);

                } while(FindNextFileW(f, &find_data));
            }

            // merge (files added while scanning keep their time if it's newer)
            auto rflock = std::lock_guard{ recent_files_mutex };
            for(auto const &found : found_files) {
                insert_or_update_recent_file(all_files, found.file_path, found.file_time);
            }
        })
            .detach();
    }

    //////////////////////////////////////////////////////////////////////

    void wait_for_recent_files()
    {
        // called at exit: don't wait for the whole scan, just for the thread to notice
        // (at most one shortcut resolution)
        cancel_scan = true;
        if(recent_files_event != null) {
            WaitForSingleObject(recent_files_event, INFINITE);
            CloseHandle(recent_files_event);
            recent_files_event = null;
        }
    }

    //////////////////////////////////////////////////////////////////////

    void add(std::wstring const &filename, FILETIME const &access_time)
    {
        if(filename.empty()) {
            return;
        }

        {
            auto rflock = std::lock_guard{ recent_files_mutex };
            insert_or_update_recent_file(all_files, filename, access_time);
        }

        // don't pollute the shell's Recent Items with test files
        if(!automation::enabled()) {
            SHAddToRecentDocs(SHARD_PATHW, filename.c_str());
        }
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT get_files(std::vector<std::wstring> &filenames)
    {
        if(recent_files_event == null || WaitForSingleObject(recent_files_event, 1) != WAIT_OBJECT_0) {
            return E_NOT_SET;
        }

        auto rflock = std::lock_guard{ recent_files_mutex };

        filenames.clear();

        for(auto const &file : all_files) {
            filenames.push_back(file.file_path);
            if(filenames.size() == settings.recent_files_count) {
                break;
            }
        }
        return S_OK;
    }
}