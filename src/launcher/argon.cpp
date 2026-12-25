// Argon launcher: starts the bundled engine with Argon's portable profile.
// Native Win32, no runtime dependencies (static CRT). Built by build.ps1 with MSVC.
//
// Before it starts the engine, the launcher makes sure the engine's programs
// carry Argon's icon and name (what Task Manager, the taskbar and Explorer
// show). Firefox updates itself and puts Mozilla's files back; the next start
// brands them again. Mozilla's original of each program is kept next to it
// (*.exe.mozilla) and is put back if Windows ever refuses to start a branded one.
//
//   Argon.exe [arguments]      brand if needed, then start the engine
//   Argon.exe --brand-only     brand if needed and exit (used by build.ps1)

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>

#include <cstddef>
#include <cstring>
#include <string>
#include <vector>

namespace {

void ShowError(const std::wstring& message) {
    MessageBoxW(nullptr, message.c_str(), L"Argon", MB_OK | MB_ICONERROR);
}

// Directory that contains Argon.exe, without a trailing backslash.
std::wstring LauncherDirectory() {
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        const DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (length == 0) {
            return std::wstring();
        }
        if (length < path.size()) {
            path.resize(length);
            break;
        }
        path.resize(path.size() * 2);  // path longer than the buffer: grow and retry
    }
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring() : path.substr(0, slash);
}

// Quote one argument so CommandLineToArgvW reads it back unchanged.
std::wstring QuoteArgument(const std::wstring& arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
        return arg;
    }
    std::wstring quoted = L"\"";
    size_t backslashes = 0;
    for (const wchar_t c : arg) {
        if (c == L'\\') {
            ++backslashes;
            continue;
        }
        if (c == L'"') {
            quoted.append(backslashes * 2 + 1, L'\\');
        } else {
            quoted.append(backslashes, L'\\');
        }
        quoted.push_back(c);
        backslashes = 0;
    }
    quoted.append(backslashes * 2, L'\\');
    quoted.push_back(L'"');
    return quoted;
}

// Whether an argument is the given flag, in any form the engine accepts.
bool IsFlag(const wchar_t* argument, const wchar_t* name) {
    if (*argument != L'-' && *argument != L'/') {
        return false;
    }
    ++argument;
    if (argument[-1] == L'-' && *argument == L'-') {
        ++argument;
    }
    return _wcsicmp(argument, name) == 0;
}

bool FileExists(const std::wstring& path) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
}

// ---------------------------------------------------------------------------
// Branding the engine's programs
// ---------------------------------------------------------------------------

#pragma pack(push, 2)
struct GroupHeader {
    WORD reserved;
    WORD type;
    WORD count;
};
struct GroupEntry {  // GRPICONDIRENTRY: one image of an icon group in a module
    BYTE width;
    BYTE height;
    BYTE colors;
    BYTE reserved;
    WORD planes;
    WORD bitCount;
    DWORD bytes;
    WORD id;
};
#pragma pack(pop)

struct IconSet {
    std::vector<GroupEntry> entries;
    std::vector<std::vector<BYTE>> images;
};

constexpr WORD kMainIcon = 1;     // argon.rc: Argon
constexpr WORD kPrivateIcon = 2;  // argon.rc: Argon private windows
constexpr wchar_t kStampType[] = L"ARGONBRAND";
constexpr wchar_t kBackupSuffix[] = L".mozilla";

std::vector<BYTE> ResourceBytes(HMODULE module, LPCWSTR type, LPCWSTR name, WORD language) {
    HRSRC found = FindResourceExW(module, type, name, language);
    if (!found) {
        return {};
    }
    HGLOBAL loaded = LoadResource(module, found);
    const void* data = loaded ? LockResource(loaded) : nullptr;
    const DWORD size = SizeofResource(module, found);
    if (!data || size == 0) {
        return {};
    }
    const BYTE* bytes = static_cast<const BYTE*>(data);
    return std::vector<BYTE>(bytes, bytes + size);
}

BOOL CALLBACK FirstLanguage(HMODULE, LPCWSTR, LPCWSTR, WORD language, LONG_PTR param) {
    *reinterpret_cast<WORD*>(param) = language;
    return FALSE;  // the first one is enough
}

// Language of a resource, or 0xFFFF when there is none.
WORD LanguageOf(HMODULE module, LPCWSTR type, LPCWSTR name) {
    WORD language = 0xFFFF;
    EnumResourceLanguagesW(module, type, name, FirstLanguage, reinterpret_cast<LONG_PTR>(&language));
    return language;
}

bool LoadIconSet(HMODULE module, WORD group, IconSet& out) {
    const WORD language = LanguageOf(module, RT_GROUP_ICON, MAKEINTRESOURCEW(group));
    const std::vector<BYTE> dir = ResourceBytes(module, RT_GROUP_ICON, MAKEINTRESOURCEW(group), language);
    if (dir.size() < sizeof(GroupHeader)) {
        return false;
    }
    GroupHeader header;
    std::memcpy(&header, dir.data(), sizeof(header));
    if (dir.size() < sizeof(GroupHeader) + header.count * sizeof(GroupEntry)) {
        return false;
    }
    for (WORD i = 0; i < header.count; ++i) {
        GroupEntry entry;
        std::memcpy(&entry, dir.data() + sizeof(GroupHeader) + i * sizeof(GroupEntry), sizeof(entry));
        std::vector<BYTE> image = ResourceBytes(module, RT_ICON, MAKEINTRESOURCEW(entry.id),
                                                LanguageOf(module, RT_ICON, MAKEINTRESOURCEW(entry.id)));
        if (image.empty()) {
            return false;
        }
        out.entries.push_back(entry);
        out.images.push_back(std::move(image));
    }
    return !out.entries.empty();
}

// Icon image ids an icon group of `module` refers to.
std::vector<WORD> GroupImageIds(HMODULE module, WORD group, WORD language) {
    std::vector<WORD> ids;
    const std::vector<BYTE> dir = ResourceBytes(module, RT_GROUP_ICON, MAKEINTRESOURCEW(group), language);
    if (dir.size() < sizeof(GroupHeader)) {
        return ids;
    }
    GroupHeader header;
    std::memcpy(&header, dir.data(), sizeof(header));
    for (WORD i = 0; i < header.count && sizeof(GroupHeader) + (i + 1) * sizeof(GroupEntry) <= dir.size(); ++i) {
        GroupEntry entry;
        std::memcpy(&entry, dir.data() + sizeof(GroupHeader) + i * sizeof(GroupEntry), sizeof(entry));
        ids.push_back(entry.id);
    }
    return ids;
}

BOOL CALLBACK CollectGroup(HMODULE, LPCWSTR, LPWSTR name, LONG_PTR param) {
    if (IS_INTRESOURCE(name)) {
        reinterpret_cast<std::vector<WORD>*>(param)->push_back(static_cast<WORD>(reinterpret_cast<ULONG_PTR>(name)));
    }
    return TRUE;
}

// A version-info string value, in place: Key "Firefox" becomes "Argon".
// The new value is never longer, so no lengths around it change.
bool PatchVersionString(std::vector<BYTE>& info, const wchar_t* key, const wchar_t* from, const wchar_t* to) {
    const size_t keyBytes = (std::wcslen(key) + 1) * sizeof(wchar_t);
    const size_t fromChars = std::wcslen(from) + 1;
    const size_t toChars = std::wcslen(to) + 1;
    if (toChars > fromChars) {
        return false;
    }
    for (size_t at = 6; at + keyBytes <= info.size(); at += 2) {
        if (std::memcmp(info.data() + at, key, keyBytes) != 0) {
            continue;
        }
        const size_t header = at - 6;  // wLength, wValueLength, wType, then the key
        if (header % 4 != 0) {
            continue;
        }
        WORD valueLength;
        std::memcpy(&valueLength, info.data() + header + 2, sizeof(valueLength));
        const size_t value = (at + keyBytes + 3) & ~static_cast<size_t>(3);
        if (valueLength != fromChars || value + fromChars * sizeof(wchar_t) > info.size() ||
            std::memcmp(info.data() + value, from, fromChars * sizeof(wchar_t)) != 0) {
            continue;
        }
        std::memset(info.data() + value, 0, fromChars * sizeof(wchar_t));
        std::memcpy(info.data() + value, to, toChars * sizeof(wchar_t));
        const WORD newLength = static_cast<WORD>(toChars);
        std::memcpy(info.data() + header + 2, &newLength, sizeof(newLength));
        return true;
    }
    return false;
}

bool ReadAt(HANDLE file, LONGLONG offset, void* buffer, DWORD size) {
    LARGE_INTEGER position;
    position.QuadPart = offset;
    DWORD read = 0;
    return SetFilePointerEx(file, position, nullptr, FILE_BEGIN) && ReadFile(file, buffer, size, &read, nullptr) &&
           read == size;
}

bool WriteAt(HANDLE file, LONGLONG offset, const void* buffer, DWORD size) {
    LARGE_INTEGER position;
    position.QuadPart = offset;
    DWORD written = 0;
    return SetFilePointerEx(file, position, nullptr, FILE_BEGIN) &&
           WriteFile(file, buffer, size, &written, nullptr) && written == size;
}

// Removes the Authenticode signature (it no longer matches once the resources
// change, and resource updates must not leave it dangling at the end of the file).
bool StripSignature(const std::wstring& path) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    bool ok = false;
    IMAGE_DOS_HEADER dos;
    DWORD signature = 0;
    WORD magic = 0;
    if (ReadAt(file, 0, &dos, sizeof(dos)) && dos.e_magic == IMAGE_DOS_SIGNATURE &&
        ReadAt(file, dos.e_lfanew, &signature, sizeof(signature)) && signature == IMAGE_NT_SIGNATURE &&
        ReadAt(file, dos.e_lfanew + 4 + sizeof(IMAGE_FILE_HEADER), &magic, sizeof(magic))) {
        LONGLONG directories = dos.e_lfanew + 4 + sizeof(IMAGE_FILE_HEADER);
        if (magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
            directories += offsetof(IMAGE_OPTIONAL_HEADER64, DataDirectory);
        } else if (magic == IMAGE_NT_OPTIONAL_HDR32_MAGIC) {
            directories += offsetof(IMAGE_OPTIONAL_HEADER32, DataDirectory);
        } else {
            directories = -1;
        }
        IMAGE_DATA_DIRECTORY security;
        const LONGLONG securityAt = directories + IMAGE_DIRECTORY_ENTRY_SECURITY * sizeof(IMAGE_DATA_DIRECTORY);
        LARGE_INTEGER size;
        if (directories > 0 && ReadAt(file, securityAt, &security, sizeof(security)) && GetFileSizeEx(file, &size)) {
            if (security.VirtualAddress == 0 || security.Size == 0) {
                ok = true;  // not signed
            } else if (static_cast<LONGLONG>(security.VirtualAddress) + security.Size >= size.QuadPart) {
                // The certificate table is the end of the file: cut it off.
                LARGE_INTEGER end;
                end.QuadPart = security.VirtualAddress;
                const IMAGE_DATA_DIRECTORY none = {};
                ok = SetFilePointerEx(file, end, nullptr, FILE_BEGIN) && SetEndOfFile(file) &&
                     WriteAt(file, securityAt, &none, sizeof(none));
            }
        }
    }
    CloseHandle(file);
    return ok;
}

// FNV-1a over the icons, so a new Argon icon brands the engine again.
std::string BrandStamp(const IconSet& main, const IconSet& priv) {
    unsigned long long hash = 1469598103934665603ULL;
    auto add = [&hash](const BYTE* data, size_t size) {
        for (size_t i = 0; i < size; ++i) {
            hash = (hash ^ data[i]) * 1099511628211ULL;
        }
    };
    const char format[] = "argon-brand-1";
    add(reinterpret_cast<const BYTE*>(format), sizeof(format));
    for (const IconSet* set : {&main, &priv}) {
        for (const auto& image : set->images) {
            add(image.data(), image.size());
        }
    }
    char text[17];
    for (int i = 15; i >= 0; --i) {
        text[i] = "0123456789abcdef"[hash & 0xF];
        hash >>= 4;
    }
    text[16] = '\0';
    return std::string(text);
}

struct GroupPlan {
    WORD target;         // icon group in the engine program
    const IconSet* icon; // Argon's icon for it
    WORD firstId;        // icon image ids Argon's images get
};

enum class Brand { Done, AlreadyDone, Skipped, Failed };

// Gives `exe` Argon's icons, names it Argon in its version information, and
// stamps it. Always starts from Mozilla's original, which is kept as
// <exe>.mozilla.
Brand BrandProgram(const std::wstring& exe, const std::vector<GroupPlan>& plans, const std::string& stamp) {
    if (!FileExists(exe)) {
        return Brand::Skipped;
    }
    const std::wstring backup = exe + kBackupSuffix;
    const std::wstring work = exe + L".argon-new";

    HMODULE current = LoadLibraryExW(exe.c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
    if (!current) {
        return Brand::Failed;
    }
    const std::vector<BYTE> existing =
        ResourceBytes(current, kStampType, MAKEINTRESOURCEW(1), LanguageOf(current, kStampType, MAKEINTRESOURCEW(1)));
    FreeLibrary(current);
    const bool branded = !existing.empty();
    if (branded && std::string(existing.begin(), existing.end()) == stamp) {
        return Brand::AlreadyDone;
    }
    if (branded && !FileExists(backup)) {
        return Brand::Skipped;  // an older Argon brand without Mozilla's original: leave it
    }

    // Only while the engine is not running (a running program cannot be replaced).
    HANDLE probe = CreateFileW(exe.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (probe == INVALID_HANDLE_VALUE) {
        return Brand::Skipped;
    }
    CloseHandle(probe);

    // Mozilla's original: the program itself, or the copy kept from before.
    const std::wstring& original = branded ? backup : exe;
    if (!CopyFileW(original.c_str(), work.c_str(), FALSE)) {
        return Brand::Failed;
    }
    auto fail = [&work]() {
        DeleteFileW(work.c_str());
        return Brand::Failed;
    };
    if (!StripSignature(work)) {
        return fail();
    }

    // What the original holds: languages, icon groups and their images, version info.
    HMODULE source = LoadLibraryExW(original.c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
    if (!source) {
        return fail();
    }
    std::vector<WORD> groups;
    EnumResourceNamesW(source, RT_GROUP_ICON, CollectGroup, reinterpret_cast<LONG_PTR>(&groups));
    std::vector<WORD> keepIds;     // images still used by groups Argon leaves alone
    std::vector<WORD> replacedIds; // images only the replaced groups used
    for (const WORD group : groups) {
        bool replaced = false;
        for (const GroupPlan& plan : plans) {
            replaced = replaced || plan.target == group;
        }
        const WORD language = LanguageOf(source, RT_GROUP_ICON, MAKEINTRESOURCEW(group));
        for (const WORD id : GroupImageIds(source, group, language)) {
            (replaced ? replacedIds : keepIds).push_back(id);
        }
    }
    std::vector<WORD> planLanguages;
    for (const GroupPlan& plan : plans) {
        planLanguages.push_back(LanguageOf(source, RT_GROUP_ICON, MAKEINTRESOURCEW(plan.target)));
    }
    std::vector<WORD> imageLanguages;
    for (const WORD id : replacedIds) {
        imageLanguages.push_back(LanguageOf(source, RT_ICON, MAKEINTRESOURCEW(id)));
    }
    const WORD versionLanguage = LanguageOf(source, RT_VERSION, MAKEINTRESOURCEW(1));
    std::vector<BYTE> version = versionLanguage == 0xFFFF
        ? std::vector<BYTE>()
        : ResourceBytes(source, RT_VERSION, MAKEINTRESOURCEW(1), versionLanguage);
    FreeLibrary(source);

    HANDLE update = BeginUpdateResourceW(work.c_str(), FALSE);
    if (!update) {
        return fail();
    }
    bool ok = true;
    // Drop Mozilla's images that only the replaced groups used.
    for (size_t i = 0; i < replacedIds.size(); ++i) {
        bool shared = false;
        for (const WORD keep : keepIds) {
            shared = shared || keep == replacedIds[i];
        }
        if (!shared && imageLanguages[i] != 0xFFFF) {
            ok = ok && UpdateResourceW(update, RT_ICON, MAKEINTRESOURCEW(replacedIds[i]), imageLanguages[i], nullptr, 0);
        }
    }
    // Argon's images and the groups that point at them.
    for (size_t p = 0; p < plans.size() && ok; ++p) {
        const GroupPlan& plan = plans[p];
        const WORD language = planLanguages[p] == 0xFFFF ? MAKELANGID(LANG_NEUTRAL, SUBLANG_NEUTRAL) : planLanguages[p];
        bool written = false;
        for (size_t q = 0; q < p; ++q) {
            written = written || plans[q].firstId == plan.firstId;  // images shared with an earlier group
        }
        std::vector<BYTE> dir(sizeof(GroupHeader) + plan.icon->entries.size() * sizeof(GroupEntry));
        const GroupHeader header = {0, 1, static_cast<WORD>(plan.icon->entries.size())};
        std::memcpy(dir.data(), &header, sizeof(header));
        for (size_t i = 0; i < plan.icon->entries.size() && ok; ++i) {
            GroupEntry entry = plan.icon->entries[i];
            entry.id = static_cast<WORD>(plan.firstId + i);
            std::memcpy(dir.data() + sizeof(GroupHeader) + i * sizeof(GroupEntry), &entry, sizeof(entry));
            if (!written) {
                std::vector<BYTE> image = plan.icon->images[i];
                ok = UpdateResourceW(update, RT_ICON, MAKEINTRESOURCEW(entry.id), language, image.data(),
                                     static_cast<DWORD>(image.size()));
            }
        }
        ok = ok && UpdateResourceW(update, RT_GROUP_ICON, MAKEINTRESOURCEW(plan.target), language, dir.data(),
                                   static_cast<DWORD>(dir.size()));
    }
    // Task Manager and the taskbar show FileDescription; Explorer also shows ProductName.
    if (ok && !version.empty()) {
        PatchVersionString(version, L"FileDescription", L"Firefox", L"Argon");
        PatchVersionString(version, L"ProductName", L"Firefox", L"Argon");
        ok = UpdateResourceW(update, RT_VERSION, MAKEINTRESOURCEW(1), versionLanguage, version.data(),
                             static_cast<DWORD>(version.size()));
    }
    std::string stampCopy = stamp;
    ok = ok && UpdateResourceW(update, kStampType, MAKEINTRESOURCEW(1), 0, stampCopy.data(),
                               static_cast<DWORD>(stampCopy.size()));
    if (!EndUpdateResourceW(update, ok ? FALSE : TRUE) || !ok) {
        return fail();
    }

    // The new program must read back with the stamp, or it is not used.
    HMODULE check = LoadLibraryExW(work.c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
    const bool valid = check && ResourceBytes(check, kStampType, MAKEINTRESOURCEW(1),
                                              LanguageOf(check, kStampType, MAKEINTRESOURCEW(1))).size() == stamp.size();
    if (check) {
        FreeLibrary(check);
    }
    if (!valid) {
        return fail();
    }
    if (!branded && !CopyFileW(exe.c_str(), backup.c_str(), FALSE)) {
        return fail();
    }
    if (!MoveFileExW(work.c_str(), exe.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        return fail();
    }
    return Brand::Done;
}

// Brands firefox.exe and private_browsing.exe. Returns false only on a failure.
bool BrandEngine(const std::wstring& core) {
    HMODULE self = GetModuleHandleW(nullptr);
    IconSet main;
    IconSet priv;
    if (!LoadIconSet(self, kMainIcon, main) || !LoadIconSet(self, kPrivateIcon, priv)) {
        return false;
    }
    const std::string stamp = BrandStamp(main, priv);
    // firefox.exe: 1 = the program, 32512 = Windows' default application icon,
    // 5 = private windows. private_browsing.exe: 1 = its program icon.
    const Brand engine = BrandProgram(core + L"\\firefox.exe",
                                      {{1, &main, 40001}, {32512, &main, 40001}, {5, &priv, 40101}}, stamp);
    const Brand privateBrowsing = BrandProgram(core + L"\\private_browsing.exe", {{1, &priv, 40101}}, stamp);
    return engine != Brand::Failed && privateBrowsing != Brand::Failed;
}

// Puts Mozilla's originals back (used when Windows will not start a branded one).
bool RestoreEngine(const std::wstring& core) {
    bool restored = false;
    for (const wchar_t* name : {L"\\firefox.exe", L"\\private_browsing.exe"}) {
        const std::wstring exe = core + name;
        const std::wstring backup = exe + kBackupSuffix;
        if (FileExists(backup) && CopyFileW(backup.c_str(), exe.c_str(), FALSE)) {
            restored = true;
        }
    }
    return restored;
}

}  // namespace

int WINAPI wWinMain(_In_ HINSTANCE, _In_opt_ HINSTANCE, _In_ PWSTR, _In_ int) {
    const std::wstring root = LauncherDirectory();
    if (root.empty()) {
        ShowError(L"Argon could not find its own folder.");
        return 1;
    }
    const std::wstring core = root + L"\\core";
    const std::wstring engine = core + L"\\firefox.exe";
    const std::wstring profile = root + L"\\data\\profile";
    // Present when a branded engine would not start: Argon then leaves it as Mozilla shipped it.
    const std::wstring unbranded = core + L"\\argon-unbranded";

    if (!FileExists(engine)) {
        ShowError(L"Argon's engine is missing:\n" + engine + L"\n\nRun build.ps1 again to rebuild it.");
        return 1;
    }

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    const bool brandOnly = argv && argc == 2 && std::wcscmp(argv[1], L"--brand-only") == 0;

    const bool brandedOk = FileExists(unbranded) || BrandEngine(core);
    if (brandOnly) {
        if (argv) {
            LocalFree(argv);
        }
        return brandedOk ? 0 : 2;
    }

    const int created = SHCreateDirectoryExW(nullptr, profile.c_str(), nullptr);
    if (created != ERROR_SUCCESS && created != ERROR_ALREADY_EXISTS && created != ERROR_FILE_EXISTS) {
        ShowError(L"Argon could not create its profile folder:\n" + profile +
                  L"\n\nWindows error " + std::to_wstring(created) + L".");
        if (argv) {
            LocalFree(argv);
        }
        return 1;
    }

    // Windows opens links with "Argon.exe -osint -url <link>". The engine only
    // accepts -osint with nothing else on the command line, so with -profile it
    // would refuse to start. The same strict check is made here instead: it keeps
    // a badly escaped link from adding arguments of its own.
    int first = 1;
    for (int i = 1; argv && i < argc; ++i) {
        if (IsFlag(argv[i], L"osint")) {
            if (i != 1 || argc != 4 || !(IsFlag(argv[2], L"url") || IsFlag(argv[2], L"private-window"))) {
                LocalFree(argv);
                return 127;  // what the engine returns
            }
            first = 2;
            break;
        }
    }

    // engine -profile <profile> <the arguments Argon.exe was given>
    std::wstring commandLine = QuoteArgument(engine) + L" -profile " + QuoteArgument(profile);
    if (argv) {
        for (int i = first; i < argc; ++i) {
            commandLine += L' ';
            commandLine += QuoteArgument(argv[i]);
        }
        LocalFree(argv);
    }

    // Keep the window state a shortcut asked for (minimized, maximized).
    STARTUPINFOW parent = {};
    parent.cb = sizeof(parent);
    GetStartupInfoW(&parent);
    STARTUPINFOW startup = {};
    startup.cb = sizeof(startup);
    if (parent.dwFlags & STARTF_USESHOWWINDOW) {
        startup.dwFlags |= STARTF_USESHOWWINDOW;
        startup.wShowWindow = parent.wShowWindow;
    }

    PROCESS_INFORMATION process = {};
    std::wstring firstTry = commandLine;
    bool started = CreateProcessW(engine.c_str(), firstTry.data(), nullptr, nullptr, FALSE, 0, nullptr,
                                  core.c_str(), &startup, &process);
    DWORD error = started ? 0 : GetLastError();
    if (!started && RestoreEngine(core)) {
        // Windows refused the branded program (an app-control policy, say):
        // go back to Mozilla's signed one and stop branding it.
        HANDLE marker = CreateFileW(unbranded.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        if (marker != INVALID_HANDLE_VALUE) {
            CloseHandle(marker);
        }
        started = CreateProcessW(engine.c_str(), commandLine.data(), nullptr, nullptr, FALSE, 0, nullptr,
                                 core.c_str(), &startup, &process);
        error = started ? 0 : GetLastError();
    }
    if (!started) {
        ShowError(L"Argon could not start.\n\nWindows error " + std::to_wstring(error) + L".");
        return 1;
    }

    // Let the browser window come to the front even though this launcher exits first.
    AllowSetForegroundWindow(process.dwProcessId);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return 0;
}
