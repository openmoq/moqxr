#pragma once

// The bound on how long close() waits for stream data to drain, shared by every
// transport. No QUIC stack types here: picoquic_close_drain.h adds the
// picoquic send-side inspection on top.

#include <algorithm>
#include <chrono>

namespace openmoq::publisher::transport {

// Fallback bound on how long close() waits for queued/in-flight stream data
// to be delivered and acknowledged when no delivery timeout was negotiated
// on the session.
inline constexpr std::chrono::milliseconds kDefaultCloseDrainTimeout{10000};

// Ceiling on the negotiated bound. delivery_timeout_ms arrives as an
// arbitrary varint chosen by the peer; without a clamp a relay advertising a
// huge value pins close() (and the thread joining the packet loop) for that
// long whenever it also stops acknowledging data.
inline constexpr std::chrono::milliseconds kMaxCloseDrainTimeout{30000};

// Per-connection bookkeeping for a deferred close. Owned by the client Impl.
// `bound` and `deadline` are written under the Impl mutex (note_delivery_
// timeout() / close()); `timeout_logged` is only touched from the packet-loop
// thread.
struct CloseDrainTracker {
    // Largest delivery timeout negotiated on the session, or the fallback.
    std::chrono::milliseconds bound = kDefaultCloseDrainTimeout;
    bool bound_negotiated = false;
    std::chrono::steady_clock::time_point deadline{};
    bool timeout_logged = false;

    void reset() {
        bound = kDefaultCloseDrainTimeout;
        bound_negotiated = false;
        deadline = {};
        timeout_logged = false;
    }

    // draft-18 10.11: wait "the larger of" the negotiated delivery timeouts.
    void note_delivery_timeout(std::chrono::milliseconds timeout) {
        if (timeout <= std::chrono::milliseconds::zero()) {
            return;
        }
        // Parenthesised: picoquic_internal.h can pull in windows.h on MSVC, whose
        // max()/min() macros would otherwise mangle the calls.
        timeout = (std::min)(timeout, kMaxCloseDrainTimeout);
        bound = bound_negotiated ? (std::max)(bound, timeout) : timeout;
        bound_negotiated = true;
    }

    void arm() { deadline = std::chrono::steady_clock::now() + bound; }
};

}  // namespace openmoq::publisher::transport
