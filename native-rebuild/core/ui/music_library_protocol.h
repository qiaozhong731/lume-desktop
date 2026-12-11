#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace lume::ui {
struct MusicLibraryCommand {
    std::string action;
    std::string id;
    std::size_t offset = 0;
    std::size_t limit = 100;
    // 本 fork：大小写不敏感的子串，由本机在整库上匹配，而不只是当前这一页。
    std::string query;
    // User-configured LX audio resolver URL template. It stays on the local
    // machine and is persisted beside lxsync.py.
    std::string resolver;
    bool visible = false;
    // 本 fork：play 可附带页面列表当前的顺序（最多 kMaxMusicLibraryOrder 个本地 id，含 id 本身），
    // 播放队列按这个顺序排列，和列表的排序一致。
    std::vector<std::string> order;
};
inline constexpr std::size_t kMaxMusicLibraryOrder = 512;

std::optional<MusicLibraryCommand> ParseMusicLibraryCommand(std::wstring_view) noexcept;
} // namespace lume::ui
