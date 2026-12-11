#include "core/ui/music_library_protocol.h"
#include <iostream>

int main() {
    using lume::ui::ParseMusicLibraryCommand;
    if (!ParseMusicLibraryCommand(LR"({"version":1,"scope":"music-library","action":"snapshot"})") ||
        !ParseMusicLibraryCommand(LR"({"version":1,"scope":"music-library","action":"choose-lx-folder"})") ||
        !ParseMusicLibraryCommand(LR"({"version":1,"scope":"music-library","action":"play","id":"local-123"})") ||
        !ParseMusicLibraryCommand(LR"({"version":1,"scope":"music-library","action":"page","offset":100,"limit":100})") ||
        !ParseMusicLibraryCommand(LR"({"version":1,"scope":"music-library","action":"sync-lx-lyrics","id":"fixture"})"))
        return 1;
    {
        // A play may carry the list order: comma-separated local ids, unique, containing the id.
        const auto ordered = ParseMusicLibraryCommand(
            LR"({"version":1,"scope":"music-library","action":"play","id":"local-2","order":"local-3,local-2,local-1"})");
        if (!ordered || ordered->id != "local-2" || ordered->order.size() != 3 || ordered->order[0] != "local-3" ||
            ordered->order[2] != "local-1") return 1;
        // 512 hash-length ids fit; the message is larger than the 4 KiB cap of the other commands.
        std::wstring many;
        for (int i = 0; i < 512; ++i) many += (i ? L"," : L"") + std::wstring(L"local-1234567890123456") + std::to_wstring(1000 + i);
        const auto big = ParseMusicLibraryCommand(
            L"{\"version\":1,\"scope\":\"music-library\",\"action\":\"play\",\"id\":\"local-12345678901234561000\",\"order\":\"" + many + L"\"}");
        if (!big || big->order.size() != 512) return 1;
        if (ParseMusicLibraryCommand(
            L"{\"version\":1,\"scope\":\"music-library\",\"action\":\"play\",\"id\":\"local-1\",\"order\":\"" + many + L",local-1\"}"))
            return 1;  // 513 ids
        // Large non-play messages keep the 4 KiB bound.
        if (ParseMusicLibraryCommand(L"{\"version\":1,\"scope\":\"music-library\",\"action\":\"page\",\"offset\":0,\"limit\":1,\"query\":\"" +
            std::wstring(5000, L'a') + L"\"}")) return 1;
    }
    for (const auto* value : {
        LR"({"version":1,"scope":"music-library","action":"play","id":"local-1","order":"local-2,local-3"})",
        LR"({"version":1,"scope":"music-library","action":"play","id":"local-1","order":"local-1,local-1"})",
        LR"({"version":1,"scope":"music-library","action":"play","id":"local-1","order":"local-1,C:/private.mp3"})",
        LR"({"version":1,"scope":"music-library","action":"play","id":"local-1","order":"local-1,"})",
        LR"({"version":1,"scope":"music-library","action":"play","id":"local-1","order":""})",
        LR"({"version":1,"scope":"music-library","action":"play","id":"local-1","order":["local-1"]})",
        LR"({"version":1,"scope":"music-library","action":"enqueue","id":"local-1","order":"local-1"})",
        LR"({"version":1,"scope":"music-library","action":"play","id":"C:/private.mp3"})",
        LR"({"version":1,"scope":"music-library","action":"play","id":"local-1","path":"secret"})",
        LR"({"version":1,"scope":"music-library","action":"play","id":"local-1","id":"local-2"})",
        LR"({"version":1,"scope":"music-library","action":"play","id":"netease-1"})",
        LR"({"version":1,"scope":"music-library","action":"page","offset":-1,"limit":100})",
        LR"({"version":1,"scope":"music-library","action":"page","offset":0,"limit":4097})",
        LR"({"version":1,"scope":"music-library","action":"sync-lx-lyrics","id":""})",
        LR"({"version":1,"scope":"music-library","action":"sync-lx-lyrics","id":"fixture","path":"private"})",
        LR"({"version":1,"scope":"music-library","action":"choose-lx-folder","path":"private"})",
        LR"({"version":1,"scope":"music-library","action":"visibility","visible":1})"})
        if (ParseMusicLibraryCommand(value)) return 1;
    std::cout << "music library protocol passed\n";
}
