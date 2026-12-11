#include "platform/windows/dock/dock_sources.h"
#include "platform/windows/organizer/organizer_text.h"
#include "vendor/nlohmann/json.hpp"
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <dwmapi.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <thread>

namespace lume::platform::windows::dock_sources {
// Diagnostics for "why does this program not show up / not come back": the
// Dock writes what it saw and did to %TEMP%\\lume-dock.log (bounded, appended).
namespace {
void DockLog(const std::string& text) {
    wchar_t temp[MAX_PATH + 2]{};
    if (!GetTempPathW(MAX_PATH, temp)) return;
    const auto path = std::filesystem::path(temp) / L"lume-dock.log";
    std::error_code error;
    if (std::filesystem::exists(path, error) && std::filesystem::file_size(path, error) > 256 * 1024) std::filesystem::remove(path, error);
    std::ofstream out(path, std::ios::app | std::ios::binary);
    if (!out) return;
    SYSTEMTIME now{};
    GetLocalTime(&now);
    char stamp[40]{};
    snprintf(stamp, sizeof(stamp), "%02d:%02d:%02d ", now.wHour, now.wMinute, now.wSecond);
    out << stamp << text << "\r\n";
}
}  // namespace

namespace {
std::wstring KnownFolder(REFKNOWNFOLDERID id) {
    PWSTR raw = nullptr;
    std::wstring result;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_DEFAULT, nullptr, &raw)) && raw) result = raw;
    CoTaskMemFree(raw);
    return result;
}
bool EndsWithLnk(const std::wstring& path) {
    return path.size() > 4 && _wcsicmp(path.c_str() + path.size() - 4, L".lnk") == 0;
}
std::wstring ImagePath(DWORD pid) {
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return {};
    std::wstring path(32768, L'\0');
    DWORD size = static_cast<DWORD>(path.size());
    const bool ok = QueryFullProcessImageNameW(process, 0, path.data(), &size) != FALSE;
    CloseHandle(process);
    if (!ok) return {};
    path.resize(size);
    return path;
}
std::wstring Description(const std::wstring& path) {
    DWORD ignored = 0;
    const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &ignored);
    if (!size) return {};
    std::vector<unsigned char> data(size);
    if (!GetFileVersionInfoW(path.c_str(), 0, size, data.data())) return {};
    struct Translation { WORD language, codePage; }* translations = nullptr;
    UINT bytes = 0;
    if (!VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&translations), &bytes) ||
        bytes < sizeof(Translation)) return {};
    for (const auto* field : {L"FileDescription", L"ProductName"}) {
        wchar_t query[96]{};
        swprintf_s(query, L"\\StringFileInfo\\%04x%04x\\%s", translations[0].language, translations[0].codePage, field);
        wchar_t* value = nullptr;
        UINT length = 0;
        if (VerQueryValueW(data.data(), query, reinterpret_cast<void**>(&value), &length) && value && length > 1)
            return std::wstring(value, wcsnlen(value, length));
    }
    return {};
}
bool TaskbarWindow(HWND window) {
    if (!IsWindowVisible(window)) return false;
    const auto extended = GetWindowLongPtrW(window, GWL_EXSTYLE);
    if (GetWindow(window, GW_OWNER) && !(extended & WS_EX_APPWINDOW)) return false;
    if ((extended & WS_EX_TOOLWINDOW) && !(extended & WS_EX_APPWINDOW)) return false;
    if ((extended & WS_EX_NOACTIVATE) && !(extended & WS_EX_APPWINDOW)) return false;
    BOOL cloaked = FALSE;
    // A minimized window can be cloaked by the system (Windows Terminal, packaged
    // apps); dropping it would make the running icon vanish and strand the window.
    if (SUCCEEDED(DwmGetWindowAttribute(window, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked && !IsIconic(window)) return false;
    if (!GetWindowTextLengthW(window)) return false;
    wchar_t name[64]{};
    GetClassNameW(window, name, 64);
    for (const auto* shell : {L"Progman", L"WorkerW", L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd"})
        if (!wcscmp(name, shell)) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    return pid && pid != GetCurrentProcessId();
}
struct Window { HWND handle; std::string key; std::wstring image; };
std::vector<Window> Windows() {
    std::vector<Window> windows;
    std::map<DWORD, std::wstring> images;
    std::pair<std::vector<Window>*, std::map<DWORD, std::wstring>*> context{&windows, &images};
    EnumWindows([](HWND window, LPARAM data) -> BOOL {
        auto& state = *reinterpret_cast<std::pair<std::vector<Window>*, std::map<DWORD, std::wstring>*>*>(data);
        if (!TaskbarWindow(window)) return TRUE;
        DWORD pid = 0;
        GetWindowThreadProcessId(window, &pid);
        auto found = state.second->find(pid);
        if (found == state.second->end()) found = state.second->emplace(pid, ImagePath(pid)).first;
        const auto& image = found->second;
        // Store apps are hosted by ApplicationFrameHost, whose icon is not the app's.
        if (image.empty() || _wcsicmp(std::filesystem::path(image).filename().c_str(), L"ApplicationFrameHost.exe") == 0)
            return TRUE;
        state.first->push_back({window, PathKey(OrganizerUtf8(image)), image});
        return TRUE;
    }, reinterpret_cast<LPARAM>(&context));
    return windows;
}
}  // namespace

std::string PathKey(std::string_view path) { return OrganizerPathKey(path); }
std::string SearchKey(std::string_view text) { return OrganizerSearchKey(text); }

std::vector<std::string> DesktopPaths() {
    std::vector<std::string> paths;
    for (const auto& folder : {KnownFolder(FOLDERID_Desktop), KnownFolder(FOLDERID_PublicDesktop)}) {
        if (folder.empty()) continue;
        std::error_code error;
        for (std::filesystem::directory_iterator it(folder, std::filesystem::directory_options::skip_permission_denied, error), end;
             !error && it != end; it.increment(error)) {
            const auto path = it->path().wstring();
            const DWORD attributes = GetFileAttributesW(path.c_str());
            if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)))
                continue;
            if (const auto normalized = organizer::NormalizeLocalPath(OrganizerUtf8(path))) paths.push_back(*normalized);
        }
    }
    return paths;
}

std::string ShortcutTarget(const std::string& path) {
    const auto wide = OrganizerWide(path);
    if (!EndsWithLnk(wide)) return path;
    IShellLinkW* link = nullptr;
    std::string result = path;
    if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)))) {
        IPersistFile* file = nullptr;
        if (SUCCEEDED(link->QueryInterface(IID_PPV_ARGS(&file)))) {
            wchar_t target[MAX_PATH * 4]{};
            if (SUCCEEDED(file->Load(wide.c_str(), STGM_READ)) &&
                SUCCEEDED(link->GetPath(target, ARRAYSIZE(target), nullptr, 0)) && target[0]) {
                if (const auto normalized = organizer::NormalizeLocalPath(OrganizerUtf8(target))) result = *normalized;
            }
            file->Release();
        }
        link->Release();
    }
    return result;
}

std::vector<dock::RunningApp> RunningApps() {
    // Windows() is top-down Z-order and changes whenever a window is
    // activated. Assign each executable a stable first-seen sequence instead,
    // so the Dock does not reshuffle running icons on every foreground change.
    static std::map<std::string, std::uint64_t> firstSeen;
    static std::uint64_t nextSequence = 1;
    std::vector<std::pair<std::uint64_t, dock::RunningApp>> ordered;
    std::map<std::string, bool> seen;
    const auto windows = Windows();
    for (const auto& window : windows) {
        if (!seen.emplace(window.key, true).second) continue;
        auto sequence = firstSeen.find(window.key);
        if (sequence == firstSeen.end()) {
            if (firstSeen.size() > 512) {
                firstSeen.clear();
                nextSequence = 1;
            }
            sequence = firstSeen.emplace(window.key, nextSequence++).first;
        }
        const auto normalized = organizer::NormalizeLocalPath(OrganizerUtf8(window.image));
        if (!normalized) continue;
        // Version resources are file reads; the Dock refreshes every few seconds.
        static std::map<std::wstring, std::wstring> descriptions;
        auto cached = descriptions.find(window.image);
        if (cached == descriptions.end()) {
            if (descriptions.size() > 512) descriptions.clear();
            cached = descriptions.emplace(window.image, Description(window.image)).first;
        }
        const auto& name = cached->second;
        dock::RunningApp app{*normalized, name.empty() ? dock::EntryName(*normalized) : OrganizerUtf8(name)};
        // Running programs keep their icon. (asWindows hides it when the Dock
        // shows window thumbnails instead; that mode is off, see DockSession.)
        ordered.push_back({sequence->second, std::move(app)});
    }
    std::stable_sort(ordered.begin(), ordered.end(),
        [](const auto& left, const auto& right) { return left.first < right.first; });
    std::vector<dock::RunningApp> apps;
    apps.reserve(ordered.size());
    for (auto& entry : ordered) apps.push_back(std::move(entry.second));
    return apps;
}

std::vector<dock::ProgramWindow> ProgramWindows() {
    // Each window keeps the place it first appeared in while it exists, so
    // thumbnails do not reshuffle when windows are activated.
    static std::map<HWND, std::uint64_t> since;
    static std::uint64_t nextSequence = 1;
    std::vector<std::pair<std::uint64_t, dock::ProgramWindow>> ordered;
    std::map<HWND, std::uint64_t> still;
    for (const auto& window : Windows()) {
        const auto found = since.find(window.handle);
        const auto sequence = found != since.end() ? found->second : nextSequence++;
        still[window.handle] = sequence;
        const auto normalized = organizer::NormalizeLocalPath(OrganizerUtf8(window.image));
        if (!normalized) continue;
        wchar_t title[256]{};
        GetWindowTextW(window.handle, title, 256);
        ordered.push_back({sequence, {*normalized, OrganizerUtf8(title), reinterpret_cast<std::uint64_t>(window.handle),
                                      IsIconic(window.handle) != FALSE}});
        if (ordered.size() >= 48) break;
    }
    since = std::move(still);
    std::sort(ordered.begin(), ordered.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<dock::ProgramWindow> result;
    for (auto& entry : ordered) result.push_back(std::move(entry.second));
    return result;
}
std::vector<dock::ProgramWindow> ProgramWindowsFor(const std::string& executable) {
    const auto key = PathKey(executable);
    std::vector<dock::ProgramWindow> result;
    for (const auto& window : ProgramWindows())
        if (PathKey(window.executable) == key) result.push_back(window);
    return result;
}

namespace { bool BringForward(HWND window); }
bool FocusWindow(std::uint64_t handle) {
    const auto window = reinterpret_cast<HWND>(handle);
    return IsWindow(window) && BringForward(window);
}

bool ActivateWindow(std::uint64_t handle) {
    const auto window = reinterpret_cast<HWND>(handle);
    if (!IsWindow(window)) return false;
    if (!IsIconic(window) && GetForegroundWindow() == window) { ShowWindow(window, SW_MINIMIZE); return true; }
    return BringForward(window);
}

namespace {
// Which of a program's windows the Dock icon should bring back: the main one,
// not a helper such as a topmost desktop-lyrics or overlay window. Minimized
// windows are what the user just sent away, so they come next; then size.
HWND PreferredWindow(const std::vector<HWND>& windows) {
    HWND best = windows.front();
    long long bestScore = -1;
    for (const HWND window : windows) {
        WINDOWPLACEMENT placement{};
        placement.length = sizeof(placement);
        long long area = 0;
        if (GetWindowPlacement(window, &placement))
            area = static_cast<long long>(placement.rcNormalPosition.right - placement.rcNormalPosition.left) *
                   (placement.rcNormalPosition.bottom - placement.rcNormalPosition.top);
        const auto extended = GetWindowLongPtrW(window, GWL_EXSTYLE);
        const long long tier = ((extended & (WS_EX_TOPMOST | WS_EX_TRANSPARENT)) ? 0 : 2) + (IsIconic(window) ? 1 : 0);
        const long long score = (tier << 40) + std::max<long long>(area, 0);
        if (score > bestScore) { bestScore = score; best = window; }
    }
    return best;
}
// Brings a window forward, preferring the popup the program last used (a
// launcher's real UI is often an owned window). Returns whether the window
// is now on screen; false means it could not even be restored (for example
// an elevated program), so the caller may start the program instead.
bool BringForward(HWND window) {
    HWND target = GetLastActivePopup(window);
    if (!target || !IsWindowVisible(target) || !IsWindowEnabled(target)) target = window;
    if (IsIconic(window)) {
        ShowWindow(window, SW_RESTORE);
        // Console and elevated windows can ignore a plain ShowWindow from another
        // process: ask the window itself, then use the Alt+Tab switcher's path.
        if (IsIconic(window)) {
            DWORD_PTR ignored = 0;
            SendMessageTimeoutW(window, WM_SYSCOMMAND, SC_RESTORE, 0, SMTO_ABORTIFHUNG, 300, &ignored);
        }
        if (IsIconic(window)) SwitchToThisWindow(window, TRUE);
    }
    if (target != window && IsIconic(target)) ShowWindow(target, SW_RESTORE);
    if (SetForegroundWindow(target) || GetForegroundWindow() == target) return true;
    // The foreground lock can refuse a request that came from the Dock click;
    // join the input queue of the current foreground thread and retry once.
    const DWORD self = GetCurrentThreadId();
    const DWORD foreground = GetWindowThreadProcessId(GetForegroundWindow(), nullptr);
    const bool attached = foreground && foreground != self && AttachThreadInput(self, foreground, TRUE);
    BringWindowToTop(target);
    SetForegroundWindow(target);
    if (attached) AttachThreadInput(self, foreground, FALSE);
    if (GetForegroundWindow() == target || GetAncestor(GetForegroundWindow(), GA_ROOTOWNER) == window) return true;
    return IsWindowVisible(target) && !IsIconic(target) && !IsIconic(window);
}
}  // namespace

bool ActivateProgram(const std::string& executable) {
    const auto key = PathKey(executable);
    std::vector<HWND> mine;
    for (const auto& window : Windows())
        if (window.key == key) mine.push_back(window.handle);
    if (mine.empty()) { DockLog("activate " + executable + ": no window"); return false; }
    const HWND foreground = GetForegroundWindow();
    const auto current = std::find(mine.begin(), mine.end(), foreground);
    HWND target = PreferredWindow(mine);
    std::string log = "activate " + executable + ": " + std::to_string(mine.size()) + " window(s)";
    for (const HWND window : mine) {
        wchar_t title[80]{};
        GetWindowTextW(window, title, 80);
        char line[64]{};
        snprintf(line, sizeof(line), " {%llx iconic=%d topmost=%d} ", static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(window)),
                 IsIconic(window) ? 1 : 0, (GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_TOPMOST) ? 1 : 0);
        log += line + OrganizerUtf8(title);
    }
    if (current != mine.end()) {
        if (mine.size() == 1) { DockLog(log + " -> was in front, minimized"); ShowWindow(foreground, SW_MINIMIZE); return true; }
        // EnumWindows is top-down: the next window is the one behind the current.
        target = std::next(current) == mine.end() ? mine.front() : *std::next(current);
    }
    const bool ok = BringForward(target);
    DockLog(log + " -> target " + std::to_string(reinterpret_cast<std::uintptr_t>(target)) + (ok ? " ok" : " FAILED") +
            (IsIconic(target) ? " (still minimized)" : ""));
    return ok;
}

bool CloseProgram(const std::string& executable) {
    const auto key = PathKey(executable);
    bool closed = false;
    for (const auto& window : Windows())
        if (window.key == key) closed = PostMessageW(window.handle, WM_CLOSE, 0, 0) != FALSE || closed;
    return closed;
}

bool IsRecycleBin(const std::string& path) {
    const auto wide = OrganizerWide(path);
    PIDLIST_ABSOLUTE recycle = nullptr;
    if (FAILED(SHGetKnownFolderIDList(FOLDERID_RecycleBinFolder, 0, nullptr, &recycle)) || !recycle) return false;
    PIDLIST_ABSOLUTE target = nullptr;
    if (EndsWithLnk(wide)) {
        IShellLinkW* link = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)))) {
            IPersistFile* file = nullptr;
            if (SUCCEEDED(link->QueryInterface(IID_PPV_ARGS(&file)))) {
                if (SUCCEEDED(file->Load(wide.c_str(), STGM_READ))) link->GetIDList(&target);
                file->Release();
            }
            link->Release();
        }
    }
    const bool same = target && ILIsEqual(target, recycle);
    CoTaskMemFree(target);
    CoTaskMemFree(recycle);
    return same;
}

bool Recycle(HWND owner, const std::vector<std::string>& paths) {
    std::vector<PIDLIST_ABSOLUTE> ids;
    for (const auto& path : paths) {
        PIDLIST_ABSOLUTE id = nullptr;
        // The Recycle Bin shortcut itself and anything already gone are skipped.
        if (IsRecycleBin(path) || FAILED(SHParseDisplayName(OrganizerWide(path).c_str(), nullptr, &id, 0, nullptr)) || !id) continue;
        ids.push_back(id);
    }
    struct Free { std::vector<PIDLIST_ABSOLUTE>& ids; ~Free() { for (auto id : ids) CoTaskMemFree(id); } } free{ids};
    if (ids.empty()) return false;
    IShellItemArray* items = nullptr;
    if (FAILED(SHCreateShellItemArrayFromIDLists(static_cast<UINT>(ids.size()),
            const_cast<PCIDLIST_ABSOLUTE_ARRAY>(reinterpret_cast<const PCIDLIST_ABSOLUTE*>(ids.data())), &items)) || !items) return false;
    IFileOperation* operation = nullptr;
    bool ok = false;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&operation))) && operation) {
        BOOL aborted = FALSE;
        ok = SUCCEEDED(operation->SetOwnerWindow(owner)) &&
             SUCCEEDED(operation->SetOperationFlags(FOF_ALLOWUNDO | FOFX_RECYCLEONDELETE | FOFX_ADDUNDORECORD)) &&
             SUCCEEDED(operation->DeleteItems(items)) && SUCCEEDED(operation->PerformOperations()) &&
             SUCCEEDED(operation->GetAnyOperationsAborted(&aborted)) && !aborted;
        operation->Release();
    }
    items->Release();
    return ok;
}

ULONG WatchDesktop(HWND window, UINT message) {
    PIDLIST_ABSOLUTE user = nullptr, common = nullptr;
    SHGetKnownFolderIDList(FOLDERID_Desktop, 0, nullptr, &user);
    SHGetKnownFolderIDList(FOLDERID_PublicDesktop, 0, nullptr, &common);
    SHChangeNotifyEntry entries[2]{{user, FALSE}, {common, FALSE}};
    const int count = user && common ? 2 : 1;
    if (!user) entries[0] = entries[1];
    ULONG registration = 0;
    if (user || common)
        registration = SHChangeNotifyRegister(window, SHCNRF_ShellLevel | SHCNRF_InterruptLevel,
            SHCNE_CREATE | SHCNE_DELETE | SHCNE_MKDIR | SHCNE_RMDIR | SHCNE_RENAMEITEM | SHCNE_RENAMEFOLDER |
                SHCNE_UPDATEDIR | SHCNE_ATTRIBUTES, message, count, entries);
    CoTaskMemFree(user);
    CoTaskMemFree(common);
    return registration;
}

void StopWatching(ULONG registration) {
    if (registration) SHChangeNotifyDeregister(registration);
}
// ---------------------------------------------------------------------------
// Notification-area (system tray) icons, taken over by the Dock.
// ---------------------------------------------------------------------------
namespace {
// Explorer's private per-icon record behind TBBUTTON::dwData (x64 layout).
struct TrayData { HWND window; UINT id; UINT callback; DWORD reserved[2]; HICON icon; };
struct TrayButton {
    HWND bar = nullptr;
    TBBUTTON button{};
    bool hidden = false;
    TrayData data{};
    std::wstring text;
    RECT rect{};
};
bool SendQuick(HWND window, UINT message, WPARAM wParam, LPARAM lParam, LRESULT& result) {
    DWORD_PTR value = 0;
    if (!SendMessageTimeoutW(window, message, wParam, lParam, SMTO_ABORTIFHUNG | SMTO_BLOCK, 300, &value)) return false;
    result = static_cast<LRESULT>(value);
    return true;
}
// Scratch memory inside Explorer: toolbar messages write into the toolbar's own process.
struct RemoteMemory {
    HANDLE process = nullptr;
    void* memory = nullptr;
    RemoteMemory(HWND window, SIZE_T bytes) {
        DWORD pid = 0;
        GetWindowThreadProcessId(window, &pid);
        if (!pid) return;
        process = OpenProcess(PROCESS_VM_OPERATION | PROCESS_VM_READ | PROCESS_VM_WRITE, FALSE, pid);
        if (process) memory = VirtualAllocEx(process, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    }
    RemoteMemory(const RemoteMemory&) = delete;
    RemoteMemory& operator=(const RemoteMemory&) = delete;
    ~RemoteMemory() {
        if (process && memory) VirtualFreeEx(process, memory, 0, MEM_RELEASE);
        if (process) CloseHandle(process);
    }
    bool Read(const void* from, void* to, SIZE_T bytes) const {
        SIZE_T done = 0;
        return process && ReadProcessMemory(process, from, to, bytes, &done) && done == bytes;
    }
};
std::vector<HWND> TrayToolbars() {
    std::vector<HWND> bars;
    const HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
    const HWND notify = tray ? FindWindowExW(tray, nullptr, L"TrayNotifyWnd", nullptr) : nullptr;
    const HWND pager = notify ? FindWindowExW(notify, nullptr, L"SysPager", nullptr) : nullptr;
    if (pager)
        for (HWND bar = FindWindowExW(pager, nullptr, L"ToolbarWindow32", nullptr); bar;
             bar = FindWindowExW(pager, bar, L"ToolbarWindow32", nullptr))
            bars.push_back(bar);
    // Icons the user (or Windows) moved into the overflow flyout.
    const HWND overflow = FindWindowW(L"NotifyIconOverflowWindow", nullptr);
    if (const HWND bar = overflow ? FindWindowExW(overflow, nullptr, L"ToolbarWindow32", nullptr) : nullptr) bars.push_back(bar);
    return bars;
}
// Calls visit for every visible tray button; visit returns true to stop.
template <class Visit> void EachTrayButton(Visit visit) {
    for (const HWND bar : TrayToolbars()) {
        RemoteMemory remote(bar, 1024);
        if (!remote.memory) continue;
        LRESULT count = 0;
        if (!SendQuick(bar, TB_BUTTONCOUNT, 0, 0, count) || count <= 0) continue;
        for (int i = 0; i < count && i < 128; ++i) {
            TrayButton item;
            item.bar = bar;
            LRESULT ok = 0;
            if (!SendQuick(bar, TB_GETBUTTON, static_cast<WPARAM>(i), reinterpret_cast<LPARAM>(remote.memory), ok) || !ok ||
                !remote.Read(remote.memory, &item.button, sizeof(item.button))) continue;
            item.hidden = (item.button.fsState & TBSTATE_HIDDEN) != 0;
            if (!item.button.dwData ||
                !remote.Read(reinterpret_cast<const void*>(item.button.dwData), &item.data, sizeof(item.data))) continue;
            wchar_t text[256]{};
            LRESULT length = 0;
            if (SendQuick(bar, TB_GETBUTTONTEXTW, static_cast<WPARAM>(item.button.idCommand),
                          reinterpret_cast<LPARAM>(remote.memory), length) &&
                length > 0 && length < 255 && remote.Read(remote.memory, text, (static_cast<SIZE_T>(length) + 1) * sizeof(wchar_t)))
                item.text.assign(text, wcsnlen(text, 255));
            LRESULT rectOk = 0;
            if (SendQuick(bar, TB_GETITEMRECT, static_cast<WPARAM>(i), reinterpret_cast<LPARAM>(remote.memory), rectOk) && rectOk)
                remote.Read(remote.memory, &item.rect, sizeof(RECT));
            if (visit(item)) return;
        }
    }
}
std::string TrayKey(const TrayData& data) {
    char key[48]{};
    snprintf(key, sizeof(key), "%llx:%x", static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(data.window)), data.id);
    return key;
}
std::wstring Lowered(std::wstring text) {
    for (auto& c : text) c = static_cast<wchar_t>(towlower(c));
    return text;
}
bool Has(const std::wstring& text, const wchar_t* part) { return text.find(part) != std::wstring::npos; }
// 1..4 for the icons that sit beside the control center, in the order
// Bluetooth, USB, Realtek audio manager, NVIDIA settings; 0 for the rest.
int RightRank(const std::wstring& tip, const std::wstring& exe) {
    const auto t = Lowered(tip), e = Lowered(exe);
    if (Has(t, L"bluetooth") || Has(t, L"蓝牙")) return 1;
    if (Has(t, L"usb") || Has(t, L"safely remove") || Has(t, L"安全删除硬件")) return 2;
    if (Has(t, L"realtek") || Has(t, L"高清晰音频") || Has(t, L"高清音频") ||
        Has(t, L"hd audio") || Has(e, L"rtk") || Has(e, L"ravcpl") || Has(e, L"realtek")) return 3;
    if ((Has(t, L"nvidia") && (Has(t, L"\u8bbe\u7f6e") || Has(t, L"setting") || Has(t, L"control panel") || Has(t, L"\u63a7\u5236\u9762\u677f"))) ||
        Has(e, L"nvcpl") || Has(e, L"nvtray")) return 4;
    return 0;
}
std::uint32_t Premultiply(std::uint32_t color) {
    const std::uint32_t a = color >> 24;
    const auto channel = [&](int shift) { return ((((color >> shift) & 255) * a + 127) / 255) << shift; };
    return (a << 24) | channel(16) | channel(8) | channel(0);
}
constexpr int TileSide = 128;
// The soft glass tile tray pictures sit on, like a collection in the Dock.
std::shared_ptr<WidgetBitmap> NewTile() {
    constexpr float Radius = TileSide * .22f;
    constexpr std::uint32_t TileAlpha = 41;  // about .16 white, premultiplied
    auto tile = std::make_shared<WidgetBitmap>();
    tile->width = tile->height = TileSide;
    tile->pixels.assign(static_cast<std::size_t>(TileSide) * TileSide, 0);
    for (int y = 0; y < TileSide; ++y)
        for (int x = 0; x < TileSide; ++x) {
            const float dx = std::max(std::fabs(x + .5f - TileSide / 2.f) - (TileSide / 2.f - Radius), 0.f);
            const float dy = std::max(std::fabs(y + .5f - TileSide / 2.f) - (TileSide / 2.f - Radius), 0.f);
            const float cover = std::clamp(.5f - (std::sqrt(dx * dx + dy * dy) - Radius), 0.f, 1.f);
            const auto a = static_cast<std::uint32_t>(TileAlpha * cover + .5f);
            tile->pixels[static_cast<std::size_t>(y) * TileSide + x] = (a << 24) | (a << 16) | (a << 8) | a;
        }
    return tile;
}
// A white vector glyph from the system icon font (Segoe Fluent Icons on
// Windows 11, Segoe MDL2 Assets on Windows 10) on the tile; null without the font.
std::shared_ptr<const WidgetBitmap> GlyphTile(wchar_t glyph) {
    const HDC screen = GetDC(nullptr);
    if (!screen) return nullptr;
    const HDC dc = CreateCompatibleDC(screen);
    ReleaseDC(nullptr, screen);
    if (!dc) return nullptr;
    BITMAPINFO header{};
    header.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    header.bmiHeader.biWidth = TileSide;
    header.bmiHeader.biHeight = -TileSide;
    header.bmiHeader.biPlanes = 1;
    header.bmiHeader.biBitCount = 32;
    header.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    const HBITMAP dib = CreateDIBSection(dc, &header, DIB_RGB_COLORS, &bits, nullptr, 0);
    std::shared_ptr<const WidgetBitmap> result;
    if (dib && bits) {
        const HGDIOBJ oldBitmap = SelectObject(dc, dib);
        std::memset(bits, 0, static_cast<std::size_t>(TileSide) * TileSide * 4);
        bool drawn = false;
        for (const auto* face : {L"Segoe Fluent Icons", L"Segoe MDL2 Assets"}) {
            const HFONT font = CreateFontW(-72, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS,
                                           CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, face);
            if (!font) continue;
            const HGDIOBJ oldFont = SelectObject(dc, font);
            wchar_t actual[LF_FACESIZE]{};
            GetTextFaceW(dc, LF_FACESIZE, actual);
            if (_wcsicmp(actual, face) == 0) {
                SetBkMode(dc, TRANSPARENT);
                SetTextColor(dc, RGB(255, 255, 255));
                RECT box{0, 0, TileSide, TileSide};
                drawn = DrawTextW(dc, &glyph, 1, &box, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX) != 0;
            }
            SelectObject(dc, oldFont);
            DeleteObject(font);
            if (drawn) break;
        }
        GdiFlush();
        if (drawn) {
            auto tile = NewTile();
            const auto* ink = static_cast<const std::uint32_t*>(bits);
            for (std::size_t i = 0; i < tile->pixels.size(); ++i) {
                // White on black: the green channel is the glyph's coverage.
                const std::uint32_t a = (((ink[i] >> 8) & 255) * 243 + 127) / 255;  // .95 white
                const std::uint32_t keep = 255 - a;
                const std::uint32_t below = tile->pixels[i];
                std::uint32_t out = 0;
                for (int shift = 0; shift <= 24; shift += 8)
                    out |= std::min<std::uint32_t>(255, a + (((below >> shift) & 255) * keep + 127) / 255) << shift;
                tile->pixels[i] = out;
            }
            result = tile;
        }
        SelectObject(dc, oldBitmap);
    }
    if (dib) DeleteObject(dib);
    DeleteDC(dc);
    return result;
}
bool IconPixelsByInfo(HICON icon, int& width, int& height, std::vector<std::uint32_t>& pixels) {
    ICONINFO info{};
    if (!GetIconInfo(icon, &info)) return false;
    struct Free { ICONINFO& info; ~Free() { if (info.hbmColor) DeleteObject(info.hbmColor); if (info.hbmMask) DeleteObject(info.hbmMask); } } free{info};
    if (!info.hbmColor) return false;
    BITMAP color{};
    if (!GetObjectW(info.hbmColor, sizeof(color), &color) || color.bmWidth <= 0 || color.bmHeight <= 0 ||
        color.bmWidth > 256 || color.bmHeight > 256) return false;
    width = color.bmWidth;
    height = color.bmHeight;
    pixels.assign(static_cast<std::size_t>(width) * height, 0);
    std::vector<std::uint32_t> mask(pixels.size(), 0);
    BITMAPINFO header{};
    header.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    header.bmiHeader.biWidth = width;
    header.bmiHeader.biHeight = -height;
    header.bmiHeader.biPlanes = 1;
    header.bmiHeader.biBitCount = 32;
    header.bmiHeader.biCompression = BI_RGB;
    const HDC dc = GetDC(nullptr);
    if (!dc) return false;
    bool ok = GetDIBits(dc, info.hbmColor, 0, static_cast<UINT>(height), pixels.data(), &header, DIB_RGB_COLORS) == height;
    if (ok && info.hbmMask) {
        BITMAPINFO maskHeader = header;
        GetDIBits(dc, info.hbmMask, 0, static_cast<UINT>(height), mask.data(), &maskHeader, DIB_RGB_COLORS);
    }
    ReleaseDC(nullptr, dc);
    if (!ok) return false;
    bool alpha = false;
    for (const auto pixel : pixels) alpha = alpha || (pixel >> 24) != 0;
    // Older icons carry no alpha: their AND mask says which pixels are opaque.
    if (!alpha)
        for (std::size_t i = 0; i < pixels.size(); ++i)
            pixels[i] = ((mask[i] & 0xffffff) ? 0u : 0xff000000u) | (pixels[i] & 0xffffff);
    bool visible = false;
    for (auto& pixel : pixels) { pixel = Premultiply(pixel); visible = visible || (pixel >> 24) != 0; }
    return visible;
}
// Fallback for icons GetIconInfo cannot read: draw the icon on black and on
// white; the difference gives each pixel's alpha and the black draw its
// premultiplied color. Works for any icon, including old mask-only ones.
bool IconPixelsByDrawing(HICON icon, int& width, int& height, std::vector<std::uint32_t>& pixels) {
    constexpr int Side = 32;
    const HDC screen = GetDC(nullptr);
    if (!screen) return false;
    const HDC dc = CreateCompatibleDC(screen);
    ReleaseDC(nullptr, screen);
    if (!dc) return false;
    BITMAPINFO header{};
    header.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    header.bmiHeader.biWidth = Side;
    header.bmiHeader.biHeight = -Side;
    header.bmiHeader.biPlanes = 1;
    header.bmiHeader.biBitCount = 32;
    header.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    const HBITMAP dib = CreateDIBSection(dc, &header, DIB_RGB_COLORS, &bits, nullptr, 0);
    bool visible = false;
    if (dib && bits) {
        const HGDIOBJ previous = SelectObject(dc, dib);
        const std::size_t count = static_cast<std::size_t>(Side) * Side;
        auto* surface = static_cast<std::uint32_t*>(bits);
        std::vector<std::uint32_t> onBlack(count), onWhite(count);
        for (int pass = 0; pass < 2; ++pass) {
            std::fill(surface, surface + count, pass ? 0xffffffffu : 0xff000000u);
            DrawIconEx(dc, 0, 0, icon, Side, Side, 0, nullptr, DI_NORMAL);
            GdiFlush();
            std::copy(surface, surface + count, (pass ? onWhite : onBlack).begin());
        }
        SelectObject(dc, previous);
        pixels.assign(count, 0);
        for (std::size_t i = 0; i < count; ++i) {
            std::uint32_t alpha = 0;
            for (int shift = 0; shift <= 16; shift += 8) {
                const int black = (onBlack[i] >> shift) & 255, white = (onWhite[i] >> shift) & 255;
                alpha = std::max<std::uint32_t>(alpha, static_cast<std::uint32_t>(std::clamp(255 - (white - black), 0, 255)));
            }
            std::uint32_t out = alpha << 24;
            for (int shift = 0; shift <= 16; shift += 8)
                out |= std::min<std::uint32_t>(alpha, (onBlack[i] >> shift) & 255) << shift;
            pixels[i] = out;
            visible = visible || alpha != 0;
        }
        width = height = Side;
    }
    if (dib) DeleteObject(dib);
    DeleteDC(dc);
    return visible;
}
std::shared_ptr<const WidgetBitmap> BitmapFromIcon(HICON icon) {
    int width = 0, height = 0;
    std::vector<std::uint32_t> pixels;
    if (!IconPixelsByInfo(icon, width, height, pixels) && !IconPixelsByDrawing(icon, width, height, pixels)) return nullptr;
    // Tray icons are only 16-32 px, far smaller than a Dock tile. Stretching one
    // over the whole tile is what makes it blurry, so it sits at half size on a
    // soft glass tile (like a collection), smoothed once into a 128 px bitmap.
    constexpr int Side = TileSide, Inner = 64, Offset = (Side - Inner) / 2;
    auto result = NewTile();
    for (int y = 0; y < Inner; ++y)
        for (int x = 0; x < Inner; ++x) {
            const float fx = std::clamp((x + .5f) * width / Inner - .5f, 0.f, static_cast<float>(width - 1));
            const float fy = std::clamp((y + .5f) * height / Inner - .5f, 0.f, static_cast<float>(height - 1));
            const int x0 = static_cast<int>(fx), y0 = static_cast<int>(fy);
            const int x1 = std::min(x0 + 1, width - 1), y1 = std::min(y0 + 1, height - 1);
            const float tx = fx - x0, ty = fy - y0;
            std::uint32_t source = 0;
            for (int shift = 0; shift <= 24; shift += 8) {
                const auto at = [&](int px, int py) { return static_cast<float>((pixels[static_cast<std::size_t>(py) * width + px] >> shift) & 255); };
                const float top = at(x0, y0) * (1 - tx) + at(x1, y0) * tx, bottom = at(x0, y1) * (1 - tx) + at(x1, y1) * tx;
                source |= static_cast<std::uint32_t>(std::clamp(top * (1 - ty) + bottom * ty + .5f, 0.f, 255.f)) << shift;
            }
            // Premultiplied "over": the icon on top of the tile.
            auto& target = result->pixels[static_cast<std::size_t>(y + Offset) * Side + x + Offset];
            const std::uint32_t keep = 255 - (source >> 24);
            std::uint32_t out = 0;
            for (int shift = 0; shift <= 24; shift += 8)
                out |= std::min<std::uint32_t>(255, ((source >> shift) & 255) + (((target >> shift) & 255) * keep + 127) / 255) << shift;
            target = out;
        }
    return result;
}
}  // namespace

std::vector<TrayIcon> TrayIcons() {
    using Cached = std::pair<std::uintptr_t, std::shared_ptr<const WidgetBitmap>>;
    static std::map<std::string, Cached> cache;
    // The scan runs every few seconds, and some icons change all the time (a
    // network icon swapping pictures, a player's song in its tooltip). The log is
    // written only when what the Dock does with the icons changes: which icons
    // there are, and whether each is shown (as which program) or skipped (why).
    static std::string lastSignature;
    std::map<std::string, Cached> next;
    std::vector<std::pair<int, TrayIcon>> found;
    std::set<std::string> seen;
    std::string log = "tray scan\r\n";
    std::string signature;
    EachTrayButton([&](const TrayButton& button) {
        // Hidden buttons (Task Manager's per-core meters and the like) are never shown: not worth a line.
        if (button.hidden) return false;
        const auto key = TrayKey(button.data);
        const auto tip = OrganizerUtf8(button.text.substr(0, button.text.find_first_of(L"\r\n")));
        char head[160]{};
        snprintf(head, sizeof(head), "  [%s] cb=%x id=%x tip=", key.c_str(), button.data.callback, button.data.id);
        const auto skip = [&](const char* reason) {
            log += head + tip + " -> skip: " + reason + "\r\n";
            signature += key + " skip " + reason + "\n";
            return false;
        };
        if (!button.data.window) return skip("no owner window");
        DWORD pid = 0;
        GetWindowThreadProcessId(button.data.window, &pid);
        if (!pid) return skip("owner window gone");
        if (pid == GetCurrentProcessId()) return skip("Lume itself");
        if (!seen.insert(key).second) return skip("duplicate");
        const auto image = ImagePath(pid);
        const int rank = RightRank(button.text, image);
        // Bluetooth, USB, the Realtek audio manager and NVIDIA settings stay in the system tray only.
        if (rank) return skip("kept in the system tray");
        const bool explorer = !image.empty() && _wcsicmp(std::filesystem::path(image).filename().c_str(), L"explorer.exe") == 0;
        // Explorer's own volume, network, battery and input icons duplicate the control center.
        if (explorer && !rank) return skip("Explorer system icon");
        // Windows Update's "important updates missing" notice is not a program of the user's.
        if (!image.empty() && _wcsicmp(std::filesystem::path(image).filename().c_str(), L"MusNotifyIcon.exe") == 0)
            return skip("Windows Update notice");
        const auto handle = reinterpret_cast<std::uintptr_t>(button.data.icon);
        Cached entry;
        const auto old = cache.find(key);
        if (old != cache.end() && old->second.first == handle && old->second.second) entry = old->second;
        else if (button.data.icon) {
            // Bluetooth and USB: crisp system glyphs instead of the 16 px tray picture.
            auto glyph = rank == 1 ? GlyphTile(L'\uE702') : rank == 2 ? GlyphTile(L'\uE88E') : nullptr;
            entry = {handle, glyph ? glyph : BitmapFromIcon(button.data.icon)};
        }
        next[key] = entry;
        TrayIcon icon;
        icon.key = key;
        const auto stem = image.empty() ? std::wstring{} : std::filesystem::path(image).stem().wstring();
        // Some programs use their file name as the tooltip ("Doubao.exe"): show it without the extension.
        // Prefer the program's own name (like the running list) over a tooltip such as
        // "Open Doubao window" or the current song; otherwise the tooltip's first line.
        std::wstring label = button.text.substr(0, button.text.find_first_of(L"\r\n"));
        if (rank == 0 && !explorer && !image.empty())
            if (const auto product = Description(image); !product.empty()) label = product;
        if (label.empty()) label = stem;
        if (label.size() > 4 && _wcsicmp(label.c_str() + label.size() - 4, L".exe") == 0) label.resize(label.size() - 4);
        icon.name = OrganizerUtf8(label);
        // A program's own icon is large and sharp; Explorer's (Bluetooth, USB) can only use the tray picture.
        if (!image.empty() && !explorer && rank != 1 && rank != 2)
            if (const auto normalized = organizer::NormalizeLocalPath(OrganizerUtf8(image))) icon.executable = *normalized;
        char id[24]{};
        snprintf(id, sizeof(id), "%llx", static_cast<unsigned long long>(handle));
        icon.iconId = id;
        icon.right = rank > 0;
        icon.bitmap = entry.second;  // may be null: the Dock then uses the program's icon or a plain tile
        log += head + tip + " -> shown, exe=" + (icon.executable.empty() ? std::string("(none)") : icon.executable) +
               (icon.bitmap ? "" : " (no picture)") + "\r\n";
        signature += key + " shown " + icon.executable + "\n";
        found.push_back({rank, std::move(icon)});
        return false;
    });
    cache = std::move(next);
    if (signature != lastSignature) { lastSignature = std::move(signature); DockLog(log); }
    std::stable_sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<TrayIcon> icons;
    icons.reserve(found.size());
    for (auto& entry : found) icons.push_back(std::move(entry.second));
    return icons;
}

namespace {
// Sends the click the way Explorer would, straight to the program's tray
// window. Explorer's own (legacy) tray toolbar may be a stand-in on Windows 11
// and ignore clicks, so it is only the fallback.
//
// A tray icon speaks one of two callback dialects, and Explorer's record does
// not say which. Legacy icons get wParam = icon id, lParam = mouse message.
// NOTIFYICON_VERSION_4 icons (Qt's QSystemTrayIcon, so WeChat 4 / Weixin.exe)
// get wParam = anchor point, lParam = MAKELPARAM(message, icon id), and only
// act on NIN_SELECT for a left click and WM_CONTEXTMENU for a right one; they
// ignore the legacy WM_LBUTTONUP, so such a program never came back. Both are
// sent, the way Explorer itself follows the button messages with NIN_SELECT.
// A legacy icon reads lParam whole, so the version-4 messages (which carry the
// id in the high word) do not match its cases; for id 0 the two forms of the
// button messages coincide, so those are sent only once.
#ifndef NIN_SELECT
#define NIN_SELECT (WM_USER + 0)
#endif
bool ClickButton(const TrayButton& button, bool right) {
    DWORD pid = 0;
    if (button.data.window && IsWindow(button.data.window)) GetWindowThreadProcessId(button.data.window, &pid);
    const BOOL allowed = pid ? AllowSetForegroundWindow(pid) : AllowSetForegroundWindow(ASFW_ANY);
    const DWORD allowError = allowed ? 0 : GetLastError();
    char head[200]{};
    snprintf(head, sizeof(head), "tray click [%s] %s pid=%lu cb=%x id=%x allowFg=%d(err=%lu) fg=%llx", TrayKey(button.data).c_str(),
             right ? "right" : "left", pid, button.data.callback, button.data.id, allowed ? 1 : 0, allowError,
             static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(GetForegroundWindow())));
    if (pid && button.data.callback) {
        const HWND to = button.data.window;
        const UINT callback = button.data.callback;
        const UINT id = button.data.id;
        POINT anchor{};
        GetCursorPos(&anchor);
        const WPARAM at = MAKEWPARAM(static_cast<WORD>(anchor.x), static_cast<WORD>(anchor.y));
        const UINT down = right ? WM_RBUTTONDOWN : WM_LBUTTONDOWN;
        const UINT up = right ? WM_RBUTTONUP : WM_LBUTTONUP;
        const UINT select = right ? WM_CONTEXTMENU : NIN_SELECT;
        bool posted = PostMessageW(to, callback, id, down) != FALSE;
        posted = PostMessageW(to, callback, id, up) != FALSE && posted;
        if (id != 0) {
            posted = PostMessageW(to, callback, at, MAKELPARAM(down, id)) != FALSE && posted;
            posted = PostMessageW(to, callback, at, MAKELPARAM(up, id)) != FALSE && posted;
        }
        posted = PostMessageW(to, callback, at, MAKELPARAM(select, id)) != FALSE && posted;
        DockLog(std::string(head) + " -> posted legacy+v4 to owner " + (posted ? "ok" : "FAILED err=" + std::to_string(GetLastError())));
        return true;
    }
    if (button.rect.right <= button.rect.left) { DockLog(std::string(head) + " -> no callback and no button rect, gave up"); return false; }
    DockLog(std::string(head) + " -> no callback, clicking Explorer's toolbar button");
    const LPARAM at = MAKELPARAM((button.rect.left + button.rect.right) / 2, (button.rect.top + button.rect.bottom) / 2);
    PostMessageW(button.bar, right ? WM_RBUTTONDOWN : WM_LBUTTONDOWN, right ? MK_RBUTTON : MK_LBUTTON, at);
    PostMessageW(button.bar, right ? WM_RBUTTONUP : WM_LBUTTONUP, 0, at);
    return true;
}
}  // namespace

bool ClickTrayIcon(const std::string& key, bool right) {
    bool clicked = false;
    EachTrayButton([&](const TrayButton& button) {
        if (button.hidden || TrayKey(button.data) != key) return false;
        clicked = ClickButton(button, right);
        return true;
    });
    if (!clicked) DockLog("tray click [" + key + "]: no visible tray button with that key (icon gone or re-added)");
    return clicked;
}

bool ClickTrayIconOf(const std::string& executable, bool right) {
    const auto wanted = PathKey(executable);
    if (wanted.empty()) return false;
    bool clicked = false;
    EachTrayButton([&](const TrayButton& button) {
        DWORD pid = 0;
        if (button.hidden || !button.data.window) return false;
        GetWindowThreadProcessId(button.data.window, &pid);
        if (!pid || pid == GetCurrentProcessId()) return false;
        const auto image = ImagePath(pid);
        if (image.empty()) return false;
        const auto normalized = organizer::NormalizeLocalPath(OrganizerUtf8(image));
        if (!normalized || PathKey(*normalized) != wanted) return false;
        clicked = ClickButton(button, right);
        return clicked;
    });
    if (!clicked) DockLog("tray click of " + executable + ": no tray icon of that program");
    return clicked;
}

// ---------------------------------------------------------------------------
// Programs pinned to the Windows Start menu, read at every launch.
// ---------------------------------------------------------------------------
namespace {
std::mutex& StartMutex() { static auto* mutex = new std::mutex; return *mutex; }
std::vector<std::string>& StartList() { static auto* list = new std::vector<std::string>; return *list; }
std::atomic_bool& StartRunning() { static auto* running = new std::atomic_bool(false); return *running; }

std::string ReadText(const std::wstring& path) {
    std::ifstream stream(std::filesystem::path(path), std::ios::binary);
    std::string bytes((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    if (bytes.size() >= 2 && static_cast<unsigned char>(bytes[0]) == 0xff && static_cast<unsigned char>(bytes[1]) == 0xfe) {
        const std::wstring wide(reinterpret_cast<const wchar_t*>(bytes.data() + 2), (bytes.size() - 2) / 2);
        return OrganizerUtf8(wide);
    }
    if (bytes.size() >= 3 && static_cast<unsigned char>(bytes[0]) == 0xef && static_cast<unsigned char>(bytes[1]) == 0xbb &&
        static_cast<unsigned char>(bytes[2]) == 0xbf) bytes.erase(0, 3);
    return bytes;
}
void CollectJson(const nlohmann::json& node, std::vector<std::string>& links, std::vector<std::string>& ids,
                 std::vector<std::string>& packaged) {
    if (node.is_object()) {
        for (auto it = node.begin(); it != node.end(); ++it) {
            if (it.value().is_string()) {
                if (it.key() == "desktopAppLink") links.push_back(it.value().get<std::string>());
                else if (it.key() == "desktopAppId") ids.push_back(it.value().get<std::string>());
                else if (it.key() == "packagedAppId") packaged.push_back(it.value().get<std::string>());
            } else CollectJson(it.value(), links, ids, packaged);
        }
    } else if (node.is_array()) {
        for (const auto& child : node) CollectJson(child, links, ids, packaged);
    }
}
void CollectXml(const std::string& text, const std::string& attribute, std::vector<std::string>& out) {
    const std::string needle = attribute + "=\"";
    for (auto at = text.find(needle); at != std::string::npos; at = text.find(needle, at)) {
        at += needle.size();
        const auto end = text.find('"', at);
        if (end == std::string::npos) break;
        std::string value = text.substr(at, end - at);
        for (std::size_t amp = value.find("&amp;"); amp != std::string::npos; amp = value.find("&amp;", amp + 1))
            value.replace(amp, 5, "&");
        out.push_back(std::move(value));
        at = end;
    }
}
std::wstring ExpandVariables(const std::wstring& text) {
    const DWORD size = ExpandEnvironmentStringsW(text.c_str(), nullptr, 0);
    if (!size) return text;
    std::wstring result(size, L'\0');
    const DWORD written = ExpandEnvironmentStringsW(text.c_str(), result.data(), size);
    if (!written || written > size) return text;
    result.resize(written - 1);
    return result;
}
bool FileExists(const std::wstring& path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }
// "{KNOWN-FOLDER-GUID}\sub\app.exe" as Start layouts write desktop app ids.
std::wstring ResolveDesktopId(const std::wstring& id) {
    if (id.size() > 38 && id[0] == L'{' && id[37] == L'}') {
        GUID folder{};
        if (SUCCEEDED(CLSIDFromString(id.substr(0, 38).c_str(), &folder))) {
            const auto base = KnownFolder(folder);
            std::wstring rest = id.substr(38);
            if (!base.empty() && !rest.empty()) {
                if (rest[0] != L'\\') rest.insert(rest.begin(), L'\\');
                return base + rest;
            }
        }
        return {};
    }
    return id;
}
// Store (packaged) apps have no file to list: make a shortcut to the app's
// Start entry so the launchpad can show its icon and start it. Needs COM.
std::wstring PackagedShortcut(const std::wstring& appId) {
    PIDLIST_ABSOLUTE pidl = nullptr;
    if (FAILED(SHParseDisplayName((L"shell:AppsFolder\\" + appId).c_str(), nullptr, &pidl, 0, nullptr)) || !pidl) return {};
    std::wstring name, result;
    IShellItem* item = nullptr;
    if (SUCCEEDED(SHCreateItemFromIDList(pidl, IID_PPV_ARGS(&item))) && item) {
        PWSTR display = nullptr;
        if (SUCCEEDED(item->GetDisplayName(SIGDN_NORMALDISPLAY, &display)) && display) name = display;
        CoTaskMemFree(display);
        item->Release();
    }
    if (name.empty()) name = appId.substr(0, appId.find(L'!'));
    for (auto& c : name)
        if (c < 32 || wcschr(L"\\/:*?\"<>|", c)) c = L'_';
    const auto base = KnownFolder(FOLDERID_LocalAppData);
    if (!base.empty() && !name.empty()) {
        const auto directory = std::filesystem::path(base) / L"Lume" / L"start-pins";
        std::error_code error;
        std::filesystem::create_directories(directory, error);
        const auto file = (directory / (name + L".lnk")).wstring();
        IShellLinkW* link = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link))) && link) {
            IPersistFile* persist = nullptr;
            if (SUCCEEDED(link->SetIDList(pidl)) && SUCCEEDED(link->QueryInterface(IID_PPV_ARGS(&persist))) && persist) {
                if (SUCCEEDED(persist->Save(file.c_str(), TRUE))) result = file;
                persist->Release();
            }
            link->Release();
        }
    }
    CoTaskMemFree(pidl);
    return result;
}
std::vector<std::string> LoadStartPinned() {
    std::vector<std::string> paths;
    wchar_t temp[MAX_PATH + 2]{};
    if (!GetTempPathW(MAX_PATH, temp)) return paths;
    wchar_t system[MAX_PATH]{};
    if (!GetSystemDirectoryW(system, MAX_PATH)) return paths;
    const std::wstring shell = std::wstring(system) + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
    const std::wstring base = std::wstring(temp) + L"lume-start-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                              std::to_wstring(GetTickCount64());
    // Windows 11 writes the pinned list as JSON; Windows 10 only knows XML.
    for (const auto* extension : {L".json", L".xml"}) {
        const std::wstring file = base + extension;
        std::wstring quoted = file;
        for (std::size_t at = quoted.find(L'\''); at != std::wstring::npos; at = quoted.find(L'\'', at + 2)) quoted.insert(at, 1, L'\'');
        std::wstring command = L"\"" + shell + L"\" -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command \"Export-StartLayout -Path '" +
                               quoted + L"'\"";
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION process{};
        if (!CreateProcessW(shell.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process))
            continue;
        if (WaitForSingleObject(process.hProcess, 30000) != WAIT_OBJECT_0) TerminateProcess(process.hProcess, 1);
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        std::vector<std::string> links, ids, packaged;
        if (FileExists(file)) {
            const auto text = ReadText(file);
            if (std::wstring(extension) == L".json") {
                const auto json = nlohmann::json::parse(text, nullptr, false);
                if (!json.is_discarded()) CollectJson(json, links, ids, packaged);
            } else {
                CollectXml(text, "DesktopApplicationLinkPath", links);
                CollectXml(text, "DesktopApplicationID", ids);
                CollectXml(text, "AppUserModelID", packaged);
            }
            DeleteFileW(file.c_str());
        }
        std::set<std::string> keys;
        const auto add = [&](const std::wstring& candidate) {
            if (candidate.empty() || !FileExists(candidate)) return;
            if (const auto normalized = organizer::NormalizeLocalPath(OrganizerUtf8(candidate)))
                if (keys.insert(PathKey(*normalized)).second) paths.push_back(*normalized);
        };
        for (const auto& link : links) add(ExpandVariables(OrganizerWide(link)));
        for (const auto& id : ids) add(ResolveDesktopId(ExpandVariables(OrganizerWide(id))));
        if (!packaged.empty()) {
            const bool comReady = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED));
            for (const auto& id : packaged) add(PackagedShortcut(OrganizerWide(id)));
            if (comReady) CoUninitialize();
        }
        if (!paths.empty()) break;
    }
    return paths;
}
}  // namespace

std::vector<std::string> StartPinnedPaths() {
    std::lock_guard<std::mutex> lock(StartMutex());
    return StartList();
}

void RefreshStartPinned(HWND notify, UINT message) {
    if (StartRunning().exchange(true)) return;
    try {
        std::thread([notify, message] {
            auto paths = LoadStartPinned();
            bool changed = false;
            {
                std::lock_guard<std::mutex> lock(StartMutex());
                changed = paths != StartList();
                if (changed) StartList() = std::move(paths);
            }
            StartRunning().store(false);
            if (changed && notify) PostMessageW(notify, message, 0, 0);
        }).detach();
    } catch (...) {
        StartRunning().store(false);
    }
}

std::vector<std::string> LaunchpadSources() {
    auto paths = DesktopPaths();
    for (auto& path : StartPinnedPaths()) paths.push_back(std::move(path));
    return paths;
}

}  // namespace lume::platform::windows::dock_sources
