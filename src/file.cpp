#include "pch.h"

LOG_CONTEXT("file");

//////////////////////////////////////////////////////////////////////

namespace
{
    struct path_parts
    {
        std::wstring drive;
        std::wstring directory;
        std::wstring filename;
        std::wstring extension;
    };

    //////////////////////////////////////////////////////////////////////
    // buffers sized for the whole path so long (\\?\) paths work

    HRESULT get_path_parts(path_parts &p, std::wstring const &filename)
    {
        size_t const len = filename.size() + 1;
        std::vector<wchar> drive(len), directory(len), name(len), extension(len);

        errno_t err = _wsplitpath_s(filename.c_str(),
                                    drive.data(),
                                    len,
                                    directory.data(),
                                    len,
                                    name.data(),
                                    len,
                                    extension.data(),
                                    len);
        if(err != 0) {
            // it's an errno, not a win32 error
            return HRESULT_FROM_WIN32(err == ERANGE ? ERROR_FILENAME_EXCED_RANGE : ERROR_BAD_PATHNAME);
        }
        p.drive = drive.data();
        p.directory = directory.data();
        p.filename = name.data();
        p.extension = extension.data();
        return S_OK;
    }
}

namespace imageview::file
{
    //////////////////////////////////////////////////////////////////////
    // loads a file, size is limited to 4GB or less
    // buffer will be cleared in case of any error, on success contains file contents
    // set cancel_event to cancel the load, it will return E_ABORT in that case
    // cancel_event can be null, in which case the load can't be cancelled
    // NOTE: this function suppresses the expected update of LastAccessTime

    HRESULT load(std::wstring const &filename, std::vector<byte> &buffer, HANDLE cancel_event)
    {
        // if we error out for any reason, free the buffer
        auto cleanup_buffer = defer::deferred([&] { buffer.clear(); });

        // check args
        if(filename.empty()) {
            return HRESULT_FROM_WIN32(ERROR_BAD_ARGUMENTS);
        }

        // create an async file handle (try with FILE_WRITE_ATTRIBUTES first so we can preserve
        // last-access time, falling back to GENERIC_READ for read-only files/locations)
        DWORD const share_mode = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
        HANDLE file_handle = CreateFileW(filename.c_str(),
                                         GENERIC_READ | FILE_WRITE_ATTRIBUTES,
                                         share_mode,
                                         null,
                                         OPEN_EXISTING,
                                         FILE_FLAG_OVERLAPPED,
                                         null);
        if(file_handle == INVALID_HANDLE_VALUE) {
            file_handle = CreateFileW(
                filename.c_str(), GENERIC_READ, share_mode, null, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, null);
        }
        if(file_handle == INVALID_HANDLE_VALUE) {
            return HRESULT_FROM_WIN32(GetLastError());
        }
        DEFER(CloseHandle(file_handle));

        // SetFileTime with these values to prevent the 'last accessed' time from being
        // updated. This is because we may be loading this file into the cache. When the
        // file is viewed, the last access time is updated explicitly.
        // See https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-setfiletime

        FILETIME do_not_update_access_time_magic_values;

        do_not_update_access_time_magic_values.dwLowDateTime = 0xffffffff;
        do_not_update_access_time_magic_values.dwHighDateTime = 0xffffffff;

        (void)SetFileTime(file_handle, null, &do_not_update_access_time_magic_values, null);

        // get the size of the file
        LARGE_INTEGER file_size;
        CHK_BOOL(GetFileSizeEx(file_handle, &file_size));

        // check 4GB file size limit
        if(file_size.HighPart != 0) {
            return HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE);
        }

        // make space in the buffer
        CHK_HR(resize_buffer(buffer, file_size.LowPart));

        // prepare for readfile
        OVERLAPPED overlapped{ 0 };
        overlapped.hEvent = CreateEventW(null, true, false, null);

        if(overlapped.hEvent == null) {
            return HRESULT_FROM_WIN32(GetLastError());
        }
        DEFER(CloseHandle(overlapped.hEvent));

        // issue the file read
        if(!ReadFile(file_handle, buffer.data(), file_size.LowPart, null, &overlapped) &&
           GetLastError() != ERROR_IO_PENDING) {

            return HRESULT_FROM_WIN32(GetLastError());
        }

        // if we return before the read completes, cancel it and wait for it to finish: the kernel
        // writes to buffer and overlapped (on this stack) and signals the event until then
        auto abandon_io = [&]() {
            CancelIoEx(file_handle, &overlapped);
            DWORD ignored;
            BOOL completed = GetOverlappedResult(file_handle, &overlapped, &ignored, TRUE);
            LOG_DEBUG(L"Read of {} abandoned ({})",
                      filename,
                      completed ? L"had completed" : windows_error_message(GetLastError()));
        };

        // wait for the file read to complete or cancel signal
        DWORD bytes_loaded;
        HANDLE handles[2] = { overlapped.hEvent, cancel_event };
        DWORD handle_count = 1;
        if(cancel_event != null) {
            handle_count = 2;
        }

#if SLOW_THINGS_DOWN    // artifically slow down file loading
        DWORD x = WaitForSingleObject(cancel_event, (std::rand() % 2000) + 1000);
        if(x == WAIT_OBJECT_0) {
            abandon_io();
            return E_ABORT;
        }
#endif

        switch(WaitForMultipleObjects(handle_count, handles, false, INFINITE)) {

        // io completed, check we got it all
        case WAIT_OBJECT_0:

            CHK_BOOL(GetOverlappedResult(file_handle, &overlapped, &bytes_loaded, false));

            if(bytes_loaded != file_size.LowPart) {

                // didn't get it all, not sure how to find out what went wrong? GetLastError isn't it...
                // this shouldn't happen because FILE_SHARE_READ but... who knows?
                return HRESULT_FROM_WIN32(ERROR_IO_INCOMPLETE);
            }
            // don't clean up the buffer, it's full of good stuff now
            cleanup_buffer.cancel();
            return S_OK;

        // cancel requested, cancel the IO and return operation aborted
        case WAIT_OBJECT_0 + 1:
            // don't check for CancelIoEx error status (the read may have just finished)
            // we want to return E_ABORT either way
            abandon_io();
            return E_ABORT;

        // this should not be possible
        case WAIT_ABANDONED:
            abandon_io();
            return E_UNEXPECTED;

        // error in WaitForMultipleObjects
        default: {
            HRESULT hr = HRESULT_FROM_WIN32(GetLastError());
            abandon_io();
            return hr;
        }
        }
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT scan_folder(std::wstring const &path,
                        scan_folder_sort_field sort_field,
                        scan_folder_sort_order order,
                        folder_scan_result **result,
                        HANDLE cancel_event)
    {
        if(result == null) {
            return HRESULT_FROM_WIN32(ERROR_BAD_ARGUMENTS);
        }

        HANDLE dir_handle = CreateFileW(path.c_str(),
                                        GENERIC_READ,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        null,
                                        OPEN_EXISTING,
                                        FILE_FLAG_BACKUP_SEMANTICS,
                                        null);

        if(dir_handle == INVALID_HANDLE_VALUE) {
            return HRESULT_FROM_WIN32(GetLastError());
        }

        DEFER(CloseHandle(dir_handle));

        BY_HANDLE_FILE_INFORMATION main_dir_info;
        CHK_NULL(GetFileInformationByHandle(dir_handle, &main_dir_info));

        if((main_dir_info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            return HRESULT_FROM_WIN32(ERROR_BAD_PATHNAME);
        }

        FILE_INFO_BY_HANDLE_CLASS info_class = FileIdBothDirectoryRestartInfo;

        // 64k for file info buffer should hold at least a few entries
        std::vector<byte> dir_info(65536);

        auto r = std::make_unique<folder_scan_result>();

        CHK_HR(file::get_full_path(path, r->path));

        std::vector<file::info> &files = r->files;

        while(true) {

            if(!GetFileInformationByHandleEx(dir_handle, info_class, dir_info.data(), (DWORD)dir_info.size())) {

                DWORD err = GetLastError();

                if(err == ERROR_MORE_DATA) {

                    dir_info.resize(dir_info.size() * 2);
                    continue;
                }

                if(err == ERROR_NO_MORE_FILES) {
                    break;
                }
                return HRESULT_FROM_WIN32(err);
            }

            info_class = FileIdBothDirectoryInfo;

            PFILE_ID_BOTH_DIR_INFO f = reinterpret_cast<PFILE_ID_BOTH_DIR_INFO>(dir_info.data());

            while(true) {

#if SLOW_THINGS_DOWN    // artifically slow down folder scanning
                if(cancel_event != null && WaitForSingleObject(cancel_event, (std::rand() % 200) + 200) == WAIT_OBJECT_0) {
                    return E_ABORT;
                }
#endif
                // scan folder can be cancelled
                if(cancel_event != null && WaitForSingleObject(cancel_event, 0) == WAIT_OBJECT_0) {
                    return E_ABORT;
                }

                // if it's a normal file (allow FILE_ATTRIBUTE_OFFLINE so OneDrive Files On-Demand placeholders are navigable)

                if((f->FileAttributes & (FILE_ATTRIBUTE_DEVICE | FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_VIRTUAL)) ==
                   0) {

                    std::wstring filename = std::wstring(f->FileName, f->FileNameLength / sizeof(wchar));

                    std::wstring extension;
                    CHK_HR(get_extension(filename, extension));

                    bool supported;
                    CHK_HR(image::can_load_file_extension(extension, supported));
                    if(supported) {

                        // it's something we can load, add it to the vector of files
                        files.emplace_back(filename, f->LastWriteTime.QuadPart, f->FileAttributes);
                    }
                }

                // break out if there are no more in this block
                if(f->NextEntryOffset == 0) {
                    break;
                }

                // skip to next entry in this block
                f = reinterpret_cast<PFILE_ID_BOTH_DIR_INFO>(reinterpret_cast<byte *>(f) + f->NextEntryOffset);
            }
        }

        // sort the files according to the order/field parameters
        std::sort(files.begin(), files.end(), [=](file::info const &a, file::info const &b) {

            // either ascending
            file::info const *pa = &a;
            file::info const *pb = &b;

            // or descending
            if(order == scan_folder_sort_order::descending) {
                pa = &b;
                pb = &a;
            }

            // by name
            uint64 fa = 0;
            uint64 fb = 0;

            // or date
            if(sort_field == scan_folder_sort_field::date) {
                fa = pa->date;
                fb = pb->date;
            }

            int64_t diff = (fa < fb) ? -1 : ((fa > fb) ? 1 : 0);

            // if date the same (or name ordering), compare names
            if(diff == 0) {
                diff = StrCmpLogicalW(pa->name.c_str(), pb->name.c_str());
            }
            return diff < 0;
        });

        *result = r.release();

        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    BOOL exists(std::wstring const &name)
    {
        DWORD x = GetFileAttributesW(name.c_str());
        DWORD const not_file = FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_DEVICE;
        return x != INVALID_FILE_ATTRIBUTES && ((x & not_file) == 0);
    }

    //////////////////////////////////////////////////////////////////////

    bool is_root_path(std::wstring const &s)
    {
        if(s.empty() || (s.back() != L'\\' && s.back() != L'/')) {
            return false;
        }
        // "\" or "/"
        if(s.size() == 1) {
            return true;
        }
        // "C:\"
        if(s.size() == 3 && iswalpha(s[0]) && s[1] == L':') {
            return true;
        }
        // "\\?\C:\" or "\\.\C:\"
        if(s.size() == 7 && (s.starts_with(L"\\\\?\\") || s.starts_with(L"\\\\.\\")) && iswalpha(s[4]) &&
           s[5] == L':') {
            return true;
        }
        // "\\?\UNC\server\share\"
        if(s.size() > 8 && _wcsnicmp(s.c_str(), L"\\\\?\\UNC\\", 8) == 0) {
            size_t sep = s.find_first_of(L"\\/", 8);
            if(sep != std::wstring::npos && sep > 8 && sep + 1 < s.size() - 1) {
                return s.find_first_of(L"\\/", sep + 1) == s.size() - 1;
            }
            return false;
        }
        // "\\server\share\"
        if(s.size() > 2 && (s[0] == L'\\' || s[0] == L'/') && (s[1] == L'\\' || s[1] == L'/') && s[2] != L'?' &&
           s[2] != L'.') {
            size_t sep = s.find_first_of(L"\\/", 2);
            if(sep != std::wstring::npos && sep > 2 && sep + 1 < s.size() - 1) {
                return s.find_first_of(L"\\/", sep + 1) == s.size() - 1;
            }
        }
        return false;
    }

    HRESULT get_path(std::wstring const &filename, std::wstring &path)
    {
        path_parts p;
        CHK_HR(get_path_parts(p, filename));
        path = p.drive + p.directory;
        if(path.empty()) {
            path = L".";
        } else if((path.back() == L'\\' || path.back() == L'/') && !is_root_path(path)) {
            path.pop_back();
        }
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    std::wstring join_path(std::wstring const &dir, std::wstring const &name)
    {
        if(dir.empty()) {
            return name;
        }
        if(dir.back() == L'\\' || dir.back() == L'/') {
            return dir + name;
        }
        return dir + L"\\" + name;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT get_barename(std::wstring const &path, std::wstring &name)
    {
        path_parts p;
        CHK_HR(get_path_parts(p, path));
        name = p.filename;
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT get_filename(std::wstring const &path, std::wstring &filename)
    {
        path_parts p;
        CHK_HR(get_path_parts(p, path));
        filename = p.filename + p.extension;
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT get_extension(std::wstring const &filename, std::wstring &extension)
    {
        path_parts p;
        CHK_HR(get_path_parts(p, filename));
        extension = p.extension;
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT get_full_path(std::wstring const &filename, std::wstring &fullpath)
    {
        DWORD size = GetFullPathNameW(filename.c_str(), 0, null, null);
        if(size == 0) {
            return HRESULT_FROM_WIN32(GetLastError());
        }
        std::wstring buf(size, L'\0');
        DWORD got = GetFullPathNameW(filename.c_str(), size, buf.data(), null);
        if(got == 0) {
            return HRESULT_FROM_WIN32(GetLastError());
        }
        if(got >= size) {
            return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
        }
        buf.resize(got);
        fullpath = std::move(buf);
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT get_size(std::wstring const &filename, uint64_t &size)
    {
        WIN32_FILE_ATTRIBUTE_DATA attr;
        CHK_BOOL(GetFileAttributesExW(filename.c_str(), GetFileExInfoStandard, &attr));
        size = (static_cast<uint64>(attr.nFileSizeHigh) << 32) | attr.nFileSizeLow;
        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT set_access_time(std::wstring const &filename, FILETIME const &time)
    {
        if(filename.empty()) {
            return HRESULT_FROM_WIN32(ERROR_BAD_ARGUMENTS);
        }

        HANDLE file_handle = CreateFileW(filename.c_str(),
                                         GENERIC_READ | FILE_WRITE_ATTRIBUTES,
                                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                         null,
                                         OPEN_EXISTING,
                                         0,
                                         null);

        if(file_handle == INVALID_HANDLE_VALUE) {
            return HRESULT_FROM_WIN32(GetLastError());
        }
        DEFER(CloseHandle(file_handle));

        CHK_BOOL(SetFileTime(file_handle, null, &time, null));

        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT get_time(std::wstring const &filename, FILETIME &create, FILETIME &access, FILETIME &write)
    {
        WIN32_FILE_ATTRIBUTE_DATA attr;
        CHK_BOOL(GetFileAttributesExW(filename.c_str(), GetFileExInfoStandard, &attr));

        create = attr.ftCreationTime;
        access = attr.ftLastAccessTime;
        write = attr.ftLastWriteTime;

        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT path_from_shortcut(std::wstring const &shortcut_filename, std::wstring &path)
    {
        ComPtr<IShellLinkW> shell_link;
        CHK_HR(CoCreateInstance(CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&shell_link)));

        ComPtr<IPersistFile> persist_file;
        CHK_HR(shell_link.As(&persist_file));

        CHK_HR(persist_file->Load(shortcut_filename.c_str(), STGM_READ));

        LPITEMIDLIST item_id_list = null;
        CHK_HR(shell_link->GetIDList(&item_id_list));
        if(item_id_list == null) {
            return E_FAIL;
        }
        DEFER(CoTaskMemFree(item_id_list));

        PWSTR target_path = null;
        CHK_HR(SHGetNameFromIDList(item_id_list, SIGDN_FILESYSPATH, &target_path));
        DEFER(CoTaskMemFree(target_path));

        path = target_path;

        return S_OK;
    }

    //////////////////////////////////////////////////////////////////////

    HRESULT paths_are_different(std::wstring const &a, std::wstring const &b, bool &differ)
    {
        // an empty path (e.g. no current folder yet) is only the same as another empty one
        if(a.empty() || b.empty()) {
            differ = a.empty() != b.empty();
            return S_OK;
        }

        auto normalize = [](std::wstring const &path, std::wstring &out) -> HRESULT {
            std::wstring full;
            CHK_HR(get_full_path(path, full));

            PWSTR canon = null;
            CHK_HR(PathAllocCanonicalize(full.c_str(), PATHCCH_ALLOW_LONG_PATHS, &canon));
            DEFER(LocalFree(canon));

            out = canon;
            if(out.starts_with(L"\\\\?\\UNC\\")) {
                out = L"\\\\" + out.substr(8);
            } else if(out.starts_with(L"\\\\?\\")) {
                out.erase(0, 4);
            }
            while(out.size() > 1 && (out.back() == L'\\' || out.back() == L'/') && !is_root_path(out)) {
                out.pop_back();
            }
            return S_OK;
        };

        std::wstring na;
        std::wstring nb;
        CHK_HR(normalize(a, na));
        CHK_HR(normalize(b, nb));

        differ = na.size() != nb.size() ||
                 CompareStringOrdinal(na.data(), static_cast<int>(na.size()), nb.data(), static_cast<int>(nb.size()), TRUE) !=
                     CSTR_EQUAL;

        return S_OK;
    }
}
