#pragma once
#include "apps/shell/music_library_worker.h"
#include "core/ui/music_library_protocol.h"
#include "vendor/nlohmann/json.hpp"
#include <functional>
#include <string>
#include <vector>

namespace lume::shell {
// UI-thread policy between the library worker, playback and its page. The
// worker keeps file authorization and generations; this coordinator owns the
// restoration gate and the monotonic, sanitized page projection.
class MusicLibraryCoordinator final {
public:
    struct LibraryPort {
        std::function<void(bool)> setVisible;
        std::function<bool(std::size_t, std::size_t)> page;
        // 本 fork：带搜索词的翻页。
        std::function<bool(std::size_t, std::size_t, std::string)> search;
        std::function<bool(std::string)> remove;
        std::function<bool(std::string, MusicLibraryPlaybackAction)> play;
        std::function<bool(const music::MusicSnapshot&)> saveQueue;
        // 本 fork：按页面列表的顺序播放（id 必在 order 中）。
        std::function<bool(std::string, std::vector<std::string>)> playOrdered = {};
    };
    struct PlaybackPort {
        std::function<std::uint64_t()> sessionId;
        std::function<void(const music::MusicSnapshot&)> restoreQueue;
        std::function<void(std::vector<music::Track>, std::string)> playTracks;
        std::function<void(std::vector<music::Track>, bool)> enqueueTracks;
    };
    // 本 fork 新增：LX 歌单同步与文件夹导入。
    // 同步由独立进程完成，这里只负责发起并把进度写回页面状态。
    struct ImportPort {
        std::function<void()> syncLx;
        // 本 fork：列出 LX 歌单；按选定歌单同步。
        std::function<void()> listLists;
        std::function<void(const std::string&)> syncLxList;
        std::function<void()> importFolder;
        // True while the helper process still runs; a second request is refused.
        std::function<bool()> syncRunning;
        std::function<void(const std::string&)> syncLxLyrics;
        std::function<void()> chooseLxFolder;
        std::function<std::string()> lxResolver;
        std::function<bool(const std::string&)> setLxResolver;
    };
    using Post = std::function<void(const std::wstring&)>;

    // Construction stores ports only: no playback, publication or I/O.
    MusicLibraryCoordinator(bool available, LibraryPort, PlaybackPort, Post,
                            ImportPort = {});
    void Command(const ui::MusicLibraryCommand&);
    // Rejected external import requests use the same page ACK policy.
    void Failure(const std::string&);
    void Process(std::vector<MusicLibraryWorkerResult>);
    // Call after desktop/island consumers, and before worker shutdown, as before.
    void SaveQueue(const music::MusicSnapshot&);
    // 本 fork 新增：把同步进度并入下一次发布的状态，由协调器统一递增 revision。
    void SetSyncState(const nlohmann::json&);
    // 本 fork：把 LX 歌单列表随状态发布给页面，页面据此弹选择框。
    void SetLists(const nlohmann::json&);
    bool Restored() const noexcept { return restored_; }
    const nlohmann::json& Snapshot() const noexcept { return state_; }
private:
    void Publish(const std::wstring&);
    bool available_;
    LibraryPort library_;
    PlaybackPort playback_;
    ImportPort import_;
    Post post_;
    std::uint64_t revision_ = 0;
    bool restored_ = false;
    nlohmann::json state_ = {{"version",1},{"type","music-library-state"},{"loaded",false},
        {"error",""},{"total",0},{"offset",0},{"limit",100},{"tracks",nlohmann::json::array()}};
};
}
