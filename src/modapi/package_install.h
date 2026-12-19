// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace mc::modapi::detail {

// Windows file APIs still enforce MAX_PATH unless the path uses an extended
// prefix. Public package operations accept ordinary paths and extend them at
// the boundary so cache extraction, locking and atomic publish work for deep
// destinations as well as short ones.
inline std::filesystem::path windows_extended_path(const std::filesystem::path& path) {
#if defined(_WIN32)
  namespace fs = std::filesystem;
  std::error_code ec;
  fs::path absolute = path.is_absolute() ? path : fs::absolute(path, ec);
  if (ec)
    absolute = path;
  std::wstring text = absolute.lexically_normal().wstring();
  for (wchar_t& c : text)
    if (c == L'/')
      c = L'\\';
  if (text.rfind(LR"(\\?\)", 0) == 0 || text.rfind(LR"(\\.\)", 0) == 0)
    return fs::path(text);
  if (text.rfind(LR"(\\)", 0) == 0)
    return fs::path(LR"(\\?\UNC\)" + text.substr(2));
  if (text.size() >= 2 && text[1] == L':')
    return fs::path(LR"(\\?\)" + text);
  return absolute;
#else
  return path;
#endif
}

#if defined(_WIN32)
inline std::string windows_utf8(const std::wstring& text) {
  if (text.empty())
    return {};
  const int bytes = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                        nullptr, 0, nullptr, nullptr);
  if (bytes <= 0)
    return {};
  std::string out(static_cast<std::size_t>(bytes), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), bytes,
                      nullptr, nullptr);
  return out;
}

inline std::error_code windows_error(DWORD code) {
  return std::error_code(static_cast<int>(code), std::system_category());
}
#endif

// Portable filesystem operations for package staging and installation. MinGW's
// libstdc++ filesystem does not handle \\?\ extended-length paths, so the
// Windows implementations call the wide Win32 APIs directly with an extended
// path for every operation. POSIX keeps the normal std::filesystem behavior.
struct PortablePathStatus {
  bool exists = false;
  bool directory = false;
  bool symlink = false;
  bool regular = false;
};

struct PortableDirectoryEntry {
  std::filesystem::path path;
  std::string name;
  bool directory = false;
  bool symlink = false;
};

inline bool portable_path_status(const std::filesystem::path& path, PortablePathStatus* out,
                                 std::error_code& ec) {
  namespace fs = std::filesystem;
  ec.clear();
  *out = PortablePathStatus{};
#if defined(_WIN32)
  const std::wstring wide = windows_extended_path(path).wstring();
  const DWORD attrs = GetFileAttributesW(wide.c_str());
  if (attrs == INVALID_FILE_ATTRIBUTES) {
    const DWORD code = GetLastError();
    if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND)
      return true;
    ec = windows_error(code);
    return false;
  }
  out->exists = true;
  out->directory = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
  out->symlink = (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
  out->regular = !out->directory && !out->symlink;
  return true;
#else
  const fs::file_status status = fs::symlink_status(path, ec);
  if (ec == std::errc::no_such_file_or_directory) {
    ec.clear();
    return true;
  }
  if (ec)
    return false;
  out->exists = status.type() != fs::file_type::not_found && status.type() != fs::file_type::none;
  out->directory = fs::is_directory(status);
  out->symlink = fs::is_symlink(status);
  out->regular = fs::is_regular_file(status);
  return true;
#endif
}

inline bool portable_create_directory(const std::filesystem::path& path, std::error_code& ec) {
  ec.clear();
#if defined(_WIN32)
  const std::wstring wide = windows_extended_path(path).wstring();
  if (CreateDirectoryW(wide.c_str(), nullptr))
    return true;
  const DWORD code = GetLastError();
  if (code == ERROR_ALREADY_EXISTS)
    return false;
  ec = windows_error(code);
  return false;
#else
  return std::filesystem::create_directory(path, ec);
#endif
}

inline bool portable_create_directories(const std::filesystem::path& path, std::error_code& ec) {
  ec.clear();
#if defined(_WIN32)
  if (path.empty())
    return false;
  const std::wstring wide = windows_extended_path(path).wstring();
  std::size_t root_end = 0;
  if (wide.rfind(L"\\\\?\\UNC\\", 0) == 0) {
    const std::size_t server_slash = wide.find(L'\\', 8);
    if (server_slash == std::wstring::npos) {
      ec = windows_error(ERROR_INVALID_NAME);
      return false;
    }
    const std::size_t share_slash = wide.find(L'\\', server_slash + 1);
    root_end = share_slash == std::wstring::npos ? wide.size() : share_slash + 1;
  } else if (wide.rfind(L"\\\\?\\", 0) == 0) {
    const std::size_t colon = wide.find(L':', 4);
    if (colon == std::wstring::npos) {
      ec = windows_error(ERROR_INVALID_NAME);
      return false;
    }
    root_end = colon + 1;
    if (root_end < wide.size() && wide[root_end] == L'\\')
      ++root_end;
  }
  std::size_t end = wide.size();
  while (end > root_end && (wide[end - 1] == L'\\' || wide[end - 1] == L'/'))
    --end;
  bool created = false;
  for (std::size_t i = root_end; i <= end; ++i) {
    if (i != end && wide[i] != L'\\' && wide[i] != L'/')
      continue;
    if (i == root_end)
      continue;
    const std::wstring prefix = wide.substr(0, i);
    if (CreateDirectoryW(prefix.c_str(), nullptr)) {
      created = true;
      continue;
    }
    const DWORD code = GetLastError();
    if (code == ERROR_ALREADY_EXISTS) {
      const DWORD attrs = GetFileAttributesW(prefix.c_str());
      if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        ec = windows_error(ERROR_ALREADY_EXISTS);
        return false;
      }
      continue;
    }
    ec = windows_error(code);
    return false;
  }
  return created;
#else
  return std::filesystem::create_directories(path, ec);
#endif
}

inline bool portable_remove(const std::filesystem::path& path, std::error_code& ec) {
  ec.clear();
#if defined(_WIN32)
  const std::wstring wide = windows_extended_path(path).wstring();
  const DWORD attrs = GetFileAttributesW(wide.c_str());
  if (attrs == INVALID_FILE_ATTRIBUTES) {
    const DWORD code = GetLastError();
    if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND)
      return true;
    ec = windows_error(code);
    return false;
  }
  const BOOL removed = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0 ? RemoveDirectoryW(wide.c_str())
                                                               : DeleteFileW(wide.c_str());
  if (!removed) {
    const DWORD code = GetLastError();
    if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND)
      return true;
    ec = windows_error(code);
    return false;
  }
  return true;
#else
  std::filesystem::remove(path, ec);
  return !ec;
#endif
}

inline bool portable_remove_all(const std::filesystem::path& path, std::error_code& ec) {
  ec.clear();
#if defined(_WIN32)
  if (path.empty())
    return true;
  const std::function<bool(const std::wstring&)> remove_tree = [&](const std::wstring& wide) {
    const DWORD attrs = GetFileAttributesW(wide.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
      const DWORD code = GetLastError();
      if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND)
        return true;
      ec = windows_error(code);
      return false;
    }
    if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
        (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
      const BOOL removed = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0 ? RemoveDirectoryW(wide.c_str())
                                                                   : DeleteFileW(wide.c_str());
      if (removed)
        return true;
      const DWORD code = GetLastError();
      if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND)
        return true;
      ec = windows_error(code);
      return false;
    }
    std::wstring pattern = wide;
    if (!pattern.empty() && pattern.back() != L'\\')
      pattern.push_back(L'\\');
    pattern.push_back(L'*');
    WIN32_FIND_DATAW data{};
    HANDLE find = FindFirstFileW(pattern.c_str(), &data);
    if (find != INVALID_HANDLE_VALUE) {
      do {
        if (std::wcscmp(data.cFileName, L".") == 0 || std::wcscmp(data.cFileName, L"..") == 0)
          continue;
        std::wstring child = wide;
        if (!child.empty() && child.back() != L'\\')
          child.push_back(L'\\');
        child += data.cFileName;
        if (!remove_tree(child)) {
          FindClose(find);
          return false;
        }
      } while (FindNextFileW(find, &data));
      const DWORD code = GetLastError();
      FindClose(find);
      if (code != ERROR_NO_MORE_FILES && code != ERROR_FILE_NOT_FOUND) {
        ec = windows_error(code);
        return false;
      }
    } else {
      const DWORD code = GetLastError();
      if (code != ERROR_FILE_NOT_FOUND && code != ERROR_PATH_NOT_FOUND) {
        ec = windows_error(code);
        return false;
      }
    }
    if (RemoveDirectoryW(wide.c_str()))
      return true;
    const DWORD code = GetLastError();
    if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND)
      return true;
    ec = windows_error(code);
    return false;
  };
  return remove_tree(windows_extended_path(path).wstring());
#else
  std::filesystem::remove_all(path, ec);
  return !ec;
#endif
}

inline bool portable_list_directory(const std::filesystem::path& parent,
                                    std::vector<PortableDirectoryEntry>* entries,
                                    std::error_code& ec) {
  namespace fs = std::filesystem;
  ec.clear();
  entries->clear();
#if defined(_WIN32)
  std::wstring pattern = windows_extended_path(parent).wstring();
  if (!pattern.empty() && pattern.back() != L'\\')
    pattern.push_back(L'\\');
  pattern.push_back(L'*');
  WIN32_FIND_DATAW data{};
  HANDLE find = FindFirstFileW(pattern.c_str(), &data);
  if (find == INVALID_HANDLE_VALUE) {
    const DWORD code = GetLastError();
    if (code == ERROR_FILE_NOT_FOUND) {
      const DWORD attrs = GetFileAttributesW(windows_extended_path(parent).wstring().c_str());
      if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0)
        return true;
    }
    ec = windows_error(code);
    return false;
  }
  do {
    if (std::wcscmp(data.cFileName, L".") == 0 || std::wcscmp(data.cFileName, L"..") == 0)
      continue;
    PortableDirectoryEntry entry;
    entry.name = windows_utf8(data.cFileName);
    entry.path = parent / fs::path(std::wstring(data.cFileName));
    entry.directory = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    entry.symlink = (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    entries->push_back(std::move(entry));
  } while (FindNextFileW(find, &data));
  const DWORD code = GetLastError();
  FindClose(find);
  if (code != ERROR_NO_MORE_FILES) {
    ec = windows_error(code);
    return false;
  }
  return true;
#else
  fs::directory_iterator it(parent, ec);
  if (ec)
    return false;
  for (const fs::directory_iterator end; it != end; it.increment(ec)) {
    if (ec)
      return false;
    PortableDirectoryEntry entry;
    entry.path = it->path();
    entry.name = entry.path.filename().string();
    std::error_code status_ec;
    const fs::file_status status = it->symlink_status(status_ec);
    if (status_ec) {
      ec = status_ec;
      return false;
    }
    entry.directory = fs::is_directory(status);
    entry.symlink = fs::is_symlink(status);
    entries->push_back(std::move(entry));
  }
  return !ec;
#endif
}

inline bool portable_read_file(const std::filesystem::path& path, std::vector<uint8_t>* out,
                               std::error_code& ec) {
  ec.clear();
  out->clear();
#if defined(_WIN32)
  const std::wstring wide = windows_extended_path(path).wstring();
  HANDLE file = CreateFileW(wide.c_str(), GENERIC_READ,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    ec = windows_error(GetLastError());
    return false;
  }
  LARGE_INTEGER size{};
  if (!GetFileSizeEx(file, &size) || size.QuadPart < 0) {
    ec = windows_error(GetLastError());
    CloseHandle(file);
    return false;
  }
  out->resize(static_cast<std::size_t>(size.QuadPart));
  std::size_t offset = 0;
  while (offset < out->size()) {
    const DWORD want = static_cast<DWORD>(
        std::min<std::size_t>(out->size() - offset, static_cast<std::size_t>(1u << 20)));
    DWORD got = 0;
    if (!ReadFile(file, out->data() + offset, want, &got, nullptr) || got == 0) {
      ec = windows_error(GetLastError());
      CloseHandle(file);
      out->clear();
      return false;
    }
    offset += got;
  }
  CloseHandle(file);
  return true;
#else
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    ec = std::make_error_code(std::errc::io_error);
    return false;
  }
  out->assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  if (in.bad()) {
    ec = std::make_error_code(std::errc::io_error);
    out->clear();
    return false;
  }
  return true;
#endif
}

inline bool portable_write_file(const std::filesystem::path& path, const void* data,
                                std::size_t size, std::error_code& ec) {
  ec.clear();
#if defined(_WIN32)
  const std::wstring wide = windows_extended_path(path).wstring();
  HANDLE file = CreateFileW(wide.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) {
    ec = windows_error(GetLastError());
    return false;
  }
  const char* bytes = static_cast<const char*>(data);
  std::size_t offset = 0;
  while (offset < size) {
    const DWORD chunk = static_cast<DWORD>(
        std::min<std::size_t>(size - offset, static_cast<std::size_t>(1u << 20)));
    DWORD written = 0;
    if (!WriteFile(file, bytes + offset, chunk, &written, nullptr) || written == 0) {
      ec = windows_error(GetLastError());
      CloseHandle(file);
      return false;
    }
    offset += written;
  }
  if (!CloseHandle(file)) {
    ec = windows_error(GetLastError());
    return false;
  }
  return true;
#else
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) {
    ec = std::make_error_code(std::errc::io_error);
    return false;
  }
  if (size != 0)
    out.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
  out.close();
  if (!out) {
    ec = std::make_error_code(std::errc::io_error);
    return false;
  }
  return true;
#endif
}

inline bool portable_file_size(const std::filesystem::path& path, uint64_t* size,
                               std::error_code& ec) {
  ec.clear();
#if defined(_WIN32)
  const std::wstring wide = windows_extended_path(path).wstring();
  WIN32_FILE_ATTRIBUTE_DATA data{};
  if (!GetFileAttributesExW(wide.c_str(), GetFileExInfoStandard, &data)) {
    ec = windows_error(GetLastError());
    return false;
  }
  *size = (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
  return true;
#else
  *size = std::filesystem::file_size(path, ec);
  return !ec;
#endif
}

inline bool portable_copy_tree(const std::filesystem::path& source,
                               const std::filesystem::path& target, std::error_code& ec) {
  ec.clear();
#if defined(_WIN32)
  const std::function<bool(const std::wstring&, const std::wstring&)> copy_tree =
      [&](const std::wstring& from, const std::wstring& to) {
        const DWORD attrs = GetFileAttributesW(from.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES) {
          ec = windows_error(GetLastError());
          return false;
        }
        if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
          ec = windows_error(ERROR_INVALID_PARAMETER);
          return false;
        }
        if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
          if (!CopyFileW(from.c_str(), to.c_str(), FALSE)) {
            ec = windows_error(GetLastError());
            return false;
          }
          return true;
        }
        if (!CreateDirectoryW(to.c_str(), nullptr)) {
          const DWORD code = GetLastError();
          if (code != ERROR_ALREADY_EXISTS) {
            ec = windows_error(code);
            return false;
          }
          const DWORD target_attrs = GetFileAttributesW(to.c_str());
          if (target_attrs == INVALID_FILE_ATTRIBUTES ||
              (target_attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            ec = windows_error(ERROR_ALREADY_EXISTS);
            return false;
          }
        }
        std::wstring pattern = from;
        if (!pattern.empty() && pattern.back() != L'\\')
          pattern.push_back(L'\\');
        pattern.push_back(L'*');
        WIN32_FIND_DATAW data{};
        HANDLE find = FindFirstFileW(pattern.c_str(), &data);
        if (find == INVALID_HANDLE_VALUE) {
          const DWORD code = GetLastError();
          if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND)
            return true;
          ec = windows_error(code);
          return false;
        }
        bool ok = true;
        do {
          if (std::wcscmp(data.cFileName, L".") == 0 || std::wcscmp(data.cFileName, L"..") == 0)
            continue;
          std::wstring child_from = from;
          std::wstring child_to = to;
          if (!child_from.empty() && child_from.back() != L'\\')
            child_from.push_back(L'\\');
          if (!child_to.empty() && child_to.back() != L'\\')
            child_to.push_back(L'\\');
          child_from += data.cFileName;
          child_to += data.cFileName;
          if (!copy_tree(child_from, child_to)) {
            ok = false;
            break;
          }
        } while (FindNextFileW(find, &data));
        if (ok) {
          const DWORD code = GetLastError();
          if (code != ERROR_NO_MORE_FILES) {
            ec = windows_error(code);
            ok = false;
          }
        }
        FindClose(find);
        return ok;
      };
  return copy_tree(windows_extended_path(source).wstring(),
                   windows_extended_path(target).wstring());
#else
  std::filesystem::copy(source, target,
                        std::filesystem::copy_options::recursive |
                            std::filesystem::copy_options::copy_symlinks,
                        ec);
  return !ec;
#endif
}

#if defined(_WIN32)
// Test whether an existing file can be marked for deletion without changing
// it. A loaded DLL can be moved with its parent directory but not deleted, so
// replacement must refuse before the old package is renamed and partially
// removed. SetFileInformationByHandle is loaded dynamically to keep the
// header usable with MinGW's default _WIN32_WINNT guards.
inline bool set_file_delete_disposition(HANDLE handle, bool delete_file,
                                        std::error_code& ec) {
  ec.clear();
  using SetFileInformationByHandleFn = BOOL(WINAPI*)(HANDLE, int, void*, DWORD);
  static const SetFileInformationByHandleFn set_info = [] {
    const HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
    if (kernel == nullptr)
      return static_cast<SetFileInformationByHandleFn>(nullptr);
    return reinterpret_cast<SetFileInformationByHandleFn>(
        GetProcAddress(kernel, "SetFileInformationByHandle"));
  }();
  if (set_info == nullptr) {
    ec = windows_error(ERROR_PROC_NOT_FOUND);
    return false;
  }
  struct PortableFileDispositionInfo {
    BOOLEAN DeleteFile;
  };
  static_assert(sizeof(PortableFileDispositionInfo) == sizeof(BOOLEAN),
                "Windows file disposition layout changed");
  PortableFileDispositionInfo disposition{};
  disposition.DeleteFile = delete_file ? TRUE : FALSE;
  constexpr int kFileDispositionInfo = 4;
  if (!set_info(handle, kFileDispositionInfo, &disposition, sizeof(disposition))) {
    ec = windows_error(GetLastError());
    return false;
  }
  return true;
}

inline bool windows_file_deletable(const std::wstring& wide, std::error_code& ec) {
  ec.clear();
  const DWORD attrs = GetFileAttributesW(wide.c_str());
  if (attrs == INVALID_FILE_ATTRIBUTES) {
    const DWORD code = GetLastError();
    if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND)
      return true;
    ec = windows_error(code);
    return false;
  }
  if ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
      (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
    return true;
  if ((attrs & FILE_ATTRIBUTE_READONLY) != 0) {
    ec = windows_error(ERROR_ACCESS_DENIED);
    return false;
  }
  HANDLE handle = CreateFileW(wide.c_str(), DELETE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    ec = windows_error(GetLastError());
    return false;
  }
  // A file mapped as an image (a loaded DLL or EXE) can be opened for DELETE
  // and renamed with its directory, but setting the delete disposition fails
  // with ERROR_ACCESS_DENIED, matching later DeleteFileW behavior. Clear the
  // disposition on the same handle before closing it so the probe never
  // schedules the file for deletion.
  bool cleared = false;
  if (set_file_delete_disposition(handle, true, ec)) {
    for (int attempt = 0; attempt != 3 && !cleared; ++attempt)
      cleared = set_file_delete_disposition(handle, false, ec);
  }
  if (!cleared) {
    if (!ec)
      ec = windows_error(ERROR_ACCESS_DENIED);
    CloseHandle(handle);
    return false;
  }
  CloseHandle(handle);
  return true;
}
#endif

inline bool portable_check_tree_removable(const std::filesystem::path& path,
                                          std::error_code& ec) {
  ec.clear();
#if defined(_WIN32)
  PortablePathStatus status;
  if (!portable_path_status(path, &status, ec))
    return false;
  if (!status.exists || status.symlink)
    return true;
  const std::wstring wide = windows_extended_path(path).wstring();
  if (!status.directory)
    return windows_file_deletable(wide, ec);
  std::vector<PortableDirectoryEntry> entries;
  if (!portable_list_directory(path, &entries, ec))
    return false;
  for (const PortableDirectoryEntry& entry : entries) {
    if (entry.symlink)
      continue;
    if (entry.directory) {
      if (!portable_check_tree_removable(entry.path, ec))
        return false;
    } else if (!windows_file_deletable(windows_extended_path(entry.path).wstring(), ec)) {
      return false;
    }
  }
  return true;
#else
  (void)path;
  return true;
#endif
}

inline void rename_package_path(const std::filesystem::path& source,
                                const std::filesystem::path& target,
                                std::error_code& error) {
#if defined(_WIN32)
  const std::wstring from = windows_extended_path(source).wstring();
  const std::wstring to = windows_extended_path(target).wstring();
  // MOVEFILE_WRITE_THROUGH makes the directory rename durable before the
  // transaction deletes its backup; no replace flag keeps the no-overwrite
  // contract used by rollback-safe publication.
  if (!MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_WRITE_THROUGH))
    error = std::error_code(static_cast<int>(GetLastError()), std::system_category());
#else
  std::filesystem::rename(source, target, error);
#endif
}

inline std::string destination_lock_identity(const std::string& key) {
  // Two independent 64-bit FNV-1a lanes avoid std::hash's implementation-defined
  // per-process value and make accidental cross-key collisions negligible.
  uint64_t first = 1469598103934665603ull;
  uint64_t second = 1099511628211ull;
  for (const unsigned char byte : key) {
    first = (first ^ byte) * 1099511628211ull;
    second = (second ^ byte) * 1469598103934665603ull;
    second = (second << 13) | (second >> 51);
  }
  char buffer[80];
  std::snprintf(buffer, sizeof(buffer), "%016llx%016llx%016zx",
                static_cast<unsigned long long>(first),
                static_cast<unsigned long long>(second), key.size());
  return buffer;
}

// Reserve scratch space without deleting or borrowing another writer's path.
inline bool reserve_package_directory(const std::filesystem::path& destination,
                                      const char* suffix, std::filesystem::path* reserved,
                                      std::string* error) {
  namespace fs = std::filesystem;
  static std::atomic<uint64_t> sequence{0};
  if (destination.has_parent_path()) {
    std::error_code parent_ec;
    portable_create_directories(destination.parent_path(), parent_ec);
    if (parent_ec) {
      *error = "cannot create " + destination.parent_path().string() + ": " +
               parent_ec.message();
      return false;
    }
  }
  const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
  for (unsigned int attempt = 0; attempt != 100; ++attempt) {
    *reserved = destination;
    *reserved += std::string(suffix) + std::to_string(nonce) + "-" +
                 std::to_string(sequence.fetch_add(1, std::memory_order_relaxed)) + "-" +
                 std::to_string(attempt);
    std::error_code ec;
    if (portable_create_directory(*reserved, ec))
      return true;
    if (ec) {
      *error = "cannot reserve package directory: " + ec.message();
      return false;
    }
  }
  *error = "cannot reserve package directory";
  return false;
}

// A per-destination advisory OS lock shared by every process installing into
// the same cache directory. Lock files live in the operating system's
// temporary directory so a normal cache root still contains only package
// entries, while two processes targeting the same destination serialize.
class PackageDestinationLock {
public:
  PackageDestinationLock() = default;
  PackageDestinationLock(const PackageDestinationLock&) = delete;
  PackageDestinationLock& operator=(const PackageDestinationLock&) = delete;
  ~PackageDestinationLock() { release(); }

  bool acquire(const std::filesystem::path& destination, std::string* error,
               int timeout_ms = 120000) {
    namespace fs = std::filesystem;
    release();
    std::error_code ec;
    const fs::path& base = destination;
    fs::path absolute = fs::weakly_canonical(base.parent_path(), ec);
    if (ec || absolute.empty())
      absolute = base.parent_path();
    std::string key = (absolute / base.filename()).generic_string();
#if defined(_WIN32)
    // Windows paths are case-insensitive: case variants of one cache directory
    // must take the same cross-process lock.
    for (char& c : key)
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
#endif
    const std::string identity = destination_lock_identity(key);
    const fs::path lock_dir = fs::temp_directory_path(ec) / "plusmc-modapi-locks";
    portable_create_directories(lock_dir, ec);
    const fs::path stable_path = lock_dir / ("package-" + identity + ".lock");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
#if defined(_WIN32)
    const std::wstring wide = windows_extended_path(stable_path).wstring();
    handle_ = CreateFileW(wide.c_str(), GENERIC_READ | GENERIC_WRITE,
                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                          OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle_ == INVALID_HANDLE_VALUE) {
      handle_ = nullptr;
      if (error != nullptr)
        *error = "cannot open package lock: Windows error " +
                 std::to_string(static_cast<unsigned long>(GetLastError()));
      return false;
    }
    OVERLAPPED overlapped{};
    for (;;) {
      if (LockFileEx(handle_, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0,
                     &overlapped)) {
        locked_ = true;
        return true;
      }
      const DWORD code = GetLastError();
      if (code != ERROR_LOCK_VIOLATION && code != ERROR_IO_PENDING) {
        if (error != nullptr)
          *error = "cannot lock package destination: Windows error " +
                   std::to_string(static_cast<unsigned long>(code));
        release();
        return false;
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        if (error != nullptr)
          *error = "timed out waiting for package destination lock";
        release();
        return false;
      }
      Sleep(10);
    }
#else
    fd_ = ::open(stable_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (fd_ < 0) {
      if (error != nullptr)
        *error = "cannot open package lock: " + std::string(std::strerror(errno));
      return false;
    }
    for (;;) {
      if (::flock(fd_, LOCK_EX | LOCK_NB) == 0) {
        locked_ = true;
        return true;
      }
      if (errno != EWOULDBLOCK && errno != EAGAIN && errno != EINTR) {
        if (error != nullptr)
          *error = "cannot lock package destination: " + std::string(std::strerror(errno));
        release();
        return false;
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        if (error != nullptr)
          *error = "timed out waiting for package destination lock";
        release();
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
#endif
  }

  void release() {
#if defined(_WIN32)
    if (handle_ != nullptr) {
      if (locked_) {
        OVERLAPPED overlapped{};
        UnlockFileEx(handle_, 0, 1, 0, &overlapped);
      }
      CloseHandle(handle_);
    }
    handle_ = nullptr;
    locked_ = false;
#else
    if (fd_ >= 0) {
      if (locked_)
        ::flock(fd_, LOCK_UN);
      ::close(fd_);
    }
    fd_ = -1;
    locked_ = false;
#endif
  }

private:
#if defined(_WIN32)
  HANDLE handle_ = nullptr;
#else
  int fd_ = -1;
#endif
  bool locked_ = false;
};

// Recover a package interrupted between backing up the old install and moving
// the staged tree into place. File archive backups and directory cache backups
// are both handled. Called with the per-destination lock held.
inline bool recover_interrupted_install(const std::filesystem::path& destination,
                                        std::string* error) {
  namespace fs = std::filesystem;
  const fs::path parent = destination.parent_path().empty() ? fs::path(".")
                                                            : destination.parent_path();
  const std::string prefix = destination.filename().string() + ".previous-";
  std::error_code ec;
  std::vector<fs::path> backups;
  PortablePathStatus parent_status;
  if (!portable_path_status(parent, &parent_status, ec)) {
    if (error != nullptr)
      *error = "cannot inspect package destination: " + ec.message();
    return false;
  }
  if (!parent_status.exists)
    return true;
  std::vector<PortableDirectoryEntry> entries;
  if (!portable_list_directory(parent, &entries, ec)) {
    if (error != nullptr)
      *error = "cannot inspect package destination: " + ec.message();
    return false;
  }
  for (const PortableDirectoryEntry& entry : entries) {
    if (entry.name.rfind(prefix, 0) != 0)
      continue;
    if (!entry.directory || entry.symlink)
      continue;
    PortablePathStatus package_status;
    std::error_code package_ec;
    if (!portable_path_status(entry.path / "package", &package_status, package_ec) ||
        package_ec || !package_status.exists || package_status.symlink)
      continue;
    // File archives back up one regular file; directory caches back up a
    // directory tree. Both are restorable previous packages.
    if (package_status.regular || package_status.directory)
      backups.push_back(entry.path);
  }
  if (backups.empty())
    return true;
  std::sort(backups.begin(), backups.end());
  PortablePathStatus destination_status;
  if (!portable_path_status(destination, &destination_status, ec)) {
    if (error != nullptr)
      *error = "cannot inspect package destination: " + ec.message();
    return false;
  }
  if (!destination_status.exists) {
    const fs::path& backup = backups.front();
    rename_package_path(backup / "package", destination, ec);
    if (ec) {
      if (error != nullptr)
        *error = "cannot recover interrupted package install: " + ec.message();
      return false;
    }
    std::error_code cleanup;
    if (!portable_remove_all(backup, cleanup) || cleanup) {
      if (error != nullptr)
        *error = "cannot remove recovered package backup " + backup.string() + ": " +
                 cleanup.message();
      return false;
    }
    backups.erase(backups.begin());
  }
  for (const fs::path& backup : backups) {
    std::error_code cleanup;
    if (!portable_remove_all(backup, cleanup) || cleanup) {
      if (error != nullptr)
        *error = "cannot remove stale package backup " + backup.string() + ": " +
                 cleanup.message();
      return false;
    }
  }
  return true;
}

struct PackageRename {
  void operator()(const std::filesystem::path& source, const std::filesystem::path& target,
                  std::error_code& error) const {
    rename_package_path(source, target, error);
  }
};

// The injected operation is used only by the filesystem failure regression.
// Both archive creation and verified extraction use this same transaction.
template <class Rename = PackageRename>
bool install_package_path(const std::filesystem::path& staged,
                          const std::filesystem::path& destination, bool replace,
                          std::string* error, Rename rename = {}) {
  namespace fs = std::filesystem;
  std::error_code ec;
  const fs::path installed = staged;
  const fs::path target = destination;
  if (!recover_interrupted_install(target, error))
    return false;
  PortablePathStatus target_status;
  if (!portable_path_status(target, &target_status, ec)) {
    *error = "cannot inspect package destination: " + ec.message();
    return false;
  }
  const bool exists = target_status.exists;
  if (exists && !replace) {
    *error = "destination already exists: " + target.string();
    return false;
  }

  fs::path backup;
  if (exists) {
    if (!portable_check_tree_removable(target, ec)) {
      *error = "cannot replace package: existing package cannot be removed: " + ec.message();
      return false;
    }
    if (!reserve_package_directory(target, ".previous-", &backup, error))
      return false;
    rename(target, backup / "package", ec);
    if (ec) {
      *error = "cannot stage existing package for replacement: " + ec.message();
      std::error_code ignore;
      portable_remove(backup, ignore);
      return false;
    }
    // Recheck after the rename so a file locked during the first check still
    // refuses cleanly; the old package is still untouched and can be restored.
    if (!portable_check_tree_removable(backup / "package", ec)) {
      *error = "cannot replace package: existing package cannot be removed: " + ec.message();
      std::error_code rollback_error;
      rename(backup / "package", target, rollback_error);
      if (rollback_error) {
        *error += "; rollback failed: " + rollback_error.message() +
                  "; previous package retained at " + (backup / "package").string();
      } else {
        std::error_code ignore;
        portable_remove(backup, ignore);
      }
      return false;
    }
  }

  rename(installed, target, ec);
  if (ec) {
    const std::string install_error = ec.message();
    *error = "cannot install package: " + install_error;
    if (exists) {
      std::error_code rollback_error;
      rename(backup / "package", target, rollback_error);
      if (rollback_error) {
        *error += "; rollback failed: " + rollback_error.message() +
                  "; previous package retained at " + (backup / "package").string();
      } else {
        *error += "; previous package restored";
        std::error_code ignore;
        portable_remove(backup, ignore);
      }
    }
    return false;
  }

  if (exists) {
    portable_remove_all(backup, ec);
    if (ec) {
      *error = "package installed but previous package cleanup failed: " + ec.message() +
               "; previous package retained at " + (backup / "package").string();
      return false;
    }
  }
  return true;
}

} // namespace mc::modapi::detail
