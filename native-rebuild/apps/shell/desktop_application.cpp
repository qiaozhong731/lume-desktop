#include "apps/shell/desktop_application.h"
#include "apps/shell/desktop_service_lifecycle.h"
#include "platform/windows/text_util.h"
#include "platform/windows/lx_sync_folder.h"
#include "platform/windows/lume_window_ids.h"
#include "platform/windows/ui_stall_trace.h"
#include "apps/shell/calendar_session.h"
#include "platform/windows/music_desktop_controls.h"
#include "platform/windows/calendar/todo_sheet_window.h"
#include "platform/windows/control_center/control_center_window.h"
#include "core/todo/todo_time.h"
#include "apps/shell/performance_session.h"
#include "apps/shell/spectrum_session.h"
#include "apps/shell/resource_snapshot.h"
#include "apps/shell/almanac_session.h"
#include "apps/shell/today_todo_session.h"
#include "apps/shell/weather_session.h"
#include "platform/windows/weather/weather_view.h"
#include "apps/shell/organizer_session.h"
#include "apps/shell/desktop_icons_session.h"
#include "apps/shell/taskbar_session.h"
#include "apps/shell/minimize_animation_session.h"
#include "apps/shell/music_preferences_session.h"
#include "apps/shell/music_library_coordinator.h"
#include "apps/shell/notes_session.h"
#include "core/settings/json_settings_codec.h"
#include "core/settings/settings_store.h"
#include "apps/shell/diagnostic_operations.h"
#include "apps/shell/diagnostic_job_session.h"
#include "apps/shell/self_check.h"
#include "core/application_settings/application_settings.h"
#include "platform/windows/diagnostics/runtime_log.h"
#include "apps/shell/island_adapter.h"
#include "apps/shell/island_media_adapter.h"
#include "apps/shell/material_capture_permission.h"
#include "apps/shell/material_capture_permission_session.h"
#include "apps/shell/todo_board.h"
#include "apps/shell/external_lyrics.h"
#include "core/ui/clock_page_state.h"
#include "core/ui/system_feature_page_commands.h"
#include "core/ui/music_library_protocol.h"
#include "platform/windows/clock_runtime.h"
#include "platform/windows/local_settings_file_store.h"
#include "platform/windows/music_login_diagnosis.h"
#include "platform/windows/music_score_source.h"
#include "platform/windows/lx_sync_runner.h"
#include "apps/shell/music_page_session.h"
#include "apps/shell/bilibili_account_session.h"
#include "core/ui/bilibili_account_protocol.h"
#include "platform/windows/music/music_mv_window.h"
#include "platform/windows/clipboard/clipboard_history.h"
#include "platform/windows/webview_page_window.h"
#include "platform/windows/reminder/local_reminder_runtime.h"
#include "platform/windows/shell_activation.h"
#include "platform/windows/music_system_fonts.h"
#include "platform/windows/widget_ui/desktop_level.h"
#include <objbase.h>
#include <algorithm>
#include <filesystem>
#include <deque>
#include <set>
#include <map>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iterator>
#include <optional>
#include <thread>
#include <shellapi.h>
#include <shlobj.h>
#include <utility>
#include <type_traits>

namespace lume::shell {
using namespace platform::windows;
namespace {
using lume::text::Utf8;
using lume::text::Wide;
TaskbarPaths TaskbarConfiguration(const DesktopApplicationOptions& options) {
    auto paths=options.taskbarPaths;
    if(options.verification)paths.allowSystemEffects=false;
    return paths;
}
MinimizeAnimationScope AnimationScope(const DesktopApplicationOptions& options) {
    if(!options.verification)return {};
    auto scope=options.verificationMinimizeScope;
    // An omitted verification fixture must never install desktop-wide hooks.
    if(!scope.threadId){scope.threadId=GetCurrentThreadId();scope.processId=GetCurrentProcessId();}
    return scope;
}
WallpaperSessionOptions WallpaperOptions(const DesktopApplicationOptions& options,bool balancedMode,
    bool dynamicWallpaper,
    std::function<void(std::string,std::string)> downloaded,
    std::function<void(std::string,std::string,std::function<void(std::string)>)> authorize) {
    auto wallpaper=options.wallpaperOptions;
    wallpaper.verification=options.verification;
    wallpaper.balancedMode=balancedMode;
    wallpaper.dynamicWallpaper=dynamicWallpaper;
    if(!wallpaper.downloadCompleted)wallpaper.downloadCompleted=std::move(downloaded);
    if(!options.verification)wallpaper.authorizeDownload=std::move(authorize);
    return wallpaper;
}
ApplicationSettingsOptions SettingsOptions(const DesktopApplicationOptions& options) {
    auto settings=options.applicationSettings;settings.verification=options.verification;return settings;
}
AccountSessionOptions AccountOptions(const DesktopApplicationOptions& options) {
    auto account=options.accountOptions;account.verification=options.verification;return account;
}
MusicSessionOptions MusicOptions(const DesktopApplicationOptions& options,
                                 std::function<void()> wake) {
    auto music = options.music;
    if (!music.wake) music.wake = std::move(wake);
    return music;
}
MusicProviderAccountOptions MusicAccountOptions(const DesktopApplicationOptions& options,
                                                std::function<void()> wake) {
    auto accounts = options.musicAccounts;
    accounts.verification = options.verification;
    accounts.wake = std::move(wake);
    return accounts;
}
MusicBackgroundSessionOptions MusicBackgroundOptions(const DesktopApplicationOptions& options,
                                                      std::function<void()> wake) {
    auto background = options.musicBackground;
    background.verification = options.verification;
    background.initiallyVisible = false;
    background.wake = std::move(wake);
    if(background.wallpaperLibraryRoot.empty())background.wallpaperLibraryRoot=options.wallpaperOptions.root;
    return background;
}
MusicMvSessionOptions MusicMvOptions(const DesktopApplicationOptions& options, std::function<void()> wake) {
    MusicMvSessionOptions mv;
    mv.verification = options.verification;
    mv.wake = std::move(wake);
    // Verification runs never touch the network; tests inject their own transport.
    return mv;
}
MusicFontAssetSessionOptions MusicFontOptions(const DesktopApplicationOptions& options,                                             std::function<std::vector<std::string>()> selected) {
    auto fonts=options.musicFonts;
    fonts.verification=options.verification;
    if(!fonts.selectedFamilies)fonts.selectedFamilies=std::move(selected);
    return fonts;
}
UpdateNotificationOptions UpdateOptions(const DesktopApplicationOptions& options,
                                       UpdateNotificationSession::RequestCheck check,
                                       std::function<bool(const update_notification::Notice&)> show) {
    auto notifications=options.updateNotification;notifications.verification=options.verification;
    // Only an explicitly injected update transport may drive a verification schedule.
    if(options.verification&&options.applicationSettings.testPorts.updates&&!notifications.testPorts.requestCheck)
        notifications.testPorts.requestCheck=std::move(check);
    if(!notifications.showInApp)notifications.showInApp=std::move(show);
    return notifications;
}
}
struct DesktopApplication::State {
    void DrainMaterialCapturePermission() {
        const auto result=materialPermission.Drain();
        if(exiting||!result)return;
        if(result->native)DispatchNativeMaterial(*result->native,true);
        else Dispatch(result->command,true,result->target);
    }
    void DispatchNativeMaterial(NativeMaterialRequest request,bool permissionChecked=false){
        if(exiting)return;
        if(!permissionChecked&&materialPermission.Defer(request,thread,options.verification))return;
        if(request.target==NativeMaterialTarget::Note){
            if(const auto message=notes.HandleMaterialSelection(request))Post(*message);
        } else if(request.target==NativeMaterialTarget::MusicDesktop){
            if(const auto message=musicDesktop.HandleMaterialSelection(request))Post(*message);
        }
        Wake();
    }
    // The calendar's todo form, opened from the island below the capsule. It
    // writes through the shared TodoSession, so every todo view refreshes.
    void OpenIslandTodoEditor(const std::string& id,calendar::Date day){
        if(exiting||!todos)return;
        if(islandEditor.IsOpen()){SetForegroundWindow(islandEditor.Handle());return;}
        const auto snapshot=todos->Read();
        if(!snapshot.writable)return;
        const auto& time=todos->Time();const auto now=WindowsLocalTime::NowMillis();
        todo::Command seed;seed.scope=snapshot.scope;std::optional<todo::TaskView> existing;
        if(!id.empty()){
            const auto found=std::find_if(snapshot.tasks.begin(),snapshot.tasks.end(),[&](const auto& t){return t.id==id&&!t.deletedAt;});
            if(found==snapshot.tasks.end())return;
            existing=*found;seed.id=found->id;seed.type=todo::CommandType::Update;
        } else {
            seed.patch.schedule=todo::DefaultSchedule(day,now,time);
            if(!seed.patch.schedule)return;
        }
        const HWND owner=dynamicIsland.Handle();
        const unsigned dpi=owner?GetDpiForWindow(owner):GetDpiForSystem();
        MONITORINFO monitor{sizeof(monitor)};
        if(!GetMonitorInfoW(MonitorFromPoint({0,0},MONITOR_DEFAULTTOPRIMARY),&monitor))return;
        const auto work=monitor.rcWork;
        const int width=std::min<int>(work.right-work.left,MulDiv(480,static_cast<int>(dpi),96));
        const int height=std::min<int>(work.bottom-work.top,MulDiv(560,static_cast<int>(dpi),96));
        // Below the island, but never past the bottom of a short work area.
        const int left=work.left+(work.right-work.left-width)/2,
                  top=std::max<int>(work.top,std::min<int>(work.top+MulDiv(64,static_cast<int>(dpi),96),work.bottom-height));
        calendar::Preferences appearance;appearance.material=calendar::Material::FrostedGlass;
        islandEditor.Open(instance,owner,RECT{left,top,left+width,top+height},dpi,appearance,time,seed,now,existing,
            [this](const todo::Command& command){
                todo::CommandResult result;result.error=todo::Error::ReadOnly;
                if(exiting||!todos)return result;
                return todos->Dispatch(command);
            },{},WindowsLocalTime::NowMillis);
    }
    // Music from another player, for its minimized window in the Dock.
    std::optional<NowPlaying> NowPlayingCover() {
        const auto media=systemMedia.Snapshot();
        if(!media||media->app.empty()||media->artwork.empty())return std::nullopt;
        if(media->artwork!=dockCoverKey){dockCoverKey=media->artwork;dockCover=platform::windows::DecodeMediaArtwork(dockCoverKey);}
        if(!dockCover)return std::nullopt;
        return NowPlaying{media->app,dockCover};
    }
    DynamicIslandSessionOptions IslandOptions() {
        DynamicIslandSessionOptions value;
        value.preferencesPath=options.dynamicIslandPreferencesPath;
        value.notify=[this](const std::wstring& message){if(!exiting){Post(message);Wake();}};
        value.control=[this](dynamic_island::Action action,const dynamic_island::Media& media){
            const auto snapshot=music.Snapshot();
            if(exiting||!snapshot.current||snapshot.session!=media.session||snapshot.current->id!=media.id)return;
            ui::MusicPageCommand command;command.session=media.session;command.id=media.id;
            command.action=action==dynamic_island::Action::Previous?ui::MusicAction::Previous:
                action==dynamic_island::Action::Next?ui::MusicAction::Next:ui::MusicAction::Toggle;
            musicCommands.push_back(command);Wake();
        };
        if(!options.verification) {
            value.externalMedia=[this]{
                auto media=systemMedia.Snapshot();
                if(media)externalLyrics.Apply(*media);
                else externalLyrics.Clear();
                return media;
            };
            value.externalControl=[this](dynamic_island::Action action){systemMedia.Control(action);};
            value.externalSetPlaying=[this](bool playing){systemMedia.SetPlaying(playing);};
        }
        value.openSettings=[this]{Open(ManagerPage::DynamicIsland);};
        // 本 fork：音乐卡上的拖动进度 / 音量 / 钉住。
        // 命令都走 musicCommands，与页面上的同一套动作汇合，播放器只有一处状态。
        value.musicSeekTo=[this](double seconds){
            const auto snapshot=music.Snapshot();
            if(exiting||!snapshot.current)return;
            if(!(seconds>=0.0))return;
            ui::MusicPageCommand command;command.session=snapshot.session;
            command.id=snapshot.current->id;
            command.action=ui::MusicAction::Seek;
            command.position=seconds;
            musicCommands.push_back(command);Wake();
        };
        value.musicSetVolume=[this](double volume){
            const auto snapshot=music.Snapshot();
            if(exiting||!(volume>=0.0)||!(volume<=1.0))return;
            ui::MusicPageCommand command;command.session=snapshot.session;
            command.action=ui::MusicAction::SetVolume;
            command.volume=volume;
            musicCommands.push_back(command);Wake();
        };
        // 本 fork：常驻图钉由岛会话自持并持久化到显示偏好（dynamic-island-preferences-display.json），
        // 宿主不再经手，重启后恢复上次的选择。
        value.musicVolume=[this]{
            const auto snapshot=music.Snapshot();
            return snapshot.volume;
        };
        value.musicMuted=[this]{
            const auto snapshot=music.Snapshot();
            return snapshot.muted;
        };
        // 本 fork 新增：架子卡片的数据。只把已经压成一行的文本交给会话，
        // 剪贴板本身只在宿主线程里读。
        value.shelfRows=[this]{
            std::vector<platform::windows::IslandShelfRow> rows;
            for(const auto& entry:clipboardHistory.Rows()){
                platform::windows::IslandShelfRow row;
                row.id=entry.id;
                row.line=platform::windows::clipboard::ToLine(entry.text,60);
                row.pinned=entry.pinned;
                rows.push_back(std::move(row));
            }
            return rows;
        };
        value.shelfCopy=[this](std::uint64_t id){
            for(const auto& entry:clipboardHistory.Rows()){
                if(entry.id!=id)continue;
                platform::windows::clipboard::CopyToClipboard(entry.text);
                return;
            }
        };
        // 本 fork：清空剪贴板历史（卡片上的「清空」）。
        value.shelfClear=[this]{
            clipboardHistory.Clear();
            if(clipboardWriter)clipboardWriter->Schedule();
            PostCurrentState();
        };
        // 本 fork：切换置顶。钉住的行不会被滚动上限挤掉，重启后也还在。
        value.shelfPin=[this](std::uint64_t id){
            if(!clipboardHistory.TogglePin(id))return;
            if(clipboardWriter)clipboardWriter->Schedule();
            PostCurrentState();
        };
        // 本 fork：删除单条。
        value.shelfRemove=[this](std::uint64_t id){
            if(!clipboardHistory.Remove(id))return;
            if(clipboardWriter)clipboardWriter->Schedule();
            PostCurrentState();
        };
        value.previewWallpaper=[] {
            wchar_t executable[32768]{};
            const auto length=GetModuleFileNameW(nullptr,executable,32768);
            if(!length||length>=32768)return std::wstring{};
            return (std::filesystem::path(executable).parent_path()/L"ui/assets/island-preview/forest.jpg").wstring();
        };
        // Same store as the calendar and today todo widgets: reads go to it on
        // demand and toggles dispatch through it, so every view stays in sync.
        value.todos.forDay=[this](calendar::Date day){return exiting?std::vector<platform::windows::IslandTodo>{}:islandTodos.ForDay(day);};
        value.todos.find=[this](const std::string& id)->std::optional<platform::windows::IslandTodo>{if(exiting)return std::nullopt;return islandTodos.Find(id);};
        value.todos.hasTodos=[this](calendar::Date day){return !exiting&&islandTodos.HasTodos(day);};
        value.todos.toggle=[this](const platform::windows::IslandTodo& row){if(!exiting)islandTodos.Toggle(row);};
        value.todos.openCalendar=[this]{if(!exiting)Open(ManagerPage::Calendar);};
        value.todos.openTask=[this](const std::string& id){if(!exiting&&!calendar.OpenTodo(id))Open(ManagerPage::Calendar);};
        value.todos.writable=[this]{return !exiting&&todos&&todos->Read().writable;};
        value.todos.edit=[this](const std::string& id,calendar::Date day){OpenIslandTodoEditor(id,day);};
        value.todos.remove=[this](const platform::windows::IslandTodo& row){if(!exiting)islandTodos.Remove(row);};
        // Weather page: a bounded projection of the weather component's current
        // reading. Reads are on demand, so the island adds no fetching of its own.
        value.weather=[this]{return exiting?dynamic_island::Weather{}:IslandWeather(weather.Reading());};
        value.weatherUpdatedAt=[this]{
            const auto reading=weather.Reading();
            if(exiting||!reading.snapshot)return std::uint64_t{0};
            const auto& data=*reading.snapshot;const auto observed=std::min(data.updatedAt,data.validAt);
            return observed>0?static_cast<std::uint64_t>(observed):std::uint64_t{0};
        };
        value.openWeatherSettings=[this]{if(!exiting)Open(ManagerPage::Weather);};
        value.openPerformanceSettings=[this]{if(!exiting)Open(ManagerPage::Performance);};
        value.weatherActive=[this](bool active){weather.SetSharedConsumer(active);};
        return value;
    }
    State(HINSTANCE instance,DesktopApplicationOptions options):instance(instance),options(std::move(options)),
        diagnostics(diagnostics::FeatureEnabled ? this->options.diagnosticsPath : std::string{}),
        preferences(store.Load(this->options.clockPreferencesPath)),
        clockRuntime(instance,[this](clock::Action action){ClockAction(action);}),
        clock(preferences.clock,clockRuntime,[this](const settings::ClockSettings& value){
            auto next=preferences;next.clock=value;
            if(!store.Save(this->options.clockPreferencesPath,next))return false;
            preferences=std::move(next);return true;
        }),todos(std::make_shared<TodoSession>(this->options.calendarPreferencesPath)),
        calendar(instance,this->options.calendarPreferencesPath,
            [this](const std::wstring& message,bool attention){Post(message);if(remindersStarted)reminders.UpdateAppearance(Appearance());if(attention)Open(ManagerPage::Calendar);Wake();},
            [this]{Open(ManagerPage::Calendar);},todos),
        todayTodo(instance,this->options.todayTodoPreferencesPath,
            Notifier(),
            [this]{Open(ManagerPage::TodayTodo);},todos->Port()),
        performance(instance,this->options.performancePreferencesPath,
            Notifier(ManagerPage::Performance),
            [this]{Open(ManagerPage::Performance);}),
        spectrum(instance,this->options.spectrumPreferencesPath,
            Notifier(ManagerPage::Spectrum),
            [this]{Open(ManagerPage::Spectrum);}),
        almanac(instance,this->options.almanacPreferencesPath,
            Notifier(ManagerPage::Almanac),
            [this]{Open(ManagerPage::Almanac);}),
        weather(instance,this->options.weatherPreferencesPath,
            [this](const std::wstring& message,bool attention){Post(message);if(attention)Open(ManagerPage::Weather);dynamicIsland.RefreshWeather();Wake();},
            [this]{Open(ManagerPage::Weather);}),
        organizer(instance,this->options.organizerPreferencesPath,
            Notifier(ManagerPage::Organizer),
            [this]{Open(ManagerPage::Organizer);},nullptr,{},{},!this->options.verification),
        radial(instance,[this]{auto value=this->options.radial;value.verification=this->options.verification;return value;}(),
            Notifier(ManagerPage::Radial),
            [this](bool shortcut){radialShortcutSettings=shortcut;Open(ManagerPage::Radial);}),
        dock(instance,[this]{auto value=this->options.dock;value.verification=this->options.verification;
                if(!value.nowPlaying)value.nowPlaying=[this]{return NowPlayingCover();};return value;}(),
            Notifier(ManagerPage::Dock),
            [this]{Open(ManagerPage::Home);},[this]{Open(ManagerPage::Dock);},[this]{return visible;}),
        systemMedia(),
        dynamicIsland(instance, IslandOptions()),
        // 本 fork：剪贴板历史落盘位置。构造时 options 已就绪。
        clipboardPath(ClipboardPath()),
        desktopIcons(instance,this->options.desktopIconsPreferencesPath,
            Notifier(ManagerPage::Icons),
            nullptr,this->options.verification&&this->options.verificationDesktopIcons?
                this->options.verificationDesktopIcons:FindDesktopIconsTargets),
        taskbar(instance,TaskbarConfiguration(this->options),
            Notifier(ManagerPage::Taskbar),
            nullptr,this->options.verification?this->options.verificationTaskbar:TaskbarRuntime::PortFactory{}),
        minimize(instance,this->options.minimizePreferencesPath,
            Notifier(ManagerPage::MinimizeAnimation),
            nullptr,AnimationScope(this->options)),
        applicationSettings(instance,SettingsOptions(this->options),
            [this](const std::wstring& message){
                if(!applicationSettings.HasWork())window.SetInterfaceScale(applicationSettings.Preferences().interfaceScale);
                Post(message);
                if(!exiting){dynamicIsland.SetEnglish(applicationSettings.Preferences().language=="en");lume::platform::windows::TodoSheetWindow::SetEnglish(applicationSettings.Preferences().language=="en");lume::platform::windows::ControlCenterWindow::SetEnglish(applicationSettings.Preferences().language=="en");updateNotifications.SetLanguage(applicationSettings.Preferences().language=="en");updateNotifications.Wake();Wake();}
            },
            [this](bool balanced){return wallpaper.SetBalancedMode(balanced);}),
        wallpaper(instance,WallpaperOptions(this->options,applicationSettings.BalancedMode(),applicationSettings.DynamicWallpaper(),
            [this](std::string id,std::string source){if(!exiting)account.RecordWallpaperDownload(std::move(id),std::move(source));},
            [this](std::string id,std::string source,std::function<void(std::string)> completed){
                if(exiting){completed("WALLPAPER_CANCELLED");return;}
                account.AuthorizeWallpaperDownload(std::move(id),std::move(source),std::move(completed));}),
            Poster()),
        musicBackground(MusicBackgroundOptions(this->options,[this]{Wake();}),files),
        account(instance,AccountOptions(this->options),
            Poster()),
        music(PlaybackOptions()),
        musicAccounts(MusicAccountOptions(this->options,[this]{Wake();})),
        musicOnline(OnlineOptions()),
        musicLibrary(LibraryOptions()),
        musicDesktop(instance,DesktopMusicOptions(),
            [this](const ui::MusicPageCommand& command){
                const auto current=music.Snapshot();
                if(exiting||command.session!=current.session||!current.current||command.id!=current.current->id)return;
                musicCommands.push_back(command);Wake();
            },[this]{Open(ManagerPage::MusicDesktop);},
            // 本 fork 新增：双击组件封面打开/收起桌面歌词卡片。
            [this]{ToggleMusicPage();}),
        notes(instance,NotesSessionOptions{this->options.notesPath,this->options.notesWidgetPath,this->options.verification,nullptr,
            Poster()}),
        musicPreferences(std::filesystem::u8path(this->options.musicPreferencesPath),files),
        musicFonts(MusicFontOptions(this->options,[this]{return SelectedFontFamilies();})),
        // 本 fork 新增：桌面歌词大卡片。四个回调分别处理播放命令、偏好、
        // 背景和打开设置页；卡片与管理器窗口共用同一队列和 revision。
        musicPage(instance,MusicPageSessionOptions{this->options.musicPagePath,this->options.verification,&files},
            [this](const ui::MusicPageCommand& command){
                const auto current=music.Snapshot();
                if(exiting||command.session!=current.session||!current.current||command.id!=current.current->id)return;
                musicCommands.push_back(command);Wake();
            },
            [this](const ui::MusicPreferencesCommand& command){
                if(exiting)return;
                const auto reply=musicPreferences.HandlePage(command);
                Post(reply);
                if(musicPage.IsOpen()){
                    // 记为已送达，否则下一个 tick 会看到差异又把同一帧发一遍。
                    musicPagePreferencesSent=reply;
                    musicPage.Post(reply);
                }
                Wake();
            },
            [this](const ui::MusicBackgroundCommand& command){
                if(exiting)return;
                if(musicPage.IsOpen())musicBackground.SetVisible(true);
                const auto reply=musicBackground.HandlePage(command,musicPage.IsOpen()?musicPage.Handle():window.Handle());
                Post(reply);
                if(musicPage.IsOpen()){
                    musicPageBackgroundSent=reply;
                    musicPage.Post(reply);
                }
                Wake();
            },
            [this]{if(!exiting)Open(ManagerPage::Music);},
            [this]{PushMusicPage();},
            [this](const ui::BilibiliAccountCommand& command){HandleBilibiliAccount(command);},
            [this](const ui::MusicMvCommand& command){HandleMusicMv(command);}),
        updateNotifications(instance,UpdateOptions(this->options,[this](bool manual){return RequestUpdate(manual);},
            [this](const update_notification::Notice& notice){return PresentUpdate(notice);}),
            [this](bool manual){return RequestUpdate(manual);},[this]{Wake();}),
        reminders(instance,files,todos->BaseDirectory().empty()?std::string{}:todos->BaseDirectory()+"/local/reminder-ledger.json",
            LocalReminderPorts{[this]{return todos->Read();},&todos->Time(),WindowsLocalTime::NowMillis,
                [this]{todos->RefreshTime();},[this](const std::string& id){return !exiting&&calendar.OpenTodo(id);},
                [this]{ReminderStatus();Wake();},
                this->options.verification ? this->options.verificationReminderAllowed : std::function<bool()>{},
                // With the dynamic island on, reminders appear in it instead of the popup.
                [this](const ReminderNotice& notice){return !exiting&&dynamicIsland.ShowNotice(notice.taskId,notice.title,notice.time);}}) {
        applicationSettings.SetUpdateObserver([this](bool manual,const application_settings::ManifestResult& result){
            if(exiting)return;
            updateNotifications.SetLanguage(applicationSettings.Preferences().language=="en");
            updateNotifications.OnCheckCompleted(manual,result);
        });
        todos->SetChanged([this]{
            if(exiting)return;
            islandTodos.Changed();
            calendar.RefreshTodos();todayTodo.Refresh();dynamicIsland.RefreshTodos();
            if(remindersStarted)reminders.Refresh();
            if(ready&&visible)Post(todoBoard.State());
        });
        window.ConfigureWallpaper(
            [this](const ui::WallpaperPageCommand& command){
                if(exiting)return;
                if(command.action==ui::WallpaperAction::Stats||command.action==ui::WallpaperAction::Like||
                    command.action==ui::WallpaperAction::EndStats) {
                    if(command.action!=ui::WallpaperAction::EndStats&&!wallpaper.IsOfficialId(command.id)) {
                        account.HandleWallpaper({ui::WallpaperAction::EndStats});return;
                    }
                    account.HandleWallpaper(command);
                }
                else wallpaper.HandlePage(command,window.Handle());
            },
            wallpaper.MediaDirectory(),
            [this](std::vector<std::wstring> paths){wallpaper.HandleDroppedFiles(std::move(paths));});
        window.ConfigureMusicDrop([this](std::vector<std::wstring> paths){
            if(!this->options.musicLibrary.root.empty()) {
                if(!musicLibrary.Import(std::move(paths)))musicLibraryCoordinator.Failure("busy");
            }
            else if(this->options.verification)music.ImportLocalFiles(std::move(paths));
        });
        window.ConfigureMusicFonts(musicFonts.AssetDirectory().wstring(),
            [this](std::wstring_view filename){return musicFonts.AssetSize(filename);});
        window.SetInterfaceScale(applicationSettings.Preferences().interfaceScale);
        window.ConfigureThreadWake(lume::window_ids::ShellWakeMessage,[this]{DrainPendingWork();});
        window.ConfigureApplicationCommands([this](std::wstring_view message){
            if(exiting)return;
            if(const auto report=ParseDiagnosticReportCommand(message)) {
                if(report->action=="open-logs")OpenLogFolder();
                else if(report->action=="copy")StartDiagnosticJob(DiagnosticJob::Copy,report->note);
                else if(report->action=="self-check")StartDiagnosticJob(DiagnosticJob::Check,{});
                else StartDiagnosticJob(DiagnosticJob::Report,report->note);
                return;
            }
            if(const auto diagnosticsAction=diagnostics::ParseCommand(message)) {
                if(!diagnostics::FeatureEnabled)return;
                if(*diagnosticsAction==diagnostics::Action::Clear)diagnosticOperations.Clear();
                PostDiagnosticsState();
            } else if(const auto command=ui::ParseApplicationSettingsPageJson(message)) {
                if(command->action==ui::ApplicationSettingsAction::PreviewInterfaceScale) {
                    window.SetInterfaceScale(command->scalePercent);
                    return;
                }
                if(command->action==ui::ApplicationSettingsAction::CheckUpdate&&updateNotifications.RequestManual()) {
                    if(!exiting)Post(applicationSettings.State());
                } else if(const auto reply=applicationSettings.HandlePage(*command,window.Handle()))Post(*reply);
            } else if(const auto accountCommand=ui::ParseAccountPageJson(message))account.HandlePage(*accountCommand,window.Handle());
            else if(const auto notificationReply=dynamicIsland.HandleNotifications(message))Post(*notificationReply);
            else if(const auto boardReply=todoBoard.Handle(message))Post(*boardReply);
            else if(const auto providerCommand=ParseMusicProviderAccountCommand(message)) {
                Post(musicAccounts.HandlePage(*providerCommand));
                musicOnline.AccountsChanged();
            }
            else if(const auto onlineCommand=ParseMusicOnlineCommand(message)) {
                Post(musicOnline.HandlePage(*onlineCommand));
            }
            else if(const auto libraryCommand=ui::ParseMusicLibraryCommand(message)) {
                platform::windows::diag::Log("music-library",
                    std::string("library command from webview: ") + libraryCommand->action +
                    " visible=" + (libraryCommand->action=="visibility" && libraryCommand->visible ? "true" : "false"));
                musicLibraryCoordinator.Command(*libraryCommand);
            }
            else if(const auto replies=NotesReply(message)) {
                for(const auto& reply:*replies)Post(reply);
            }
            else if(const auto reply=musicDesktop.HandleMessage(std::wstring(message))) {
                Post(*reply);
            }
            else if(const auto componentReply=musicPage.HandleComponentMessage(std::wstring(message))) {
                Post(*componentReply);ApplyMusicComponentVisibility();
            }
            else if(const auto pageReply=musicPage.HandleMessage(std::wstring(message))) {
                Post(*pageReply);
            }
            else if(const auto systemFontsReply=music::fonts::HandleMusicSystemFonts(message)) {
                Post(*systemFontsReply);
            }
            else if(const auto fontReply=musicFonts.HandleMessage(message,window.Handle())) {
                Post(*fontReply);
            }
            else if(const auto backgroundCommand=ui::ParseMusicBackgroundPageJson(message)) {
                Post(musicBackground.HandlePage(*backgroundCommand,window.Handle()));
            }
            else if(ui::BilibiliAccountCommand biliCommand; ui::ParseBilibiliAccountCommand(message,biliCommand)) {
                HandleBilibiliAccount(biliCommand);
            }
            else if(ui::MusicMvCommand mvCommand; ui::ParseMusicMvCommand(message,mvCommand)) {
                // 主窗口和音乐卡片是两张页面，MV 命令都汇到这里执行。
                HandleMusicMv(mvCommand);
            }
            else if(const auto preferencesCommand=ui::ParseMusicPreferencesPageJson(message)) {
                Post(musicPreferences.HandlePage(*preferencesCommand));
            } else if(const auto musicCommand=ui::ParseMusicPageJson(message)) {
                if(musicCommand->action==ui::MusicAction::Close ||
                   (musicCommand->action==ui::MusicAction::Visibility&&!musicCommand->flag)) {
                    platform::windows::diag::Log("music-library", "page close or visibility=false from webview");
                    musicAccounts.CancelActive();musicFonts.Cancel();
                    musicOnline.Cancel();
                    musicLibrary.SetVisible(false);
                    musicBackground.CancelActive();musicBackground.SetVisible(false);
                } else if(musicCommand->action==ui::MusicAction::Open ||
                          (musicCommand->action==ui::MusicAction::Visibility&&musicCommand->flag)) {
                    platform::windows::diag::Log("music-library", "page open or visibility=true from webview");
                    musicBackground.SetVisible(true);
                    musicLibrary.SetVisible(true);
                    Post(musicBackground.State());
                    // 音乐页刚打开（或从后台回来）时必须重推一次登录状态：
                    // 去重是按内容的，而这一帧往往在页面就绪之前就发过一遍了，
                    // 之后内容不再变化，行上就会一直写着「未登录」。
                    bilibiliSent.clear();
                    bilibiliPageReady=false;
                    PushBilibiliAccount();
                }
                musicCommands.push_back(*musicCommand);
                Wake();
            }
        });
        const MaterialSelectionHandler selectMaterial=[this](ui::PageCommand command,HWND source){Dispatch(command,false,source);};
        const NativeMaterialSelectionHandler selectNativeMaterial=[this](NativeMaterialRequest request){DispatchNativeMaterial(std::move(request));};
        notes.SetMaterialSelectionHandler(selectNativeMaterial);
        musicDesktop.SetMaterialSelectionHandler(selectNativeMaterial);
        calendar.SetMaterialSelectionHandler(selectMaterial);
        performance.SetMaterialSelectionHandler(selectMaterial);
        almanac.SetMaterialSelectionHandler(selectMaterial);
        weather.SetMaterialSelectionHandler(selectMaterial);
        todayTodo.SetMaterialSelectionHandler(selectMaterial);
        organizer.SetMaterialSelectionHandler(selectMaterial);
        dock.SetMaterialSelectionHandler(selectMaterial);
        dynamicIsland.SetMaterialSelectionHandler(selectMaterial);
        radial.SetMaterialSelectionHandler(selectMaterial);
        window.ConfigureVisibility([this](bool visible){
            if(!visible)materialPermission.Cancel();
            if(!visible)dynamicIsland.ReleasePreview();
            if(!visible){radial.CancelCapture();musicAccounts.CancelActive();musicOnline.Cancel();musicLibrary.SetVisible(false);musicFonts.Cancel();musicBackground.CancelActive();musicBackground.SetVisible(false);}
            if(visible && ready && !exiting) {PostCurrentState();updateNotifications.RetryPresentation();}
        });
        ConfigureServiceLifecycle();
    }
    MusicSessionOptions PlaybackOptions() {
        auto value=MusicOptions(options,[this]{Wake();});
        value.analysisActive=[this]{ return dynamicIsland.AnalysisActive(); };
        if(!value.resolveSource && !value.resolveAudioSource)value.resolveAudioSource=[this](const auto& track,auto quality,const auto& cancelled){
            return musicOnline.ResolveAudioSource(track,quality,cancelled);
        };
        if(!value.readOnlineLyrics)value.readOnlineLyrics=[this](const auto& track,const auto& cancelled){
            return musicOnline.LoadLyrics(track,cancelled);
        };
        return value;
    }
    std::optional<std::vector<std::wstring>> NotesReply(std::wstring_view message) {
        if(!options.notesVisible)return {};
        return notes.HandleMessage(std::wstring(message));
    }
    std::optional<std::wstring> RadialReply(ui::PageCommand command) {
        if(!options.radialVisible)return {};
        return radial.HandlePage(command);
    }
    MusicOnlineOptions OnlineOptions() {
        auto value=options.musicOnline;
        value.verification=options.verification;
        if(!value.acquire)value.acquire=[this](auto provider){return musicAccounts.AcquireCredentials(provider);};
        if(!value.current)value.current=[this](const auto& lease){return musicAccounts.IsCurrent(lease);};
        value.wake=[this]{Wake();};
        value.play=[this](std::vector<music::Track> tracks,std::string id,std::string action){
            if(action=="play")music.PlayTracks(std::move(tracks),std::move(id));
            else music.EnqueueTracks(std::move(tracks),action=="insertNext");
            Wake();
        };
        return value;
    }
    MusicLibraryWorkerOptions LibraryOptions() {
        auto value=options.musicLibrary;
        value.wake=[this]{Wake();};
        return value;
    }
    MusicDesktopSessionOptions DesktopMusicOptions() {
        auto value=options.musicDesktop;
        value.verification=options.verification;
        value.notify=[this](const auto& state){if(!exiting)Post(state);};
        value.wake=[this]{Wake();};
        return value;
    }
    std::vector<std::string> SelectedFontFamilies() {
        std::vector<std::string> result;
        const auto current=nlohmann::json::parse(musicPreferences.State());
        result.push_back(current.at("preferences").at("fontFamily").get<std::string>());
        // Deletion must preserve both durable preference generations.
        for(const auto& suffix:{std::string{},std::string{".bak"}}) {
            const auto path=options.musicPreferencesPath+suffix;
            if(options.musicPreferencesPath.empty())continue;
            std::error_code statusError;
            const auto status=std::filesystem::symlink_status(std::filesystem::u8path(path),statusError);
            if(statusError==std::errc::no_such_file_or_directory)continue;
            if(statusError || status.type()!=std::filesystem::file_type::regular)
                throw std::runtime_error("font references unavailable");
            std::string bytes;
            if(!files.ReadBounded(path,music::kMusicPreferencesMaxBytes,bytes))throw std::runtime_error("font references unavailable");
            const auto record=music::detail::ParseMusicPreferencesJson(bytes);
            music::MusicPreferences value;
            if(!music::DecodeMusicPreferences(record.at("preferences"),value))throw std::runtime_error("font references invalid");
            result.push_back(value.fontFamily);
        }
        return result;
    }
    bool RequestUpdate(bool manual){
        if(exiting||!applicationSettings.RequestUpdateCheck(manual))return false;
        Post(applicationSettings.State());return true;
    }
    bool PresentUpdate(const update_notification::Notice& notice){
        if(exiting)return false;
        // Never open/restore the manager for an asynchronous update result. A
        // user may have switched to a game since requesting a manual check.
        const auto manager=window.Handle();
        if(!notice.manual||!ready||!visible||!manager||IsIconic(manager)||
            GetAncestor(GetForegroundWindow(),GA_ROOT)!=manager)return true;
        using update_notification::NoticeKind;
        const char* kind=notice.kind==NoticeKind::Current?"current":
            notice.kind==NoticeKind::Available?"available":
            notice.kind==NoticeKind::Incompatible?"incompatible":
            notice.kind==NoticeKind::Disabled?"disabled":"error";
        const auto message=nlohmann::json{{"version",1},{"type","app-update-notice"},
            {"kind",kind},{"updateVersion",notice.kind==NoticeKind::Error?"":notice.version},
            {"error",notice.error},{"manual",notice.manual}}.dump(-1,' ',true);
        Post(std::wstring(message.begin(),message.end()));
        return !exiting;
    }
    // Every session callback that only forwards a state message to the page.
    std::function<void(const std::wstring&)> Poster(){return [this](const std::wstring& message){Post(message);Wake();};}
    // The same, and on attention brings the manager up on page.
    std::function<void(const std::wstring&,bool)> Notifier(std::optional<ManagerPage> page={}){
        return [this,page](const std::wstring& message,bool attention){Post(message);if(attention&&page)Open(*page);Wake();};
    }
    void ConfigureServiceLifecycle(){
        const auto start=[](auto& service){return [target=&service]{target->Restore();};};
        const auto stop=[](auto& service){return [target=&service]{
            if constexpr(std::is_same_v<decltype(target->Shutdown()),bool>)return target->Shutdown();
            else {target->Shutdown();return true;}
        };};
        // Registration is startup order. Priorities preserve the production
        // teardown order independently of how features are declared below.
        lifecycle.Add({"wallpaper",150,start(wallpaper),stop(wallpaper),[this]{return wallpaper.HasWork();}});
        lifecycle.Add({"clock",290,start(clock),stop(clock),[this]{return clock.Running();}});
        lifecycle.Add({"calendar",280,start(calendar),stop(calendar),[this]{return calendar.Running();}});
        lifecycle.Add({"performance",250,start(performance),stop(performance),[this]{return performance.Handle()!=nullptr;}});
        lifecycle.Add({"spectrum",260,start(spectrum),stop(spectrum),[this]{return spectrum.Handle()!=nullptr;}});
        lifecycle.Add({"almanac",240,start(almanac),stop(almanac),[this]{return almanac.Handle()!=nullptr;}});
        lifecycle.Add({"today-todo",230,start(todayTodo),stop(todayTodo),[this]{return todayTodo.Handle()!=nullptr;}});
        lifecycle.Add({"weather",220,start(weather),stop(weather),[this]{return weather.Handle()!=nullptr;}});
        lifecycle.Add({"organizer",210,start(organizer),stop(organizer),[this]{return organizer.Handle()!=nullptr;}});
        lifecycle.Add({"desktop-icons",200,start(desktopIcons),stop(desktopIcons),[this]{return desktopIcons.Running()||desktopIcons.HasRecovery();}});
        lifecycle.Add({"taskbar",310,start(taskbar),stop(taskbar),[this]{return taskbar.HasWork()||(taskbar.Preferences().enabled&&taskbar.Preferences().transparentTaskbar);}});
        lifecycle.Add({"minimize",300,[this]{if(options.minimizeVisible)minimize.Restore();},stop(minimize),[this]{return minimize.Running();}});
        lifecycle.Add({"radial",30,[this]{if(options.radialVisible)radial.Restore();},stop(radial),[this]{return radial.Running();}});
        lifecycle.Add({"dock",40,start(dock),stop(dock),[this]{return dock.Running()||dock.Snapshot().enabled;}});
        lifecycle.Add({"island",50,[this]{
            const bool english=applicationSettings.Preferences().language=="en";
            dynamicIsland.SetEnglish(english);TodoSheetWindow::SetEnglish(english);ControlCenterWindow::SetEnglish(english);dynamicIsland.Restore();
        },stop(dynamicIsland),[this]{return dynamicIsland.Running();}});
        // 本 fork：剪贴板历史是每用户状态，在第一帧之前读回，卡片打开时就是上次的内容。
        // 落盘失败不阻塞退出：只读配置目录时静默放弃。
        // 读完之前不许写盘 —— 启动时主循环的那次采样早于本条 lifecycle，
        // 那时 rows_ 还是空的，一 Save 就把整份历史覆盖成只剩刚抓到的一条。
        lifecycle.Add({"clipboard-history",55,
            [this]{if(!clipboardPath.empty())clipboardHistory.Load(clipboardPath);
                   clipboardWriter=std::make_unique<lume::platform::windows::clipboard::HistoryWriter>(clipboardHistory,clipboardPath);
                   clipboardHistoryReady=true;dynamicIsland.RefreshControls();},
            [this]{const bool saved=!clipboardWriter||clipboardWriter->Flush();clipboardWriter.reset();return saved;},
            []{return false;}});
        lifecycle.Add({"music-background",170,start(musicBackground),stop(musicBackground),[this]{return musicBackground.HasWork();}});
        lifecycle.Add({"music-library",110,[this]{if(!options.musicLibrary.root.empty())musicLibrary.Restore();},stop(musicLibrary),[this]{return musicLibrary.HasWork();}});
        lifecycle.Add({"music-desktop",70,[this]{if(!options.musicDesktop.path.empty())musicDesktop.Restore();},stop(musicDesktop),[this]{return musicDesktop.Running();}});
        lifecycle.Add({"notes",60,[this]{if(options.notesVisible)notes.Restore();},stop(notes),[this]{return notes.Active();}});
        lifecycle.Add({"application-settings",142,start(applicationSettings),stop(applicationSettings),[this]{return applicationSettings.HasWork();}});
        lifecycle.Add({"account",143,start(account),stop(account),[this]{return account.HasWork();}});
        lifecycle.Add({"diagnostic-jobs",10,{},stop(diagnosticJobs),{}});
        lifecycle.Add({"material-permission",20,{},[this]{materialPermission.Cancel();return true;},{}});
        lifecycle.Add({"music-fonts",80,{},stop(musicFonts),{}});
        lifecycle.Add({"music-save-queue",90,{},[this]{musicLibraryCoordinator.SaveQueue(music.Snapshot());return true;},{}});
        lifecycle.Add({"music",100,{},stop(music),[this]{return music.HasWork();}});
        lifecycle.Add({"music-online",120,{},stop(musicOnline),[this]{return musicOnline.HasWork();}});
        lifecycle.Add({"music-accounts",130,{},stop(musicAccounts),[this]{return musicAccounts.HasWork();}});
        lifecycle.Add({"update-notifications",140,{},[this]{updateNotifications.Shutdown();applicationSettings.SetUpdateObserver({});return true;},[this]{return updateNotifications.HasWork();}});
        lifecycle.Add({"settings-flush",144,{},[this]{applicationSettings.FlushPreferences();return true;},{}});
        lifecycle.Add({"settings-join",160,{},[this]{applicationSettings.JoinShutdown();return true;},{}});
        lifecycle.Add({"reminders",180,{},stop(reminders),[this]{return reminders.HasWork();}});
    }
    ~State(){todos->SetChanged({});lifecycle.Shutdown();}
    ReminderAppearance Appearance()const{
        const auto& p=calendar.Snapshot();ReminderAppearance out;
        const auto color=[](calendar::Rgba value){return RGB((value.rgb>>16)&255,(value.rgb>>8)&255,value.rgb&255);};
        out.foreground=color(p.textColor);out.accent=color(p.highlightColor);
        if(calendar.Handle())GetWindowRect(calendar.Handle(),&out.anchor);
        return out;
    }
    void ReminderStatus(){
        if(!ready||exiting)return;
        Post(reminders.Error()==LocalReminderError::None
            ?L"{\"version\":1,\"type\":\"reminder-status\",\"available\":true}"
            :L"{\"version\":1,\"type\":\"reminder-status\",\"available\":false}");
    }
    void Wake(){if(thread)PostThreadMessageW(thread,lume::window_ids::ShellWakeMessage,0,0);}
    // ---- 剪贴板历史（本 fork 新增）-----------------------------------------
    // 历史文件与其它音乐偏好同级；没有路径时不持久化，只保留本次会话的历史。
    std::filesystem::path ClipboardPath() const {
        if(options.musicPreferencesPath.empty()) return {};
        return std::filesystem::u8path(options.musicPreferencesPath).parent_path()/L"clipboard-history.txt";
    }
    // 每次唤醒采样一次。序号只在有程序写入剪贴板时才变，所以没变化时几乎零开销。
    void DrainClipboard(){
        // 历史的 Load() 还没跑完就不能采样也不能写盘，否则刚抓的一条会顶掉
        // 整份已有历史。
        if(!clipboardHistoryReady) return;
        // 所有唤醒入口共用节流，动画和播放通知不能耗尽同一条内容的重试预算。
        const auto now=GetTickCount64();
        if(now-lastClipboardPoll<400)return;
        lastClipboardPoll=now;
        const auto sequence = GetClipboardSequenceNumber();
        if(sequence == clipboardSequence) return;
        if(!clipboardEnabled) return;
        // 本 fork：读失败不推进序号。
        // 原来先记下序号再 Read()，读到 null 也不回退，这条内容就永久丢了
        // （复制图片、复制文件、或剪贴板被别的监听程序占着时都会这样）。
        // 现在失败就留着旧序号，下一轮 400ms 后再试；重试到头才放弃。
        // 新序号拥有自己的重试预算，避免上一条失败拖累下一条。
        if(clipboardRetrySequence!=sequence){clipboardRetrySequence=sequence;clipboardRetries=0;}
        if(const auto entry = platform::windows::clipboard::Read()) {
            clipboardSequence = sequence;
            clipboardRetries = 0;
            const auto added=clipboardHistory.Add(entry->text);
            if(!added)return;
            // 后台合并保存，UI 只更新内存和当前卡片。
            if(clipboardWriter)clipboardWriter->Schedule();
            // 新内容进列表后立刻让卡片重画，否则要等下一次别的状态变化。
            dynamicIsland.RefreshControls();
        } else {
            // 约 40 轮（≈16 秒）还读不出来的，多半是这一条本来就不是文本
            // （图片、文件），放弃它，免得同一个序号一直卡着重试。
            if(++clipboardRetries > 40) {
                clipboardSequence = sequence;
                clipboardRetries = 0;
            }
        }
    }

    // ---- 桌面歌词大卡片（本 fork 新增）-------------------------------------
    // 卡片开在桌面层，像组件一样记住自己的矩形。打开不阻塞壳层：页面先空着，
    // 脚本就绪后再要快照。
    void ToggleMusicPage(){
        if(exiting)return;
        if(musicPage.IsOpen()){
            // 卡片在时背景表面归它所有；下次主窗口打开时再重新决定。
            musicPage.Close();
            musicBackground.SetVisible(false);
            return;
        }
        // 每次打开都是新窗口，上一张卡片收到的内容不能抑制这一张的首帧。
        musicPageLyricsKey.clear();
        musicPageLyricsSent=false;
        musicPagePreferencesSent.clear();
        musicPageBackgroundSent.clear();
        musicMvSent.clear();
        bilibiliCardSent.clear();        // 卡片自己画背景，所以在任何 choose/select 到达前就要标记为可见，
        // 否则会话会拒绝它自己的操作。
        musicBackground.SetVisible(true);
        if(musicPage.Open()){
            musicPage.ConfigureMusicFonts(musicFonts.AssetDirectory().wstring(),
                [this](std::wstring_view filename){return musicFonts.AssetSize(filename);});
            PushMusicPage();
        } else {
            musicBackground.SetVisible(false);
        }
    }
    // 让卡片与组件、管理器窗口保持同一个 revision。
    void PushMusicPage(const music::MusicSnapshot& snapshot){
        // MV state is pushed first and regardless of the card: the manager's own
        // music view is a separate host and is normally open while the card is
        // closed. It is pushed on every pass rather than deduplicated: the view is
        // created asynchronously, and a cached "already sent" flag once swallowed
        // the only frame it would ever have needed.
        {
            const auto mvMessage=ui::EncodeMusicMvState(musicMv.State());
            Post(mvMessage);
            if(musicPage.IsOpen()&&musicPage.Ready())musicPage.Post(mvMessage);
        }
        // 卡片是独立 WebView，登录状态也要单独送一份：它有自己的 B站入口。
        if(musicPage.IsOpen()&&musicPage.Ready())PushBilibiliCard();
        if(!musicPage.IsOpen())return;
        // 播放每秒跳动多次；每次都重建背景状态和偏好会淹没卡片，也会覆盖
        // 用户正在进行的编辑。只有快照和歌词是每帧的，另两个按各自的 revision 走。
        const auto preferencesState=musicPreferences.State();
        const auto backgroundState=musicBackground.State();
        ui::MusicPageState page;
        page.snapshot=snapshot;
        page.pageOpen=true;
        page.pageVisible=true;
        // 与管理器窗口的 music-state 用同一个判断，两个界面才对账号行的说法一致。
        page.accountSignedIn=options.music.accountSignedIn ? options.music.accountSignedIn() : false;
        musicPage.Post(ui::EncodeMusicPageState(page));
        // 只有文档能接收消息后才尝试歌词：发给还在加载的 WebView 会被丢弃，
        // 而把该曲目标记为已送达会让整首歌期间卡片都是空的。
        if(snapshot.current && musicPage.Ready()){
            const auto key=std::to_string(snapshot.session)+"\n"+snapshot.current->id;
            if(musicPageLyricsKey!=key){
                // 换曲立刻清空舞台，避免上一首的歌词压在新歌下面滚动。
                musicPageLyricsKey=key;
                musicPageLyricsSent=false;
                musicPage.Post(ui::EncodeMusicLyrics({snapshot.session,snapshot.current->id,{}}));
            }
            if(!musicPageLyricsSent){
                const auto lines=music.CurrentLyrics();
                // 首次读取会启动后台抓取并返回空；完成后的歌词在后续 tick 送到。
                if(!lines.empty()){
                    musicPageLyricsSent=true;
                    musicPage.Post(ui::EncodeMusicLyrics({snapshot.session,snapshot.current->id,lines}));
                }
            }
        }
        if(!musicPage.Ready())return;
        // 这两个都带 revision。重发不变的是浪费，重发过期的会在编辑中途
        // 把值改回去。
        if(preferencesState!=musicPagePreferencesSent){
            musicPagePreferencesSent=preferencesState;
            musicPage.Post(preferencesState);
        }
        if(backgroundState!=musicPageBackgroundSent){
            musicPageBackgroundSent=backgroundState;
            musicPage.Post(backgroundState);
        }
        // MV 状态同样带内容去重。页面刚打开时这一次推送是必需的：不推的话页面
        // 的 state.mv 一直是 undefined，drawMv() 直接返回，点什么都不会出现画面。
        // 两个宿主都要收到：管理页里的音乐视图，和独立音乐卡片窗口。
    }
    void PushMusicPage(){PushMusicPage(music.Snapshot());}

    // ---- LX 歌单同步（本 fork 新增）----------------------------------------
    // 歌单来源与输出目录只在这里到 helper 进程之间传递，页面不参与。
    void ResolveLxSyncPaths() {
        if(lxSyncScript.empty()) {
            std::wstring module(32768,L'\0');
            const auto length=GetModuleFileNameW(nullptr,module.data(),static_cast<DWORD>(module.size()));
            if(length&&length<module.size()) {
                module.resize(length);
                lxSyncScript=(std::filesystem::path(module).parent_path()/L"lxsync.py").wstring();
            }
        }
        if(lxSyncOutput.empty()) {
            lxSyncOutput=lume::platform::windows::LxSyncFolder{}.Read();
        }
        if(lxSyncOutput.empty()) {
            PWSTR folder=nullptr;
            if(SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Music,0,nullptr,&folder)))
                lxSyncOutput=(std::filesystem::path(folder)/L"Lume"/L"LX").wstring();
            if(folder)CoTaskMemFree(folder);
        }
    }
    std::filesystem::path LxSyncConfigPath() {
        const auto root=lume::platform::windows::GetUserDataRootPath();
        return root.empty() ? std::filesystem::path{} : std::filesystem::u8path(root)/L"lxsync-config.json";
    }
    std::string ReadLxResolver() {
        try {
            auto path=LxSyncConfigPath();
            if(!path.empty()) {
                std::ifstream input(path,std::ios::binary);
                const auto json=nlohmann::json::parse(input,nullptr,false);
                if(json.is_object()&&json.contains("resolver")&&json["resolver"].is_string())
                    return json["resolver"].get<std::string>();
            }
            // One-time compatibility with portable builds that stored this
            // file beside lxsync.py before the setting existed.
            ResolveLxSyncPaths();
            path=lxSyncScript.empty()?std::filesystem::path{}:std::filesystem::path(lxSyncScript).parent_path()/L"lxsync-config.json";
            std::ifstream legacy(path,std::ios::binary);
            const auto json=nlohmann::json::parse(legacy,nullptr,false);
            return json.is_object()&&json.contains("resolver")&&json["resolver"].is_string()
                ? json["resolver"].get<std::string>():std::string{};
        } catch(...) { return {}; }
    }
    bool SaveLxResolver(const std::string& resolver) {
        try {
            if(!resolver.empty() && (resolver.size()>2048 || resolver.find("{id}")==std::string::npos ||
                (resolver.rfind("https://",0)!=0 && resolver.rfind("http://",0)!=0)))return false;
            const auto path=LxSyncConfigPath();
            if(path.empty())return false;
            nlohmann::json json=nlohmann::json::object();
            { std::ifstream input(path,std::ios::binary); const auto existing=nlohmann::json::parse(input,nullptr,false);
              if(existing.is_object())json=existing; }
            // Keep an explicit empty value so clearing the setting does not
            // resurrect a legacy config beside the executable on next start.
            json["resolver"]=resolver;
            const auto temporary=path.wstring()+L".tmp";
            { std::ofstream output(temporary,std::ios::binary|std::ios::trunc); if(!output)return false; output<<json.dump(2)<<'\n'; }
            std::error_code error;
            std::filesystem::rename(temporary,path,error);
            if(error){std::filesystem::remove(path,error);error.clear();std::filesystem::rename(temporary,path,error);}
            return !error;
        } catch(...) { return false; }
    }
    // Native pickers keep local paths out of the web bridge; portable LX is supported.
    std::wstring PickLxPath(bool folder,const wchar_t* title) {
        IFileOpenDialog* dialog=nullptr;
        if(FAILED(CoCreateInstance(CLSID_FileOpenDialog,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&dialog))))return {};
        DWORD flags=0;
        dialog->GetOptions(&flags);
        dialog->SetOptions(flags|FOS_FORCEFILESYSTEM|FOS_PATHMUSTEXIST|(folder?FOS_PICKFOLDERS:FOS_FILEMUSTEXIST));
        dialog->SetTitle(title);
        const COMDLG_FILTERSPEC filter{L"LX 数据库 (lx.data.db)",L"lx.data.db"};
        if(!folder)dialog->SetFileTypes(1,&filter);
        IShellItem* initial=nullptr;
        if(folder&&!lxSyncOutput.empty()&&SUCCEEDED(SHCreateItemFromParsingName(lxSyncOutput.c_str(),nullptr,IID_PPV_ARGS(&initial)))) {
            dialog->SetFolder(initial);initial->Release();
        }
        std::wstring chosen;
        if(SUCCEEDED(dialog->Show(window.Handle()))) {
            IShellItem* item=nullptr;
            if(SUCCEEDED(dialog->GetResult(&item))) {
                PWSTR path=nullptr;
                if(SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH,&path)))chosen=path;
                if(path)CoTaskMemFree(path);
                item->Release();
            }
        }
        dialog->Release();
        return chosen;
    }
    bool EnsureLxDatabase() {
        if(lxSyncDatabase.empty()) {
            PWSTR roaming=nullptr;
            if(SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData,0,nullptr,&roaming)))
                lxSyncDatabase=(std::filesystem::path(roaming)/L"lx-music-desktop"/L"LxDatas"/L"lx.data.db").wstring();
            if(roaming)CoTaskMemFree(roaming);
        }
        if(lxSyncDatabase.empty()||GetFileAttributesW(lxSyncDatabase.c_str())==INVALID_FILE_ATTRIBUTES)
            lxSyncDatabase=PickLxPath(false,L"选择 LX 的 lx.data.db（便携版位于 LxDatas 中）");
        if(lxSyncDatabase.empty()){musicLibraryCoordinator.Failure("cancelled");return false;}
        return true;
    }
    void PublishSyncProgress() {
        // 交给协调器发布：它统一递增 revision，页面才会接受这条状态。
        musicLibraryCoordinator.SetSyncState(lxSyncState);
    }
    void ImportFolder() {
        if(options.musicLibrary.root.empty()){musicLibraryCoordinator.Failure("unavailable");return;}
        IFileOpenDialog* dialog=nullptr;
        if(FAILED(CoCreateInstance(CLSID_FileOpenDialog,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&dialog)))){
            musicLibraryCoordinator.Failure("unavailable");return;
        }
        DWORD dialogOptions=0;
        if(SUCCEEDED(dialog->GetOptions(&dialogOptions)))
            dialog->SetOptions(dialogOptions|FOS_PICKFOLDERS|FOS_FORCEFILESYSTEM|FOS_PATHMUSTEXIST);
        dialog->SetTitle(L"选择要导入的音乐文件夹");
        std::wstring chosen;
        const auto shown=dialog->Show(window.Handle());
        // 取消选择不是失败：页面保持当前状态。
        if(SUCCEEDED(shown)){
            IShellItem* item=nullptr;
            if(SUCCEEDED(dialog->GetResult(&item))){
                PWSTR path=nullptr;
                if(SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH,&path)))chosen=path;
                if(path)CoTaskMemFree(path);
                item->Release();
            }
        }
        dialog->Release();
        if(FAILED(shown)||chosen.empty()){
            if(FAILED(shown)&&shown!=static_cast<HRESULT>(0x800704C7L))musicLibraryCoordinator.Failure("unavailable");
            return;
        }
        // 导入（含子文件夹）后直接播放这个文件夹；随机模式下从随机一首开始。
        if(!musicLibrary.ImportFolder(chosen,music.Snapshot().shuffle))musicLibraryCoordinator.Failure("busy");
    }
    void StartLxSync() {
        StartLxSync(std::string{});
    }
    bool ChooseLxSyncFolder() {
        if(lxSync.Running()){musicLibraryCoordinator.Failure("busy");return false;}
        ResolveLxSyncPaths();
        const auto chosen=PickLxPath(true,L"选择同步音乐文件夹（以后自动使用，可随时更换）");
        if(chosen.empty()){musicLibraryCoordinator.Failure("cancelled");return false;}
        if(!lume::platform::windows::LxSyncFolder{}.Save(chosen)) {
            musicLibraryCoordinator.Failure("folder-save-failed");return false;
        }
        lxSyncOutput=chosen;
        musicLibraryCoordinator.Failure("");
        return true;
    }
    // 本 fork：按指定歌单同步；id 为空时用脚本自己的默认选择。
    void StartLxSync(const std::string& listId, bool lyricsOnly=false) {
        ResolveLxSyncPaths();
        if(lxSync.Running()){musicLibraryCoordinator.Failure("busy");return;}
        if(!EnsureLxDatabase())return;
        const auto remembered=lume::platform::windows::LxSyncFolder{}.Read();
        if(remembered.empty()) {if(!ChooseLxSyncFolder())return;}
        else lxSyncOutput=remembered;
        lxSyncLyricsOnly=lyricsOnly;
        lxSyncActive=true;
        lxSyncState=nlohmann::json{{"active",true},{"stage",lyricsOnly?"lyrics":"download"},{"done",0},{"total",0}};
        PublishSyncProgress();
        // 歌单 id 来自 LX 数据库，只含字母数字和下划线，拼进命令行是安全的；
        // 仍然做一次白名单校验，避免任何意外字符破坏参数分隔。
        std::wstring extra=L" --db \""+lxSyncDatabase+L"\"";
        const auto config=LxSyncConfigPath();
        if(!config.empty())extra+=L" --config \""+config.wstring()+L"\"";
        if(lyricsOnly)extra+=L" --lyrics-only";
        if(!listId.empty()) {
            if(listId.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos) {
                lxSyncActive=false;
                lxSyncState["active"]=false;
                PublishSyncProgress();
                musicLibraryCoordinator.Failure("invalid-list");
                return;
            }
            extra+=L" --list "+std::wstring(listId.begin(),listId.end());
        }
        if(!lxSync.Start(lxSyncScript,lxSyncOutput,extra)) {
            lxSyncActive=false;
            lxSyncState=nlohmann::json{{"active",false},{"stage","download"},{"done",0},{"total",0}};
            PublishSyncProgress();
            musicLibraryCoordinator.Failure("unavailable");
        }
    }
    // 本 fork：列出 LX 里的歌单，结果以一条状态消息交给页面。
    void ListLxPlaylists() {
        ResolveLxSyncPaths();
        if(lxSync.Running()){musicLibraryCoordinator.Failure("busy");return;}
        if(!EnsureLxDatabase())return;
        listPending=true;
        lume::platform::windows::diag::Log("lx-lists","start");
        if(!lxSync.Start(lxSyncScript,lxSyncOutput,L"--list-playlists --db \""+lxSyncDatabase+L"\"")) {
            listPending=false;
            musicLibraryCoordinator.Failure("unavailable");
        }
    }
    void DrainLxSync() {
        try {
            ApplyLxSyncEvents();
        } catch(const std::exception& error) {
            lume::platform::windows::diag::Log("music","lx-sync error "+std::string(error.what()));
            lxSyncActive=false;
            lxSyncState=nlohmann::json{{"active",false},{"stage","download"},{"done",0},{"total",0}};
            musicLibraryCoordinator.Failure("unavailable");
        }
    }
    void ApplyLxSyncEvents() {
        const auto events=lxSync.Drain();
        if(!events.empty()) lume::platform::windows::diag::Log("lx-lists","drained "+std::to_string(events.size()));
        for(const auto& event:events) {
            // 本 fork：歌单列表。交给页面弹选择框，不进入同步计数。
            if(!event.lists.empty()) {
                lume::platform::windows::diag::Log("lx-lists","event received");
                listPending=false;
                try {
                    auto parsed=nlohmann::json::parse(event.lists);
                    // 脚本给的是 {"lists":[...]}；SetLists 会把它放进
                    // state["lists"]，所以这里只取内层，避免多套一层。
                    if(!parsed.value("error",std::string{}).empty())
                        musicLibraryCoordinator.Failure(parsed["error"].get<std::string>());
                    else if(parsed.contains("lists")) musicLibraryCoordinator.SetLists(parsed["lists"]);
                    else musicLibraryCoordinator.Failure("invalid-response");
                } catch(...) {
                    musicLibraryCoordinator.Failure("invalid-response");
                }
                continue;
            }
            if(event.finished) {
                lxSyncActive=false;
                lxSyncState=nlohmann::json{{"active",false},
                    {"stage",event.stage.empty()?std::string("download"):event.stage},
                    {"done",event.total},{"total",event.total}};
                lxSyncState["error"]=event.error;
                if(!event.summary.empty()) lxSyncState["result"]=nlohmann::json::parse(event.summary);
                PublishSyncProgress();
                if(event.failed) {musicLibraryCoordinator.Failure(event.error);continue;}
                music.ReloadLocalLyrics();
                if(lxSyncLyricsOnly)musicLibrary.RefreshArtwork();
                musicPageLyricsKey.clear();musicPageLyricsSent=false;
                // 新文件已经落盘，导入和下载在同一轮里完成。
                if(!lxSyncLyricsOnly&&!musicLibrary.Import(std::vector<std::wstring>{lxSyncOutput}))
                    musicLibraryCoordinator.Failure("busy");
                continue;
            }
            lxSyncState=nlohmann::json{{"active",true},
                {"stage",event.stage.empty()?std::string("download"):event.stage},
                {"done",event.done},{"total",event.total}};
            PublishSyncProgress();
        }
    }
    void RecordDiagnosticMessage(std::string_view bytes) {diagnosticOperations.Record(bytes);}
    void Post(const std::wstring& message){
        TraceState(message);
        bool newEvent=false;
        bool mismatchChanged=false;
        if constexpr(diagnostics::FeatureEnabled) {
          const auto bytes=Utf8(message);
          if(!bytes.empty()) {
            const auto before=diagnostics.Snapshot();
            RecordDiagnosticMessage(bytes);
            const auto after=diagnostics.Snapshot();
            newEvent=LatestEventIdentity(before)!=LatestEventIdentity(after);
            mismatchChanged=before.value("mismatches",nlohmann::json::array())!=
                after.value("mismatches",nlohmann::json::array());
        } }
        window.Post(message);
        const auto observer=options.onMessage;
        if(options.verification&&observer)observer(message);
        if((newEvent||mismatchChanged)&&ready&&visible&&!exiting)PostDiagnosticsState();
        if(newEvent&&!visible&&!exiting)NotifyDiagnosticIssue();
    }
    // Each module state change that touches its health goes to the runtime
    // log, so a report shows when (and in which order) things went wrong.
    void TraceState(const std::wstring& message) {
        if(options.verification||message.size()>262144||message.find(L"-state\"")==std::wstring::npos)return;
        const auto value=nlohmann::json::parse(Utf8(message),nullptr,false);
        if(!value.is_object())return;
        const auto type=value.value("type",std::string{});
        if(type.size()<7||type.compare(type.size()-6,6,"-state")!=0||type.rfind("music",0)==0||type=="resource-snapshot")return;
        std::string signature;
        for(const auto* field:{"error","catalogError","weatherError","materialStatus","loadStatus","status","enabled","running","mode","pendingRecovery"}) {
            const auto item=value.find(field);
            if(item==value.end())continue;
            if(item->is_string())signature+=std::string(" ")+field+"="+item->get<std::string>();
            else if(item->is_boolean())signature+=std::string(" ")+field+"="+(item->get<bool>()?"true":"false");
        }
        auto& last=tracedStates[type];
        if(signature.empty()||last==signature)return;
        last=signature;
        lume::platform::windows::diag::Log("state",type+signature);
    }
    nlohmann::json ModuleStates() {
        auto modules=nlohmann::json::object();
        for(const auto& snapshot:{ui::ClockPageState(clock),calendar.State(),performance.State(),spectrum.State(),
            almanac.State(),todayTodo.State(),weather.State(),organizer.State(),dock.State(),desktopIcons.State(),
            taskbar.State(),minimize.State(),wallpaper.State(),applicationSettings.State()}) {
            const auto value=nlohmann::json::parse(Utf8(snapshot),nullptr,false);
            if(value.is_object())modules[value.value("type",std::string("unknown"))]=value;
        }
        return modules;
    }
    void PostReportState(const nlohmann::json& state) {
        auto message=state;message["version"]=1;message["type"]="diagnostic-report-state";
        const auto wide=Wide(message.dump(-1,' ',false,nlohmann::json::error_handler_t::replace));
        if(!wide.empty())window.Post(wide);
    }
    // Module snapshots are captured on the UI thread before entering the job session.
    DiagnosticReportInput DiagnosticInput(const std::string& note) {
        DiagnosticReportInput input;
        input.dataDirectory=std::filesystem::u8path(options.applicationSettings.dataDirectory);
        input.logDirectory=lume::platform::windows::diag::Directory();
        wchar_t executable[MAX_PATH]{};
        if(GetModuleFileNameW(nullptr,executable,MAX_PATH))input.installDirectory=std::filesystem::path(executable).parent_path();
        input.version=lume::application_settings::CurrentVersion;
        input.note=note;
        input.modules=ModuleStates();
        return input;
    }
    void CreateReport(const std::string& note){StartDiagnosticJob(DiagnosticJob::Report,note);}
    void StartDiagnosticJob(DiagnosticJob kind,const std::string& note) {
        const bool page=kind!=DiagnosticJob::StartupCheck;
        if(diagnosticJobs.Running()){if(page)PostReportState({{"status","working"},{"action",JobAction(kind)}});return;}
        if(page)PostReportState({{"status","working"},{"action",JobAction(kind)}});
        if(diagnosticJobs.Start(kind,DiagnosticInput(note),thread)==DiagnosticJobSession::StartResult::ThreadFailed&&page)
            PostReportState({{"status","failed"},{"action",JobAction(kind)},{"error","DIAGNOSTIC_REPORT_THREAD"}});
    }
    static const char* JobAction(DiagnosticJob kind) {
        return kind==DiagnosticJob::Copy?"copy":kind==DiagnosticJob::Report?"create":"self-check";
    }
    static bool CopyText(const std::string& text) {
        const auto wide=Wide(text);
        if(wide.empty()||!OpenClipboard(nullptr))return false;
        bool copied=false;
        EmptyClipboard();
        if(const auto memory=GlobalAlloc(GMEM_MOVEABLE,(wide.size()+1)*sizeof(wchar_t))) {
            if(auto* target=static_cast<wchar_t*>(GlobalLock(memory))) {
                std::copy(wide.c_str(),wide.c_str()+wide.size()+1,target);GlobalUnlock(memory);
                copied=SetClipboardData(CF_UNICODETEXT,memory)!=nullptr;
            }
            if(!copied)GlobalFree(memory);
        }
        CloseClipboard();
        return copied;
    }
    void LogChecks(const std::vector<SelfCheck>& checks) {
        for(const auto& check:checks)
            lume::platform::windows::diag::Log("self-check",std::string(CheckStatusName(check.status))+" "+check.id+": "+check.detail);
    }
    // Startup: tell the user once about each new set of problems, not every boot.
    void NotifyChecks(const std::vector<SelfCheck>& checks) {
        const auto signature=SelfCheckSignature(checks);
        const auto folder=lume::platform::windows::diag::Directory();
        if(folder.empty())return;
        const auto file=folder/L"self-check-notified.txt";
        std::string previous;
        {std::ifstream in(file,std::ios::binary);previous.assign(std::istreambuf_iterator<char>(in),std::istreambuf_iterator<char>());}
        if(signature==previous)return;
        {std::ofstream out(file,std::ios::binary|std::ios::trunc);out<<signature;}
        if(signature.empty()||!diagnosticTray||options.verification||exiting)return;
        std::string titles;
        for(const auto& check:checks)if(check.status==CheckStatus::Problem)titles+=(titles.empty()?"":"、")+check.title;
        diagnosticTray->ShowNotice(L"Lume 自检发现问题",Wide("“"+titles+"”可能无法正常工作。点击查看原因和解决办法。"));
    }
    void DrainReport() {
        const auto result=diagnosticJobs.Drain();
        if(!result)return;
        switch(result->kind) {
        case DiagnosticJob::Report:
            if(!result->report.ok){PostReportState({{"status","failed"},{"action","create"},{"error",result->report.error}});return;}
            PostReportState({{"status","done"},{"action","create"},{"file",result->report.path.filename().u8string()}});
            // Show the zip selected in Explorer: the user only has to send it.
            if(PIDLIST_ABSOLUTE item=ILCreateFromPathW(result->report.path.c_str())){SHOpenFolderAndSelectItems(item,0,nullptr,0);ILFree(item);}
            return;
        case DiagnosticJob::Copy:
            if(CopyText(result->text))PostReportState({{"status","done"},{"action","copy"}});
            else PostReportState({{"status","failed"},{"action","copy"},{"error","DIAGNOSTIC_COPY_FAILED"}});
            return;
        case DiagnosticJob::Check:
            LogChecks(result->checks);
            PostReportState({{"status","done"},{"action","self-check"},{"checks",SelfChecksJson(result->checks)}});
            return;
        case DiagnosticJob::StartupCheck:
            LogChecks(result->checks);
            NotifyChecks(result->checks);
            return;
        }
    }
    void OpenLogFolder() {
        const auto folder=lume::platform::windows::diag::Directory();
        if(!folder.empty())ShellExecuteW(nullptr,L"open",folder.c_str(),nullptr,nullptr,SW_SHOWNORMAL);
    }
    void NotifyDiagnosticIssue() {
        if(!diagnostics::FeatureEnabled)return;
        if(options.verification||!diagnosticTray)return;
        const auto now=GetTickCount64();
        if(lastDiagnosticNotice&&now-lastDiagnosticNotice<300000)return;
        if(diagnosticTray->ShowDiagnosticNotice(applicationSettings.Preferences().language=="en"))
            lastDiagnosticNotice=now;
    }
    void PostDiagnosticsState() {
        if(!diagnostics::FeatureEnabled)return;
        if(exiting) return;
        auto state=diagnostics.Snapshot();
        state["version"]=1;
        state["type"]="diagnostics-state";
        state["generatedAt"]=static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count());
        const auto text=state.dump(-1,' ',true,nlohmann::json::error_handler_t::replace);
        const auto wide=Wide(text);
        if(wide.empty())return;
        window.Post(wide);
        const auto observer=options.onMessage;
        if(options.verification&&observer)observer(wide);
    }
    void ObserveNativeEffects() {
        if(!diagnostics::FeatureEnabled)return;
        if(exiting)return;
        const auto before=diagnostics.Snapshot();
        const auto dockMessage=Utf8(dock.State());
        const auto taskbarMessage=Utf8(taskbar.State());
        if(!dockMessage.empty())RecordDiagnosticMessage(dockMessage);
        if(!taskbarMessage.empty())RecordDiagnosticMessage(taskbarMessage);
        if(!dockMessage.empty()) {
            const auto dockState=nlohmann::json::parse(dockMessage,nullptr,false);
            const bool settled=dockState.is_object()&&dockState.value("enabled",false)&&
                dockState.value("loadStatus",std::string{})=="loaded"&&
                dockState.value("error",std::string{}).empty();
            if(settled&&!dockState.value("running",false)) {
                if(!dockNotRunningSince)dockNotRunningSince=GetTickCount64();
                if(GetTickCount64()-dockNotRunningSince>=10000) {
                    diagnostics.RecordMessage(diagnostics::Json{{"version",1},{"type","dock-state"},
                        {"module","dock"},{"action","observe"},{"status","degraded"},
                        {"error","dock-not-running"},{"expected","running"},{"actual","stopped"}});
                }
            } else dockNotRunningSince=0;
        }
        const auto after=diagnostics.Snapshot();
        const bool newEvent=LatestEventIdentity(before)!=LatestEventIdentity(after);
        const bool mismatchChanged=before.value("mismatches",nlohmann::json::array())!=
            after.value("mismatches",nlohmann::json::array());
        if(ready&&visible&&!exiting&&(newEvent||mismatchChanged))PostDiagnosticsState();
        if(newEvent&&!visible&&!exiting)NotifyDiagnosticIssue();
    }
    void Navigate(){
        if(!ready||!navigation)return;
        const auto page=*navigation;navigation.reset();
        if(page==ManagerPage::Home)return;
        if(page==ManagerPage::DynamicIsland){Post(L"{\"version\":1,\"type\":\"navigate\",\"page\":\"dynamicIsland\"}");return;}
        if(page==ManagerPage::Radial){
            Post(radialShortcutSettings?L"{\"version\":1,\"type\":\"navigate\",\"page\":\"radial\",\"section\":\"shortcut\"}":
                L"{\"version\":1,\"type\":\"navigate\",\"page\":\"radial\"}");
            radialShortcutSettings=false;return;
        }
        if(page==ManagerPage::MusicDesktop) {
            Post(L"{\"version\":1,\"type\":\"navigate\",\"page\":\"music\",\"section\":\"desktop\"}");return;
        }
        if(page==ManagerPage::ApplicationSettings||page==ManagerPage::Account) {
            const auto section=page==ManagerPage::Account?L"user":openDiagnosticsOnNext?(diagnostics::FeatureEnabled?L"diagnostics":L"support"):L"general";
            openDiagnosticsOnNext=false;
            Post(std::wstring(L"{\"version\":1,\"type\":\"navigate\",\"page\":\"applicationSettings\",\"section\":\"")+
                section+L"\"}");return;
        }
        const wchar_t* name=page==ManagerPage::TodayTodo?L"todayTodo":page==ManagerPage::Calendar?L"calendar":page==ManagerPage::Performance?L"performance":page==ManagerPage::Spectrum?L"spectrum":page==ManagerPage::Almanac?L"almanac":page==ManagerPage::Weather?L"weather":page==ManagerPage::Organizer?L"organizer":page==ManagerPage::Icons?L"icons":page==ManagerPage::Taskbar?L"taskbar":page==ManagerPage::MinimizeAnimation?L"minimize":page==ManagerPage::Music?L"music":page==ManagerPage::Dock?L"dock":L"clock";
        Post(std::wstring(L"{\"version\":1,\"type\":\"navigate\",\"page\":\"")+name+L"\"}");
    }
    void ApplyMusicComponentVisibility(){
        const bool fullscreen=musicPage.DesktopFullscreen();
        const auto apply=[&](const char* id,HWND target){
            window_layer::SetMusicVisible(target,!fullscreen||musicPage.ComponentVisible(id));
        };
        apply("clock",clockRuntime.Handle());apply("calendar",calendar.Handle());
        apply("weather",weather.Handle());apply("todayTodo",todayTodo.Handle());
        apply("almanac",almanac.Handle());apply("performance",performance.Handle());
        apply("spectrum",spectrum.Handle());apply("dynamicIsland",dynamicIsland.Handle());
        apply("dock",dock.Handle());
        for(const auto& collection:organizer.Snapshot().collections)apply("organizer",organizer.Handle(collection.id));
        struct DockPolicy { bool visible; } dockPolicy{!fullscreen||musicPage.ComponentVisible("dock")};
        EnumWindows([](HWND target,LPARAM data)->BOOL{
            DWORD pid=0;GetWindowThreadProcessId(target,&pid);
            if(pid==GetCurrentProcessId()&&lume::window_ids::IsClass(target,lume::window_ids::DockBarClass))
                window_layer::SetMusicVisible(target,reinterpret_cast<DockPolicy*>(data)->visible);
            return TRUE;
        },reinterpret_cast<LPARAM>(&dockPolicy));
    }
    void DrainPendingWork(){
        ApplyMusicComponentVisibility();
        DrainMaterialCapturePermission();
        DrainReport();
        // 本 fork 新增：剪贴板采样。序号没变时直接返回，开销可忽略。
        DrainClipboard();
        while(!musicCommands.empty()) {
            const auto command=musicCommands.front();musicCommands.pop_front();
            if(const auto state=music.HandlePage(command))Post(*state);
        }
        if(const auto state=music.DrainNotification())Post(*state);
        if(const auto state=musicAccounts.DrainNotification()){
            Post(*state);musicOnline.AccountsChanged();
        }
        if(const auto state=musicOnline.DrainNotification())Post(*state);
        musicLibraryCoordinator.Process(musicLibrary.Drain());
        // LX 歌单同步的事件在这里被取出；helper 进程是独立进程，不占用 UI 线程。
        DrainLxSync();
        const auto snapshot=music.Snapshot();
        musicDesktop.Update(snapshot);
        // 本 fork 新增：换歌时后台解析 MV；位置变化不影响它。
        musicMv.Update(snapshot);
        // 本 fork 新增：卡片与组件共用同一份快照，只有卡片开着时才真正发送。
        PushMusicPage(snapshot);
        dynamicIsland.Update(islandMediaAdapter.Project(snapshot,dynamicIsland.Snapshot().enabled));
        musicLibraryCoordinator.SaveQueue(snapshot);
        for(const auto& state:musicBackground.Drain()){
            Post(state);
            // Catalog requests are asynchronous; the desktop picker needs the
            // completed reply as well as the initial busy acknowledgement.
            if(musicPage.IsOpen())musicPage.Post(state);
        }
        // 本 fork 新增：MV 的解析在后台线程完成，这里把结果推给两张页面。
        if(musicMv.Drain())PushMusicMv();
        // 播放/暂停不产生 Drain，但悬浮窗必须跟着冻结或继续。这里按内容去重，
        // 所以只有真正的状态变化才会多发一帧。
        else if(musicMvWindow.IsOpen())PushMusicMv();
        // 扫码登录的状态机在 worker 里推进，每轮泵都要看一眼。
        PushBilibiliAccount();
    }
    // MV 状态只推给它真正在用的那张页面，避免无谓的重发。
    // 本 fork 新增：悬浮 MV 窗口的开关。进入时打开独立顶层窗口并把当前画面推过去，
    // 退出时关闭窗口；两种操作都幂等，重复点不会残留。
    void SetMusicMvWindow(bool wanted){
        if(exiting)return;
        musicMvWindowWanted=wanted;
        if(wanted){
            if(musicMvWindow.IsOpen())return;
            // 悬浮窗只显示已经解析好的画面，所以先确保 MV 本身是开的。
            if(!musicMv.Enabled())musicMv.SetEnabled(true);
            if(!musicMvWindow.Open(instance,[this](const std::wstring& message){OnMusicMvWindowMessage(message);},
                    [this]{PushMusicMvToWindow();},[this]{
                        // 窗口自己关掉（双击或关闭按钮）时把意图也清掉，
                        // 否则菜单会一直显示"已悬浮"。
                        musicMvWindowWanted=false;
                        musicMvSent.clear();
                        PushMusicMv();
                    },
                    // 尺寸和位置记在音乐卡片旁边，随窗口一起恢复。
                    platform::windows::MusicMvWindow::Options{"music-mv-window.json",&files})){
                // A failed open must still reach the page: without a frame the
                // menu keeps showing the enter verb and the click looks ignored.
                platform::windows::diag::Log("music-mv-window","open failed");
                musicMvWindowWanted=false;
                musicMvSent.clear();
                PushMusicMv();
                return;
            }
            platform::windows::diag::Log("music-mv-window","opened");
            musicMvSent.clear();
            PushMusicMvToWindow();
            PushMusicMv();
            return;
        }
        if(musicMvWindow.IsOpen())musicMvWindow.Close();
        musicMvSent.clear();
        PushMusicMv();
    }
    void OnMusicMvWindowMessage(const std::wstring& message){
        if(exiting)return;
        ui::MusicMvWindowCommand command;
        if(!ui::ParseMusicMvWindowCommand(message,command))return;
        if(command.close){SetMusicMvWindow(false);return;}
        if(command.size){musicMvWindow.CycleSize();return;}
        if(command.pin){musicMvWindow.SetPinned(command.pinned);return;}
        if(command.drag){musicMvWindow.BeginMove();return;}
        if(command.ready){PushMusicMvToWindow();}
    }
    void PushMusicMvToWindow(){
        if(!musicMvWindow.IsOpen())return;
        auto state=musicMv.State();
        state.floating=true;
        StampTransport(state);
        musicMvWindow.Post(ui::EncodeMusicMvState(state));
    }
    // The MV session knows what to show, not whether the song is playing: that
    // lives in the playback snapshot. The floating window gets no other frame, so
    // the transport state is stamped on here.
    void StampTransport(shell::MusicMvState& state){
        const auto snapshot=music.Snapshot();
        state.playing=snapshot.playing;
        state.position=snapshot.position;
    }
    // 本 fork：B站扫码登录。只影响 MV 画质，不影响曲库。
    // 主窗口和音乐卡片是两张页面，命令都汇到这里来执行。
    void HandleBilibiliAccount(const ui::BilibiliAccountCommand& command){
        if(exiting)return;
        if(command.begin)bilibiliAccount.Begin();
        else if(command.cancel)bilibiliAccount.Cancel();
        else if(command.signOut){
            bilibiliAccount.SignOut();
            // 退出后立刻回落到匿名画质，下一次解析就用回 480P。
            musicMv.SetCredentials({},32);
            // 下次登录重新从最高档开始，而不是沿用退出前的那一档。
            bilibiliQuality=127;
            musicMvSent.clear();
            PushMusicMv();
        } else if(command.setQuality){
            bilibiliQuality=command.quality;
            musicMv.SetCredentials(bilibiliAccount.CookieHeader(),bilibiliQuality);
        }
        PushBilibiliAccount();
        Wake();
    }
    // 本 fork：MV 开关与形态。主窗口和音乐卡片两张页面共用一个会话，命令也都
    // 汇到这里执行；卡片的独立 WebView 没有主窗口那条消息通道。
    void HandleMusicMv(const ui::MusicMvCommand& mvCommand){
        if(exiting)return;
        if(mvCommand.floatOn)SetMusicMvWindow(true);
        else if(mvCommand.floatOff)SetMusicMvWindow(false);
        else {
            if(mvCommand.setEnabled)musicMv.SetEnabled(mvCommand.enabled);
            else if(mvCommand.pin)musicMv.Pin();
            else if(mvCommand.unpin)musicMv.Unpin();
            else if(mvCommand.pinQuery)musicMv.PinQuery(mvCommand.query);
            // 本 fork：候选列表。用户先看到前三个结果再挑，不靠匹配算法替他决定。
            else if(mvCommand.searchCandidates){
                // 只搜索，不顺手把 MV 打开：用户搜索是在挑片，此时画面还没定，
                // 提前开 MV 会先放出别的视频。要看得自己点"开启 B站 MV"。
                musicMv.SearchCandidates(mvCommand.query);
            }
            else if(mvCommand.pinCandidate)musicMv.PinCandidate(mvCommand.query);
            else if(mvCommand.clearCandidates)musicMv.ClearCandidates();
            // 本 fork：画面与声音的对齐微调，按视频记住。
            else if(mvCommand.setOffset)musicMv.SetOffset(mvCommand.offset);
            else musicMv.SetMode(mvCommand.mode);
            musicMvSent.clear();
            PushMusicMv();
        }
    }
    // 本 fork：登录状态变化时同步到 MV 解析器，并把状态推给页面。
    // cookie 只进解析器，不进状态帧。
    void PushBilibiliAccount(){
        const auto message=EncodeBilibiliAccount();
        if(message!=bilibiliSent){
            bilibiliSent=message;
            bilibiliPageReady=ready;
            Post(message);
        } else if(ready&&!bilibiliPageReady){
            // 登录态在页面就绪之前就恢复了：那一帧被未加载完的 WebView 丢掉，
            // 之后内容不再变化，页面会永远停在首帧的 signed-out 上。
            bilibiliPageReady=true;
            Post(message);
        }
        // 卡片是独立窗口，收不到主窗口那一帧，所以它单独有一份去重记录。
        PushBilibiliCard();
        // 已登录就把 cookie 交给 MV；退出后 SetCredentials 会清空它。
        static std::string lastCookie;
        const auto cookie=bilibiliAccount.CookieHeader();
        if(cookie!=lastCookie){
            lastCookie=cookie;
            musicMv.SetCredentials(cookie,bilibiliQuality);
        }
    }
    std::wstring EncodeBilibiliAccount() const {
        const auto state=bilibiliAccount.State();
        ui::BilibiliAccountStateFields fields;
        fields.status=state.status;
        fields.qrUrl=state.qrUrl;
        fields.userId=state.userId;
        // 会话只知道「最高能到多少」；用户选的那一档存在壳层，所以已登录时以它为准，
        // 否则面板里选 720P 下一帧就被改回 1080P，看起来像没生效。
        fields.qualityCap=state.status=="signed-in"?std::min(bilibiliQuality,state.qualityCap):state.qualityCap;
        fields.detail=state.detail;
        return ui::EncodeBilibiliAccountState(fields);
    }
    // 卡片是单独一个 WebView，登录状态要自己送一份。帧很小，按内容去重；
    // 卡片重新打开时 bilibiliCardSent 会在 ToggleMusicPage 里清空。
    void PushBilibiliCard(){
        if(!musicPage.IsOpen()||!musicPage.Ready())return;
        const auto message=EncodeBilibiliAccount();
        if(message==bilibiliCardSent)return;
        bilibiliCardSent=message;
        musicPage.Post(message);
    }
    void PushMusicMv(){
        auto state=musicMv.State();
        // The floating window's existence is a shell fact; the pages only mirror
        // it, so it is stamped on here rather than living in the MV session.
        state.floating=musicMvWindow.IsOpen();
        StampTransport(state);
        const auto message=ui::EncodeMusicMvState(state);
        if(message==musicMvSent)return;
        musicMvSent=message;
        Post(message);
        if(musicPage.IsOpen()&&musicPage.Ready())musicPage.Post(message);
        // 悬浮窗单独收一份：它可能开着而两张页面都没开。
        if(musicMvWindow.IsOpen())musicMvWindow.Post(message);
    }
    void PostCurrentState(){
        if(!ready||exiting)return;
        dynamicIsland.RefreshControls();
        Post(musicPage.ComponentState());
        Post(ui::ClockPageState(clock));
        Post(calendar.State());
        Post(performance.State());
        Post(spectrum.State());
        Post(almanac.State());
        Post(todayTodo.State());
        Post(weather.State());
        Post(organizer.State());
        if(options.radialVisible)Post(radial.State());
        Post(dock.State());
        Post(dynamicIsland.State());
        Post(dynamicIsland.NotificationsState());
        Post(desktopIcons.State());
        Post(taskbar.State());
        if(options.minimizeVisible)Post(minimize.State());
        const auto wallpaperState=wallpaper.State();
        if(!wallpaperState.empty())Post(wallpaperState);
        Post(musicBackground.State());
        Post(applicationSettings.State());
        Post(account.State());
        Post(account.WallpaperState());
        Post(music.State());
        Post(musicAccounts.State());
        Post(musicDesktop.State());
        if(options.notesVisible)Post(notes.State());
        if(!options.musicLibrary.root.empty())musicLibrary.Page();
        if(!options.musicPreferencesPath.empty())Post(musicPreferences.State());
        ReminderStatus();
        PostDiagnosticsState();
    }
    void Open(ManagerPage page){
        if(exiting||(!options.radialVisible&&page==ManagerPage::Radial)||(!options.minimizeVisible&&page==ManagerPage::MinimizeAnimation))return;
        navigation=page;
        if(visible){window.Present();Navigate();}
        else {opening=true;Wake();}
    }
    void CloseManager(){materialPermission.Cancel();radial.CancelCapture();calendar.CancelEditor();window.RequestClose();}
    void Exit(){
        if(exiting)return;
        exiting=true;materialPermission.Cancel();updateNotifications.Shutdown();applicationSettings.SetUpdateObserver({});reminders.Shutdown();calendar.CancelEditor();
        // WM_QUIT also unwinds a native editor, which reposts it to the page loop.
        if(window.Handle())window.RequestClose();else {awaitingQuit=true;PostQuitMessage(0);}
        Wake();
    }
    void Tray(TrayAction action){
        switch(action){case TrayAction::Exit:Exit();break;
        // The self-check notice (and the hidden legacy diagnostics notice).
        case TrayAction::OpenDiagnostics:openDiagnosticsOnNext=true;Open(ManagerPage::ApplicationSettings);break;
        case TrayAction::ExportDiagnostics:CreateReport({});break;
        case TrayAction::Open:Open(ManagerPage::Home);break;}
    }
    void ClockAction(clock::Action action){
        if(exiting)return;
        if(action.type==clock::ActionType::OpenSettings){Open(ManagerPage::Clock);return;}
        const bool ok=clock.Handle(action);Post(ui::ClockPageState(clock));
        if(!ok)Open(ManagerPage::Clock);
        Wake();
    }
    void Dispatch(ui::PageCommand command,bool permissionChecked=false,HWND source=nullptr){
        if(exiting)return;
        if(!permissionChecked&&materialPermission.Defer(command,source?source:window.Handle(),thread,options.verification,source))return;
        if(source&&(command==ui::PageCommand::TodayTodoLiquidGlass||command==ui::PageCommand::TodayTodoFrostedGlass||command==ui::PageCommand::TodayTodoSolid)){
            if(const auto message=todayTodo.HandleMaterialSelection(command,source)){Post(*message);Wake();}
            return;
        }
        if(command==ui::PageCommand::Ready){
            ready=true;PostCurrentState();
            // 本 fork：读回已保存的 B站登录，登录状态随首帧推给页面。
            bilibiliAccount.Start();
            PushBilibiliAccount();
            if(!exiting)Navigate();
            if(!exiting)updateNotifications.RetryPresentation();
            return;
        }
        if(command==ui::PageCommand::PerformanceResourceSnapshot) {
            Post(resources::EncodeResourceSnapshot(resources::SampleProcessTree(GetCurrentProcessId())));
            return;
        }
        diagnosticOperations.Begin(command,[this]{return nlohmann::json::parse(taskbar.State()).value("revision",0ULL);});
        if(const auto action=ui::ClockActionForPage(command))ClockAction(*action);
        else if(const auto message=calendar.HandlePage(command,window.Handle())){Post(*message);reminders.UpdateAppearance(Appearance());Wake();}
        else if(const auto performanceMessage=performance.HandlePage(command)){Post(*performanceMessage);Wake();}
        else if(const auto spectrumMessage=spectrum.HandlePage(command)){Post(*spectrumMessage);Wake();}
        else if(const auto todayMessage=todayTodo.HandlePage(command)){Post(*todayMessage);Wake();}
        else if(const auto almanacMessage=almanac.HandlePage(command)){Post(*almanacMessage);Wake();}
        else if(const auto weatherMessage=weather.HandlePage(command)){Post(*weatherMessage);dynamicIsland.RefreshWeather();Wake();}
        else if(const auto organizerMessage=organizer.HandlePage(command)){Post(*organizerMessage);Wake();}
        else if(const auto radialMessage=RadialReply(command)){Post(*radialMessage);Wake();}
        else if(const auto dockMessage=dock.HandlePage(command)){Post(*dockMessage);Wake();}
        else if(const auto islandMessage=dynamicIsland.HandlePage(command)){Post(*islandMessage);Wake();}
        else if(const auto iconsMessage=desktopIcons.HandlePage(command)){Post(*iconsMessage);Wake();}
        else if(const auto next=ui::TaskbarPreferencesForPage(command,taskbar.Preferences())) {
            taskbar.Apply(*next);Post(taskbar.State());Wake();
        }
        else if(const auto minimizePreferences=options.minimizeVisible?ui::MinimizePreferencesForPage(command,minimize.Preferences()):std::nullopt) {
            minimize.Apply(*minimizePreferences);Wake();
        }
    }
    int Run(){
        if(ran)return 1;
        ran=true;thread=GetCurrentThreadId();MSG queue{};PeekMessageW(&queue,nullptr,WM_USER,WM_USER,PM_NOREMOVE);
        const auto initialized=CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED);if(FAILED(initialized))return 1;
        // Display permissions must be ready before any restored widget can show.
        lume::platform::windows::desktop_level::Watcher desktopLevel;
        if(!options.verification)desktopLevel.Start(instance);
        lume::platform::windows::window_layer::observer=[](HWND window, auto kind, bool hidden){
            DWORD pid=0;const auto& state=lume::platform::windows::window_layer::context;
            GetWindowThreadProcessId(state.foreground,&pid);
            lume::platform::windows::diag::Log("window-policy", "role="+std::to_string(static_cast<int>(kind))+
                (hidden?" suppressed":" restored")+" foregroundPid="+std::to_string(pid)+
                " protectedDisplays="+std::to_string(state.allDisplays?-1:static_cast<int>(state.fullscreen.size()))+
                " topmost="+std::to_string((GetWindowLongPtrW(window,GWL_EXSTYLE)&WS_EX_TOPMOST)!=0)+
                " visible="+std::to_string(IsWindowVisible(window)!=FALSE));
        };
        lifecycle.Restore();
        // Capture initial state only when the diagnostics feature is enabled.
        if constexpr(diagnostics::FeatureEnabled)for(const auto& snapshot:{ui::ClockPageState(clock),calendar.State(),performance.State(),spectrum.State(),
            almanac.State(),todayTodo.State(),weather.State(),organizer.State(),dock.State(),desktopIcons.State(),
            taskbar.State(),minimize.State(),wallpaper.State(),applicationSettings.State()})
            RecordDiagnosticMessage(Utf8(snapshot));
        updateNotifications.SetLanguage(applicationSettings.Preferences().language=="en");updateNotifications.Start();
        reminders.UpdateAppearance(Appearance());remindersStarted=true;reminders.Start();
        // Restack desktop widgets when Explorer replaces the desktop host after
        // they were shown (late desktop at boot, wallpaper WorkerW, Explorer restart).
        ApplicationTray tray;
        const bool trayAvailable=tray.Create(instance,[this](TrayAction action){Tray(action);},
            [this](const std::wstring& callback){if(!exiting){account.HandleCallback(callback);Open(ManagerPage::Account);}},
            diagnostics::FeatureEnabled?std::function<void()>([this]{ObserveNativeEffects();}):std::function<void()>{});
        diagnosticTray=trayAvailable?&tray:nullptr;
        // The tray window lives on this UI thread: it answers the hang probe.
        if(trayAvailable&&!options.verification)lume::platform::windows::diag::StartHangWatch(tray.Window());
        if(trayAvailable&&!options.verification)StartDiagnosticJob(DiagnosticJob::StartupCheck,{});
        if(!options.initialLoginCallback.empty()) {
            account.HandleCallback(options.initialLoginCallback);
            options.initialLoginCallback.clear();Open(ManagerPage::Account);
        }
        int result=0;
        bool showManager=!options.startHidden||opening;
        do {
            if(showManager) {
                opening=false;visible=true;ready=false;dock.Refresh();
                window.SetInterfaceScale(applicationSettings.Preferences().interfaceScale);
                result=window.Run(instance,[this](ui::PageCommand command){Dispatch(command);return std::wstring{};},options.verification,options.readyScript);
                ui::MusicPageCommand closeMusic;
                closeMusic.action=ui::MusicAction::Close;
                music.HandlePage(closeMusic);
                musicAccounts.CancelActive();
                musicOnline.Cancel();
                musicLibrary.SetVisible(false);
                musicFonts.Cancel();musicBackground.CancelActive();musicBackground.SetVisible(false);
                visible=false;ready=false;dynamicIsland.ReleasePreview();radial.CancelCapture();calendar.CancelEditor();dock.Refresh();
                ui::WallpaperPageCommand releasePreview;releasePreview.action=ui::WallpaperAction::EndPreview;
                wallpaper.HandlePage(releasePreview);
                account.HandleWallpaper({ui::WallpaperAction::EndStats});
            }
            // WebView Run consumes its own WM_QUIT and releases all COM ownership.
            // Retain this same native composition until its final widget closes.
            // Exit must let GetMessage consume the quit, including a native
            // editor's repost. PostQuitMessage is synthesized only after pending
            // messages, so a filtered PeekMessage is not a reliable drain.
            // Opening and drag summaries share the bounded diagnostic frame log.
            if(const auto directory=lume::platform::windows::diag::Directory();!directory.empty())
                lume::platform::windows::ui_stall::SetLogPath((directory/L"launchpad-frames.log").wstring());
            // 本 fork：剪贴板轮询。
            //
            // GetMessageW 在没有消息时会一直阻塞，而复制内容不会给壳层发
            // 任何消息 —— 所以 DrainPendingWork（进而 DrainClipboard）永远
            // 不会被调用，剪贴板历史就停在启动那一刻。
            //
            // 用 MsgWaitForMultipleObjects 带超时等待：超时到了就先跑一次
            // DrainPendingWork（里面会采样剪贴板），再继续处理消息。
            // 序号没变时 DrainClipboard 立刻返回，代价可以忽略。
            while((!exiting||awaitingQuit)&&!opening&&(options.startHidden||lifecycle.HasWork())&&trayAvailable){
                // 本 fork：剪贴板按时间间隔采样。
                //
                // 原来靠 MsgWaitForMultipleObjects 返回 WAIT_TIMEOUT 来触发，
                // 但那个超时只在消息队列【空】满 500ms 时才发生。灵动岛每秒
                // 都在发 WM_TIMER，队列从不空，于是超时分支永远走不到，
                // 复制内容也就永远采不到 —— 实测只在启动时抓到过一次。
                // 改成看时钟：距上次采样超过 400ms 就采一次，与消息无关。
                DrainClipboard();
                // 已被 WebView 看过但尚未取走的消息也要唤醒；仅有 SendMessage
                // 到达时不再进入阻塞的 GetMessage，避免关闭管理页后漏处理计时器。
                if (MsgWaitForMultipleObjectsEx(0, nullptr, 200, QS_ALLINPUT, MWMO_INPUTAVAILABLE) == WAIT_TIMEOUT) {
                    continue;
                }
                MSG message{};
                if(!PeekMessageW(&message,nullptr,0,0,PM_REMOVE))continue;
                if(message.message==WM_QUIT){exiting=true;awaitingQuit=false;break;}
                if(message.message==lume::window_ids::ShellWakeMessage){DrainPendingWork();continue;}
                TranslateMessage(&message);lume::platform::windows::ui_stall::Run(message);
            }
            showManager=opening;
        }while(!exiting&&opening);
        todos->SetChanged({});
        if(!lifecycle.Shutdown())result=1;
        diagnosticTray=nullptr;thread=0;CoUninitialize();return result;
    }
    HINSTANCE instance;    DesktopApplicationOptions options;
    LocalSettingsFileStore files;
    diagnostics::Collector diagnostics;
    DiagnosticOperations diagnosticOperations{diagnostics};
    settings::JsonSettingsCodec codec;
    settings::SettingsStore store{files,codec};
    settings::SettingsSnapshot preferences;
    NativeClockRuntime clockRuntime;
    clock::ClockController clock;
    std::shared_ptr<TodoSession> todos;
    CalendarSession calendar;
    TodayTodoSession todayTodo;
    PerformanceSession performance;
    SpectrumSession spectrum;
    AlmanacSession almanac;
    WeatherSession weather;
    OrganizerSession organizer;
    RadialSession radial;
    DockSession dock;
    platform::windows::SystemMediaSession systemMedia;
    ExternalLyrics externalLyrics;
    std::string dockCoverKey;
    std::shared_ptr<const platform::windows::WidgetBitmap> dockCover;
    DynamicIslandSession dynamicIsland;
    lume::platform::windows::MusicCoverResolver islandCovers{[this]{Wake();}};
    IslandMediaAdapter islandMediaAdapter{
        [this](const music::Track& track){return islandCovers.Resolve(track);},
        [this]{return music.CurrentLyrics();},LyricCuesOf};
    lume::platform::windows::TodoSheetWindow islandEditor;
    IslandTodoAdapter islandTodos{todos};
    // One protocol for every page that shows the shared to-do board.
    TodoBoard todoBoard{todos.get(),[this](const std::string& id,calendar::Date day){OpenIslandTodoEditor(id,day);}};
    DesktopIconsSession desktopIcons;
    TaskbarSession taskbar;
    MinimizeAnimationSession minimize;
    ApplicationSettingsSession applicationSettings;
    WallpaperSession wallpaper;
    MusicBackgroundSession musicBackground;
    // 本 fork 新增：B站 MV 背景。独立于背景会话，两者可以同时存在。
    MusicMvSession musicMv{MusicMvOptions(options,[this]{Wake();})};
    // 本 fork 新增：B站 MV 的扫码登录。独立于音乐平台账号，只为 MV 提升画质。
    // 声明在 musicMv 之后：MV 解析开始前要从这里取 cookie。
    BilibiliAccountSession bilibiliAccount{BilibiliAccountOptions{
        options.musicAccounts.root,  // 与平台账号同一加密目录
        options.verification,
        // 验证运行不联网；正常运行时用生产传输。
        options.verification
            ? music::mv::Exchange{}
            : music::mv::Exchange{[](const music::mv::HttpRequest& request, const music::mv::Cancelled& cancelled) {
                  return music::mv::SendBilibili(request, cancelled);
              }},
        [this]{Wake();}}};
    AccountSession account;
    MusicSession music;
    MusicProviderAccountSession musicAccounts;
    MusicOnlineSession musicOnline;
    MusicLibraryWorker musicLibrary;
    MusicDesktopSession musicDesktop;
    NotesSession notes;
    // 本 fork 新增：LX 歌单同步。独立 helper 进程拉取歌单，完成后导入曲库。
    // 声明在协调器之前：协调器的导入端口捕获 this 并在命令到来时调用这些成员，
    // 构造顺序保证 lxSync 先于任何命令就绪。
    lume::platform::windows::LxSyncRunner lxSync{[this]{Wake();}};
    std::wstring lxSyncScript, lxSyncOutput, lxSyncDatabase;
    bool lxSyncActive=false;
    bool lxSyncLyricsOnly=false;
    // 本 fork：当前这轮 helper 是不是「列出歌单」。
    bool listPending=false;
    nlohmann::json lxSyncState={{"active",false},{"stage","download"},{"done",0},{"total",0}};
    // 本 fork 新增：剪贴板历史。架子卡片读它，复制回填也走它。
    lume::platform::windows::clipboard::History clipboardHistory;
    unsigned long clipboardSequence=0;
    bool clipboardEnabled=true;
    // 本 fork：Load() 完成前不采样、不写盘；读失败时的重试计数。
    bool clipboardHistoryReady=false;
    int clipboardRetries=0;
    unsigned long clipboardRetrySequence=0;
    // 本 fork：音乐卡上的「钉住」由岛会话自持并持久化（dynamic-island-preferences-display.json）。
    // 历史落盘位置，与其它音乐偏好同级；空表示不持久化。
    std::filesystem::path clipboardPath;
    std::unique_ptr<lume::platform::windows::clipboard::HistoryWriter> clipboardWriter;
    MusicLibraryCoordinator musicLibraryCoordinator{
        !options.musicLibrary.root.empty(),
        {
            [this](bool visible){musicLibrary.SetVisible(visible);},
            [this](std::size_t offset,std::size_t limit){return musicLibrary.Page(offset,limit);},
            // 本 fork：带搜索词的翻页。
            [this](std::size_t offset,std::size_t limit,std::string query){return musicLibrary.Page(offset,limit,std::move(query));},
            [this](std::string id){return musicLibrary.Remove(std::move(id));},
            [this](std::string id,MusicLibraryPlaybackAction action){return musicLibrary.Play(std::move(id),action);},
            [this](const music::MusicSnapshot& snapshot){return musicLibrary.SaveQueue(snapshot);},
            // 本 fork：按页面列表的排序组成播放队列。
            [this](std::string id,std::vector<std::string> order){return musicLibrary.PlayOrdered(std::move(id),std::move(order));}
        },
        {
            [this]{return music.Snapshot().session;},
            [this](const music::MusicSnapshot& snapshot){music.RestoreQueue(snapshot,true);},
            [this](std::vector<music::Track> tracks,std::string id){music.PlayTracks(std::move(tracks),std::move(id),true);},
            [this](std::vector<music::Track> tracks,bool insertNext){music.EnqueueTracks(std::move(tracks),insertNext,true);}
        },[this](const std::wstring& state){Post(state);},
        {
            // 本 fork 新增的导入端口。顺序必须与 ImportPort 的字段一致：
            // syncLx、listLists、syncLxList、importFolder、syncRunning。
            [this]{StartLxSync();},
            [this]{ListLxPlaylists();},
            [this](const std::string& id){StartLxSync(id);},
            [this]{ImportFolder();},
            [this]{return lxSync.Running();},
            [this](const std::string& id){StartLxSync(id,true);},
            [this]{ChooseLxSyncFolder();},
            [this]{return ReadLxResolver();},
            [this](const std::string& value){return SaveLxResolver(value);}
        }};
    MusicPreferencesSession musicPreferences;
    MusicFontAssetSession musicFonts;
    // 本 fork 新增：桌面歌词大卡片。打开时不阻塞壳层，页面先空着再要快照。
    // 声明在 musicPreferences/musicFonts 之后：卡片的消息分发会用到它们。
    MusicPageSession musicPage;
    std::string musicPageLyricsKey;
    bool musicPageLyricsSent=false;
    std::wstring musicPagePreferencesSent,musicPageBackgroundSent;
    // 本 fork：MV 状态帧按内容去重，避免每帧解析都重发一遍。
    std::wstring musicMvSent;
    // 本 fork：用户在 B站登录面板里选的画质上限。登录后用它给 MV 解析定档。
    // 默认取最高档：有些 MV 本来就是 4K/HDR，压到 1080P 会让它们永远出不来；
    // 视频实际没有那一档时，解析器会按返回的轨道降级。
    int bilibiliQuality=127;
    // 上一次推给页面的登录状态，用来只在变化时推送并同步 cookie。
    std::wstring bilibiliSent;
    // 上一帧发出时页面是否已经就绪。就绪后的第一帧必须重发一次：
    // 登录态可能在页面加载完成之前就恢复了，那一帧会被 WebView 丢掉。
    bool bilibiliPageReady=false;
    // 卡片窗口单独一份去重记录：它和主窗口的页面不是同一个 WebView。
    std::wstring bilibiliCardSent;
    // 本 fork 新增：脱离应用的悬浮 MV 窗口。它是独立顶层窗口，能把画面显示在
    // 任何程序之上；状态仍由 musicMv 提供，这里只负责显示。
    platform::windows::MusicMvWindow musicMvWindow;
    bool musicMvWindowWanted=false;
    UpdateNotificationSession updateNotifications;
    std::deque<ui::MusicPageCommand> musicCommands;
    LocalReminderRuntime reminders;
    WebViewPageWindow window;
    std::optional<ManagerPage> navigation;
    ApplicationTray* diagnosticTray=nullptr;
    ULONGLONG lastDiagnosticNotice=0;
    bool openDiagnosticsOnNext=false;
    ULONGLONG dockNotRunningSince=0;
    bool radialShortcutSettings=false;
    DWORD thread=0;
    MaterialCapturePermissionSession materialPermission;
    // 本 fork：上次剪贴板采样时间。
    unsigned long long lastClipboardPoll=0;
    bool visible=false,ready=false,opening=false,exiting=false,ran=false,awaitingQuit=false,remindersStarted=false;
    std::map<std::string,std::string> tracedStates;
    DiagnosticJobSession diagnosticJobs;
    DesktopServiceLifecycle lifecycle;
};
// 本 fork：剪贴板轮询的静态转发目标。同一时刻只有一个壳层实例。
DesktopApplication::DesktopApplication(HINSTANCE instance,DesktopApplicationOptions options):state_(std::make_unique<State>(instance,std::move(options))){}
DesktopApplication::~DesktopApplication()=default;
int DesktopApplication::Run(){return state_->Run();}
void DesktopApplication::Dispatch(ui::PageCommand command){state_->Dispatch(command);}
void DesktopApplication::Open(ManagerPage page){state_->Open(page);}
void DesktopApplication::CloseManager(){state_->CloseManager();}
void DesktopApplication::Exit(){state_->Exit();}
void DesktopApplication::OnTray(TrayAction action){state_->Tray(action);}
bool DesktopApplication::ClockRunning()const{return state_->clock.Running();}
bool DesktopApplication::CalendarRunning()const{return state_->calendar.Running();}
HWND DesktopApplication::CalendarHandle()const{return state_->calendar.Handle();}
HWND DesktopApplication::ManagerHandle()const{return state_->window.Handle();}
bool DesktopApplication::ManagerReady()const{return state_->ready&&state_->window.Handle();}
}
int RunDesktopApplication(HINSTANCE instance){
    const auto launch=lume::platform::windows::CurrentShellLaunch();
    if(launch.kind==lume::platform::windows::ShellLaunchKind::Invalid)return 2;
    HANDLE singleton=CreateMutexW(nullptr,TRUE,L"Local\\LumeNativeShell1021");
    if(!singleton)return 1;
    if(GetLastError()==ERROR_ALREADY_EXISTS){
        HWND existing=FindWindowW(lume::window_ids::TrayClass,nullptr);
        if(launch.kind==lume::platform::windows::ShellLaunchKind::LoginCallback) {
            const auto deadline=GetTickCount64()+2000;
            while(!existing&&GetTickCount64()<deadline){Sleep(40);existing=FindWindowW(lume::window_ids::TrayClass,nullptr);}
            const bool forwarded=lume::platform::windows::ForwardLoginActivation(existing,launch.callback);
            CloseHandle(singleton);return forwarded?0:2;
        }
        if(existing&&launch.kind!=lume::platform::windows::ShellLaunchKind::TrayOnly)PostMessageW(existing,lume::window_ids::TrayOpenMessage,0,0);
        CloseHandle(singleton);return 0;
    }
    lume::shell::DesktopApplicationOptions options;
    // Before anything resolves a data path: honour a folder chosen in Settings.
    std::string dataMoveError;
    lume::platform::windows::ApplyPendingDataMove(dataMoveError);
    if(const auto dataRoot=lume::platform::windows::GetUserDataRootPath();!dataRoot.empty())
        lume::platform::windows::diag::Initialize(std::filesystem::u8path(dataRoot)/L"Diagnostics");
    lume::platform::windows::diag::InstallCrashHandler();
    lume::platform::windows::diag::Log("app",std::string("Lume ")+lume::application_settings::CurrentVersion+" started"+
        (launch.kind==lume::platform::windows::ShellLaunchKind::TrayOnly?" at sign-in (tray only)":"")+", pid "+std::to_string(GetCurrentProcessId()));
    // The environment once per run, off the startup path.
    std::thread([]{
        try {
            const auto system=lume::shell::DescribeSystem();
            lume::platform::windows::diag::Log("app","environment "+nlohmann::json{{"windows",system["windows"]},{"gpus",system["hardware"]["gpus"]},
                {"displays",system["displays"]},{"appearance",system["appearance"]},{"shell",system["shell"]}}.dump(-1,' ',false,nlohmann::json::error_handler_t::replace));
        } catch(...) {lume::platform::windows::diag::Log("app","caught: environment snapshot");}
    }).detach();
    options.startHidden=launch.kind==lume::platform::windows::ShellLaunchKind::TrayOnly;
    // Temporary product visibility only; saved radial and notes files remain
    // untouched so both features can be restored for the next iteration.
    options.radialVisible=false;
    options.notesVisible=false;
    // The macOS minimize animation is likewise set aside for now: no entry, not
    // started, its preferences kept.
    options.minimizeVisible=false;
    options.initialLoginCallback=launch.callback;
    options.applicationSettings.preferencesPath=lume::platform::windows::GetApplicationSettingsPath();
    // The settings page only displays these; resolved here so the session stays
    // free of platform dependencies.
    options.applicationSettings.dataDirectory=lume::platform::windows::GetUserDataRootPath();
    options.applicationSettings.setDataDirectory=[](const std::string& chosen){
        return lume::platform::windows::SetDataDirectoryChoice(chosen);
    };
    options.applicationSettings.wallpaperDirectory=[](const std::string& preferred){
        return lume::platform::windows::GetWallpaperRootPath(preferred);
    };
    options.diagnosticsPath=lume::platform::windows::GetDiagnosticsPath();
    if(!options.applicationSettings.preferencesPath.empty())
        options.updateNotification.statePath=(std::filesystem::u8path(options.applicationSettings.preferencesPath).parent_path()/L"update-notification.json").u8string();
    options.accountOptions.storageDirectory=lume::platform::windows::GetAccountRootPath();
    options.clockPreferencesPath=lume::platform::windows::GetUiPreferencesPath();
    options.calendarPreferencesPath=lume::platform::windows::GetCalendarPreferencesPath();
    options.performancePreferencesPath=lume::platform::windows::GetPerformancePreferencesPath();
    options.spectrumPreferencesPath=lume::platform::windows::GetSpectrumPreferencesPath();
    options.almanacPreferencesPath=lume::platform::windows::GetAlmanacPreferencesPath();
    options.todayTodoPreferencesPath=lume::platform::windows::GetTodayTodoPreferencesPath();
    options.weatherPreferencesPath=lume::platform::windows::GetWeatherPreferencesPath();
    options.organizerPreferencesPath=lume::platform::windows::GetOrganizerPreferencesPath();
    options.radial.preferencesPath=lume::platform::windows::GetRadialPreferencesPath();
    options.dock.preferencesPath=lume::platform::windows::GetDockPreferencesPath();
    options.dynamicIslandPreferencesPath=lume::platform::windows::GetDynamicIslandPreferencesPath();
    options.desktopIconsPreferencesPath=lume::platform::windows::GetDesktopIconsPreferencesPath();
    options.taskbarPaths.stateFile=lume::platform::windows::GetTaskbarPreferencesPath();
    if(!options.taskbarPaths.stateFile.empty())
        options.taskbarPaths.cacheRoot=std::filesystem::u8path(options.taskbarPaths.stateFile).parent_path()/L"native-taskbar-runtime";
    std::wstring executable(32768,L'\0');
    const auto executableLength=GetModuleFileNameW(nullptr,executable.data(),static_cast<DWORD>(executable.size()));
    if(executableLength&&executableLength<executable.size()) {
        executable.resize(executableLength);
        options.taskbarPaths.payloadRoot=std::filesystem::path(executable).parent_path()/L"taskbar-runtime";
        options.wallpaperOptions.executable=(std::filesystem::path(executable).parent_path()/L"wallpaper-runtime"/L"mpv.exe").wstring();
        options.music.executable=(std::filesystem::path(executable).parent_path()/L"LumeMusicHost.exe").wstring();
    }
    // 音符律动 melody analysis: whole-song decode and analysis on the session worker.
    options.music.analyzeScore=[](const std::string& source,const std::function<bool()>& cancelled){
        const auto audio=lume::music::DecodeScoreAudio(source,cancelled);
        return audio.mono.empty()?lume::music::MelodyAnalysis{}:lume::music::AnalyzeMelody(audio.mono,audio.rate,cancelled);
    };
    options.taskbarPaths.allowSystemEffects=true;
    options.minimizePreferencesPath=lume::platform::windows::GetMinimizePreferencesPath();
    options.musicPreferencesPath=lume::platform::windows::GetMusicPreferencesPath();
    if(!options.musicPreferencesPath.empty()) {
        const auto directory=std::filesystem::u8path(options.musicPreferencesPath).parent_path();
        options.musicLibrary.root=directory/L"music-library";
        options.musicDesktop.path=(directory/L"music-widget.json").u8string();
        options.musicPagePath=(directory/L"music-page.json").u8string();
        options.notesPath=(directory/L"notes.json").u8string();
        options.notesWidgetPath=(directory/L"notes-widget.json").u8string();
    }
    if(!options.musicPreferencesPath.empty())
        options.musicAccounts.root=std::filesystem::u8path(options.musicPreferencesPath).parent_path()/L"music-accounts";
    // Folia-style login self-check: name the broken link (DNS/IPv6/TLS/timeout/proxy).
    options.musicAccounts.diagnoseHost=[](const std::string& host){
        return lume::platform::windows::LoginVerdictToken(lume::platform::windows::DiagnoseLoginHost(host));
    };
    if(!options.musicPreferencesPath.empty())
        options.musicFonts.root=std::filesystem::u8path(options.musicPreferencesPath).parent_path()/L"music-fonts";
    options.musicBackground.root=lume::platform::windows::GetMusicBackgroundRootPath();
    options.musicBackground.statePath=lume::platform::windows::GetMusicBackgroundPreferencesPath();
    // The wallpaper folder is resolved once, before any window exists: an
    // explicit choice from Settings wins, otherwise it follows the program.
    std::string wallpaperDirectory;
    if(!options.applicationSettings.preferencesPath.empty()){
        lume::platform::windows::LocalSettingsFileStore settingsFile;
        std::string bytes;
        if(settingsFile.Read(options.applicationSettings.preferencesPath,bytes)){
            const auto decoded=lume::application_settings::DecodePreferences(bytes);
            if(decoded.error.empty())wallpaperDirectory=decoded.preferences.wallpaperDirectory;
        }
    }
    options.wallpaperOptions.root=lume::platform::windows::GetWallpaperRootPath(wallpaperDirectory);
    int result=1;
    {lume::shell::DesktopApplication app(instance,std::move(options));result=app.Run();}
    lume::platform::windows::diag::Log("app","exited, code "+std::to_string(result));
    ReleaseMutex(singleton);CloseHandle(singleton);return result;
}
