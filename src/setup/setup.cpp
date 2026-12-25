// Argon Setup: installs Argon for the current user, with a frosted-glass wizard.
// Native Win32 + GDI+, no runtime dependencies (static CRT). Built by build.ps1.
//
// One program, four jobs:
//   ArgonSetup.exe                       the setup wizard (the package is appended to it)
//   ArgonSetup.exe /S [/D=<folder>] [/IMPORT=<browser>]
//                                        install without a window, with data from e.g. zen or edge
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
#include <winver.h>

#include <algorithm>
using std::max;
using std::min;
#include <gdiplus.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "version.lib")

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
constexpr UINT kCountedMessage = WM_APP + 2;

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
    // uninstall.update is the updater's log: it names folders of the PC that built Argon.
    return leaf == L"argon-unbranded" || leaf == L"uninstall.exe" || leaf == L"uninstall.update" ||
           endsWith(L".argon-new") || endsWith(L".part");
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

struct Options {
    std::wstring dir;
    bool startMenu = true;
    bool desktop = true;
    bool browser = true;
    bool integrate = true;   // false only for tests: no shortcuts, no registry
    bool deleteData = false; // uninstall: also delete the profile
    std::wstring importKey;  // browser to bring data from, empty for none
    std::wstring importName;
    std::wstring importData;  // Firefox family: its profile. Chromium: the folder with Local State
    bool importGecko = false; // Firefox or a fork of it: Setup copies the files itself
    bool importFork = false;  // a Chromium browser Argon's importer needs the folder of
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
std::wstring ShortcutTarget(const std::wstring& link, std::wstring* arguments = nullptr) {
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
            std::vector<wchar_t> text(32768);
            if (arguments && SUCCEEDED(shell->GetArguments(text.data(), static_cast<int>(text.size())))) {
                *arguments = text.data();
            }
        }
        file->Release();
    }
    shell->Release();
    return target;
}

// Removes shortcuts that start this Argon's engine without Argon.exe. The engine
// used to make them ("Firefox", "Argon Private Browsing"), and they open a second,
// empty profile. Web apps name Argon's profile and are left alone.
void RemoveEngineShortcuts(const std::wstring& dir) {
    const std::wstring core = Lower(Join(dir, L"core"));
    for (const std::wstring& folder : {KnownFolder(FOLDERID_Programs), KnownFolder(FOLDERID_Desktop)}) {
        std::vector<std::wstring> found;
        WIN32_FIND_DATAW entry = {};
        const HANDLE search = folder.empty() ? INVALID_HANDLE_VALUE
                                             : FindFirstFileW(Join(folder, L"*.lnk").c_str(), &entry);
        if (search == INVALID_HANDLE_VALUE) {
            continue;
        }
        do {
            if (!(entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
                found.push_back(Join(folder, entry.cFileName));
            }
        } while (FindNextFileW(search, &entry));
        FindClose(search);
        for (const std::wstring& link : found) {
            std::wstring arguments;
            const std::wstring target = Lower(ShortcutTarget(link, &arguments));
            if ((target == Join(core, L"firefox.exe") || target == Join(core, L"private_browsing.exe")) &&
                Lower(arguments).find(L"-profile") == std::wstring::npos) {
                DeleteFileW(link.c_str());
            }
        }
    }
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
// Two families, told apart by what is on the disk rather than by a list, so
// forks count too:
//
// Firefox and its forks (Zen, LibreWolf, Waterfox, Floorp...) keep a
// profiles.ini in a folder of their own under %APPDATA%. Each profile notes the
// program that last opened it, and that program's application.ini carries
// Firefox's id and its own name. Setup copies the profile's files into Argon's
// profile itself: Firefox only imports from other Firefox profiles when a
// profile is reset.
//
// Chromium browsers keep "User Data\Local State". For them Setup leaves
// <install>\data\argon-import.json, and Argon imports with Firefox's own
// importer the first time it opens (argon.cfg), plus cookies, which that
// importer leaves out.

enum Brand : int {  // icons in setup.rc, for browsers whose program is gone
    kNoBrand = 0, kBrandChrome = 110, kBrandEdge, kBrandBrave, kBrandOpera, kBrandOperaGx, kBrandVivaldi,
    kBrandChromium, kBrandArc, kBrandCanary, kBrandFirefox,
};

// How much of each kind of data a browser holds, counted in the background.
// -1: not known (yet).
struct Counts {
    std::atomic<int> total[kTypeCount];
    std::atomic<int> usable[kTypeCount];  // without what the browser keeps locked to itself
    Counts() {
        for (int t = 0; t < kTypeCount; ++t) {
            total[t] = -1;
            usable[t] = -1;
        }
    }
    void Set(int type, int all, int locked = 0) {
        total[type] = all;
        usable[type] = all < 0 ? -1 : std::max(0, all - locked);
    }
};

struct Browser {
    std::wstring key;   // Firefox's importer key; for forks, the name in lower case
    std::wstring name;
    std::wstring exe;   // for its icon; empty when the program is gone
    std::wstring data;  // Firefox family: the profile. Chromium: the folder with Local State
    bool gecko = false;        // Firefox or a fork of it
    bool fork = false;         // a Chromium browser the importer does not know by name
    bool argon = false;        // a profile Argon itself left outside its own folder
    bool installed = true;
    bool cardsLocked = false;  // payment cards only it can read
    bool preferred = false;    // Windows opens links with it
    int brand = kNoBrand;
    uint64_t used = 0;         // when it last ran (FILETIME)
    std::shared_ptr<Bitmap> icon;
    std::shared_ptr<Counts> counts = std::make_shared<Counts>();
};

// -- Reading what other programs wrote ---------------------------------------

std::string Utf8(const std::wstring& text) {
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0,
                                          nullptr, nullptr);
    std::string out(bytes, '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), out.data(), bytes, nullptr, nullptr);
    return out;
}

std::wstring Wide(const std::string& text) {
    const int count = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring out(count, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), out.data(), count);
    return out;
}

// The whole file, even while its owner has it open. Empty when it can't be read.
std::string ReadShared(const std::wstring& path) {
    std::string out;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return out;
    }
    LARGE_INTEGER size;
    if (GetFileSizeEx(file, &size) && size.QuadPart > 0 && size.QuadPart < (256LL << 20)) {
        out.resize(static_cast<size_t>(size.QuadPart));
        DWORD got = 0;
        if (!ReadFile(file, out.data(), static_cast<DWORD>(out.size()), &got, nullptr)) {
            got = 0;
        }
        out.resize(got);
    }
    CloseHandle(file);
    return out;
}

// An .ini file in UTF-8 (the Windows functions would read it in the old code page).
class Ini {
public:
    struct Section {
        std::wstring name;
        std::map<std::wstring, std::wstring> values;
    };
    explicit Ini(const std::wstring& path) {
        const std::wstring text = Wide(ReadShared(path));
        size_t at = 0;
        while (at < text.size()) {
            size_t end = text.find(L'\n', at);
            end = end == std::wstring::npos ? text.size() : end;
            std::wstring line = text.substr(at, end - at);
            at = end + 1;
            while (!line.empty() && (line.back() == L'\r' || line.back() == L' ')) {
                line.pop_back();
            }
            if (line.size() > 2 && line.front() == L'[' && line.back() == L']') {
                sections.push_back({line.substr(1, line.size() - 2), {}});
            } else if (const size_t equals = line.find(L'='); equals != std::wstring::npos && !sections.empty()) {
                sections.back().values[line.substr(0, equals)] = line.substr(equals + 1);
            }
        }
    }
    std::wstring Get(const wchar_t* section, const wchar_t* key) const {
        for (const Section& s : sections) {
            if (s.name == section) {
                const auto found = s.values.find(key);
                return found == s.values.end() ? std::wstring() : found->second;
            }
        }
        return std::wstring();
    }
    std::vector<Section> sections;
};

uint64_t LastWrite(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA data;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) {
        return 0;
    }
    return static_cast<uint64_t>(data.ftLastWriteTime.dwHighDateTime) << 32 | data.ftLastWriteTime.dwLowDateTime;
}

// The names in `dir` that match `pattern`: folders, or files.
std::vector<std::wstring> List(const std::wstring& dir, const wchar_t* pattern, bool folders) {
    std::vector<std::wstring> out;
    WIN32_FIND_DATAW data;
    HANDLE find = FindFirstFileExW(Join(dir, pattern).c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr,
                                   FIND_FIRST_EX_LARGE_FETCH);
    if (find == INVALID_HANDLE_VALUE) {
        return out;
    }
    do {
        const bool folder = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (folder == folders && std::wcscmp(data.cFileName, L".") != 0 && std::wcscmp(data.cFileName, L"..") != 0) {
            out.push_back(data.cFileName);
        }
    } while (FindNextFileW(find, &data));
    FindClose(find);
    return out;
}

bool EndsWith(const std::wstring& text, const std::wstring& end) {
    return text.size() >= end.size() && text.compare(text.size() - end.size(), end.size(), end) == 0;
}

// The end of `"key" :` at or after `at` in JSON text, or npos.
size_t JsonKey(const std::string& json, const std::string& key, size_t at) {
    const std::string quoted = "\"" + key + "\"";
    while ((at = json.find(quoted, at)) != std::string::npos) {
        size_t next = json.find_first_not_of(" \t\r\n", at + quoted.size());
        if (next != std::string::npos && json[next] == ':') {
            next = json.find_first_not_of(" \t\r\n", next + 1);
            return next == std::string::npos ? json.size() : next;
        }
        at += quoted.size();
    }
    return std::string::npos;
}

// How often `"key": <value...` appears; any value when `value` is empty.
int JsonCount(const std::string& json, const std::string& key, const std::string& value = std::string()) {
    int count = 0;
    for (size_t at = JsonKey(json, key, 0); at != std::string::npos; at = JsonKey(json, key, at)) {
        count += json.compare(at, value.size(), value) == 0 ? 1 : 0;
    }
    return count;
}

// Empties the array `key` of the object that `json` is.
void JsonEmptyArray(std::string& json, const std::string& key) {
    int depth = 0;
    size_t start = std::string::npos;
    for (size_t i = 0; i < json.size(); ++i) {
        const char c = json[i];
        if (c == '"') {
            const size_t open = i;
            for (++i; i < json.size() && json[i] != '"'; ++i) {
                i += json[i] == '\\' ? 1 : 0;
            }
            if (depth == 1 && start == std::string::npos && json.compare(open + 1, i - open - 1, key) == 0) {
                const size_t value = JsonKey(json, key, open);
                if (value != std::string::npos && value < json.size() && json[value] == '[') {
                    start = value;
                }
            }
        } else if (c == '[' || c == '{') {
            ++depth;
        } else if (c == ']' || c == '}') {
            --depth;
            if (depth == 1 && start != std::string::npos) {
                json.replace(start, i - start + 1, "[]");
                return;
            }
        }
    }
}

std::string JsonString(const std::wstring& text) {
    std::string out = "\"";
    for (const char c : Utf8(text)) {
        if (c == '"' || c == '\\') {
            out += '\\';
        }
        out += c;
    }
    return out + "\"";
}

// Counts rows with the SQLite that comes with Windows. The file is opened as
// immutable: nothing is locked and nothing is written, even while the browser
// that owns it runs. -1 when it can't be read.
int CountRows(const std::wstring& path, const char* sql) {
    using Open = int(WINAPI*)(const char*, void**, int, const char*);
    using Prepare = int(WINAPI*)(void*, const char*, int, void**, const char**);
    using Step = int(WINAPI*)(void*);
    using Column = int(WINAPI*)(void*, int);
    static HMODULE library = LoadLibraryExW(L"winsqlite3.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!library || !FileExists(path)) {
        return -1;
    }
    auto get = [](const char* name) { return reinterpret_cast<void*>(GetProcAddress(library, name)); };
    const auto open = reinterpret_cast<Open>(get("sqlite3_open_v2"));
    const auto prepare = reinterpret_cast<Prepare>(get("sqlite3_prepare_v2"));
    const auto step = reinterpret_cast<Step>(get("sqlite3_step"));
    const auto column = reinterpret_cast<Column>(get("sqlite3_column_int"));
    const auto finalize = reinterpret_cast<Step>(get("sqlite3_finalize"));
    const auto close = reinterpret_cast<Step>(get("sqlite3_close"));
    if (!open || !prepare || !step || !column || !finalize || !close) {
        return -1;
    }
    std::string uri = "file:///";
    for (const char c : Utf8(path)) {
        if (c == '%' || c == '?' || c == '#') {
            char escaped[8];
            sprintf_s(escaped, "%%%02X", c);
            uri += escaped;
        } else {
            uri += c == '\\' ? '/' : c;
        }
    }
    uri += "?immutable=1";
    int count = -1;
    void* db = nullptr;
    void* statement = nullptr;
    if (open(uri.c_str(), &db, 0x1 /* read only */ | 0x40 /* URI */, nullptr) == 0 &&
        prepare(db, sql, -1, &statement, nullptr) == 0 && step(statement) == 100 /* SQLITE_ROW */) {
        count = column(statement, 0);
    }
    finalize(statement);
    close(db);
    return count;
}

// The program in a command line such as "C:\...\zen.exe" -osint -url "%1".
std::wstring ProgramOf(const std::wstring& command) {
    if (command.empty()) {
        return command;
    }
    if (command[0] == L'"') {
        return command.substr(1, command.find(L'"', 1) - 1);
    }
    const size_t end = Lower(command).find(L".exe");
    return end == std::wstring::npos ? command : command.substr(0, end + 4);
}

// Every program registered with Windows as a browser.
std::vector<std::wstring> RegisteredBrowsers() {
    std::vector<std::wstring> out;
    for (HKEY root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
        const std::wstring clients = L"Software\\Clients\\StartMenuInternet";
        HKEY key = nullptr;
        if (RegOpenKeyExW(root, clients.c_str(), 0, KEY_READ, &key) != ERROR_SUCCESS) {
            continue;
        }
        wchar_t name[256];
        DWORD length = 256;
        for (DWORD i = 0; RegEnumKeyExW(key, i, name, &length, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
             ++i, length = 256) {
            const std::wstring exe =
                ProgramOf(GetString(root, clients + L"\\" + name + L"\\shell\\open\\command", nullptr));
            if (FileExists(exe)) {
                out.push_back(exe);
            }
        }
        RegCloseKey(key);
    }
    return out;
}

std::wstring AppPath(const wchar_t* exe) {
    for (HKEY root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
        const std::wstring path = ProgramOf(
            GetString(root, std::wstring(L"Software\\Microsoft\\Windows\\CurrentVersion\\App Paths\\") + exe, nullptr));
        if (!path.empty() && FileExists(path)) {
            return path;
        }
    }
    return std::wstring();
}

// The name a program gives itself, without a trailing "Browser".
std::wstring TidyName(std::wstring name) {
    if (name.size() > 8 && EndsWith(Lower(name), L" browser")) {
        name.resize(name.size() - 8);
    }
    return name;
}

std::wstring ProductName(const std::wstring& exe) {
    DWORD unused = 0;
    const DWORD size = GetFileVersionInfoSizeW(exe.c_str(), &unused);
    std::vector<BYTE> info(size);
    if (!size || !GetFileVersionInfoW(exe.c_str(), 0, size, info.data())) {
        return std::wstring();
    }
    struct Language {
        WORD language, page;
    };
    Language* languages = nullptr;
    UINT bytes = 0;
    if (!VerQueryValueW(info.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&languages), &bytes) ||
        bytes < sizeof(Language)) {
        return std::wstring();
    }
    wchar_t query[64];
    swprintf_s(query, L"\\StringFileInfo\\%04x%04x\\ProductName", languages[0].language, languages[0].page);
    wchar_t* text = nullptr;
    return VerQueryValueW(info.data(), query, reinterpret_cast<void**>(&text), &bytes) && text ? TidyName(text)
                                                                                               : std::wstring();
}

// -- Firefox and its forks ---------------------------------------------------

struct GeckoApp {
    std::wstring name;
    std::wstring exe;
};

// The Firefox-based browser installed in `dir`, if there is one. Thunderbird and
// the like have another id; Pale Moon and Basilisk split off so long ago that
// their engine's version, and their files, are not Firefox's any more.
bool ReadGeckoApp(const std::wstring& dir, GeckoApp& app) {
    if (dir.empty() || !FileExists(Join(dir, L"application.ini"))) {
        return false;
    }
    const Ini ini(Join(dir, L"application.ini"));
    if (ini.Get(L"App", L"ID") != L"{ec8030f7-c20a-464f-9b0e-13a3a9e97384}" ||
        _wtoi(Ini(Join(dir, L"platform.ini")).Get(L"Build", L"Milestone").c_str()) < 102) {
        return false;
    }
    app.name = TidyName(ini.Get(L"App", L"Name"));
    for (const std::wstring& name : {ini.Get(L"App", L"RemotingName"), Lower(app.name), std::wstring(L"firefox")}) {
        const std::wstring exe = Join(dir, name + L".exe");
        if (!name.empty() && FileExists(exe)) {
            app.exe = exe;
            break;
        }
    }
    return !app.name.empty() && !app.exe.empty();
}

// Argon's own engine: ...\Argon\core.
bool IsArgonCore(const std::wstring& dir) {
    return Lower(Leaf(dir)) == L"core" && (LooksLikeArgon(Parent(dir)) || Lower(Leaf(Parent(dir))) == L"argon");
}

// The profiles in a profiles.ini, the one its browser opens first.
std::vector<std::wstring> ProfilesIn(const std::wstring& root) {
    const Ini ini(Join(root, L"profiles.ini"));
    auto resolve = [&root](std::wstring path) {
        std::replace(path.begin(), path.end(), L'/', L'\\');
        return path.find(L':') == std::wstring::npos ? Join(root, path) : path;
    };
    std::vector<std::wstring> opened;
    std::vector<std::wstring> others;
    for (const Ini::Section& s : ini.sections) {
        auto get = [&s](const wchar_t* key) {
            const auto found = s.values.find(key);
            return found == s.values.end() ? std::wstring() : found->second;
        };
        if (s.name.rfind(L"Install", 0) == 0 && !get(L"Default").empty()) {
            opened.push_back(resolve(get(L"Default")));
        } else if (s.name.rfind(L"Profile", 0) == 0 && !get(L"Path").empty()) {
            others.insert(get(L"Default") == L"1" ? others.begin() : others.end(), resolve(get(L"Path")));
        }
    }
    opened.insert(opened.end(), others.begin(), others.end());
    return opened;
}

void FindFirefoxes(std::vector<Browser>& found) {
    const std::wstring roaming = KnownFolder(FOLDERID_RoamingAppData);
    std::vector<std::wstring> roots;  // folders with a profiles.ini: %APPDATA%\zen, %APPDATA%\Mozilla\Firefox
    for (const std::wstring& name : List(roaming, L"*", true)) {
        const std::wstring dir = Join(roaming, name);
        if (FileExists(Join(dir, L"profiles.ini"))) {
            roots.push_back(dir);
        }
        for (const std::wstring& inner : List(dir, L"*", true)) {
            if (FileExists(Join(Join(dir, inner), L"profiles.ini"))) {
                roots.push_back(Join(dir, inner));
            }
        }
    }
    std::vector<GeckoApp> registered;
    for (const std::wstring& exe : RegisteredBrowsers()) {
        GeckoApp app;
        if (ReadGeckoApp(Parent(exe), app)) {
            registered.push_back(app);
        }
    }
    for (const std::wstring& root : roots) {
        std::vector<std::wstring> seen;  // one entry for each browser in a folder: the profile it opens
        for (const std::wstring& profile : ProfilesIn(root)) {
            if (!FileExists(Join(profile, L"places.sqlite"))) {
                continue;
            }
            const std::wstring dir =
                Ini(Join(profile, L"compatibility.ini")).Get(L"Compatibility", L"LastPlatformDir");
            Browser b;
            b.gecko = true;
            b.data = profile;
            for (const wchar_t* file : {L"places.sqlite", L"places.sqlite-wal", L"prefs.js"}) {
                b.used = std::max(b.used, LastWrite(Join(profile, file)));
            }
            GeckoApp app;
            bool known = !IsArgonCore(dir) && ReadGeckoApp(dir, app);
            for (size_t i = 0; !known && !IsArgonCore(dir) && i < registered.size(); ++i) {
                known = Lower(registered[i].name) == Lower(Leaf(root));  // moved since it last ran
                app = known ? registered[i] : app;
            }
            if (known) {
                b.name = app.name;
                b.exe = app.exe;
            } else if (IsArgonCore(dir)) {
                b.name = L"Argon";
                b.argon = true;
            } else if (EndsWith(Lower(root), L"\\mozilla\\firefox")) {
                b.name = L"Firefox";
                b.installed = false;
            } else {
                continue;  // some program that is gone: nothing to call it, no icon to show
            }
            b.key = Lower(b.name);
            b.brand = b.name == L"Firefox" ? kBrandFirefox : kNoBrand;
            // Cards are encrypted with a key Windows keeps under the browser's own name.
            b.cardsLocked = b.name != L"Firefox" && !b.argon;
            if (std::find(seen.begin(), seen.end(), b.key) == seen.end()) {
                seen.push_back(b.key);
                found.push_back(b);
            }
        }
    }
}

// Firefox is running when another program holds its profile's lock.
bool ProfileInUse(const std::wstring& profile) {
    HANDLE lock = CreateFileW(Join(profile, L"parent.lock").c_str(), GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0,
                              nullptr);
    if (lock == INVALID_HANDLE_VALUE) {
        return GetLastError() == ERROR_SHARING_VIOLATION || GetLastError() == ERROR_LOCK_VIOLATION;
    }
    CloseHandle(lock);
    return false;
}

// A preference that is switched on in a profile.
bool PrefOn(const std::string& prefs, const std::string& name) {
    return prefs.find("user_pref(\"" + name + "\", true)") != std::string::npos;
}

const char kRustLogins[] = "signon.storage.rust.active";
const char kRustAddresses[] = "extensions.formautofill.addresses.storage.rust.active";
const char kRustCards[] = "extensions.formautofill.creditCards.storage.rust.active";

void CountFirefox(const Browser& b) {
    Counts& c = *b.counts;
    const std::string prefs = ReadShared(Join(b.data, L"prefs.js"));
    const std::wstring places = Join(b.data, L"places.sqlite");
    c.Set(kBookmarks, CountRows(places, "SELECT COUNT(*) FROM moz_bookmarks WHERE type = 1"));
    c.Set(kHistory, CountRows(places, "SELECT COUNT(*) FROM moz_places WHERE visit_count > 0 AND hidden = 0"));
    c.Set(kPasswords, PrefOn(prefs, kRustLogins)
                          ? CountRows(Join(b.data, L"logins.db"),
                                      "SELECT (SELECT COUNT(*) FROM loginsL WHERE is_deleted = 0) + "
                                      "(SELECT COUNT(*) FROM loginsM WHERE is_overridden = 0)")
                          : JsonCount(ReadShared(Join(b.data, L"logins.json")), "encryptedPassword"));
    c.Set(kFormData, CountRows(Join(b.data, L"formhistory.sqlite"), "SELECT COUNT(*) FROM moz_formhistory"));
    const int cards = PrefOn(prefs, kRustCards)
                          ? CountRows(Join(b.data, L"autofill.db"), "SELECT COUNT(*) FROM credit_cards_data")
                          : JsonCount(ReadShared(Join(b.data, L"autofill-profiles.json")), "cc-number-encrypted");
    c.Set(kCards, cards, b.cardsLocked ? cards : 0);
    c.Set(kCookies, CountRows(Join(b.data, L"cookies.sqlite"), "SELECT COUNT(*) FROM moz_cookies"));
}

// Copies the chosen kinds of data from a Firefox-based browser's profile into
// Argon's. What an existing Argon profile had of the same kinds moves to
// data\profile-backup. Everything is copied aside first, so a copy that fails
// half way changes nothing.
bool CopyProfile(const Options& o, Failure& failure) {
    if (o.importData.empty()) {
        o.importNote = L"No " + o.importName + L" profile was found, so there was nothing to copy.";
        return true;
    }
    const std::wstring data = Join(o.dir, L"data");
    const std::wstring target = Join(data, L"profile");
    const std::wstring stage = Join(data, L"profile-import");
    const bool existing = DirExists(target) && !DirIsEmpty(target);
    const std::string prefs = ReadShared(Join(o.importData, L"prefs.js"));
    const bool rustLogins = PrefOn(prefs, kRustLogins);
    const bool rustForms = PrefOn(prefs, kRustAddresses) || PrefOn(prefs, kRustCards);

    std::vector<std::wstring> copy;     // files to bring
    std::vector<std::wstring> replace;  // Argon's own files that go with them
    std::string settings;               // where Argon finds what was copied
    auto setting = [&](const char* name, bool on) {
        if (on || existing) {
            settings += std::string("user_pref(\"") + name + "\", " + (on ? "true" : "false") + ");\n";
        }
    };
    auto take = [&](std::initializer_list<const wchar_t*> files, std::initializer_list<const wchar_t*> also) {
        bool any = false;
        for (const wchar_t* file : files) {
            if (FileExists(Join(o.importData, file))) {
                copy.push_back(file);
                any = true;
            }
        }
        if (any) {  // never clear Argon's data for a kind the other browser has none of
            replace.insert(replace.end(), files.begin(), files.end());
            replace.insert(replace.end(), also.begin(), also.end());
        }
        return any;
    };
    if (o.types[kBookmarks] || o.types[kHistory]) {
        take({L"places.sqlite", L"favicons.sqlite"}, {});
    }
    if (o.types[kPasswords] && FileExists(Join(o.importData, L"key4.db"))) {
        if (rustLogins ? take({L"logins.db", L"logins.json", L"key4.db"}, {L"logins-backup.json"})
                       : take({L"logins.json", L"logins-backup.json", L"key4.db"}, {L"logins.db"})) {
            setting(kRustLogins, rustLogins);
        }
    }
    if (o.types[kFormData]) {
        take({L"formhistory.sqlite"}, {});
    }
    if (o.types[kFormData] || o.types[kCards]) {
        if (rustForms ? take({L"autofill.db", L"autofill-profiles.json"}, {})
                      : take({L"autofill-profiles.json"}, {L"autofill.db"})) {
            setting(kRustAddresses, o.types[kFormData] && PrefOn(prefs, kRustAddresses));
            setting(kRustCards, o.types[kCards] && PrefOn(prefs, kRustCards));
        }
    }
    if (o.types[kCookies]) {
        take({L"cookies.sqlite"}, {});
    }
    if (copy.empty()) {
        return true;
    }

    DeleteTree(stage);
    DWORD error = EnsureDirectory(target);
    error = error ? error : EnsureDirectory(stage);
    if (error) {
        failure = {L"Setup could not create Argon's profile.\n" + ErrorText(error), false};
        return false;
    }
    std::vector<std::wstring> staged;
    for (const std::wstring& name : copy) {
        for (const std::wstring& file : {name, name + L"-wal"}) {
            const std::wstring from = Join(o.importData, file);
            if (!FileExists(from)) {
                continue;
            }
            if (!CopyFileW(from.c_str(), Join(stage, file).c_str(), FALSE)) {
                error = GetLastError();
                DeleteTree(stage);
                failure = {L"Setup could not copy " + file + L" from " + o.importName + L".\n" + ErrorText(error),
                           error == ERROR_SHARING_VIOLATION || error == ERROR_LOCK_VIOLATION};
                return false;
            }
            SetFileAttributesW(Join(stage, file).c_str(), FILE_ATTRIBUTE_NORMAL);
            staged.push_back(file);
        }
    }
    // Addresses and cards share a file: leave out the kind that wasn't chosen.
    const std::wstring forms = Join(stage, L"autofill-profiles.json");
    if (FileExists(forms) && !(o.types[kFormData] && o.types[kCards])) {
        std::string json = ReadShared(forms);
        JsonEmptyArray(json, o.types[kCards] ? "addresses" : "creditCards");
        auto out = File::Create(forms);
        if (!out || !out->Write(json.data(), json.size())) {
            DeleteTree(stage);
            failure = {L"Setup could not write Argon's profile.\n" + ErrorText(GetLastError()), false};
            return false;
        }
    }

    // The swap: Argon's old files out, the copies in; all of it undone if a move fails.
    std::wstring backup = Join(data, L"profile-backup");
    for (int i = 2; DirExists(backup); ++i) {
        backup = Join(data, L"profile-backup-" + std::to_wstring(i));
    }
    std::vector<std::pair<std::wstring, std::wstring>> moved;
    auto move = [&](const std::wstring& from, const std::wstring& to) {
        if (!MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            error = GetLastError();
            return false;
        }
        moved.emplace_back(from, to);
        return true;
    };
    bool ok = true;
    bool backedUp = false;
    for (const std::wstring& name : replace) {
        for (const wchar_t* tail : {L"", L"-wal", L"-shm", L"-journal"}) {
            const std::wstring old = Join(target, name + tail);
            if (ok && FileExists(old)) {
                backedUp = true;
                error = EnsureDirectory(backup);
                ok = !error && move(old, Join(backup, name + tail));
            }
        }
    }
    for (const std::wstring& file : staged) {
        ok = ok && move(Join(stage, file), Join(target, file));
    }
    if (ok && !settings.empty()) {
        // The last line for a preference wins.
        const std::wstring path = Join(target, L"prefs.js");
        const std::string all = ReadShared(path) + settings;
        auto out = File::Create(path);
        ok = out && out->Write(all.data(), all.size());
        error = ok ? 0 : GetLastError();
    }
    if (!ok) {
        for (auto it = moved.rbegin(); it != moved.rend(); ++it) {
            MoveFileExW(it->second.c_str(), it->first.c_str(), MOVEFILE_REPLACE_EXISTING);
        }
        DeleteTree(stage);
        failure = {L"Setup could not put " + o.importName + L"'s data in Argon's profile.\n" + ErrorText(error), true};
        return false;
    }
    DeleteTree(stage);
    o.importNote = L"Your " + o.importName + L" data is in.";
    if (backedUp) {
        o.importNote += L" What Argon had before is in data\\" + Leaf(backup) + L".";
    }
    return true;
}

// -- Chromium browsers -------------------------------------------------------

// The program that keeps its data in ...\<name>\User Data: next to it, or in
// Program Files under the same path.
std::wstring ChromiumProgram(const std::wstring& home, const std::vector<std::wstring>& registered) {
    const std::wstring local = KnownFolder(FOLDERID_LocalAppData);
    std::vector<std::wstring> dirs = {Join(home, L"Application")};
    if (home.size() > local.size() && Lower(home).rfind(Lower(local), 0) == 0) {
        const std::wstring inner = home.substr(local.size() + 1);
        for (REFKNOWNFOLDERID folder : {FOLDERID_ProgramFiles, FOLDERID_ProgramFilesX86}) {
            dirs.push_back(Join(Join(KnownFolder(folder), inner), L"Application"));
        }
    }
    const wchar_t* const others[] = {L"proxy", L"helper", L"update", L"setup", L"install", L"crash", L"service"};
    for (const std::wstring& dir : dirs) {
        for (const std::wstring& exe : registered) {
            if (Lower(Parent(exe)) == Lower(dir)) {
                return exe;
            }
        }
        for (const std::wstring& name : List(dir, L"*.exe", false)) {
            const std::wstring lower = Lower(name);
            if (std::none_of(std::begin(others), std::end(others),
                             [&lower](const wchar_t* part) { return lower.find(part) != std::wstring::npos; })) {
                return Join(dir, name);
            }
        }
    }
    return std::wstring();
}

void FindChromiums(std::vector<Browser>& found) {
    const std::wstring local = KnownFolder(FOLDERID_LocalAppData);
    const std::wstring roaming = KnownFolder(FOLDERID_RoamingAppData);
    const std::vector<std::wstring> registered = RegisteredBrowsers();
    std::wstring arc;  // a Store app: its data is inside its package
    for (const std::wstring& name : List(Join(local, L"Packages"), L"TheBrowserCompany.Arc_*", true)) {
        arc = Join(Join(Join(local, L"Packages"), name), L"LocalCache\\Local\\Arc\\User Data");
    }
    struct Known {
        const wchar_t* key;
        const wchar_t* name;
        int brand;
        std::wstring data;
        std::wstring exe;
    };
    // The ones Firefox's importer knows by name.
    const Known known[] = {
        {L"chrome", L"Chrome", kBrandChrome, Join(local, L"Google\\Chrome\\User Data"), AppPath(L"chrome.exe")},
        {L"chromium-edge", L"Edge", kBrandEdge, Join(local, L"Microsoft\\Edge\\User Data"), AppPath(L"msedge.exe")},
        {L"brave", L"Brave", kBrandBrave, Join(local, L"BraveSoftware\\Brave-Browser\\User Data"),
         AppPath(L"brave.exe")},
        {L"opera", L"Opera", kBrandOpera, Join(roaming, L"Opera Software\\Opera Stable"),
         Join(local, L"Programs\\Opera\\opera.exe")},
        {L"opera-gx", L"Opera GX", kBrandOperaGx, Join(roaming, L"Opera Software\\Opera GX Stable"),
         Join(local, L"Programs\\Opera GX\\opera.exe")},
        {L"vivaldi", L"Vivaldi", kBrandVivaldi, Join(local, L"Vivaldi\\User Data"), AppPath(L"vivaldi.exe")},
        {L"arc", L"Arc", kBrandArc, arc, L""},
        {L"canary", L"Chrome Canary", kBrandCanary, Join(local, L"Google\\Chrome SxS\\User Data"), L""},
        {L"chromium", L"Chromium", kBrandChromium, Join(local, L"Chromium\\User Data"), L""},
    };
    std::vector<std::wstring> taken;
    auto add = [&](Browser b) {
        b.used = LastWrite(Join(b.data, L"Local State"));
        found.push_back(b);
    };
    for (const Known& k : known) {
        taken.push_back(Lower(k.data));
        if (k.data.empty() || !FileExists(Join(k.data, L"Local State"))) {
            continue;
        }
        Browser b;
        b.key = k.key;
        b.name = k.name;
        b.brand = k.brand;
        b.data = k.data;
        b.exe = FileExists(k.exe) ? k.exe : ChromiumProgram(Parent(k.data), registered);
        b.installed = !b.exe.empty() || b.key == L"arc";
        // Chrome's and Edge's payment cards are locked to them on Windows.
        b.cardsLocked = b.key == L"chrome" || b.key == L"chromium-edge" || b.key == L"canary";
        add(b);
    }
    // Any other browser built like them: a User Data folder with a program that goes with it.
    for (const std::wstring& name : List(local, L"*", true)) {
        const std::wstring dir = Join(local, name);
        std::vector<std::wstring> homes = {dir};
        for (const std::wstring& inner : List(dir, L"*", true)) {
            homes.push_back(Join(dir, inner));
        }
        for (const std::wstring& home : homes) {
            Browser b;
            b.data = Join(home, L"User Data");
            if (!FileExists(Join(b.data, L"Local State")) || !FileExists(Join(b.data, L"Default\\Preferences")) ||
                std::find(taken.begin(), taken.end(), Lower(b.data)) != taken.end()) {
                continue;
            }
            b.exe = ChromiumProgram(home, registered);
            b.name = b.exe.empty() ? std::wstring() : ProductName(b.exe);
            if (b.name.empty()) {
                continue;
            }
            b.key = Lower(b.name);
            b.fork = true;
            add(b);
        }
    }
}

void CountChromium(const Browser& b) {
    Counts& c = *b.counts;
    const std::string state = ReadShared(Join(b.data, L"Local State"));
    std::wstring profile = b.data;
    if (const size_t at = JsonKey(state, "last_used", 0); at != std::string::npos && state[at] == '"') {
        profile = Join(b.data, Wide(state.substr(at + 1, state.find('"', at + 1) - at - 1)));
    }
    if (!FileExists(Join(profile, L"Preferences"))) {
        profile = DirExists(Join(b.data, L"Default")) ? Join(b.data, L"Default") : b.data;
    }
    // "v20": encrypted so that only the browser itself can read it.
    auto count = [&](int type, const wchar_t* file, const char* all, const char* locked) {
        const std::wstring path = Join(profile, file);
        const int total = CountRows(path, all);
        c.Set(type, total, locked && total > 0 ? std::max(0, CountRows(path, locked)) : 0);
    };
    if (FileExists(Join(profile, L"Bookmarks"))) {
        c.Set(kBookmarks, JsonCount(ReadShared(Join(profile, L"Bookmarks")), "type", "\"url\""));
    } else {
        c.Set(kBookmarks, b.key == L"arc" ? -1 : 0);
    }
    count(kHistory, L"History", "SELECT COUNT(*) FROM urls WHERE hidden = 0", nullptr);
    count(kPasswords, L"Login Data", "SELECT COUNT(*) FROM logins WHERE blacklisted_by_user = 0",
          "SELECT COUNT(*) FROM logins WHERE blacklisted_by_user = 0 AND hex(substr(password_value, 1, 3)) = '763230'");
    count(kFormData, L"Web Data", "SELECT COUNT(*) FROM autofill", nullptr);
    const int cards = CountRows(Join(profile, L"Web Data"), "SELECT COUNT(*) FROM credit_cards");
    c.Set(kCards, cards, b.cardsLocked ? cards : 0);
    count(kCookies, FileExists(Join(profile, L"Network\\Cookies")) ? L"Network\\Cookies" : L"Cookies",
          "SELECT COUNT(*) FROM cookies",
          "SELECT COUNT(*) FROM cookies WHERE hex(substr(encrypted_value, 1, 3)) = '763230'");
}

// Leaves the import for Argon to do when it first opens.
bool RequestImport(const Options& o, Failure& failure) {
    std::string json = "{\"browser\": " + JsonString(o.importKey) + ", \"name\": " + JsonString(o.importName);
    if (o.importFork) {
        json += ", \"data\": " + JsonString(o.importData);
    }
    json += ", \"types\": [";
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
    o.importNote = L"Your " + o.importName + L" data comes in when Argon first opens. If " + o.importName +
                   L" is running, close it first.";
    return true;
}

// -- All of them -------------------------------------------------------------

// A program's icon, as Explorer shows it, with its transparency.
std::shared_ptr<Bitmap> ShellIcon(const std::wstring& path) {
    if (path.empty()) {
        return nullptr;
    }
    IShellItemImageFactory* factory = nullptr;
    if (FAILED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&factory)))) {
        return nullptr;
    }
    HBITMAP handle = nullptr;
    const HRESULT got = factory->GetImage(SIZE{128, 128}, SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK, &handle);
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

// A PNG in this program's resources.
std::unique_ptr<Bitmap> LoadPicture(int id) {
    HRSRC found = FindResourceW(nullptr, MAKEINTRESOURCEW(id), RT_RCDATA);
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

// The program Windows opens web links with.
std::wstring DefaultBrowser() {
    const std::wstring id =
        GetString(HKEY_CURRENT_USER,
                  L"Software\\Microsoft\\Windows\\Shell\\Associations\\UrlAssociations\\https\\UserChoice", L"ProgId");
    return id.empty() ? id : ProgramOf(GetString(HKEY_CLASSES_ROOT, id + L"\\shell\\open\\command", nullptr));
}

// Every browser with data to bring: the default one first, then by last use;
// those whose program is gone come last.
std::vector<Browser> DetectBrowsers() {
    std::vector<Browser> found;
    FindFirefoxes(found);
    FindChromiums(found);
    const std::wstring preferred = Lower(DefaultBrowser());
    for (Browser& b : found) {
        b.preferred = !b.exe.empty() && Lower(b.exe) == preferred;
    }
    std::stable_sort(found.begin(), found.end(), [](const Browser& a, const Browser& b) {
        auto rank = [](const Browser& x) { return x.preferred ? 0 : (x.argon ? 2 : (x.installed ? 1 : 3)); };
        return rank(a) != rank(b) ? rank(a) < rank(b) : a.used > b.used;
    });
    return found;
}

bool Install(const Package& package, const std::wstring& setupExe, const Options& options, Progress& progress,
             Failure& failure) {
    const std::wstring& dir = options.dir;
    progress.Set(0.0, L"Getting ready");
    if (ArgonRunning(dir)) {
        failure = {L"Argon is open. Close every Argon window, then try again.", true};
        return false;
    }
    if (options.importGecko && ProfileInUse(options.importData)) {
        failure = {options.importName + L" is open. Close it so Setup can copy its data, then try again.", true};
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
        progress.Set(0.95, L"Copying your " + options.importName + L" data");
        if (!(options.importGecko ? CopyProfile(options, failure) : RequestImport(options, failure))) {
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
    RemoveEngineShortcuts(dir);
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
        RemoveEngineShortcuts(dir);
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
// The pieces of a page come in one after another as the old page leaves; the
// buttons at the bottom stay and change their words. Everything that can be
// hovered, pressed or switched eases between its states. With Windows'
// animation effects switched off, nothing moves.

enum class Page { Welcome, Options, Import, Installing, Done, Error, Confirm, Removing, Removed };

enum : int {
    kNone = 0, kNext, kBack, kCancel, kInstall, kChange, kStartMenu, kDesktop, kBrowser,
    kFinish, kLaunch, kClose, kRetry, kUninstall, kDeleteData, kPath, kWinClose, kWinMin,
    kPick = 100,      // kPick + i: browser i
    kPickNone = 199,  // import nothing
    kType = 200,      // kType + ImportType
    // Only for motion and changing text, not controls:
    kSlotPrimary = 800, kSlotSecondary, kWait, kNoteText, kStatusText,
    kDot = 900,       // step dots
};

enum class Kind { Primary, Secondary, Toggle, PathBox, Source, Check, WindowButton };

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
    float focus = 0;
    float live = 1;      // 0 while it can't be used
    float show = 0;      // 0 while it isn't on the page (buttons at the bottom, step dots)
    float on = 0;
    float velocity = 0;  // of `on`: switches spring into place
    bool seen = false;
};

// Text on its way from one wording to the next.
struct Swap {
    std::wstring now;
    std::wstring before;
    double since = -1;
};

// A picture in memory (premultiplied ARGB) that GDI+ can draw on and the
// wizard can read and blend itself, which is far faster than GDI+ doing it.
struct Surface {
    int width;
    int height;
    std::vector<uint32_t> pixels;
    std::unique_ptr<Bitmap> bitmap;  // over `pixels`
    Surface(int w, int h)
        : width(w), height(h), pixels(static_cast<size_t>(w) * h),
          bitmap(std::make_unique<Bitmap>(w, h, w * 4, PixelFormat32bppPARGB,
                                          reinterpret_cast<BYTE*>(pixels.data()))) {}
    void Clear() { std::fill(pixels.begin(), pixels.end(), 0u); }
};

struct App {
    HWND hwnd = nullptr;
    float scale = 1.0f;
    bool glass = false;      // the window shows the desktop through it
    bool rendering = false;  // --render: one still frame, no window
    bool offscreen = false;  // --offscreen: tests run the real window outside every monitor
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
    std::thread counter;               // counts what is in them
    std::atomic<bool> closing{false};
    int chosen = -1;                   // browser to import from, -1 for none
    int shown = -1;                    // the browser in the panel: the last one chosen
    bool touched = false;              // the user has made a choice of their own
    bool sourceOpen = false;           // the chosen browser is running
    bool argonProfile = false;         // the install folder already has an Argon profile
    float pick = 0;                    // where the selection is, in rows
    float pickVelocity = 0;
    float fresh = 0;                   // 0: the panel shows a browser. 1: it shows Argon alone
    float counted[kTypeCount] = {};    // the numbers in the panel, on their way
    double pickedAt = -10;
    std::vector<double> sparks;        // when each light sets off from the browser to Argon
    std::map<int, Swap> swaps;
    std::wstring slotLabels[2];        // the buttons at the bottom: primary, secondary
    bool still = false;                // Windows' animation effects are off
    std::map<int, Motion> motion;
    std::unique_ptr<Surface> fromShot;     // the page being left, during a transition
    std::unique_ptr<Surface> layer;        // the page coming in
    std::unique_ptr<Surface> background;   // drawn once, used by every frame
    std::map<int, std::unique_ptr<Surface>> logos;  // the logo with its glow, by size in pixels
    std::map<std::pair<const void*, int>, std::unique_ptr<Surface>> sprites;  // icons, by size in pixels
    float dirX = 0;
    float dirY = 1;
    double pageStart = 0;
    double shownProgress = 0;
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

// Seconds.
constexpr double kLeave = 0.20;       // a page leaving
constexpr double kEnterDelay = 0.07;  // until the first piece of the next one
constexpr double kEnterStep = 0.032;  // between its pieces
constexpr double kEnter = 0.38;       // each piece
constexpr double kSwap = 0.24;        // text changing its words
constexpr double kSpark = 0.80;       // light on its way from a browser to Argon

constexpr int kMaxBrowsers = 6;
const RectF kPrimary(552, 420, 120, 38);
const RectF kSecondary(428, 420, 112, 38);
const RectF kPanel(320, 128, 352, 272);  // the import page: what comes along

void Animate();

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
    StringFormat format(StringFormat::GenericTypographic());  // no padding: left edges line up
    format.SetFormatFlags(StringFormatFlagsNoClip | (wrap ? 0 : StringFormatFlagsNoWrap));
    format.SetAlignment(align);
    format.SetLineAlignment(vertical);
    format.SetTrimming(trimming);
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

// Closes in on the control as the keyboard reaches it.
void FocusRing(Graphics& g, const RectF& r, REAL radius, float amount) {
    if (amount <= 0.01f) {
        return;
    }
    const REAL gap = 3 + 4 * (1 - amount);
    GraphicsPath path;
    RoundRect(path, Grow(r, gap), radius + gap);
    Pen pen(Color(static_cast<BYTE>(170 * amount), 255, 255, 255), 1.6f);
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

// Rounds a colour value up or down at random, by its fraction: soft glows stay
// smooth instead of showing rings.
class Dither {
public:
    uint32_t Pack(float a, float r, float g, float b) {  // premultiplied, 0..255
        seed_ = seed_ * 1664525u + 1013904223u;
        const float noise = static_cast<float>(seed_ >> 16) / 65536.0f;
        auto byte = [noise](float v) { return static_cast<uint32_t>(std::clamp(v + noise, 0.0f, 255.0f)); };
        return byte(a) << 24 | byte(r) << 16 | byte(g) << 8 | byte(b);
    }

private:
    uint32_t seed_ = 7;
};

float GlowAt(float x, float y, const RectF& r) {
    const float dx = (x - (r.X + r.Width / 2)) / (r.Width / 2);
    const float dy = (y - (r.Y + r.Height / 2)) / (r.Height / 2);
    const float t = std::clamp(1.0f - std::sqrt(dx * dx + dy * dy), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

// The logo in its glow, scaled once for each size it is shown at. The picture
// is 1.9 times the logo's size.
Bitmap* LogoSprite(REAL size) {
    const int pixels = static_cast<int>(std::lround(size * g_app.scale));
    auto& sprite = g_app.logos[pixels];
    if (!sprite) {
        const int full = static_cast<int>(std::lround(pixels * 1.9f));
        sprite = std::make_unique<Surface>(full, full);
        const RectF all(0, 0, static_cast<REAL>(full), static_cast<REAL>(full));
        Dither dither;
        for (int y = 0; y < full; ++y) {
            for (int x = 0; x < full; ++x) {
                const float a = 36.0f * GlowAt(x + 0.5f, y + 0.5f, all) / 255.0f;
                sprite->pixels[static_cast<size_t>(y) * full + x] =
                    a > 0 ? dither.Pack(a * 255, a * 220, a * 232, a * 255) : 0;
            }
        }
        if (g_app.logo) {
            Graphics g(sprite->bitmap.get());
            g.SetInterpolationMode(InterpolationModeHighQualityBicubic);
            g.SetPixelOffsetMode(PixelOffsetModeHalf);
            const REAL edge = pixels * 0.45f;
            g.DrawImage(g_app.logo.get(),
                        RectF(edge, edge, static_cast<REAL>(pixels), static_cast<REAL>(pixels)));
        }
    }
    return sprite->bitmap.get();
}

// The logo, and a comet of light running along its orbit (`period` seconds a
// turn; 0 for none). `trail` 0..1 fades the comet in and out.
void Logo(Graphics& g, const RectF& r, double period, float trail = 1.0f) {
    Bitmap* sprite = LogoSprite(r.Width);
    const RectF place(r.X - r.Width * 0.45f, r.Y - r.Height * 0.45f, r.Width * 1.9f, r.Height * 1.9f);
    if (g_app.scale >= 1.5f) {
        // Small pixels: whole-pixel steps look smooth, and copying is much faster than resampling.
        const GraphicsState state = g.Save();
        g.ResetTransform();
        g.SetInterpolationMode(InterpolationModeNearestNeighbor);
        g.DrawImage(sprite, static_cast<INT>(std::lround(place.X * g_app.scale)),
                    static_cast<INT>(std::lround(place.Y * g_app.scale)), static_cast<INT>(sprite->GetWidth()),
                    static_cast<INT>(sprite->GetHeight()));
        g.Restore(state);
    } else {
        g.DrawImage(sprite, place);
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

// Text that changes where it stands: the old line lifts away as the new one
// rises into its place. `slot` says which text this is.
void SwapText(Graphics& g, int slot, const std::wstring& text, const Font* font, const RectF& box, const Color& color,
              StringAlignment align = StringAlignmentNear, bool wrap = true,
              StringAlignment vertical = StringAlignmentNear) {
    Swap& s = g_app.swaps[slot];
    if (s.now != text) {
        s.since = s.now.empty() || g_app.still ? -1 : Now();
        s.before = s.now;
        s.now = text;
        Animate();
    }
    const float t = s.since < 0 ? 1.0f : static_cast<float>((Now() - s.since) / kSwap);
    if (t >= 1.0f) {
        Text(g, text, font, box, color, align, wrap, vertical);
        return;
    }
    const float in = EaseOut(t);
    const float out = 1.0f - EaseOut(std::min(1.0f, t * 1.8f));
    Text(g, s.before, font, RectF(box.X, box.Y - 6 * (1 - out), box.Width, box.Height), Fade(color, out), align, wrap,
         vertical);
    Text(g, text, font, RectF(box.X, box.Y + 6 * (1 - in), box.Width, box.Height), Fade(color, in), align, wrap,
         vertical);
}

void Button(Graphics& g, const RectF& box, bool primary, const std::wstring& label, int slot) {
    const Motion& m = MotionOf(slot);
    if (m.show <= 0.01f) {
        return;
    }
    const RectF r = ScaleAround(box, (0.94f + 0.06f * m.show) * (1.0f + 0.02f * m.hover - 0.045f * m.press));
    const REAL radius = r.Height / 2;
    if (primary) {
        GraphicsPath path;
        RoundRect(path, r, radius);
        const float alpha = (26 + (206 + 23 * m.hover) * m.live) * m.show;
        LinearGradientBrush fill(Grow(r, 1), Color(static_cast<BYTE>(alpha), 255, 255, 255),
                                 Color(static_cast<BYTE>(alpha), 226, 233, 246), LinearGradientModeVertical);
        g.FillPath(&fill, &path);
        // Dark on the bright button, light on the dimmed one.
        const float dark = std::clamp(m.live * 2 - 1, 0.0f, 1.0f);
        const Color ink = dark > 0 ? Fade(Color(255, 12, 14, 18), dark) : Fade(kInkFaint, 1 - m.live * 2);
        SwapText(g, slot, label, g_fonts.button.get(), r, Fade(ink, m.show), StringAlignmentCenter, false,
                 StringAlignmentCenter);
    } else {
        Glass(g, r, radius, static_cast<BYTE>((26 + 24 * m.hover) * m.show),
              static_cast<BYTE>((12 + 14 * m.hover) * m.show), static_cast<BYTE>((90 + 45 * m.hover) * m.show),
              static_cast<BYTE>(26 * m.show));
        SwapText(g, slot, label, g_fonts.button.get(), r, Fade(kInk, m.show * (0.5f + 0.5f * m.live)),
                 StringAlignmentCenter, false, StringAlignmentCenter);
    }
    FocusRing(g, r, radius, m.focus * m.show);
}

void Toggle(Graphics& g, const Control& c) {
    const Motion& m = MotionOf(c.id);
    const float dim = 0.4f + 0.6f * m.live;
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
    // The knob slides over, stretches while held, and turns from light to dark.
    const REAL knob = 12.0f + 2.0f * fillAmount;
    const REAL wide = knob + 4.0f * m.press;
    const REAL x = track.X + 5 + (40 - 10 - 14) * on + (14 - knob) / 2 - 4.0f * m.press * fillAmount;
    const REAL y = track.Y + 11 - knob / 2;
    const BYTE shade = static_cast<BYTE>(255 - (255 - 14) * fillAmount);
    SolidBrush knobFill(Color(static_cast<BYTE>(230 * dim), shade, static_cast<BYTE>(shade + 2 * fillAmount),
                              static_cast<BYTE>(shade + 6 * fillAmount)));
    GraphicsPath knobPath;
    RoundRect(knobPath, RectF(x, y, wide, knob), knob / 2);
    g.FillPath(&knobFill, &knobPath);
    FocusRing(g, track, 11, m.focus);
    Text(g, c.label, g_fonts.label.get(), RectF(c.box.X + 54, c.box.Y, c.box.Width - 54, 28), Fade(kInk, dim),
         StringAlignmentNear, false, StringAlignmentCenter);
    if (!c.detail.empty()) {
        Text(g, c.detail, g_fonts.note.get(), RectF(c.box.X + 54, c.box.Y + 26, c.box.Width - 54, 36),
             Fade(kInkDim, dim * (0.88f + 0.12f * m.hover)));
    }
}

void PathBox(Graphics& g, const Control& c) {
    Glass(g, c.box, 12, 22, 10, 80, 22);
    // Its own trimming keeps the end of a long path, so no SwapText here.
    Text(g, c.label, g_fonts.label.get(), RectF(c.box.X + 16, c.box.Y, c.box.Width - 32, c.box.Height),
         c.enabled ? kInk : kInkDim, StringAlignmentNear, false, StringAlignmentCenter, StringTrimmingEllipsisPath);
}

// A picture scaled once to the size it is shown at.
Bitmap* Sprite(Bitmap* picture, REAL size) {
    const int pixels = std::max(1, static_cast<int>(std::lround(size * g_app.scale)));
    auto& sprite = g_app.sprites[{picture, pixels}];
    if (!sprite) {
        sprite = std::make_unique<Surface>(pixels, pixels);
        Graphics g(sprite->bitmap.get());
        g.SetInterpolationMode(InterpolationModeHighQualityBicubic);
        g.SetPixelOffsetMode(PixelOffsetModeHalf);
        ImageAttributes edges;
        edges.SetWrapMode(WrapModeTileFlipXY);  // no dark fringe
        g.DrawImage(picture, RectF(0, 0, static_cast<REAL>(pixels), static_cast<REAL>(pixels)), 0, 0,
                    static_cast<REAL>(picture->GetWidth()), static_cast<REAL>(picture->GetHeight()), UnitPixel,
                    &edges);
    }
    return sprite->bitmap.get();
}

// A browser's icon, centred on (x, y).
void BrowserIcon(Graphics& g, const Browser& b, REAL x, REAL y, REAL size, float grow = 1.0f) {
    Bitmap* picture = b.icon ? b.icon.get() : (b.argon ? g_app.logo.get() : nullptr);
    if (picture) {
        g.DrawImage(Sprite(picture, size), RectF(x - size * grow / 2, y - size * grow / 2, size * grow, size * grow));
    }
}

std::wstring LastUsed(const Browser& b) {
    if (b.argon) {
        return L"A second Argon profile";
    }
    if (!b.installed) {
        return L"Uninstalled, its data is still here";
    }
    if (b.preferred) {
        return L"Your default browser";
    }
    auto local = [](uint64_t time) {
        const FILETIME utc = {static_cast<DWORD>(time), static_cast<DWORD>(time >> 32)};
        FILETIME here = {};
        FileTimeToLocalFileTime(&utc, &here);
        return here;
    };
    auto day = [](const FILETIME& t) {
        return static_cast<int64_t>((static_cast<uint64_t>(t.dwHighDateTime) << 32 | t.dwLowDateTime) / 864000000000ULL);
    };
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    const FILETIME then = local(b.used);
    const int64_t days =
        day(local(static_cast<uint64_t>(now.dwHighDateTime) << 32 | now.dwLowDateTime)) - day(then);
    if (days <= 0) {
        return L"Used today";
    }
    if (days == 1) {
        return L"Used yesterday";
    }
    if (days < 14) {
        return L"Used " + std::to_wstring(days) + L" days ago";
    }
    SYSTEMTIME date;
    FileTimeToSystemTime(&then, &date);
    const wchar_t* const months[] = {L"Jan", L"Feb", L"Mar", L"Apr", L"May", L"Jun",
                                     L"Jul", L"Aug", L"Sep", L"Oct", L"Nov", L"Dec"};
    return L"Last used " + std::to_wstring(date.wDay) + L" " + months[(date.wMonth + 11) % 12] + L" " +
           std::to_wstring(date.wYear);
}

// One browser in the list. The selection is drawn once, behind all of them: it slides.
void SourceRow(Graphics& g, const Control& c) {
    const Motion& m = MotionOf(c.id);
    const bool none = c.id == kPickNone;
    const float on = std::clamp(m.on, 0.0f, 1.0f);
    const RectF& r = c.box;
    if (m.hover * (1 - on) > 0.01f) {
        GraphicsPath path;
        RoundRect(path, r, 10);
        SolidBrush fill(Color(static_cast<BYTE>(14 * m.hover * (1 - on)), 255, 255, 255));
        g.FillPath(&fill, &path);
    }
    const bool tall = r.Height >= 44;
    const REAL size = tall ? 28.0f : 20.0f;
    const REAL cx = r.X + 8 + size / 2;
    const REAL cy = r.Y + r.Height / 2;
    const float grow = 1.0f + 0.06f * m.hover - 0.10f * m.press;
    if (none) {
        // An empty window: nothing in it yet.
        const float ink = 110 + 90 * std::max(on, m.hover);
        Pen pen(Color(static_cast<BYTE>(ink), 245, 247, 250), 1.5f);
        const REAL w = size * 0.72f * grow;
        const REAL h = size * 0.60f * grow;
        GraphicsPath window;
        RoundRect(window, RectF(cx - w / 2, cy - h / 2, w, h), 3.5f);
        g.DrawPath(&pen, &window);
        g.DrawLine(&pen, cx - w / 2, cy - h / 2 + h * 0.3f, cx + w / 2, cy - h / 2 + h * 0.3f);
    } else {
        BrowserIcon(g, g_app.browsers[c.id - kPick], cx, cy, size, grow);
    }
    const REAL x = r.X + 8 + size + 12;
    const REAL w = r.X + r.Width - x - 8;
    const Color ink = Fade(kInk, 0.82f + 0.18f * std::max(on, m.hover));
    if (tall) {
        Text(g, c.label, g_fonts.label.get(), RectF(x, cy - 20, w, 20), ink, StringAlignmentNear, false,
             StringAlignmentCenter);
        Text(g, c.detail, g_fonts.note.get(), RectF(x, cy, w, 18), kInkFaint, StringAlignmentNear, false,
             StringAlignmentCenter);
    } else {
        const bool second = !none && g_app.browsers[c.id - kPick].argon;
        Text(g, second ? c.detail : c.label, g_fonts.label.get(), RectF(x, r.Y, w, r.Height), ink,
             StringAlignmentNear, false, StringAlignmentCenter);
    }
    FocusRing(g, Grow(r, -2), 9, m.focus);
}

// The check draws itself from left to right, `amount` 0..1 of the way.
void CheckMark(Graphics& g, REAL cx, REAL cy, REAL size, float amount, const Color& color, REAL width) {
    if (amount <= 0.01f) {
        return;
    }
    Pen pen(color, width);
    pen.SetStartCap(LineCapRound);
    pen.SetEndCap(LineCapRound);
    pen.SetLineJoin(LineJoinRound);
    const PointF a(cx - size * 0.40f, cy + size * 0.03f);
    const PointF b(cx - size * 0.12f, cy + size * 0.30f);
    const PointF c(cx + size * 0.40f, cy - size * 0.30f);
    const float first = std::min(amount / 0.35f, 1.0f);
    const float second = std::clamp((amount - 0.35f) / 0.65f, 0.0f, 1.0f);
    const PointF points[3] = {a, PointF(a.X + (b.X - a.X) * first, a.Y + (b.Y - a.Y) * first),
                              PointF(b.X + (c.X - b.X) * second, b.Y + (c.Y - b.Y) * second)};
    g.DrawLines(&pen, points, second > 0 ? 3 : 2);
}

std::wstring Grouped(int number) {
    std::wstring text = std::to_wstring(number);
    for (int at = static_cast<int>(text.size()) - 3; at > 0; at -= 3) {
        text.insert(static_cast<size_t>(at), L",");
    }
    return text;
}

// One kind of data: whether to bring it, and how much there is.
void CheckRow(Graphics& g, const Control& c, const Browser& b, int type) {
    const Motion& m = MotionOf(c.id);
    const float dim = 0.42f + 0.58f * m.live;
    const RectF& r = c.box;
    if (m.hover > 0.01f) {
        GraphicsPath path;
        RoundRect(path, r, 8);
        SolidBrush fill(Color(static_cast<BYTE>(12 * m.hover), 255, 255, 255));
        g.FillPath(&fill, &path);
    }
    const float on = std::clamp(m.on, 0.0f, 1.0f);
    const REAL cy = r.Y + r.Height / 2;
    const RectF box = ScaleAround(RectF(r.X + 8, cy - 9, 18, 18), 1.0f - 0.12f * m.press);
    GraphicsPath outline;
    RoundRect(outline, Grow(box, -0.65f), 5);
    Pen edge(Color(static_cast<BYTE>((84 + 60 * m.hover) * (1 - on) * dim), 255, 255, 255), 1.3f);
    g.DrawPath(&edge, &outline);
    if (on > 0.01f) {
        const RectF full = ScaleAround(box, 0.6f + 0.4f * std::min(m.on, 1.1f));
        GraphicsPath path;
        RoundRect(path, full, 5);
        SolidBrush fill(Color(static_cast<BYTE>(240 * on * dim), 227, 237, 255));
        g.FillPath(&fill, &path);
        CheckMark(g, box.X + 9, cy, 12, on, Color(static_cast<BYTE>(255 * on), 14, 16, 20), 1.8f);
    }
    FocusRing(g, box, 5, m.focus);
    Text(g, c.label, g_fonts.label.get(), RectF(r.X + 38, r.Y, 190, r.Height), Fade(kInk, dim), StringAlignmentNear,
         false, StringAlignmentCenter);
    const int total = b.counts->total[type];
    const int usable = b.counts->usable[type];
    const std::wstring shown = Grouped(static_cast<int>(std::lround(g_app.counted[type])));
    std::wstring text;
    if (total == 0) {
        text = L"None";
    } else if ((type == kCards && b.cardsLocked) || (total > 0 && usable == 0)) {
        text = L"Locked by " + b.name;
    } else if (total > 0) {
        text = usable < total ? shown + L" of " + Grouped(total) : shown;
    }
    Text(g, text, g_fonts.label.get(), RectF(r.X + 180, r.Y, r.Width - 188, r.Height),
         Fade(kInkDim, 0.55f + 0.45f * m.live), StringAlignmentFar, false, StringAlignmentCenter);
}

// From the browser to Argon: an orbit between their icons. Light runs along it
// when a browser, or one more kind of data, is chosen.
void Transfer(Graphics& g, const Browser& b) {
    const REAL y = kPanel.Y + 34;
    const REAL left = kPanel.X + 20 + 18;
    const REAL right = kPanel.X + kPanel.Width - 20 - 18;
    const REAL from = left + 32;
    const REAL to = right - 32;
    auto point = [&](float t) { return PointF(from + (to - from) * t, y - 10 * std::sin(t * 3.14159265f)); };
    const float since = static_cast<float>(Now() - g_app.pickedAt);
    const float drawn = EaseOut(since / 0.6f);
    if (drawn > 0.02f) {
        std::vector<PointF> path;
        for (int i = 0; i <= 40; ++i) {
            path.push_back(point(drawn * i / 40.0f));
        }
        Pen pen(Color(44, 255, 255, 255), 1.0f);
        g.DrawLines(&pen, path.data(), static_cast<INT>(path.size()));
    }
    float arrived = 0;
    for (const double start : g_app.sparks) {
        const float t = static_cast<float>((Now() - start) / kSpark);
        if (t > 0 && t < 1) {
            // A tapering streak, brightest at its head.
            constexpr int kParts = 18;
            auto at = [t](int i) {
                const float u = std::max(0.0f, t - i * 0.011f);
                return u * u * (3 - 2 * u);
            };
            const float fade = std::min(1.0f, std::min(t, 1 - t) * 8);
            for (int i = kParts; i > 0; --i) {
                const float near_ = 1 - static_cast<float>(i) / kParts;
                Pen pen(Color(static_cast<BYTE>(200 * fade * near_ * near_), 236, 242, 255), 0.6f + 2.6f * near_);
                g.DrawLine(&pen, point(at(i)), point(at(i - 1)));
            }
            const PointF head = point(at(0));
            Glow(g, RectF(head.X - 11, head.Y - 11, 22, 22), static_cast<BYTE>(100 * fade));
            SolidBrush dot(Color(static_cast<BYTE>(245 * fade), 244, 248, 255));
            g.FillEllipse(&dot, head.X - 2.1f, head.Y - 2.1f, 4.2f, 4.2f);
        }
        const float after = (t - 0.94f) / 0.35f;
        if (after > 0 && after < 1) {
            arrived = std::max(arrived, std::sin(after * 3.14159265f));
        }
    }
    const float pop = since < 0.45f ? 0.72f + 0.28f * EaseOutBack(since / 0.45f) : 1.0f;
    BrowserIcon(g, b, left, y, 36, pop);
    if (g_app.logo) {
        const REAL size = 36 * (1 + 0.10f * arrived);  // Argon takes it in
        g.DrawImage(Sprite(g_app.logo.get(), 36), RectF(right - size / 2, y - size / 2, size, size));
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
    const GraphicsState state = g.Save();
    g.SetClip(&fill, CombineModeIntersect);
    LinearGradientBrush sheen(RectF(sheenX, r.Y, 80, r.Height), Color(0, 255, 255, 255), Color(0, 255, 255, 255),
                              LinearGradientModeHorizontal);
    Color colors[3] = {Color(0, 255, 255, 255), Color(200, 255, 255, 255), Color(0, 255, 255, 255)};
    REAL positions[3] = {0.0f, 0.5f, 1.0f};
    sheen.SetInterpolationColors(colors, positions, 3);
    g.FillRectangle(&sheen, RectF(sheenX, r.Y, 80, r.Height));
    g.Restore(state);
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
    for (int i = 0; i < 4; ++i) {
        const float show = MotionOf(kDot + i).show;
        if (show <= 0.01f) {
            continue;
        }
        const float current = std::clamp(MotionOf(kDot + i).on, 0.0f, 1.0f);
        const REAL w = 6.0f + 14.0f * current;
        GraphicsPath path;
        RoundRect(path, RectF(x, y, w, 6), 3);
        SolidBrush brush(Color(static_cast<BYTE>((70 + 160 * current) * show), 255, 255, 255));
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
    CheckMark(g, bx, by, r, stroke, Color(255, 14, 16, 20), 2.2f * pop);
}

// -- Pages -------------------------------------------------------------------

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

int BrowserCount() {
    return static_cast<int>(std::min<size_t>(g_app.browsers.size(), kMaxBrowsers));
}

// Whether there is anything of this kind to bring. Unknown counts as yes.
bool CanBring(const Browser& b, int type) {
    return !(type == kCards && b.cardsLocked) && b.counts->usable[type] != 0;
}

// The chosen browser has to be closed for Setup to copy its files.
bool MustClose() {
    const Browser* b = Chosen();
    return b && b->gecko && g_app.sourceOpen;
}

std::wstring ImportNote() {
    const Browser* b = Chosen();
    if (!b) {
        return std::wstring();
    }
    if (MustClose()) {
        return b->name + L" is open. Close it to continue.";
    }
    if (b->gecko) {
        return g_app.argonProfile
                   ? L"This replaces what Argon has now. The old files stay in Argon's folder as a backup."
                   : L"Setup copies this while it installs.";
    }
    return L"Argon brings this in when it first opens." +
           (b->installed ? L" Close " + b->name + L" before that." : std::wstring());
}

RectF SourceBox(int index) {
    const REAL height = std::min(48.0f, 224.0f / (BrowserCount() + 1));
    return RectF(40, kPanel.Y + height * index, 256, height);
}

Control CheckControl(const Browser& b, int type) {
    const wchar_t* const labels[kTypeCount] = {L"Bookmarks",     L"History", L"Passwords", L"Autofill",
                                               L"Payment cards", L"Cookies and sign-ins"};
    const bool usable = CanBring(b, type);
    return {kType + type, Kind::Check, RectF(kPanel.X + 12, kPanel.Y + 72 + 32.0f * type, kPanel.Width - 24, 32),
            labels[type], L"", usable && g_app.options.types[type], usable};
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
        for (int i = 0; i < BrowserCount(); ++i) {
            const Browser& b = g_app.browsers[i];
            c.push_back({kPick + i, Kind::Source, SourceBox(i), b.name, LastUsed(b), g_app.chosen == i});
        }
        c.push_back({kPickNone, Kind::Source, SourceBox(BrowserCount()),
                     g_app.argonProfile ? L"Keep Argon as it is" : L"Start fresh", L"Don't bring anything",
                     g_app.chosen < 0});
        if (const Browser* b = Chosen()) {
            for (int t = 0; t < kTypeCount; ++t) {
                c.push_back(CheckControl(*b, t));
            }
        }
        c.push_back({kBack, Kind::Secondary, kSecondary, L"Back"});
        c.push_back({kInstall, Kind::Primary, kPrimary, g_app.existing ? L"Update" : L"Install", L"", false,
                     !MustClose()});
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

// The two buttons at the bottom stay where they are from page to page; only
// their words change. Their motion belongs to the place, not to the button.
int FooterSlot(const Control& c) {
    return c.box.Y != kPrimary.Y                ? kNone
           : c.kind == Kind::Primary            ? static_cast<int>(kSlotPrimary)
           : c.kind == Kind::Secondary          ? static_cast<int>(kSlotSecondary)
                                                : static_cast<int>(kNone);
}

int MotionId(const Control& c) {
    const int slot = FooterSlot(c);
    return slot ? slot : c.id;
}

// The window's background: a thin tint over the glass, a soft light from the
// upper left (as on the start page), and a little shade where the buttons sit.
std::unique_ptr<Surface> Background() {
    auto out = std::make_unique<Surface>(static_cast<int>(std::lround(kWidth * g_app.scale)),
                                         static_cast<int>(std::lround(kHeight * g_app.scale)));
    if (g_app.backdrop) {  // --render: the blurred desktop the acrylic would show
        Graphics g(out->bitmap.get());
        g.DrawImage(g_app.backdrop.get(), 0, 0, out->width, out->height);
    }
    const RectF light(-260, -300, 760, 620);
    Dither dither;
    for (int py = 0; py < out->height; ++py) {
        const float y = (py + 0.5f) / g_app.scale;
        const float down = y / kHeight;
        const float shade = std::clamp((y - 380.0f) / 100.0f, 0.0f, 1.0f) * 40.0f / 255.0f;
        for (int px = 0; px < out->width; ++px) {
            uint32_t& pixel = out->pixels[static_cast<size_t>(py) * out->width + px];
            float c[4] = {0, 0, 0, 0};  // a, r, g, b
            auto over = [&c](float alpha, float r, float g, float b) {
                const float keep = 1.0f - alpha;
                c[0] = alpha * 255 + c[0] * keep;
                c[1] = alpha * r + c[1] * keep;
                c[2] = alpha * g + c[2] * keep;
                c[3] = alpha * b + c[3] * keep;
            };
            if (g_app.backdrop) {
                over(1.0f, static_cast<float>(pixel >> 16 & 255), static_cast<float>(pixel >> 8 & 255),
                     static_cast<float>(pixel & 255));
                over(92 / 255.0f, 16, 18, 24);
            } else if (g_app.glass) {
                over(44 / 255.0f, 10, 12, 16);
            } else {
                over(1.0f, 30 - 15 * down, 33 - 16 * down, 40 - 19 * down);
            }
            over(24 / 255.0f * GlowAt((px + 0.5f) / g_app.scale, y, light), 220, 232, 255);
            over(shade, 0, 0, 0);
            pixel = dither.Pack(c[0], c[1], c[2], c[3]);
        }
    }
    return out;
}

// The title in the top left corner, and the window's buttons.
void Chrome(Graphics& g) {
    g.DrawImage(LogoSprite(16), RectF(16 - 7.2f, 12 - 7.2f, 30.4f, 30.4f));
    Text(g, g_app.uninstall ? L"Uninstall Argon" : L"Argon Setup", g_fonts.note.get(), RectF(40, 10, 300, 20),
         kInkFaint, StringAlignmentNear, false, StringAlignmentCenter);
    for (const Control& c : WindowControls()) {
        WindowButton(g, c);
    }
}

// The buttons at the bottom and the step dots: they stay while pages change.
void Footer(Graphics& g) {
    Button(g, kSecondary, false, g_app.slotLabels[1], kSlotSecondary);
    Button(g, kPrimary, true, g_app.slotLabels[0], kSlotPrimary);
    StepDots(g);
}

// A piece of a page. Each one comes in on its own, a moment after the one before.
struct Piece {
    RectF area;  // everything it draws is inside
    std::function<void(Graphics&)> draw;
    float alpha = 1.0f;
    float lift = 0.0f;
};

std::vector<Piece> Pieces(Page page) {
    std::vector<Piece> out;
    auto add = [&out](const RectF& area, std::function<void(Graphics&)> draw, float alpha = 1.0f, float lift = 0.0f) {
        out.push_back({area, std::move(draw), alpha, lift});
    };
    auto heading = [&add](const std::wstring& text, REAL y, StringAlignment align = StringAlignmentNear) {
        const RectF box = align == StringAlignmentCenter ? RectF(0, y, kWidth, 40) : RectF(48, y, 624, 40);
        add(box, [=](Graphics& g) { Heading(g, text, g_fonts.heading.get(), box, align); });
    };
    const bool updating = g_app.existing;
    const double since = Now() - g_app.pageStart;
    const RectF middle(304, 60, 112, 112);  // the logo on the centred pages
    const RectF around(204, -40, 312, 236);

    switch (page) {
    case Page::Welcome: {
        add(RectF(48, 90, 400, 56), [=](Graphics& g) {
            Heading(g, updating ? L"Update Argon" : L"Welcome to Argon", g_fonts.title.get(), RectF(48, 96, 400, 50));
        });
        add(RectF(48, 150, 390, 68), [=](Graphics& g) {
            Text(g,
                 updating ? L"Argon is already on this PC. Setup will update it; your bookmarks, passwords and "
                            L"settings stay as they are."
                          : L"A fast, private browser built on Firefox, made of frosted glass.",
                 g_fonts.body.get(), RectF(48, 152, 350, 64), kInkDim);
        });
        REAL y = 234;
        for (const wchar_t* line : {L"uBlock Origin built in", L"Lighter than Firefox in the background",
                                    L"Glass everywhere, instant new tabs"}) {
            add(RectF(48, y - 2, 390, 26), [=](Graphics& g) {
                SolidBrush dot(kIce);
                g.FillEllipse(&dot, 50.0f, y + 8, 6.0f, 6.0f);
                Text(g, line, g_fonts.label.get(), RectF(68, y, 360, 22), kInk, StringAlignmentNear, false);
            });
            y += 32;
        }
        // The logo floats, and now and then a comet of light runs its orbit.
        out.insert(out.begin() + 1, {RectF(350, 0, 370, 400), [=](Graphics& g) {
            const REAL bob = static_cast<REAL>(std::sin(Now() * 1.3) * 4.0);
            const double cycle = std::fmod(Now(), 5.0);
            const float trail = cycle < 2.2 ? static_cast<float>(std::sin(cycle / 2.2 * 3.14159265358979)) : 0.0f;
            Logo(g, RectF(452, 100 + bob, 200, 200), 2.2, trail);
        }});
        break;
    }
    case Page::Options:
        heading(L"Install options", 52);
        add(RectF(44, 104, 632, 74), [=](Graphics& g) {
            Text(g, updating ? L"Location (Argon updates where it is installed)" : L"Location", g_fonts.note.get(),
                 RectF(48, 106, 500, 20), kInkDim);
            for (const Control& c : Controls(Page::Options)) {
                if (c.kind == Kind::PathBox) {
                    PathBox(g, c);
                } else if (c.id == kChange) {
                    Button(g, c.box, false, c.label, kChange);
                }
            }
        });
        break;
    case Page::Import: {
        heading(L"Import from another browser", 48);
        add(RectF(48, 88, 624, 28), [](Graphics& g) {
            Text(g, L"Argon makes a copy, so your old browser stays as it is", g_fonts.body.get(),
                 RectF(48, 90, 620, 24), kInkDim);
        });
        const std::vector<Control> controls = Controls(page);
        // The selection slides from row to row, behind them.
        add(RectF(36, kPanel.Y - 6, 264, 240), [](Graphics& g) {
            const RectF first = SourceBox(0);
            const RectF r(first.X, first.Y + first.Height * g_app.pick, first.Width, first.Height);
            GraphicsPath path;
            RoundRect(path, Grow(r, -1), 11);
            SolidBrush fill(Color(26, 255, 255, 255));
            g.FillPath(&fill, &path);
            GraphicsPath rim;
            RoundRect(rim, Grow(r, -1.5f), 10.5f);
            Pen pen(Color(30, 255, 255, 255), 1.0f);
            g.DrawPath(&pen, &rim);
        });
        for (const Control& c : controls) {
            if (c.kind == Kind::Source) {
                add(c.box, [c](Graphics& g) { SourceRow(g, c); });
            }
        }
        add(Grow(kPanel, 1), [](Graphics& g) {
            GraphicsPath path;
            RoundRect(path, kPanel, 16);
            SolidBrush fill(Color(13, 255, 255, 255));
            g.FillPath(&fill, &path);
            GraphicsPath rim;
            RoundRect(rim, Grow(kPanel, -0.5f), 15.5f);
            Pen pen(Color(24, 255, 255, 255), 1.0f);
            g.DrawPath(&pen, &rim);
        });
        // What it holds: the browser chosen last, or, for a fresh start, Argon alone.
        const float fresh = std::clamp(g_app.fresh, 0.0f, 1.0f);
        if (g_app.shown >= 0 && fresh < 0.995f) {
            const Browser* b = &g_app.browsers[g_app.shown];
            add(RectF(kPanel.X, kPanel.Y, kPanel.Width, 71), [b](Graphics& g) {
                Transfer(g, *b);
                SolidBrush line(Color(20, 255, 255, 255));
                g.FillRectangle(&line, RectF(kPanel.X + 20, kPanel.Y + 66, kPanel.Width - 40, 1));
            }, 1 - fresh);
            for (int t = 0; t < kTypeCount; ++t) {
                const Control c = CheckControl(*b, t);
                add(c.box, [c, b, t](Graphics& g) { CheckRow(g, c, *b, t); }, 1 - fresh, -6 * fresh);
            }
        }
        if (fresh > 0.005f) {
            add(kPanel, [](Graphics& g) {
                const REAL cx = kPanel.X + kPanel.Width / 2;
                Logo(g, RectF(cx - 36, kPanel.Y + 66, 72, 72), 0);
                Text(g, g_app.argonProfile ? L"Argon keeps the data it has" : L"Argon opens empty",
                     g_fonts.label.get(), RectF(kPanel.X, kPanel.Y + 160, kPanel.Width, 22), kInk,
                     StringAlignmentCenter, false);
                Text(g, L"You can import later in Argon's settings", g_fonts.note.get(),
                     RectF(kPanel.X, kPanel.Y + 184, kPanel.Width, 20), kInkDim, StringAlignmentCenter, false);
            }, fresh, 6 * (1 - fresh));
        }
        add(RectF(40, 350, 264, 62), [](Graphics& g) {
            const std::wstring note = ImportNote();
            const float wait = MotionOf(kWait).on;
            if (g_app.chosen >= 0) {
                // Amber while the browser has to be closed.
                SolidBrush dot(Color(static_cast<BYTE>(255 * wait), 232, 178, 92));
                const REAL size = 7.0f * wait;
                g.FillEllipse(&dot, 52 - size / 2, 366 - size / 2, size, size);
            }
            SwapText(g, kNoteText, note, g_fonts.note.get(), RectF(48 + 14 * wait, 357, 248 - 14 * wait, 54),
                     Fade(kInkDim, 0.8f + 0.2f * wait));
        });
        break;
    }
    case Page::Installing:
    case Page::Removing: {
        const bool removing = page == Page::Removing;
        add(around, [=](Graphics& g) { Logo(g, middle, 1.4); });
        heading(removing ? L"Removing Argon" : (updating ? L"Updating Argon" : L"Installing Argon"), 200,
                StringAlignmentCenter);
        add(RectF(0, 238, kWidth, 34), [](Graphics& g) {
            SwapText(g, kStatusText, g_app.progress.Status(), g_fonts.label.get(), RectF(0, 244, kWidth, 24), kInkDim,
                     StringAlignmentCenter);
        });
        add(RectF(130, 276, 460, 56), [](Graphics& g) {
            ProgressBar(g, RectF(150, 292, 420, 6), g_app.shownProgress);
            Text(g, std::to_wstring(static_cast<int>(g_app.shownProgress * 100 + 0.5)) + L"%", g_fonts.note.get(),
                 RectF(150, 308, 420, 20), kInkFaint, StringAlignmentCenter);
        });
        break;
    }
    case Page::Done: {
        add(around, [=](Graphics& g) {
            Rings(g, middle, since);
            Logo(g, middle, 0);
            Check(g, middle, since);
        });
        heading(updating ? L"Argon is up to date" : L"Argon is ready", 200, StringAlignmentCenter);
        std::wstring line = g_app.options.startMenu ? L"You'll find it in the Start menu."
                                                    : L"It's installed in " + ShortDir(g_app.options.dir) + L".";
        if (!g_app.options.importNote.empty()) {
            line = g_app.options.importNote;
        }
        add(RectF(60, 242, kWidth - 120, 48), [=](Graphics& g) {
            Text(g, line, g_fonts.label.get(), RectF(60, 244, kWidth - 120, 44), kInkDim, StringAlignmentCenter);
        });
        break;
    }
    case Page::Error:
        add(RectF(40, 52, 64, 64), [=](Graphics& g) {
            // A ring closes, then the mark in it.
            const float ring = EaseOut(static_cast<float>((since - 0.15) / 0.55));
            const float mark = EaseOut(static_cast<float>((since - 0.5) / 0.3));
            Pen pen(Color(255, 232, 178, 92), 2.0f);
            pen.SetStartCap(LineCapRound);
            pen.SetEndCap(LineCapRound);
            if (ring > 0.01f) {
                g.DrawArc(&pen, RectF(50, 62, 36, 36), -90, 360 * ring);
            }
            if (mark > 0.01f) {
                g.DrawLine(&pen, 68.0f, 72.0f, 68.0f, 72.0f + 9 * mark);
                SolidBrush dot(Color(static_cast<BYTE>(255 * mark), 232, 178, 92));
                g.FillEllipse(&dot, 66.6f, 86.0f, 2.8f, 2.8f);
            }
        });
        heading(g_app.uninstall ? L"Argon couldn't be removed" : L"Setup couldn't finish", 118);
        add(RectF(48, 164, 624, 200), [](Graphics& g) {
            Text(g, g_app.failure.message, g_fonts.body.get(), RectF(48, 166, 624, 196), kInkDim);
        });
        break;
    case Page::Confirm:
        add(RectF(0, 0, 200, 156), [](Graphics& g) { Logo(g, RectF(48, 56, 84, 84), 0); });
        heading(L"Uninstall Argon", 156);
        add(RectF(48, 198, 624, 74), [](Graphics& g) {
            Text(g,
                 L"This removes Argon from this PC: the browser, its shortcuts and its place in Default apps.\n" +
                     ShortDir(g_app.options.dir),
                 g_fonts.body.get(), RectF(48, 200, 624, 70), kInkDim, StringAlignmentNear, true, StringAlignmentNear,
                 StringTrimmingEllipsisPath);
        });
        break;
    case Page::Removed:
        add(around, [=](Graphics& g) {
            Rings(g, middle, since);
            Logo(g, middle, 0);
        });
        heading(L"Argon has been removed", 200, StringAlignmentCenter);
        add(RectF(60, 242, kWidth - 120, 28), [](Graphics& g) {
            Text(g,
                 g_app.options.deleteData || !DirExists(Join(g_app.options.dir, L"data"))
                     ? L"Thanks for trying it."
                     : L"Your browsing data is kept in " + ShortDir(Join(g_app.options.dir, L"data")) + L".",
                 g_fonts.label.get(), RectF(60, 244, kWidth - 120, 24), kInkDim, StringAlignmentCenter, false);
        });
        break;
    }
    for (const Control& c : Controls(page)) {
        if (c.kind == Kind::Toggle) {
            add(Grow(c.box, 6), [c](Graphics& g) { Toggle(g, c); });
        }
    }
    if (page == Page::Options) {
        add(RectF(48, 376, 620, 24), [](Graphics& g) {
            Text(g,
                 L"Needs about " + std::to_wstring(std::max<uint64_t>(1, g_app.package.total / 1048576 + 10)) +
                     L" MB. Installs for you only, no administrator needed.",
                 g_fonts.note.get(), RectF(48, 378, 620, 20), kInkFaint);
        });
    }
    return out;
}

void Prepare(Graphics& g) {
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetPixelOffsetMode(PixelOffsetModeHalf);
    g.SetInterpolationMode(InterpolationModeBilinear);  // pictures are already scaled to size
    g.SetCompositingQuality(CompositingQualityHighSpeed);
    g.SetTextRenderingHint(TextRenderingHintAntiAlias);  // letters where they belong, not on whole pixels
    g.ScaleTransform(g_app.scale, g_app.scale);
}

int PixelWidth() {
    return static_cast<int>(std::lround(kWidth * g_app.scale));
}

int PixelHeight() {
    return static_cast<int>(std::lround(kHeight * g_app.scale));
}

// Lays the part of `layer` inside `area` over the frame, faded by `alpha` and moved by (dx, dy).
void Blend(uint32_t* frame, int stride, const Surface& layer, const RECT& area, float alpha, REAL dx, REAL dy) {
    const uint32_t amount = static_cast<uint32_t>(std::lround(std::clamp(alpha, 0.0f, 1.0f) * 256));
    if (amount == 0) {
        return;
    }
    const int mx = static_cast<int>(std::lround(dx * g_app.scale));
    const int my = static_cast<int>(std::lround(dy * g_app.scale));
    const int left = std::max(0, static_cast<int>(area.left) + mx);
    const int right = std::min(layer.width, static_cast<int>(area.right) + mx);
    const int bottom = std::min(layer.height, static_cast<int>(area.bottom) + my);
    for (int y = std::max(0, static_cast<int>(area.top) + my); y < bottom; ++y) {
        uint32_t* to = frame + static_cast<size_t>(y) * stride;
        const uint32_t* from = layer.pixels.data() + static_cast<size_t>(y - my) * layer.width - mx;
        for (int x = left; x < right; ++x) {
            uint32_t top = from[x];
            if (top == 0) {
                continue;
            }
            // Two channels at a time: alpha and green, then red and blue.
            top = ((top >> 8 & 0xFF00FF) * amount & 0xFF00FF00) | ((top & 0xFF00FF) * amount >> 8 & 0xFF00FF);
            const uint32_t keep = 256 - (top >> 24);
            const uint32_t under = to[x];
            to[x] = top + (((under >> 8 & 0xFF00FF) * keep & 0xFF00FF00) | ((under & 0xFF00FF) * keep >> 8 & 0xFF00FF));
        }
    }
}

// Draws the page's pieces into `frame`, each as far in as it is by now.
void DrawPieces(uint32_t* frame, int stride, Graphics& g, Page page) {
    const std::vector<Piece> pieces = Pieces(page);
    const double since = Now() - g_app.pageStart;
    for (size_t i = 0; i < pieces.size(); ++i) {
        const Piece& p = pieces[i];
        const float in =
            g_app.still ? 1.0f : EaseOut(static_cast<float>((since - kEnterDelay - i * kEnterStep) / kEnter));
        const float alpha = in * p.alpha;
        if (alpha <= 0.004f) {
            continue;
        }
        if (alpha >= 0.996f) {
            p.draw(g);
            continue;
        }
        Surface& layer = *g_app.layer;
        const RECT area = {std::max(0L, static_cast<LONG>(std::floor((p.area.X - 1) * g_app.scale))),
                           std::max(0L, static_cast<LONG>(std::floor((p.area.Y - 1) * g_app.scale))),
                           std::min<LONG>(layer.width, static_cast<LONG>(std::ceil((p.area.GetRight() + 1) * g_app.scale))),
                           std::min<LONG>(layer.height, static_cast<LONG>(std::ceil((p.area.GetBottom() + 1) * g_app.scale)))};
        if (area.right <= area.left) {
            continue;
        }
        for (LONG y = area.top; y < area.bottom; ++y) {
            std::memset(layer.pixels.data() + static_cast<size_t>(y) * layer.width + area.left, 0,
                        static_cast<size_t>(area.right - area.left) * 4);
        }
        {
            Graphics on(layer.bitmap.get());
            Prepare(on);
            on.SetClip(p.area);
            p.draw(on);
        }
        g.Flush(FlushIntentionSync);
        Blend(frame, stride, layer, area, alpha, g_app.dirX * 26 * (1 - in), g_app.dirY * 16 * (1 - in) + p.lift);
    }
}

// Everything, at this moment, into `frame` (`stride` pixels a row): background,
// the page (its pieces coming in as the old page leaves), the buttons at the
// bottom, the window's title and buttons.
void Render(uint32_t* frame, int stride) {
    const int width = PixelWidth();
    const int height = PixelHeight();
    if (!g_app.background || g_app.background->width != width || g_app.background->height != height) {
        g_app.background = Background();  // first frame, or the window moved to a screen with another scale
        g_app.layer = std::make_unique<Surface>(width, height);
        g_app.fromShot.reset();
    }
    for (int y = 0; y < height; ++y) {
        std::memcpy(frame + static_cast<size_t>(y) * stride,
                    g_app.background->pixels.data() + static_cast<size_t>(y) * width, static_cast<size_t>(width) * 4);
    }
    if (g_app.fromShot) {
        const float out = EaseOut(static_cast<float>((Now() - g_app.pageStart) / kLeave));
        Blend(frame, stride, *g_app.fromShot, {0, 0, width, height}, 1.0f - out, -g_app.dirX * 26 * out,
              -g_app.dirY * 12 * out);
    }
    Bitmap canvas(width, height, stride * 4, PixelFormat32bppPARGB, reinterpret_cast<BYTE*>(frame));
    Graphics g(&canvas);
    Prepare(g);
    DrawPieces(frame, stride, g, g_app.page);
    Footer(g);
    Chrome(g);
}

// -- Motion ------------------------------------------------------------------

// Moves every animated value toward where it should be. Returns true while
// something is still moving.
bool Tick(double dt, bool snap = false) {
    bool moving = false;
    snap = snap || g_app.still;
    const float ease = snap ? 1.0f : static_cast<float>(1.0 - std::exp(-dt * 16.0));
    const float step = static_cast<float>(std::min(dt, 0.05));
    auto approach = [&](float& value, float target, float close = 0.002f) {
        value += (target - value) * ease;
        if (std::fabs(target - value) > close) {
            moving = true;
        } else {
            value = target;
        }
    };
    // A spring, so what slides settles with a little give.
    auto spring = [&](float& value, float& velocity, float target, float stiffness, float damping) {
        if (snap) {
            value = target;
            velocity = 0;
            return;
        }
        velocity += (stiffness * (target - value) - damping * velocity) * step;
        value += velocity * step;
        if (std::fabs(target - value) < 0.002f && std::fabs(velocity) < 0.01f) {
            value = target;
            velocity = 0;
        } else {
            moving = true;
        }
    };
    std::vector<Control> all = Controls(g_app.page);
    bool slots[2] = {false, false};
    for (const Control& c : all) {
        if (const int slot = FooterSlot(c)) {
            slots[slot - kSlotPrimary] = true;
            g_app.slotLabels[slot - kSlotPrimary] = c.label;
        }
    }
    for (int i = 0; i < 2; ++i) {
        approach(MotionOf(kSlotPrimary + i).show, slots[i] ? 1.0f : 0.0f);
    }
    for (const Control& c : WindowControls()) {
        all.push_back(c);
    }
    for (const Control& c : all) {
        Motion& m = MotionOf(MotionId(c));
        const float hover = (g_app.hover == c.id && c.enabled) ? 1.0f : 0.0f;
        const float press = (g_app.pressed == c.id && g_app.hover == c.id) ? 1.0f : 0.0f;
        const float focus = g_app.focus == c.id ? 1.0f : 0.0f;
        const float live = c.enabled ? 1.0f : 0.0f;
        const float on = c.on ? 1.0f : 0.0f;
        if (!m.seen || snap) {
            m.seen = true;
            m.hover = hover;
            m.press = press;
            m.focus = focus;
            m.live = live;
            m.on = on;
            m.velocity = 0;
            if (!FooterSlot(c)) {
                m.show = 1.0f;
            }
            continue;
        }
        approach(m.hover, hover);
        approach(m.press, press);
        approach(m.focus, focus);
        approach(m.live, live);
        spring(m.on, m.velocity, on, 380.0f, 24.0f);
    }
    const int current = StepOf(g_app.page);
    for (int i = 0; i < 4; ++i) {
        approach(MotionOf(kDot + i).on, i == current ? 1.0f : 0.0f);
        approach(MotionOf(kDot + i).show, current >= 0 && i < StepCount() ? 1.0f : 0.0f);
    }
    // The import page: the selection, what the panel shows, and its numbers.
    const Browser* chosen = Chosen();
    if (chosen) {
        g_app.shown = g_app.chosen;
    }
    spring(g_app.pick, g_app.pickVelocity, static_cast<float>(chosen ? g_app.chosen : BrowserCount()), 420.0f, 34.0f);
    approach(g_app.fresh, chosen ? 0.0f : 1.0f);
    approach(MotionOf(kWait).on, MustClose() ? 1.0f : 0.0f);
    for (int t = 0; t < kTypeCount && chosen; ++t) {
        const float target = static_cast<float>(std::max(0, chosen->counts->usable[t].load()));
        const float gap = target - g_app.counted[t];
        g_app.counted[t] += snap ? gap : gap * static_cast<float>(1.0 - std::exp(-dt * 9.0));
        if (std::fabs(target - g_app.counted[t]) > 0.4f) {
            moving = true;
        } else {
            g_app.counted[t] = target;
        }
    }
    const double target = g_app.progress.value;
    const double before = g_app.shownProgress;
    g_app.shownProgress = snap ? target : before + (target - before) * (1.0 - std::exp(-dt * 6.0));
    if (std::fabs(target - g_app.shownProgress) < 0.001) {
        g_app.shownProgress = target;
    } else if (g_app.shownProgress != before) {
        moving = true;
    }
    return moving;
}

// Pages with something always in motion, or something that is still arriving.
bool Alive() {
    const Page p = g_app.page;
    const double now = Now();
    const double since = now - g_app.pageStart;
    if (Working(p) || (!g_app.still && (since < 1.3 || p == Page::Welcome)) ||
        ((p == Page::Done || p == Page::Removed) && since < 2.0)) {
        return true;
    }
    for (const auto& [slot, swap] : g_app.swaps) {
        if (swap.since >= 0 && now - swap.since < kSwap + 0.05) {
            return true;
        }
    }
    return now - g_app.pickedAt < 0.7 || !g_app.sparks.empty();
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
    if (g_app.fromShot && now - g_app.pageStart > kLeave) {
        g_app.fromShot.reset();
    }
    g_app.sparks.erase(std::remove_if(g_app.sparks.begin(), g_app.sparks.end(),
                                      [now](double start) { return now - start > kSpark * 1.4; }),
                       g_app.sparks.end());
    // The welcome page's floating logo alone is slow enough for half the frames.
    static bool skip = false;
    skip = !skip && !moving && g_app.page == Page::Welcome && now - g_app.pageStart > 1.3;
    if (!skip) {
        InvalidateRect(g_app.hwnd, nullptr, FALSE);
    }
    if (!moving && !Alive()) {
        KillTimer(g_app.hwnd, 1);
        g_app.timer = false;
    }
}

// Moves to another page: the old one slides out and fades, the new one comes in.
void GoTo(Page page, float dirX, float dirY) {
    if (!g_app.rendering && g_app.hwnd && !g_app.still && g_app.layer) {
        g_app.fromShot.reset();
        if (g_app.page != page) {
            auto shot = std::make_unique<Surface>(PixelWidth(), PixelHeight());
            {
                Graphics g(shot->bitmap.get());
                Prepare(g);
                DrawPieces(shot->pixels.data(), shot->width, g, g_app.page);
            }
            g_app.fromShot = std::move(shot);
        }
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

// What Install gets to know about the browser to bring data from.
void PickImport(Options& o, const Browser* b) {
    o.importKey = b ? b->key : L"";
    o.importName = b ? b->name : L"";
    o.importData = b ? b->data : L"";
    o.importGecko = b && b->gecko;
    o.importFork = b && b->fork;
    o.types[kCards] = o.types[kCards] && !(b && b->cardsLocked);
}

// Whether the chosen browser is running, looked at now and then while the
// import page is up.
void WatchSource() {
    if (g_app.page != Page::Import) {
        KillTimer(g_app.hwnd, 2);
        return;
    }
    const Browser* b = Chosen();
    const bool open = b && b->gecko && ProfileInUse(b->data);
    if (open != g_app.sourceOpen) {
        g_app.sourceOpen = open;
        Animate();
    }
}

// Light sets off from the browser to Argon, `count` times.
void Sparks(int count, double delay) {
    for (int i = 0; i < count && !g_app.still; ++i) {
        g_app.sparks.push_back(Now() + delay + i * 0.16);
    }
}

void Choose(int index, double delay = 0) {
    g_app.chosen = index;
    if (index >= 0) {
        g_app.shown = index;
        g_app.pickedAt = Now() + delay;
        std::fill(std::begin(g_app.counted), std::end(g_app.counted), 0.0f);
        g_app.sparks.clear();
        Sparks(3, delay + 0.25);
    }
    WatchSource();
}

void EnterImport() {
    g_app.argonProfile = ProfileExists(g_app.options.dir);
    if (!g_app.touched) {
        // Copying from a Firefox-based browser replaces what Argon has: never the default.
        const bool replaces = g_app.argonProfile && !g_app.browsers.empty() && g_app.browsers[0].gecko;
        g_app.chosen = replaces ? -1 : 0;
        g_app.pick = static_cast<float>(replaces ? BrowserCount() : 0);
        g_app.fresh = replaces ? 1.0f : 0.0f;
    }
    GoTo(Page::Import, 1, 0);
    Choose(g_app.chosen, 0.35);
    SetTimer(g_app.hwnd, 2, 600, nullptr);
}

void StartWork(bool removing) {
    if (g_app.worker.joinable()) {
        g_app.worker.join();
    }
    g_app.options.importNote.clear();
    g_app.progress.Set(0.0, L"Getting ready");
    g_app.shownProgress = 0;
    g_app.swaps.erase(kStatusText);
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
        const int type = id - kType;
        o.types[type] = !o.types[type];
        if (const Browser* b = Chosen(); b && b->gecko && (type == kBookmarks || type == kHistory)) {
            o.types[kBookmarks] = o.types[kHistory] = o.types[type];  // Firefox keeps both in one file
        }
        if (o.types[type]) {
            Sparks(1, 0.05);
        }
    } else if (id == kPickNone || (id >= kPick && id < kPick + kMaxBrowsers)) {
        const int index = id == kPickNone ? -1 : id - kPick;
        g_app.touched = true;
        if (index != g_app.chosen) {
            Choose(index);
        }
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
            PickImport(o, g_app.page == Page::Import ? Chosen() : nullptr);
            for (int t = 0; t < kTypeCount && g_app.page == Page::Import && Chosen(); ++t) {
                o.types[t] = o.types[t] && CanBring(*Chosen(), t);
            }
            StartWork(false);
            break;
        case kUninstall:
            StartWork(true);
            break;
        case kRetry:
            StartWork(g_app.uninstall);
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
    if (!g_app.still && Now() - g_app.pageStart < 0.18) {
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
    Animate();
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
            if (width >= PixelWidth() && height >= PixelHeight()) {
                Render(reinterpret_cast<uint32_t*>(bits), rowPixels);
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
    if (g_app.offscreen) {
        SetWindowPos(hwnd, nullptr, GetSystemMetrics(SM_XVIRTUALSCREEN) - w - 200, 0, w, h,
                     SWP_NOZORDER | SWP_NOACTIVATE);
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
        if (wParam == 1) {
            OnTimer();
        } else {
            WatchSource();
        }
        return 0;
    case kCountedMessage:
        Animate();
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
        } else if ((wParam == VK_UP || wParam == VK_DOWN) && g_app.page == Page::Import) {
            const int rows = BrowserCount() + 1;
            const int row = g_app.chosen < 0 ? rows - 1 : g_app.chosen;
            const int next = std::clamp(row + (wParam == VK_DOWN ? 1 : -1), 0, rows - 1);
            Activate(next == rows - 1 ? static_cast<int>(kPickNone) : kPick + next);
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
        g_app.shownProgress = g_app.progress.value;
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

// The browsers and their icons; what is in them is counted in the background.
void LoadBrowsers() {
    g_app.browsers = DetectBrowsers();
    g_app.chosen = g_app.browsers.empty() ? -1 : 0;
    for (int i = 0; i < BrowserCount(); ++i) {
        Browser& b = g_app.browsers[i];
        b.icon = ShellIcon(b.exe);
        if (!b.icon && b.brand) {
            b.icon = LoadPicture(b.brand);
        }
    }
    g_app.counter = std::thread([] {
        for (int i = 0; i < BrowserCount() && !g_app.closing; ++i) {
            const Browser& b = g_app.browsers[i];
            b.gecko ? CountFirefox(b) : CountChromium(b);
            if (g_app.hwnd) {
                PostMessageW(g_app.hwnd, kCountedMessage, 0, 0);
            }
        }
    });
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
    const DWORD extended = g_app.offscreen ? WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW : 0;
    g_app.hwnd = CreateWindowExW(extended, wc.lpszClassName, g_app.uninstall ? L"Uninstall Argon" : L"Argon Setup",
                                 WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, CW_USEDEFAULT,
                                 CW_USEDEFAULT, 100, 100, nullptr, nullptr, instance, nullptr);
    if (!g_app.hwnd) {
        return 1;
    }
    BOOL effects = TRUE;
    SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &effects, 0);
    g_app.still = !effects;
    EnableGlass(g_app.hwnd);
    FitWindow(g_app.hwnd, nullptr);
    SetWindowPos(g_app.hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
    Tick(0, true);
    // The first page rises into place as the window opens, its buttons with it.
    if (!g_app.still) {
        MotionOf(kSlotPrimary).show = MotionOf(kSlotSecondary).show = 0;
    }
    g_app.pageStart = Now();
    g_app.dirX = 0;
    g_app.dirY = 1;
    ShowWindow(g_app.hwnd, g_app.offscreen ? SW_SHOWNOACTIVATE : SW_SHOWNORMAL);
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
    g_app.hwnd = nullptr;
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
int RenderPage(const std::wstring& name, const std::wstring& output, double at, int pick, float scale) {
    g_app.rendering = true;
    g_app.scale = scale;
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
    g_app.pickedAt = 1000.0;
    g_app.sparks = {1000.25, 1000.41, 1000.57};
    if (g_app.counter.joinable()) {
        g_app.counter.join();
    }
    if (pick >= 0) {
        g_app.chosen = pick < BrowserCount() ? pick : -1;
    }
    g_app.sourceOpen = Chosen() && Chosen()->gecko && ProfileInUse(Chosen()->data);
    g_app.backdrop = Backdrop();
    Tick(0, true);
    Surface canvas(PixelWidth(), PixelHeight());
    Render(canvas.pixels.data(), canvas.width);
    CLSID png;
    return PngEncoder(png) && canvas.bitmap->Save(output.c_str(), &png, nullptr) == Ok ? 0 : 1;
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
    g_app.offscreen = has(L"--offscreen");
    if (args.size() >= 3 && args[0] == L"--pack") {
        AttachConsole(ATTACH_PARENT_PROCESS);
        result = Pack(args[1], args[2], value(L"--version"), value(L"--engine"));
    } else if (args.size() >= 3 && args[0] == L"--render") {
        LoadFonts();
        g_app.logo = LoadPicture(kLogoResource);
        const std::wstring pick = value(L"--pick");
        const std::wstring scale = value(L"--scale");
        result = RenderPage(args[1], args[2], args.size() >= 4 ? _wtof(args[3].c_str()) : 3.0,
                            pick.empty() ? -1 : _wtoi(pick.c_str()),
                            scale.empty() ? 1.0f : static_cast<float>(_wtof(scale.c_str())));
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
                Options& o = g_app.options;
                o.importKey = Lower(a.substr(8));
                o.importName = a.substr(8);
                o.importGecko = o.importKey == L"firefox";
                for (const Browser& b : DetectBrowsers()) {
                    if (b.key == o.importKey || Lower(b.name) == o.importKey) {
                        PickImport(o, &b);
                        break;
                    }
                }
                if (const std::wstring given = value(L"--firefox-profile"); !given.empty()) {  // tests
                    o.importData = given;
                    o.importGecko = true;
                }
            }
        }
        if (silent) {
            g_app.options.desktop = !has(L"--no-desktop");
            Failure failure;
            result = Install(g_app.package, g_app.setupExe, g_app.options, g_app.progress, failure) ? 0 : 1;
        } else {
            LoadFonts();
            g_app.logo = LoadPicture(kLogoResource);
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
                g_app.logo = LoadPicture(kLogoResource);
                result = RunWizard();
            }
            DeleteSelfLater(result == 0 ? dir : std::wstring());
        }
    }

    g_app.closing = true;
    if (g_app.counter.joinable()) {
        g_app.counter.join();
    }
    g_app.logo.reset();
    g_app.sprites.clear();
    g_app.backdrop.reset();
    g_app.fromShot.reset();
    g_app.layer.reset();
    g_app.background.reset();
    g_app.logos.clear();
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
