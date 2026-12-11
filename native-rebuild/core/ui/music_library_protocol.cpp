#include "core/ui/music_library_protocol.h"
#include "vendor/nlohmann/json.hpp"
#include <algorithm>
#include <set>

namespace lume::ui {
std::optional<MusicLibraryCommand> ParseMusicLibraryCommand(std::wstring_view message) noexcept {
    try {
        // A play command may carry the list order (up to 512 ids); everything else stays small.
        if (message.size() > 32768) return {};
        bool invalid=false;
        std::set<std::string> keys;
        const auto json = nlohmann::json::parse(message.begin(),message.end(),
            [&](int depth,nlohmann::json::parse_event_t event,nlohmann::json& value) {
                if(depth>1)invalid=true;
                if(event==nlohmann::json::parse_event_t::key&&!keys.insert(value.get<std::string>()).second)
                    invalid=true;
                return true;
            },false);
        if (invalid || !json.is_object() || json.value("scope", "") != "music-library" ||
            !json.at("version").is_number_integer() || json.at("version") != 1 ||
            !json.at("action").is_string()) return {};
        MusicLibraryCommand command;
        command.action = json.at("action").get<std::string>();
        const auto localId = [](const std::string& id) {
            return id.size() > 6 && id.size() <= 96 && id.compare(0, 6, "local-") == 0 &&
                id.find_first_not_of("0123456789", 6) == std::string::npos;
        };
        if (message.size() > 4096 && !(command.action == "play" && json.contains("order"))) return {};
        if (command.action == "play" && json.contains("order")) {
            // 本 fork：列表顺序，逗号分隔的本地 id；必须包含要播放的那首，且不重复。
            if (json.size() != 5 || !json.at("id").is_string() || !json.at("order").is_string()) return {};
            command.id = json.at("id").get<std::string>();
            if (!localId(command.id)) return {};
            const auto text = json.at("order").get<std::string>();
            std::set<std::string> seen;
            std::size_t start = 0;
            while (start <= text.size()) {
                const auto end = std::min(text.find(',', start), text.size());
                auto item = text.substr(start, end - start);
                if (!localId(item) || !seen.insert(item).second || command.order.size() >= kMaxMusicLibraryOrder) return {};
                command.order.push_back(std::move(item));
                start = end + 1;
            }
            if (!seen.count(command.id)) return {};
            return command;
        }
        if (command.action == "snapshot") {
            if (json.size() != 3) return {};
        } else if (command.action == "page") {
            // 本 fork：query 可选，无过滤时保持较短的写法。
            if ((json.size() != 5 && json.size() != 6) || !json.at("offset").is_number_integer() ||
                !json.at("limit").is_number_integer()) return {};
            const auto offset = json.at("offset").get<std::int64_t>();
            const auto limit = json.at("limit").get<std::int64_t>();
            // 本 fork：一次可以取更多。曲库不大，分页反而让翻歌很麻烦，
            // 页面上直接显示全部。上限放到 4096 与 offset 一致。
            if (offset < 0 || offset > 65536 || limit < 1 || limit > 4096) return {};
            command.offset = static_cast<std::size_t>(offset);
            command.limit = static_cast<std::size_t>(limit);
            if (json.size() == 6) {
                if (!json.at("query").is_string()) return {};
                command.query = json.at("query").get<std::string>();
                if (command.query.size() > 128) return {};
            }
        } else if (command.action == "visibility") {
            if (json.size() != 4 || !json.at("visible").is_boolean()) return {};
            command.visible = json.at("visible").get<bool>();
        } else if (command.action == "play" || command.action == "enqueue" ||
                   command.action == "insertNext" || command.action == "remove") {
            if (json.size() != 4 || !json.at("id").is_string()) return {};
            command.id = json.at("id").get<std::string>();
            if (command.id.size() <= 6 || command.id.size() > 96 || command.id.compare(0,6,"local-")!=0 ||
                command.id.find_first_not_of("0123456789",6) != std::string::npos)
                return {};
        } else if (command.action == "sync-lx" || command.action == "import-folder" ||
                   command.action == "list-lists" || command.action == "choose-lx-folder") {
            // 本 fork 新增：同步 LX 歌单、导入文件夹、列出歌单都是无参命令。
            if (json.size() != 3) return {};
        } else if (command.action == "sync-lx-list" || command.action == "sync-lx-lyrics") {
            // 本 fork：按选定的歌单同步，带一个歌单 id。
            if (json.size() != 4 || !json.at("id").is_string()) return {};
            command.id = json.at("id").get<std::string>();
            if (command.id.empty() || command.id.size() > 128) return {};
        } else if (command.action == "set-lx-resolver") {
            if (json.size() != 4 || !json.at("resolver").is_string()) return {};
            command.resolver = json.at("resolver").get<std::string>();
            if (command.resolver.size() > 2048 || command.resolver.find_first_of("\r\n") != std::string::npos ||
                command.resolver.find('\0') != std::string::npos)
                return {};
        } else return {};
        return command;
    } catch (...) { return {}; }
}
} // namespace lume::ui
