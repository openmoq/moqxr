#pragma once

#include <cstddef>
#include <string>

namespace openmoq::publisher {

// The default bound on the bytes a session keeps for FETCH, across all its
// media tracks: 64 MiB, which holds about 25 s of a 20 Mbit/s track.
inline constexpr std::size_t kDefaultFetchRetentionMaxBytes = 64ULL * 1024 * 1024;

// A window of recent media Objects that a publisher session keeps so that it
// can answer FETCH for them (draft 18 section 10.12), for example from a relay
// that missed an Object in its cache. The window is set in Groups. Zero, the
// default, keeps no media Object, and every media FETCH is declined with
// NOT_SUPPORTED as before.
struct FetchRetention {
    // Keep the last `groups` complete Groups of each media track, besides the
    // Group being published.
    std::size_t groups = 0;
    // The most bytes of Object payload that the session keeps across all its
    // media tracks. When a new Object would exceed it, the oldest Groups go
    // first, whatever the window says.
    std::size_t max_bytes = kDefaultFetchRetentionMaxBytes;

    bool enabled() const { return groups != 0; }
};

// Empty when `retention` is usable, otherwise why it is not.
inline std::string fetch_retention_error(const FetchRetention& retention) {
    if (retention.enabled() && retention.max_bytes == 0) {
        return "fetch retention max_bytes must be greater than zero";
    }
    return {};
}

}  // namespace openmoq::publisher
