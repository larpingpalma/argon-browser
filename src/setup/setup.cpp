// Argon Setup: installs Argon for the current user, with a frosted-glass wizard.
// Native Win32 + GDI+, no runtime dependencies (static CRT). Built by build.ps1.
//
// One program, four jobs:
//   ArgonSetup.exe                       the setup wizard (the package is appended to it)
//   ArgonSetup.exe /S [/D=<folder>]      install without a window
//   uninstall.exe [/S]                   the same program without the package: uninstalls
//   setup.exe --pack <dist> <out.exe> --version <v> --engine <v>
//                                        build step: appends the package to a copy of itself
//   setup.exe --render <page> <out.png>  draws one page of the wizard to a PNG (screenshots)
//
// The package: every file of dist\Argon except data\ (the browser profile, which
// holds personal data), each compressed with Windows' LZMS and checked with a
// 64-bit FNV-1a hash after unpacking. Layout, after the program itself:
//   "ARGONPK1" u32 format, str version, str engine, u32 count, u64 total bytes
//   count x { str path, u64 size, u64 stored, u8 method (0 stored, 1 LZMS), u64 hash, data }
//   footer: u64 package offset, u64 package size, "ARGONEND"
// (str = u16 character count + UTF-16 characters.)
//
// Installing writes only to the user's own areas: the install folder (default
// %LOCALAPPDATA%\Programs\Argon), Start menu and desktop shortcuts, and
// HKEY_CURRENT_USER (Apps & features entry, App Paths, and, when chosen,
// Argon's registration as a browser for Default apps).

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <propkey.h>
#include <propvarutil.h>
#include <dwmapi.h>
#include <uxtheme.h>
#include <compressapi.h>
#include <objidl.h>

#include <algorithm>
using std::max;
using std::min;
#include <gdiplus.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace Gdiplus;

constexpr wchar_t kUninstallKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Argon";
constexpr wchar_t kAppPathsKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\App Paths\\argon.exe";
constexpr wchar_t kClientKey[] = L"Software\\Clients\\StartMenuInternet\\Argon";
constexpr wchar_t kRegisteredApps[] = L"Software\\RegisteredApplications";
constexpr wchar_t kTaskBarIds[] = L"Software\\Mozilla\\Firefox\\TaskBarIDs";
constexpr wchar_t kUrlClass[] = L"Software\\Classes\\ArgonURL";
constexpr wchar_t kHtmlClass[] = L"Software\\Classes\\ArgonHTML";
constexpr char kPackMagic[8] = {'A', 'R', 'G', 'O', 'N', 'P', 'K', '1'};
constexpr char kEndMagic[8] = {'A', 'R', 'G', 'O', 'N', 'E', 'N', 'D'};
constexpr int kLogoResource = 101;
constexpr float kWidth = 720.0f;   // client size in device-independent pixels
constexpr float kHeight = 480.0f;
constexpr UINT kDoneMessage = WM_APP + 1;

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

std::wstring ErrorText(DWORD code) {
    wchar_t* text = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, code, 0, reinterpret_cast<LPWSTR>(&text), 0, nullptr);
    std::wstring message = text ? text : L"";
    if (text) {
        LocalFree(text);
    }
    while (!message.empty() && (message.back() == L'\n' || message.back() == L'\r' || message.back() == L'.')) {
        message.pop_back();
    }
    return message + L" (Windows error " + std::to_wstring(code) + L").";
}

struct Failure {
    std::wstring message;
    bool retry = false;  // "Try again" makes sense (Argon was running, say)
};

std::wstring SelfPath() {
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        const DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (length == 0) {
            return std::wstring();
        }
        if (length < path.size()) {
            path.resize(length);
            return path;
        }
        path.resize(path.size() * 2);
    }
}

std::wstring Parent(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring() : path.substr(0, slash);
}

std::wstring Leaf(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

std::wstring Join(const std::wstring& a, const std::wstring& b) {
    if (a.empty()) {
        return b;
    }
    return (a.back() == L'\\' || a.back() == L'/') ? a + b : a + L"\\" + b;
}

bool FileExists(const std::wstring& path) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
}

bool DirExists(const std::wstring& path) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY);
}

bool DirIsEmpty(const std::wstring& path) {
    WIN32_FIND_DATAW data;
    HANDLE find = FindFirstFileExW(Join(path, L"*").c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr, 0);
    if (find == INVALID_HANDLE_VALUE) {
        return true;
    }
    bool empty = true;
    do {
        if (std::wcscmp(data.cFileName, L".") != 0 && std::wcscmp(data.cFileName, L"..") != 0) {
            empty = false;
        }
    } while (empty && FindNextFileW(find, &data));
    FindClose(find);
    return empty;
}

DWORD EnsureDirectory(const std::wstring& path) {
    const int result = SHCreateDirectoryExW(nullptr, path.c_str(), nullptr);
    return (result == ERROR_SUCCESS || result == ERROR_ALREADY_EXISTS || result == ERROR_FILE_EXISTS)
               ? ERROR_SUCCESS
               : static_cast<DWORD>(result);
}

// Deletes a folder and everything in it. Links inside are removed, never followed.
bool DeleteTree(const std::wstring& path) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        return true;
    }
    if (!(attributes & FILE_ATTRIBUTE_DIRECTORY)) {
        SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
        return DeleteFileW(path.c_str()) != FALSE;
    }
    bool ok = true;
    if (!(attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        WIN32_FIND_DATAW data;
        HANDLE find = FindFirstFileExW(Join(path, L"*").c_str(), FindExInfoBasic, &data, FindExSearchNameMatch,
                                       nullptr, 0);
        if (find != INVALID_HANDLE_VALUE) {
            do {
                if (std::wcscmp(data.cFileName, L".") == 0 || std::wcscmp(data.cFileName, L"..") == 0) {
                    continue;
                }
                ok = DeleteTree(Join(path, data.cFileName)) && ok;
            } while (FindNextFileW(find, &data));
            FindClose(find);
        }
    }
    SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_DIRECTORY);
    return RemoveDirectoryW(path.c_str()) != FALSE && ok;
}

uint64_t Fnv(const uint8_t* data, size_t size, uint64_t hash = 1469598103934665603ULL) {
    for (size_t i = 0; i < size; ++i) {
        hash = (hash ^ data[i]) * 1099511628211ULL;
    }
    return hash;
}

std::wstring Lower(std::wstring text) {
    CharLowerBuffW(text.data(), static_cast<DWORD>(text.size()));
    return text;
}

std::wstring KnownFolder(REFKNOWNFOLDERID id) {
    PWSTR path = nullptr;
    std::wstring result;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_CREATE, nullptr, &path))) {
        result = path;
    }
    CoTaskMemFree(path);
    return result;
}

// An Argon install looks like this: Argon.exe next to core\argon.cfg.
bool LooksLikeArgon(const std::wstring& dir) {
    return FileExists(Join(dir, L"Argon.exe")) || FileExists(Join(dir, L"core\\argon.cfg"));
}

// What an uninstall that kept the browsing data leaves: data\profile and nothing else.
bool OnlyArgonData(const std::wstring& dir) {
    if (!DirExists(Join(dir, L"data\\profile"))) {
        return false;
    }
    WIN32_FIND_DATAW data;
    HANDLE find = FindFirstFileExW(Join(dir, L"*").c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr, 0);
    if (find == INVALID_HANDLE_VALUE) {
        return false;
    }
    bool only = true;
    do {
        const std::wstring name = Lower(data.cFileName);
        if (name != L"." && name != L".." && name != L"data" && name != L"uninstall.exe") {
            only = false;
        }
    } while (only && FindNextFileW(find, &data));
    FindClose(find);
    return only;
}

// Argon is running from `dir` when its engine cannot be opened exclusively.
bool ArgonRunning(const std::wstring& dir) {
    for (const wchar_t* name : {L"core\\firefox.exe", L"Argon.exe"}) {
        const std::wstring exe = Join(dir, name);
        if (!FileExists(exe)) {
            continue;
        }
        HANDLE file = CreateFileW(exe.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            if (GetLastError() == ERROR_SHARING_VIOLATION) {
                return true;
            }
            continue;
        }
        CloseHandle(file);
    }
    return false;
}

// The taskbar groups windows by an id. Firefox reads its id from
// HKCU\Software\Mozilla\Firefox\TaskBarIDs (value: the folder of firefox.exe);
// Argon's shortcuts carry the same id, so a pinned Argon is the running Argon.
std::wstring TaskbarId(const std::wstring& dir) {
    const std::wstring key = Lower(dir);
    const uint64_t hash = Fnv(reinterpret_cast<const uint8_t*>(key.data()), key.size() * sizeof(wchar_t));
    wchar_t text[17];
    for (int i = 15; i >= 0; --i) {
        text[15 - i] = L"0123456789ABCDEF"[(hash >> (i * 4)) & 0xF];
    }
    text[16] = L'\0';
    return std::wstring(L"Argon.Browser.") + text;
}

// ---------------------------------------------------------------------------
// The package
// ---------------------------------------------------------------------------

class File {
public:
    explicit File(HANDLE handle = INVALID_HANDLE_VALUE) : handle_(handle) {}
    ~File() {
        if (handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
        }
    }
    File(const File&) = delete;
    File& operator=(const File&) = delete;

    static std::unique_ptr<File> Open(const std::wstring& path) {
        HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                               FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        return h == INVALID_HANDLE_VALUE ? nullptr : std::make_unique<File>(h);
    }
    static std::unique_ptr<File> Create(const std::wstring& path) {
        HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        return h == INVALID_HANDLE_VALUE ? nullptr : std::make_unique<File>(h);
    }

    bool Read(void* buffer, uint64_t size) {
        auto* out = static_cast<uint8_t*>(buffer);
        while (size > 0) {
            const DWORD chunk = static_cast<DWORD>(std::min<uint64_t>(size, 1u << 24));
            DWORD got = 0;
            if (!ReadFile(handle_, out, chunk, &got, nullptr) || got != chunk) {
                return false;
            }
            out += chunk;
            size -= chunk;
        }
        return true;
    }
    bool Write(const void* buffer, uint64_t size) {
        const auto* in = static_cast<const uint8_t*>(buffer);
        while (size > 0) {
            const DWORD chunk = static_cast<DWORD>(std::min<uint64_t>(size, 1u << 24));
            DWORD wrote = 0;
            if (!WriteFile(handle_, in, chunk, &wrote, nullptr) || wrote != chunk) {
                return false;
            }
            in += chunk;
            size -= chunk;
        }
        return true;
    }
    template <typename T>
    bool Get(T& value) { return Read(&value, sizeof(value)); }
    template <typename T>
    bool Put(const T& value) { return Write(&value, sizeof(value)); }
    bool GetString(std::wstring& text) {
        uint16_t length = 0;
        if (!Get(length)) {
            return false;
        }
        text.assign(length, L'\0');
        return length == 0 || Read(text.data(), length * sizeof(wchar_t));
    }
    bool PutString(const std::wstring& text) {
        const auto length = static_cast<uint16_t>(text.size());
        return Put(length) && (length == 0 || Write(text.data(), length * sizeof(wchar_t)));
    }
    bool Seek(uint64_t offset) {
        LARGE_INTEGER at;
        at.QuadPart = static_cast<LONGLONG>(offset);
        return SetFilePointerEx(handle_, at, nullptr, FILE_BEGIN) != FALSE;
    }
    uint64_t Position() {
        LARGE_INTEGER zero = {};
        LARGE_INTEGER at = {};
        SetFilePointerEx(handle_, zero, &at, FILE_CURRENT);
        return static_cast<uint64_t>(at.QuadPart);
    }
    uint64_t Size() {
        LARGE_INTEGER size = {};
        GetFileSizeEx(handle_, &size);
        return static_cast<uint64_t>(size.QuadPart);
    }

private:
    HANDLE handle_;
};

struct Entry {
    std::wstring path;  // relative, with backslashes
    uint64_t size = 0;
    uint64_t stored = 0;
    uint8_t method = 0;
    uint64_t hash = 0;
    uint64_t offset = 0;  // where its data starts in the setup program
};

struct Package {
    std::wstring version;
    std::wstring engine;
    uint64_t total = 0;
    uint64_t programSize = 0;  // the setup program without the package: the uninstaller
    std::vector<Entry> entries;
};

// Reads the package appended to `exe`. False when there is none.
bool ReadPackage(const std::wstring& exe, Package& package) {
    auto file = File::Open(exe);
    if (!file) {
        return false;
    }
    const uint64_t size = file->Size();
    if (size < 24 + sizeof(kPackMagic)) {
        package.programSize = size;
        return false;
    }
    uint64_t offset = 0;
    uint64_t length = 0;
    char magic[8];
    if (!file->Seek(size - 24) || !file->Get(offset) || !file->Get(length) || !file->Read(magic, 8) ||
        std::memcmp(magic, kEndMagic, 8) != 0 || offset + length + 24 != size) {
        package.programSize = size;
        return false;
    }
    package.programSize = offset;
    uint32_t format = 0;
    uint32_t count = 0;
    if (!file->Seek(offset) || !file->Read(magic, 8) || std::memcmp(magic, kPackMagic, 8) != 0 ||
        !file->Get(format) || format != 1 || !file->GetString(package.version) ||
        !file->GetString(package.engine) || !file->Get(count) || !file->Get(package.total)) {
        return false;
    }
    package.entries.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        Entry entry;
        if (!file->GetString(entry.path) || !file->Get(entry.size) || !file->Get(entry.stored) ||
            !file->Get(entry.method) || !file->Get(entry.hash)) {
            return false;
        }
        entry.offset = file->Position();
        if (entry.offset + entry.stored > size - 24 || !file->Seek(entry.offset + entry.stored)) {
            return false;
        }
        // A package path may never leave the install folder.
        if (entry.path.empty() || entry.path.find(L"..") != std::wstring::npos || entry.path[0] == L'\\' ||
            entry.path.find(L':') != std::wstring::npos) {
            return false;
        }
        package.entries.push_back(std::move(entry));
    }
    return true;
}

// ---------------------------------------------------------------------------
// Building the package (build.ps1 step)
// ---------------------------------------------------------------------------

bool Excluded(const std::wstring& relative, bool directory) {
    const std::wstring path = Lower(relative);
    const std::wstring leaf = Leaf(path);
    if (directory) {
        // The profile (personal data) and Firefox's update work folders.
        return path == L"data" || leaf == L"tobedeleted" || leaf == L"updates" || leaf == L"updated";
    }
    auto endsWith = [&leaf](const wchar_t* suffix) {
        const size_t n = std::wcslen(suffix);
        return leaf.size() >= n && leaf.compare(leaf.size() - n, n, suffix) == 0;
    };
    return leaf == L"argon-unbranded" || leaf == L"uninstall.exe" || endsWith(L".argon-new") || endsWith(L".part");
}

void Collect(const std::wstring& root, const std::wstring& relative, std::vector<std::wstring>& out) {
    WIN32_FIND_DATAW data;
    HANDLE find = FindFirstFileExW(Join(Join(root, relative), L"*").c_str(), FindExInfoBasic, &data,
                                   FindExSearchNameMatch, nullptr, 0);
    if (find == INVALID_HANDLE_VALUE) {
        return;
    }
    do {
        if (std::wcscmp(data.cFileName, L".") == 0 || std::wcscmp(data.cFileName, L"..") == 0) {
            continue;
        }
        const std::wstring child = relative.empty() ? data.cFileName : Join(relative, data.cFileName);
        const bool directory = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (Excluded(child, directory) || (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
            continue;
        }
        if (directory) {
            Collect(root, child, out);
        } else {
            out.push_back(child);
        }
    } while (FindNextFileW(find, &data));
    FindClose(find);
}

void Console(const std::wstring& text) {
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD written = 0;
    if (out && out != INVALID_HANDLE_VALUE) {
        const std::wstring line = text + L"\r\n";
        if (!WriteConsoleW(out, line.c_str(), static_cast<DWORD>(line.size()), &written, nullptr)) {
            const int bytes = WideCharToMultiByte(CP_UTF8, 0, line.c_str(), static_cast<int>(line.size()), nullptr, 0,
                                                  nullptr, nullptr);
            std::string utf8(bytes, '\0');
            WideCharToMultiByte(CP_UTF8, 0, line.c_str(), static_cast<int>(line.size()), utf8.data(), bytes, nullptr,
                                nullptr);
            WriteFile(out, utf8.data(), bytes, &written, nullptr);
        }
    }
}

int Pack(const std::wstring& source, const std::wstring& output, const std::wstring& version,
         const std::wstring& engine) {
    if (!FileExists(Join(source, L"Argon.exe")) || !FileExists(Join(source, L"core\\firefox.exe"))) {
        Console(L"pack: " + source + L" is not a built Argon (Argon.exe or core\\firefox.exe missing)");
        return 2;
    }
    std::vector<std::wstring> paths;
    Collect(source, L"", paths);

    struct Packed {
        std::vector<uint8_t> data;
        uint64_t size = 0;
        uint64_t hash = 0;
        uint8_t method = 0;
        bool ok = false;
    };
    std::vector<Packed> packed(paths.size());
    std::atomic<size_t> next{0};
    std::atomic<bool> failed{false};
    auto worker = [&]() {
        COMPRESSOR_HANDLE compressor = nullptr;
        if (!CreateCompressor(COMPRESS_ALGORITHM_LZMS, nullptr, &compressor)) {
            failed = true;
            return;
        }
        for (size_t i = next++; i < paths.size() && !failed; i = next++) {
            Packed& item = packed[i];
            auto in = File::Open(Join(source, paths[i]));
            if (!in) {
                failed = true;
                break;
            }
            std::vector<uint8_t> raw(static_cast<size_t>(in->Size()));
            if (!raw.empty() && !in->Read(raw.data(), raw.size())) {
                failed = true;
                break;
            }
            item.size = raw.size();
            item.hash = Fnv(raw.data(), raw.size());
            SIZE_T needed = 0;
            if (raw.size() >= 512) {
                Compress(compressor, raw.data(), raw.size(), nullptr, 0, &needed);
                std::vector<uint8_t> out(needed);
                if (needed > 0 && Compress(compressor, raw.data(), raw.size(), out.data(), out.size(), &needed) &&
                    needed < raw.size()) {
                    out.resize(needed);
                    item.data = std::move(out);
                    item.method = 1;
                }
            }
            if (item.method == 0) {
                item.data = std::move(raw);
            }
            item.ok = true;
        }
        CloseCompressor(compressor);
    };
    const unsigned threads = std::max(1u, std::min(4u, std::thread::hardware_concurrency()));
    std::vector<std::thread> pool;
    for (unsigned i = 0; i < threads; ++i) {
        pool.emplace_back(worker);
    }
    for (auto& t : pool) {
        t.join();
    }
    if (failed) {
        Console(L"pack: could not read or compress the files");
        return 3;
    }

    // The program itself (without any package it may already carry), then the package.
    Package self;
    ReadPackage(SelfPath(), self);
    auto program = File::Open(SelfPath());
    std::vector<uint8_t> stub(static_cast<size_t>(self.programSize));
    if (!program || !program->Read(stub.data(), stub.size())) {
        Console(L"pack: could not read the setup program");
        return 4;
    }
    program.reset();

    auto out = File::Create(output);
    if (!out) {
        Console(L"pack: could not create " + output);
        return 5;
    }
    uint64_t total = 0;
    for (const Packed& item : packed) {
        total += item.size;
    }
    bool ok = out->Write(stub.data(), stub.size());
    const uint64_t offset = stub.size();
    const uint32_t format = 1;
    const auto count = static_cast<uint32_t>(paths.size());
    ok = ok && out->Write(kPackMagic, 8) && out->Put(format) && out->PutString(version) && out->PutString(engine) &&
         out->Put(count) && out->Put(total);
    for (size_t i = 0; i < paths.size() && ok; ++i) {
        const Packed& item = packed[i];
        const uint64_t stored = item.data.size();
        ok = out->PutString(paths[i]) && out->Put(item.size) && out->Put(stored) && out->Put(item.method) &&
             out->Put(item.hash) && (item.data.empty() || out->Write(item.data.data(), item.data.size()));
    }
    const uint64_t length = out->Position() - offset;
    ok = ok && out->Put(offset) && out->Put(length) && out->Write(kEndMagic, 8);
    out.reset();
    if (!ok) {
        DeleteFileW(output.c_str());
        Console(L"pack: could not write " + output);
        return 6;
    }
    Console(L"    " + std::to_wstring(paths.size()) + L" files, " + std::to_wstring(total / 1048576) +
            L" MB packed into " + std::to_wstring((offset + length + 24) / 1048576) + L" MB");
    return 0;
}

// ---------------------------------------------------------------------------
// Installing and uninstalling
// ---------------------------------------------------------------------------

enum ImportType { kBookmarks, kHistory, kPasswords, kFormData, kCards, kCookies, kTypeCount };
const wchar_t* const kTypeKeys[kTypeCount] = {L"bookmarks", L"history", L"passwords",
                                              L"formdata", L"cards", L"cookies"};
const wchar_t* const kTypeLabels[kTypeCount] = {L"Bookmarks", L"History", L"Passwords",
                                                L"Autofill", L"Payment cards", L"Cookies (stay signed in)"};

struct Options {
    std::wstring dir;
    bool startMenu = true;
    bool desktop = true;
    bool browser = true;
    bool integrate = true;   // false only for tests: no shortcuts, no registry
    bool deleteData = false; // uninstall: also delete the profile
    std::wstring importKey;  // browser to bring data from, empty for none
    std::wstring importName;
    std::wstring importProfile;  // Firefox: its profile folder
    bool types[kTypeCount] = {true, true, true, true, true, true};
    mutable std::wstring importNote;  // what happened to the import, for the last page
};

struct Progress {
    std::atomic<double> value{0.0};
    std::mutex lock;
    std::wstring status;
    void Set(double v, const std::wstring& text) {
        value = v;
        std::lock_guard<std::mutex> guard(lock);
        status = text;
    }
    std::wstring Status() {
        std::lock_guard<std::mutex> guard(lock);
        return status;
    }
};

bool SetString(HKEY root, const std::wstring& key, const wchar_t* name, const std::wstring& value) {
    return RegSetKeyValueW(root, key.c_str(), name, REG_SZ, value.c_str(),
                           static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
}

bool SetDword(HKEY root, const std::wstring& key, const wchar_t* name, DWORD value) {
    return RegSetKeyValueW(root, key.c_str(), name, REG_DWORD, &value, sizeof(value)) == ERROR_SUCCESS;
}

std::wstring GetString(HKEY root, const std::wstring& key, const wchar_t* name) {
    wchar_t buffer[2048];
    DWORD bytes = sizeof(buffer);
    if (RegGetValueW(root, key.c_str(), name, RRF_RT_REG_SZ, nullptr, buffer, &bytes) != ERROR_SUCCESS) {
        return std::wstring();
    }
    return buffer;
}

bool MakeShortcut(const std::wstring& link, const std::wstring& target, const std::wstring& dir,
                  const std::wstring& appId) {
    IShellLinkW* shell = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&shell)))) {
        return false;
    }
    shell->SetPath(target.c_str());
    shell->SetWorkingDirectory(dir.c_str());
    shell->SetIconLocation(target.c_str(), 0);
    shell->SetDescription(L"Argon Browser");
    IPropertyStore* store = nullptr;
    if (SUCCEEDED(shell->QueryInterface(IID_PPV_ARGS(&store)))) {
        PROPVARIANT value;
        if (SUCCEEDED(InitPropVariantFromString(appId.c_str(), &value))) {
            store->SetValue(PKEY_AppUserModel_ID, value);
            store->Commit();
            PropVariantClear(&value);
        }
        store->Release();
    }
    IPersistFile* file = nullptr;
    bool ok = false;
    if (SUCCEEDED(shell->QueryInterface(IID_PPV_ARGS(&file)))) {
        ok = SUCCEEDED(file->Save(link.c_str(), TRUE));
        file->Release();
    }
    shell->Release();
    return ok;
}

// The shortcut's target, to remove only Argon's own shortcuts.
std::wstring ShortcutTarget(const std::wstring& link) {
    std::wstring target;
    IShellLinkW* shell = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&shell)))) {
        return target;
    }
    IPersistFile* file = nullptr;
    if (SUCCEEDED(shell->QueryInterface(IID_PPV_ARGS(&file)))) {
        if (SUCCEEDED(file->Load(link.c_str(), STGM_READ))) {
            wchar_t path[MAX_PATH] = {};
            if (SUCCEEDED(shell->GetPath(path, MAX_PATH, nullptr, SLGP_RAWPATH))) {
                target = path;
            }
        }
        file->Release();
    }
    shell->Release();
    return target;
}

void RegisterBrowser(const std::wstring& exe) {
    const std::wstring icon = exe + L",0";
    const std::wstring open = L"\"" + exe + L"\" -osint -url \"%1\"";
    SetString(HKEY_CURRENT_USER, kUrlClass, nullptr, L"Argon URL");
    SetString(HKEY_CURRENT_USER, kUrlClass, L"URL Protocol", L"");
    SetString(HKEY_CURRENT_USER, std::wstring(kUrlClass) + L"\\DefaultIcon", nullptr, icon);
    SetString(HKEY_CURRENT_USER, std::wstring(kUrlClass) + L"\\shell\\open\\command", nullptr, open);
    SetString(HKEY_CURRENT_USER, kHtmlClass, nullptr, L"Argon HTML Document");
    SetString(HKEY_CURRENT_USER, std::wstring(kHtmlClass) + L"\\DefaultIcon", nullptr, icon);
    SetString(HKEY_CURRENT_USER, std::wstring(kHtmlClass) + L"\\shell\\open\\command", nullptr, open);

    const std::wstring client = kClientKey;
    const std::wstring caps = client + L"\\Capabilities";
    SetString(HKEY_CURRENT_USER, client, nullptr, L"Argon");
    SetString(HKEY_CURRENT_USER, client + L"\\DefaultIcon", nullptr, icon);
    SetString(HKEY_CURRENT_USER, client + L"\\shell\\open\\command", nullptr, L"\"" + exe + L"\"");
    SetString(HKEY_CURRENT_USER, caps, L"ApplicationName", L"Argon");
    SetString(HKEY_CURRENT_USER, caps, L"ApplicationDescription",
              L"A fast, private, frosted-glass browser built on Firefox.");
    SetString(HKEY_CURRENT_USER, caps, L"ApplicationIcon", icon);
    SetString(HKEY_CURRENT_USER, caps + L"\\StartMenu", L"StartMenuInternet", L"Argon");
    for (const wchar_t* scheme : {L"http", L"https"}) {
        SetString(HKEY_CURRENT_USER, caps + L"\\URLAssociations", scheme, L"ArgonURL");
    }
    for (const wchar_t* type : {L".htm", L".html", L".shtml", L".xht", L".xhtml", L".svg", L".webp", L".avif", L".pdf"}) {
        SetString(HKEY_CURRENT_USER, caps + L"\\FileAssociations", type, L"ArgonHTML");
    }
    SetString(HKEY_CURRENT_USER, kRegisteredApps, L"Argon", caps);
}

void UnregisterBrowser() {
    RegDeleteTreeW(HKEY_CURRENT_USER, kUrlClass);
    RegDeleteTreeW(HKEY_CURRENT_USER, kHtmlClass);
    RegDeleteTreeW(HKEY_CURRENT_USER, kClientKey);
    RegDeleteKeyValueW(HKEY_CURRENT_USER, kRegisteredApps, L"Argon");
}

std::wstring Today() {
    SYSTEMTIME now;
    GetLocalTime(&now);
    wchar_t text[16];
    swprintf_s(text, L"%04u%02u%02u", now.wYear, now.wMonth, now.wDay);
    return text;
}

// ---------------------------------------------------------------------------
// Bringing data over from another browser
// ---------------------------------------------------------------------------
//
// Chromium browsers (Chrome, Edge, Brave, Opera, Vivaldi, Chromium): Setup
// leaves <install>\data\argon-import.json, and Argon imports with Firefox's
// own importer the first time it opens (argon.cfg), plus cookies, which that
// importer leaves out. Firefox: Setup copies the profile's files into Argon's
// new profile itself; Firefox only imports from other Firefox profiles when a
// profile is reset.

struct Browser {
    std::wstring key;      // Firefox's importer key, or "firefox"
    std::wstring name;
    std::wstring exe;      // for its icon
    std::wstring profile;  // Firefox: the profile folder
    std::shared_ptr<Bitmap> icon;
};

std::wstring AppPath(const wchar_t* exe) {
    for (HKEY root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
        std::wstring path =
            GetString(root, std::wstring(L"Software\\Microsoft\\Windows\\CurrentVersion\\App Paths\\") + exe, nullptr);
        path.erase(std::remove(path.begin(), path.end(), L'"'), path.end());
        if (!path.empty() && FileExists(path)) {
            return path;
        }
    }
    return std::wstring();
}

// The profile Firefox opens by default, from profiles.ini.
std::wstring FirefoxProfile() {
    const std::wstring root = Join(KnownFolder(FOLDERID_RoamingAppData), L"Mozilla\\Firefox");
    const std::wstring ini = Join(root, L"profiles.ini");
    if (!FileExists(ini)) {
        return std::wstring();
    }
    std::vector<wchar_t> names(32768);
    const DWORD length = GetPrivateProfileSectionNamesW(names.data(), static_cast<DWORD>(names.size()), ini.c_str());
    std::vector<std::wstring> candidates;
    auto read = [&ini](const std::wstring& section, const wchar_t* key) {
        wchar_t value[1024] = {};
        GetPrivateProfileStringW(section.c_str(), key, L"", value, 1024, ini.c_str());
        return std::wstring(value);
    };
    auto resolve = [&root](std::wstring path, bool relative) {
        std::replace(path.begin(), path.end(), L'/', L'\\');
        return relative ? Join(root, path) : path;
    };
    std::vector<std::wstring> profiles;
    for (const wchar_t* at = names.data(); at < names.data() + length && *at; at += std::wcslen(at) + 1) {
        const std::wstring section = at;
        if (section.rfind(L"Install", 0) == 0) {
            const std::wstring path = read(section, L"Default");
            if (!path.empty()) {
                candidates.push_back(resolve(path, path.find(L':') == std::wstring::npos));
            }
        } else if (section.rfind(L"Profile", 0) == 0) {
            const std::wstring path = resolve(read(section, L"Path"), read(section, L"IsRelative") != L"0");
            if (read(section, L"Default") == L"1") {
                profiles.insert(profiles.begin(), path);
            } else {
                profiles.push_back(path);
            }
        }
    }
    candidates.insert(candidates.end(), profiles.begin(), profiles.end());
    for (const std::wstring& path : candidates) {
        if (FileExists(Join(path, L"places.sqlite"))) {
            return path;
        }
    }
    return std::wstring();
}

// The browser's icon, as Explorer shows it, with its transparency.
std::shared_ptr<Bitmap> ShellIcon(const std::wstring& path) {
    if (path.empty()) {
        return nullptr;
    }
    IShellItemImageFactory* factory = nullptr;
    if (FAILED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&factory)))) {
        return nullptr;
    }
    HBITMAP handle = nullptr;
    const HRESULT got = factory->GetImage(SIZE{64, 64}, SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK, &handle);
    factory->Release();
    if (FAILED(got) || !handle) {
        return nullptr;
    }
    std::shared_ptr<Bitmap> icon;
    DIBSECTION dib = {};
    if (GetObjectW(handle, sizeof(dib), &dib) == sizeof(dib) && dib.dsBm.bmBitsPixel == 32 && dib.dsBm.bmBits) {
        const int w = dib.dsBm.bmWidth;
        const int h = dib.dsBm.bmHeight;
        const bool bottomUp = dib.dsBmih.biHeight > 0;
        icon = std::make_shared<Bitmap>(w, h, PixelFormat32bppPARGB);
        BitmapData data;
        Rect all(0, 0, w, h);
        if (icon->LockBits(&all, ImageLockModeWrite, PixelFormat32bppPARGB, &data) == Ok) {
            for (int y = 0; y < h; ++y) {
                const BYTE* from = static_cast<const BYTE*>(dib.dsBm.bmBits) +
                                   static_cast<size_t>(bottomUp ? h - 1 - y : y) * dib.dsBm.bmWidthBytes;
                std::memcpy(static_cast<BYTE*>(data.Scan0) + static_cast<size_t>(y) * data.Stride, from,
                            static_cast<size_t>(w) * 4);
            }
            icon->UnlockBits(&data);
        } else {
            icon.reset();
        }
    }
    DeleteObject(handle);
    return icon;
}

std::vector<Browser> DetectBrowsers() {
    const std::wstring local = KnownFolder(FOLDERID_LocalAppData);
    const std::wstring roaming = KnownFolder(FOLDERID_RoamingAppData);
    struct Known {
        const wchar_t* key;
        const wchar_t* name;
        std::wstring data;  // its Local State file
        std::wstring exe;
    };
    const Known known[] = {
        {L"chrome", L"Chrome", Join(local, L"Google\\Chrome\\User Data\\Local State"), AppPath(L"chrome.exe")},
        {L"chromium-edge", L"Edge", Join(local, L"Microsoft\\Edge\\User Data\\Local State"), AppPath(L"msedge.exe")},
        {L"brave", L"Brave", Join(local, L"BraveSoftware\\Brave-Browser\\User Data\\Local State"),
         AppPath(L"brave.exe")},
        {L"opera", L"Opera", Join(roaming, L"Opera Software\\Opera Stable\\Local State"),
         Join(local, L"Programs\\Opera\\opera.exe")},
        {L"opera-gx", L"Opera GX", Join(roaming, L"Opera Software\\Opera GX Stable\\Local State"),
         Join(local, L"Programs\\Opera GX\\opera.exe")},
        {L"vivaldi", L"Vivaldi", Join(local, L"Vivaldi\\User Data\\Local State"),
         Join(local, L"Vivaldi\\Application\\vivaldi.exe")},
        {L"chromium", L"Chromium", Join(local, L"Chromium\\User Data\\Local State"),
         Join(local, L"Chromium\\Application\\chrome.exe")},
    };
    std::vector<Browser> found;
    for (const Known& k : known) {
        if (FileExists(k.data)) {
            found.push_back({k.key, k.name, FileExists(k.exe) ? k.exe : std::wstring(), L"", nullptr});
        }
    }
    const std::wstring firefox = FirefoxProfile();
    if (!firefox.empty()) {
        found.push_back({L"firefox", L"Firefox", AppPath(L"firefox.exe"), firefox, nullptr});
    }
    for (Browser& b : found) {
        b.icon = ShellIcon(b.exe);
    }
    return found;
}

// The importer key of the browser Windows opens web links with.
std::wstring DefaultBrowserKey() {
    const std::wstring id = Lower(GetString(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\Shell\\Associations\\UrlAssociations\\https\\UserChoice", L"ProgId"));
    const std::pair<const wchar_t*, const wchar_t*> map[] = {
        {L"chromehtml", L"chrome"}, {L"msedgehtm", L"chromium-edge"}, {L"bravehtml", L"brave"},
        {L"operagx", L"opera-gx"},  {L"opera", L"opera"},            {L"vivaldihtm", L"vivaldi"},
        {L"chromiumhtm", L"chromium"}, {L"firefoxurl", L"firefox"}};
    for (const auto& [prefix, key] : map) {
        if (id.rfind(prefix, 0) == 0) {
            return key;
        }
    }
    return std::wstring();
}

std::string Utf8(const std::wstring& text) {
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0,
                                          nullptr, nullptr);
    std::string out(bytes, '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), out.data(), bytes, nullptr, nullptr);
    return out;
}

// Firefox is running when another program holds its profile's lock.
bool ProfileInUse(const std::wstring& profile) {
    HANDLE lock = CreateFileW(Join(profile, L"parent.lock").c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                              OPEN_EXISTING, 0, nullptr);
    if (lock == INVALID_HANDLE_VALUE) {
        return GetLastError() == ERROR_SHARING_VIOLATION || GetLastError() == ERROR_LOCK_VIOLATION;
    }
    CloseHandle(lock);
    return false;
}

// Copies the chosen kinds of data from a Firefox profile into Argon's new one.
bool CopyFirefox(const Options& o, Failure& failure) {
    const std::wstring target = Join(o.dir, L"data\\profile");
    if (DirExists(target) && !DirIsEmpty(target)) {
        o.importNote = L"Argon already had a profile, so Firefox's data wasn't copied.";
        return true;
    }
    std::vector<std::wstring> files;
    auto add = [&files](std::initializer_list<const wchar_t*> names) {
        for (const wchar_t* name : names) {
            files.push_back(name);
        }
    };
    if (o.types[kBookmarks] || o.types[kHistory]) {
        add({L"places.sqlite", L"favicons.sqlite"});
    }
    if (o.types[kPasswords]) {
        add({L"logins.json", L"logins-backup.json", L"key4.db"});
    }
    if (o.types[kFormData]) {
        add({L"formhistory.sqlite", L"autofill-profiles.json"});
    }
    if (o.types[kCards]) {
        add({L"autofill-profiles.json", L"key4.db"});
    }
    if (o.types[kCookies]) {
        add({L"cookies.sqlite"});
    }
    if (files.empty()) {
        return true;
    }
    if (const DWORD error = EnsureDirectory(target)) {
        failure = {L"Setup could not create Argon's profile.\n" + ErrorText(error), false};
        return false;
    }
    for (const std::wstring& name : files) {
        for (const std::wstring& file : {name, name + L"-wal"}) {
            const std::wstring from = Join(o.importProfile, file);
            if (!FileExists(from)) {
                continue;
            }
            if (!CopyFileW(from.c_str(), Join(target, file).c_str(), FALSE)) {
                const DWORD error = GetLastError();
                failure = {L"Setup could not copy " + file + L" from Firefox.\n" + ErrorText(error),
                           error == ERROR_SHARING_VIOLATION || error == ERROR_LOCK_VIOLATION};
                return false;
            }
        }
    }
    o.importNote = L"Your Firefox data is in. Have a look around.";
    return true;
}

// Leaves the import for Argon to do when it first opens.
bool RequestImport(const Options& o, Failure& failure) {
    std::string json = "{\"browser\": \"" + Utf8(o.importKey) + "\", \"name\": \"" + Utf8(o.importName) +
                       "\", \"types\": [";
    bool first = true;
    for (int t = 0; t < kTypeCount; ++t) {
        if (o.types[t]) {
            json += std::string(first ? "" : ", ") + "\"" + Utf8(kTypeKeys[t]) + "\"";
            first = false;
        }
    }
    json += "]}\n";
    if (first) {
        return true;  // nothing chosen
    }
    const std::wstring data = Join(o.dir, L"data");
    auto out = EnsureDirectory(data) == ERROR_SUCCESS ? File::Create(Join(data, L"argon-import.json")) : nullptr;
    if (!out || !out->Write(json.data(), json.size())) {
        failure = {L"Setup could not save what to import.\n" + ErrorText(GetLastError()), false};
        return false;
    }
    o.importNote = L"Your " + o.importName + L" data comes in when Argon first opens. Close " + o.importName +
                   L" first.";
    return true;
}

bool Install(const Package& package, const std::wstring& setupExe, const Options& options, Progress& progress,
             Failure& failure) {
    const std::wstring& dir = options.dir;
    progress.Set(0.0, L"Getting ready");
    if (ArgonRunning(dir)) {
        failure = {L"Argon is open. Close every Argon window, then try again.", true};
        return false;
    }
    if (options.importKey == L"firefox" && ProfileInUse(options.importProfile)) {
        failure = {L"Firefox is open. Close it so Setup can copy its data, then try again.", true};
        return false;
    }
    if (DirExists(dir) && !DirIsEmpty(dir) && !LooksLikeArgon(dir) && !OnlyArgonData(dir)) {
        failure = {L"The folder " + dir + L" already has other files in it. Choose an empty folder or a new one.",
                   false};
        return false;
    }
    if (const DWORD error = EnsureDirectory(dir)) {
        failure = {L"Setup could not create " + dir + L".\n" + ErrorText(error), false};
        return false;
    }
    // Updating: the old engine goes; the profile in data\ stays.
    const std::wstring core = Join(dir, L"core");
    if (DirExists(core) && !DeleteTree(core)) {
        failure = {L"Setup could not replace the old Argon in " + dir + L". Close Argon and try again.", true};
        return false;
    }

    auto in = File::Open(setupExe);
    DECOMPRESSOR_HANDLE decompressor = nullptr;
    if (!in || !CreateDecompressor(COMPRESS_ALGORITHM_LZMS, nullptr, &decompressor)) {
        failure = {L"Setup could not read its own package.\n" + ErrorText(GetLastError()), false};
        return false;
    }
    std::vector<uint8_t> stored;
    std::vector<uint8_t> data;
    uint64_t done = 0;
    bool ok = true;
    for (const Entry& entry : package.entries) {
        const std::wstring target = Join(dir, entry.path);
        progress.Set(0.92 * static_cast<double>(done) / static_cast<double>(std::max<uint64_t>(1, package.total)),
                     entry.path.rfind(L"core\\", 0) == 0 ? L"Unpacking the engine" : L"Unpacking Argon");
        stored.resize(static_cast<size_t>(entry.stored));
        if (!in->Seek(entry.offset) || (entry.stored && !in->Read(stored.data(), stored.size()))) {
            failure = {L"Setup could not read its own package. The download may be damaged; download it again.",
                       false};
            ok = false;
            break;
        }
        const uint8_t* bytes = stored.data();
        if (entry.method == 1) {
            data.resize(static_cast<size_t>(entry.size));
            SIZE_T got = 0;
            if (!Decompress(decompressor, stored.data(), stored.size(), data.data(), data.size(), &got) ||
                got != entry.size) {
                failure = {L"Setup's package is damaged (" + entry.path + L"). Download it again.", false};
                ok = false;
                break;
            }
            bytes = data.data();
        }
        if (Fnv(bytes, static_cast<size_t>(entry.size)) != entry.hash) {
            failure = {L"Setup's package is damaged (" + entry.path + L"). Download it again.", false};
            ok = false;
            break;
        }
        if (const DWORD error = EnsureDirectory(Parent(target))) {
            failure = {L"Setup could not create a folder in " + dir + L".\n" + ErrorText(error), false};
            ok = false;
            break;
        }
        auto out = File::Create(target);
        if (!out || !out->Write(bytes, entry.size)) {
            const DWORD error = GetLastError();
            failure = {L"Setup could not write " + target + L".\n" + ErrorText(error), error == ERROR_SHARING_VIOLATION};
            ok = false;
            break;
        }
        done += entry.size;
    }
    CloseDecompressor(decompressor);
    if (!ok) {
        return false;
    }

    // The uninstaller: this program without its package.
    progress.Set(0.94, L"Adding the uninstaller");
    {
        std::vector<uint8_t> program(static_cast<size_t>(package.programSize));
        auto out = File::Create(Join(dir, L"uninstall.exe"));
        if (!in->Seek(0) || !in->Read(program.data(), program.size()) || !out ||
            !out->Write(program.data(), program.size())) {
            failure = {L"Setup could not write the uninstaller.\n" + ErrorText(GetLastError()), false};
            return false;
        }
    }
    in.reset();

    if (!options.importKey.empty()) {
        progress.Set(0.95, L"Bringing your data along");
        const bool imported = options.importKey == L"firefox" ? CopyFirefox(options, failure)
                                                               : RequestImport(options, failure);
        if (!imported) {
            return false;
        }
    }

    if (!options.integrate) {
        progress.Set(1.0, L"Done");
        return true;
    }

    const std::wstring exe = Join(dir, L"Argon.exe");
    const std::wstring appId = TaskbarId(core);
    progress.Set(0.96, L"Adding Argon to Windows");
    SetString(HKEY_CURRENT_USER, kTaskBarIds, core.c_str(), appId);
    const std::wstring startLink = Join(KnownFolder(FOLDERID_Programs), L"Argon.lnk");
    const std::wstring desktopLink = Join(KnownFolder(FOLDERID_Desktop), L"Argon.lnk");
    if (options.startMenu) {
        MakeShortcut(startLink, exe, dir, appId);
    } else if (Lower(ShortcutTarget(startLink)) == Lower(exe)) {
        DeleteFileW(startLink.c_str());
    }
    if (options.desktop) {
        MakeShortcut(desktopLink, exe, dir, appId);
    } else if (Lower(ShortcutTarget(desktopLink)) == Lower(exe)) {
        DeleteFileW(desktopLink.c_str());
    }
    SetString(HKEY_CURRENT_USER, kAppPathsKey, nullptr, exe);
    SetString(HKEY_CURRENT_USER, kAppPathsKey, L"Path", dir);
    if (options.browser) {
        RegisterBrowser(exe);
    } else {
        UnregisterBrowser();
    }

    const std::wstring uninstaller = L"\"" + Join(dir, L"uninstall.exe") + L"\"";
    SetString(HKEY_CURRENT_USER, kUninstallKey, L"DisplayName", L"Argon");
    SetString(HKEY_CURRENT_USER, kUninstallKey, L"DisplayIcon", exe + L",0");
    SetString(HKEY_CURRENT_USER, kUninstallKey, L"DisplayVersion", package.version);
    SetString(HKEY_CURRENT_USER, kUninstallKey, L"Publisher", L"Argon");
    SetString(HKEY_CURRENT_USER, kUninstallKey, L"Comments", L"Built on Firefox " + package.engine);
    SetString(HKEY_CURRENT_USER, kUninstallKey, L"InstallLocation", dir);
    SetString(HKEY_CURRENT_USER, kUninstallKey, L"InstallDate", Today());
    SetString(HKEY_CURRENT_USER, kUninstallKey, L"UninstallString", uninstaller);
    SetString(HKEY_CURRENT_USER, kUninstallKey, L"QuietUninstallString", uninstaller + L" /S");
    SetDword(HKEY_CURRENT_USER, kUninstallKey, L"EstimatedSize", static_cast<DWORD>(package.total / 1024));
    SetDword(HKEY_CURRENT_USER, kUninstallKey, L"NoModify", 1);
    SetDword(HKEY_CURRENT_USER, kUninstallKey, L"NoRepair", 1);
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    progress.Set(1.0, L"Done");
    return true;
}

bool Uninstall(const Options& options, Progress& progress, Failure& failure) {
    const std::wstring& dir = options.dir;
    progress.Set(0.05, L"Getting ready");
    if (!LooksLikeArgon(dir)) {
        failure = {L"Argon was not found in " + dir + L".", false};
        return false;
    }
    if (ArgonRunning(dir)) {
        failure = {L"Argon is open. Close every Argon window, then try again.", true};
        return false;
    }
    const std::wstring exe = Join(dir, L"Argon.exe");
    if (options.integrate) {
        progress.Set(0.15, L"Removing Argon from Windows");
        for (const std::wstring& link : {Join(KnownFolder(FOLDERID_Programs), L"Argon.lnk"),
                                         Join(KnownFolder(FOLDERID_Desktop), L"Argon.lnk")}) {
            if (Lower(ShortcutTarget(link)) == Lower(exe)) {
                DeleteFileW(link.c_str());
            }
        }
        if (Lower(GetString(HKEY_CURRENT_USER, std::wstring(kClientKey) + L"\\DefaultIcon", nullptr)) ==
            Lower(exe + L",0")) {
            UnregisterBrowser();
        }
        if (Lower(GetString(HKEY_CURRENT_USER, kAppPathsKey, nullptr)) == Lower(exe)) {
            RegDeleteTreeW(HKEY_CURRENT_USER, kAppPathsKey);
        }
        if (Lower(GetString(HKEY_CURRENT_USER, kUninstallKey, L"InstallLocation")) == Lower(dir)) {
            RegDeleteTreeW(HKEY_CURRENT_USER, kUninstallKey);
        }
        RegDeleteKeyValueW(HKEY_CURRENT_USER, kTaskBarIds, Join(dir, L"core").c_str());
        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    }
    progress.Set(0.35, L"Removing the engine");
    bool ok = DeleteTree(Join(dir, L"core"));
    progress.Set(0.85, L"Removing Argon");
    ok = DeleteTree(exe) && ok;
    // uninstall.exe itself may still be running: a silent uninstall waits for
    // this copy to finish. What is left is removed once it has exited.
    DeleteTree(Join(dir, L"uninstall.exe"));
    if (options.deleteData) {
        progress.Set(0.9, L"Deleting your browsing data");
        ok = DeleteTree(Join(dir, L"data")) && ok;
    }
    RemoveDirectoryW(dir.c_str());  // only when nothing is left in it
    if (!ok) {
        failure = {L"Some of Argon's files could not be removed from " + dir + L". Close Argon and try again.", true};
        return false;
    }
    progress.Set(1.0, L"Done");
    return true;
}

// ---------------------------------------------------------------------------
// The wizard
// ---------------------------------------------------------------------------
//
// A frameless glass window: the desktop shows through, blurred (acrylic), and
// everything on it is drawn here with GDI+ into a premultiplied ARGB buffer.
// Pages slide and fade into each other; buttons, switches and tiles ease
// between their states.

enum class Page { Welcome, Options, Import, Installing, Done, Error, Confirm, Removing, Removed };

enum : int {
    kNone = 0, kNext, kBack, kCancel, kInstall, kChange, kStartMenu, kDesktop, kBrowser,
    kFinish, kLaunch, kClose, kRetry, kUninstall, kDeleteData, kPath, kWinClose, kWinMin,
    kTile = 100,      // kTile + i: browser i
    kTileNone = 199,  // import nothing
    kType = 200,      // kType + ImportType
    kDot = 900,       // step dots (animation only)
};

enum class Kind { Primary, Secondary, Toggle, PathBox, Tile, WindowButton };

struct Control {
    int id;
    Kind kind;
    RectF box;
    std::wstring label;
    std::wstring detail;
    bool on = false;
    bool enabled = true;
};

// How far each control is into hover, press and "on": eased every frame.
struct Motion {
    float hover = 0;
    float press = 0;
    float on = 0;
    float velocity = 0;  // of `on`: switches spring into place
    bool seen = false;
};

struct App {
    HWND hwnd = nullptr;
    float scale = 1.0f;
    bool glass = false;      // the window shows the desktop through it
    bool rendering = false;  // --render: one still frame, no window
    bool uninstall = false;
    bool existing = false;   // updating an Argon that is already installed
    bool launch = true;
    Page page = Page::Welcome;
    Options options;
    Package package;
    std::wstring setupExe;
    Progress progress;
    Failure failure;
    std::thread worker;
    int hover = kNone;
    int pressed = kNone;
    int focus = kNone;
    std::unique_ptr<Bitmap> logo;
    std::unique_ptr<Bitmap> backdrop;  // --render only: a stand-in for the acrylic
    std::vector<Browser> browsers;
    int chosen = -1;                   // browser to import from, -1 for none
    bool argonProfile = false;         // the install folder already has an Argon profile
    std::map<int, Motion> motion;
    std::unique_ptr<Bitmap> fromShot;  // the page being left, during a transition
    double transStart = -1;
    float dirX = 0;
    float dirY = 1;
    double pageStart = 0;
    double shown = 0;  // the progress bar's eased value
    double lastTick = 0;
    double frozen = -1;  // --render: the time every animation is drawn at
    bool timer = false;
};

App g_app;

double Now() {
    if (g_app.frozen >= 0) {
        return g_app.frozen;
    }
    static LARGE_INTEGER frequency = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f;
    }();
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return static_cast<double>(now.QuadPart) / static_cast<double>(frequency.QuadPart);
}

float EaseOut(float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    return 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t);
}

float EaseOutBack(float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    const float c = 1.9f;
    return 1.0f + (c + 1.0f) * std::pow(t - 1.0f, 3.0f) + c * std::pow(t - 1.0f, 2.0f);
}

constexpr double kTransition = 0.42;  // seconds

float TransitionProgress() {
    if (g_app.transStart < 0) {
        return 1.0f;
    }
    return static_cast<float>(std::min(1.0, (Now() - g_app.transStart) / kTransition));
}

// -- Fonts -------------------------------------------------------------------

struct Fonts {
    std::unique_ptr<FontFamily> display;
    std::unique_ptr<FontFamily> text;
    std::unique_ptr<FontFamily> strong;
    std::unique_ptr<Font> title;
    std::unique_ptr<Font> heading;
    std::unique_ptr<Font> body;
    std::unique_ptr<Font> label;
    std::unique_ptr<Font> button;
    std::unique_ptr<Font> note;
};
Fonts g_fonts;

std::unique_ptr<FontFamily> Family(std::initializer_list<const wchar_t*> names) {
    for (const wchar_t* name : names) {
        auto family = std::make_unique<FontFamily>(name);
        if (family->GetLastStatus() == Ok && family->IsAvailable()) {
            return family;
        }
    }
    return std::make_unique<FontFamily>(L"Segoe UI");
}

void LoadFonts() {
    g_fonts.display = Family({L"Segoe UI Variable Display Semilight", L"Segoe UI Semilight", L"Segoe UI"});
    g_fonts.text = Family({L"Segoe UI Variable Text", L"Segoe UI"});
    g_fonts.strong = Family({L"Segoe UI Variable Text Semibold", L"Segoe UI Semibold", L"Segoe UI"});
    g_fonts.title = std::make_unique<Font>(g_fonts.display.get(), 34.0f, FontStyleRegular, UnitPixel);
    g_fonts.heading = std::make_unique<Font>(g_fonts.display.get(), 27.0f, FontStyleRegular, UnitPixel);
    g_fonts.body = std::make_unique<Font>(g_fonts.text.get(), 15.0f, FontStyleRegular, UnitPixel);
    g_fonts.label = std::make_unique<Font>(g_fonts.text.get(), 14.5f, FontStyleRegular, UnitPixel);
    g_fonts.button = std::make_unique<Font>(g_fonts.strong.get(), 14.0f, FontStyleRegular, UnitPixel);
    g_fonts.note = std::make_unique<Font>(g_fonts.text.get(), 12.5f, FontStyleRegular, UnitPixel);
}

// -- Drawing helpers ---------------------------------------------------------

const Color kInk(255, 248, 249, 252);
const Color kInkDim(190, 245, 247, 250);
const Color kInkFaint(135, 245, 247, 250);
const Color kIce(255, 227, 237, 255);

Color Fade(const Color& c, float alpha) {
    return Color(static_cast<BYTE>(std::clamp(c.GetA() * alpha, 0.0f, 255.0f)), c.GetR(), c.GetG(), c.GetB());
}

void RoundRect(GraphicsPath& path, const RectF& r, REAL radius) {
    radius = std::min(radius, std::min(r.Width, r.Height) / 2.0f);
    const REAL d = radius * 2.0f;
    if (d <= 0.0f) {
        path.AddRectangle(r);
        return;
    }
    path.AddArc(r.X, r.Y, d, d, 180.0f, 90.0f);
    path.AddArc(r.X + r.Width - d, r.Y, d, d, 270.0f, 90.0f);
    path.AddArc(r.X + r.Width - d, r.Y + r.Height - d, d, d, 0.0f, 90.0f);
    path.AddArc(r.X, r.Y + r.Height - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

RectF Grow(const RectF& r, REAL by) {
    return RectF(r.X - by, r.Y - by, r.Width + 2 * by, r.Height + 2 * by);
}

RectF ScaleAround(const RectF& r, REAL factor) {
    const REAL w = r.Width * factor;
    const REAL h = r.Height * factor;
    return RectF(r.X + (r.Width - w) / 2, r.Y + (r.Height - h) / 2, w, h);
}

void Text(Graphics& g, const std::wstring& text, const Font* font, const RectF& box, const Color& color,
          StringAlignment align = StringAlignmentNear, bool wrap = true, StringAlignment vertical = StringAlignmentNear,
          StringTrimming trimming = StringTrimmingEllipsisCharacter) {
    StringFormat format;
    format.SetAlignment(align);
    format.SetLineAlignment(vertical);
    format.SetTrimming(trimming);
    if (!wrap) {
        format.SetFormatFlags(StringFormatFlagsNoWrap);
    }
    SolidBrush brush(color);
    g.DrawString(text.c_str(), static_cast<INT>(text.size()), font, box, &format, &brush);
}

// Large text gets a soft shadow so it stays readable over a bright desktop.
void Heading(Graphics& g, const std::wstring& text, const Font* font, const RectF& box,
             StringAlignment align = StringAlignmentNear, float alpha = 1.0f) {
    Text(g, text, font, RectF(box.X, box.Y + 1.5f, box.Width, box.Height), Fade(Color(70, 0, 0, 0), alpha), align);
    Text(g, text, font, box, Fade(kInk, alpha), align);
}

// A pane of glass: light enters at the top rim and leaves, softer, at the bottom.
void Glass(Graphics& g, const RectF& r, REAL radius, BYTE top, BYTE bottom, BYTE rimTop = 120, BYTE rimBottom = 26) {
    GraphicsPath path;
    RoundRect(path, r, radius);
    LinearGradientBrush fill(Grow(r, 1), Color(top, 255, 255, 255), Color(bottom, 255, 255, 255),
                             LinearGradientModeVertical);
    g.FillPath(&fill, &path);
    RectF edge(r.X + 0.5f, r.Y + 0.5f, r.Width - 1.0f, r.Height - 1.0f);
    GraphicsPath rim;
    RoundRect(rim, edge, radius - 0.5f);
    LinearGradientBrush rimBrush(Grow(r, 1), Color(rimTop, 255, 255, 255), Color(rimBottom, 255, 255, 255),
                                 LinearGradientModeVertical);
    Pen pen(&rimBrush, 1.0f);
    g.DrawPath(&pen, &rim);
}

void FocusRing(Graphics& g, const RectF& r, REAL radius) {
    GraphicsPath path;
    RoundRect(path, Grow(r, 3), radius + 3);
    Pen pen(Color(170, 255, 255, 255), 1.6f);
    g.DrawPath(&pen, &path);
}

void Glow(Graphics& g, const RectF& r, BYTE alpha) {
    if (alpha == 0) {
        return;
    }
    GraphicsPath path;
    path.AddEllipse(r);
    PathGradientBrush brush(&path);
    brush.SetCenterColor(Color(alpha, 220, 232, 255));
    Color edge(0, 220, 232, 255);
    INT count = 1;
    brush.SetSurroundColors(&edge, &count);
    g.FillPath(&brush, &path);
}

// The logo, and a comet of light running along its orbit (`period` seconds a
// turn; 0 for none). `trail` 0..1 fades the comet in and out.
void Logo(Graphics& g, const RectF& r, double period, float trail = 1.0f) {
    Glow(g, RectF(r.X - r.Width * 0.45f, r.Y - r.Height * 0.45f, r.Width * 1.9f, r.Height * 1.9f), 34);
    if (g_app.logo) {
        g.DrawImage(g_app.logo.get(), r);
    }
    if (period <= 0 || trail <= 0.01f) {
        return;
    }
    // The orbit of the mark (make-icon.ps1): radii .468 and .150 of the size, tilted -26 degrees.
    const double size = r.Width;
    const double cx = r.X + size / 2.0;
    const double cy = r.Y + size / 2.0;
    const double ra = 0.468 * size;
    const double rb = 0.150 * size;
    const double tilt = -26.0 * 3.14159265358979 / 180.0;
    const double turn = std::fmod(Now(), period) / period;
    for (int i = 14; i >= 0; --i) {
        const double t = (turn - i * 0.012) * 2.0 * 3.14159265358979;
        const double x = ra * std::cos(t);
        const double y = rb * std::sin(t);
        const double px = cx + x * std::cos(tilt) - y * std::sin(tilt);
        const double py = cy + x * std::sin(tilt) + y * std::cos(tilt);
        // Behind the nucleus (back half of the orbit, inside its disc) the comet is hidden.
        const double dx = px - cx;
        const double dy = py - cy;
        if (std::sin(t) < 0 && dx * dx + dy * dy < (0.31 * size) * (0.31 * size)) {
            continue;
        }
        const REAL radius = static_cast<REAL>(size * 0.022 * (1.0 - i / 18.0));
        const BYTE alpha = static_cast<BYTE>(200 * trail * (1.0 - i / 15.0));
        if (i == 0) {
            Glow(g, RectF(static_cast<REAL>(px) - radius * 6, static_cast<REAL>(py) - radius * 6, radius * 12,
                          radius * 12), static_cast<BYTE>(110 * trail));
        }
        SolidBrush dot(Color(alpha, 255, 255, 255));
        g.FillEllipse(&dot, static_cast<REAL>(px) - radius, static_cast<REAL>(py) - radius, radius * 2, radius * 2);
    }
}

Motion& MotionOf(int id) {
    return g_app.motion[id];
}

void Button(Graphics& g, const Control& c, bool focus) {
    const Motion& m = MotionOf(c.id);
    const RectF r = ScaleAround(c.box, 1.0f + 0.025f * m.hover - 0.05f * m.press);
    const REAL radius = r.Height / 2;
    if (c.kind == Kind::Primary) {
        // A soft halo grows under the main button on hover.
        if (m.hover > 0.01f) {
            GraphicsPath halo;
            RoundRect(halo, Grow(r, 6 * m.hover), radius + 6 * m.hover);
            SolidBrush haloFill(Color(static_cast<BYTE>(34 * m.hover), 255, 255, 255));
            g.FillPath(&haloFill, &halo);
        }
        GraphicsPath path;
        RoundRect(path, r, radius);
        const BYTE alpha = c.enabled ? static_cast<BYTE>(232 + 23 * m.hover) : 90;
        LinearGradientBrush fill(Grow(r, 1), Color(alpha, 255, 255, 255), Color(alpha, 226, 233, 246),
                                 LinearGradientModeVertical);
        g.FillPath(&fill, &path);
        Text(g, c.label, g_fonts.button.get(), r, Color(255, 12, 14, 18), StringAlignmentCenter, false,
             StringAlignmentCenter);
    } else {
        Glass(g, r, radius, static_cast<BYTE>(30 + 22 * m.hover), static_cast<BYTE>(10 + 10 * m.hover),
              static_cast<BYTE>(115 + 45 * m.hover), 24);
        Text(g, c.label, g_fonts.button.get(), r, c.enabled ? kInk : kInkFaint, StringAlignmentCenter, false,
             StringAlignmentCenter);
    }
    if (focus) {
        FocusRing(g, r, radius);
    }
}

void Toggle(Graphics& g, const Control& c, bool focus) {
    const Motion& m = MotionOf(c.id);
    const float dim = c.enabled ? 1.0f : 0.4f;
    const RectF track(c.box.X, c.box.Y + 3, 40, 22);
    const float on = std::clamp(m.on, -0.15f, 1.15f);
    Glass(g, track, 11, static_cast<BYTE>((24 + 18 * m.hover) * dim), static_cast<BYTE>(8 * dim),
          static_cast<BYTE>(120 * dim), static_cast<BYTE>(40 * dim));
    const float fillAmount = std::clamp(on, 0.0f, 1.0f);
    if (fillAmount > 0.01f) {
        GraphicsPath path;
        RoundRect(path, track, 11);
        SolidBrush fill(Color(static_cast<BYTE>(240 * fillAmount * dim), 227, 237, 255));
        g.FillPath(&fill, &path);
    }
    // The knob slides over, grows a little, and turns from light to dark.
    const REAL knob = 12.0f + 2.0f * fillAmount + 1.5f * m.press;
    const REAL x = track.X + 5 + (40 - 10 - 14) * on + (14 - knob) / 2;
    const REAL y = track.Y + 11 - knob / 2;
    const BYTE shade = static_cast<BYTE>(255 - (255 - 14) * fillAmount);
    SolidBrush knobFill(Color(static_cast<BYTE>(230 * dim), shade, static_cast<BYTE>(shade + 2 * fillAmount),
                              static_cast<BYTE>(shade + 6 * fillAmount)));
    g.FillEllipse(&knobFill, x, y, knob, knob);
    if (focus) {
        FocusRing(g, track, 11);
    }
    Text(g, c.label, g_fonts.label.get(), RectF(c.box.X + 54, c.box.Y, c.box.Width - 54, 28), Fade(kInk, dim),
         StringAlignmentNear, false, StringAlignmentCenter);
    if (!c.detail.empty()) {
        Text(g, c.detail, g_fonts.note.get(), RectF(c.box.X + 54, c.box.Y + 26, c.box.Width - 54, 36),
             Fade(kInkDim, dim));
    }
}

void PathBox(Graphics& g, const Control& c) {
    Glass(g, c.box, 12, 22, 10, 80, 22);
    Text(g, c.label, g_fonts.label.get(), RectF(c.box.X + 16, c.box.Y, c.box.Width - 32, c.box.Height),
         c.enabled ? kInk : kInkDim, StringAlignmentNear, false, StringAlignmentCenter, StringTrimmingEllipsisPath);
}

void Tile(Graphics& g, const Control& c, Bitmap* icon, bool focus) {
    const Motion& m = MotionOf(c.id);
    const float dim = c.enabled ? 1.0f : 0.38f;
    const float on = std::clamp(m.on, 0.0f, 1.0f);
    const RectF r = ScaleAround(c.box, 1.0f + 0.03f * m.hover - 0.05f * m.press + 0.02f * on);
    Glass(g, r, 18, static_cast<BYTE>((22 + 16 * m.hover + 40 * on) * dim), static_cast<BYTE>((8 + 18 * on) * dim),
          static_cast<BYTE>((100 + 60 * on) * dim), static_cast<BYTE>(24 * dim));
    if (on > 0.01f) {
        GraphicsPath ring;
        RoundRect(ring, Grow(r, 1.5f), 19.5f);
        Pen pen(Color(static_cast<BYTE>(220 * on), 235, 241, 255), 1.6f);
        g.DrawPath(&pen, &ring);
    }
    const RectF iconBox(r.X + (r.Width - 32) / 2, r.Y + 14, 32, 32);
    if (icon) {
        ImageAttributes faded;
        ColorMatrix matrix = {{{1, 0, 0, 0, 0}, {0, 1, 0, 0, 0}, {0, 0, 1, 0, 0}, {0, 0, 0, dim, 0}, {0, 0, 0, 0, 1}}};
        faded.SetColorMatrix(&matrix);
        g.DrawImage(icon, iconBox, 0, 0, static_cast<REAL>(icon->GetWidth()), static_cast<REAL>(icon->GetHeight()),
                    UnitPixel, &faded);
    } else {
        // No icon: a glass disc with the initial (or a dash for "none").
        Glass(g, iconBox, 16, static_cast<BYTE>(36 * dim), static_cast<BYTE>(14 * dim), static_cast<BYTE>(110 * dim),
              20);
        const std::wstring mark = c.id == kTileNone ? L"\u2013" : c.label.substr(0, 1);
        Text(g, mark, g_fonts.button.get(), iconBox, Fade(kInk, dim), StringAlignmentCenter, false,
             StringAlignmentCenter);
    }
    Text(g, c.label, g_fonts.note.get(), RectF(r.X + 2, r.Y + 54, r.Width - 4, 22), Fade(kInk, dim),
         StringAlignmentCenter, false, StringAlignmentCenter);
    if (focus) {
        FocusRing(g, r, 18);
    }
}

void WindowButton(Graphics& g, const Control& c) {
    const Motion& m = MotionOf(c.id);
    const RectF& r = c.box;
    if (m.hover > 0.01f) {
        GraphicsPath path;
        RoundRect(path, RectF(r.X + 6, r.Y + 6, r.Width - 12, r.Height - 12), 8);
        SolidBrush fill(c.id == kWinClose ? Color(static_cast<BYTE>(210 * m.hover), 214, 48, 56)
                                          : Color(static_cast<BYTE>(34 * m.hover), 255, 255, 255));
        g.FillPath(&fill, &path);
    }
    Pen pen(c.enabled ? Color(220, 255, 255, 255) : Color(80, 255, 255, 255), 1.2f);
    const REAL cx = r.X + r.Width / 2;
    const REAL cy = r.Y + r.Height / 2;
    if (c.id == kWinClose) {
        g.DrawLine(&pen, cx - 5, cy - 5, cx + 5, cy + 5);
        g.DrawLine(&pen, cx + 5, cy - 5, cx - 5, cy + 5);
    } else {
        g.DrawLine(&pen, cx - 5, cy, cx + 5, cy);
    }
}

void ProgressBar(Graphics& g, const RectF& r, double value) {
    GraphicsPath track;
    RoundRect(track, r, r.Height / 2);
    SolidBrush trackFill(Color(34, 255, 255, 255));
    g.FillPath(&trackFill, &track);
    const REAL width = std::max(r.Height, static_cast<REAL>(r.Width * std::clamp(value, 0.0, 1.0)));
    const RectF filled(r.X, r.Y, width, r.Height);
    GraphicsPath fill;
    RoundRect(fill, filled, r.Height / 2);
    LinearGradientBrush ice(RectF(r.X - 1, r.Y, r.Width + 2, r.Height), Color(255, 190, 206, 234),
                            Color(255, 246, 249, 255), LinearGradientModeHorizontal);
    g.FillPath(&ice, &fill);
    // The bright head of the bar, and a sheen of light running along it.
    Glow(g, RectF(r.X + width - 14, r.Y - 10, 28, r.Height + 20), 90);
    const double phase = std::fmod(Now(), 1.6) / 1.6;
    const REAL sheenX = r.X - 80 + static_cast<REAL>(phase * (width + 160));
    Region clip(&fill);
    g.SetClip(&clip, CombineModeIntersect);
    LinearGradientBrush sheen(RectF(sheenX, r.Y, 80, r.Height), Color(0, 255, 255, 255), Color(0, 255, 255, 255),
                              LinearGradientModeHorizontal);
    Color colors[3] = {Color(0, 255, 255, 255), Color(200, 255, 255, 255), Color(0, 255, 255, 255)};
    REAL positions[3] = {0.0f, 0.5f, 1.0f};
    sheen.SetInterpolationColors(colors, positions, 3);
    g.FillRectangle(&sheen, RectF(sheenX, r.Y, 80, r.Height));
    g.ResetClip();
}

int StepCount() {
    return g_app.browsers.empty() ? 3 : 4;
}

int StepOf(Page page) {
    switch (page) {
    case Page::Welcome:
        return 0;
    case Page::Options:
        return 1;
    case Page::Import:
        return 2;
    case Page::Installing:
    case Page::Done:
        return StepCount() - 1;
    default:
        return -1;
    }
}

// Step dots: the current one is a pill; it stretches over as the page changes.
void StepDots(Graphics& g) {
    REAL x = 48;
    const REAL y = 435;
    for (int i = 0; i < StepCount(); ++i) {
        const float current = std::clamp(MotionOf(kDot + i).on, 0.0f, 1.0f);
        const REAL w = 6.0f + 14.0f * current;
        GraphicsPath path;
        RoundRect(path, RectF(x, y, w, 6), 3);
        SolidBrush brush(Color(static_cast<BYTE>(70 + 160 * current), 255, 255, 255));
        g.FillPath(&brush, &path);
        x += w + 7;
    }
}

// A ring of light expanding from the logo as a page of success arrives.
void Rings(Graphics& g, const RectF& logo, double since) {
    const float cx = logo.X + logo.Width / 2;
    const float cy = logo.Y + logo.Height / 2;
    for (int i = 0; i < 2; ++i) {
        const float t = static_cast<float>((since - 0.05 - i * 0.22) / 1.1);
        if (t <= 0 || t >= 1) {
            continue;
        }
        const float radius = logo.Width * (0.5f + 0.9f * EaseOut(t));
        Pen pen(Color(static_cast<BYTE>(150 * (1 - t)), 230, 238, 255), 2.0f * (1 - t) + 0.5f);
        g.DrawEllipse(&pen, cx - radius, cy - radius, radius * 2, radius * 2);
    }
}

// A check that pops in at the logo's corner and draws itself.
void Check(Graphics& g, const RectF& logo, double since) {
    const float pop = EaseOutBack(static_cast<float>((since - 0.25) / 0.45));
    if (pop <= 0.01f) {
        return;
    }
    const float r = 15.0f * pop;
    const float bx = logo.X + logo.Width * 0.84f;
    const float by = logo.Y + logo.Height * 0.84f;
    Glow(g, RectF(bx - r * 2.2f, by - r * 2.2f, r * 4.4f, r * 4.4f), 70);
    SolidBrush disc(Color(255, 240, 245, 255));
    g.FillEllipse(&disc, bx - r, by - r, r * 2, r * 2);
    const float stroke = std::clamp(static_cast<float>((since - 0.45) / 0.3), 0.0f, 1.0f);
    if (stroke <= 0) {
        return;
    }
    Pen pen(Color(255, 14, 16, 20), 2.2f * pop);
    pen.SetStartCap(LineCapRound);
    pen.SetEndCap(LineCapRound);
    const PointF a(bx - 6 * pop, by + 0.5f * pop);
    const PointF b(bx - 1.8f * pop, by + 4.5f * pop);
    const PointF c(bx + 6 * pop, by - 4.5f * pop);
    const float first = std::min(stroke / 0.4f, 1.0f);
    g.DrawLine(&pen, a, PointF(a.X + (b.X - a.X) * first, a.Y + (b.Y - a.Y) * first));
    if (stroke > 0.4f) {
        const float second = (stroke - 0.4f) / 0.6f;
        g.DrawLine(&pen, b, PointF(b.X + (c.X - b.X) * second, b.Y + (c.Y - b.Y) * second));
    }
}

// -- Pages -------------------------------------------------------------------

const RectF kPrimary(552, 420, 120, 38);
const RectF kSecondary(428, 420, 112, 38);

std::wstring ShortDir(const std::wstring& dir) {
    const std::wstring local = KnownFolder(FOLDERID_LocalAppData);
    if (!local.empty() && Lower(dir).rfind(Lower(local), 0) == 0) {
        return L"%LOCALAPPDATA%" + dir.substr(local.size());
    }
    return dir;
}

bool Working(Page page) {
    return page == Page::Installing || page == Page::Removing;
}

const Browser* Chosen() {
    return g_app.chosen >= 0 && g_app.chosen < static_cast<int>(g_app.browsers.size())
               ? &g_app.browsers[g_app.chosen]
               : nullptr;
}

bool FirefoxBlocked(const Browser& b) {
    return b.key == L"firefox" && g_app.argonProfile;
}

std::wstring ImportNote() {
    const Browser* b = Chosen();
    if (!b) {
        return L"You can also import later in Argon: Settings > Import browser data.";
    }
    if (b->key == L"firefox") {
        return L"Setup copies Firefox's data while it installs, so close Firefox first. Bookmarks and history "
               L"come as one.";
    }
    std::wstring note = L"Close " + b->name + L" before Argon first opens: it locks its files while it runs.";
    if (b->key == L"chrome") {
        note += L" Chrome keeps newer passwords and cookies locked to itself; those stay in Chrome.";
    } else if (b->key == L"chromium-edge") {
        note += L" Edge may keep running in the tray; close it there too.";
    }
    return note;
}

std::vector<Control> Controls(Page page) {
    std::vector<Control> c;
    const Options& o = g_app.options;
    switch (page) {
    case Page::Welcome:
        c.push_back({kCancel, Kind::Secondary, kSecondary, L"Cancel"});
        c.push_back({kNext, Kind::Primary, kPrimary, L"Next"});
        break;
    case Page::Options:
        c.push_back({kPath, Kind::PathBox, RectF(48, 130, 496, 44), o.dir, L"", false, !g_app.existing});
        if (!g_app.existing) {
            c.push_back({kChange, Kind::Secondary, RectF(556, 133, 116, 38), L"Change\u2026"});
        }
        c.push_back({kStartMenu, Kind::Toggle, RectF(48, 198, 624, 52), L"Add to the Start menu",
                     L"Find Argon in Start and in Windows search.", o.startMenu});
        c.push_back({kDesktop, Kind::Toggle, RectF(48, 254, 624, 52), L"Desktop shortcut",
                     L"Put an Argon shortcut on your desktop.", o.desktop});
        c.push_back({kBrowser, Kind::Toggle, RectF(48, 310, 624, 52), L"Let Windows open links in Argon",
                     L"Lists Argon in Settings > Default apps, where you can make it your browser.", o.browser});
        c.push_back({kBack, Kind::Secondary, kSecondary, L"Back"});
        if (g_app.browsers.empty()) {
            c.push_back({kInstall, Kind::Primary, kPrimary, g_app.existing ? L"Update" : L"Install"});
        } else {
            c.push_back({kNext, Kind::Primary, kPrimary, L"Next"});
        }
        break;
    case Page::Import: {
        const size_t count = std::min<size_t>(g_app.browsers.size(), 6);
        REAL x = 48;
        for (size_t i = 0; i < count; ++i) {
            const Browser& b = g_app.browsers[i];
            c.push_back({kTile + static_cast<int>(i), Kind::Tile, RectF(x, 132, 80, 84), b.name, L"",
                         g_app.chosen == static_cast<int>(i), !FirefoxBlocked(b)});
            x += 88;
        }
        c.push_back({kTileNone, Kind::Tile, RectF(x, 132, 80, 84), L"Nothing", L"", g_app.chosen < 0});
        const bool any = Chosen() != nullptr;
        for (int t = 0; t < kTypeCount; ++t) {
            const RectF box(t < 3 ? 48.0f : 368.0f, 240.0f + 36.0f * (t % 3), 300, 28);
            c.push_back({kType + t, Kind::Toggle, box, kTypeLabels[t], L"", any && o.types[t], any});
        }
        c.push_back({kBack, Kind::Secondary, kSecondary, L"Back"});
        c.push_back({kInstall, Kind::Primary, kPrimary, g_app.existing ? L"Update" : L"Install"});
        break;
    }
    case Page::Done:
        c.push_back({kLaunch, Kind::Toggle, RectF(286, 318, 200, 28), L"Open Argon now", L"", g_app.launch});
        c.push_back({kFinish, Kind::Primary, kPrimary, L"Finish"});
        break;
    case Page::Error:
        if (g_app.failure.retry) {
            c.push_back({kClose, Kind::Secondary, kSecondary, L"Close"});
            c.push_back({kRetry, Kind::Primary, kPrimary, L"Try again"});
        } else {
            c.push_back({kClose, Kind::Primary, kPrimary, L"Close"});
        }
        break;
    case Page::Confirm:
        c.push_back({kDeleteData, Kind::Toggle, RectF(48, 290, 624, 60), L"Also delete my browsing data",
                     L"Bookmarks, passwords, history and settings. Leave this off to keep them for later.",
                     o.deleteData});
        c.push_back({kCancel, Kind::Secondary, kSecondary, L"Cancel"});
        c.push_back({kUninstall, Kind::Primary, kPrimary, L"Uninstall"});
        break;
    case Page::Removed:
        c.push_back({kClose, Kind::Primary, kPrimary, L"Close"});
        break;
    default:
        break;
    }
    return c;
}

// The window's own buttons, drawn over every page.
std::vector<Control> WindowControls() {
    return {{kWinMin, Kind::WindowButton, RectF(kWidth - 92, 0, 46, 40)},
            {kWinClose, Kind::WindowButton, RectF(kWidth - 46, 0, 46, 40), L"", L"", false, !Working(g_app.page)}};
}

bool Interactive(const Control& c) {
    return c.enabled && c.kind != Kind::PathBox;
}

void Background(Graphics& g) {
    const RectF all(0, 0, kWidth, kHeight);
    if (g_app.backdrop) {
        // --render: the blurred desktop the acrylic would show, then its tint.
        g.DrawImage(g_app.backdrop.get(), all);
        SolidBrush tint(Color(92, 16, 18, 24));
        g.FillRectangle(&tint, all);
    } else if (g_app.glass) {
        SolidBrush tint(Color(44, 10, 12, 16));
        g.FillRectangle(&tint, all);
    } else {
        LinearGradientBrush fill(all, Color(255, 30, 33, 40), Color(255, 15, 17, 21), LinearGradientModeVertical);
        g.FillRectangle(&fill, all);
    }
    // A soft light from the upper left, as on the start page, and a little
    // more shade where the buttons sit.
    Glow(g, RectF(-260, -300, 760, 620), 22);
    LinearGradientBrush shade(RectF(0, 380, kWidth, 101), Color(0, 0, 0, 0), Color(40, 0, 0, 0),
                              LinearGradientModeVertical);
    g.FillRectangle(&shade, RectF(0, 381, kWidth, 99));
}

// The title in the top left corner, and the window's buttons.
void Chrome(Graphics& g) {
    if (g_app.logo) {
        g.DrawImage(g_app.logo.get(), RectF(16, 12, 16, 16));
    }
    Text(g, g_app.uninstall ? L"Uninstall Argon" : L"Argon Setup", g_fonts.note.get(), RectF(40, 10, 300, 20),
         kInkFaint, StringAlignmentNear, false, StringAlignmentCenter);
    for (const Control& c : WindowControls()) {
        WindowButton(g, c);
    }
}

void Content(Graphics& g, Page page) {
    const bool updating = g_app.existing;
    const double since = Now() - g_app.pageStart;
    switch (page) {
    case Page::Welcome: {
        // The logo floats, and now and then a comet of light runs its orbit.
        const REAL bob = static_cast<REAL>(std::sin(Now() * 1.3) * 4.0);
        const double cycle = std::fmod(Now(), 5.0);
        const float trail = cycle < 2.2 ? static_cast<float>(std::sin(cycle / 2.2 * 3.14159265358979)) : 0.0f;
        Logo(g, RectF(452, 100 + bob, 200, 200), 2.2, trail);
        Heading(g, updating ? L"Update Argon" : L"Welcome to Argon", g_fonts.title.get(), RectF(48, 96, 400, 50));
        Text(g,
             updating ? L"Argon is already on this PC. Setup will update it; your bookmarks, passwords and "
                        L"settings stay as they are."
                      : L"A fast, private browser built on Firefox, made of frosted glass.",
             g_fonts.body.get(), RectF(48, 152, 380, 64), kInkDim);
        REAL y = 234;
        int i = 0;
        for (const wchar_t* line : {L"uBlock Origin built in", L"Lighter than Firefox in the background",
                                    L"Glass everywhere, instant new tabs"}) {
            // The lines arrive one after another.
            const float in = EaseOut(static_cast<float>((since - 0.15 - i * 0.09) / 0.45));
            const REAL shift = 10 * (1 - in);
            SolidBrush dot(Fade(kIce, in));
            g.FillEllipse(&dot, 50.0f + shift, y + 8, 6.0f, 6.0f);
            Text(g, line, g_fonts.label.get(), RectF(68 + shift, y, 360, 22), Fade(kInk, in), StringAlignmentNear,
                 false);
            y += 32;
            ++i;
        }
        break;
    }
    case Page::Options:
        Heading(g, L"Install options", g_fonts.heading.get(), RectF(48, 52, 600, 40));
        Text(g, updating ? L"Location (Argon updates where it is installed)" : L"Location", g_fonts.note.get(),
             RectF(48, 106, 500, 20), kInkDim);
        Text(g,
             L"Needs about " + std::to_wstring(std::max<uint64_t>(1, g_app.package.total / 1048576 + 10)) +
                 L" MB. Installs for you only, no administrator needed.",
             g_fonts.note.get(), RectF(48, 378, 620, 20), kInkFaint);
        break;
    case Page::Import:
        Heading(g, L"Bring your stuff along", g_fonts.heading.get(), RectF(48, 52, 600, 40));
        Text(g, L"Copy your data from a browser you already use. It stays on this PC.", g_fonts.body.get(),
             RectF(48, 96, 620, 24), kInkDim);
        Text(g, ImportNote(), g_fonts.note.get(), RectF(48, 352, 624, 40), kInkFaint);
        break;
    case Page::Installing:
    case Page::Removing: {
        const bool removing = page == Page::Removing;
        Logo(g, RectF(304, 60, 112, 112), 1.4);
        Heading(g, removing ? L"Removing Argon" : (updating ? L"Updating Argon" : L"Installing Argon"),
                g_fonts.heading.get(), RectF(0, 200, kWidth, 40), StringAlignmentCenter);
        Text(g, g_app.progress.Status(), g_fonts.label.get(), RectF(0, 244, kWidth, 24), kInkDim,
             StringAlignmentCenter);
        ProgressBar(g, RectF(150, 292, 420, 6), g_app.shown);
        Text(g, std::to_wstring(static_cast<int>(g_app.shown * 100 + 0.5)) + L"%", g_fonts.note.get(),
             RectF(0, 308, kWidth, 20), kInkFaint, StringAlignmentCenter);
        break;
    }
    case Page::Done: {
        const RectF logo(304, 60, 112, 112);
        Rings(g, logo, since);
        Logo(g, logo, 0);
        Check(g, logo, since);
        Heading(g, updating ? L"Argon is up to date" : L"Argon is ready", g_fonts.heading.get(),
                RectF(0, 200, kWidth, 40), StringAlignmentCenter);
        std::wstring line = g_app.options.startMenu ? L"You'll find it in the Start menu."
                                                    : L"It's installed in " + ShortDir(g_app.options.dir) + L".";
        if (!g_app.options.importNote.empty()) {
            line = g_app.options.importNote;
        }
        Text(g, line, g_fonts.label.get(), RectF(60, 244, kWidth - 120, 44), kInkDim, StringAlignmentCenter);
        break;
    }
    case Page::Error:
        Heading(g, g_app.uninstall ? L"Argon couldn't be removed" : L"Setup couldn't finish", g_fonts.heading.get(),
                RectF(48, 112, 624, 40));
        Text(g, g_app.failure.message, g_fonts.body.get(), RectF(48, 162, 624, 200), kInkDim);
        break;
    case Page::Confirm:
        Logo(g, RectF(48, 56, 84, 84), 0);
        Heading(g, L"Uninstall Argon", g_fonts.heading.get(), RectF(48, 156, 624, 40));
        Text(g,
             L"This removes Argon from this PC: the browser, its shortcuts and its place in Default apps.\n" +
                 ShortDir(g_app.options.dir),
             g_fonts.body.get(), RectF(48, 200, 624, 70), kInkDim, StringAlignmentNear, true, StringAlignmentNear,
             StringTrimmingEllipsisPath);
        break;
    case Page::Removed: {
        const RectF logo(304, 60, 112, 112);
        Rings(g, logo, since);
        Logo(g, logo, 0);
        Heading(g, L"Argon has been removed", g_fonts.heading.get(), RectF(0, 200, kWidth, 40),
                StringAlignmentCenter);
        Text(g,
             g_app.options.deleteData || !DirExists(Join(g_app.options.dir, L"data"))
                 ? L"Thanks for trying it."
                 : L"Your browsing data is kept in " + ShortDir(Join(g_app.options.dir, L"data")) + L".",
             g_fonts.label.get(), RectF(60, 244, kWidth - 120, 24), kInkDim, StringAlignmentCenter, false);
        break;
    }
    }

    for (const Control& c : Controls(page)) {
        const bool focus = g_app.focus == c.id && page == g_app.page;
        switch (c.kind) {
        case Kind::Primary:
        case Kind::Secondary:
            Button(g, c, focus);
            break;
        case Kind::Toggle:
            Toggle(g, c, focus);
            break;
        case Kind::PathBox:
            PathBox(g, c);
            break;
        case Kind::Tile: {
            const int index = c.id - kTile;
            Bitmap* icon = c.id != kTileNone && index < static_cast<int>(g_app.browsers.size())
                                     ? g_app.browsers[index].icon.get()
                                     : nullptr;
            Tile(g, c, icon, focus);
            break;
        }
        case Kind::WindowButton:
            break;
        }
    }
    if (StepOf(page) >= 0) {
        StepDots(g);
    }
}

void Prepare(Graphics& g) {
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetPixelOffsetMode(PixelOffsetModeHalf);
    g.SetInterpolationMode(InterpolationModeHighQualityBicubic);
    g.SetCompositingQuality(CompositingQualityHighQuality);
    g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
    g.ScaleTransform(g_app.scale, g_app.scale);
}

int PixelWidth() {
    return static_cast<int>(std::lround(kWidth * g_app.scale));
}

int PixelHeight() {
    return static_cast<int>(std::lround(kHeight * g_app.scale));
}

std::unique_ptr<Bitmap> Layer(Page page) {
    auto layer = std::make_unique<Bitmap>(PixelWidth(), PixelHeight(), PixelFormat32bppPARGB);
    Graphics g(layer.get());
    g.Clear(Color(0, 0, 0, 0));
    Prepare(g);
    Content(g, page);
    return layer;
}

void DrawLayer(Graphics& g, Bitmap* layer, float alpha, REAL dx, REAL dy) {
    if (alpha <= 0.003f) {
        return;
    }
    ImageAttributes attributes;
    ColorMatrix matrix = {{{1, 0, 0, 0, 0}, {0, 1, 0, 0, 0}, {0, 0, 1, 0, 0}, {0, 0, 0, alpha, 0}, {0, 0, 0, 0, 1}}};
    attributes.SetColorMatrix(&matrix);
    g.DrawImage(layer, RectF(dx, dy, kWidth, kHeight), 0, 0, static_cast<REAL>(layer->GetWidth()),
                static_cast<REAL>(layer->GetHeight()), UnitPixel, &attributes);
}

// Everything, at this moment: background, the page (sliding in during a
// transition), the window's title and buttons.
void Render(Graphics& g) {
    Prepare(g);
    Background(g);
    const float t = TransitionProgress();
    if (t < 1.0f) {
        const float in = EaseOut(t);
        const float out = EaseOut(std::min(1.0f, t * 1.7f));
        if (g_app.fromShot) {
            DrawLayer(g, g_app.fromShot.get(), 1.0f - out, -g_app.dirX * 34 * out, -g_app.dirY * 14 * out);
        }
        auto layer = Layer(g_app.page);
        DrawLayer(g, layer.get(), in, g_app.dirX * 40 * (1 - in), g_app.dirY * 22 * (1 - in));
    } else {
        Content(g, g_app.page);
    }
    Chrome(g);
}

// -- Motion ------------------------------------------------------------------

// Moves every animated value toward where it should be. Returns true while
// something is still moving.
bool Tick(double dt, bool snap = false) {
    bool moving = false;
    const float ease = snap ? 1.0f : static_cast<float>(1.0 - std::exp(-dt * 16.0));
    auto approach = [&](float& value, float target) {
        value += (target - value) * ease;
        if (std::fabs(target - value) > 0.002f) {
            moving = true;
        } else {
            value = target;
        }
    };
    std::vector<Control> all = Controls(g_app.page);
    for (const Control& c : WindowControls()) {
        all.push_back(c);
    }
    for (const Control& c : all) {
        Motion& m = MotionOf(c.id);
        const float hover = (g_app.hover == c.id && c.enabled) ? 1.0f : 0.0f;
        const float press = (g_app.pressed == c.id && g_app.hover == c.id) ? 1.0f : 0.0f;
        const float on = c.on ? 1.0f : 0.0f;
        if (!m.seen || snap) {
            m.seen = true;
            m.hover = hover;
            m.press = press;
            m.on = on;
            m.velocity = 0;
            continue;
        }
        approach(m.hover, hover);
        approach(m.press, press);
        // A spring, so switches and tiles settle with a little bounce.
        const float step = static_cast<float>(std::min(dt, 0.05));
        m.velocity += (380.0f * (on - m.on) - 24.0f * m.velocity) * step;
        m.on += m.velocity * step;
        if (std::fabs(on - m.on) < 0.002f && std::fabs(m.velocity) < 0.01f) {
            m.on = on;
            m.velocity = 0;
        } else {
            moving = true;
        }
    }
    const int step = StepOf(g_app.page);
    for (int i = 0; i < 4; ++i) {
        Motion& m = MotionOf(kDot + i);
        const float target = i == step ? 1.0f : 0.0f;
        if (!m.seen || snap) {
            m.seen = true;
            m.on = target;
        } else {
            approach(m.on, target);
        }
    }
    const double target = g_app.progress.value;
    const double before = g_app.shown;
    g_app.shown = snap ? target : g_app.shown + (target - g_app.shown) * (1.0 - std::exp(-dt * 6.0));
    if (std::fabs(target - g_app.shown) < 0.001) {
        g_app.shown = target;
    } else if (g_app.shown != before) {
        moving = true;
    }
    return moving;
}

// Pages with something always in motion, or just arrived.
bool Alive() {
    const Page p = g_app.page;
    return TransitionProgress() < 1.0f || p == Page::Welcome || Working(p) ||
           ((p == Page::Done || p == Page::Removed) && Now() - g_app.pageStart < 2.0);
}

void Animate() {
    if (!g_app.timer && g_app.hwnd) {
        g_app.timer = true;
        g_app.lastTick = Now();
        SetTimer(g_app.hwnd, 1, 15, nullptr);
    }
}

void OnTimer() {
    const double now = Now();
    const double dt = std::clamp(now - g_app.lastTick, 0.0, 0.1);
    g_app.lastTick = now;
    const bool moving = Tick(dt);
    if (TransitionProgress() >= 1.0f) {
        g_app.fromShot.reset();
        g_app.transStart = -1;
    }
    InvalidateRect(g_app.hwnd, nullptr, FALSE);
    if (!moving && !Alive()) {
        KillTimer(g_app.hwnd, 1);
        g_app.timer = false;
    }
}

// Moves to another page: the old one slides out and fades, the new one comes in.
void GoTo(Page page, float dirX, float dirY) {
    if (!g_app.rendering && g_app.hwnd) {
        g_app.fromShot = g_app.page == page ? nullptr : Layer(g_app.page);
        g_app.transStart = Now();
    }
    g_app.dirX = dirX;
    g_app.dirY = dirY;
    g_app.page = page;
    g_app.pageStart = Now();
    g_app.focus = kNone;
    g_app.hover = kNone;
    g_app.pressed = kNone;
    Animate();
}

// -- Actions -----------------------------------------------------------------

std::wstring DefaultDir() {
    std::wstring programs = KnownFolder(FOLDERID_UserProgramFiles);
    if (programs.empty()) {
        programs = Join(KnownFolder(FOLDERID_LocalAppData), L"Programs");
    }
    return Join(programs, L"Argon");
}

std::wstring WithArgonFolder(std::wstring dir) {
    while (dir.size() > 3 && (dir.back() == L'\\' || dir.back() == L'/')) {
        dir.pop_back();
    }
    if (Lower(Leaf(dir)) != L"argon" && !LooksLikeArgon(dir) && !OnlyArgonData(dir)) {
        dir = Join(dir, L"Argon");
    }
    return dir;
}

void ChooseFolder() {
    IFileOpenDialog* dialog = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) {
        return;
    }
    FILEOPENDIALOGOPTIONS flags = 0;
    dialog->GetOptions(&flags);
    dialog->SetOptions(flags | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    dialog->SetTitle(L"Choose where to install Argon");
    IShellItem* start = nullptr;
    std::wstring parent = Parent(g_app.options.dir);
    if (DirExists(parent) && SUCCEEDED(SHCreateItemFromParsingName(parent.c_str(), nullptr, IID_PPV_ARGS(&start)))) {
        dialog->SetFolder(start);
        start->Release();
    }
    if (SUCCEEDED(dialog->Show(g_app.hwnd))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dialog->GetResult(&item))) {
            PWSTR path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                g_app.options.dir = WithArgonFolder(path);
                CoTaskMemFree(path);
            }
            item->Release();
        }
    }
    dialog->Release();
}

bool ProfileExists(const std::wstring& dir) {
    const std::wstring profile = Join(dir, L"data\\profile");
    return DirExists(profile) && !DirIsEmpty(profile);
}

void EnterImport() {
    g_app.argonProfile = ProfileExists(g_app.options.dir);
    if (const Browser* b = Chosen(); b && FirefoxBlocked(*b)) {
        g_app.chosen = -1;
    }
    GoTo(Page::Import, 1, 0);
}

void StartWork(bool removing) {
    if (g_app.worker.joinable()) {
        g_app.worker.join();
    }
    Options& o = g_app.options;
    const Browser* b = (g_app.page == Page::Import) ? Chosen() : nullptr;
    o.importKey = b ? b->key : L"";
    o.importName = b ? b->name : L"";
    o.importProfile = b ? b->profile : L"";
    o.importNote.clear();
    g_app.progress.Set(0.0, L"Getting ready");
    g_app.shown = 0;
    GoTo(removing ? Page::Removing : Page::Installing, 1, 0);
    g_app.worker = std::thread([removing]() {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        Failure failure;
        const bool ok = removing ? Uninstall(g_app.options, g_app.progress, failure)
                                 : Install(g_app.package, g_app.setupExe, g_app.options, g_app.progress, failure);
        g_app.failure = failure;
        CoUninitialize();
        PostMessageW(g_app.hwnd, kDoneMessage, ok ? 1 : 0, 0);
    });
}

void Launch() {
    const std::wstring exe = Join(g_app.options.dir, L"Argon.exe");
    ShellExecuteW(nullptr, L"open", exe.c_str(), nullptr, g_app.options.dir.c_str(), SW_SHOWNORMAL);
}

void Activate(int id) {
    Options& o = g_app.options;
    if (id >= kType && id < kType + kTypeCount) {
        o.types[id - kType] = !o.types[id - kType];
    } else if (id == kTileNone) {
        g_app.chosen = -1;
    } else if (id >= kTile && id < kTile + 99) {
        g_app.chosen = id - kTile;
    } else {
        switch (id) {
        case kCancel:
        case kClose:
        case kWinClose:
            if (!Working(g_app.page)) {
                DestroyWindow(g_app.hwnd);
            }
            return;
        case kWinMin:
            ShowWindow(g_app.hwnd, SW_MINIMIZE);
            return;
        case kNext:
            if (g_app.page == Page::Welcome) {
                GoTo(Page::Options, 1, 0);
            } else {
                EnterImport();
            }
            break;
        case kBack:
            GoTo(g_app.page == Page::Import ? Page::Options : Page::Welcome, -1, 0);
            break;
        case kChange:
            ChooseFolder();
            break;
        case kStartMenu:
            o.startMenu = !o.startMenu;
            break;
        case kDesktop:
            o.desktop = !o.desktop;
            break;
        case kBrowser:
            o.browser = !o.browser;
            break;
        case kLaunch:
            g_app.launch = !g_app.launch;
            break;
        case kDeleteData:
            o.deleteData = !o.deleteData;
            break;
        case kInstall:
            StartWork(false);
            break;
        case kUninstall:
            StartWork(true);
            break;
        case kRetry:
            GoTo(g_app.uninstall ? Page::Confirm : Page::Options, -1, 0);
            break;
        case kFinish:
            if (g_app.launch) {
                Launch();
            }
            DestroyWindow(g_app.hwnd);
            return;
        default:
            return;
        }
    }
    Animate();
    InvalidateRect(g_app.hwnd, nullptr, FALSE);
}

int HitTest(float x, float y) {
    if (TransitionProgress() < 0.5f) {
        return kNone;  // the page is still arriving
    }
    for (const Control& c : WindowControls()) {
        if (Interactive(c) && c.box.Contains(x, y)) {
            return c.id;
        }
    }
    for (const Control& c : Controls(g_app.page)) {
        if (Interactive(c) && c.box.Contains(x, y)) {
            return c.id;
        }
    }
    return kNone;
}

int HitTest(LPARAM lParam) {
    return HitTest(GET_X_LPARAM(lParam) / g_app.scale, GET_Y_LPARAM(lParam) / g_app.scale);
}

void MoveFocus(bool back) {
    std::vector<int> ids;
    for (const Control& c : Controls(g_app.page)) {
        if (Interactive(c)) {
            ids.push_back(c.id);
        }
    }
    if (ids.empty()) {
        return;
    }
    auto at = std::find(ids.begin(), ids.end(), g_app.focus);
    if (at == ids.end()) {
        g_app.focus = back ? ids.back() : ids.front();
    } else if (back) {
        g_app.focus = at == ids.begin() ? ids.back() : *(at - 1);
    } else {
        g_app.focus = (at + 1 == ids.end()) ? ids.front() : *(at + 1);
    }
    InvalidateRect(g_app.hwnd, nullptr, FALSE);
}

int FirstOf(Kind kind) {
    for (const Control& c : Controls(g_app.page)) {
        if (c.kind == kind && c.enabled) {
            return c.id;
        }
    }
    return kNone;
}

// -- The window --------------------------------------------------------------

void Paint(HWND hwnd) {
    PAINTSTRUCT ps;
    HDC hdc = BeginPaint(hwnd, &ps);
    RECT client;
    GetClientRect(hwnd, &client);
    const int width = client.right - client.left;
    const int height = client.bottom - client.top;
    BP_PAINTPARAMS params = {sizeof(params), BPPF_ERASE, nullptr, nullptr};
    HDC memory = nullptr;
    HPAINTBUFFER buffer = BeginBufferedPaint(hdc, &client, BPBF_TOPDOWNDIB, &params, &memory);
    if (buffer && width > 0 && height > 0) {
        RGBQUAD* bits = nullptr;
        int rowPixels = 0;
        if (SUCCEEDED(GetBufferedPaintBits(buffer, &bits, &rowPixels))) {
            Bitmap canvas(width, height, PixelFormat32bppPARGB);
            {
                Graphics g(&canvas);
                g.Clear(Color(0, 0, 0, 0));
                Render(g);
            }
            BitmapData data;
            Rect all(0, 0, width, height);
            if (canvas.LockBits(&all, ImageLockModeRead, PixelFormat32bppPARGB, &data) == Ok) {
                for (int y = 0; y < height; ++y) {
                    std::memcpy(bits + static_cast<size_t>(y) * rowPixels,
                                static_cast<BYTE*>(data.Scan0) + static_cast<size_t>(y) * data.Stride,
                                static_cast<size_t>(width) * 4);
                }
                canvas.UnlockBits(&data);
            }
        }
        EndBufferedPaint(buffer, TRUE);
    }
    EndPaint(hwnd, &ps);
}

void FitWindow(HWND hwnd, const RECT* suggested) {
    g_app.scale = GetDpiForWindow(hwnd) / 96.0f;
    const int w = PixelWidth();
    const int h = PixelHeight();
    if (suggested) {
        SetWindowPos(hwnd, nullptr, suggested->left, suggested->top, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
        return;
    }
    POINT cursor;
    GetCursorPos(&cursor);
    MONITORINFO monitor = {sizeof(monitor)};
    GetMonitorInfoW(MonitorFromPoint(cursor, MONITOR_DEFAULTTOPRIMARY), &monitor);
    const RECT& area = monitor.rcWork;
    SetWindowPos(hwnd, nullptr, area.left + (area.right - area.left - w) / 2,
                 area.top + (area.bottom - area.top - h) / 2, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
}

LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_NCCALCSIZE:
        if (wParam) {
            return 0;  // no frame: the whole window is the page (DWM keeps the shadow and round corners)
        }
        break;
    case WM_NCACTIVATE:
        return DefWindowProcW(hwnd, message, wParam, -1);  // never paint a frame
    case WM_NCHITTEST: {
        POINT point = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        ScreenToClient(hwnd, &point);
        const float x = point.x / g_app.scale;
        const float y = point.y / g_app.scale;
        if (y < 40 && HitTest(x, y) == kNone) {
            return HTCAPTION;  // drag the window by its top edge
        }
        return HTCLIENT;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        Paint(hwnd);
        return 0;
    case WM_TIMER:
        OnTimer();
        return 0;
    case WM_DPICHANGED:
        FitWindow(hwnd, reinterpret_cast<const RECT*>(lParam));
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_MOUSEMOVE: {
        const int hit = HitTest(lParam);
        if (hit != g_app.hover) {
            g_app.hover = hit;
            Animate();
        }
        TRACKMOUSEEVENT track = {sizeof(track), TME_LEAVE, hwnd, 0};
        TrackMouseEvent(&track);
        return 0;
    }
    case WM_MOUSELEAVE:
        if (g_app.hover != kNone) {
            g_app.hover = kNone;
            Animate();
        }
        return 0;
    case WM_SETCURSOR:
        if (LOWORD(lParam) == HTCLIENT && g_app.hover != kNone) {
            SetCursor(LoadCursorW(nullptr, IDC_HAND));
            return TRUE;
        }
        break;
    case WM_LBUTTONDOWN:
        g_app.pressed = HitTest(lParam);
        if (g_app.pressed != kNone) {
            SetCapture(hwnd);
            Animate();
        }
        return 0;
    case WM_LBUTTONUP: {
        const int pressed = g_app.pressed;
        g_app.pressed = kNone;
        ReleaseCapture();
        Animate();
        if (pressed != kNone && pressed == HitTest(lParam)) {
            Activate(pressed);
        }
        return 0;
    }
    case WM_KEYDOWN:
        if (wParam == VK_TAB) {
            MoveFocus(GetKeyState(VK_SHIFT) < 0);
        } else if (wParam == VK_RETURN) {
            Activate(g_app.focus != kNone ? g_app.focus : FirstOf(Kind::Primary));
        } else if (wParam == VK_SPACE && g_app.focus != kNone) {
            Activate(g_app.focus);
        } else if (wParam == VK_ESCAPE) {
            const int secondary = FirstOf(Kind::Secondary);
            if (secondary == kCancel || secondary == kClose) {
                Activate(secondary);
            } else if (g_app.page == Page::Options || g_app.page == Page::Import) {
                Activate(kBack);
            }
        }
        return 0;
    case kDoneMessage:
        if (g_app.worker.joinable()) {
            g_app.worker.join();
        }
        g_app.shown = g_app.progress.value;
        if (wParam) {
            GoTo(g_app.uninstall ? Page::Removed : Page::Done, 0, 1);
        } else {
            GoTo(Page::Error, 0, 1);
        }
        return 0;
    case WM_CLOSE:
        if (Working(g_app.page)) {
            return 0;  // never stop half way
        }
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

// The glass: the desktop behind the window, blurred (acrylic), through every
// pixel the wizard leaves translucent.
void EnableGlass(HWND hwnd) {
    const BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
    const int round = 2;  // DWMWCP_ROUND
    DwmSetWindowAttribute(hwnd, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &round, sizeof(round));
    const COLORREF border = RGB(84, 88, 98);
    DwmSetWindowAttribute(hwnd, 34 /* DWMWA_BORDER_COLOR */, &border, sizeof(border));

    // Acrylic blur behind the whole window (what the Windows shell itself uses).
    struct AccentPolicy {
        int state;
        int flags;
        DWORD gradient;  // tint, 0xAABBGGRR
        int animation;
    };
    struct CompositionData {
        int attribute;
        void* data;
        SIZE_T size;
    };
    using SetComposition = BOOL(WINAPI*)(HWND, CompositionData*);
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    auto set = user32 ? reinterpret_cast<SetComposition>(
                            reinterpret_cast<void*>(GetProcAddress(user32, "SetWindowCompositionAttribute")))
                      : nullptr;
    if (set) {
        AccentPolicy accent = {4 /* ACCENT_ENABLE_ACRYLICBLURBEHIND */, 2, 0x3A1A1612, 0};
        CompositionData data = {19 /* WCA_ACCENT_POLICY */, &accent, sizeof(accent)};
        g_app.glass = set(hwnd, &data) != FALSE;
    }
    if (!g_app.glass) {
        // Otherwise the system backdrop, through a frame extended over the window.
        const int acrylic = 3;  // DWMSBT_TRANSIENTWINDOW
        const MARGINS sheet = {-1, -1, -1, -1};
        g_app.glass = SUCCEEDED(DwmSetWindowAttribute(hwnd, 38, &acrylic, sizeof(acrylic))) &&
                      SUCCEEDED(DwmExtendFrameIntoClientArea(hwnd, &sheet));
    }
}

std::unique_ptr<Bitmap> LoadLogo() {
    HRSRC found = FindResourceW(nullptr, MAKEINTRESOURCEW(kLogoResource), RT_RCDATA);
    HGLOBAL loaded = found ? LoadResource(nullptr, found) : nullptr;
    const void* data = loaded ? LockResource(loaded) : nullptr;
    if (!data) {
        return nullptr;
    }
    IStream* stream = SHCreateMemStream(static_cast<const BYTE*>(data), SizeofResource(nullptr, found));
    if (!stream) {
        return nullptr;
    }
    std::unique_ptr<Bitmap> decoded(Bitmap::FromStream(stream));
    std::unique_ptr<Bitmap> copy;
    if (decoded && decoded->GetLastStatus() == Ok) {
        copy = std::make_unique<Bitmap>(static_cast<INT>(decoded->GetWidth()), static_cast<INT>(decoded->GetHeight()),
                                        PixelFormat32bppPARGB);
        Graphics g(copy.get());
        g.Clear(Color(0, 0, 0, 0));
        g.DrawImage(decoded.get(), 0, 0, decoded->GetWidth(), decoded->GetHeight());
    }
    decoded.reset();
    stream->Release();
    return copy;
}

void LoadBrowsers() {
    g_app.browsers = DetectBrowsers();
    const std::wstring preferred = DefaultBrowserKey();
    g_app.chosen = -1;
    for (size_t i = 0; i < g_app.browsers.size() && i < 6; ++i) {
        if (g_app.browsers[i].key == preferred) {
            g_app.chosen = static_cast<int>(i);
        }
    }
    if (g_app.chosen < 0 && !g_app.browsers.empty()) {
        g_app.chosen = 0;
    }
}

int RunWizard() {
    HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc = {sizeof(wc)};
    wc.lpfnWndProc = WindowProc;
    wc.hInstance = instance;
    wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(1));
    wc.hIconSm = wc.hIcon;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"ArgonSetup";
    RegisterClassExW(&wc);
    g_app.hwnd = CreateWindowExW(0, wc.lpszClassName, g_app.uninstall ? L"Uninstall Argon" : L"Argon Setup",
                                 WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, CW_USEDEFAULT,
                                 CW_USEDEFAULT, 100, 100, nullptr, nullptr, instance, nullptr);
    if (!g_app.hwnd) {
        return 1;
    }
    EnableGlass(g_app.hwnd);
    FitWindow(g_app.hwnd, nullptr);
    SetWindowPos(g_app.hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
    Tick(0, true);
    // The first page rises into place as the window opens.
    g_app.transStart = Now();
    g_app.pageStart = Now();
    g_app.dirX = 0;
    g_app.dirY = 1;
    ShowWindow(g_app.hwnd, SW_SHOWNORMAL);
    UpdateWindow(g_app.hwnd);
    Animate();
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (g_app.worker.joinable()) {
        g_app.worker.join();
    }
    return (g_app.page == Page::Done || g_app.page == Page::Removed) ? 0 : 1;
}

// -- Screenshots (--render) --------------------------------------------------

bool PngEncoder(CLSID& clsid) {
    UINT count = 0;
    UINT bytes = 0;
    GetImageEncodersSize(&count, &bytes);
    std::vector<BYTE> buffer(bytes);
    auto* codecs = reinterpret_cast<ImageCodecInfo*>(buffer.data());
    GetImageEncoders(count, bytes, codecs);
    for (UINT i = 0; i < count; ++i) {
        if (std::wcscmp(codecs[i].MimeType, L"image/png") == 0) {
            clsid = codecs[i].Clsid;
            return true;
        }
    }
    return false;
}

// The window's acrylic does not exist outside a window: stand in for it with
// the wallpaper, blurred by shrinking and enlarging it.
std::unique_ptr<Bitmap> Backdrop() {
    const std::wstring wallpaper =
        Join(KnownFolder(FOLDERID_RoamingAppData), L"Microsoft\\Windows\\Themes\\TranscodedWallpaper");
    Bitmap source(wallpaper.c_str());
    if (source.GetLastStatus() != Ok) {
        return nullptr;
    }
    auto tiny = std::make_unique<Bitmap>(36, 24, PixelFormat32bppPARGB);
    {
        Graphics g(tiny.get());
        g.SetInterpolationMode(InterpolationModeHighQualityBilinear);
        const REAL w = static_cast<REAL>(source.GetWidth());
        const REAL h = static_cast<REAL>(source.GetHeight());
        g.DrawImage(&source, RectF(0, 0, 36, 24), w * 0.3f, h * 0.25f, w * 0.4f, h * 0.45f, UnitPixel);
    }
    auto blurred = std::make_unique<Bitmap>(static_cast<INT>(kWidth), static_cast<INT>(kHeight), PixelFormat32bppPARGB);
    Graphics g(blurred.get());
    g.SetInterpolationMode(InterpolationModeHighQualityBicubic);
    g.DrawImage(tiny.get(), RectF(-30, -30, kWidth + 60, kHeight + 60), 0, 0, 36, 24, UnitPixel);
    return blurred;
}

// Draws one page, as it looks once it has settled, at the given moment
// (seconds after the page appeared).
int RenderPage(const std::wstring& name, const std::wstring& output, double at) {
    g_app.rendering = true;
    g_app.scale = 1.0f;
    g_app.options.dir = DefaultDir();
    const std::pair<const wchar_t*, Page> pages[] = {
        {L"welcome", Page::Welcome},     {L"options", Page::Options}, {L"import", Page::Import},
        {L"installing", Page::Installing}, {L"done", Page::Done},     {L"error", Page::Error},
        {L"confirm", Page::Confirm},     {L"removing", Page::Removing}, {L"removed", Page::Removed}};
    bool found = false;
    for (const auto& [key, page] : pages) {
        if (name == key) {
            g_app.page = page;
            found = true;
        }
    }
    if (!found) {
        return 2;
    }
    g_app.uninstall = g_app.page == Page::Confirm || g_app.page == Page::Removing || g_app.page == Page::Removed;
    if (!g_app.uninstall) {
        LoadBrowsers();
    }
    g_app.package.total = 370ULL * 1048576;
    g_app.progress.Set(0.42, L"Unpacking the engine");
    g_app.failure = {L"Argon is open. Close every Argon window, then try again.", true};
    g_app.frozen = 1000.0 + at;
    g_app.pageStart = 1000.0;
    g_app.backdrop = Backdrop();
    Tick(0, true);
    Bitmap canvas(static_cast<INT>(kWidth), static_cast<INT>(kHeight), PixelFormat32bppPARGB);
    {
        Graphics g(&canvas);
        g.Clear(Color(255, 20, 22, 27));
        Render(g);
    }
    CLSID png;
    return PngEncoder(png) && canvas.Save(output.c_str(), &png, nullptr) == Ok ? 0 : 1;
}

// -- Uninstaller start -------------------------------------------------------

// The uninstaller cannot delete itself while it runs: it starts a copy of
// itself from the temporary folder and that copy does the work.
int RelaunchFromTemp(const std::wstring& dir, bool silent, const std::wstring& flags) {
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    const std::wstring copy = Join(temp, L"argon-uninstall-" + std::to_wstring(GetCurrentProcessId()) + L".exe");
    if (!CopyFileW(SelfPath().c_str(), copy.c_str(), FALSE)) {
        MessageBoxW(nullptr, (L"The uninstaller could not start.\n" + ErrorText(GetLastError())).c_str(),
                    L"Uninstall Argon", MB_OK | MB_ICONERROR);
        return 1;
    }
    std::wstring command = L"\"" + copy + L"\" --uninstall-from \"" + dir + L"\"" + (silent ? L" /S" : L"") + flags;
    STARTUPINFOW startup = {sizeof(startup)};
    PROCESS_INFORMATION process = {};
    if (!CreateProcessW(copy.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, temp, &startup, &process)) {
        DeleteFileW(copy.c_str());
        return 1;
    }
    AllowSetForegroundWindow(process.dwProcessId);
    DWORD code = 0;
    if (silent) {  // a silent uninstall reports its result to whoever started it
        WaitForSingleObject(process.hProcess, INFINITE);
        GetExitCodeProcess(process.hProcess, &code);
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return static_cast<int>(code);
}

// The temporary copy removes itself once it has exited, and, after an
// uninstall, the uninstall.exe it was started from and the emptied folder.
void DeleteSelfLater(const std::wstring& removed) {
    const std::wstring self = SelfPath();
    if (Lower(Leaf(self)).rfind(L"argon-uninstall-", 0) != 0) {
        return;
    }
    wchar_t system[MAX_PATH];
    GetSystemDirectoryW(system, MAX_PATH);
    const std::wstring cmd = Join(system, L"cmd.exe");
    std::wstring command = L"\"" + cmd + L"\" /d /c ping 127.0.0.1 -n 3 >nul & del /f /q \"" + self + L"\"";
    if (!removed.empty()) {
        const std::wstring uninstaller = Join(removed, L"uninstall.exe");
        command += L" & del /f /q \"" + uninstaller + L"\" & rmdir \"" + removed + L"\"";
    }
    STARTUPINFOW startup = {sizeof(startup)};
    PROCESS_INFORMATION process = {};
    if (CreateProcessW(cmd.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
                       &startup, &process)) {
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
    }
}

}  // namespace

int WINAPI wWinMain(_In_ HINSTANCE, _In_opt_ HINSTANCE, _In_ PWSTR, _In_ int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    GdiplusStartupInput gdiplusInput;
    ULONG_PTR gdiplusToken = 0;
    GdiplusStartup(&gdiplusToken, &gdiplusInput, nullptr);
    BufferedPaintInit();

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::wstring> args;
    for (int i = 1; i < argc; ++i) {
        args.emplace_back(argv[i]);
    }
    if (argv) {
        LocalFree(argv);
    }
    auto has = [&args](const wchar_t* flag) {
        return std::any_of(args.begin(), args.end(), [flag](const std::wstring& a) { return _wcsicmp(a.c_str(), flag) == 0; });
    };
    auto value = [&args](const wchar_t* flag) {
        for (size_t i = 0; i + 1 < args.size(); ++i) {
            if (_wcsicmp(args[i].c_str(), flag) == 0) {
                return args[i + 1];
            }
        }
        return std::wstring();
    };

    int result = 0;
    const bool silent = has(L"/S");
    g_app.setupExe = SelfPath();
    if (args.size() >= 3 && args[0] == L"--pack") {
        AttachConsole(ATTACH_PARENT_PROCESS);
        result = Pack(args[1], args[2], value(L"--version"), value(L"--engine"));
    } else if (args.size() >= 3 && args[0] == L"--render") {
        LoadFonts();
        g_app.logo = LoadLogo();
        result = RenderPage(args[1], args[2], args.size() >= 4 ? _wtof(args[3].c_str()) : 3.0);
    } else if (ReadPackage(g_app.setupExe, g_app.package)) {
        // Installing. An Argon already installed is updated where it is.
        const std::wstring installed = GetString(HKEY_CURRENT_USER, kUninstallKey, L"InstallLocation");
        g_app.existing = !installed.empty() && LooksLikeArgon(installed);
        g_app.options.dir = g_app.existing ? installed : DefaultDir();
        for (const std::wstring& a : args) {
            if (a.rfind(L"/D=", 0) == 0 && a.size() > 3) {
                g_app.options.dir = a.substr(3);
                g_app.existing = LooksLikeArgon(g_app.options.dir);
            }
        }
        g_app.options.integrate = !has(L"--no-integration");
        for (const std::wstring& a : args) {
            if (_wcsnicmp(a.c_str(), L"/IMPORT=", 8) == 0 && a.size() > 8) {
                g_app.options.importKey = a.substr(8);
                g_app.options.importName = a.substr(8);
                if (g_app.options.importKey == L"firefox") {
                    g_app.options.importName = L"Firefox";
                    g_app.options.importProfile = FirefoxProfile();
                }
            }
        }
        if (silent) {
            g_app.options.desktop = !has(L"--no-desktop");
            Failure failure;
            result = Install(g_app.package, g_app.setupExe, g_app.options, g_app.progress, failure) ? 0 : 1;
        } else {
            LoadFonts();
            g_app.logo = LoadLogo();
            LoadBrowsers();
            result = RunWizard();
        }
    } else {
        // Uninstalling: run from a temporary copy of uninstall.exe.
        std::wstring dir = value(L"--uninstall-from");
        if (dir.empty()) {
            const std::wstring own = Parent(g_app.setupExe);
            if (!LooksLikeArgon(own)) {
                MessageBoxW(nullptr, L"This copy of Argon Setup has nothing to install.", L"Argon Setup",
                            MB_OK | MB_ICONINFORMATION);
                result = 1;
            } else {
                std::wstring flags;
                for (const wchar_t* flag : {L"--no-integration", L"--delete-data"}) {
                    if (has(flag)) {
                        flags += std::wstring(L" ") + flag;
                    }
                }
                result = RelaunchFromTemp(own, silent, flags);
            }
        } else {
            g_app.uninstall = true;
            g_app.options.dir = dir;
            g_app.options.integrate = !has(L"--no-integration");
            g_app.options.deleteData = has(L"--delete-data");
            g_app.page = Page::Confirm;
            if (silent) {
                Failure failure;
                result = Uninstall(g_app.options, g_app.progress, failure) ? 0 : 1;
            } else {
                LoadFonts();
                g_app.logo = LoadLogo();
                result = RunWizard();
            }
            DeleteSelfLater(result == 0 ? dir : std::wstring());
        }
    }

    g_app.logo.reset();
    g_app.backdrop.reset();
    g_app.fromShot.reset();
    g_app.browsers.clear();  // their icons are GDI+ bitmaps: gone before GDI+ shuts down
    for (auto* font : {&g_fonts.title, &g_fonts.heading, &g_fonts.body, &g_fonts.label, &g_fonts.button,
                       &g_fonts.note}) {
        font->reset();
    }
    g_fonts.display.reset();
    g_fonts.text.reset();
    g_fonts.strong.reset();
    BufferedPaintUnInit();
    GdiplusShutdown(gdiplusToken);
    CoUninitialize();
    return result;
}
