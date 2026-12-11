#include "apps/shell/music_library_coordinator.h"
#include "platform/windows/diagnostics/runtime_log.h"
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>

namespace lume::shell {
MusicLibraryCoordinator::MusicLibraryCoordinator(bool available, LibraryPort library, PlaybackPort playback, Post post,
                                                 ImportPort import)
    : available_(available), library_(std::move(library)), playback_(std::move(playback)),
      import_(std::move(import)), post_(std::move(post)) {}

void MusicLibraryCoordinator::Command(const ui::MusicLibraryCommand& command) {
    if (command.action == "visibility") {
        library_.setVisible(command.visible);
        return;
    }
    // 导入动作先于 available_ 判定：同步由独立进程完成，不依赖库已就绪。
    if (command.action == "import-folder") {
        if (import_.importFolder) import_.importFolder();
        else Failure("unavailable");
        return;
    }
    if (command.action == "choose-lx-folder") {
        if (import_.syncRunning && import_.syncRunning()) { Failure("busy"); return; }
        if (import_.chooseLxFolder) import_.chooseLxFolder();
        else Failure("unavailable");
        return;
    }
    if (command.action == "set-lx-resolver") {
        if (!import_.setLxResolver || !import_.setLxResolver(command.resolver)) { Failure("resolver-save-failed"); return; }
        auto json = state_;
        json["lxResolver"] = command.resolver;
        json["error"] = "";
        const auto bytes = json.dump();
        Publish(std::wstring(bytes.begin(), bytes.end()));
        return;
    }
    if (command.action == "sync-lx") {
        if (!import_.syncLx) { Failure("unavailable"); return; }
        // A running helper is refused rather than queued; the page shows busy.
        if (import_.syncRunning && import_.syncRunning()) { Failure("busy"); return; }
        import_.syncLx();
        return;
    }
    // 本 fork：列出 LX 歌单，供界面选。同样不依赖库是否就绪。
    if (command.action == "list-lists") {
        if (import_.listLists) import_.listLists();
        else Failure("unavailable");
        return;
    }
    // 本 fork：按选定歌单同步。
    if (command.action == "sync-lx-list" || command.action == "sync-lx-lyrics") {
        const auto& start = command.action == "sync-lx-lyrics" ? import_.syncLxLyrics : import_.syncLxList;
        if (!start) { Failure("unavailable"); return; }
        if (import_.syncRunning && import_.syncRunning()) { Failure("busy"); return; }
        start(command.id);
        return;
    }
    if (!available_) { Failure("unavailable"); return; }
    bool accepted = false;
    if (command.action == "snapshot") {
        if (import_.lxResolver) state_["lxResolver"] = import_.lxResolver();
        // The UI sorts the complete bounded library before slicing it into
        // 100-song pages. Returning only the first page here makes every
        // sort and the page count silently ignore the remaining songs.
        accepted = library_.page(0, 4096);
    }
    else if (command.action == "page") {
        // 本 fork：带查询时在整库上匹配，不带时保持原来的页窗口语义。
        accepted = command.query.empty() ? library_.page(command.offset, command.limit)
                                         : (library_.search ? library_.search(command.offset, command.limit, command.query)
                                                            : library_.page(command.offset, command.limit));
    }
    else if (command.action == "remove") accepted = library_.remove(command.id);
    else if (command.action == "play" && !command.order.empty() && library_.playOrdered)
        accepted = library_.playOrdered(command.id, command.order);
    else accepted = library_.play(command.id, command.action == "play" ? MusicLibraryPlaybackAction::Play :
        command.action == "enqueue" ? MusicLibraryPlaybackAction::Enqueue : MusicLibraryPlaybackAction::InsertNext);
    if (!accepted) Failure("busy");
}

// 本 fork 新增：把同步进度并入当前状态并发布。
// 走 Publish 统一递增 revision，页面才会接受这条消息。
void MusicLibraryCoordinator::SetSyncState(const nlohmann::json& sync) {
    auto json = state_;
    json["sync"] = sync;
    if (sync.value("active", false)) json["error"] = "";
    const auto bytes = json.dump(-1, ' ', true);
    Publish(std::wstring(bytes.begin(), bytes.end()));
}

void MusicLibraryCoordinator::SetLists(const nlohmann::json& lists) {
    auto json = state_;
    // 页面期望 state.lists 是 {lists:[...]} 这个对象形态（可选 error）。
    // 之前直接把数组塞进 state.lists，页面的结构校验按对象判断，
    // 收到数组就整条消息判非法，选择框永远不弹。
    json["lists"] = nlohmann::json{{"lists", lists}};
    json["error"] = "";
    const auto bytes = json.dump(-1, ' ', true);
    Publish(std::wstring(bytes.begin(), bytes.end()));
}

void MusicLibraryCoordinator::Failure(const std::string& error) {
    auto json = state_;
    json["error"] = error;
    const auto bytes = json.dump(-1, ' ', true);
    Publish(std::wstring(bytes.begin(), bytes.end()));
}

void MusicLibraryCoordinator::Publish(const std::wstring& state) {
    auto json = nlohmann::json::parse(state);
    if (!json.contains("sync") && state_.contains("sync")) json["sync"] = state_["sync"];
    if (!json.contains("lxResolver") && state_.contains("lxResolver")) json["lxResolver"] = state_["lxResolver"];
    json.erase("scope");
    json["type"] = "music-library-state";
    json["revision"] = ++revision_;
    // Preserve the worker's explicit local media leases. Placeholder IDs,
    // provider URLs and filesystem artwork do not cross the page boundary.
    for (auto& track : json["tracks"]) {
        const auto image = track.value("artwork", std::string{});
        if (image.rfind("http://127.0.0.1:", 0) != 0) track["artwork"] = "";
    }
    state_ = json;
    const auto bytes = json.dump(-1, ' ', true);
    // 本 fork：诊断 —— 每条消息追加一行摘要，能看清页面一共收到过哪些页。
    {
        static const auto dumpPath = [] {
            wchar_t local[MAX_PATH]{};
            const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
            if (!length || length >= MAX_PATH) return std::wstring{};
            std::wstring path(local);
            path += L"\\Lume\\Diagnostics\\music-library-sent.log";
            return path;
        }();
        if (!dumpPath.empty()) {
            std::size_t withArt = 0;
            for (const auto& track : json["tracks"])
                if (!track.value("artwork", std::string{}).empty()) ++withArt;
            char line[256]{};
            std::snprintf(line, sizeof(line), "rev=%llu offset=%zu limit=%zu tracks=%zu art=%zu total=%zu\n",
                static_cast<unsigned long long>(json.value("revision", 0ULL)),
                json.value("offset", std::size_t{0}), json.value("limit", std::size_t{0}),
                json["tracks"].size(), withArt, json.value("total", std::size_t{0}));
            if (auto file = _wfopen(dumpPath.c_str(), L"ab")) {
                fwrite(line, 1, std::strlen(line), file);
                fclose(file);
            }
        }
    }
    post_(std::wstring(bytes.begin(), bytes.end()));
}

void MusicLibraryCoordinator::Process(std::vector<MusicLibraryWorkerResult> results) {
    for (auto& result : results) {
        if (!result.state.empty()) Publish(result.state);
        else if (!result.error.empty()) Failure(result.error);
        if (result.restored && !restored_) {
            restored_ = result.error.empty();
            if (result.restoredQueue && playback_.sessionId() == 0)
                playback_.restoreQueue(*result.restoredQueue);
        }
        if (!result.error.empty()) continue;
        // A folder import that found no playable song carries no queue: keep the current one.
        if (result.action == MusicLibraryPlaybackAction::Play && !result.playTracks.empty())
            playback_.playTracks(std::move(result.playTracks), std::move(result.playId));
        else if (result.action == MusicLibraryPlaybackAction::Enqueue || result.action == MusicLibraryPlaybackAction::InsertNext)
            playback_.enqueueTracks(std::move(result.playTracks), result.action == MusicLibraryPlaybackAction::InsertNext);
    }
}

void MusicLibraryCoordinator::SaveQueue(const music::MusicSnapshot& snapshot) {
    if (restored_ && available_) library_.saveQueue(snapshot);
}
}
