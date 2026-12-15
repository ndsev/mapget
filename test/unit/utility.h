#pragma once
#include <chrono>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <thread>

namespace mapget
{

namespace test
{

/** Return immediately if ready, otherwise poll until the test deadline. */
template<typename Predicate>
void waitForCondition(Predicate pred, std::chrono::milliseconds timeout = std::chrono::seconds(30))
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!pred()) {
        if (std::chrono::steady_clock::now() >= deadline)
            throw std::runtime_error("Timeout waiting for condition.");
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

std::string generateTimestampedDirectoryName(const std::string& baseName);

/** Own a newly created private directory; never adopt an existing path or symlink.
 * The parent must be trusted (e.g. the OS temporary directory with sticky/private
 * access); Windows requires an ACL-capable filesystem. */
class TemporaryDirectory
{
public:
    /** Atomically create path with owner-only access, or throw without changing it. */
    explicit TemporaryDirectory(std::filesystem::path path);
    ~TemporaryDirectory();

    TemporaryDirectory(TemporaryDirectory const&) = delete;
    TemporaryDirectory& operator=(TemporaryDirectory const&) = delete;

    std::filesystem::path const& path() const { return path_; }

private:
    std::filesystem::path path_;
};

}  // namespace test

}  // namespace mapget
