#pragma once
#include "core/dock/dock_model.h"
#include "platform/windows/widget_ui/widget_canvas.h"
#include <windows.h>
#include <memory>
#include <string>
#include <vector>

namespace lume::platform::windows::dock_sources {
// Case-insensitive path identity and NFKC lowercase search keys.
std::string PathKey(std::string_view);
std::string SearchKey(std::string_view);
// Files and folders on the user and public desktops, excluding hidden and
// system entries such as desktop.ini. Paths are normalized UTF-8.
std::vector<std::string> DesktopPaths();
// The program a shortcut starts, or the path itself for anything else.
std::string ShortcutTarget(const std::string& path);
// Programs with a taskbar-style window (visible, unowned, not a tool window,
// not cloaked), excluding this process and Explorer's shell windows.
std::vector<dock::RunningApp> RunningApps();
// Restores and focuses the program's windows; a program already in front is
// minimized, and one with several windows cycles to the next. Returns false
// when the program has no window (the caller starts it instead).
bool ActivateProgram(const std::string& executable);
bool CloseProgram(const std::string& executable);
// Taskbar-style windows in first-seen order, each marked minimized or not.
std::vector<dock::ProgramWindow> ProgramWindows();
std::vector<dock::ProgramWindow> ProgramWindowsFor(const std::string& executable);
// Restores and focuses a window; a window already in front is minimized.
bool ActivateWindow(std::uint64_t handle);
// Selecting a preview always restores/focuses; it never toggles minimization.
bool FocusWindow(std::uint64_t handle);
// True when `path` is the Recycle Bin, or a shortcut to it.
bool IsRecycleBin(const std::string& path);
// Moves files and folders to the Recycle Bin with the shell's own progress
// and confirmation behaviour. Returns false when nothing was recycled.
bool Recycle(HWND owner, const std::vector<std::string>& paths);
// Registers the desktop folders for shell change notifications to `window`.
ULONG WatchDesktop(HWND window, UINT message);
void StopWatching(ULONG registration);
// A notification-area icon. `right` marks the ones that sit beside the control
// center (Bluetooth, USB, Realtek audio manager, NVIDIA settings). `iconId`
// changes whenever the program swaps its picture.
struct TrayIcon {
    std::string key, name, executable, iconId;
    bool right = false;
    std::shared_ptr<const WidgetBitmap> bitmap;
};
// Visible and overflow tray icons (Explorer's own volume/network/battery icons
// and Lume's own are left out). Right-block icons come last, in a fixed order.
std::vector<TrayIcon> TrayIcons();
// Clicks the icon's tray button as the pointer would; false when it is gone.
bool ClickTrayIcon(const std::string& key, bool right);
// Clicks a tray icon of that program, for one that lives in the tray with no
// window to activate (a player closed to the tray); false when it has none.
bool ClickTrayIconOf(const std::string& executable, bool right);
// Desktop shortcuts pinned to the Windows Start menu, as last read by
// RefreshStartPinned (empty until the first read finishes).
std::vector<std::string> StartPinnedPaths();
// Re-reads the Start menu pins on a worker thread; posts `message` to `notify`
// when the list changed.
void RefreshStartPinned(HWND notify, UINT message);
// What the launchpad lists besides added items: desktop entries and Start pins.
std::vector<std::string> LaunchpadSources();
}  // namespace lume::platform::windows::dock_sources
