#pragma once
#include <filesystem>
#include <string>
#include <cstdint>

namespace lume::platform::windows::denidesk {
struct UpdatePackage {
    std::filesystem::path archive, installed;
    std::string version, commit, sha256;
    std::uint64_t size = 0;
};
struct StagedUpdate {
    std::filesystem::path directory;
    std::string error, manifestSha256;
};
// Requires a prepared DeniDesk installation marker and exact release digest.
// Never launches a downloaded file or changes the live directory.
StagedUpdate Stage(const UpdatePackage&) noexcept;
// Rechecks the original and staged manifests before the two directory moves.
// Retains the old installation in a separate sibling for explicit rollback.
struct CommitResult {
    std::filesystem::path backup;
    std::string error;
};
CommitResult Commit(const UpdatePackage&, const StagedUpdate&) noexcept;
void Discard(const UpdatePackage&, const StagedUpdate&) noexcept;
// Used after a failed launch. Retains the failed new directory as well.
bool RestoreBackup(const std::filesystem::path& installed, const std::filesystem::path& backup) noexcept;
}
