// Self-updater of the mod launcher (see update.cpp).
#pragma once
#include <string>
#include <vector>

namespace r6v2 {

struct UpdateOptions {
    bool enabled = true;
    std::wstring why;                                // reason when disabled (logged)
    std::wstring api = L"https://api.github.com";   // --update-api (test hook: local fake GitHub)
};
enum class UpdateResult { Continue, Relaunched };

// Checks GitHub for a newer release and installs it in place. Relaunched: the new launcher ran with the
// same options and exitCode is its exit code (this process should return it).
UpdateResult RunUpdater(const UpdateOptions& o, const std::vector<std::wstring>& args, int& exitCode);
void CleanupOldFiles();
bool UpdatesPostponed();
void SetUpdatesPostponed(bool on);

} // namespace r6v2
