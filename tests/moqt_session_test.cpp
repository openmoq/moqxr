#include "openmoq/publisher/cmsf_packager.h"
#include "openmoq/publisher/encoded_sample.h"
#include "openmoq/publisher/cat4moq.h"
#include "cat4moq_wire_test_utils.h"
#include "openmoq/publisher/moq_draft.h"
#include "openmoq/publisher/version.h"
#include "openmoq/publisher/transport/moqt_control_messages.h"
#include "openmoq/publisher/transport/moqt_session.h"

#include <algorithm>
#include <cstdio>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <filesystem>
#include <fstream>
#include <future>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

namespace openmoq::publisher::transport::priority_scheduler_internal {

void set_publisher_priority_for_testing(std::uint64_t request_id,
                                        std::uint8_t priority);
void clear_publisher_priorities_for_testing();
std::uint8_t object_transport_priority_for_testing(
    std::uint8_t subscriber_priority,
    std::uint8_t publisher_priority);
void begin_priority_comparison_count_for_testing();
std::uint64_t end_priority_comparison_count_for_testing();
void begin_generation_availability_storage_tracking_for_testing();
std::size_t end_generation_availability_storage_tracking_for_testing();
void begin_subgroup_completion_storage_tracking_for_testing();
std::size_t end_subgroup_completion_storage_tracking_for_testing();
TransportStatus exercise_terminal_completion_overflow_for_testing(
    PublisherTransport& transport,
    bool renew_peer_stops_after_overflow);

}  // namespace openmoq::publisher::transport::priority_scheduler_internal

namespace openmoq::publisher::live_srt_internal {

openmoq::publisher::TrackDescription hevc_track_for_testing(std::span<const std::uint8_t> keyframe);

}  // namespace openmoq::publisher::live_srt_internal

namespace openmoq::publisher::transport::live_srt_internal {

std::vector<openmoq::publisher::MediaFragment> encode_loc_fragments_for_testing(
    std::span<const openmoq::publisher::MediaFragment> fragments,
    const std::vector<openmoq::publisher::TrackDescription>& tracks,
    std::uint32_t audio_group_frames = 1);

std::string no_srt_tracks_message(MediaPackaging packaging);

TransportStatus exercise_live_srt_publish_flow_for_testing(
    PublisherTransport& transport,
    openmoq::publisher::DraftVersion draft,
    std::size_t* control_poll_count,
    bool trigger_resource_limit,
    std::uint64_t initial_object_timeout_ms,
    std::uint8_t initial_subscriber_priority,
    const NowFunction& now_function,
    const std::function<void()>& after_queue_admission = {},
    bool final_in_subgroup = false);

}  // namespace openmoq::publisher::transport::live_srt_internal

namespace {

using openmoq::publisher::ByteSpan;
using openmoq::publisher::CmsfObject;
using openmoq::publisher::CmsfObjectKind;
using openmoq::publisher::DraftVersion;

// Draft-21 keeps the draft-18 control/request-stream model for everything the
// session tests exercise, so draft-21 cases share draft-18 expectations.
bool draft18_family(DraftVersion draft) {
    return draft == DraftVersion::kDraft18 || openmoq::publisher::is_draft21_or_later(draft);
}
using openmoq::publisher::LiveCatalogMode;
using openmoq::publisher::LocmafVersion;
using openmoq::publisher::LiveObject;
using openmoq::publisher::LiveObjectSource;
using openmoq::publisher::LiveTrack;
using openmoq::publisher::MediaPackaging;
using openmoq::publisher::MsfVersion;
using openmoq::publisher::PublishPlan;
using openmoq::publisher::TrackDescription;
using openmoq::publisher::materialize_publish_plan;
using openmoq::publisher::transport::ConnectionState;
using openmoq::publisher::transport::FailureKind;
using openmoq::publisher::transport::SubscribeMessage;
using openmoq::publisher::transport::SubscribeNamespaceMessage;
using openmoq::publisher::transport::EndpointConfig;
using openmoq::publisher::transport::MoqtSession;
using openmoq::publisher::transport::ObjectWriteDisposition;
using openmoq::publisher::transport::ObjectWriteOptions;
using openmoq::publisher::transport::ObjectWriteResult;
using openmoq::publisher::transport::PublisherTransport;
using openmoq::publisher::transport::StreamDirection;
using openmoq::publisher::transport::TlsConfig;
using openmoq::publisher::transport::TransportStatus;
using openmoq::publisher::transport::decode_varint;
using openmoq::publisher::transport::encode_setup_message;
using openmoq::publisher::transport::encode_server_setup_message;
using openmoq::publisher::transport::encode_varint;

std::vector<std::uint8_t> encode_vi64(std::uint64_t value) {
    if (value <= 127) {
        return {static_cast<std::uint8_t>(value)};
    }
    if (value <= 16383) {
        return {
            static_cast<std::uint8_t>(0x80 | ((value >> 8) & 0x3f)),
            static_cast<std::uint8_t>(value & 0xff),
        };
    }
    if (value <= 2097151ULL) {
        return {
            static_cast<std::uint8_t>(0xc0 | ((value >> 16) & 0x1f)),
            static_cast<std::uint8_t>((value >> 8) & 0xff),
            static_cast<std::uint8_t>(value & 0xff),
        };
    }
    return {
        static_cast<std::uint8_t>(0xe0 | ((value >> 24) & 0x0f)),
        static_cast<std::uint8_t>((value >> 16) & 0xff),
        static_cast<std::uint8_t>((value >> 8) & 0xff),
        static_cast<std::uint8_t>(value & 0xff),
    };
}

std::vector<std::uint8_t> encode_moqint(DraftVersion draft, std::uint64_t value) {
    return (draft == DraftVersion::kDraft17 || draft18_family(draft))
               ? encode_vi64(value)
               : encode_varint(value);
}

void append_bytes(std::vector<std::uint8_t>& out, std::vector<std::uint8_t> bytes) {
    out.insert(out.end(), bytes.begin(), bytes.end());
}

bool decode_vi64(std::span<const std::uint8_t> bytes, std::size_t& offset, std::uint64_t& value) {
    if (offset >= bytes.size()) {
        return false;
    }
    const std::uint8_t first = bytes[offset];
    std::size_t length = 0;
    std::uint8_t prefix_mask = 0;
    if ((first & 0x80) == 0) {
        length = 1;
        prefix_mask = 0x7f;
    } else if ((first & 0xc0) == 0x80) {
        length = 2;
        prefix_mask = 0x3f;
    } else if ((first & 0xe0) == 0xc0) {
        length = 3;
        prefix_mask = 0x1f;
    } else if ((first & 0xf0) == 0xe0) {
        length = 4;
        prefix_mask = 0x0f;
    } else {
        return false;
    }
    if (offset + length > bytes.size()) {
        return false;
    }
    value = first & prefix_mask;
    for (std::size_t i = 1; i < length; ++i) {
        value = (value << 8) | bytes[offset + i];
    }
    offset += length;
    return true;
}

struct MockTransport final : PublisherTransport {
    struct WriteEvent {
        std::uint64_t stream_id = 0;
        std::vector<std::uint8_t> bytes;
        bool fin = false;
        std::size_t reset_count_before_write = 0;
        // When write_clock is set, the time the write happened.
        std::optional<std::chrono::steady_clock::time_point> at;
    };
    struct OpenEvent {
        StreamDirection direction = StreamDirection::kBidirectional;
        std::uint64_t stream_id = 0;
    };
    struct ObjectWriteEvent {
        std::uint64_t stream_id = 0;
        std::vector<std::uint8_t> bytes;
        bool fin = false;
        ObjectWriteOptions options;
    };

    TransportStatus configure(const EndpointConfig& endpoint, const TlsConfig& tls) override {
        endpoint_ = endpoint;
        tls_ = tls;
        return TransportStatus::success();
    }

    TransportStatus connect() override {
        state_ = ConnectionState::kConnected;
        return TransportStatus::success();
    }

    ConnectionState state() const override {
        return state_;
    }

    TransportStatus open_stream(StreamDirection direction, std::uint64_t& stream_id) override {
        if (state_ != ConnectionState::kConnected) {
            return TransportStatus::failure("not connected");
        }

        if (direction == StreamDirection::kUnidirectional && fail_next_uni_open) {
            fail_next_uni_open = false;
            return TransportStatus::failure("injected unidirectional open failure");
        }
        if (direction == StreamDirection::kBidirectional) {
            stream_id = next_bidi_;
            next_bidi_ += 4;
        } else {
            stream_id = next_uni_;
            next_uni_ += 4;
        }
        opens.push_back({direction, stream_id});
        return TransportStatus::success();
    }

    TransportStatus accept_stream(StreamDirection direction,
                                  std::uint64_t& stream_id,
                                  std::chrono::milliseconds timeout) override {
        read_timeouts.push_back(timeout);
        const auto matches_direction = [direction](std::uint64_t id) {
            if (direction == StreamDirection::kBidirectional) {
                return (id & 0x3ULL) == 0x1ULL;
            }
            return (id & 0x3ULL) == 0x3ULL;
        };
        for (const auto& [candidate_stream_id, chunks] : reads) {
            static_cast<void>(chunks);
            if (matches_direction(candidate_stream_id) && !accepted_streams.contains(candidate_stream_id)) {
                accepted_streams.insert(candidate_stream_id);
                stream_id = candidate_stream_id;
                return TransportStatus::success();
            }
        }
        if (on_accept_timeout) {
            on_accept_timeout(*this, direction);
        }
        return TransportStatus::failure("timed out waiting for stream data");
    }

    TransportStatus write_stream(std::uint64_t stream_id,
                                 std::span<const std::uint8_t> bytes,
                                 bool fin) override {
        // A blocked write is released either explicitly or by transport close,
        // mirroring how a real picoquic write unblocks when the connection is
        // torn down.
        while (block_writes.load() && !release_writes.load() &&
               state_ != ConnectionState::kClosed) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        if (state_ == ConnectionState::kClosed) {
            return TransportStatus::failure("transport closed");
        }
        if (fin && failing_fin_streams.contains(stream_id)) {
            return TransportStatus::failure("stream FIN refused");
        }
        writes.push_back({
            .stream_id = stream_id,
            .bytes = std::vector<std::uint8_t>(bytes.begin(), bytes.end()),
            .fin = fin,
            .reset_count_before_write = reset_calls.size(),
            .at = write_clock ? std::optional{write_clock()} : std::nullopt,
        });
        return TransportStatus::success();
    }

    TransportStatus set_reliable_stream_priority(std::uint64_t stream_id,
                                                 std::uint8_t priority) override {
        reliable_stream_priorities.emplace_back(stream_id, priority);
        return TransportStatus::success();
    }

    ObjectWriteResult try_write_object(std::uint64_t stream_id,
                                       std::span<const std::uint8_t> bytes,
                                       bool fin,
                                       ObjectWriteOptions options) override {
        ObjectWriteEvent event{
            .stream_id = stream_id,
            .bytes = std::vector<std::uint8_t>(bytes.begin(), bytes.end()),
            .fin = fin,
            .options = std::move(options),
        };
        object_write_attempts.push_back(event);
        ObjectWriteResult result{ObjectWriteDisposition::kAccepted, {}};
        if (on_try_write_object) {
            result = on_try_write_object(*this, event);
        }
        if (result.disposition != ObjectWriteDisposition::kAccepted) {
            return result;
        }
        const TransportStatus status = write_stream(stream_id, bytes, fin);
        return {
            .disposition = status.ok ? ObjectWriteDisposition::kAccepted
                                     : ObjectWriteDisposition::kFailed,
            .message = std::move(status.message),
        };
    }

    TransportStatus read_stream(std::uint64_t stream_id,
                                std::vector<std::uint8_t>& bytes,
                                bool& fin,
                                std::chrono::milliseconds timeout) override {
        read_timeouts.push_back(timeout);
        ++read_count;
        if (on_read) {
            on_read(*this, stream_id);
        }
        const auto it = reads.find(stream_id);
        if (it == reads.end()) {
            if (!missing_read_error.empty()) {
                return TransportStatus::failure(missing_read_error);
            }
            return timeout == std::chrono::milliseconds(0) ? TransportStatus::failure("timed out waiting for stream data")
                                                           : TransportStatus::failure("no queued read for stream");
        }

        if (it->second.empty()) {
            reads.erase(it);
            return TransportStatus::failure("queued stream had no chunks");
        }

        bytes = it->second.front();
        it->second.erase(it->second.begin());
        fin = it->second.empty() && !keep_open_streams.contains(stream_id);
        if (it->second.empty()) {
            reads.erase(it);
        }
        return TransportStatus::success();
    }

    TransportStatus close(std::uint64_t application_error_code) override {
        last_close_code = application_error_code;
        state_ = ConnectionState::kClosed;
        return TransportStatus::success();
    }

    void note_delivery_timeout(std::chrono::milliseconds timeout) override {
        delivery_timeouts.push_back(timeout);
    }

    bool media_stream_expired(std::uint64_t stream_id) const override {
        return expired_media_streams.contains(stream_id);
    }

    std::vector<std::uint64_t> media_stream_expiry_events() const override {
        if (on_media_stream_expiry_events) {
            on_media_stream_expiry_events();
        }
        return {expired_media_streams.begin(), expired_media_streams.end()};
    }

    void acknowledge_media_stream_expired(std::uint64_t stream_id) override {
        acknowledged_expired_media_streams.push_back(stream_id);
        expired_media_streams.erase(stream_id);
    }

    bool media_stream_peer_stopped(std::uint64_t stream_id) const override {
        return peer_stopped_media_streams.contains(stream_id);
    }

    std::vector<std::uint64_t> media_stream_peer_stop_events() const override {
        return {peer_stopped_media_streams.begin(),
                peer_stopped_media_streams.end()};
    }

    void acknowledge_media_stream_peer_stopped(
        std::uint64_t stream_id) override {
        acknowledged_peer_stopped_media_streams.push_back(stream_id);
        peer_stopped_media_streams.erase(stream_id);
    }

    std::optional<std::uint64_t> stream_peer_reset_error(std::uint64_t stream_id) const override {
        const auto it = peer_reset_errors.find(stream_id);
        return it == peer_reset_errors.end() ? std::nullopt : std::optional<std::uint64_t>(it->second);
    }

    TransportStatus reset_stream(std::uint64_t stream_id, std::uint64_t error_code) override {
        reset_calls.emplace_back(stream_id, error_code);
        if (failing_reset_streams.contains(stream_id)) {
            return TransportStatus::failure("injected subgroup reset failure");
        }
        return TransportStatus::success();
    }

    std::string connection_id() const override {
        return "mock-connection-id";
    }

    EndpointConfig endpoint_;
    TlsConfig tls_;
    ConnectionState state_ = ConnectionState::kIdle;
    std::uint64_t next_bidi_ = 0;
    std::uint64_t next_uni_ = 2;
    std::uint64_t last_close_code = 0;
    bool fail_next_uni_open = false;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> reset_calls;
    std::size_t read_count = 0;
    std::string missing_read_error;
    std::vector<OpenEvent> opens;
    std::vector<WriteEvent> writes;
    std::function<std::chrono::steady_clock::time_point()> write_clock;
    std::vector<ObjectWriteEvent> object_write_attempts;
    std::vector<std::pair<std::uint64_t, std::uint8_t>> reliable_stream_priorities;
    std::vector<std::chrono::milliseconds> read_timeouts;
    std::vector<std::chrono::milliseconds> delivery_timeouts;
    std::set<std::uint64_t> expired_media_streams;
    std::vector<std::uint64_t> acknowledged_expired_media_streams;
    std::set<std::uint64_t> peer_stopped_media_streams;
    // Runs where media dispatch reads peer stops, to inject one there.
    std::function<void()> on_media_stream_expiry_events;
    std::vector<std::uint64_t> acknowledged_peer_stopped_media_streams;
    std::set<std::uint64_t> failing_reset_streams;
    std::set<std::uint64_t> failing_fin_streams;
    // RESET_STREAM codes received from the peer, by stream.
    std::map<std::uint64_t, std::uint64_t> peer_reset_errors;
    std::map<std::uint64_t, std::vector<std::vector<std::uint8_t>>> reads;
    std::set<std::uint64_t> keep_open_streams;
    std::set<std::uint64_t> accepted_streams;
    std::function<void(MockTransport&, StreamDirection)> on_accept_timeout;
    std::function<void(MockTransport&, std::uint64_t)> on_read;
    std::function<ObjectWriteResult(MockTransport&, const ObjectWriteEvent&)>
        on_try_write_object;
    std::atomic<bool> block_writes{false};
    std::atomic<bool> release_writes{false};
};

std::vector<std::size_t> object_write_indices(const MockTransport& transport) {
    std::vector<std::size_t> indices;
    for (std::size_t index = 0; index < transport.writes.size(); ++index) {
        if (transport.writes[index].stream_id != 0) {
            indices.push_back(index);
        }
    }
    return indices;
}

std::size_t control_message_count(const MockTransport& transport, std::uint8_t type) {
    std::size_t count = 0;
    for (const auto& write : transport.writes) {
        if (write.stream_id == 0) {
            std::size_t cursor = 0;
            std::uint64_t decoded_type = 0;
            if (decode_varint(write.bytes, cursor, decoded_type) && decoded_type == type) {
                ++count;
            }
        }
    }
    return count;
}

void append_be16(std::vector<std::uint8_t>& out, std::uint16_t value) {
    out.push_back(static_cast<std::uint8_t>((value >> 8U) & 0xffU));
    out.push_back(static_cast<std::uint8_t>(value & 0xffU));
}

// Control message Length: 16 bits before draft-23, vi64 from draft-23.
void append_control_length(std::vector<std::uint8_t>& out, DraftVersion draft, std::size_t length) {
    if (openmoq::publisher::is_draft23_or_later(draft)) {
        append_bytes(out, encode_moqint(draft, length));
        return;
    }
    append_be16(out, static_cast<std::uint16_t>(length));
}

void append_be32(std::vector<std::uint8_t>& out, std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>((value >> 24U) & 0xffU));
    out.push_back(static_cast<std::uint8_t>((value >> 16U) & 0xffU));
    out.push_back(static_cast<std::uint8_t>((value >> 8U) & 0xffU));
    out.push_back(static_cast<std::uint8_t>(value & 0xffU));
}

std::vector<std::uint8_t> make_box(std::string_view type, std::vector<std::uint8_t> payload) {
    std::vector<std::uint8_t> out;
    out.reserve(8 + payload.size());
    append_be32(out, static_cast<std::uint32_t>(8 + payload.size()));
    out.insert(out.end(), type.begin(), type.end());
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

std::vector<std::uint8_t> make_full_box(std::string_view type, std::vector<std::uint8_t> payload) {
    std::vector<std::uint8_t> full_payload(4, 0);
    full_payload.insert(full_payload.end(), payload.begin(), payload.end());
    return make_box(type, std::move(full_payload));
}

std::vector<std::uint8_t> concat(std::initializer_list<std::vector<std::uint8_t>> boxes) {
    std::vector<std::uint8_t> out;
    for (const auto& box : boxes) {
        out.insert(out.end(), box.begin(), box.end());
    }
    return out;
}

// video_track_count identical avc1 tracks, numbered from track 1.
std::vector<std::uint8_t> make_live_init_mp4(std::uint8_t video_track_count = 1) {
    const auto ftyp = make_box("ftyp", {'i', 's', 'o', '6', 0, 0, 0, 1, 'i', 's', 'o', '6', 'c', 'm', 'f', 'c'});
    const auto mdhd = make_full_box("mdhd",
                                    {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x5d, 0xc0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0});  // timescale 24000 at bytes 8-11
    const auto hdlr = make_full_box("hdlr", {0, 0, 0, 0, 'v', 'i', 'd', 'e', 0, 0, 0, 0});
    auto visual_header = std::vector<std::uint8_t>(78, 0);
    visual_header[24] = 0x01;
    visual_header[25] = 0x40;
    visual_header[26] = 0x00;
    visual_header[27] = 0xf0;
    const auto sample_entry = make_box("avc1", concat({visual_header, make_box("avcC", {1, 100, 0, 12, 0xff})}));
    const auto stsd = make_full_box("stsd", concat({std::vector<std::uint8_t>{0, 0, 0, 1}, sample_entry}));
    const auto stbl = make_box("stbl", stsd);
    const auto minf = make_box("minf", stbl);
    const auto mdia = make_box("mdia", concat({mdhd, hdlr, minf}));
    std::vector<std::uint8_t> traks;
    for (std::uint8_t track_id = 1; track_id <= video_track_count; ++track_id) {
        const auto tkhd = make_full_box("tkhd",
                                        {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, track_id, 0, 0, 0, 0});
        const auto trak = make_box("trak", concat({tkhd, mdia}));
        traks.insert(traks.end(), trak.begin(), trak.end());
    }
    const auto moov = make_box("moov", traks);
    return concat({ftyp, moov});
}

// One CMAF media fragment (moof + 1-byte mdat) for track 1 of make_live_init_mp4(),
// so a live publish actually pushes an object. Box layout mirrors
// tests/live_dash_ingest_test.cpp's make_media_fragment().
std::vector<std::uint8_t> make_live_media_fragment(std::uint32_t decode_time, std::uint8_t payload_byte) {
    auto be32 = [](std::uint32_t value) {
        std::vector<std::uint8_t> out;
        append_be32(out, value);
        return out;
    };
    auto flagged_full_box = [&](std::string_view type, std::uint32_t version_flags, std::vector<std::uint8_t> payload) {
        return make_box(type, concat({be32(version_flags), std::move(payload)}));
    };
    const auto tfhd = flagged_full_box("tfhd", 0x000038, concat({be32(1), be32(1000), be32(1), be32(0x02000000)}));
    const auto tfdt = flagged_full_box("tfdt", 0, be32(decode_time));
    const auto trun = flagged_full_box("trun", 0x000201, concat({be32(1), be32(16), be32(1)}));
    const auto traf = make_box("traf", concat({tfhd, tfdt, trun}));
    const auto moof = make_box("moof", traf);
    const auto mdat = make_box("mdat", {payload_byte});
    return concat({moof, mdat});
}

// CENC fixture builders, ported from tests/cmaf_segmenter_test.cpp (each test
// binary owns its own fixtures in this codebase). Byte layouts must match what
// parse_track_protection and parse_pssh_boxes actually read -- see that file's
// make_frma/make_schm/make_tenc_box/make_sinf for the authoritative version.
std::vector<std::uint8_t> make_frma(const std::string& original_format) {
    return make_box("frma", std::vector<std::uint8_t>(original_format.begin(), original_format.end()));
}

std::vector<std::uint8_t> make_schm(const std::string& scheme_type) {
    std::vector<std::uint8_t> payload(scheme_type.begin(), scheme_type.end());
    append_be32(payload, 0x00010000);
    return make_full_box("schm", payload);
}

std::vector<std::uint8_t> make_tenc_box(std::uint8_t is_protected, std::uint8_t iv_size) {
    std::vector<std::uint8_t> payload{0, 0, is_protected, iv_size};
    const std::vector<std::uint8_t> kid{0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef,
                                        0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef};
    payload.insert(payload.end(), kid.begin(), kid.end());
    return make_full_box("tenc", payload);
}

std::vector<std::uint8_t> make_sinf(const std::string& original_format, const std::string& scheme_type) {
    const auto schi = make_box("schi", make_tenc_box(1, 8));
    return make_box("sinf", concat({make_frma(original_format), make_schm(scheme_type), schi}));
}

// A live init segment (ftyp + moov) describing a single CENC-protected video
// track (encv + sinf/schm/schi/tenc) with no pssh box anywhere -- the CMSF
// 4.1.2 refusal fixture for the stdin live path's build_live_catalog guard.
// Mirrors make_live_init_mp4() above but swaps the avc1 sample entry for an
// encrypted encv one and omits the pssh box that make_encrypted_fragmented_
// test_mp4(false) would otherwise place under moov (not needed here since
// this fixture carries no pssh at all).
std::vector<std::uint8_t> make_live_init_mp4_cenc_no_pssh() {
    const auto ftyp = make_box("ftyp", {'i', 's', 'o', '6', 0, 0, 0, 1, 'i', 's', 'o', '6', 'c', 'm', 'f', 'c'});
    const auto tkhd = make_full_box("tkhd",
                                    {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0});
    const auto mdhd = make_full_box("mdhd",
                                    {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x5d, 0xc0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0});  // timescale 24000 at bytes 8-11
    const auto hdlr = make_full_box("hdlr", {0, 0, 0, 0, 'v', 'i', 'd', 'e', 0, 0, 0, 0});
    auto visual_header = std::vector<std::uint8_t>(78, 0);
    visual_header[24] = 0x01;
    visual_header[25] = 0x40;
    visual_header[26] = 0x00;
    visual_header[27] = 0xf0;
    const auto avcc = make_box("avcC", {1, 100, 0, 12, 0xff});
    const auto sinf = make_sinf("avc1", "cenc");
    const auto sample_entry = make_box("encv", concat({visual_header, avcc, sinf}));
    const auto stsd = make_full_box("stsd", concat({std::vector<std::uint8_t>{0, 0, 0, 1}, sample_entry}));
    const auto stbl = make_box("stbl", stsd);
    const auto minf = make_box("minf", stbl);
    const auto mdia = make_box("mdia", concat({mdhd, hdlr, minf}));
    const auto trak = make_box("trak", concat({tkhd, mdia}));
    const auto moov = make_box("moov", trak);
    return concat({ftyp, moov});
}

std::vector<std::uint8_t> encode_publish_namespace_ok_message(DraftVersion draft, std::uint64_t request_id) {
    std::vector<std::uint8_t> payload;
    if (!draft18_family(draft)) {
        payload = encode_moqint(draft, request_id);
    }
    if (draft == DraftVersion::kDraft16) {
        const std::vector<std::uint8_t> parameter_count = encode_varint(0);
        payload.insert(payload.end(), parameter_count.begin(), parameter_count.end());
    } else if (draft18_family(draft)) {
        const std::vector<std::uint8_t> parameter_count = encode_moqint(draft, 0);
        payload.insert(payload.end(), parameter_count.begin(), parameter_count.end());
    }
    std::vector<std::uint8_t> message = encode_moqint(draft, 0x07);
    append_control_length(message, draft, payload.size());
    message.insert(message.end(), payload.begin(), payload.end());
    return message;
}

std::vector<std::uint8_t> encode_subscribe_namespace_message(DraftVersion draft,
                                                             std::uint64_t request_id,
                                                             std::string_view track_namespace) {
    std::vector<std::uint8_t> payload = encode_moqint(draft, request_id);
    const std::vector<std::uint8_t> tuple_len = encode_moqint(draft, 1);
    const std::vector<std::uint8_t> component_len = encode_moqint(draft, track_namespace.size());
    payload.insert(payload.end(), tuple_len.begin(), tuple_len.end());
    payload.insert(payload.end(), component_len.begin(), component_len.end());
    payload.insert(payload.end(), track_namespace.begin(), track_namespace.end());
    if (draft == DraftVersion::kDraft16) {
        const std::vector<std::uint8_t> subscribe_options = encode_varint(0x02);
        payload.insert(payload.end(), subscribe_options.begin(), subscribe_options.end());
    }
    const std::vector<std::uint8_t> parameter_count = encode_moqint(draft, 0);
    payload.insert(payload.end(), parameter_count.begin(), parameter_count.end());

    std::vector<std::uint8_t> message = encode_moqint(draft, draft18_family(draft) ? 0x50 : 0x11);
    if (draft == DraftVersion::kDraft16 || draft18_family(draft)) {
        append_control_length(message, draft, payload.size());
    } else {
        const std::vector<std::uint8_t> length = encode_varint(payload.size());
        message.insert(message.end(), length.begin(), length.end());
    }
    message.insert(message.end(), payload.begin(), payload.end());
    return message;
}

std::vector<std::uint8_t> encode_draft18_family_filter_value(DraftVersion draft,
                                                            std::uint64_t filter_type,
                                                            std::size_t start_group_id,
                                                            std::size_t start_object_id,
                                                            std::size_t end_group_id,
                                                            std::optional<std::size_t> end_object_id = std::nullopt) {
    std::vector<std::uint8_t> filter;
    if (draft == DraftVersion::kDraft22) {
        const auto type = filter_type == 0 ? 0 : filter_type == 1 ? 1 : filter_type == 2 ? 5 :
                          filter_type == 3 ? 2 : end_object_id ? 4 : 3;
        append_bytes(filter, encode_moqint(draft, type));
        if (type == 1) append_bytes(filter, encode_moqint(draft, 0));
        if (type >= 2 && type <= 4) {
            append_bytes(filter, encode_moqint(draft, start_group_id));
            append_bytes(filter, encode_moqint(draft, start_object_id));
            if (type >= 3) append_bytes(filter, encode_moqint(draft, end_group_id - start_group_id));
            if (type == 4) append_bytes(filter, encode_moqint(draft, *end_object_id));
        }
        return filter;
    }
    if (openmoq::publisher::is_draft21_or_later(draft)) {
        // Draft-21 LOCATION_FILTER: field count, not a Filter Type, selects the form.
        switch (filter_type) {
            case 0x01:
                append_bytes(filter, encode_moqint(draft, 0));
                break;
            case 0x02:
                append_bytes(filter, encode_moqint(draft, 0));
                append_bytes(filter, encode_moqint(draft, 0));
                break;
            default:
                append_bytes(filter, encode_moqint(draft, start_group_id));
                append_bytes(filter, encode_moqint(draft, start_object_id));
                if (filter_type == 0x04) {
                    append_bytes(filter, encode_moqint(draft, end_group_id - start_group_id));
                    if (end_object_id.has_value()) {
                        append_bytes(filter, encode_moqint(draft, *end_object_id));
                    }
                }
                break;
        }
        return filter;
    }
    append_bytes(filter, encode_moqint(draft, filter_type));
    if (filter_type == 0x03 || filter_type == 0x04) {
        append_bytes(filter, encode_moqint(draft, start_group_id));
        append_bytes(filter, encode_moqint(draft, start_object_id));
        if (filter_type == 0x04) {
            // Drafts 17/18 encode End Group Delta; draft 16 the absolute End Group.
            const bool delta = draft == DraftVersion::kDraft17 || draft == DraftVersion::kDraft18;
            append_bytes(filter, encode_moqint(draft, delta ? end_group_id - start_group_id : end_group_id));
        }
    }
    return filter;
}

std::vector<std::uint8_t> encode_subscribe_message(std::uint64_t request_id,
                                                   std::string_view track_namespace,
                                                   std::string_view track_name,
                                                   std::uint8_t forward,
                                                   DraftVersion draft = DraftVersion::kDraft14,
                                                   std::uint64_t delivery_timeout_ms = 0,
                                                   std::uint64_t subgroup_delivery_timeout_ms = 0,
                                                   std::uint8_t subscriber_priority = 128,
                                                   std::uint8_t group_order = 0,
                                                   std::size_t start_group_id = 0,
                                                   std::size_t start_object_id = 0,
                                                   std::uint64_t filter_type_value = 0x03,
                                                   std::size_t end_group_id = 0,
                                                   std::optional<std::size_t> end_object_id = std::nullopt,
                                                   bool fill_parameters = false) {
    std::vector<std::uint8_t> payload = encode_moqint(draft, request_id);
    if (draft == DraftVersion::kDraft17) {
        append_bytes(payload, encode_moqint(draft, 0));
    }
    const std::vector<std::uint8_t> tuple_len = encode_moqint(draft, 1);
    const std::vector<std::uint8_t> component_len = encode_moqint(draft, track_namespace.size());
    payload.insert(payload.end(), tuple_len.begin(), tuple_len.end());
    payload.insert(payload.end(), component_len.begin(), component_len.end());
    payload.insert(payload.end(), track_namespace.begin(), track_namespace.end());
    const std::vector<std::uint8_t> track_name_length = encode_moqint(draft, track_name.size());
    payload.insert(payload.end(), track_name_length.begin(), track_name_length.end());
    payload.insert(payload.end(), track_name.begin(), track_name.end());

    if (draft == DraftVersion::kDraft14) {
        payload.push_back(subscriber_priority);
        payload.push_back(group_order == 0 ? 0x01 : group_order);
        payload.push_back(forward);  // forward
        const std::vector<std::uint8_t> filter_type =
            encode_varint(filter_type_value);
        const std::vector<std::uint8_t> start_group = encode_varint(start_group_id);
        const std::vector<std::uint8_t> start_object = encode_varint(start_object_id);
        const std::vector<std::uint8_t> parameter_count = encode_varint(0);
        payload.insert(payload.end(), filter_type.begin(), filter_type.end());
        payload.insert(payload.end(), start_group.begin(), start_group.end());
        payload.insert(payload.end(), start_object.begin(), start_object.end());
        if (filter_type_value == 0x04) {
            const std::vector<std::uint8_t> end_group =
                encode_varint(end_group_id);
            payload.insert(payload.end(), end_group.begin(), end_group.end());
        }
        payload.insert(payload.end(), parameter_count.begin(), parameter_count.end());
    } else {
        // Draft-16/18: parameters as delta-encoded KVPs. Draft 16 has the
        // single DELIVERY_TIMEOUT (0x02); draft 18 independently adds
        // SUBGROUP_DELIVERY_TIMEOUT (0x06).
        const std::uint64_t timeout_parameter_count =
            (delivery_timeout_ms != 0 ? 1 : 0) +
            (draft18_family(draft) && subgroup_delivery_timeout_ms != 0 ? 1 : 0);
        const std::vector<std::uint8_t> parameter_count = encode_moqint(
            draft, 3 + timeout_parameter_count + (group_order != 0 ? 1 : 0) + (fill_parameters ? 1 : 0));
        payload.insert(payload.end(), parameter_count.begin(), parameter_count.end());
        std::uint64_t previous_type = 0;
        if (delivery_timeout_ms != 0) {
            const std::vector<std::uint8_t> timeout_delta = encode_moqint(draft, 0x02);
            const std::vector<std::uint8_t> timeout_value = encode_moqint(draft, delivery_timeout_ms);
            payload.insert(payload.end(), timeout_delta.begin(), timeout_delta.end());
            payload.insert(payload.end(), timeout_value.begin(), timeout_value.end());
            previous_type = 0x02;
        }
        if (draft18_family(draft) && subgroup_delivery_timeout_ms != 0) {
            const std::vector<std::uint8_t> timeout_delta =
                encode_moqint(draft, 0x06 - previous_type);
            const std::vector<std::uint8_t> timeout_value =
                encode_moqint(draft, subgroup_delivery_timeout_ms);
            payload.insert(payload.end(), timeout_delta.begin(), timeout_delta.end());
            payload.insert(payload.end(), timeout_value.begin(), timeout_value.end());
            previous_type = 0x06;
        }
        // FORWARD (0x10, even) delta from previous type, value=forward.
        // Draft-23 sends PAUSED (0x11), a uint8 holding the inverse.
        const bool paused_param = openmoq::publisher::is_draft23_or_later(draft);
        const std::uint64_t forward_type = paused_param ? 0x11 : 0x10;
        const std::vector<std::uint8_t> forward_delta = encode_moqint(draft, forward_type - previous_type);
        const std::vector<std::uint8_t> forward_value =
            paused_param ? std::vector<std::uint8_t>{static_cast<std::uint8_t>(forward == 0 ? 1 : 0)}
                         : encode_moqint(draft, forward);
        payload.insert(payload.end(), forward_delta.begin(), forward_delta.end());
        payload.insert(payload.end(), forward_value.begin(), forward_value.end());
        // SUBSCRIBER_PRIORITY (0x20, even). draft-17/18 encode the
        // value as a single uint8 byte; earlier drafts use a varint.
        const std::vector<std::uint8_t> priority_delta = encode_moqint(draft, 0x20 - forward_type);
        const bool uint8_params =
            draft == DraftVersion::kDraft17 || draft18_family(draft);
        const std::vector<std::uint8_t> priority_value =
            uint8_params ? std::vector<std::uint8_t>{subscriber_priority}
                         : encode_moqint(draft, subscriber_priority);
        payload.insert(payload.end(), priority_delta.begin(), priority_delta.end());
        payload.insert(payload.end(), priority_value.begin(), priority_value.end());
        // SUBSCRIPTION_FILTER (0x21, odd) delta=0x01
        // Value: filter type followed by its applicable locations.
        const std::vector<std::uint8_t> filter_delta = encode_moqint(draft, 0x21 - 0x20);
        std::vector<std::uint8_t> filter_value =
            openmoq::publisher::is_draft21_or_later(draft)
                ? encode_draft18_family_filter_value(
                      draft, filter_type_value, start_group_id, start_object_id, end_group_id, end_object_id)
                : std::vector<std::uint8_t>{};
        if (!openmoq::publisher::is_draft21_or_later(draft)) {
            const std::vector<std::uint8_t> ft =
                encode_moqint(draft, filter_type_value);
            const std::vector<std::uint8_t> sg = encode_moqint(draft, start_group_id);
            const std::vector<std::uint8_t> so = encode_moqint(draft, start_object_id);
            filter_value.insert(filter_value.end(), ft.begin(), ft.end());
            // Next Group Start (0x1) and Largest Object (0x2) carry no Start
            // Location (draft 16 section 5.1.2).
            if (filter_type_value == 0x03 || filter_type_value == 0x04) {
                filter_value.insert(filter_value.end(), sg.begin(), sg.end());
                filter_value.insert(filter_value.end(), so.begin(), so.end());
            }
            if (filter_type_value == 0x04) {
                const bool delta = draft == DraftVersion::kDraft17 || draft == DraftVersion::kDraft18;
                append_bytes(filter_value,
                             encode_moqint(draft, delta ? end_group_id - start_group_id : end_group_id));
            }
        }
        // Draft-22 LOCATION_FILTER carries no Length (section 9.20.9).
        const std::vector<std::uint8_t> filter_len = openmoq::publisher::is_draft22_or_later(draft)
                                                         ? std::vector<std::uint8_t>{}
                                                         : encode_moqint(draft, filter_value.size());
        payload.insert(payload.end(), filter_delta.begin(), filter_delta.end());
        payload.insert(payload.end(), filter_len.begin(), filter_len.end());
        payload.insert(payload.end(), filter_value.begin(), filter_value.end());
        if (group_order != 0) {
            const std::vector<std::uint8_t> group_order_delta = encode_moqint(draft, 0x22 - 0x21);
            const std::vector<std::uint8_t> group_order_value =
                uint8_params ? std::vector<std::uint8_t>{group_order}
                             : encode_moqint(draft, group_order);
            payload.insert(payload.end(), group_order_delta.begin(), group_order_delta.end());
            payload.insert(payload.end(), group_order_value.begin(), group_order_value.end());
        }
        if (fill_parameters) {  // FILL_PARAMETERS (0x23), no overriding parameters
            append_bytes(payload, encode_moqint(draft, 0x23 - (group_order != 0 ? 0x22 : 0x21)));
            append_bytes(payload, encode_moqint(draft, 1));  // Length
            append_bytes(payload, encode_moqint(draft, 0));  // Number of Parameters
        }
    }

    std::vector<std::uint8_t> message = encode_moqint(draft, 0x03);
    append_control_length(message, draft, payload.size());
    message.insert(message.end(), payload.begin(), payload.end());
    return message;
}

std::vector<std::uint8_t> encode_subscribe_tracks_message(std::uint64_t request_id,
                                                          std::string_view track_namespace,
                                                          std::uint8_t forward = 1) {
    constexpr DraftVersion draft = DraftVersion::kDraft18;
    std::vector<std::uint8_t> payload = encode_moqint(draft, request_id);
    const std::vector<std::uint8_t> tuple_len = encode_moqint(draft, 1);
    const std::vector<std::uint8_t> component_len = encode_moqint(draft, track_namespace.size());
    payload.insert(payload.end(), tuple_len.begin(), tuple_len.end());
    payload.insert(payload.end(), component_len.begin(), component_len.end());
    payload.insert(payload.end(), track_namespace.begin(), track_namespace.end());
    if (forward == 0) {
        const std::vector<std::uint8_t> parameter_count = encode_moqint(draft, 1);
        const std::vector<std::uint8_t> forward_delta = encode_moqint(draft, 0x10);
        const std::vector<std::uint8_t> forward_value = encode_moqint(draft, 0);
        payload.insert(payload.end(), parameter_count.begin(), parameter_count.end());
        payload.insert(payload.end(), forward_delta.begin(), forward_delta.end());
        payload.insert(payload.end(), forward_value.begin(), forward_value.end());
    } else {
        const std::vector<std::uint8_t> parameter_count = encode_moqint(draft, 0);
        payload.insert(payload.end(), parameter_count.begin(), parameter_count.end());
    }

    std::vector<std::uint8_t> message = encode_moqint(draft, 0x51);
    append_control_length(message, draft, payload.size());
    message.insert(message.end(), payload.begin(), payload.end());
    return message;
}

std::vector<std::uint8_t> encode_archived_subscribe_update_message(
    std::uint64_t request_id,
    std::uint64_t subscription_request_id = 6,
    std::uint8_t subscriber_priority = 128,
    std::uint8_t forward = 1,
    std::size_t end_group_plus_one_value = 1) {
    std::vector<std::uint8_t> payload = encode_varint(request_id);
    const std::vector<std::uint8_t> subscription_request_id_bytes = encode_varint(subscription_request_id);
    const std::vector<std::uint8_t> start_group = encode_varint(0);
    const std::vector<std::uint8_t> start_object = encode_varint(0);
    const std::vector<std::uint8_t> end_group_plus_one =
        encode_varint(end_group_plus_one_value);
    const std::vector<std::uint8_t> parameter_count = encode_varint(0);
    payload.insert(payload.end(), subscription_request_id_bytes.begin(), subscription_request_id_bytes.end());
    payload.insert(payload.end(), start_group.begin(), start_group.end());
    payload.insert(payload.end(), start_object.begin(), start_object.end());
    payload.insert(payload.end(), end_group_plus_one.begin(), end_group_plus_one.end());
    payload.push_back(subscriber_priority);
    payload.push_back(forward);
    payload.insert(payload.end(), parameter_count.begin(), parameter_count.end());
    std::vector<std::uint8_t> message = encode_varint(0x02);
    append_control_length(message, DraftVersion::kDraft16, payload.size());
    message.insert(message.end(), payload.begin(), payload.end());
    return message;
}

std::vector<std::uint8_t> encode_unsubscribe_message(DraftVersion draft, std::uint64_t request_id) {
    std::vector<std::uint8_t> payload = encode_moqint(draft, request_id);
    std::vector<std::uint8_t> message = encode_moqint(draft, 0x0a);
    append_control_length(message, draft, payload.size());
    message.insert(message.end(), payload.begin(), payload.end());
    return message;
}

std::vector<std::uint8_t> encode_request_update_message(DraftVersion draft,
                                                        std::uint64_t request_id,
                                                        std::uint8_t value,
                                                        std::uint64_t parameter_type = 0x10,
                                                        std::optional<std::uint64_t> existing_request_id = std::nullopt) {
    std::vector<std::uint8_t> payload = encode_moqint(draft, request_id);
    if (draft == DraftVersion::kDraft16) {
        append_bytes(payload, encode_moqint(draft, existing_request_id.value_or(0)));
    }
    append_bytes(payload, encode_moqint(draft, 1));
    append_bytes(payload, encode_moqint(draft, parameter_type));
    if (draft18_family(draft) &&
        (parameter_type == 0x10 || parameter_type == 0x20 || parameter_type == 0x22)) {
        payload.push_back(value);
    } else if (parameter_type == 0x23) {  // FILL_PARAMETERS: Length 1, zero parameters
        append_bytes(payload, encode_moqint(draft, 1));
        append_bytes(payload, encode_moqint(draft, 0));
    } else {
        append_bytes(payload, encode_moqint(draft, value));
    }

    std::vector<std::uint8_t> message = encode_moqint(draft, 0x02);
    append_control_length(message, draft, payload.size());
    message.insert(message.end(), payload.begin(), payload.end());
    return message;
}

std::vector<std::uint8_t> encode_request_update_filter_message(
    DraftVersion draft,
    std::uint64_t request_id,
    std::optional<std::uint64_t> existing_request_id,
    std::uint64_t filter_type,
    std::size_t start_group_id,
    std::size_t start_object_id,
    std::size_t end_group_id = 0,
    std::optional<std::size_t> end_object_id = std::nullopt) {
    std::vector<std::uint8_t> payload = encode_moqint(draft, request_id);
    if (draft == DraftVersion::kDraft16) {
        append_bytes(payload, encode_moqint(draft, existing_request_id.value_or(0)));
    }
    append_bytes(payload, encode_moqint(draft, 1));
    append_bytes(payload, encode_moqint(draft, 0x21));
    const std::vector<std::uint8_t> filter = encode_draft18_family_filter_value(
        draft, filter_type, start_group_id, start_object_id, end_group_id, end_object_id);
    if (draft != DraftVersion::kDraft22) {  // draft-22 LOCATION_FILTER carries no Length
        append_bytes(payload, encode_moqint(draft, filter.size()));
    }
    payload.insert(payload.end(), filter.begin(), filter.end());

    std::vector<std::uint8_t> message = encode_moqint(draft, 0x02);
    append_control_length(message, draft, payload.size());
    message.insert(message.end(), payload.begin(), payload.end());
    return message;
}

std::vector<std::uint8_t> encode_request_update_authorization_message(
    DraftVersion draft,
    std::uint64_t request_id,
    std::optional<std::uint64_t> existing_request_id) {
    std::vector<std::uint8_t> payload = encode_moqint(draft, request_id);
    if (draft == DraftVersion::kDraft16) {
        append_bytes(payload,
                     encode_moqint(draft, existing_request_id.value_or(0)));
    }
    append_bytes(payload, encode_moqint(draft, 2));
    std::uint64_t previous_type = 0;
    for (const std::uint8_t value : {'a', 'b'}) {
        append_bytes(payload, encode_moqint(draft, 0x03 - previous_type));
        std::vector<std::uint8_t> token = encode_moqint(draft, 0x03);
        append_bytes(token, encode_moqint(draft, 0));
        token.push_back(value);
        append_bytes(payload, encode_moqint(draft, token.size()));
        payload.insert(payload.end(), token.begin(), token.end());
        previous_type = 0x03;
    }

    std::vector<std::uint8_t> message = encode_moqint(draft, 0x02);
    append_control_length(message, draft, payload.size());
    message.insert(message.end(), payload.begin(), payload.end());
    return message;
}

std::vector<std::uint8_t> encode_malformed_request_update_parameter(
    DraftVersion draft,
    std::uint64_t request_id,
    std::optional<std::uint64_t> existing_request_id,
    std::uint64_t parameter_type) {
    std::vector<std::uint8_t> payload = encode_moqint(draft, request_id);
    if (draft == DraftVersion::kDraft16) {
        append_bytes(payload,
                     encode_moqint(draft, existing_request_id.value_or(0)));
    }
    append_bytes(payload, encode_moqint(draft, 1));
    append_bytes(payload, encode_moqint(draft, parameter_type));
    append_bytes(payload, encode_moqint(draft, 1));
    // REGISTER lacks its required alias/type; a range filter lacks all
    // required locations. Both are malformed known key/value encodings. A
    // draft-21 LOCATION_FILTER has no Filter Type, so its malformed form is a
    // truncated two-byte vi64.
    if (openmoq::publisher::is_draft21_or_later(draft) && parameter_type == 0x21) {
        payload.push_back(0x80);
    } else {
        append_bytes(payload,
                     encode_moqint(draft,
                                   parameter_type == 0x03 ? 0x01 : 0x03));
    }

    std::vector<std::uint8_t> message = encode_moqint(draft, 0x02);
    append_control_length(message, draft, payload.size());
    message.insert(message.end(), payload.begin(), payload.end());
    return message;
}

std::vector<std::uint8_t> encode_duplicate_request_update_parameter(
    DraftVersion draft,
    std::uint64_t request_id,
    std::optional<std::uint64_t> existing_request_id) {
    std::vector<std::uint8_t> payload = encode_moqint(draft, request_id);
    if (draft == DraftVersion::kDraft16) {
        append_bytes(payload,
                     encode_moqint(draft, existing_request_id.value_or(0)));
    }
    append_bytes(payload, encode_moqint(draft, 2));
    append_bytes(payload, encode_moqint(draft, 0x10));
    if (draft18_family(draft)) {
        payload.push_back(1);
    } else {
        append_bytes(payload, encode_moqint(draft, 1));
    }
    append_bytes(payload, encode_moqint(draft, 0));
    if (draft18_family(draft)) {
        payload.push_back(1);
    } else {
        append_bytes(payload, encode_moqint(draft, 1));
    }

    std::vector<std::uint8_t> message = encode_moqint(draft, 0x02);
    append_control_length(message, draft, payload.size());
    message.insert(message.end(), payload.begin(), payload.end());
    return message;
}

std::vector<std::uint8_t> encode_draft18_request_update_delta_overflow(
    std::uint64_t request_id) {
    std::vector<std::uint8_t> payload =
        encode_moqint(DraftVersion::kDraft18, request_id);
    append_bytes(payload, encode_moqint(DraftVersion::kDraft18, 2));
    append_bytes(payload, encode_moqint(DraftVersion::kDraft18, 0x32));
    append_bytes(payload, encode_moqint(DraftVersion::kDraft18, 1));
    payload.insert(payload.end(), 9, 0xff);

    std::vector<std::uint8_t> message =
        encode_moqint(DraftVersion::kDraft18, 0x02);
    append_control_length(message, DraftVersion::kDraft18, payload.size());
    message.insert(message.end(), payload.begin(), payload.end());
    return message;
}

std::vector<std::uint8_t> encode_legacy_subscribe_update_message(std::uint64_t track_alias) {
    std::vector<std::uint8_t> payload = encode_varint(track_alias);
    const std::vector<std::uint8_t> start_group = encode_varint(0);
    const std::vector<std::uint8_t> start_object = encode_varint(0);
    payload.insert(payload.end(), start_group.begin(), start_group.end());
    payload.insert(payload.end(), start_object.begin(), start_object.end());
    payload.push_back(0x80);
    payload.push_back(0x01);
    payload.push_back(0x10);
    payload.push_back(0x01);

    std::vector<std::uint8_t> message = encode_varint(0x02);
    append_control_length(message, DraftVersion::kDraft16, payload.size());
    message.insert(message.end(), payload.begin(), payload.end());
    return message;
}

std::vector<std::uint8_t> encode_publish_ok_message(DraftVersion draft,
                                                    std::uint64_t request_id,
                                                    std::uint8_t forward = 1) {
    std::vector<std::uint8_t> payload;
    if (!draft18_family(draft)) {
        payload = encode_varint(request_id);
    }
    if (draft == DraftVersion::kDraft14) {
        payload.push_back(forward);
        payload.push_back(0x80);
        payload.push_back(0x01);
        const std::vector<std::uint8_t> filter_type = encode_varint(0);
        const std::vector<std::uint8_t> parameter_count = encode_varint(0);
        payload.insert(payload.end(), filter_type.begin(), filter_type.end());
        payload.insert(payload.end(), parameter_count.begin(), parameter_count.end());
    } else {
        const std::vector<std::uint8_t> parameter_count = encode_varint(forward == 1 ? 0 : 1);
        payload.insert(payload.end(), parameter_count.begin(), parameter_count.end());
        if (forward != 1) {
            const std::vector<std::uint8_t> forward_type_delta = encode_varint(0x10);
            const std::vector<std::uint8_t> forward_value = encode_varint(forward);
            payload.insert(payload.end(), forward_type_delta.begin(), forward_type_delta.end());
            payload.insert(payload.end(), forward_value.begin(), forward_value.end());
        }
    }

    std::vector<std::uint8_t> message = encode_moqint(draft, draft18_family(draft) ? 0x07 : 0x1e);
    if (draft == DraftVersion::kDraft14) {
        const std::vector<std::uint8_t> length = encode_varint(payload.size());
        message.insert(message.end(), length.begin(), length.end());
    } else {
        append_control_length(message, draft, payload.size());
    }
    message.insert(message.end(), payload.begin(), payload.end());
    return message;
}

// Draft-18 PUBLISH_OK (REQUEST_OK alias) carrying FORWARD and a
// SUBSCRIPTION_FILTER, as relays such as moqx send it.
std::vector<std::uint8_t> encode_draft18_publish_ok_with_filter(std::uint8_t forward,
                                                                std::uint64_t filter_type,
                                                                std::size_t start_group_id,
                                                                std::size_t start_object_id,
                                                                std::size_t end_group_id) {
    constexpr DraftVersion draft = DraftVersion::kDraft18;
    std::vector<std::uint8_t> payload = encode_moqint(draft, 2);
    append_bytes(payload, encode_moqint(draft, 0x10));  // FORWARD, uint8 value
    payload.push_back(forward);
    append_bytes(payload, encode_moqint(draft, 0x21 - 0x10));  // SUBSCRIPTION_FILTER delta
    const std::vector<std::uint8_t> filter = encode_draft18_family_filter_value(
        draft, filter_type, start_group_id, start_object_id, end_group_id);
    append_bytes(payload, encode_moqint(draft, filter.size()));
    payload.insert(payload.end(), filter.begin(), filter.end());

    std::vector<std::uint8_t> message = encode_moqint(draft, 0x07);
    append_be16(message, static_cast<std::uint16_t>(payload.size()));
    message.insert(message.end(), payload.begin(), payload.end());
    return message;
}

void queue_subscribe_requests(MockTransport& transport,
                              DraftVersion draft,
                              std::string_view track_namespace,
                              std::initializer_list<std::pair<std::uint64_t, std::string>> requests,
                              bool include_subscribe_namespace = false,
                              std::uint8_t forward = 0) {
    transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
    if (include_subscribe_namespace) {
        transport.reads[0].push_back(encode_subscribe_namespace_message(draft, 1, track_namespace));
    }
    for (const auto& [request_id, track_name] : requests) {
        transport.reads[0].push_back(encode_subscribe_message(request_id, track_namespace, track_name, forward, draft));
    }
}

void queue_publish_ok_responses(MockTransport& transport,
                                DraftVersion draft,
                                std::initializer_list<std::uint64_t> request_ids,
                                std::uint8_t forward = 1) {
    transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
    for (const auto request_id : request_ids) {
        transport.reads[0].push_back(encode_publish_ok_message(draft, request_id, forward));
    }
}

bool bytes_equal(const std::vector<std::uint8_t>& bytes, std::initializer_list<std::uint8_t> expected) {
    return std::vector<std::uint8_t>(expected) == bytes;
}

bool contains_subsequence(const std::vector<std::uint8_t>& bytes,
                          const std::vector<std::uint8_t>& expected) {
    for (std::size_t index = 0; index + expected.size() <= bytes.size(); ++index) {
        if (std::equal(expected.begin(), expected.end(), bytes.begin() + static_cast<std::ptrdiff_t>(index))) {
            return true;
        }
    }
    return false;
}

std::string hex_dump(const std::vector<std::uint8_t>& bytes) {
    std::ostringstream out;
    out << std::hex << std::setfill('0');
    for (std::size_t index = 0; index < bytes.size(); ++index) {
        if (index != 0) {
            out << ' ';
        }
        out << std::setw(2) << static_cast<unsigned int>(bytes[index]);
    }
    return out.str();
}

std::optional<std::uint64_t> message_type(const std::vector<std::uint8_t>& bytes) {
    std::size_t offset = 0;
    std::uint64_t type = 0;
    if (!decode_varint(bytes, offset, type)) {
        offset = 0;
        if (!decode_vi64(bytes, offset, type)) {
            return std::nullopt;
        }
    }
    if ((type == 0 || type > 0xff) && !bytes.empty() && (bytes[0] & 0x40) != 0) {
        offset = 0;
        decode_vi64(bytes, offset, type);
    }
    return type;
}

// True for a write that opens an object data stream: a SUBGROUP_HEADER type
// (draft-14 0x10-0x1D, draft-16 0x30-0x3D, draft-18 FIRST_OBJECT 0x50-0x7D).
// Draft-17+ also puts the control stream on a unidirectional stream, so
// "any unidirectional write" is not a usable definition of data.
bool is_data_stream_write(const MockTransport::WriteEvent& write) {
    if ((write.stream_id & 0x3ULL) != 0x2ULL) {
        return false;
    }
    const auto type = message_type(write.bytes);
    if (!type) {
        return false;
    }
    return (*type >= 0x10 && *type <= 0x1d) || (*type >= 0x30 && *type <= 0x3d) ||
           (*type >= 0x50 && *type <= 0x7d);
}

bool ends_with(const std::vector<std::uint8_t>& bytes, const std::vector<std::uint8_t>& tail) {
    return bytes.size() >= tail.size() &&
           std::equal(tail.begin(), tail.end(), bytes.end() - static_cast<std::ptrdiff_t>(tail.size()));
}

// True when the transport wrote exactly these bytes on this stream.
bool wrote(const MockTransport& transport, std::uint64_t stream_id, const std::vector<std::uint8_t>& bytes) {
    return std::any_of(transport.writes.begin(), transport.writes.end(), [&](const MockTransport::WriteEvent& write) {
        return write.stream_id == stream_id && write.bytes == bytes;
    });
}

// The number of unidirectional stream writes that end with this payload.
std::size_t payload_writes(const MockTransport& transport, const std::vector<std::uint8_t>& payload) {
    return static_cast<std::size_t>(
        std::count_if(transport.writes.begin(), transport.writes.end(), [&](const MockTransport::WriteEvent& write) {
            return (write.stream_id & 0x3U) == 0x2U && ends_with(write.bytes, payload);
        }));
}

bool reset_with_cancelled(const MockTransport& transport, std::uint64_t stream_id) {
    return std::find(transport.reset_calls.begin(), transport.reset_calls.end(),
                     std::pair<std::uint64_t, std::uint64_t>{stream_id, 0x1}) != transport.reset_calls.end();
}

// A live source that returns these Objects in order, then ends; its catalog
// comes as "catalog" Objects.
LiveObjectSource listed_object_source(std::vector<LiveTrack> tracks,
                                      const std::vector<LiveObject>& objects,
                                      std::size_t& next) {
    return LiveObjectSource{
        .tracks = std::move(tracks),
        .next_object = [&objects, &next]() -> std::optional<LiveObject> {
            if (next >= objects.size()) {
                return std::nullopt;
            }
            return objects[next++];
        },
        .catalog_mode = LiveCatalogMode::kSourceObject,
    };
}

// Write indices of the end of a live-object broadcast: the first write of
// each expected PUBLISH_DONE on its stream (request-stream drafts omit the
// request ID, so the bytes alone do not tell the tracks apart), the first
// write carrying the closing catalog payload, and the FIN of that stream.
struct BroadcastEndWrites {
    std::optional<std::size_t> media_done;
    std::optional<std::size_t> catalog_done;
    std::optional<std::size_t> closing_write;
    std::optional<std::size_t> closing_fin;
};

BroadcastEndWrites find_broadcast_end_writes(const MockTransport& transport,
                                             std::uint64_t media_done_stream,
                                             const std::vector<std::uint8_t>& media_done_bytes,
                                             std::uint64_t catalog_done_stream,
                                             const std::vector<std::uint8_t>& catalog_done_bytes,
                                             const std::vector<std::uint8_t>& closing_payload) {
    BroadcastEndWrites found;
    for (std::size_t index = 0; index < transport.writes.size(); ++index) {
        const auto& write = transport.writes[index];
        if (write.stream_id == media_done_stream && write.bytes == media_done_bytes && !found.media_done) {
            found.media_done = index;
        }
        if (write.stream_id == catalog_done_stream && write.bytes == catalog_done_bytes && !found.catalog_done) {
            found.catalog_done = index;
        }
        if (!closing_payload.empty() && !found.closing_write &&
            std::search(write.bytes.begin(), write.bytes.end(), closing_payload.begin(), closing_payload.end()) !=
                write.bytes.end()) {
            found.closing_write = index;
        }
        if (found.closing_write && !found.closing_fin && write.fin &&
            write.stream_id == transport.writes[*found.closing_write].stream_id) {
            found.closing_fin = index;
        }
    }
    return found;
}

std::vector<std::uint8_t> encode_draft18_setup_response() {
    return encode_setup_message({
        .draft = DraftVersion::kDraft18,
        .transport = openmoq::publisher::transport::TransportKind::kWebTransport,
    });
}

bool decode_setup_fields(const std::vector<std::uint8_t>& bytes,
                         DraftVersion expected_draft,
                         openmoq::publisher::transport::TransportKind expected_transport,
                         std::string& authority,
                         std::string& path,
                         std::uint64_t& max_request_id) {
    authority.clear();
    path.clear();
    max_request_id = 0;

    std::size_t offset = 0;
    std::uint64_t message_type = 0;
    if (!decode_varint(bytes, offset, message_type) || message_type != 0x20) {
        return false;
    }
    if (offset + 2 > bytes.size()) {
        return false;
    }

    const std::size_t payload_length =
        (static_cast<std::size_t>(bytes[offset]) << 8) | static_cast<std::size_t>(bytes[offset + 1]);
    offset += 2;
    if (offset + payload_length != bytes.size()) {
        return false;
    }

    if (expected_draft == DraftVersion::kDraft14) {
        std::uint64_t version_count = 0;
        std::uint64_t version = 0;
        if (!decode_varint(bytes, offset, version_count) || version_count != 1 ||
            !decode_varint(bytes, offset, version) || version != 0xff00000eULL) {
            return false;
        }
    }

    std::uint64_t parameter_count = 0;
    const std::uint64_t expected_parameter_count =
        expected_transport == openmoq::publisher::transport::TransportKind::kRawQuic ? 3 : 1;
    if (!decode_varint(bytes, offset, parameter_count) || parameter_count != expected_parameter_count) {
        return false;
    }

    std::uint64_t previous_parameter_type = 0;
    for (std::uint64_t index = 0; index < parameter_count; ++index) {
        std::uint64_t encoded_type = 0;
        if (!decode_varint(bytes, offset, encoded_type)) {
            return false;
        }
        std::uint64_t parameter_type = encoded_type;
        if (expected_draft == DraftVersion::kDraft16) {
            parameter_type = previous_parameter_type + encoded_type;
        }
        previous_parameter_type = parameter_type;

        if ((parameter_type & 0x1ULL) == 0) {
            if (parameter_type != 0x02) {
                return false;
            }
            std::size_t parameter_offset = offset;
            if (!decode_varint(bytes, parameter_offset, max_request_id)) {
                return false;
            }
            offset = parameter_offset;
            continue;
        }

        std::uint64_t parameter_length = 0;
        if (!decode_varint(bytes, offset, parameter_length) || offset + parameter_length > bytes.size()) {
            return false;
        }

        const auto parameter_bytes = std::span<const std::uint8_t>(bytes).subspan(offset, parameter_length);
        if (parameter_type == 0x05ULL) {
            authority.assign(parameter_bytes.begin(), parameter_bytes.end());
        } else if (parameter_type == 0x01) {
            path.assign(parameter_bytes.begin(), parameter_bytes.end());
        }
        offset += parameter_length;
    }

    return offset == bytes.size();
}

bool decode_object_stream_fields(const std::vector<std::uint8_t>& bytes,
                                 std::uint64_t& stream_type,
                                 std::uint64_t& track_alias,
                                 std::uint64_t& group_id,
                                 std::uint64_t& object_id_delta,
                                 std::uint64_t& payload_length,
                                 std::vector<std::uint8_t>& payload) {
    // Matches the encoder in src/transport/moqt_control_messages.cpp: the
    // subgroup header uses SUBGROUP_ID_MODE=0 (implicit value 0) and
    // DEFAULT_PRIORITY=1 (priority byte omitted), so the on-wire field order
    // is type | track_alias | group_id | object_id_delta | payload_length |
    // payload.
    payload.clear();
    std::size_t offset = 0;
    if (!decode_varint(bytes, offset, stream_type) ||
        !decode_varint(bytes, offset, track_alias) ||
        !decode_varint(bytes, offset, group_id) ||
        !decode_varint(bytes, offset, object_id_delta) ||
        !decode_varint(bytes, offset, payload_length) ||
        offset + payload_length != bytes.size()) {
        return false;
    }

    payload.assign(bytes.begin() + static_cast<std::ptrdiff_t>(offset), bytes.end());
    return true;
}

bool expect(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        return false;
    }
    return true;
}

// Collect every value that follows a given "key":" prefix, e.g. every
// "initRef":"..." or "id":"..." value in a serialized MSF catalog.
std::vector<std::string> extract_all_values(std::string_view catalog, std::string_view key_prefix) {
    std::vector<std::string> values;
    std::size_t pos = 0;
    while (true) {
        const std::size_t found = catalog.find(key_prefix, pos);
        if (found == std::string_view::npos) {
            break;
        }
        const std::size_t value_start = found + key_prefix.size();
        const std::size_t value_end = catalog.find('"', value_start);
        if (value_end == std::string_view::npos) {
            break;
        }
        values.emplace_back(catalog.substr(value_start, value_end - value_start));
        pos = value_end + 1;
    }
    return values;
}

// True when every "initRef":"..." value in the catalog also appears as an
// "id":"..." value (i.e. an initDataList entry).
bool all_init_refs_resolve(std::string_view catalog) {
    const std::vector<std::string> init_refs = extract_all_values(catalog, "\"initRef\":\"");
    const std::vector<std::string> init_ids = extract_all_values(catalog, "\"id\":\"");
    for (const auto& ref : init_refs) {
        bool found = false;
        for (const auto& id : init_ids) {
            if (id == ref) {
                found = true;
                break;
            }
        }
        if (!found) {
            return false;
        }
    }
    return true;
}

PublishPlan make_span_backed_plan() {
    return {
        .draft = openmoq::publisher::draft_profile(DraftVersion::kDraft14),
        .tracks = {TrackDescription{.track_id = 0, .handler_type = "meta", .codec = "catalog", .sample_entry_type = "catalog", .track_name = "catalog"},
                   TrackDescription{.track_id = 1, .handler_type = "vide", .codec = "avc1.64000C", .sample_entry_type = "avc1", .track_name = "vide_1"}},
        .objects = {
            CmsfObject{
                .kind = CmsfObjectKind::kInitialization,
                .track_name = "catalog",
                .group_id = 0,
                .object_id = 0,
                .payload = ByteSpan{.offset = 0, .size = 4},
            },
            CmsfObject{
                .kind = CmsfObjectKind::kMedia,
                .track_name = "vide_1",
                .group_id = 1,
                .object_id = 0,
                .payload = ByteSpan{.offset = 4, .size = 3},
            },
        },
    };
}

PublishPlan make_span_backed_plan(DraftVersion draft) {
    PublishPlan plan = make_span_backed_plan();
    plan.draft = openmoq::publisher::draft_profile(draft);
    return plan;
}

PublishPlan make_multitrack_plan(DraftVersion draft) {
    return {
        .draft = openmoq::publisher::draft_profile(draft),
        .tracks = {
            TrackDescription{.track_id = 0, .handler_type = "meta", .codec = "catalog", .sample_entry_type = "catalog", .track_name = "catalog"},
            TrackDescription{.track_id = 1, .handler_type = "vide", .codec = "avc1.64000C", .sample_entry_type = "avc1", .track_name = "vide_1"},
            TrackDescription{.track_id = 2, .handler_type = "soun", .codec = "mp4a.40.2", .sample_entry_type = "mp4a", .track_name = "soun_2"},
        },
        .objects = {
            CmsfObject{
                .kind = CmsfObjectKind::kInitialization,
                .track_name = "catalog",
                .group_id = 0,
                .object_id = 0,
                .owned_payload = {'I', 'N', 'I', 'T'},
            },
            CmsfObject{
                .kind = CmsfObjectKind::kMedia,
                .track_name = "vide_1",
                .group_id = 1,
                .object_id = 0,
                .media_time_us = 0,
                .owned_payload = {'V', '0'},
            },
            CmsfObject{
                .kind = CmsfObjectKind::kMedia,
                .track_name = "soun_2",
                .group_id = 1,
                .object_id = 0,
                .media_time_us = 0,
                .owned_payload = {'A', '0'},
            },
            CmsfObject{
                .kind = CmsfObjectKind::kMedia,
                .track_name = "vide_1",
                .group_id = 2,
                .object_id = 0,
                .media_time_us = 1000,
                .owned_payload = {'V', '1'},
            },
            CmsfObject{
                .kind = CmsfObjectKind::kMedia,
                .track_name = "soun_2",
                .group_id = 2,
                .object_id = 0,
                .media_time_us = 1000,
                .owned_payload = {'A', '1'},
            },
        },
    };
}

PublishPlan make_multi_object_subgroup_plan() {
    // A single video group (group_id = 0, subgroup_id = 0) carrying three
    // sequential objects. Used to verify that multiple objects in the same
    // subgroup are appended to a single QUIC stream per spec §2.2.
    return {
        .draft = openmoq::publisher::draft_profile(DraftVersion::kDraft14),
        .tracks = {
            TrackDescription{.track_id = 0, .handler_type = "meta", .codec = "catalog", .sample_entry_type = "catalog", .track_name = "catalog"},
            TrackDescription{.track_id = 1, .handler_type = "vide", .codec = "avc1.64000C", .sample_entry_type = "avc1", .track_name = "vide_1"},
        },
        .objects = {
            CmsfObject{
                .kind = CmsfObjectKind::kInitialization,
                .track_name = "catalog",
                .group_id = 0,
                .object_id = 0,
                .owned_payload = {'I', 'N', 'I', 'T'},
            },
            CmsfObject{
                .kind = CmsfObjectKind::kMedia,
                .track_name = "vide_1",
                .group_id = 0,
                .object_id = 0,
                .media_time_us = 0,
                .owned_payload = {'V', '0'},
            },
            CmsfObject{
                .kind = CmsfObjectKind::kMedia,
                .track_name = "vide_1",
                .group_id = 0,
                .object_id = 1,
                .media_time_us = 33333,
                .owned_payload = {'V', '1'},
            },
            CmsfObject{
                .kind = CmsfObjectKind::kMedia,
                .track_name = "vide_1",
                .group_id = 0,
                .object_id = 2,
                .media_time_us = 66666,
                .owned_payload = {'V', '2'},
            },
        },
    };
}

PublishPlan make_delivery_deadline_plan(DraftVersion draft,
                                        bool include_later_object = true) {
    PublishPlan plan{
        .draft = openmoq::publisher::draft_profile(draft),
        .tracks = {
            TrackDescription{.track_id = 1,
                             .handler_type = "vide",
                             .codec = "avc1.64000C",
                             .sample_entry_type = "avc1",
                             .track_name = "events"},
        },
        .objects = {
            CmsfObject{
                .kind = CmsfObjectKind::kMedia,
                .track_name = "events",
                .group_id = 7,
                .subgroup_id = 3,
                .object_id = 0,
                .media_time_us = 0,
                .owned_payload = {'A'},
            },
        },
    };
    if (include_later_object) {
        plan.objects.push_back(CmsfObject{
            .kind = CmsfObjectKind::kMedia,
            .track_name = "events",
            .group_id = 7,
            .subgroup_id = 3,
            .object_id = 1,
            .media_time_us = 1000,
            .owned_payload = {'B'},
        });
    }
    return plan;
}

PublishPlan make_transport_expiry_plan(DraftVersion draft) {
    return {
        .draft = openmoq::publisher::draft_profile(draft),
        .tracks = {
            TrackDescription{.track_id = 1,
                             .handler_type = "vide",
                             .codec = "avc1.64000C",
                             .sample_entry_type = "avc1",
                             .track_name = "events"},
        },
        .objects = {
            CmsfObject{
                .kind = CmsfObjectKind::kMedia,
                .track_name = "events",
                .group_id = 7,
                .subgroup_id = 3,
                .object_id = 0,
                .owned_payload = {'A'},
            },
            CmsfObject{
                .kind = CmsfObjectKind::kMedia,
                .track_name = "events",
                .group_id = 7,
                .subgroup_id = 3,
                .object_id = 1,
                .owned_payload = {'B'},
            },
            CmsfObject{
                .kind = CmsfObjectKind::kMedia,
                .track_name = "events",
                .group_id = 7,
                .subgroup_id = 4,
                .object_id = 2,
                .owned_payload = {'C'},
            },
            CmsfObject{
                .kind = CmsfObjectKind::kMedia,
                .track_name = "events",
                .group_id = 7,
                .subgroup_id = 3,
                .object_id = 3,
                .owned_payload = {'D'},
            },
        },
    };
}

PublishPlan make_completed_subgroup_reopen_plan(DraftVersion draft) {
    return {
        .draft = openmoq::publisher::draft_profile(draft),
        .tracks = {
            TrackDescription{.track_id = 1,
                             .handler_type = "vide",
                             .codec = "avc1.64000C",
                             .sample_entry_type = "avc1",
                             .track_name = "events"},
        },
        .objects = {
            CmsfObject{
                .kind = CmsfObjectKind::kMedia,
                .track_name = "events",
                .group_id = 9,
                .subgroup_id = 1,
                .object_id = 0,
                .owned_payload = {'A'},
            },
            CmsfObject{
                .kind = CmsfObjectKind::kMedia,
                .track_name = "events",
                .group_id = 9,
                .subgroup_id = 2,
                .object_id = 1,
                .owned_payload = {'B'},
            },
            CmsfObject{
                .kind = CmsfObjectKind::kMedia,
                .track_name = "events",
                .group_id = 9,
                .subgroup_id = 1,
                .object_id = 0,
                .owned_payload = {'C'},
            },
        },
    };
}

struct SchedulingObjectSpec {
    std::string track_name;
    std::size_t group_id = 0;
    std::uint64_t subgroup_id = 0;
    std::size_t object_id = 0;
    std::uint64_t media_time_us = 0;
    std::uint8_t marker = 0;
    // A metadata object; with pace_with_media it is a growing-timeline object
    // paced like media and gated on the plan object at after_object_index.
    bool metadata = false;
    bool pace_with_media = false;
    std::vector<std::size_t> after_object_indices;
};

PublishPlan make_scheduling_plan(std::vector<SchedulingObjectSpec> specs) {
    PublishPlan plan;
    plan.draft = openmoq::publisher::draft_profile(DraftVersion::kDraft16);
    std::set<std::string> track_names;
    for (const auto& spec : specs) {
        if (track_names.insert(spec.track_name).second) {
            plan.tracks.push_back(TrackDescription{
                .track_id = static_cast<std::uint32_t>(plan.tracks.size() + 1),
                .handler_type = "meta",
                .codec = "mett",
                .sample_entry_type = "mett",
                .track_name = spec.track_name,
            });
        }
        plan.objects.push_back(CmsfObject{
            .kind = spec.metadata ? CmsfObjectKind::kMetadata : CmsfObjectKind::kMedia,
            .track_name = spec.track_name,
            .group_id = spec.group_id,
            .subgroup_id = spec.subgroup_id,
            .object_id = spec.object_id,
            .media_time_us = spec.media_time_us,
            .pace_with_media = spec.pace_with_media,
            .after_object_indices = spec.after_object_indices,
            .owned_payload = {spec.marker},
        });
    }
    return plan;
}

struct ScheduledObjectIdentity {
    std::uint64_t request_id = 0;
    std::uint64_t group_id = 0;
    std::uint64_t subgroup_id = 0;
    std::uint64_t object_id = 0;
    friend bool operator==(const ScheduledObjectIdentity&,
                           const ScheduledObjectIdentity&) = default;
};

template <typename Event>
std::vector<ScheduledObjectIdentity> scheduled_identities(
    const std::vector<Event>& events,
    const std::map<std::uint8_t, ScheduledObjectIdentity>& identity_by_marker) {
    std::vector<ScheduledObjectIdentity> identities;
    for (const auto& event : events) {
        if (event.bytes.empty()) {
            continue;
        }
        const auto identity_it = identity_by_marker.find(event.bytes.back());
        if (identity_it != identity_by_marker.end()) {
            identities.push_back(identity_it->second);
        }
    }
    return identities;
}

void queue_draft16_scheduling_prefix(MockTransport& transport,
                                     std::uint64_t max_request_id = 32) {
    transport.reads[0].push_back(encode_server_setup_message({
        .draft = DraftVersion::kDraft16,
        .max_request_id = max_request_id,
    }));
    transport.reads[0].push_back(
        encode_publish_namespace_ok_message(DraftVersion::kDraft16, 0));
}

// Group ID of the first object on every data stream, keyed by track alias.
std::map<std::uint64_t, std::vector<std::uint64_t>> data_stream_groups(const MockTransport& transport,
                                                                       DraftVersion draft) {
    std::map<std::uint64_t, std::vector<std::uint64_t>> groups;
    std::set<std::uint64_t> seen;
    for (const auto& write : transport.writes) {
        if (!is_data_stream_write(write) || !seen.insert(write.stream_id).second) continue;
        std::size_t offset = 0;
        std::uint64_t type = 0, alias = 0, group = 0;
        using openmoq::publisher::transport::decode_vi64;
        const bool decoded = draft18_family(draft)
            ? decode_vi64(write.bytes, offset, type) && decode_vi64(write.bytes, offset, alias) &&
                  decode_vi64(write.bytes, offset, group)
            : decode_varint(write.bytes, offset, type) && decode_varint(write.bytes, offset, alias) &&
                  decode_varint(write.bytes, offset, group);
        if (decoded) groups[alias].push_back(group);
    }
    return groups;
}

// Draft 18 §5.1.1: a subscriber ends a subscription with STOP_SENDING on its
// request stream, after which the publisher can destroy its state. A later
// SUBSCRIBE to the same track is then a new subscription; only one arriving
// while a subscription is active is a DUPLICATE_SUBSCRIPTION (§5.1). The
// STOP_SENDING arrives either before the next control poll, or while media
// dispatch is reading peer stops, after the subscription teardown last looked.
bool test_live_stdin_resubscribe_after_stop_sending(const EndpointConfig& endpoint, const TlsConfig& tls) {
    constexpr std::string_view kNamespace = "interop";
    constexpr DraftVersion draft = DraftVersion::kDraft18;
    bool ok = true;
    for (const bool during_media_dispatch : {false, true}) {
        const std::string label = during_media_dispatch ? "stop during media dispatch: " : "stop before poll: ";
        MockTransport transport;
        transport.reads[3].push_back(encode_server_setup_message({.draft = draft, .max_request_id = 100}));
        transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
        transport.reads[4].push_back(encode_publish_namespace_ok_message(draft, 2));
        transport.reads[1].push_back(encode_subscribe_message(1, kNamespace, "catalog", 1, draft));
        bool armed = false;
        bool stopped = false;
        const auto stop_and_resubscribe = [&]() {
            // The subscriber cancels the catalog subscription, then subscribes
            // again, and once more while that second subscription is active.
            stopped = true;
            transport.peer_stopped_media_streams.insert(1);
            transport.reads[5].push_back(encode_subscribe_message(3, kNamespace, "catalog", 1, draft));
            transport.reads[9].push_back(encode_subscribe_message(5, kNamespace, "catalog", 1, draft));
        };
        transport.on_try_write_object = [&](MockTransport&, const MockTransport::ObjectWriteEvent&) {
            if (!armed) {
                armed = true;
                if (!during_media_dispatch) stop_and_resubscribe();
            }
            return ObjectWriteResult{ObjectWriteDisposition::kAccepted, {}};
        };
        transport.on_media_stream_expiry_events = [&]() {
            if (armed && !stopped && during_media_dispatch) stop_and_resubscribe();
        };
        MoqtSession session(transport, std::string(kNamespace), true, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, label + "STOP_SENDING resubscribe session connects");
        const auto bytes = concat({make_live_init_mp4(), make_live_media_fragment(0, 0xAB)});
        std::istringstream input(std::string(bytes.begin(), bytes.end()));
        const auto status = session.publish_live(input, draft, true);
        ok &= expect(status.ok, label + "STOP_SENDING resubscribe live publish succeeds: " + status.message);
        const auto response_on = [&](std::uint64_t stream_id) -> std::optional<std::uint64_t> {
            for (const auto& write : transport.writes) {
                if (write.stream_id == stream_id) {
                    const auto type = message_type(write.bytes);
                    if (type == 0x04 || type == 0x05) return type;
                }
            }
            return std::nullopt;
        };
        ok &= expect(stopped && response_on(5) == 0x04,
                     label + "a catalog SUBSCRIBE after the subscriber stopped the previous one gets SUBSCRIBE_OK");
        std::optional<std::uint64_t> duplicate_code;
        for (const auto& write : transport.writes) {
            openmoq::publisher::transport::RequestError error;
            if (write.stream_id == 9 && message_type(write.bytes) == 0x05 &&
                openmoq::publisher::transport::decode_request_error(write.bytes, draft, error)) {
                duplicate_code = error.error_code;
            }
        }
        ok &= expect(duplicate_code == 0x19,
                     label + "a catalog SUBSCRIBE while another catalog subscription is active is still a DUPLICATE_SUBSCRIPTION");
        ok &= expect(std::count(transport.acknowledged_peer_stopped_media_streams.begin(),
                                transport.acknowledged_peer_stopped_media_streams.end(), 1) == 1,
                     label + "the request-stream STOP_SENDING is acknowledged once, after ending the subscription");
    }
    return ok;
}

// Draft 18 §5.1.1: once the subscriber stops a subscription's request stream,
// the publisher resets the track's open subgroup streams with CANCELLED. A
// PUBLISH that still forwards the track (§5.1) keeps them open, and the track
// keeps flowing.
bool test_live_stdin_stop_sending_cancels_subgroups(const EndpointConfig& endpoint, const TlsConfig& tls) {
    constexpr std::string_view kNamespace = "interop";
    constexpr DraftVersion draft = DraftVersion::kDraft18;
    bool ok = true;
    for (const bool publish_forwards : {false, true}) {
        const std::string label = publish_forwards ? "PUBLISH still forwards: " : "only the SUBSCRIBE forwards: ";
        // The subscriber's SUBSCRIBE for the media track, on its request stream.
        const std::uint64_t subscribe_stream = publish_forwards ? 5 : 1;
        MockTransport transport;
        transport.reads[3].push_back(encode_server_setup_message({.draft = draft, .max_request_id = 100}));
        transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
        if (publish_forwards) {
            // SUBSCRIBE_TRACKS makes the publisher PUBLISH catalog and media;
            // the media PUBLISH_OK forwards.
            transport.reads[1].push_back(encode_subscribe_tracks_message(91, kNamespace));
            transport.reads[4].push_back(encode_publish_ok_message(draft, 2, 0));
            transport.reads[8].push_back(encode_publish_ok_message(draft, 4, 1));
            transport.reads[5].push_back(encode_subscribe_message(93, kNamespace, "vide_1", 1, draft));
        } else {
            transport.reads[1].push_back(encode_subscribe_message(1, kNamespace, "vide_1", 1, draft));
        }
        // The subscriber stops its request stream as the first media Object
        // after its SUBSCRIBE_OK is written.
        std::optional<std::uint64_t> subgroup_stream;
        std::size_t object_writes_at_stop = 0;
        transport.on_try_write_object = [&](MockTransport& mock, const MockTransport::ObjectWriteEvent& event) {
            const bool subscribed = std::any_of(mock.writes.begin(), mock.writes.end(), [&](const auto& write) {
                return write.stream_id == subscribe_stream && message_type(write.bytes) == 0x04;
            });
            if (subscribed && !subgroup_stream) {
                subgroup_stream = event.stream_id;
                object_writes_at_stop = mock.object_write_attempts.size();
                mock.peer_stopped_media_streams.insert(subscribe_stream);
            }
            return ObjectWriteResult{ObjectWriteDisposition::kAccepted, {}};
        };
        MoqtSession session(transport, std::string(kNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, label + "STOP_SENDING cancel session connects");
        const auto bytes = concat({make_live_init_mp4(), make_live_media_fragment(0, 0xAB),
                                   make_live_media_fragment(1000, 0xAC)});
        std::istringstream input(std::string(bytes.begin(), bytes.end()));
        const auto status = session.publish_live(input, draft, true);
        ok &= expect(status.ok, label + "STOP_SENDING cancel live publish succeeds: " + status.message);
        ok &= expect(subgroup_stream.has_value(), label + "the media track opens a subgroup stream");
        if (!subgroup_stream) continue;
        ok &= expect(std::count(transport.acknowledged_peer_stopped_media_streams.begin(),
                                transport.acknowledged_peer_stopped_media_streams.end(), subscribe_stream) == 1,
                     label + "the request-stream STOP_SENDING is acknowledged once");
        const bool published_after_stop = transport.object_write_attempts.size() > object_writes_at_stop;
        if (publish_forwards) {
            ok &= expect(!reset_with_cancelled(transport, *subgroup_stream),
                         label + "the open subgroup stream stays open");
            ok &= expect(published_after_stop, label + "the track keeps flowing after the subscriber stopped");
        } else {
            ok &= expect(reset_with_cancelled(transport, *subgroup_stream),
                         label + "the open subgroup stream is reset with CANCELLED (0x1)");
            ok &= expect(!published_after_stop, label + "nothing more is published on the unsubscribed track");
        }
    }
    return ok;
}

// MSF 5.2.20 framerate on a live stdin LOC catalog. Both fixtures are
// empty_moov fragmented MP4, so the rate is only in their fragments:
// publish_live() reads ahead to collect video sample durations before building
// the catalog, then still publishes those fragments. locmaf-publisher.mp4 is
// 4 fps (4096 at timescale 16384); irregular-first-sample.mp4 is 30 fps whose
// first video sample FFmpeg wrote as 840 rather than 512 at timescale 15360.
bool test_live_stdin_catalog_framerate_from_fragments(const EndpointConfig& endpoint, const TlsConfig& tls) {
    constexpr std::string_view kNamespace = "interop";
    constexpr DraftVersion draft = DraftVersion::kDraft18;
    bool ok = true;
    for (const auto& [fixture, framerate] : {std::pair{"locmaf-publisher.mp4", "4"},
                                            std::pair{"irregular-first-sample.mp4", "30"}}) {
        const std::string label = std::string(fixture) + ": ";
        MockTransport transport;
        transport.reads[3].push_back(encode_server_setup_message({.draft = draft, .max_request_id = 100}));
        transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
        transport.reads[4].push_back(encode_publish_namespace_ok_message(draft, 2));
        transport.reads[8].push_back(encode_publish_namespace_ok_message(draft, 4));  // second media track
        transport.reads[1].push_back(encode_subscribe_message(1, kNamespace, "catalog", 1, draft));
        MoqtSession session(transport, std::string(kNamespace), true, false, false, std::chrono::seconds(1));
        session.set_media_packaging(MediaPackaging::kLoc);
        ok &= expect(session.connect(endpoint, tls).ok, label + "LOC framerate session connects");
        std::ifstream input(std::filesystem::path(__FILE__).parent_path() / "fixtures" / fixture, std::ios::binary);
        const auto status = session.publish_live(input, draft, true);
        ok &= expect(status.ok, label + "LOC framerate live publish succeeds: " + status.message);
        std::string catalog;
        for (const auto& write : transport.writes) {
            const std::string text(write.bytes.begin(), write.bytes.end());
            if (text.find("\"tracks\"") != std::string::npos) catalog = text;
        }
        const auto video = catalog.find("\"role\":\"video\"");
        const auto rate = catalog.find(std::string("\"framerate\":") + framerate + ",");
        ok &= expect(video != std::string::npos && rate != std::string::npos &&
                         catalog.rfind('{', rate) == catalog.rfind('{', video),
                     label + "the live LOC catalog advertises framerate " + framerate + " on the video track");
        const auto groups = data_stream_groups(transport, draft);
        const bool media_from_group_0 = std::any_of(groups.begin(), groups.end(), [](const auto& entry) {
            return entry.first != 0 && !entry.second.empty() && entry.second.front() == 0;
        });
        ok &= expect(media_from_group_0, label + "the fragments read ahead are still published, from group 0");
    }
    return ok;
}

// The SRT live path ends a subgroup with the object that fills it when the
// fragment says so (a LOC audio group of --audio-group-frames frames), and
// otherwise leaves the stream open for the next object.
bool test_live_srt_object_ends_subgroup() {
    bool ok = true;
    for (const bool final_in_subgroup : {false, true}) {
        MockTransport transport;
        transport.state_ = ConnectionState::kConnected;
        const TransportStatus status =
            openmoq::publisher::transport::live_srt_internal::exercise_live_srt_publish_flow_for_testing(
                transport, DraftVersion::kDraft18, nullptr, false, 1000, 128, std::chrono::steady_clock::now, {},
                final_in_subgroup);
        ok &= expect(status.ok, "SRT flow publishes its object: " + status.message);
        const auto object_write = std::find_if(
            transport.object_write_attempts.begin(), transport.object_write_attempts.end(),
            [](const MockTransport::ObjectWriteEvent& event) { return !event.bytes.empty() && event.bytes.back() == 'X'; });
        ok &= expect(object_write != transport.object_write_attempts.end() && object_write->fin == final_in_subgroup,
                     final_in_subgroup ? "an SRT object that ends its group carries the FIN"
                                       : "an SRT object that does not end its group leaves the stream open");
    }
    return ok;
}

// --audio-group-frames on live stdin LOC: each audio group holds N frames,
// one subgroup stream per group, and a full group's stream ends with the
// write of the frame that fills it rather than with an empty FIN written when
// the next group starts. locmaf-audio.mp4 has 48 AAC frames, so N=50 leaves
// one partial group, which ends at end of input.
bool test_live_stdin_loc_audio_group_frames(const EndpointConfig& endpoint, const TlsConfig& tls) {
    constexpr DraftVersion draft = DraftVersion::kDraft18;
    constexpr std::size_t kFrames = 48;
    bool ok = true;
    for (const std::uint32_t frames : {1U, 5U, 50U}) {
        const std::string label = "audio_group_frames=" + std::to_string(frames) + ": ";
        MockTransport transport;
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
        transport.reads[4].push_back(encode_publish_namespace_ok_message(draft, 2));
        MoqtSession session(transport, "interop", true, false, false, std::chrono::seconds(1));
        session.set_media_packaging(MediaPackaging::kLoc);
        session.set_audio_group_frames(frames);
        ok &= expect(session.connect(endpoint, tls).ok, label + "session connects");
        std::ifstream input(std::filesystem::path(__FILE__).parent_path() / "fixtures/locmaf-audio.mp4",
                            std::ios::binary);
        const auto status = session.publish_live(input, draft, true);
        ok &= expect(status.ok, label + "live publish succeeds: " + status.message);

        std::map<std::uint64_t, std::vector<const MockTransport::WriteEvent*>> by_stream;
        std::vector<std::uint64_t> order;
        std::set<std::uint64_t> media_streams;
        for (const auto& write : transport.writes) {
            if (!media_streams.contains(write.stream_id)) {
                if (!is_data_stream_write(write)) continue;
                media_streams.insert(write.stream_id);
                order.push_back(write.stream_id);
            }
            by_stream[write.stream_id].push_back(&write);
        }
        const auto groups = data_stream_groups(transport, draft);
        std::vector<std::uint64_t> group_ids;
        for (const auto& [alias, ids] : groups) group_ids.insert(group_ids.end(), ids.begin(), ids.end());
        const std::size_t expected_groups = (kFrames + frames - 1) / frames;
        ok &= expect(order.size() == expected_groups && group_ids.size() == expected_groups,
                     label + "one stream per group, " + std::to_string(expected_groups) + " groups (saw " +
                         std::to_string(order.size()) + ")");
        for (std::size_t index = 0; index < group_ids.size(); ++index) {
            ok &= expect(group_ids[index] == index, label + "group IDs count up from 0");
        }
        for (std::size_t index = 0; index < order.size(); ++index) {
            const auto& writes = by_stream[order[index]];
            const std::size_t objects = std::count_if(writes.begin(), writes.end(),
                                                      [](const auto* write) { return !write->bytes.empty(); });
            const bool full = (index + 1) * frames <= kFrames;
            const std::size_t expected_objects = full ? frames : kFrames - index * frames;
            ok &= expect(objects == expected_objects, label + "stream " + std::to_string(index) + " carries " +
                                                          std::to_string(expected_objects) + " frames (saw " +
                                                          std::to_string(objects) + ")");
            ok &= expect(!writes.empty() && writes.back()->fin, label + "every group's stream ends with FIN");
            if (full) {
                ok &= expect(!writes.empty() && !writes.back()->bytes.empty(),
                             label + "a full group's FIN rides on the write of its last frame");
            }
        }
    }
    return ok;
}

// The group-filling frame ends its stream only when it is written. A
// subscriber whose range stops before it (here objects 0 to 3 of group 0, with
// 5 frames per group) never receives it, so group 0's stream must still be
// finished cleanly, once, and no group after the range may open a stream.
bool test_live_stdin_loc_audio_group_fill_skipped(const EndpointConfig& endpoint, const TlsConfig& tls) {
    constexpr std::string_view kNamespace = "interop";
    constexpr DraftVersion draft = DraftVersion::kDraft22;
    constexpr std::uint32_t kFrames = 5;
    MockTransport transport;
    transport.reads[3].push_back(encode_server_setup_message({.draft = draft, .max_request_id = 100}));
    transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
    transport.reads[4].push_back(encode_publish_namespace_ok_message(draft, 2));
    transport.reads[1].push_back(encode_subscribe_message(1, kNamespace, "catalog", 1, draft));
    transport.reads[5].push_back(encode_subscribe_message(3, kNamespace, "soun_1", 1, draft, 0, 0, 128, 0, 0, 0, 0x04,
                                                          0, std::size_t{3}));
    for (const std::uint64_t id : {1, 5}) transport.keep_open_streams.insert(id);
    MoqtSession session(transport, std::string(kNamespace), false, false, false, std::chrono::seconds(1));
    session.set_media_packaging(MediaPackaging::kLoc);
    session.set_audio_group_frames(kFrames);
    bool ok = expect(session.connect(endpoint, tls).ok, "skipped fill: session connects");
    std::ifstream input(std::filesystem::path(__FILE__).parent_path() / "fixtures/locmaf-audio.mp4",
                        std::ios::binary);
    const auto status = session.publish_live(input, draft, true);
    ok &= expect(status.ok, "skipped fill: live publish succeeds: " + status.message);

    std::map<std::uint64_t, std::vector<const MockTransport::WriteEvent*>> by_stream;
    for (const auto& write : transport.writes) {
        if (!is_data_stream_write(write) && !by_stream.contains(write.stream_id)) continue;
        by_stream[write.stream_id].push_back(&write);
    }
    const auto object_count = [](const std::vector<const MockTransport::WriteEvent*>& writes) {
        return static_cast<std::size_t>(std::count_if(writes.begin(), writes.end(),
                                                      [](const auto* write) { return !write->bytes.empty(); }));
    };
    // One stream carries the catalog; the other is audio group 0. Groups after
    // the range open nothing.
    ok &= expect(by_stream.size() == 2, "skipped fill: only the catalog and audio group 0 open streams (saw " +
                                            std::to_string(by_stream.size()) + ")");
    const std::vector<const MockTransport::WriteEvent*>* audio = nullptr;
    for (const auto& [stream_id, writes] : by_stream) {
        static_cast<void>(stream_id);
        if (audio == nullptr || object_count(writes) > object_count(*audio)) audio = &writes;
    }
    if (audio == nullptr) return expect(false, "skipped fill: an audio stream is written");
    ok &= expect(object_count(*audio) == 4, "skipped fill: the range delivers frames 0 to 3 (saw " +
                                                std::to_string(object_count(*audio)) + ")");
    const std::size_t fins = std::count_if(audio->begin(), audio->end(), [](const auto* write) { return write->fin; });
    ok &= expect(fins == 1, "skipped fill: the stream is finished exactly once (saw " + std::to_string(fins) + ")");
    ok &= expect(audio->back()->fin, "skipped fill: the stream's last write carries the FIN");
    return ok;
}

// An init segment laid out like a multi-rendition FFmpeg encode: vide_1,
// soun_2, vide_3 and vide_4, in trak order.
std::vector<std::uint8_t> make_live_abr_init_mp4() {
    const auto ftyp = make_box("ftyp", {'i', 's', 'o', '6', 0, 0, 0, 1, 'i', 's', 'o', '6', 'c', 'm', 'f', 'c'});
    const auto mdhd = make_full_box("mdhd",
                                    {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x5d, 0xc0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0});
    auto visual_header = std::vector<std::uint8_t>(78, 0);
    visual_header[24] = 0x01;
    visual_header[25] = 0x40;
    visual_header[27] = 0xf0;
    const auto video_entry = make_box("avc1", concat({visual_header, make_box("avcC", {1, 100, 0, 12, 0xff})}));
    auto audio_header = std::vector<std::uint8_t>(28, 0);
    audio_header[17] = 0x02;
    audio_header[24] = 0xbb;
    audio_header[25] = 0x80;
    const auto audio_entry = make_box(
        "mp4a", concat({audio_header,
                        make_box("esds", {0x00, 0x00, 0x00, 0x00, 0x03, 0x19, 0x00, 0x02, 0x00, 0x04, 0x11, 0x40,
                                          0x15, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05, 0x02, 0x10, 0x10})}));
    const auto trak = [&](std::uint8_t track_id, bool video) {
        const auto tkhd = make_full_box("tkhd", {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, track_id, 0, 0, 0, 0});
        const auto hdlr = make_full_box("hdlr", video ? std::vector<std::uint8_t>{0, 0, 0, 0, 'v', 'i', 'd', 'e', 0, 0, 0, 0}
                                                      : std::vector<std::uint8_t>{0, 0, 0, 0, 's', 'o', 'u', 'n', 0, 0, 0, 0});
        const auto stsd = make_full_box("stsd", concat({std::vector<std::uint8_t>{0, 0, 0, 1}, video ? video_entry : audio_entry}));
        const auto minf = make_box("minf", make_box("stbl", stsd));
        return make_box("trak", concat({tkhd, make_box("mdia", concat({mdhd, hdlr, minf}))}));
    };
    return concat({ftyp, make_box("moov", concat({trak(1, true), trak(2, false), trak(3, true), trak(4, true)}))});
}

// One fragment of one sample for track_id, whose 4-byte mdat payload is
// marker, so a test can find the sample on the data streams.
std::vector<std::uint8_t> make_live_track_fragment(std::uint32_t track_id, std::uint32_t decode_time, bool sync,
                                                   const std::array<std::uint8_t, 4>& marker) {
    auto be32 = [](std::uint32_t value) {
        std::vector<std::uint8_t> out;
        append_be32(out, value);
        return out;
    };
    auto flagged_full_box = [&](std::string_view type, std::uint32_t version_flags, std::vector<std::uint8_t> payload) {
        return make_box(type, concat({be32(version_flags), std::move(payload)}));
    };
    const std::uint32_t sample_flags = sync ? 0x02000000U : 0x01010000U;
    const auto tfhd = flagged_full_box("tfhd", 0x000038, concat({be32(track_id), be32(1000), be32(4), be32(sample_flags)}));
    const auto tfdt = flagged_full_box("tfdt", 0, be32(decode_time));
    const auto trun = flagged_full_box("trun", 0x000201, concat({be32(1), be32(16), be32(4)}));
    const auto moof = make_box("moof", make_box("traf", concat({tfhd, tfdt, trun})));
    return concat({moof, make_box("mdat", {marker.begin(), marker.end()})});
}

// Live CMAF stdin input with several video tracks: each track starts a group
// at its own keyframes, so every group opens with a keyframe, Group IDs are
// consecutive per track, and the alternates share one Group ID per keyframe
// instant (MSF section 4). Audio follows the first video track's groups.
bool test_live_stdin_groups_per_video_track(const EndpointConfig& endpoint, const TlsConfig& tls) {
    constexpr std::string_view kNamespace = "interop";
    constexpr auto draft = DraftVersion::kDraft16;
    constexpr std::uint64_t kInitial = 100;
    // Two GOPs: the reader can run ahead of the paced sender, and the queue
    // keeps each track's latest two groups, so a third would race the trim.
    constexpr std::uint8_t kGops = 2;
    constexpr std::uint8_t kFramesPerGop = 3;
    bool ok = true;
    MockTransport transport;
    transport.reads[0].push_back(encode_server_setup_message({.draft = draft, .max_request_id = 8}));
    transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
    transport.reads[0].push_back(encode_subscribe_message(1, kNamespace, "catalog", 1, draft));
    MoqtSession session(transport, std::string(kNamespace), true, false, false, std::chrono::seconds(1));
    session.set_initial_group_id(kInitial);
    ok &= expect(session.connect(endpoint, tls).ok, "per-track groups: session connects");

    // At each frame instant FFmpeg writes vide_1, soun_2, vide_3, vide_4.
    std::vector<std::uint8_t> bytes = make_live_abr_init_mp4();
    for (std::uint8_t gop = 0; gop < kGops; ++gop) {
        for (std::uint8_t frame = 0; frame < kFramesPerGop; ++frame) {
            const auto time = static_cast<std::uint32_t>((gop * kFramesPerGop + frame) * 1000);
            for (const std::uint8_t track_id : {1, 2, 3, 4}) {
                const bool sync = track_id == 2 || frame == 0;
                const auto fragment = make_live_track_fragment(track_id, time, sync, {0xF5, track_id, gop, frame});
                bytes.insert(bytes.end(), fragment.begin(), fragment.end());
            }
        }
    }
    std::istringstream input(std::string(bytes.begin(), bytes.end()));
    const auto status = session.publish_live(input, draft, true);
    ok &= expect(status.ok, "per-track groups: live publish succeeds: " + status.message);

    // Each data stream carries one group of one track. Collect its Group ID
    // and the markers it carries, in order.
    struct Stream {
        std::uint64_t group = 0;
        std::vector<std::uint8_t> bytes;
    };
    std::map<std::uint64_t, Stream> streams;
    for (const auto& write : transport.writes) {
        if (is_data_stream_write(write) && !streams.contains(write.stream_id)) {
            std::size_t offset = 0;
            std::uint64_t type = 0, alias = 0, group = 0;
            if (decode_varint(write.bytes, offset, type) && decode_varint(write.bytes, offset, alias) &&
                decode_varint(write.bytes, offset, group)) {
                streams[write.stream_id].group = group;
            }
        }
        const auto stream = streams.find(write.stream_id);
        if (stream != streams.end()) {
            stream->second.bytes.insert(stream->second.bytes.end(), write.bytes.begin(), write.bytes.end());
        }
    }
    // track ID -> (Group ID -> frames in stream order)
    std::map<std::uint8_t, std::map<std::uint64_t, std::vector<std::pair<std::uint8_t, std::uint8_t>>>> groups;
    for (const auto& [stream_id, stream] : streams) {
        static constexpr std::array<std::uint8_t, 5> kMdat{'m', 'd', 'a', 't', 0xF5};
        for (auto at = std::search(stream.bytes.begin(), stream.bytes.end(), kMdat.begin(), kMdat.end());
             at != stream.bytes.end() && stream.bytes.end() - at >= 8;
             at = std::search(at + 1, stream.bytes.end(), kMdat.begin(), kMdat.end())) {
            groups[at[5]][stream.group].emplace_back(at[6], at[7]);
        }
    }

    for (const std::uint8_t track_id : {1, 2, 3, 4}) {
        const std::string label = "per-track groups: track " + std::to_string(track_id) + ": ";
        const auto& track_groups = groups[track_id];
        ok &= expect(track_groups.size() == kGops, label + "one group per GOP, got " +
                                                       std::to_string(track_groups.size()));
        std::uint8_t gop = 0;
        for (const auto& [group_id, frames] : track_groups) {
            ok &= expect(group_id == kInitial + gop, label + "consecutive Group IDs shared across tracks, got " +
                                                         std::to_string(group_id));
            bool whole_gop = frames.size() == kFramesPerGop;
            for (std::size_t index = 0; whole_gop && index < frames.size(); ++index) {
                whole_gop = frames[index] == std::pair<std::uint8_t, std::uint8_t>{gop, static_cast<std::uint8_t>(index)};
            }
            ok &= expect(whole_gop, label + "each group holds its GOP's frames in order, keyframe first");
            ++gop;
        }
    }
    return ok;
}

// MSF section 5.2.12: set_video_alt_group() puts the video tracks of a live
// stdin catalog in one alternate group; unset, the catalog has no altGroup.
bool test_live_stdin_video_alt_group(const EndpointConfig& endpoint, const TlsConfig& tls) {
    constexpr std::string_view kNamespace = "interop";
    constexpr auto draft = DraftVersion::kDraft16;
    bool ok = true;
    for (const auto alt_group : {std::optional<std::uint32_t>{}, std::optional<std::uint32_t>{3}}) {
        const std::string label = alt_group ? "altGroup 3: " : "no altGroup: ";
        MockTransport transport;
        transport.reads[0].push_back(encode_server_setup_message({.draft = draft, .max_request_id = 8}));
        transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
        transport.reads[0].push_back(encode_subscribe_message(1, kNamespace, "catalog", 1, draft));
        MoqtSession session(transport, std::string(kNamespace), true, false, false, std::chrono::seconds(1));
        session.set_video_alt_group(alt_group);
        ok &= expect(session.connect(endpoint, tls).ok, label + "session connects");
        const auto bytes = concat({make_live_init_mp4(2), make_live_media_fragment(0, 0xAB)});
        std::istringstream input(std::string(bytes.begin(), bytes.end()));
        const auto status = session.publish_live(input, draft, true);
        ok &= expect(status.ok, label + "live publish succeeds: " + status.message);
        std::size_t catalogs = 0;
        std::size_t alt_groups = 0;
        for (const auto& write : transport.writes) {
            if (!is_data_stream_write(write)) continue;
            const std::string text(write.bytes.begin(), write.bytes.end());
            if (text.find("\"tracks\"") == std::string::npos) continue;
            ++catalogs;
            for (auto at = text.find("\"altGroup\":3"); at != std::string::npos;
                 at = text.find("\"altGroup\":3", at + 1)) {
                ++alt_groups;
            }
            ok &= expect(alt_group || text.find("\"altGroup\"") == std::string::npos,
                         label + "catalog must carry no altGroup");
        }
        ok &= expect(catalogs > 0, label + "a catalog is published");
        ok &= expect(alt_groups == (alt_group ? 2 * catalogs : 0),
                     label + "each catalog must give both video tracks the altGroup");
    }
    return ok;
}

// A relay may send PUBLISH_NAMESPACE to the live publisher at any time (moq-relay
// announces its namespaces to each peer). The live loops refuse it and go on
// publishing: the stdin path here, publish_live_objects (moq2ts-cli's path)
// below, and the SRT path in live_srt_discovery_test. The PUBLISH_NAMESPACE is
// written byte by byte from draft 18 Figure 17: Type 0x6, Length (16) 9,
// Request ID 9 (the template's REQUEST_UPDATE uses 1), a one-field Track
// Namespace "other", no parameters.
bool test_peer_publish_namespace_on_live_paths(const EndpointConfig& endpoint, const TlsConfig& tls) {
    constexpr std::string_view kNamespace = "test/live";
    constexpr std::size_t kEndGroup = openmoq::publisher::kMaxGroupId;
    constexpr DraftVersion draft = DraftVersion::kDraft18;
    const std::vector<std::uint8_t> publish_namespace{0x06, 0x00, 0x09, 0x09, 0x01, 0x05,
                                                      'o', 't', 'h', 'e', 'r', 0x00};
    bool ok = true;
    const auto setup = [&](MockTransport& transport, std::size_t& publish_stream_reads) {
        transport.reads[3].push_back(encode_server_setup_message({.draft = draft, .max_request_id = 100}));
        transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
        transport.reads[4].push_back(encode_draft18_publish_ok_with_filter(0, 0x04, 0, 0, kEndGroup));
        transport.reads[1].push_back(publish_namespace);
        transport.keep_open_streams.insert(1);
        transport.on_read = [&](MockTransport& current, std::uint64_t stream_id) {
            if (stream_id == 4 && ++publish_stream_reads == 2) {
                current.reads[4].push_back(encode_request_update_message(draft, 1, 1));
            }
        };
    };
    const auto refused = [&](const MockTransport& transport) {
        return std::any_of(transport.writes.begin(), transport.writes.end(), [&](const auto& write) {
            openmoq::publisher::transport::RequestError error;
            return write.stream_id == 1 && write.fin &&
                   openmoq::publisher::transport::decode_request_error(write.bytes, draft, error) &&
                   error.error_code == 0x3;
        });
    };
    {
        MockTransport transport;
        std::size_t publish_stream_reads = 0;
        setup(transport, publish_stream_reads);
        MoqtSession session(transport, std::string(kNamespace), true, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "live stdin PUBLISH_NAMESPACE: session connects");
        const auto bytes = concat({make_live_init_mp4(), make_live_media_fragment(0, 0xAB),
                                   make_live_media_fragment(1000, 0xAC), make_live_media_fragment(2000, 0xAD)});
        std::istringstream input(std::string(bytes.begin(), bytes.end()));
        const auto status = session.publish_live(input, draft, true);
        ok &= expect(status.ok, "live stdin PUBLISH_NAMESPACE: the publish goes on: " + status.message);
        ok &= expect(refused(transport), "live stdin PUBLISH_NAMESPACE: refused with NOT_SUPPORTED");
        ok &= expect(transport.last_close_code == 0, "live stdin PUBLISH_NAMESPACE: the session stays open");
    }
    {
        MockTransport transport;
        std::size_t publish_stream_reads = 0;
        setup(transport, publish_stream_reads);
        std::size_t object_index = 0;
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "events"}},
            .next_object = [&object_index]() -> std::optional<LiveObject> {
                if (object_index >= 3) return std::nullopt;
                const std::size_t group = object_index++ + 1;
                return LiveObject{.track_name = "events", .group_id = group, .subgroup_id = 0, .object_id = 0,
                                  .payload = {'M'}};
            },
        };
        MoqtSession session(transport, std::string(kNamespace), true, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "live objects PUBLISH_NAMESPACE: session connects");
        const auto status = session.publish_live_objects(source, draft);
        ok &= expect(status.ok, "live objects PUBLISH_NAMESPACE: the publish goes on: " + status.message);
        ok &= expect(session.publish_stats().objects_published == 3,
                     "live objects PUBLISH_NAMESPACE: every object is still published");
        ok &= expect(refused(transport), "live objects PUBLISH_NAMESPACE: refused with NOT_SUPPORTED");
        ok &= expect(transport.last_close_code == 0, "live objects PUBLISH_NAMESPACE: the session stays open");
    }
    return ok;
}

// openmoq/moqxr#99: a relay answers PUBLISH with PUBLISH_OK Forward=0 and an
// AbsoluteRange filter {0/0 .. 2^62-1}, then sends REQUEST_UPDATE Forward=1
// once a subscriber arrives. The filter's start/end must survive into the
// publisher-side settings; dropping them left {0/0 .. 0} and only Group 0
// was ever forwarded.
bool test_publish_ok_range_filter_survives_forward_update(const EndpointConfig& endpoint, const TlsConfig& tls) {
    constexpr std::string_view kNamespace = "test/live";
    constexpr std::size_t kEndGroup = openmoq::publisher::kMaxGroupId;
    constexpr DraftVersion draft = DraftVersion::kDraft18;
    bool ok = true;

    {
        // Live stdin (CMAF) in forward mode.
        MockTransport transport;
        transport.reads[3].push_back(encode_server_setup_message({.draft = draft, .max_request_id = 100}));
        transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
        transport.reads[4].push_back(encode_draft18_publish_ok_with_filter(0, 0x04, 0, 0, kEndGroup));
        std::size_t publish_stream_reads = 0;
        transport.on_read = [&](MockTransport& current, std::uint64_t stream_id) {
            if (stream_id == 4 && ++publish_stream_reads == 2) {
                current.reads[4].push_back(encode_request_update_message(draft, 1, 1));
            }
        };
        MoqtSession session(transport, std::string(kNamespace), true, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "#99 stdin: session connects");
        const auto bytes = concat({make_live_init_mp4(), make_live_media_fragment(0, 0xAB),
                                   make_live_media_fragment(1000, 0xAC), make_live_media_fragment(2000, 0xAD),
                                   make_live_media_fragment(3000, 0xAE)});
        std::istringstream input(std::string(bytes.begin(), bytes.end()));
        const auto status = session.publish_live(input, draft, true);
        ok &= expect(status.ok, "#99 stdin: live publish succeeds: " + status.message);
        const auto groups = data_stream_groups(transport, draft);
        const auto media = groups.find(1);
        ok &= expect(media != groups.end() &&
                         std::find(media->second.begin(), media->second.end(), 3) != media->second.end(),
                     "#99 stdin: groups above 0 must be sent after REQUEST_UPDATE Forward=1 "
                     "under an AbsoluteRange {0/0 .. 2^62-1} PUBLISH_OK filter");
    }

    {
        // publish_live_objects in forward mode.
        MockTransport transport;
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
        transport.reads[4].push_back(encode_draft18_publish_ok_with_filter(0, 0x04, 0, 0, kEndGroup));
        std::size_t publish_stream_reads = 0;
        transport.on_read = [&](MockTransport& current, std::uint64_t stream_id) {
            if (stream_id == 4 && ++publish_stream_reads == 2) {
                current.reads[4].push_back(encode_request_update_message(draft, 1, 1));
            }
        };
        std::size_t object_index = 0;
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "events"}},
            .next_object = [&object_index]() -> std::optional<LiveObject> {
                if (object_index >= 3) {
                    return std::nullopt;
                }
                const std::size_t group = object_index++ + 1;
                return LiveObject{.track_name = "events", .group_id = group, .subgroup_id = 0, .object_id = 0,
                                  .payload = {'M'}};
            },
        };
        MoqtSession session(transport, std::string(kNamespace), true, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "#99 objects: session connects");
        const auto status = session.publish_live_objects(source, draft);
        ok &= expect(status.ok, "#99 objects: publish succeeds: " + status.message);
        ok &= expect(session.publish_stats().objects_published == 3,
                     "#99 objects: every group above 0 must be sent after REQUEST_UPDATE Forward=1 "
                     "under an AbsoluteRange {0/0 .. 2^62-1} PUBLISH_OK filter");
    }
    return ok;
}

// Draft 22 section 3.1.2 (and draft 18 section 5.1.1): when the subscriber ends
// a subscription with STOP_SENDING on its request stream, the publisher MUST
// reset the subscription's open streams. A PUBLISH-initiated subscription is
// ended the same way as one the subscriber started with SUBSCRIBE. Only the
// publish_live_objects path is tested: the other paths take their objects from
// a reader thread, so when a stop is seen relative to the next object is not
// deterministic.
// --preannounce-tracks without forwarding: PUBLISH goes out paused, and a track
// is sent only once the relay resumes it with REQUEST_UPDATE on its PUBLISH
// stream. PUBLISH streams are 4 (catalog) and 8 (vide_1).
bool test_paused_preannounce(const EndpointConfig& endpoint, const TlsConfig& tls,
                             std::span<const std::uint8_t> source_bytes) {
    constexpr std::string_view kNamespace = "interop";
    bool ok = true;
    enum class Resume { kNever, kLater, kWithPublishOk, kPublishOkForwards };
    for (const DraftVersion draft : {DraftVersion::kDraft18, DraftVersion::kDraft22, DraftVersion::kDraft23}) {
        for (const Resume resume :
             {Resume::kNever, Resume::kLater, Resume::kWithPublishOk, Resume::kPublishOkForwards}) {
            // Only up to draft 20 does PUBLISH_OK carry FORWARD.
            if (resume == Resume::kPublishOkForwards && draft != DraftVersion::kDraft18) continue;
            const std::string label = std::string("paused preannounce ") + openmoq::publisher::to_string(draft) +
                                      " scenario " + std::to_string(static_cast<int>(resume)) + ": ";
            // From draft 21 on PUBLISH_OK has no FORWARD: the value the publisher sent stands.
            const auto publish_ok = [&](std::uint64_t request_id, std::uint8_t forward) {
                return draft == DraftVersion::kDraft18
                           ? encode_publish_ok_message(draft, request_id, forward)
                           : openmoq::publisher::transport::encode_request_ok_message(draft, request_id);
            };
            const auto resume_update = draft == DraftVersion::kDraft23
                                           ? encode_request_update_message(draft, 1, 0, 0x11)   // PAUSED 0
                                           : encode_request_update_message(draft, 1, 1, 0x10);  // FORWARD 1
            MockTransport transport;
            transport.reads[3].push_back(encode_server_setup_message({.draft = draft, .max_request_id = 100}));
            transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
            transport.reads[4].push_back(publish_ok(2, 0));
            auto video_ok = publish_ok(4, resume == Resume::kPublishOkForwards ? 1 : 0);
            if (resume == Resume::kWithPublishOk) {
                video_ok.insert(video_ok.end(), resume_update.begin(), resume_update.end());
            }
            transport.reads[8].push_back(video_ok);
            transport.keep_open_streams = {4, 8};
            std::size_t reads = 0;
            bool queued = false;
            transport.on_read = [&](MockTransport& current, std::uint64_t stream_id) {
                if (resume != Resume::kLater || stream_id != 8 || queued || ++reads < 3) return;
                queued = true;
                current.reads[8].push_back(resume_update);
            };
            MoqtSession session(transport, std::string(kNamespace), false, false, false,
                                std::chrono::seconds(1));
            session.set_preannounce_tracks(true);
            ok &= expect(session.connect(endpoint, tls).ok, label + "session connects");
            const auto status =
                session.publish(materialize_publish_plan(make_span_backed_plan(draft), source_bytes));
            ok &= expect(status.ok, label + "publish succeeds: " + status.message);
            for (const std::uint64_t stream : {4, 8}) {
                ok &= expect(std::any_of(transport.writes.begin(), transport.writes.end(), [&](const auto& write) {
                                 return write.stream_id == stream && message_type(write.bytes) == 0x1d;
                             }),
                             label + "PUBLISH is sent on stream " + std::to_string(stream));
            }
            const auto carried = [&](std::size_t offset, std::size_t size) {
                const std::vector<std::uint8_t> payload(source_bytes.begin() + offset,
                                                        source_bytes.begin() + offset + size);
                const auto holds = [&](const auto& write) {
                    return (write.stream_id & 0x3U) == 0x2U && ends_with(write.bytes, payload);
                };
                return std::any_of(transport.writes.begin(), transport.writes.end(), holds) ||
                       std::any_of(transport.object_write_attempts.begin(), transport.object_write_attempts.end(),
                                   holds);
            };
            ok &= expect(carried(4, 3) == (resume != Resume::kNever),
                         label + (resume == Resume::kNever ? "a paused track sends no media"
                                                           : "the resumed track is sent"));
            ok &= expect(!carried(0, 4), label + "the catalog, never resumed, is not sent");
        }
    }
    return ok;
}

// Draft 18 section 5.1: a second SUBSCRIBE to a Track is a duplicate only while
// the first subscription exists. publish() of a prepared plan must accept one
// after PUBLISH_DONE ended it, or after the subscriber stopped its request, and
// still refuse one while it is active.
// Paused preannounce on the live paths. PUBLISH streams are 4 (catalog) and 8
// (the media track). A resume arrives in the same read as PUBLISH_OK, so it is
// applied before any input is consumed.
bool test_paused_preannounce_live(const EndpointConfig& endpoint, const TlsConfig& tls) {
    constexpr std::string_view kNamespace = "interop";
    enum class Resume { kNothing, kMedia, kCatalog };
    bool ok = true;
    for (const bool stdin_input : {true, false}) {
        for (const DraftVersion draft : {DraftVersion::kDraft18, DraftVersion::kDraft22, DraftVersion::kDraft23}) {
            for (const Resume resume : {Resume::kNothing, Resume::kMedia, Resume::kCatalog}) {
                const std::string label = std::string("paused live preannounce ") +
                                          (stdin_input ? "stdin " : "objects ") +
                                          openmoq::publisher::to_string(draft) + " resume " +
                                          std::to_string(static_cast<int>(resume)) + ": ";
                const auto publish_ok = [&](std::uint64_t request_id) {
                    return draft == DraftVersion::kDraft18
                               ? encode_publish_ok_message(draft, request_id, 0)
                               : openmoq::publisher::transport::encode_request_ok_message(draft, request_id);
                };
                const auto update = draft == DraftVersion::kDraft23
                                        ? encode_request_update_message(draft, 1, 0, 0x11)
                                        : encode_request_update_message(draft, 1, 1, 0x10);
                MockTransport transport;
                transport.reads[3].push_back(encode_server_setup_message({.draft = draft, .max_request_id = 100}));
                transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
                for (const auto& [stream, request_id, resumed] :
                     {std::tuple{std::uint64_t{4}, std::uint64_t{2}, resume == Resume::kCatalog},
                      std::tuple{std::uint64_t{8}, std::uint64_t{4}, resume == Resume::kMedia}}) {
                    auto response = publish_ok(request_id);
                    if (resumed) response.insert(response.end(), update.begin(), update.end());
                    transport.reads[stream].push_back(response);
                }
                transport.keep_open_streams = {4, 8};
                MoqtSession session(transport, std::string(kNamespace), false, false, false,
                                    std::chrono::seconds(1));
                session.set_preannounce_tracks(true);
                ok &= expect(session.connect(endpoint, tls).ok, label + "session connects");
                const std::uint8_t media_marker = 0xAB;
                if (stdin_input) {
                    const auto bytes = concat({make_live_init_mp4(), make_live_media_fragment(0, media_marker)});
                    std::istringstream input(std::string(bytes.begin(), bytes.end()));
                    static_cast<void>(session.publish_live(input, draft, true));
                } else {
                    const std::vector<LiveObject> objects = {
                        LiveObject{.track_name = "catalog", .group_id = 0, .payload = {'C', 'A', 'T', 'A'}},
                        LiveObject{.track_name = "video", .group_id = 1, .payload = {media_marker}},
                    };
                    std::size_t next = 0;
                    LiveObjectSource source = listed_object_source(
                        {LiveTrack{.track_name = "catalog"}, LiveTrack{.track_name = "video"}}, objects, next);
                    // What stats() would report while the publish runs: a
                    // track resumed by the relay goes out with no SUBSCRIBE.
                    const auto counters = session.publish_counters();
                    std::uint64_t most_forwarding = 0;
                    std::uint64_t most_subscriptions = 0;
                    source.next_object = [&, read = source.next_object]() {
                        most_forwarding = std::max(most_forwarding, counters->tracks_forwarding());
                        most_subscriptions = std::max(most_subscriptions, counters->active_subscriptions());
                        return read();
                    };
                    static_cast<void>(session.publish_live_objects(source, draft));
                    ok &= expect(most_subscriptions == 0, label + "no subscription is counted");
                    ok &= expect((most_forwarding > 0) == (resume != Resume::kNothing),
                                 label + "tracks_forwarding counts the resumed track, got " +
                                     std::to_string(most_forwarding));
                    ok &= expect(counters->tracks_forwarding() == 0, label + "tracks_forwarding is 0 once it ends");
                }
                for (const std::uint64_t stream : {4, 8}) {
                    ok &= expect(std::any_of(transport.writes.begin(), transport.writes.end(), [&](const auto& write) {
                                     return write.stream_id == stream && message_type(write.bytes) == 0x1d;
                                 }),
                                 label + "PUBLISH is sent on stream " + std::to_string(stream));
                }
                const auto data_holds = [&](const std::string& text) {
                    const auto holds = [&](const auto& write) {
                        return (write.stream_id & 0x3U) == 0x2U &&
                               std::search(write.bytes.begin(), write.bytes.end(), text.begin(), text.end(),
                                           [](std::uint8_t a, char b) { return a == static_cast<std::uint8_t>(b); }) !=
                                   write.bytes.end();
                    };
                    return std::any_of(transport.writes.begin(), transport.writes.end(), holds) ||
                           std::any_of(transport.object_write_attempts.begin(), transport.object_write_attempts.end(),
                                       holds);
                };
                const bool media_sent = stdin_input ? data_holds("mdat") : data_holds(std::string(1, '\xab'));
                const bool catalog_sent = stdin_input ? data_holds("\"tracks\"") : data_holds("CATA");
                ok &= expect(media_sent == (resume == Resume::kMedia),
                             label + (resume == Resume::kMedia ? "the resumed media track is sent"
                                                               : "paused media is not sent"));
                ok &= expect(catalog_sent == (resume == Resume::kCatalog),
                             label + (resume == Resume::kCatalog ? "the resumed catalog is sent"
                                                                 : "the paused catalog is not sent"));
            }
        }
    }
    return ok;
}

bool test_draft18_resubscribe_after_subscription_ends(const EndpointConfig& endpoint, const TlsConfig& tls) {
    constexpr std::string_view kNamespace = "interop";
    constexpr DraftVersion draft = DraftVersion::kDraft18;
    enum class Ending { kPublishDone, kSubscriberStop, kStillActive };
    bool ok = true;
    for (const Ending ending : {Ending::kPublishDone, Ending::kSubscriberStop, Ending::kStillActive}) {
        const std::string label = std::string("draft-18 resubscribe scenario ") +
                                  std::to_string(static_cast<int>(ending)) + ": ";
        // The "ok" track's one Object is due 400 ms in, so with pacing its
        // subscription stays active until then.
        const std::uint64_t due_us = ending == Ending::kPublishDone ? 0 : 400000;
        PublishPlan plan = make_scheduling_plan(
            {{.track_name = "media", .group_id = 0, .subgroup_id = 0, .object_id = 0, .media_time_us = 0, .marker = 'A'},
             {.track_name = "media", .group_id = 1, .subgroup_id = 0, .object_id = 0, .media_time_us = due_us,
              .marker = 'B'}});
        plan.draft = openmoq::publisher::draft_profile(draft);
        MockTransport transport;
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
        transport.reads[1].push_back(encode_subscribe_message(1, kNamespace, "media", 1, draft));
        transport.keep_open_streams = {1, 5};
        bool resubscribed = false;
        transport.on_accept_timeout = [&](MockTransport& current, StreamDirection direction) {
            if (resubscribed || direction != StreamDirection::kBidirectional) return;
            const auto wrote_on_first = [&](std::uint64_t type) {
                return std::any_of(current.writes.begin(), current.writes.end(), [&](const auto& write) {
                    return write.stream_id == 1 && message_type(write.bytes) == type;
                });
            };
            if (!wrote_on_first(ending == Ending::kPublishDone ? 0x0b : 0x04)) return;
            resubscribed = true;
            if (ending == Ending::kSubscriberStop) current.peer_stopped_media_streams.insert(1);
            current.reads[5].push_back(encode_subscribe_message(3, kNamespace, "media", 1, draft));
        };
        MoqtSession session(transport, std::string(kNamespace), false, false, true, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, label + "session connects");
        const auto status = session.publish(plan);
        ok &= expect(status.ok, label + "publish succeeds: " + status.message);
        std::uint64_t response = 0;
        for (const auto& write : transport.writes) {
            if (write.stream_id != 5) continue;
            const auto type = message_type(write.bytes);
            if (type == 0x04 || type == 0x05) {
                response = *type;
                break;
            }
        }
        const std::uint64_t expected = ending == Ending::kStillActive ? 0x05 : 0x04;
        ok &= expect(resubscribed && response == expected,
                     label + (ending == Ending::kStillActive ? "a second SUBSCRIBE while one is active is refused"
                                                             : "a SUBSCRIBE after the first ended gets SUBSCRIBE_OK") +
                         ", got message type " + std::to_string(response));
    }
    return ok;
}

bool test_publish_request_stream_stop_sending_ends_subscription(const EndpointConfig& endpoint,
                                                                const TlsConfig& tls) {
    constexpr std::string_view kNamespace = "test/live";
    constexpr DraftVersion draft = DraftVersion::kDraft18;
    bool ok = true;

    {
        // publish_live_objects: the first group's first Object leaves its
        // subgroup stream open, then the subscriber stops.
        MockTransport transport;
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
        transport.reads[4].push_back(encode_draft18_publish_ok_with_filter(1, 0x04, 0, 0,
                                                                           openmoq::publisher::kMaxGroupId));
        std::optional<std::uint64_t> open_subgroup;
        transport.on_try_write_object = [&](MockTransport& current, const MockTransport::ObjectWriteEvent& event) {
            if (!open_subgroup && !event.bytes.empty() && event.bytes.back() == 'M') {
                open_subgroup = event.stream_id;
                current.peer_stopped_media_streams.insert(4);
            }
            return ObjectWriteResult{ObjectWriteDisposition::kAccepted, {}};
        };
        const std::vector<LiveObject> objects = {
            LiveObject{.track_name = "events", .group_id = 1, .subgroup_id = 0, .object_id = 0,
                       .payload = {'M'}, .final_in_subgroup = false},
            LiveObject{.track_name = "events", .group_id = 1, .subgroup_id = 0, .object_id = 1,
                       .payload = {'N'}},
            LiveObject{.track_name = "events", .group_id = 2, .subgroup_id = 0, .object_id = 0,
                       .payload = {'O'}},
        };
        std::size_t object_index = 0;
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "events"}},
            .next_object = [&]() -> std::optional<LiveObject> {
                if (object_index >= objects.size()) {
                    return std::nullopt;
                }
                return objects[object_index++];
            },
        };
        MoqtSession session(transport, std::string(kNamespace), true, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "PUBLISH STOP_SENDING objects: session connects");
        const auto status = session.publish_live_objects(source, draft);
        ok &= expect(status.ok, "PUBLISH STOP_SENDING objects: publish succeeds: " + status.message);
        ok &= expect(open_subgroup.has_value() && reset_with_cancelled(transport, *open_subgroup),
                     "PUBLISH STOP_SENDING objects: the open subgroup stream is reset with CANCELLED");
        ok &= expect(session.publish_stats().objects_published == 1,
                     "PUBLISH STOP_SENDING objects: no object is sent after the subscriber stopped");
    }
    return ok;
}

// MoqTransport section 2.5: live stdin publishing numbers media and catalog
// groups from set_initial_group_id() on every draft, not only on draft-22
// migration.
// Draft-21 or draft-22 catalog SUBSCRIBE "interop"/"catalog" with FORWARD=1
// and a Next Object LOCATION_FILTER, optionally carrying FILL_PARAMETERS with
// the given value. Draft 22's filter is the Filter Type 5 with no Length;
// draft 21's is a Length and the two-field Next Object {0, 0}.
std::vector<std::uint8_t> encode_catalog_subscribe_with_fill(DraftVersion draft, std::uint8_t request_id,
                                                             std::optional<std::vector<std::uint8_t>> fill) {
    std::vector<std::uint8_t> payload{request_id, 0x01, 0x07, 'i', 'n', 't', 'e', 'r', 'o', 'p',
                                      0x07, 'c', 'a', 't', 'a', 'l', 'o', 'g',
                                      static_cast<std::uint8_t>(fill ? 3 : 2), 0x10, 0x01, 0x11};
    append_bytes(payload, draft == DraftVersion::kDraft22 ? std::vector<std::uint8_t>{0x05}
                                                          : std::vector<std::uint8_t>{0x02, 0x00, 0x00});
    if (fill) {
        payload.push_back(0x02);  // FILL_PARAMETERS
        payload.push_back(static_cast<std::uint8_t>(fill->size()));
        append_bytes(payload, *fill);
    }
    std::vector<std::uint8_t> message{0x03};
    append_be16(message, static_cast<std::uint16_t>(payload.size()));
    append_bytes(message, payload);
    return message;
}

// MSF section 5: every catalog subscriber needs the current catalog, not only
// the first one in a session. A relay re-subscribes to the catalog for each
// new viewer once the previous ones have left.
bool test_live_stdin_catalog_reaches_every_subscriber(const EndpointConfig& endpoint, const TlsConfig& tls) {
    constexpr std::string_view kNamespace = "interop";
    for (const auto draft : {DraftVersion::kDraft21, DraftVersion::kDraft22}) {
        const std::string label = openmoq::publisher::to_string(draft) + ": ";
        MockTransport transport;
        transport.reads[3].push_back(encode_server_setup_message({.draft = draft, .max_request_id = 100}));
        transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
        transport.reads[4].push_back(encode_publish_namespace_ok_message(draft, 2));
        transport.reads[1].push_back(encode_subscribe_message(1, kNamespace, "catalog", 1, draft));
        // A later subscriber with no fill, then one joining the current group:
        // FILL_PARAMETERS {count 1, LOCATION_FILTER StartGroup 1}. The fill
        // bytes read the same on both drafts: draft 22's are Filter Type 1 and
        // StartGroup 1, draft 21's are Length 1 and StartGroup 1.
        transport.reads[5].push_back(encode_catalog_subscribe_with_fill(draft, 3, std::nullopt));
        transport.reads[9].push_back(
            encode_catalog_subscribe_with_fill(draft, 5, std::vector<std::uint8_t>{0x01, 0x21, 0x01, 0x01}));
        // A fill whose range, Absolute Start {5,0}, lies past Largest Object:
        // the fill range is empty (§3.4), so no fill fetch stream. Draft 22:
        // Filter Type 2 {5, 0}; draft 21: Length 2 {5, 0}.
        transport.reads[13].push_back(
            encode_catalog_subscribe_with_fill(draft, 7, std::vector<std::uint8_t>{0x01, 0x21, 0x02, 0x05, 0x00}));
        // A fill starting at the Next Group, StartGroup 0, also lies past
        // Largest Object.
        transport.reads[17].push_back(
            encode_catalog_subscribe_with_fill(draft, 9, std::vector<std::uint8_t>{0x01, 0x21, 0x01, 0x00}));
        MoqtSession session(transport, std::string(kNamespace), true, false, false, std::chrono::seconds(1));
        bool ok = expect(session.connect(endpoint, tls).ok, label + "catalog subscribers session connects");
        const auto bytes = concat({make_live_init_mp4(), make_live_media_fragment(0, 0xAB)});
        std::istringstream input(std::string(bytes.begin(), bytes.end()));
        const auto status = session.publish_live(input, draft, true);
        ok &= expect(status.ok, label + "catalog subscribers live publish succeeds: " + status.message);

        const auto subscribe_ok_on = [&](std::uint64_t stream_id) -> std::optional<std::vector<std::uint8_t>> {
            for (const auto& write : transport.writes) {
                if (write.stream_id == stream_id && message_type(write.bytes) == 0x04) return write.bytes;
            }
            return std::nullopt;
        };
        using openmoq::publisher::transport::encode_subscribe_ok_message;
        ok &= expect(subscribe_ok_on(1) == encode_subscribe_ok_message(draft, 1, 0, 0, 0, false),
                     label + "the first catalog SUBSCRIBE_OK omits LARGEST_OBJECT before any catalog is sent");
        ok &= expect(subscribe_ok_on(5) == encode_subscribe_ok_message(draft, 3, 0, 0, 0, true),
                     label + "a later catalog SUBSCRIBE_OK reports LARGEST_OBJECT {0,0} (§9.20.17)");

        // Without a usable fill, a later subscriber gets the unchanged catalog
        // as a new independent group; the joining fill subscriber gets none.
        const auto groups = data_stream_groups(transport, draft);
        const auto catalog = groups.find(0);
        const std::vector<std::uint64_t> expected_groups{0, 1, 2, 3};
        ok &= expect(catalog != groups.end() && catalog->second == expected_groups,
                     label + "a later catalog subscriber without a fill receives the catalog as a new group");

        {
            ok &= expect(subscribe_ok_on(9) == encode_subscribe_ok_message(draft, 5, 0, 1, 0, true),
                         label + "the joining catalog SUBSCRIBE_OK reports LARGEST_OBJECT {1,0}");
            const MockTransport::WriteEvent* fill = nullptr;
            for (const auto& write : transport.writes) {
                if (write.bytes.size() > 2 && write.bytes[0] == 0x05 && write.bytes[1] == 5) fill = &write;
            }
            const std::vector<std::uint8_t> fill_prefix{0x05, 0x05, 0x1c, 0x01, 0x00, 0x80};
            ok &= expect(fill != nullptr && fill->fin && (fill->stream_id & 0x3ULL) == 0x2ULL &&
                             std::equal(fill_prefix.begin(), fill_prefix.end(), fill->bytes.begin()),
                         label + "a catalog SUBSCRIBE joining the current group gets {1,0} on a fill fetch stream ending in FIN");
            if (fill != nullptr) {
                const std::string_view expected_key = "\"version\"";
                ok &= expect(std::search(fill->bytes.begin(), fill->bytes.end(), expected_key.begin(),
                                         expected_key.end()) != fill->bytes.end(),
                             label + "the catalog fill object carries the catalog JSON");
                ok &= expect(std::none_of(transport.reset_calls.begin(), transport.reset_calls.end(),
                                          [&](const auto& reset) { return reset.first == fill->stream_id; }),
                             label + "a served catalog fill is not reset");
            }
            ok &= expect(subscribe_ok_on(13) == encode_subscribe_ok_message(draft, 7, 0, 1, 0, true) &&
                             std::none_of(transport.writes.begin(), transport.writes.end(),
                                          [](const auto& write) {
                                              return write.bytes.size() > 1 && write.bytes[0] == 0x05 &&
                                                     write.bytes[1] == 7;
                                          }),
                         label + "a catalog fill range past Largest Object opens no fill fetch stream");
            ok &= expect(subscribe_ok_on(17) == encode_subscribe_ok_message(draft, 9, 0, 2, 0, true) &&
                             std::none_of(transport.writes.begin(), transport.writes.end(),
                                          [](const auto& write) {
                                              return write.bytes.size() > 1 && write.bytes[0] == 0x05 &&
                                                     write.bytes[1] == 9;
                                          }),
                         label + "a catalog fill starting at the Next Group opens no fill fetch stream");
        }
        if (!ok) return false;
    }
    return true;
}

// §9.20.17: LARGEST_OBJECT is the Largest Object in the Track, and a
// publisher that has published Objects on it MUST include it. While a catalog
// subscription is paused the publisher keeps producing catalog groups; the
// REQUEST_UPDATE_OK that resumes it reports the newest one, not the last
// Largest the subscriber saw.
bool test_live_stdin_catalog_resume_reports_current_largest(const EndpointConfig& endpoint, const TlsConfig& tls) {
    constexpr std::string_view kNamespace = "interop";
    for (const auto draft : {DraftVersion::kDraft18, DraftVersion::kDraft21, DraftVersion::kDraft22}) {
        const std::string label = openmoq::publisher::to_string(draft) + ": ";
        MockTransport transport;
        transport.keep_open_streams.insert(1);
        transport.reads[3].push_back(encode_server_setup_message({.draft = draft, .max_request_id = 100}));
        transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
        transport.reads[4].push_back(encode_publish_namespace_ok_message(draft, 2));
        transport.reads[1].push_back(encode_subscribe_message(1, kNamespace, "catalog", 1, draft));
        // Pause the catalog subscription after its first group, and resume it
        // once the publisher has produced another.
        std::set<std::uint64_t> seen_streams;
        std::size_t catalog_groups = 0;
        transport.on_try_write_object = [&](MockTransport& current, const MockTransport::ObjectWriteEvent& event) {
            std::size_t offset = 0;
            std::uint64_t type = 0, alias = 1;
            using openmoq::publisher::transport::decode_vi64;
            if (seen_streams.insert(event.stream_id).second && decode_vi64(event.bytes, offset, type) &&
                decode_vi64(event.bytes, offset, alias) && alias == 0) {
                ++catalog_groups;
                if (catalog_groups == 1) {
                    current.reads[1].push_back(encode_request_update_message(draft, 3, 0, 0x10));
                } else if (catalog_groups == 2) {
                    current.reads[1].push_back(encode_request_update_message(draft, 5, 1, 0x10));
                }
            }
            return ObjectWriteResult{ObjectWriteDisposition::kAccepted, {}};
        };
        MoqtSession session(transport, std::string(kNamespace), true, false, false, std::chrono::seconds(3));
        session.set_catalog_republish_interval(std::chrono::seconds(1));
        bool ok = expect(session.connect(endpoint, tls).ok, label + "catalog resume session connects");
        const auto bytes = concat({make_live_init_mp4(), make_live_media_fragment(0, 0xAB)});
        std::istringstream input(std::string(bytes.begin(), bytes.end()));
        const auto status = session.publish_live(input, draft, true);
        ok &= expect(status.ok, label + "catalog resume live publish succeeds: " + status.message);
        std::vector<std::vector<std::uint8_t>> request_oks;
        for (const auto& write : transport.writes) {
            if (write.stream_id == 1 && message_type(write.bytes) == 0x07) request_oks.push_back(write.bytes);
        }
        using openmoq::publisher::transport::encode_request_ok_message;
        ok &= expect(catalog_groups >= 2, label + "the publisher produces a catalog group while the subscription is paused");
        ok &= expect(request_oks.size() == 2 && request_oks[0] == encode_request_ok_message(draft, 3, 0, 0),
                     label + "the pausing REQUEST_UPDATE_OK reports the catalog's Largest Object {0,0}");
        ok &= expect(request_oks.size() == 2 && request_oks[1] == encode_request_ok_message(draft, 5, 1, 0),
                     label + "the resuming REQUEST_UPDATE_OK reports the newest catalog group {1,0}");
        if (!ok) return false;
    }
    return true;
}

// Draft 18 §10.2.11: "If Objects have been published on this Track the
// Publisher MUST include" LARGEST_OBJECT. A relay answers a later subscriber
// from it, and a joining FETCH needs it. A live stdin media SUBSCRIBE that
// arrives after a media object went out reports it; the first catalog
// SUBSCRIBE, answered before any catalog object exists, has none to report.
bool test_live_stdin_draft18_subscribe_ok_reports_largest(const EndpointConfig& endpoint, const TlsConfig& tls) {
    constexpr std::string_view kNamespace = "interop";
    constexpr auto draft = DraftVersion::kDraft18;
    MockTransport transport;
    transport.keep_open_streams.insert(1);
    transport.reads[3].push_back(encode_server_setup_message({.draft = draft, .max_request_id = 100}));
    transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
    transport.reads[4].push_back(encode_publish_namespace_ok_message(draft, 2));
    transport.reads[1].push_back(encode_subscribe_message(1, kNamespace, "catalog", 1, draft));
    // Once the media object has been written, a media subscriber arrives.
    bool queued = false;
    transport.on_try_write_object = [&](MockTransport& current, const MockTransport::ObjectWriteEvent& event) {
        if (!queued && !event.bytes.empty() && event.bytes.back() == 0xAB) {
            current.reads[5].push_back(encode_subscribe_message(3, kNamespace, "vide_1", 1, draft));
            queued = true;
        }
        return ObjectWriteResult{ObjectWriteDisposition::kAccepted, {}};
    };
    MoqtSession session(transport, std::string(kNamespace), true, false, false, std::chrono::seconds(3));
    session.set_catalog_republish_interval(std::chrono::seconds(1));
    bool ok = expect(session.connect(endpoint, tls).ok, "draft-18 largest: session connects");
    const auto bytes = concat({make_live_init_mp4(), make_live_media_fragment(0, 0xAB)});
    std::istringstream input(std::string(bytes.begin(), bytes.end()));
    const auto status = session.publish_live(input, draft, true);
    ok &= expect(status.ok, "draft-18 largest: live publish succeeds: " + status.message);
    const auto subscribe_ok_on = [&](std::uint64_t stream_id) -> std::optional<std::vector<std::uint8_t>> {
        for (const auto& write : transport.writes) {
            if (write.stream_id == stream_id && message_type(write.bytes) == 0x04) return write.bytes;
        }
        return std::nullopt;
    };
    const auto reports = [&](std::uint64_t stream_id, std::uint64_t request_id, std::size_t group,
                             std::size_t object) {
        const auto subscribe_ok = subscribe_ok_on(stream_id);
        for (std::uint64_t alias = 0; alias < 8; ++alias) {
            using openmoq::publisher::transport::encode_subscribe_ok_message;
            if (subscribe_ok == encode_subscribe_ok_message(draft, request_id, alias, group, object, true)) return true;
        }
        return false;
    };
    using openmoq::publisher::transport::encode_subscribe_ok_message;
    ok &= expect(queued, "draft-18 largest: the media object is written");
    ok &= expect(subscribe_ok_on(1) == encode_subscribe_ok_message(draft, 1, 0, 0, 0, false),
                 "draft-18 largest: the first catalog SUBSCRIBE_OK omits LARGEST_OBJECT before any catalog is sent");
    ok &= expect(reports(5, 3, 0, 0), "draft-18 largest: a media SUBSCRIBE_OK reports LARGEST_OBJECT {0,0}");
    return ok;
}

bool test_live_stdin_initial_group_id(const EndpointConfig& endpoint, const TlsConfig& tls) {
    constexpr std::uint64_t kInitial = 1700000000000ULL;
    constexpr std::string_view kNamespace = "interop";
    bool ok = true;
    for (const auto draft : {DraftVersion::kDraft16, DraftVersion::kDraft18, DraftVersion::kDraft21,
                             DraftVersion::kDraft22}) {
        const std::string label = "draft " + std::to_string(static_cast<int>(draft)) + ": ";
        MockTransport transport;
        if (draft18_family(draft)) {
            transport.reads[3].push_back(encode_server_setup_message({.draft = draft, .max_request_id = 100}));
            transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
            transport.reads[4].push_back(encode_publish_namespace_ok_message(draft, 2));
            transport.reads[1].push_back(encode_subscribe_message(1, kNamespace, "catalog", 1, draft));
        } else {
            transport.reads[0].push_back(encode_server_setup_message({.draft = draft, .max_request_id = 8}));
            transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
            transport.reads[0].push_back(encode_subscribe_message(1, kNamespace, "catalog", 1, draft));
        }
        MoqtSession session(transport, std::string(kNamespace), true, false, false, std::chrono::seconds(1));
        session.set_initial_group_id(kInitial);
        ok &= expect(session.connect(endpoint, tls).ok, label + "initial Group ID session connects");
        const auto bytes = concat({make_live_init_mp4(), make_live_media_fragment(0, 0xAB),
                                   make_live_media_fragment(1000, 0xAC)});
        std::istringstream input(std::string(bytes.begin(), bytes.end()));
        const auto status = session.publish_live(input, draft, true);
        ok &= expect(status.ok, label + "initial Group ID live publish succeeds: " + status.message);
        const auto groups = data_stream_groups(transport, draft);
        const auto catalog = groups.find(0);
        const auto media = groups.find(1);
        ok &= expect(catalog != groups.end() && !catalog->second.empty() && catalog->second.front() == kInitial,
                     label + "first catalog group must equal the initial Group ID");
        ok &= expect(media != groups.end() && media->second.size() == 2 && media->second[0] == kInitial &&
                         media->second[1] == kInitial + 1,
                     label + "media groups must count up from the initial Group ID");
        const auto floor = session.live_resume_group_floor();
        ok &= expect(floor && *floor == kInitial + 2, label + "migration floor must stay above the initial Group ID");
        const auto catalog_floor = session.live_resume_catalog_group_floor();
        ok &= expect(catalog_floor && *catalog_floor == kInitial + 1,
                     label + "catalog migration floor must follow the last catalog group");
    }

    {
        // The resume floors only ever raise the base, on every draft: a retry
        // after a failed session resumes like a draft-22 migration. A resumed
        // session must not reuse a catalog Location either: its catalog
        // differs from the previous session's (generatedAt).
        for (const auto [draft, resume_floor, expected] :
             {std::tuple{DraftVersion::kDraft22, kInitial + 50, kInitial + 50},
              std::tuple{DraftVersion::kDraft22, std::uint64_t{7}, kInitial},
              std::tuple{DraftVersion::kDraft18, kInitial + 50, kInitial + 50}}) {
            MockTransport transport;
            transport.reads[3].push_back(encode_server_setup_message({.draft = draft, .max_request_id = 100}));
            transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
            transport.reads[4].push_back(encode_publish_namespace_ok_message(draft, 2));
            transport.reads[1].push_back(encode_subscribe_message(1, kNamespace, "catalog", 1, draft));
            MoqtSession session(transport, std::string(kNamespace), true, false, false, std::chrono::seconds(1));
            session.set_initial_group_id(kInitial);
            ok &= expect(session.connect(endpoint, tls).ok, "resume floor session connects");
            const auto bytes = concat({make_live_init_mp4(), make_live_media_fragment(0, 0xAB)});
            std::istringstream input(std::string(bytes.begin(), bytes.end()));
            const auto status = session.publish_live(input, draft, true, false, {}, resume_floor, resume_floor + 1);
            ok &= expect(status.ok, "resume floor live publish succeeds: " + status.message);
            const auto groups = data_stream_groups(transport, draft);
            const auto catalog = groups.find(0);
            const auto media = groups.find(1);
            ok &= expect(media != groups.end() && !media->second.empty() && media->second.front() == expected,
                         "first media group must be max(initial, resume floor)");
            const auto expected_catalog = std::max(kInitial, resume_floor + 1);
            ok &= expect(catalog != groups.end() && !catalog->second.empty() &&
                             catalog->second.front() == expected_catalog,
                         "first catalog group must be max(initial, catalog resume floor)");
        }
    }

    {
        MockTransport transport;
        const auto draft = DraftVersion::kDraft18;
        transport.reads[3].push_back(encode_server_setup_message({.draft = draft, .max_request_id = 100}));
        transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
        transport.reads[4].push_back(encode_publish_namespace_ok_message(draft, 2));
        transport.reads[1].push_back(encode_subscribe_message(1, kNamespace, "catalog", 1, draft));
        MoqtSession session(transport, std::string(kNamespace), true, false, false, std::chrono::seconds(1));
        session.set_initial_group_id(openmoq::publisher::kMaxGroupId);
        ok &= expect(session.connect(endpoint, tls).ok, "CMAF group exhaustion session connects");
        const auto bytes = concat({make_live_init_mp4(), make_live_media_fragment(0, 0xAB),
                                   make_live_media_fragment(1000, 0xAC)});
        std::istringstream input(std::string(bytes.begin(), bytes.end()));
        const auto status = session.publish_live(input, draft, true);
        ok &= expect(!status.ok && status.message.find("exhausted group IDs") != std::string::npos,
                     "CMAF group exhaustion must fail rather than silently discard the next keyframe");
    }

    {
        // Above 2^62-1 the publish fails before any setup traffic.
        MockTransport transport;
        MoqtSession session(transport, std::string(kNamespace), true, false, false, std::chrono::seconds(1));
        session.set_initial_group_id(openmoq::publisher::kMaxGroupId + 1);
        ok &= expect(session.connect(endpoint, tls).ok, "oversized initial Group ID session connects");
        const auto bytes = make_live_init_mp4();
        std::istringstream input(std::string(bytes.begin(), bytes.end()));
        const auto status = session.publish_live(input, DraftVersion::kDraft18, true);
        ok &= expect(!status.ok && status.message.find("2^62-1") != std::string::npos,
                     "initial Group ID above 2^62-1 must fail the live publish: " + status.message);
        ok &= expect(session.publish_stats().objects_published == 0,
                     "oversized initial Group ID must publish nothing");
    }
    return ok;
}

// Draft 18 §10.2.11 and draft 22 §9.20.17: "If Objects have been published on
// this Track the Publisher MUST include this parameter." publish_live_objects
// answers a catalog subscriber that comes after the catalog went out the way
// publish_live does: SUBSCRIBE_OK reports the catalog's Largest Object, a
// draft-22 fill that covers it is served on a fill fetch stream, a draft-18
// Joining FETCH (MSF section 5) gets it, and otherwise the catalog goes out
// again in a new Group, which a Largest Object, Next Group Start, or Next
// Object filter includes, with or without a Joining FETCH.
// The first catalog subscriber, answered before any catalog went out, gets no
// Largest Object and Group 0. A relay re-subscribes this way (field case D7):
// its first catalog subscription ends, and a new viewer brings a new one.
bool test_live_objects_catalog_late_subscriber(const EndpointConfig& endpoint, const TlsConfig& tls) {
    constexpr std::string_view kNamespace = "interop";
    const std::vector<std::uint8_t> catalog_payload = {'C', 'A', 'T'};
    struct Case {
        DraftVersion draft;
        bool fill;
        bool joining_fetch;
        std::string_view name;
        // Draft 18 Filter Type: Largest Object (0x2) or Next Group Start (0x1).
        std::uint64_t filter = 0x02;
    };
    bool ok = true;
    // Run each case without and with publisher priorities (catalog 32, other
    // 200; the bare "video" LiveTrack has no media type, so it counts as other):
    // each value reaches its SUBSCRIBE_OK, and the catalog's its FETCH objects.
    for (const bool prioritized : {false, true})
    for (const Case& test_case : {Case{DraftVersion::kDraft18, false, false, "Largest Object filter"},
                                  Case{DraftVersion::kDraft18, false, false, "Next Group Start filter", 0x01},
                                  Case{DraftVersion::kDraft18, false, true, "Joining FETCH"},
                                  Case{DraftVersion::kDraft22, false, false, "Next Object filter"},
                                  Case{DraftVersion::kDraft22, true, false, "current-group fill"}}) {
        const DraftVersion draft = test_case.draft;
        const std::string label = openmoq::publisher::to_string(draft) + " " + std::string(test_case.name) +
                                  (prioritized ? " with priorities" : "") + ": ";
        const std::optional<std::uint8_t> catalog_priority =
            prioritized ? std::optional<std::uint8_t>(32) : std::nullopt;
        std::vector<openmoq::publisher::ObjectProperty> catalog_properties;
        if (catalog_priority) catalog_properties.push_back({0x0e, std::uint64_t{*catalog_priority}});
        MockTransport transport;
        transport.reads[3].push_back(encode_server_setup_message({.draft = draft, .max_request_id = 100}));
        transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
        transport.reads[1].push_back(encode_subscribe_message(1, kNamespace, "catalog", 1, draft));
        transport.reads[5].push_back(encode_subscribe_message(3, kNamespace, "video", 1, draft));
        for (const std::uint64_t id : {1, 5, 9, 13}) transport.keep_open_streams.insert(id);
        bool late_subscribed = false;
        transport.on_try_write_object =
            [&](MockTransport& current, const MockTransport::ObjectWriteEvent& event) -> ObjectWriteResult {
                if (ends_with(event.bytes, {'V', '1'})) {
                    // The first catalog subscriber leaves.
                    current.peer_stopped_media_streams.insert(1);
                } else if (ends_with(event.bytes, {'V', '2'}) && !late_subscribed) {
                    late_subscribed = true;
                    // Draft 22: Next Object, optionally with FILL_PARAMETERS
                    // {count 1, LOCATION_FILTER Relative StartGroup 1}, which
                    // fills the current Group (§3.5). Draft 18: Largest Object
                    // or Next Group Start, without a Joining FETCH unless the
                    // case adds one.
                    current.reads[9].push_back(
                        draft == DraftVersion::kDraft22
                            ? encode_catalog_subscribe_with_fill(
                                  draft, 5,
                                  test_case.fill ? std::optional<std::vector<std::uint8_t>>(
                                                       std::vector<std::uint8_t>{0x01, 0x21, 0x01, 0x01})
                                                 : std::nullopt)
                            : encode_subscribe_message(5, kNamespace, "catalog", 1, draft, 0, 0, 128, 0, 0, 0,
                                                       test_case.filter));
                    if (test_case.joining_fetch) {
                        // Relative Joining FETCH (type 0x2) of subscription 5,
                        // Joining Start 0: the current catalog Group.
                        current.reads[13].push_back({0x16, 0x00, 0x05, 7, 0x2, 5, 0, 0});
                    }
                }
                return {ObjectWriteDisposition::kAccepted, {}};
            };
        const std::vector<LiveObject> objects = {
            LiveObject{.track_name = "catalog", .group_id = 0, .payload = catalog_payload},
            LiveObject{.track_name = "video", .group_id = 1, .payload = {'V', '1'}},
            LiveObject{.track_name = "video", .group_id = 2, .payload = {'V', '2'}},
            LiveObject{.track_name = "video", .group_id = 3, .payload = {'V', '3'}},
            LiveObject{.track_name = "video", .group_id = 4, .payload = {'V', '4'}},
        };
        std::size_t object_index = 0;
        LiveObjectSource source = listed_object_source(
            {LiveTrack{.track_name = "catalog"}, LiveTrack{.track_name = "video"}}, objects, object_index);
        // The last video Group waits for the late catalog subscription.
        source.next_object = [&]() -> std::optional<LiveObject> {
            if (object_index >= objects.size() || (object_index >= 4 && !late_subscribed)) return std::nullopt;
            return objects[object_index++];
        };
        source.is_finished = [&]() { return object_index >= objects.size(); };
        MoqtSession session(transport, std::string(kNamespace), false, false, false, std::chrono::seconds(1));
        if (prioritized) {
            session.set_publisher_priorities(openmoq::publisher::PublisherPriorities{.catalog = 32, .other = 200});
        }
        ok &= expect(session.connect(endpoint, tls).ok, label + "late catalog subscriber session connects");
        const TransportStatus status = session.publish_live_objects(source, draft);
        ok &= expect(status.ok, label + "late catalog subscriber publish succeeds: " + status.message);
        ok &= expect(late_subscribed, label + "the late catalog subscription arrives");

        using openmoq::publisher::transport::encode_subscribe_ok_message;
        ok &= expect(wrote(transport, 1, encode_subscribe_ok_message(draft, 1, 0, 0, 0, false, catalog_properties)),
                     label + "the first catalog SUBSCRIBE_OK omits LARGEST_OBJECT before any catalog is sent");
        ok &= expect(wrote(transport, 9, encode_subscribe_ok_message(draft, 5, 0, 0, 0, true, catalog_properties)),
                     label + "the late catalog SUBSCRIBE_OK reports LARGEST_OBJECT {0,0}");
        // Video SUBSCRIBE_OK on stream 5 ends with DEFAULT_PUBLISHER_PRIORITY
        // 200 (two-byte vi64 0x80 0xc8) only with priorities.
        ok &= expect(std::any_of(transport.writes.begin(), transport.writes.end(),
                                 [&](const auto& write) {
                                     return write.stream_id == 5 && message_type(write.bytes) == 0x04 &&
                                            ends_with(write.bytes, {0x0e, 0x80, 0xc8}) == prioritized;
                                 }),
                     label + "the untyped video track's SUBSCRIBE_OK carries other's 200 only with priorities");
        // A FETCH object is Flags, Group, Object, Publisher Priority, Length,
        // Payload; this payload's Length is one byte.
        const auto fetch_priority_is = [&](const auto& write) {
            return write.bytes.size() > catalog_payload.size() + 2 &&
                   write.bytes[write.bytes.size() - catalog_payload.size() - 2] == catalog_priority.value_or(128);
        };

        // The fill fetch stream: FETCH_HEADER (0x05) for Request ID 5.
        const auto fill_it = std::find_if(transport.writes.begin(), transport.writes.end(), [](const auto& write) {
            return (write.stream_id & 0x3ULL) == 0x2ULL && write.bytes.size() > 2 && write.bytes[0] == 0x05 &&
                   write.bytes[1] == 5;
        });
        const auto groups = data_stream_groups(transport, draft);
        const auto catalog_groups = groups.find(0);
        const std::vector<std::uint64_t> expected_groups =
            test_case.fill ? std::vector<std::uint64_t>{0} : std::vector<std::uint64_t>{0, 1};
        ok &= expect(catalog_groups != groups.end() && catalog_groups->second == expected_groups,
                     label + (test_case.fill
                                  ? "a served fill sends no new catalog Group"
                                  : "the late subscriber gets the catalog in a new Group, after Largest Object"));
        if (test_case.fill) {
            ok &= expect(fill_it != transport.writes.end() && fill_it->fin && ends_with(fill_it->bytes, catalog_payload),
                         label + "the fill fetch stream carries the catalog and ends with a FIN");
            ok &= expect(fill_it != transport.writes.end() && fetch_priority_is(*fill_it),
                         label + "the catalog fill object carries the catalog's publisher priority");
            ok &= expect(fill_it != transport.writes.end() &&
                             std::none_of(transport.reset_calls.begin(), transport.reset_calls.end(),
                                          [&](const auto& reset) { return reset.first == fill_it->stream_id; }),
                         label + "the catalog fill fetch stream is not reset");
        } else {
            ok &= expect(fill_it == transport.writes.end(), label + "no fill fetch stream without FILL_PARAMETERS");
        }
        if (test_case.joining_fetch) {
            ok &= expect(std::any_of(transport.writes.begin(), transport.writes.end(),
                                     [](const auto& write) {
                                         return write.stream_id == 13 && write.fin && message_type(write.bytes) == 0x18;
                                     }),
                         label + "the Joining FETCH of the catalog gets FETCH_OK");
            ok &= expect(std::any_of(transport.writes.begin(), transport.writes.end(),
                                     [&](const auto& write) {
                                         return (write.stream_id & 0x3ULL) == 0x2ULL && write.fin &&
                                                message_type(write.bytes) == 0x05 &&
                                                ends_with(write.bytes, catalog_payload) && fetch_priority_is(write);
                                     }),
                         label + "the Joining FETCH sends the catalog, at its publisher priority, on a FETCH_HEADER stream");
        }
    }
    return ok;
}

}  // namespace

// Live stdin (CMAF from an FFmpeg-style init: vide_1, soun_2, vide_3, vide_4)
// answering a relay's SUBSCRIBEs: each SUBSCRIBE_OK carries its track's
// DEFAULT_PUBLISHER_PRIORITY only when priorities are set. Draft 23 is left to
// the PUBLISH test above: encode_subscribe_message does not build its SUBSCRIBE.
bool test_publisher_priorities_live_stdin(const EndpointConfig& endpoint, const TlsConfig& tls) {
    constexpr std::string_view kNamespace = "interop";
    bool ok = true;
    for (const DraftVersion draft : {DraftVersion::kDraft18, DraftVersion::kDraft22}) {
        for (const bool prioritized : {false, true}) {
            const std::string label = openmoq::publisher::to_string(draft) +
                                      (prioritized ? " stdin with priorities: " : " stdin without priorities: ");
            MockTransport transport;
            transport.reads[3].push_back(encode_server_setup_message({.draft = draft, .max_request_id = 100}));
            transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
            transport.reads[1].push_back(encode_subscribe_message(1, kNamespace, "catalog", 1, draft));
            transport.reads[5].push_back(encode_subscribe_message(3, kNamespace, "soun_2", 1, draft));
            transport.reads[9].push_back(encode_subscribe_message(5, kNamespace, "vide_1", 1, draft));
            for (const std::uint64_t id : {1, 5, 9}) transport.keep_open_streams.insert(id);
            MoqtSession session(transport, std::string(kNamespace), false, false, false, std::chrono::seconds(1));
            if (prioritized) {
                session.set_publisher_priorities(
                    openmoq::publisher::PublisherPriorities{.audio = 64, .video = 128, .catalog = 32});
            }
            ok &= expect(session.connect(endpoint, tls).ok, label + "session connects");
            const auto bytes = concat({make_live_abr_init_mp4(), make_live_track_fragment(1, 0, true, {'V', '1', 'V', '1'}),
                                       make_live_track_fragment(2, 0, true, {'A', '1', 'A', '1'})});
            std::istringstream input(std::string(bytes.begin(), bytes.end()));
            const auto status = session.publish_live(input, draft, true);
            ok &= expect(status.ok, label + "live publish succeeds: " + status.message);
            const auto subscribe_ok_ends_with = [&](std::uint64_t stream_id, const std::vector<std::uint8_t>& tail) {
                return std::any_of(transport.writes.begin(), transport.writes.end(), [&](const auto& write) {
                    return write.stream_id == stream_id && message_type(write.bytes) == 0x04 && ends_with(write.bytes, tail);
                });
            };
            const auto subscribe_ok_sent = [&](std::uint64_t stream_id) {
                return std::any_of(transport.writes.begin(), transport.writes.end(), [&](const auto& write) {
                    return write.stream_id == stream_id && message_type(write.bytes) == 0x04;
                });
            };
            for (const std::uint64_t id : {1, 5, 9}) {
                ok &= expect(subscribe_ok_sent(id), label + "SUBSCRIBE_OK sent on stream " + std::to_string(id));
            }
            ok &= expect(subscribe_ok_ends_with(1, {0x0e, 0x20}) == prioritized,
                         label + "catalog SUBSCRIBE_OK carries 32 only with priorities");
            ok &= expect(subscribe_ok_ends_with(5, {0x0e, 0x40}) == prioritized,
                         label + "audio SUBSCRIBE_OK carries 64 only with priorities");
            ok &= expect(subscribe_ok_ends_with(9, {0x0e, 0x80, 0x80}) == prioritized,
                         label + "video SUBSCRIBE_OK carries 128 only with priorities");
        }
    }
    // Forward mode on draft 23: the publisher PUBLISHes every media track, each
    // PUBLISH carrying its kind's value.
    for (const bool prioritized : {false, true}) {
        constexpr DraftVersion draft = DraftVersion::kDraft23;
        const std::string label = prioritized ? "draft-23 stdin PUBLISH with priorities: "
                                              : "draft-23 stdin PUBLISH without priorities: ";
        MockTransport transport;
        transport.reads[3].push_back(encode_server_setup_message({.draft = draft, .max_request_id = 100}));
        transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
        for (std::uint64_t i = 0; i < 5; ++i) {
            transport.reads[4 + 4 * i].push_back(encode_publish_ok_message(draft, 2 + 2 * i, 1));
        }
        MoqtSession session(transport, std::string(kNamespace), true, false, false, std::chrono::seconds(1));
        if (prioritized) {
            session.set_publisher_priorities(openmoq::publisher::PublisherPriorities{.audio = 64, .video = 128, .catalog = 32});
        }
        ok &= expect(session.connect(endpoint, tls).ok, label + "session connects");
        const auto bytes = concat({make_live_abr_init_mp4(), make_live_track_fragment(1, 0, true, {'V', '1', 'V', '1'}),
                                   make_live_track_fragment(2, 0, true, {'A', '1', 'A', '1'})});
        std::istringstream input(std::string(bytes.begin(), bytes.end()));
        const auto status = session.publish_live(input, draft, true);
        ok &= expect(status.ok, label + "live publish succeeds: " + status.message);
        const auto publish_ends_with = [&](std::string_view track, const std::vector<std::uint8_t>& tail) {
            const std::string name = std::string(1, static_cast<char>(track.size())) + std::string(track);
            return std::any_of(transport.writes.begin(), transport.writes.end(), [&](const auto& write) {
                const std::string text(write.bytes.begin(), write.bytes.end());
                return message_type(write.bytes) == 0x1d && text.find(name) != std::string::npos &&
                       ends_with(write.bytes, tail);
            });
        };
        // This path PUBLISHes the media tracks only; the catalog goes out on a
        // relay's SUBSCRIBE (covered above).
        ok &= expect(!publish_ends_with("catalog", {}), label + "the catalog is not PUBLISHed on this path");
        ok &= expect(publish_ends_with("soun_2", {0x0e, 0x40}) == prioritized,
                     label + "audio PUBLISH carries 64 only with priorities");
        for (const char* video : {"vide_1", "vide_3", "vide_4"}) {
            ok &= expect(publish_ends_with(video, {0x0e, 0x80, 0x80}) == prioritized,
                         label + video + " PUBLISH carries 128 only with priorities");
        }
    }
    return ok;
}

// MSF-02 section 12.2: a LOC track's decoder configuration never changes, so
// it is a Track Property, VIDEO_CONFIG (0x0D) or AUDIO_CONFIG (0x0F), in the
// track's PUBLISH, SUBSCRIBE_OK and TRACK_STATUS_OK. MSF-01 carries it inline
// in the catalog and CMAF in its init segment, so neither sends it. A
// TRACK_STATUS_OK carries what the SUBSCRIBE_OK would (draft 18 section 10.14),
// unless the request set INCLUDE_PROPERTIES to 0 (draft 22 section 9.20.21).
// Live stdin with a
// one-track video fixture and a one-track audio fixture.
bool test_loc_decoder_config_track_property(const EndpointConfig& endpoint, const TlsConfig& tls) {
    constexpr std::string_view kNamespace = "interop";
    struct Case {
        MediaPackaging packaging;
        MsfVersion msf_version;
        const char* name;
    };
    bool ok = true;
    for (const auto& [fixture_name, property_type] : {std::pair{"locmaf-publisher.mp4", 0x0dU},
                                                      std::pair{"locmaf-audio.mp4", 0x0fU}}) {
        const auto fixture = std::filesystem::path(__FILE__).parent_path() / "fixtures" / fixture_name;
        const auto tracks = openmoq::publisher::parse_mp4_file(fixture.string()).tracks;
        if (!expect(tracks.size() == 1, std::string(fixture_name) + " has one track")) return false;
        const std::string& track_name = tracks[0].track_name;
        // The track's Track Properties are this property alone, so its message ends with it.
        const std::vector<openmoq::publisher::ObjectProperty> properties{
            {property_type, openmoq::publisher::loc_codec_config(tracks[0])}};
        const std::vector<std::uint8_t> property = openmoq::publisher::serialize_object_properties(properties);
        const auto check = [&](const MockTransport& transport, const std::string& label, std::uint64_t type,
                               const std::function<bool(const MockTransport::WriteEvent&)>& is_track,
                               bool expected) {
            bool sent = false;
            bool ends = false;
            bool contains = false;
            for (const auto& write : transport.writes) {
                if (message_type(write.bytes) != type || !is_track(write)) continue;
                sent = true;
                ends = ends || ends_with(write.bytes, property);
                contains = contains || std::search(write.bytes.begin(), write.bytes.end(), property.begin(),
                                                   property.end()) != write.bytes.end();
            }
            ok &= expect(sent, label + "the message is sent");
            ok &= expect(ends == expected && contains == expected,
                         label + (expected ? "the message ends with the config Track Property"
                                           : "the message carries no config Track Property"));
        };
        for (const Case& test_case : {Case{MediaPackaging::kLoc, MsfVersion::k02, "LOC MSF-02"},
                                      Case{MediaPackaging::kLoc, MsfVersion::k01, "LOC MSF-01"},
                                      Case{MediaPackaging::kCmaf, MsfVersion::k02, "CMAF MSF-02"}}) {
            const bool expected =
                test_case.packaging == MediaPackaging::kLoc && test_case.msf_version == MsfVersion::k02;
            // Forward mode: the publisher PUBLISHes the media track.
            for (const DraftVersion draft : {DraftVersion::kDraft18, DraftVersion::kDraft23}) {
                const std::string label = std::string(fixture_name) + " " + openmoq::publisher::to_string(draft) +
                                          " " + test_case.name + " PUBLISH: ";
                MockTransport transport;
                transport.reads[3].push_back(encode_server_setup_message({.draft = draft, .max_request_id = 100}));
                transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
                transport.reads[4].push_back(encode_publish_ok_message(draft, 2, 1));
                MoqtSession session(transport, std::string(kNamespace), true, false, false, std::chrono::seconds(1));
                session.set_media_packaging(test_case.packaging);
                session.set_msf_version(test_case.msf_version);
                ok &= expect(session.connect(endpoint, tls).ok, label + "session connects");
                std::ifstream input(fixture, std::ios::binary);
                const auto status = session.publish_live(input, draft, true);
                ok &= expect(status.ok, label + "live publish succeeds: " + status.message);
                const std::string name = std::string(1, static_cast<char>(track_name.size())) + track_name;
                check(transport, label, 0x1d, [&](const auto& write) {
                    return std::string(write.bytes.begin(), write.bytes.end()).find(name) != std::string::npos;
                }, expected);
            }
            // Subscriber-initiated: the SUBSCRIBE_OK on stream 5 answers the track's SUBSCRIBE.
            for (const DraftVersion draft : {DraftVersion::kDraft18, DraftVersion::kDraft22}) {
                const std::string label = std::string(fixture_name) + " " + openmoq::publisher::to_string(draft) +
                                          " " + test_case.name + " SUBSCRIBE_OK: ";
                MockTransport transport;
                transport.reads[3].push_back(encode_server_setup_message({.draft = draft, .max_request_id = 100}));
                transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
                transport.reads[1].push_back(encode_subscribe_message(1, kNamespace, "catalog", 1, draft));
                transport.reads[5].push_back(encode_subscribe_message(3, kNamespace, track_name, 1, draft));
                auto track_status = encode_subscribe_message(5, kNamespace, track_name, 1, draft);
                track_status[0] = 0x0d;  // TRACK_STATUS has the SUBSCRIBE layout
                transport.reads[9].push_back(track_status);
                if (draft == DraftVersion::kDraft22) {
                    // The same request with one parameter, INCLUDE_PROPERTIES 0.
                    std::vector<std::uint8_t> body{7, 1, static_cast<std::uint8_t>(kNamespace.size())};
                    body.insert(body.end(), kNamespace.begin(), kNamespace.end());
                    body.push_back(static_cast<std::uint8_t>(track_name.size()));
                    body.insert(body.end(), track_name.begin(), track_name.end());
                    body.insert(body.end(), {1, 0x35, 0});
                    std::vector<std::uint8_t> message{0x0d, 0, static_cast<std::uint8_t>(body.size())};
                    message.insert(message.end(), body.begin(), body.end());
                    transport.reads[13].push_back(message);
                }
                for (const std::uint64_t id : {1, 5, 9, 13}) transport.keep_open_streams.insert(id);
                MoqtSession session(transport, std::string(kNamespace), false, false, false, std::chrono::seconds(1));
                session.set_media_packaging(test_case.packaging);
                session.set_msf_version(test_case.msf_version);
                ok &= expect(session.connect(endpoint, tls).ok, label + "session connects");
                std::ifstream input(fixture, std::ios::binary);
                const auto status = session.publish_live(input, draft, true);
                ok &= expect(status.ok, label + "live publish succeeds: " + status.message);
                check(transport, label, 0x04, [](const auto& write) { return write.stream_id == 5; }, expected);
                check(transport, label + "TRACK_STATUS_OK: ", 0x07,
                      [](const auto& write) { return write.stream_id == 9; }, expected);
                if (draft == DraftVersion::kDraft22) {
                    check(transport, label + "TRACK_STATUS_OK without properties: ", 0x07,
                          [](const auto& write) { return write.stream_id == 13; }, false);
                }
            }
        }
    }
    // publish() of a prepared plan takes the configuration from the plan's
    // track initialization.
    for (const MsfVersion msf_version : {MsfVersion::k02, MsfVersion::k01}) {
        for (const bool forward : {true, false}) {
            const std::string label = std::string("plan ") + (msf_version == MsfVersion::k02 ? "MSF-02 " : "MSF-01 ") +
                                      (forward ? "PUBLISH: " : "SUBSCRIBE_OK: ");
            MockTransport transport;
            transport.reads[3].push_back(encode_draft18_setup_response());
            transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
            if (forward) {
                transport.reads[4].push_back(encode_publish_ok_message(DraftVersion::kDraft18, 2, 1));
            } else {
                transport.reads[1].push_back(
                    encode_subscribe_message(1, kNamespace, "loc", 1, DraftVersion::kDraft18));
                auto track_status = encode_subscribe_message(3, kNamespace, "loc", 1, DraftVersion::kDraft18);
                track_status[0] = 0x0d;
                transport.reads[5].push_back(track_status);
                for (const std::uint64_t id : {1, 5}) transport.keep_open_streams.insert(id);
            }
            PublishPlan plan = make_scheduling_plan({
                {.track_name = "loc", .group_id = 0, .subgroup_id = 0, .object_id = 0, .marker = 'L'},
            });
            plan.draft = openmoq::publisher::draft_profile(DraftVersion::kDraft18);
            plan.tracks[0].packaging = "loc";
            plan.tracks[0].handler_type = "soun";
            plan.track_initializations = {{.track_name = "loc", .codec_payload = {0x11, 0x90}}};
            MoqtSession session(transport, std::string(kNamespace), forward, false, false, std::chrono::seconds(1));
            session.set_msf_version(msf_version);
            ok &= expect(session.connect(endpoint, tls).ok, label + "session connects");
            const auto status = session.publish(plan);
            ok &= expect(status.ok, label + "publish succeeds: " + status.message);
            const std::uint64_t type = forward ? 0x1d : 0x04;
            const std::vector<std::uint8_t> audio_config{0x0f, 0x02, 0x11, 0x90};
            ok &= expect(std::any_of(transport.writes.begin(), transport.writes.end(), [&](const auto& write) {
                             return message_type(write.bytes) == type && ends_with(write.bytes, audio_config);
                         }) == (msf_version == MsfVersion::k02),
                         label + "AUDIO_CONFIG is a Track Property only under MSF-02");
            if (!forward) {
                bool answered = false;
                bool carries = false;
                for (const auto& write : transport.writes) {
                    if (write.stream_id != 5 || message_type(write.bytes) != 0x07) continue;
                    answered = true;
                    carries = carries || ends_with(write.bytes, audio_config);
                }
                ok &= expect(answered && carries == (msf_version == MsfVersion::k02),
                             label + "TRACK_STATUS_OK carries AUDIO_CONFIG only under MSF-02");
            }
        }
    }
    return ok;
}

// Publishes catalog, audio and video through publish_live_objects with a
// source-owned catalog, so every byte written is deterministic.
struct PriorityScenarioCapture {
    TransportStatus status;
    std::vector<MockTransport::WriteEvent> writes;
    std::vector<MockTransport::ObjectWriteEvent> object_writes;
};

PriorityScenarioCapture run_priority_scenario(DraftVersion draft,
                                              std::optional<openmoq::publisher::PublisherPriorities> priorities,
                                              const EndpointConfig& endpoint,
                                              const TlsConfig& tls) {
    MockTransport transport;
    transport.reads[3].push_back(draft == DraftVersion::kDraft18
                                     ? encode_draft18_setup_response()
                                     : encode_server_setup_message({.draft = draft, .max_request_id = 16}));
    transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
    transport.reads[4].push_back(encode_publish_ok_message(draft, 2, 1));
    transport.reads[8].push_back(encode_publish_ok_message(draft, 4, 1));
    transport.reads[12].push_back(encode_publish_ok_message(draft, 6, 1));
    std::vector<LiveObject> objects = {
        LiveObject{.track_name = "catalog", .group_id = 0, .subgroup_id = 0, .object_id = 0, .payload = {'{', '}'}},
        LiveObject{.track_name = "audio", .group_id = 1, .subgroup_id = 0, .object_id = 0, .payload = {'A'}},
        LiveObject{.track_name = "video", .group_id = 1, .subgroup_id = 0, .object_id = 0, .payload = {'V'}},
    };
    std::size_t next = 0;
    LiveObjectSource source{
        .tracks = {LiveTrack{.track_name = "catalog"},
                   LiveTrack{.track_name = "audio", .media_type = openmoq::publisher::LiveMediaType::kAudio},
                   LiveTrack{.track_name = "video", .media_type = openmoq::publisher::LiveMediaType::kVideo}},
        .next_object = [&]() -> std::optional<LiveObject> {
            if (next >= objects.size()) return std::nullopt;
            return objects[next++];
        },
        .catalog_mode = LiveCatalogMode::kSourceObject,
    };
    MoqtSession session(transport, "interop", true, true, false, std::chrono::seconds(1));
    if (priorities) session.set_publisher_priorities(priorities);
    PriorityScenarioCapture capture;
    capture.status = session.connect(endpoint, tls);
    if (capture.status.ok) capture.status = session.publish_live_objects(source, draft);
    capture.writes = transport.writes;
    capture.object_writes = transport.object_write_attempts;
    return capture;
}

std::uint64_t priority_scenario_digest(const PriorityScenarioCapture& capture) {
    std::uint64_t hash = 0xcbf29ce484222325ULL;
    const auto mix = [&hash](std::uint64_t value) {
        for (int i = 0; i < 8; ++i) {
            hash = (hash ^ ((value >> (8 * i)) & 0xff)) * 0x100000001b3ULL;
        }
    };
    for (const auto& write : capture.writes) {
        mix(write.stream_id);
        mix(write.fin);
        mix(write.bytes.size());
        for (const auto byte : write.bytes) mix(byte);
    }
    for (const auto& write : capture.object_writes) {
        mix(write.stream_id);
        mix(write.fin);
        mix(write.options.transport_priority);
        mix(write.bytes.size());
        for (const auto byte : write.bytes) mix(byte);
    }
    return hash;
}

bool test_publisher_priorities_live_objects(const EndpointConfig& endpoint, const TlsConfig& tls) {
    bool ok = true;
    const auto publish_of = [](const PriorityScenarioCapture& capture, std::string_view track) {
        for (const auto& write : capture.writes) {
            if ((write.stream_id & 0x3ULL) != 0 || write.stream_id == 0 || message_type(write.bytes) != 0x1d) continue;
            const std::string bytes(write.bytes.begin(), write.bytes.end());
            if (bytes.find(std::string(1, static_cast<char>(track.size())) + std::string(track)) != std::string::npos) {
                return std::optional<std::vector<std::uint8_t>>(write.bytes);
            }
        }
        return std::optional<std::vector<std::uint8_t>>();
    };
    const auto ends_with = [](const std::optional<std::vector<std::uint8_t>>& bytes,
                              const std::vector<std::uint8_t>& suffix) {
        return bytes && bytes->size() >= suffix.size() &&
               std::equal(suffix.begin(), suffix.end(), bytes->end() - static_cast<std::ptrdiff_t>(suffix.size()));
    };
    const auto priority_of = [](const PriorityScenarioCapture& capture, std::uint8_t payload) {
        for (const auto& write : capture.object_writes) {
            if (!write.bytes.empty() && write.bytes.back() == payload) {
                return std::optional<std::uint8_t>(write.options.transport_priority);
            }
        }
        return std::optional<std::uint8_t>();
    };
    for (const DraftVersion draft : {DraftVersion::kDraft18, DraftVersion::kDraft22, DraftVersion::kDraft23}) {
        const std::string label = openmoq::publisher::to_string(draft);
        const auto off = run_priority_scenario(draft, std::nullopt, endpoint, tls);
        ok &= expect(off.status.ok, label + " priority scenario publishes with priorities off: " + off.status.message);
        for (const char* track : {"catalog", "audio", "video"}) {
            const auto publish = publish_of(off, track);
            ok &= expect(publish.has_value(), label + " sends a PUBLISH for " + track);
            ok &= expect(!ends_with(publish, {0x0e, 0x20}) && !ends_with(publish, {0x0e, 0x40}) &&
                             !ends_with(publish, {0x0e, 0x80, 0x80}),
                         label + " PUBLISH carries no DEFAULT_PUBLISHER_PRIORITY when priorities are off");
        }
        ok &= expect(priority_of(off, '}') && priority_of(off, '}') == priority_of(off, 'A') &&
                         priority_of(off, 'A') == priority_of(off, 'V'),
                     label + " schedules catalog, audio and video alike when priorities are off");

        const auto on = run_priority_scenario(
            draft, openmoq::publisher::PublisherPriorities{.audio = 64, .video = 128, .catalog = 32}, endpoint, tls);
        ok &= expect(on.status.ok, label + " priority scenario publishes with priorities on: " + on.status.message);
        ok &= expect(ends_with(publish_of(on, "catalog"), {0x0e, 0x20}),
                     label + " catalog PUBLISH carries DEFAULT_PUBLISHER_PRIORITY 32");
        ok &= expect(ends_with(publish_of(on, "audio"), {0x0e, 0x40}),
                     label + " audio PUBLISH carries DEFAULT_PUBLISHER_PRIORITY 64");
        ok &= expect(ends_with(publish_of(on, "video"), {0x0e, 0x80, 0x80}),
                     label + " video PUBLISH carries DEFAULT_PUBLISHER_PRIORITY 128");
        const auto catalog = priority_of(on, '}');
        const auto audio = priority_of(on, 'A');
        const auto video = priority_of(on, 'V');
        // The uplink maps (subscriber, publisher) onto one byte of QUIC stream
        // priority, about 259 tuple values per class, so the publisher byte moves
        // a stream by at most one class: 32, 64 and 128 share a class at
        // subscriber priority 128. The extremes 0 and 255 show the value arrives.
        ok &= expect(catalog && audio && video && *catalog == *audio && *audio == *video,
                     label + " publisher priorities 32, 64 and 128 share an uplink class");
        const auto extremes = run_priority_scenario(
            draft, openmoq::publisher::PublisherPriorities{.audio = 0, .video = 255, .catalog = 0}, endpoint, tls);
        ok &= expect(priority_of(extremes, 'A') && priority_of(extremes, 'V') &&
                         *priority_of(extremes, 'A') < *priority_of(extremes, 'V') &&
                         priority_of(extremes, '}') == priority_of(extremes, 'A'),
                     label + " uplink schedules audio and catalog at 0 before video at 255");
        ok &= expect(priority_of(on, 'V') == priority_of(off, 'V'),
                     label + " schedules video at 128 exactly as with priorities off");
        // Object bytes do not change: subgroup headers keep the default-priority form.
        bool same_objects = on.object_writes.size() == off.object_writes.size();
        for (std::size_t i = 0; same_objects && i < on.object_writes.size(); ++i) {
            same_objects = on.object_writes[i].bytes == off.object_writes[i].bytes;
        }
        ok &= expect(same_objects, label + " object and subgroup header bytes are unchanged by priorities");
    }
    return ok;
}

int main() {
    bool ok = true;
    constexpr std::string_view kTestTrackNamespace = "interop";
    constexpr std::uint64_t kExpectedClientMaxRequestId = 100;
    const EndpointConfig endpoint{
        .host = "example.com",
        .port = 4433,
        .alpn = "moq-00",
    };
    const TlsConfig tls{
        .certificate_path = {},
        .private_key_path = {},
        .ca_path = {},
        .insecure_skip_verify = true,
    };
    for (const auto draft : {DraftVersion::kDraft14, DraftVersion::kDraft16, DraftVersion::kDraft17, DraftVersion::kDraft18, DraftVersion::kDraft21, DraftVersion::kDraft22}) {
        const bool modern = draft == DraftVersion::kDraft17 || draft18_family(draft);
        for (const bool provider_denial : {false, true}) {
            if (provider_denial && !modern) continue;
            MockTransport denied;
            denied.reads[modern ? 3 : 0].push_back(encode_server_setup_message({.draft = draft, .max_request_id = 8}));
            denied.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
            if (!provider_denial) {
                denied.reads[modern ? 4 : 0].push_back(draft == DraftVersion::kDraft14
                    ? std::vector<std::uint8_t>{0x1f, 4, 2, 2, 1, 'x'}
                    : openmoq::publisher::transport::encode_request_error_message(draft, 2, 2, 0, "denied"));
            }
            openmoq::publisher::cat4moq::AuthorizationConfig auth;
            if (provider_denial) {
                auth.credential_provider = [](const auto& resource) {
                    if (resource.track_name) throw std::runtime_error("secret credential");
                    return openmoq::publisher::cat4moq::Credential{{0xa1}};
                };
            }
            MoqtSession denied_session(denied, "interop", true, false, false, std::chrono::seconds(1), auth);
            ok &= expect(denied_session.connect(endpoint, tls).ok, "denied live forward transport connects");
            const auto input_bytes = concat({make_live_init_mp4(), make_live_media_fragment(0, 0xAB)});
            std::istringstream input(std::string(input_bytes.begin(), input_bytes.end()));
            const auto denied_status = denied_session.publish_live(input, draft, true);
            ok &= expect(!denied_status.ok && denied_status.message.find("secret") == std::string::npos,
                         provider_denial ? "live provider denial must fail closed" : "live relay publication denial must fail closed");
            ok &= expect(denied_session.publish_stats().objects_published == 0,
                         "live denial available before media must prevent payload writes");
        }
    }

    // The AUTHORITY in SETUP leaves out the default port, as a URI without a
    // port does, and keeps any other port. Relays can route on the exact value.
    for (const auto draft : {DraftVersion::kDraft14, DraftVersion::kDraft16, DraftVersion::kDraft17, DraftVersion::kDraft18, DraftVersion::kDraft21, DraftVersion::kDraft22, DraftVersion::kDraft23}) {
        const bool modern = draft == DraftVersion::kDraft17 || draft18_family(draft);
        for (const std::uint16_t port : {std::uint16_t{443}, std::uint16_t{4433}}) {
            EndpointConfig port_endpoint = endpoint;
            port_endpoint.port = port;
            MockTransport transport;
            transport.reads[modern ? 3 : 0].push_back(encode_server_setup_message({.draft = draft, .max_request_id = 8}));
            MoqtSession session(transport, "interop", true, false, false, std::chrono::seconds(1));
            ok &= expect(session.connect(port_endpoint, tls).ok, "authority port transport connects");
            const auto input_bytes = concat({make_live_init_mp4(), make_live_media_fragment(0, 0xAB)});
            std::istringstream input(std::string(input_bytes.begin(), input_bytes.end()));
            (void)session.publish_live(input, draft, true);
            std::string written;
            if (!transport.writes.empty()) {
                written.assign(transport.writes[0].bytes.begin(), transport.writes[0].bytes.end());
            }
            const std::string label = std::string(openmoq::publisher::to_string(draft)) + " port " + std::to_string(port);
            const bool sent = port == 443 ? written.find("example.com") != std::string::npos &&
                                                written.find("example.com:") == std::string::npos
                                          : written.find("example.com:4433") != std::string::npos;
            ok &= expect(sent, label + " SETUP authority names only a port other than 443");
        }
    }

    const std::vector<std::uint8_t> source_bytes = {'I', 'N', 'I', 'T', 'M', 'S', 'G'};
    auto status = TransportStatus::success();
    {
        const auto frame = [](std::uint8_t type, std::vector<std::uint8_t> body) {
            std::vector<std::uint8_t> bytes{type};
            append_be16(bytes, static_cast<std::uint16_t>(body.size()));
            bytes.insert(bytes.end(), body.begin(), body.end());
            return bytes;
        };
        const auto namespace_body = [](std::uint8_t id, std::uint8_t params = 0) {
            return std::vector<std::uint8_t>{id, 1, 7, 'i','n','t','e','r','o','p', params};
        };
        for (const std::string scenario : {"track-status", "track-status-parity", "padding-fragmented",
                 "namespace-notification", "namespace-duplicate-goaway", "tracks-overlap",
                 "tracks-invalid-forward", "tracks-invalid-priority", "tracks-prefix-update", "tracks-prefix-pause", "namespace-prefix-update", "namespace-responder-update", "subscribe-fin",
                 "unknown-control", "unknown-request", "unknown-alias", "malformed-subscribe", "malformed-subscribe-namespace", "unknown-stream-high-bits", "control-goaway", "control-duplicate-goaway", "control-fin"}) {
            MockTransport transport;
            transport.reads[3].push_back(encode_server_setup_message({.draft = DraftVersion::kDraft22, .max_request_id = 100}));
            transport.keep_open_streams.insert(3);
            transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft22, 0));
            if (scenario == "unknown-stream-high-bits") {
                transport.reads[7].push_back({0x81, 0x10});
            } else if (scenario.starts_with("control-")) {
                auto goaway = scenario == "control-fin" ? std::vector<std::uint8_t>{} : frame(0x10, {0, 0});
                if (scenario == "control-fin") transport.keep_open_streams.erase(3);
                if (scenario == "control-duplicate-goaway") append_bytes(goaway, frame(0x10, {0, 0}));
                transport.reads[3].push_back(goaway);
            } else if (scenario.starts_with("track-status")) {
                auto body = namespace_body(scenario == "track-status" ? 1 : 2);
                body.pop_back();
                append_bytes(body, {6, 'v','i','d','e','_','1', 0});
                transport.reads[1].push_back(frame(0x0d, body));
            } else if (scenario == "padding-fragmented") {
                transport.reads[7] = {{0xf0, 0x13}, {0x2b, 0x3e, 0x28, 0}, {0, 0}};
                transport.reads[1].push_back(encode_subscribe_message(1, "interop", "vide_1", 1, DraftVersion::kDraft22));
            } else if (scenario.starts_with("namespace-")) {
                auto request = frame(0x50, namespace_body(1));
                if (scenario == "namespace-duplicate-goaway") {
                    append_bytes(request, frame(0x10, {0, 0}));
                    append_bytes(request, frame(0x10, {0, 0}));
                }
                if (scenario == "namespace-prefix-update")
                    append_bytes(request, frame(0x02, {3, 1, 0x34, 0}));
                transport.reads[1].push_back(request);
                transport.keep_open_streams.insert(1);
                if (scenario == "namespace-responder-update") {
                    transport.reads[0].push_back(frame(0x02, {3, 0}));
                }
            } else if (scenario.starts_with("tracks-")) {
                auto body = namespace_body(1, 1);
                append_bytes(body, {0x10, 0});
                auto request = frame(0x51, body);
                if (scenario == "tracks-invalid-forward")
                    append_bytes(request, frame(0x02, {3, 1, 0x10, 255}));
                if (scenario == "tracks-invalid-priority")
                    append_bytes(request, frame(0x02, {3, 1, 0x20, 100}));
                if (scenario == "tracks-prefix-update" || scenario == "tracks-prefix-pause")
                    append_bytes(request, frame(0x02, {3, 2, 0x10, 1, 0x24, 1, 5, 'o','t','h','e','r'}));
                if (scenario == "tracks-prefix-pause")
                    append_bytes(request, frame(0x02, {5, 2, 0x10, 0, 0x24, 1, 7, 'i','n','t','e','r','o','p'}));
                transport.reads[1].push_back(request);
                transport.keep_open_streams.insert(1);
                if (scenario == "tracks-overlap") {
                    body[0] = 3;
                    transport.reads[5].push_back(frame(0x51, body));
                    transport.keep_open_streams.insert(5);
                }
            } else if (scenario == "malformed-subscribe" || scenario == "malformed-subscribe-namespace") {
                // Only a Request ID: the rest of the message is missing.
                transport.reads[1].push_back(frame(scenario == "malformed-subscribe" ? 0x03 : 0x50, {1}));
                transport.keep_open_streams.insert(1);
            } else if (scenario == "unknown-alias") {
                auto body = namespace_body(1);
                body.pop_back();
                append_bytes(body, {6, 'v','i','d','e','_','1', 1, 3, 2, 2, 0});
                transport.reads[1].push_back(frame(0x03, body));
            } else {
                auto request = encode_subscribe_message(1, "interop", "vide_1", 1, DraftVersion::kDraft22);
                if (scenario == "subscribe-fin") {
                    append_bytes(request, frame(0x02, {3, 1, 0x20, 100}));
                    transport.reads[1] = {request, {}};
                } else {
                    if (scenario == "unknown-control") transport.reads[3].push_back(frame(0x7e, {}));
                    if (scenario == "unknown-request") append_bytes(request, frame(0x7e, {}));
                    transport.reads[1].push_back(request);
                    transport.keep_open_streams.insert(1);
                }
            }
            MoqtSession session(transport, "interop", false, false, false, std::chrono::seconds(1));
            ok &= expect(session.connect(endpoint, tls).ok, "D22 " + scenario + " connects");
            const auto result = session.publish(materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft22), source_bytes));
            const bool violates = scenario == "namespace-duplicate-goaway" || scenario == "tracks-invalid-forward" || scenario == "tracks-invalid-priority" ||
                scenario == "namespace-responder-update" || scenario == "unknown-control" || scenario == "unknown-request" ||
                scenario == "unknown-stream-high-bits" || scenario == "control-duplicate-goaway" || scenario == "control-fin" ||
                scenario == "malformed-subscribe" || scenario == "malformed-subscribe-namespace";
            if (violates) {
                ok &= expect(!result.ok && transport.last_close_code == 3, "D22 " + scenario + " closes PROTOCOL_VIOLATION");
            } else if (scenario == "control-goaway") {
                ok &= expect(!result.ok && result.migration_uri == std::optional<std::string>("") && transport.state() == ConnectionState::kConnected,
                             "D22 control GOAWAY requests migration without PROTOCOL_VIOLATION");
            } else if (scenario == "unknown-alias") {
                ok &= expect(!result.ok && transport.last_close_code == 0x17, "D22 unknown alias closes UNKNOWN_AUTH_TOKEN_ALIAS");
            } else if (scenario == "track-status-parity") {
                ok &= expect(!result.ok && transport.last_close_code == 4, "D22 TRACK_STATUS validates Request ID parity");
            } else {
                ok &= expect(result.ok && transport.state() == ConnectionState::kConnected, "D22 " + scenario + " keeps session: " + result.message);
            }
            if (scenario.starts_with("malformed-subscribe")) {
                // The draft has no REQUEST_ERROR code for a request that does not
                // decode, and 0x1 is UNAUTHORIZED: the session closes instead.
                ok &= expect(std::none_of(transport.writes.begin(), transport.writes.end(), [](const auto& write) {
                    openmoq::publisher::transport::RequestError error;
                    return write.stream_id == 1 &&
                           openmoq::publisher::transport::decode_request_error(write.bytes, DraftVersion::kDraft22, error);
                }), "D22 " + scenario + " writes no REQUEST_ERROR");
            }
            if (scenario == "track-status") {
                // TRACK_STATUS for a published track is answered with TRACK_STATUS_OK
                // (a REQUEST_OK), then the stream ends with a FIN (section 9.13).
                ok &= expect(std::any_of(transport.writes.begin(), transport.writes.end(), [](const auto& write) {
                    return write.stream_id == 1 && write.fin && message_type(write.bytes) == 0x07;
                }), "D22 track-status gets TRACK_STATUS_OK and a FIN");
            }
            if (scenario == "tracks-overlap") {
                const auto stream = 5;
                const auto error_code = 0x30;
                bool found = false;
                for (const auto& write : transport.writes) {
                    openmoq::publisher::transport::RequestError error;
                    if (write.stream_id == stream && openmoq::publisher::transport::decode_request_error(write.bytes, DraftVersion::kDraft22, error) && error.error_code == static_cast<std::uint64_t>(error_code)) found = true;
                }
                ok &= expect(found, "D22 " + scenario + " gets correct REQUEST_ERROR");
            }
            if (scenario == "namespace-notification") {
                ok &= expect(std::any_of(transport.writes.begin(), transport.writes.end(), [](const auto& write) {
                    return write.stream_id == 1 && write.bytes == std::vector<std::uint8_t>{8, 0, 1, 0};
                }), "D22 NAMESPACE sends empty relative suffix");
            }
            if (scenario == "namespace-prefix-update") {
                ok &= expect(std::any_of(transport.writes.begin(), transport.writes.end(), [](const auto& write) {
                    return write.stream_id == 1 && write.bytes == std::vector<std::uint8_t>{8, 0, 9, 1, 7, 'i','n','t','e','r','o','p'};
                }), "D22 updated NAMESPACE uses the new relative prefix");
            }
            if (scenario == "tracks-prefix-update" || scenario == "tracks-prefix-pause") {
                ok &= expect(std::none_of(transport.writes.begin(), transport.writes.end(), [](const auto& write) {
                    return write.bytes.size() > 2 && write.bytes[0] == 0x1d;
                }), "D22 updated track prefix prevents publication outside that prefix");
            }
        }
    }
    {
        // Draft-23 discovery and request-stream rules (draft-23 sections 3.6,
        // 4.2, 9.2, 9.5.2).
        constexpr DraftVersion d23 = DraftVersion::kDraft23;
        const auto frame = [](std::uint8_t type, std::vector<std::uint8_t> body) {
            std::vector<std::uint8_t> bytes{type};
            append_control_length(bytes, DraftVersion::kDraft23, body.size());
            append_bytes(bytes, body);
            return bytes;
        };
        // {request id, namespace "interop", parameters}.
        const auto namespace_body = [](std::uint8_t id, std::vector<std::uint8_t> parameters = {0}) {
            std::vector<std::uint8_t> body{id, 1, 7, 'i', 'n', 't', 'e', 'r', 'o', 'p'};
            append_bytes(body, parameters);
            return body;
        };
        // The SETUP response is read before the publish loops, so an oversized
        // declared Length there must close with FIELD_LENGTH_EXCEEDED instead of
        // buffering until the body arrives.
        {
            MockTransport transport;
            auto oversized_setup = encode_server_setup_message({.draft = d23});
            oversized_setup.resize(2);  // the two-byte SETUP message type (0x2f00)
            append_bytes(oversized_setup, {0xc1, 0x11, 0x70, 1});  // vi64 Length 70000, one body byte
            transport.reads[3].push_back(oversized_setup);
            transport.keep_open_streams.insert(3);
            MoqtSession session(transport, "interop", false, false, false, std::chrono::seconds(1));
            ok &= expect(session.connect(endpoint, tls).ok, "D23 oversized SETUP response connects");
            const auto result = session.publish(materialize_publish_plan(make_span_backed_plan(d23), source_bytes));
            ok &= expect(!result.ok && transport.last_close_code == 0x401,
                         "D23 closes with FIELD_LENGTH_EXCEEDED for an oversized SETUP response, saw " +
                             std::to_string(transport.last_close_code) + ": " + result.message);
        }
        const auto is_publish = [](const auto& write) { return message_type(write.bytes) == 0x1d; };
        for (const std::string scenario : {"namespace-overlap", "namespace-goaway", "namespace-prefix-update",
                 "tracks-overlap", "tracks-publish-id", "tracks-prefix-update", "subscribe-goaway", "fetch",
                 "control-fin", "control-duplicate-goaway", "unknown-stream", "unknown-control", "oversized-request"}) {
            MockTransport transport;
            transport.reads[3].push_back(encode_server_setup_message({.draft = d23}));
            transport.keep_open_streams.insert(3);
            transport.reads[0].push_back(encode_publish_namespace_ok_message(d23, 0));
            if (scenario.starts_with("namespace-")) {
                auto request = frame(0x50, namespace_body(1));
                if (scenario == "namespace-goaway") append_bytes(request, frame(0x10, {0, 0}));
                if (scenario == "namespace-prefix-update") append_bytes(request, frame(0x02, {3, 1, 0x34, 0}));
                transport.reads[1].push_back(request);
                transport.keep_open_streams.insert(1);
                if (scenario == "namespace-overlap") {
                    transport.reads[5].push_back(frame(0x50, namespace_body(3)));
                    transport.keep_open_streams.insert(5);
                }
            } else if (scenario.starts_with("tracks-")) {
                // PAUSED (0x11) keeps the overlap scenario from publishing.
                const bool paused = scenario == "tracks-overlap";
                auto request = frame(0x51, namespace_body(1, paused ? std::vector<std::uint8_t>{1, 0x11, 1}
                                                                    : std::vector<std::uint8_t>{0}));
                if (scenario == "tracks-prefix-update")
                    append_bytes(request, frame(0x02, {3, 1, 0x34, 1, 7, 'i', 'n', 't', 'e', 'r', 'o', 'p'}));
                transport.reads[1].push_back(request);
                transport.keep_open_streams.insert(1);
                if (scenario == "tracks-overlap") {
                    transport.reads[5].push_back(frame(0x51, namespace_body(3, {1, 0x11, 1})));
                    transport.keep_open_streams.insert(5);
                } else {
                    transport.reads[4].push_back(encode_publish_namespace_ok_message(d23, 2));
                    transport.reads[8].push_back(encode_publish_namespace_ok_message(d23, 4));
                }
            } else if (scenario == "subscribe-goaway") {
                auto request = encode_subscribe_message(1, "interop", "vide_1", 1, d23);
                append_bytes(request, frame(0x10, {0, 0}));
                transport.reads[1].push_back(request);
                transport.keep_open_streams.insert(1);
            } else if (scenario == "fetch") {
                transport.reads[1].push_back(frame(0x16, {1, 1}));
            } else if (scenario == "control-fin") {
                transport.keep_open_streams.erase(3);
                transport.reads[3].push_back({});
            } else if (scenario == "control-duplicate-goaway") {
                auto goaways = frame(0x10, {0, 0});
                append_bytes(goaways, frame(0x10, {0, 0}));
                transport.reads[3].push_back(goaways);
            } else if (scenario == "unknown-stream") {
                transport.reads[7].push_back({0x81, 0x10});
            } else if (scenario == "unknown-control") {
                transport.reads[3].push_back(frame(0x7e, {}));
            } else if (scenario == "oversized-request") {
                // SUBSCRIBE whose vi64 Length (70000) exceeds MAX_CONTROL_MESSAGE_SIZE.
                transport.reads[1].push_back({0x03, 0xc1, 0x11, 0x70, 1});
                transport.keep_open_streams.insert(1);
            }
            MoqtSession session(transport, "interop", false, false, false, std::chrono::seconds(1));
            ok &= expect(session.connect(endpoint, tls).ok, "D23 " + scenario + " connects");
            const auto result = session.publish(materialize_publish_plan(make_span_backed_plan(d23), source_bytes));
            const auto request_error_on = [&](std::uint64_t stream) -> std::optional<std::uint64_t> {
                for (const auto& write : transport.writes) {
                    openmoq::publisher::transport::RequestError error;
                    if (write.stream_id == stream &&
                        openmoq::publisher::transport::decode_request_error(write.bytes, d23, error))
                        return error.error_code;
                }
                return std::nullopt;
            };
            const auto wrote = [&](std::uint64_t stream, const std::vector<std::uint8_t>& bytes) {
                return std::any_of(transport.writes.begin(), transport.writes.end(), [&](const auto& write) {
                    return write.stream_id == stream && write.bytes == bytes;
                });
            };
            if (scenario == "namespace-goaway" || scenario == "subscribe-goaway") {
                ok &= expect(!result.ok && transport.last_close_code == 3,
                             "D23 " + scenario + " closes PROTOCOL_VIOLATION: GOAWAY from a request's sender");
                continue;
            }
            // Draft-23 §12.2 session termination codes.
            const std::map<std::string, std::uint64_t> close_codes{
                {"control-fin", 0x306}, {"control-duplicate-goaway", 0x303}, {"unknown-stream", 0x200},
                {"unknown-control", 0x303}, {"oversized-request", 0x401}};
            if (const auto code = close_codes.find(scenario); code != close_codes.end()) {
                ok &= expect(!result.ok && transport.last_close_code == code->second,
                             "D23 " + scenario + " closes with code " + std::to_string(code->second) + ", saw " +
                                 std::to_string(transport.last_close_code) + ": " + result.message);
                continue;
            }
            ok &= expect(result.ok && transport.state() == ConnectionState::kConnected,
                         "D23 " + scenario + " keeps session: " + result.message);
            if (scenario == "namespace-overlap") {
                ok &= expect(!request_error_on(5) && wrote(5, frame(0x08, {0, 0})),
                             "D23 accepts an overlapping SUBSCRIBE_NAMESPACE and announces the namespace");
            }
            if (scenario == "namespace-prefix-update") {
                ok &= expect(wrote(1, frame(0x08, {1, 7, 'i', 'n', 't', 'e', 'r', 'o', 'p', 0})),
                             "D23 updated NAMESPACE uses the new relative prefix and an empty Parameters block");
            }
            if (scenario == "tracks-overlap") {
                ok &= expect(request_error_on(5) == std::optional<std::uint64_t>{0x3},
                             "D23 declines an overlapping SUBSCRIBE_TRACKS as NOT_SUPPORTED");
            }
            if (scenario == "tracks-publish-id" || scenario == "tracks-prefix-update") {
                const auto publishes = std::count_if(transport.writes.begin(), transport.writes.end(), is_publish);
                ok &= expect(publishes == 2, "D23 " + scenario + " PUBLISHes each track once, saw " +
                                                 std::to_string(publishes));
                ok &= expect(std::all_of(transport.writes.begin(), transport.writes.end(), [&](const auto& write) {
                    const std::vector<std::uint8_t> tail{1, 0x36, 1};  // one parameter: SUBSCRIBE_TRACKS_ID 1
                    return !is_publish(write) ||
                           (write.bytes.size() > tail.size() &&
                            std::equal(tail.begin(), tail.end(), write.bytes.end() - tail.size()));
                }), "D23 " + scenario + " PUBLISH carries SUBSCRIBE_TRACKS_ID");
            }
            if (scenario == "fetch") {
                ok &= expect(request_error_on(1) == std::optional<std::uint64_t>{0x3},
                             "D23 FETCH is refused NOT_SUPPORTED");
            }
        }
    }
    {
        // Draft-23 interop fixes (issues 110-116).
        constexpr DraftVersion d23 = DraftVersion::kDraft23;
        const auto hex = [](std::uint64_t value) {
            char text[24];
            std::snprintf(text, sizeof text, "0x%llx", static_cast<unsigned long long>(value));
            return std::string(text);
        };
        const auto frame = [](std::uint8_t type, std::vector<std::uint8_t> body) {
            std::vector<std::uint8_t> bytes{type};
            append_control_length(bytes, DraftVersion::kDraft23, body.size());
            append_bytes(bytes, body);
            return bytes;
        };
        // SUBSCRIBE {request id, namespace "interop", track "vide_1", no parameters}.
        const auto subscribe_vide = [&](std::uint8_t request_id) {
            return frame(0x03, {request_id, 1, 7, 'i', 'n', 't', 'e', 'r', 'o', 'p', 6, 'v', 'i', 'd', 'e', '_', '1', 0});
        };
        {
            // Section 3.1 / 6.4.2.2: the publisher ends a subscription with
            // PUBLISH_DONE "and closing the stream", so the request stream gets a FIN.
            MockTransport transport;
            transport.reads[3].push_back(encode_server_setup_message({.draft = d23}));
            transport.keep_open_streams.insert(3);
            transport.reads[0].push_back(encode_publish_namespace_ok_message(d23, 0));
            transport.reads[1].push_back(subscribe_vide(1));
            MoqtSession session(transport, "interop", false, false, false, std::chrono::seconds(1));
            ok &= expect(session.connect(endpoint, tls).ok, "D23 PUBLISH_DONE FIN connects");
            const auto result = session.publish(materialize_publish_plan(make_span_backed_plan(d23), source_bytes));
            ok &= expect(result.ok, "D23 PUBLISH_DONE FIN publish succeeds: " + result.message);
            const bool fin_on_publish_done = std::any_of(
                transport.writes.begin(), transport.writes.end(), [](const auto& write) {
                    return write.stream_id == 1 && message_type(write.bytes) == 0x0b && write.fin;
                });
            ok &= expect(fin_on_publish_done, "D23 PUBLISH_DONE is written with a FIN on the SUBSCRIBE stream");
        }
        // Section 4.1 / 9.5 / 9.10: the peer's single answer to PUBLISH_NAMESPACE is
        // all it may send on that stream. A second answer, a REQUEST_UPDATE from the
        // wrong side or a PUBLISH_STATE_NOTIFY, buffered behind the first, closes the
        // session with UNEXPECTED_MESSAGE (also when it is read in the same chunk).
        for (const auto& [label, extra] : std::vector<std::pair<std::string, std::vector<std::uint8_t>>>{
                 {"second REQUEST_OK", frame(0x07, {0, 0})},
                 {"misdirected REQUEST_UPDATE", frame(0x02, {0, 0})},
                 {"PUBLISH_STATE_NOTIFY", frame(0x22, {0})}}) {
            MockTransport transport;
            transport.reads[3].push_back(encode_server_setup_message({.draft = d23}));
            transport.keep_open_streams.insert(3);
            auto answer = encode_publish_namespace_ok_message(d23, 0);
            append_bytes(answer, extra);
            transport.reads[0].push_back(answer);
            MoqtSession session(transport, "interop", false, false, false, std::chrono::seconds(1));
            ok &= expect(session.connect(endpoint, tls).ok, "D23 " + label + " after PUBLISH_NAMESPACE_OK connects");
            const auto result = session.publish(materialize_publish_plan(make_span_backed_plan(d23), source_bytes));
            ok &= expect(!result.ok && transport.last_close_code == 0x303,
                         "D23 closes with UNEXPECTED_MESSAGE for a " + label + " on PUBLISH_NAMESPACE, saw " +
                             hex(transport.last_close_code) + ": " + result.message);
        }
        // Section 12.2: each malformed input closes the session with the code the draft
        // names for it, not PROTOCOL_VIOLATION. "setup" replaces the peer's SETUP, "request"
        // is the first message on a new bidirectional stream, "control" follows the SETUP on
        // the control stream, "answer" replaces the peer's answer to PUBLISH_NAMESPACE and
        // "uni" is a unidirectional stream the peer opens.
        {
            const auto vi = [](std::uint64_t value) {
                std::vector<std::uint8_t> bytes;
                if (value == std::numeric_limits<std::uint64_t>::max()) {
                    bytes.assign(9, 0xff);
                } else {
                    bytes = encode_moqint(d23, value);
                }
                return bytes;
            };
            const auto cat = [](std::initializer_list<std::vector<std::uint8_t>> parts) {
                std::vector<std::uint8_t> result;
                for (const auto& part : parts) append_bytes(result, part);
                return result;
            };
            const auto text = [](std::string_view value) { return std::vector<std::uint8_t>(value.begin(), value.end()); };
            const auto field = [&](const std::vector<std::uint8_t>& value) { return cat({vi(value.size()), value}); };
            const auto subscribe_with = [&](const std::vector<std::vector<std::uint8_t>>& fields,
                                            const std::vector<std::uint8_t>& parameters) {
                std::vector<std::uint8_t> names = vi(fields.size());
                for (const auto& value : fields) append_bytes(names, field(value));
                return frame(0x03, cat({vi(1), names, field(text("vide_1")), parameters}));
            };
            const std::vector<std::vector<std::uint8_t>> media{text("interop")};
            const auto redirect = [&](const std::vector<std::uint8_t>& track_name) {
                return cat({vi(1), field(cat({field({}), vi(1), field(text("interop")), field(track_name)}))});
            };
            const auto request_error = [&](std::uint64_t code, const std::vector<std::uint8_t>& reason,
                                           const std::vector<std::uint8_t>& details) {
                return frame(0x05, cat({vi(code), vi(0), field(reason), details}));
            };
            // SETUP (type 0x2f00) with option type 2^64-1 (length 0) followed by a delta of 1.
            const std::vector<std::uint8_t> setup_overflow_body =
                cat({vi(std::numeric_limits<std::uint64_t>::max()), vi(0), vi(1), vi(0)});
            const std::vector<std::uint8_t> setup_overflow =
                cat({vi(0x2f00), vi(setup_overflow_body.size()), setup_overflow_body});
            struct Malformed {
                std::string label;
                std::string where;
                std::vector<std::uint8_t> bytes;
                std::uint64_t code;
            };
            const std::vector<Malformed> malformed{
                {"request stream starting with an unknown message", "request", {0x3f, 0}, 0x303},
                {"request stream starting with SUBSCRIBE_OK", "request", {4, 2, 7, 0}, 0x303},
                {"PUBLISH_NAMESPACE whose Length cuts the Track Namespace short", "request", {6, 1, 0}, 0x300},
                {"SUBSCRIBE with an empty namespace field", "request", subscribe_with({{}}, vi(0)), 0x302},
                {"SUBSCRIBE with 33 namespace fields", "request",
                 subscribe_with(std::vector<std::vector<std::uint8_t>>(33, text("a")), vi(0)), 0x302},
                {"SUBSCRIBE with a 4100 byte namespace field", "request",
                 subscribe_with({std::vector<std::uint8_t>(4100, 'a')}, vi(0)), 0x401},
                {"SUBSCRIBE with an unknown parameter", "request", subscribe_with(media, cat({vi(1), vi(0x7e), vi(1)})), 0x305},
                {"SUBSCRIBE with GROUP_ORDER 7", "request", subscribe_with(media, cat({vi(1), vi(0x22), {7}})), 0x305},
                {"SUBSCRIBE with a repeated parameter", "request",
                 subscribe_with(media, cat({vi(2), vi(0x22), {1}, vi(0), {1}})), 0x305},
                {"SUBSCRIBE with a LOCATION_FILTER that overflows", "request",
                 subscribe_with(media, cat({vi(1), vi(0x21), vi(3), vi(std::numeric_limits<std::uint64_t>::max()), vi(0), vi(1)})),
                 0x400},
                {"SETUP option type overflow", "setup", setup_overflow, 0x400},
                {"GOAWAY with a URI over 8192 bytes", "control",
                 frame(0x10, cat({vi(8193), std::vector<std::uint8_t>(8193, 'u'), vi(0)})), 0x401},
                {"PUBLISH_NAMESPACE answer with a reason phrase over 1024 bytes", "answer",
                 request_error(0x10, std::vector<std::uint8_t>(1025, 'x'), {}), 0x401},
                {"PUBLISH_NAMESPACE_OK carrying Track Properties", "answer", frame(0x07, cat({vi(0), {0x21, 1, 'x'}})), 0x301},
                {"REDIRECT without its detail", "answer", request_error(0x34, {}, {}), 0x300},
                {"REDIRECT naming a track for a namespace", "answer", request_error(0x34, {}, redirect(text("x"))), 0x301},
                {"subgroup stream with the reserved Subgroup ID mode", "uni", {0x16, 7, 0, 0}, 0x200},
            };
            for (const auto& entry : malformed) {
                MockTransport transport;
                transport.reads[3].push_back(entry.where == "setup" ? entry.bytes : encode_server_setup_message({.draft = d23}));
                transport.keep_open_streams.insert(3);
                transport.reads[0].push_back(entry.where == "answer" ? entry.bytes : encode_publish_namespace_ok_message(d23, 0));
                if (entry.where == "request") {
                    transport.reads[1].push_back(entry.bytes);
                    transport.keep_open_streams.insert(1);
                } else if (entry.where == "control") {
                    transport.reads[3].push_back(entry.bytes);
                } else if (entry.where == "uni") {
                    transport.reads[7].push_back(entry.bytes);
                }
                MoqtSession session(transport, "interop", false, false, false, std::chrono::seconds(1));
                ok &= expect(session.connect(endpoint, tls).ok, "D23 " + entry.label + " connects");
                const auto result = session.publish(materialize_publish_plan(make_span_backed_plan(d23), source_bytes));
                ok &= expect(!result.ok && transport.last_close_code == entry.code,
                             "D23 closes with " + hex(entry.code) + " for " + entry.label + ", saw " +
                                 hex(transport.last_close_code) + ": " + result.message);
            }
        }
        // Section 9.10: a PUBLISH_STATE_NOTIFY is a publisher's message, so a publisher that
        // receives one on a SUBSCRIBE it answered closes with ROLE_VIOLATION.
        {
            MockTransport transport;
            transport.reads[3].push_back(encode_server_setup_message({.draft = d23}));
            transport.keep_open_streams.insert(3);
            transport.reads[0].push_back(encode_publish_namespace_ok_message(d23, 0));
            auto request = subscribe_vide(1);
            append_bytes(request, frame(0x22, {0}));
            transport.reads[1].push_back(request);
            transport.keep_open_streams.insert(1);
            MoqtSession session(transport, "interop", false, false, false, std::chrono::seconds(1));
            ok &= expect(session.connect(endpoint, tls).ok, "D23 PUBLISH_STATE_NOTIFY on SUBSCRIBE connects");
            const auto result = session.publish(materialize_publish_plan(make_span_backed_plan(d23), source_bytes));
            ok &= expect(!result.ok && transport.last_close_code == 0x304,
                         "D23 closes with ROLE_VIOLATION for a PUBLISH_STATE_NOTIFY on SUBSCRIBE, saw " +
                             hex(transport.last_close_code) + ": " + result.message);
        }
        // Section 3.1: a second answer to a PUBLISH is out of order, whether it arrives with
        // the first or later.
        for (const bool with_first_answer : {true, false}) {
            MockTransport transport;
            transport.reads[3].push_back(encode_server_setup_message({.draft = d23}));
            transport.keep_open_streams.insert(3);
            transport.reads[0].push_back(encode_publish_namespace_ok_message(d23, 0));
            // The publisher opens a request stream for each track it PUBLISHes (4 and 8).
            for (const std::uint64_t stream : {std::uint64_t{4}, std::uint64_t{8}}) {
                auto answer = encode_publish_ok_message(d23, stream == 4 ? 2 : 4, 1);
                if (with_first_answer) {
                    append_bytes(answer, frame(0x07, {0, 0}));
                    transport.reads[stream].push_back(answer);
                } else {
                    transport.reads[stream].push_back(answer);
                    transport.reads[stream].push_back(frame(0x07, {0, 0}));
                }
                transport.keep_open_streams.insert(stream);
            }
            MoqtSession session(transport, "interop", true, false, false, std::chrono::seconds(1));
            ok &= expect(session.connect(endpoint, tls).ok, "D23 second PUBLISH answer connects");
            const auto result = session.publish(materialize_publish_plan(make_span_backed_plan(d23), source_bytes));
            ok &= expect(!result.ok && transport.last_close_code == 0x303,
                         std::string("D23 closes with UNEXPECTED_MESSAGE for a second PUBLISH answer ") +
                             (with_first_answer ? "in the same read" : "in a later read") + ", saw " +
                             hex(transport.last_close_code) + ": " + result.message);
        }
        // MOQT_IMPLEMENTATION (section 9.1.5) is opt-in: --moq-impl-id.
        for (const DraftVersion draft : {DraftVersion::kDraft22, d23}) {
            for (const bool enabled : {false, true}) {
                MockTransport transport;
                transport.reads[3].push_back(encode_server_setup_message({.draft = draft}));
                transport.keep_open_streams.insert(3);
                MoqtSession session(transport, "interop", false, false, false, std::chrono::seconds(1));
                session.set_moq_impl_id(enabled);
                ok &= expect(session.connect(endpoint, tls).ok, "MOQT_IMPLEMENTATION SETUP connects");
                static_cast<void>(session.publish(materialize_publish_plan(make_span_backed_plan(draft), source_bytes)));
                const std::string expected = "openmoq-publisher/" + std::string(openmoq::publisher::version());
                const bool sent = std::any_of(transport.writes.begin(), transport.writes.end(), [&](const auto& write) {
                    return std::search(write.bytes.begin(), write.bytes.end(), expected.begin(), expected.end()) !=
                           write.bytes.end();
                });
                ok &= expect(sent == enabled, std::string("SETUP carries MOQT_IMPLEMENTATION only with --moq-impl-id (draft ") +
                                                  openmoq::publisher::to_string(draft) + ", enabled=" +
                                                  (enabled ? "true" : "false") + ")");
            }
        }
    }
    {
        // Draft 18 TRACK_STATUS (section 10.14) and the catalog Joining FETCH
        // (section 10.12.2), each on its own request stream.
        constexpr DraftVersion draft = DraftVersion::kDraft18;
        const auto framed = [](std::uint8_t type, const std::vector<std::uint8_t>& body) {
            std::vector<std::uint8_t> message{type, static_cast<std::uint8_t>(body.size() >> 8),
                                              static_cast<std::uint8_t>(body.size() & 0xff)};
            message.insert(message.end(), body.begin(), body.end());
            return message;
        };
        const auto track_status = [&](std::uint64_t request_id, std::string_view track) {
            auto message = encode_subscribe_message(request_id, kTestTrackNamespace, track, 1, draft);
            message[0] = 0x0d;  // TRACK_STATUS has the SUBSCRIBE layout
            return message;
        };
        std::vector<std::uint8_t> ns_field{1, static_cast<std::uint8_t>(kTestTrackNamespace.size())};
        ns_field.insert(ns_field.end(), kTestTrackNamespace.begin(), kTestTrackNamespace.end());
        const auto joining_fetch = [&](std::uint8_t request_id, std::uint8_t type, std::uint8_t joining_id) {
            return framed(0x16, {request_id, type, joining_id, 0, 0});
        };
        // A standalone FETCH: Request ID, type 0x1, namespace, track, Start and
        // End Location, no parameters.
        const auto standalone_fetch = [&](std::uint8_t request_id, const std::vector<std::uint8_t>& ns,
                                          std::string_view track, std::vector<std::uint8_t> range) {
            std::vector<std::uint8_t> body{request_id, 1};
            body.insert(body.end(), ns.begin(), ns.end());
            body.push_back(static_cast<std::uint8_t>(track.size()));
            for (const char c : track) body.push_back(static_cast<std::uint8_t>(c));
            body.insert(body.end(), range.begin(), range.end());
            body.push_back(0);
            return framed(0x16, body);
        };

        MockTransport transport;
        transport.reads[3].push_back(encode_server_setup_message({.draft = draft, .max_request_id = 100}));
        transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
        transport.reads[1].push_back(encode_subscribe_message(1, kTestTrackNamespace, "catalog", 1, draft));
        transport.reads[5].push_back(track_status(3, "vide_1"));
        transport.reads[9].push_back(track_status(5, "nope"));
        transport.reads[13].push_back(joining_fetch(7, 0x2, 1));
        transport.reads[17].push_back(joining_fetch(11, 0x2, 99));
        transport.reads[21].push_back(standalone_fetch(9, ns_field, "vide_1", {0, 0, 0, 0}));
        for (const auto id : {1, 5, 9, 13, 17, 21}) transport.keep_open_streams.insert(id);
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "D18 TRACK_STATUS and FETCH session connects");
        static_cast<void>(session.publish(
            materialize_publish_plan(make_span_backed_plan(draft), source_bytes)));

        const auto error_on = [&](std::uint64_t stream) -> std::optional<std::uint64_t> {
            for (const auto& write : transport.writes) {
                openmoq::publisher::transport::RequestError error;
                if (write.stream_id == stream && write.fin &&
                    openmoq::publisher::transport::decode_request_error(write.bytes, draft, error)) {
                    return error.error_code;
                }
            }
            return std::nullopt;
        };
        const auto finished_with = [&](std::uint64_t stream, std::uint64_t type) {
            return std::any_of(transport.writes.begin(), transport.writes.end(), [&](const auto& write) {
                return write.stream_id == stream && write.fin && message_type(write.bytes) == type;
            });
        };
        ok &= expect(finished_with(5, 0x07), "D18 TRACK_STATUS for a published track gets TRACK_STATUS_OK and a FIN");
        ok &= expect(error_on(9) == std::optional<std::uint64_t>(0x10),
                     "D18 TRACK_STATUS for an unknown track gets DOES_NOT_EXIST");
        ok &= expect(finished_with(13, 0x18), "D18 Joining FETCH of the catalog gets FETCH_OK and a FIN");
        ok &= expect(std::any_of(transport.writes.begin(), transport.writes.end(), [](const auto& write) {
                         return (write.stream_id & 0x3) == 0x2 && write.fin && message_type(write.bytes) == 0x05;
                     }),
                     "D18 Joining FETCH of the catalog sends the catalog object on a FETCH_HEADER stream");
        ok &= expect(error_on(17) == std::optional<std::uint64_t>(0x32),
                     "D18 Joining FETCH of an unknown subscription gets INVALID_JOINING_REQUEST_ID");
        ok &= expect(error_on(21) == std::optional<std::uint64_t>(0x3),
                     "D18 standalone FETCH of a media track gets NOT_SUPPORTED");
    }
    {
        // Draft 18 FETCH of recent media Objects from the fetch retention
        // window (#190), on publish_live_objects(). The source publishes Groups
        // 0 to 3 of "video" (three Objects each; Group 3 in Subgroup 2 with a
        // Property), then the relay's requests arrive.
        using openmoq::publisher::FetchRetention;
        using openmoq::publisher::ObjectProperty;
        using openmoq::publisher::transport::FetchObjectPrior;
        using openmoq::publisher::transport::encode_fetch_header;
        using openmoq::publisher::transport::encode_fetch_object;
        using openmoq::publisher::transport::encode_fetch_ok_message;
        constexpr DraftVersion draft = DraftVersion::kDraft18;
        const auto framed = [](std::uint8_t type, const std::vector<std::uint8_t>& body) {
            std::vector<std::uint8_t> message{type, static_cast<std::uint8_t>(body.size() >> 8),
                                              static_cast<std::uint8_t>(body.size() & 0xff)};
            message.insert(message.end(), body.begin(), body.end());
            return message;
        };
        std::vector<std::uint8_t> ns_field{1, static_cast<std::uint8_t>(kTestTrackNamespace.size())};
        ns_field.insert(ns_field.end(), kTestTrackNamespace.begin(), kTestTrackNamespace.end());
        const auto standalone_fetch = [&](std::uint8_t request_id, std::vector<std::uint8_t> range,
                                          std::string_view track = "video") {
            std::vector<std::uint8_t> body{request_id, 1};
            body.insert(body.end(), ns_field.begin(), ns_field.end());
            body.push_back(static_cast<std::uint8_t>(track.size()));
            body.insert(body.end(), track.begin(), track.end());
            body.insert(body.end(), range.begin(), range.end());
            body.push_back(0);
            return framed(0x16, body);
        };
        const std::vector<ObjectProperty> properties{ObjectProperty{.id = 2, .value = std::uint64_t{9}}};
        const auto media_object = [&](std::size_t group, std::size_t id) {
            LiveObject object{.track_name = "video",
                              .group_id = group,
                              .subgroup_id = group == 3 ? 2U : 0U,
                              .object_id = id,
                              .payload = {static_cast<std::uint8_t>('a' + group), static_cast<std::uint8_t>('0' + id)},
                              .final_in_subgroup = id == 2};
            if (group == 3) object.properties = properties;
            return object;
        };
        // The bytes a FETCH stream carries for these Objects, in this order,
        // after an End of Unknown Range marker through `unknown_through` if
        // set (draft 18 section 11.4.4).
        const auto expected_stream = [&](std::uint64_t request_id, const std::vector<std::pair<std::size_t, std::size_t>>& at,
                                         std::optional<std::pair<std::uint64_t, std::uint64_t>> unknown_through =
                                             std::nullopt) {
            auto bytes = encode_fetch_header(draft, request_id);
            std::optional<FetchObjectPrior> prior;
            if (unknown_through) {
                const auto marker = openmoq::publisher::transport::encode_fetch_end_of_range(
                    draft, unknown_through->first, unknown_through->second, true);
                bytes.insert(bytes.end(), marker.begin(), marker.end());
                prior = FetchObjectPrior{unknown_through->first, unknown_through->second, false};
            }
            for (const auto& [group, id] : at) {
                const LiveObject object = media_object(group, id);
                const auto encoded = encode_fetch_object(draft, group, id, 128, object.payload, prior,
                                                         object.subgroup_id, object.properties);
                bytes.insert(bytes.end(), encoded.begin(), encoded.end());
                prior = FetchObjectPrior{group, id, false};
            }
            return bytes;
        };
        struct Run {
            MockTransport transport;
            TransportStatus status;
        };
        // requests: stream ID -> request bytes, sent once all Groups are out.
        const auto run = [&](Run& result, FetchRetention retention,
                             std::map<std::uint64_t, std::vector<std::uint8_t>> requests,
                             std::size_t groups_before_requests = 4, std::size_t total_groups = 4,
                             std::function<void(std::size_t)> on_poll = {},
                             // The relay's SUBSCRIBE on stream 1 before any Object: a
                             // plain one by default, none when empty.
                             std::optional<std::vector<std::uint8_t>> first_subscribe = std::nullopt,
                             // Changes an Object before the source returns it.
                             std::function<void(LiveObject&)> edit_object = {}) {
            MockTransport& transport = result.transport;
            transport.reads[3].push_back(encode_server_setup_message({.draft = draft, .max_request_id = 100}));
            transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
            if (!first_subscribe) {
                first_subscribe = encode_subscribe_message(1, kTestTrackNamespace, "video", 1, draft);
            }
            if (!first_subscribe->empty()) {
                transport.reads[1].push_back(*first_subscribe);
                transport.keep_open_streams.insert(1);
            }
            std::size_t produced = 0;
            std::size_t polls = 0;
            LiveObjectSource source{
                .tracks = {LiveTrack{.track_name = "video"}},
                .next_object = [&]() -> std::optional<LiveObject> {
                    ++polls;
                    if (on_poll) on_poll(polls);
                    const std::size_t limit = polls < 40 ? groups_before_requests * 3 : total_groups * 3;
                    if (produced == groups_before_requests * 3 && !requests.empty()) {
                        for (auto& [stream, bytes] : requests) {
                            transport.reads[stream].push_back(std::move(bytes));
                            transport.keep_open_streams.insert(stream);
                        }
                        requests.clear();
                    }
                    if (produced < limit) {
                        const std::size_t index = produced++;
                        LiveObject object = media_object(index / 3, index % 3);
                        if (edit_object) edit_object(object);
                        return object;
                    }
                    return std::nullopt;
                },
                .is_finished = [&]() { return polls > 200; },
            };
            MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false,
                                std::chrono::seconds(1));
            session.set_fetch_retention(retention);
            // As moq2ts does for a live source: with no subscriber yet, the
            // loop drains the source instead of waiting.
            session.set_await_subscriber_indefinitely(first_subscribe->empty());
            result.status = session.connect(endpoint, tls);
            if (result.status.ok) result.status = session.publish_live_objects(source, draft);
        };
        const auto error_on = [&](const MockTransport& transport, std::uint64_t stream) -> std::optional<std::uint64_t> {
            for (const auto& write : transport.writes) {
                openmoq::publisher::transport::RequestError error;
                if (write.stream_id == stream && write.fin &&
                    openmoq::publisher::transport::decode_request_error(write.bytes, draft, error)) {
                    return error.error_code;
                }
            }
            return std::nullopt;
        };
        const auto fetch_ok_on = [&](const MockTransport& transport, std::uint64_t stream, std::uint64_t group,
                                     std::uint64_t object) {
            const auto expected = encode_fetch_ok_message(draft, false, group, object);
            return std::any_of(transport.writes.begin(), transport.writes.end(), [&](const auto& write) {
                return write.stream_id == stream && write.bytes == expected;
            });
        };
        // The request stream stays open while its Objects go out, then ends
        // with a FIN (or a reset, after a cancel or an eviction).
        const auto request_finished = [&](const MockTransport& transport, std::uint64_t stream) {
            return std::any_of(transport.writes.begin(), transport.writes.end(), [&](const auto& write) {
                return write.stream_id == stream && write.fin && write.bytes.empty();
            });
        };
        const auto was_reset = [&](const MockTransport& transport, std::optional<std::uint64_t> stream,
                                   std::uint64_t code) {
            return stream && std::any_of(transport.reset_calls.begin(), transport.reset_calls.end(),
                                         [&](const auto& call) { return call.first == *stream && call.second == code; });
        };
        // The FETCH stream that starts with this request's FETCH_HEADER, as
        // written, and whether it ended with a FIN.
        const auto fetch_stream = [&](const MockTransport& transport, std::uint64_t request_id) {
            const auto header = encode_fetch_header(draft, request_id);
            std::optional<std::uint64_t> stream;
            std::vector<std::uint8_t> bytes;
            bool fin = false;
            bool lowest_priority = true;
            for (const auto& write : transport.object_write_attempts) {
                if (!stream && write.bytes.size() >= header.size() &&
                    std::equal(header.begin(), header.end(), write.bytes.begin())) {
                    stream = write.stream_id;
                }
                if (stream && write.stream_id == *stream) {
                    bytes.insert(bytes.end(), write.bytes.begin(), write.bytes.end());
                    fin = write.fin;
                    lowest_priority &= write.options.transport_priority == 255;
                }
            }
            return std::make_tuple(stream, bytes, fin, lowest_priority);
        };

        {
            // Window 2 Groups (Groups 1 to 3 kept).
            Run result;
            run(result, FetchRetention{.groups = 2},
                {{5, standalone_fetch(3, {2, 0, 3, 0})},
                 {9, standalone_fetch(5, {0, 0, 3, 0})},
                 {13, standalone_fetch(7, {5, 0, 6, 0})},
                 {17, standalone_fetch(9, {3, 1, 9, 0})},
                 {21, standalone_fetch(11, {2, 0, 2, 0})},
                 {25, standalone_fetch(13, {2, 5, 2, 9})},
                 {29, standalone_fetch(15, {0, 0, 0, 2})},
                 {33, standalone_fetch(17, {0, 3, 1, 0})}});
            MockTransport& transport = result.transport;
            ok &= expect(result.status.ok, "D18 media FETCH session publishes: " + result.status.message);
            ok &= expect(fetch_ok_on(transport, 5, 3, 3), "in window: FETCH {2,0}..{3,0} gets FETCH_OK ending at {3,3}");
            const auto [stream, bytes, fin, lowest] = fetch_stream(transport, 3);
            ok &= expect(stream && bytes == expected_stream(3, {{2, 0}, {2, 1}, {2, 2}, {3, 0}, {3, 1}, {3, 2}}) && fin,
                         "in window: the FETCH stream carries Groups 2 and 3 as sent, Subgroup and Properties "
                         "included, then a FIN");
            ok &= expect(lowest, "the FETCH stream goes at the lowest transport priority");
            // Group 0 left the window whole, so its real last Object {0,2}
            // ends the End of Unknown Range marker.
            const auto [evicted_stream, evicted_bytes, evicted_fin, evicted_lowest] = fetch_stream(transport, 5);
            static_cast<void>(evicted_lowest);
            ok &= expect(!error_on(transport, 9) && fetch_ok_on(transport, 9, 3, 3) && evicted_stream && evicted_fin &&
                             evicted_bytes == expected_stream(5,
                                                              {{1, 0}, {1, 1}, {1, 2}, {2, 0}, {2, 1}, {2, 2},
                                                               {3, 0}, {3, 1}, {3, 2}},
                                                              std::make_pair(std::uint64_t{0}, std::uint64_t{2})) &&
                             request_finished(transport, 9),
                         "partly evicted: FETCH from {0,0} gets FETCH_OK, End of Unknown Range through {0,2}, "
                         "then Groups 1 to 3");
            // Wholly evicted: FETCH_OK, the marker alone through the last
            // requested Location {0,1}, then a FIN; no Object.
            const auto [marker_stream, marker_bytes, marker_fin, marker_lowest] = fetch_stream(transport, 15);
            static_cast<void>(marker_lowest);
            ok &= expect(!error_on(transport, 29) && fetch_ok_on(transport, 29, 0, 2) && marker_stream && marker_fin &&
                             marker_bytes == expected_stream(15, {}, std::make_pair(std::uint64_t{0}, std::uint64_t{1})) &&
                             request_finished(transport, 29),
                         "wholly evicted: FETCH {0,0}..{0,2} gets FETCH_OK, one End of Unknown Range marker "
                         "through {0,1}, and a FIN, with no Object");
            // A start past Group 0's real end {0,2}: no marker, since nothing
            // between the start and Group 1 exists; Group 1 follows.
            const auto [past_stream, past_bytes, past_fin, past_lowest] = fetch_stream(transport, 17);
            static_cast<void>(past_lowest);
            ok &= expect(!error_on(transport, 33) && fetch_ok_on(transport, 33, 1, 0) && past_stream && past_fin &&
                             past_bytes == expected_stream(17, {{1, 0}, {1, 1}, {1, 2}}) &&
                             request_finished(transport, 33),
                         "a start past Group 0's real end: FETCH_OK, no marker, then Group 1");
            ok &= expect(error_on(transport, 13) == std::optional<std::uint64_t>(0x11),
                         "beyond Largest: FETCH from {5,0} gets INVALID_RANGE");
            ok &= expect(fetch_ok_on(transport, 17, 3, 3), "an End past Largest is clamped to {3,3} in FETCH_OK");
            const auto last_fin_at = [&](std::optional<std::uint64_t> on, bool empty) {
                std::optional<std::size_t> at;
                for (std::size_t i = 0; i < transport.writes.size(); ++i) {
                    const auto& write = transport.writes[i];
                    if (on && write.stream_id == *on && write.fin && write.bytes.empty() == empty) at = i;
                }
                return at;
            };
            const auto data_fin = last_fin_at(stream, false);
            const auto request_fin = last_fin_at(5, true);
            ok &= expect(request_finished(transport, 5) && data_fin && request_fin && *data_fin < *request_fin,
                         "the request stream ends with a FIN after the FETCH stream's last write");
            const auto [group_stream, group_bytes, group_fin, group_lowest] = fetch_stream(transport, 11);
            static_cast<void>(group_lowest);
            ok &= expect(fetch_ok_on(transport, 21, 2, 0) && group_stream && group_fin &&
                             group_bytes == expected_stream(11, {{2, 0}, {2, 1}, {2, 2}}),
                         "FETCH of the whole Group 2 gets the requested End {2,0} in FETCH_OK and Group 2");
            const auto [empty_stream, empty_bytes, empty_fin, empty_lowest] = fetch_stream(transport, 13);
            static_cast<void>(empty_lowest);
            ok &= expect(fetch_ok_on(transport, 25, 2, 9) && empty_stream && empty_fin &&
                             empty_bytes == encode_fetch_header(draft, 13) && request_finished(transport, 25),
                         "a range in the window without an Object gets FETCH_OK and a FETCH_HEADER with a FIN");
        }
        {
            // Joining FETCH on media. Draft 18 allows one subscription per
            // track, so the relay cancels subscription 1 once Groups 0 to 3
            // are out, subscribes again, and joins the new subscription, whose
            // Joining Location is {3,2}.
            Run result;
            run(result, FetchRetention{.groups = 2}, {}, 4, 4, [&](std::size_t polls) {
                MockTransport& transport = result.transport;
                if (polls == 20) transport.peer_reset_errors.emplace(1, 0x1);
                if (polls == 25) {
                    transport.reads[21].push_back(encode_subscribe_message(11, kTestTrackNamespace, "video", 1, draft));
                    transport.reads[25].push_back(framed(0x16, {13, 0x2, 11, 1, 0}));
                    transport.keep_open_streams.insert(21);
                    transport.keep_open_streams.insert(25);
                }
            });
            const auto [stream, bytes, fin, lowest] = fetch_stream(result.transport, 13);
            static_cast<void>(lowest);
            ok &= expect(result.status.ok && fetch_ok_on(result.transport, 25, 3, 3) && stream && fin &&
                             bytes == expected_stream(13, {{2, 0}, {2, 1}, {2, 2}, {3, 0}, {3, 1}, {3, 2}}),
                         "Joining FETCH on media (relative, 1 Group) serves {2,0} to the Joining Location {3,2}");
        }
        {
            // Joining FETCH on the relay's first SUBSCRIBE, which arrives once
            // Groups 0 to 3 are out: the window holds them although no one
            // was subscribed, so the FETCH serves {2,0} to the Joining
            // Location {3,2}.
            Run result;
            run(result, FetchRetention{.groups = 2}, {}, 4, 4, [&](std::size_t polls) {
                if (polls != 25) return;
                MockTransport& transport = result.transport;
                transport.reads[1].push_back(encode_subscribe_message(1, kTestTrackNamespace, "video", 1, draft));
                transport.reads[5].push_back(framed(0x16, {3, 0x2, 1, 1, 0}));
                transport.keep_open_streams.insert(1);
                transport.keep_open_streams.insert(5);
            }, std::vector<std::uint8_t>{});
            const auto [stream, bytes, fin, lowest] = fetch_stream(result.transport, 3);
            static_cast<void>(lowest);
            ok &= expect(result.status.ok && fetch_ok_on(result.transport, 5, 3, 3) && stream && fin &&
                             bytes == expected_stream(3, {{2, 0}, {2, 1}, {2, 2}, {3, 0}, {3, 1}, {3, 2}}),
                         "Joining FETCH on the first SUBSCRIBE serves the Objects sent before it");
        }
        {
            // A budget skip: the transport has no room for Object {2,1}
            // until its 50 ms delivery timeout passes, so the live loop skips
            // it and resets its subgroup. The window still holds Groups 2 and
            // 3 whole, and a FETCH serves {2,1}.
            Run result;
            const auto is_object_2_1 = [](const std::vector<std::uint8_t>& bytes) {
                return bytes.size() >= 2 && bytes[bytes.size() - 2] == 'c' && bytes.back() == '1';
            };
            std::size_t blocked_2_1 = 0;
            result.transport.on_try_write_object = [&](MockTransport&, const MockTransport::ObjectWriteEvent& event) {
                const bool fetch_write = event.options.transport_priority == 255;
                const bool block = !fetch_write && is_object_2_1(event.bytes);
                if (block) ++blocked_2_1;
                return ObjectWriteResult{block ? ObjectWriteDisposition::kWouldBlock : ObjectWriteDisposition::kAccepted,
                                         {}};
            };
            run(result, FetchRetention{.groups = 2}, {{5, standalone_fetch(3, {2, 0, 3, 0})}}, 4, 4, {},
                encode_subscribe_message(1, kTestTrackNamespace, "video", 1, draft, 50));
            ok &= expect(std::any_of(result.transport.reset_calls.begin(), result.transport.reset_calls.end(),
                                     [](const auto& call) { return call.second == 0x2; }),
                         "budget skip: the live subgroup of {2,1} is reset with DELIVERY_TIMEOUT");
            const auto [stream, bytes, fin, lowest] = fetch_stream(result.transport, 3);
            static_cast<void>(lowest);
            ok &= expect(result.status.ok && fetch_ok_on(result.transport, 5, 3, 3) && stream && fin &&
                             bytes == expected_stream(3, {{2, 0}, {2, 1}, {2, 2}, {3, 0}, {3, 1}, {3, 2}}),
                         "budget skip: the window survives it and FETCH serves the skipped Object {2,1}");
            ok &= expect(blocked_2_1 > 0 &&
                             std::none_of(result.transport.writes.begin(), result.transport.writes.end(),
                                          [&](const auto& write) {
                                              return write.stream_id != stream && is_object_2_1(write.bytes);
                                          }),
                         "budget skip: the live {2,1} met backpressure and was never accepted");
        }
        {
            // The same Joining FETCH on a subscription in Forward State 0 gets
            // INVALID_RANGE (draft 18 section 10.12.2).
            Run result;
            run(result, FetchRetention{.groups = 2}, {}, 4, 4, [&](std::size_t polls) {
                MockTransport& transport = result.transport;
                if (polls == 20) transport.peer_reset_errors.emplace(1, 0x1);
                if (polls == 25) {
                    transport.reads[21].push_back(encode_subscribe_message(11, kTestTrackNamespace, "video", 0, draft));
                    transport.reads[25].push_back(framed(0x16, {13, 0x2, 11, 1, 0}));
                    transport.keep_open_streams.insert(21);
                    transport.keep_open_streams.insert(25);
                }
            });
            std::string reason;
            for (const auto& write : result.transport.writes) {
                openmoq::publisher::transport::RequestError error;
                if (write.stream_id == 25 &&
                    openmoq::publisher::transport::decode_request_error(write.bytes, draft, error)) {
                    reason = error.reason;
                }
            }
            const bool subscribe_ok = std::any_of(result.transport.writes.begin(), result.transport.writes.end(),
                                                  [](const auto& write) {
                                                      return write.stream_id == 21 &&
                                                             message_type(write.bytes) == std::optional<std::uint64_t>(0x04);
                                                  });
            ok &= expect(result.status.ok && subscribe_ok &&
                             error_on(result.transport, 25) == std::optional<std::uint64_t>(0x11) &&
                             reason == "joining subscription does not forward",
                         "Joining FETCH on a subscription in Forward State 0 gets INVALID_RANGE for that reason");
        }
        {
            // Window 0, the default: a media FETCH is declined as before.
            Run result;
            run(result, FetchRetention{}, {{5, standalone_fetch(3, {2, 0, 3, 0})}});
            ok &= expect(result.status.ok && error_on(result.transport, 5) == std::optional<std::uint64_t>(0x3),
                         "window 0: a media FETCH still gets NOT_SUPPORTED");
        }
        {
            // An Object that leaves the window while its FETCH stream waits for
            // room ends the stream with UNKNOWN_OBJECT_STATUS. The FETCH stream
            // gets no room until the source has moved two Groups on.
            Run result;
            bool room = false;
            result.transport.on_try_write_object = [&](MockTransport&, const MockTransport::ObjectWriteEvent& event) {
                const auto header = encode_fetch_header(draft, 3);
                const bool fetch_write = event.bytes.size() >= header.size() &&
                                         std::equal(header.begin(), header.end(), event.bytes.begin());
                return ObjectWriteResult{fetch_write && !room ? ObjectWriteDisposition::kWouldBlock
                                                              : ObjectWriteDisposition::kAccepted,
                                         {}};
            };
            run(result, FetchRetention{.groups = 1}, {{5, standalone_fetch(3, {0, 0, 1, 0})}}, 2, 5,
                [&](std::size_t polls) { room = polls > 60; });
            const auto [stream, bytes, fin, lowest] = fetch_stream(result.transport, 3);
            static_cast<void>(bytes);
            static_cast<void>(fin);
            static_cast<void>(lowest);
            ok &= expect(result.status.ok && fetch_ok_on(result.transport, 5, 1, 3) &&
                             was_reset(result.transport, stream, 0x6) && was_reset(result.transport, 5, 0x1),
                         "evicted while waiting: the FETCH stream is reset with UNKNOWN_OBJECT_STATUS");
        }
        // A cancel (draft 18 section 5.2, Fetch State Management): the
        // subscriber stops the request stream, or the data stream, while the
        // FETCH stream waits for room; the publisher resets both streams and
        // writes no more of the FETCH.
        for (const bool stop_data_stream : {false, true}) {
            Run result;
            const auto header = encode_fetch_header(draft, 3);
            const auto fetch_attempts = [&]() {
                return std::count_if(result.transport.object_write_attempts.begin(),
                                     result.transport.object_write_attempts.end(), [&](const auto& event) {
                                         return event.bytes.size() >= header.size() &&
                                                std::equal(header.begin(), header.end(), event.bytes.begin());
                                     });
            };
            result.transport.on_try_write_object = [&](MockTransport&, const MockTransport::ObjectWriteEvent& event) {
                const bool fetch_write = event.bytes.size() >= header.size() &&
                                         std::equal(header.begin(), header.end(), event.bytes.begin());
                return ObjectWriteResult{fetch_write ? ObjectWriteDisposition::kWouldBlock
                                                     : ObjectWriteDisposition::kAccepted,
                                         {}};
            };
            std::optional<std::uint64_t> data_stream;
            std::ptrdiff_t attempts_at_cancel = 0;
            run(result, FetchRetention{.groups = 2}, {{5, standalone_fetch(3, {2, 0, 3, 0})}}, 4, 4,
                [&](std::size_t polls) {
                    if (polls != 50) return;
                    data_stream = std::get<0>(fetch_stream(result.transport, 3));
                    if (data_stream) {
                        result.transport.peer_stopped_media_streams.insert(stop_data_stream ? *data_stream : 5);
                    }
                    attempts_at_cancel = fetch_attempts();
                });
            const std::string label = stop_data_stream ? "data stream" : "request stream";
            ok &= expect(result.status.ok && data_stream && attempts_at_cancel > 0 &&
                             was_reset(result.transport, data_stream, 0x1) && was_reset(result.transport, 5, 0x1),
                         "STOP_SENDING on the FETCH " + label + " resets the request and data streams");
            ok &= expect(fetch_attempts() == attempts_at_cancel,
                         "STOP_SENDING on the FETCH " + label + " ends the writes of the FETCH");
        }
        // A retained Object that cannot be encoded (a duplicate property ID)
        // ends that FETCH with a reset of both streams; the publish goes on.
        {
            Run result;
            run(result, FetchRetention{.groups = 2}, {{5, standalone_fetch(3, {2, 0, 3, 0})}}, 4, 4, {},
                std::vector<std::uint8_t>{}, [](LiveObject& object) {
                    if (object.group_id == 2 && object.object_id == 1) {
                        object.properties = {ObjectProperty{.id = 2, .value = std::uint64_t{1}},
                                             ObjectProperty{.id = 2, .value = std::uint64_t{2}}};
                    }
                });
            const auto [stream, bytes, fin, lowest] = fetch_stream(result.transport, 3);
            static_cast<void>(bytes);
            static_cast<void>(lowest);
            ok &= expect(result.status.ok && stream && !fin && was_reset(result.transport, stream, 0x0) &&
                             was_reset(result.transport, 5, 0x1),
                         "an Object FETCH cannot encode resets both FETCH streams and the publish goes on");
        }
        // The transport refuses a FETCH Object outright (over its admission
        // budget): the data stream is reset too, not left open.
        {
            Run result;
            result.transport.on_try_write_object = [&](MockTransport&, const MockTransport::ObjectWriteEvent& event) {
                const bool refuse = event.options.transport_priority == 255 && event.bytes.size() >= 2 &&
                                    event.bytes[event.bytes.size() - 2] == 'c' && event.bytes.back() == '1';
                return ObjectWriteResult{refuse ? ObjectWriteDisposition::kFailed : ObjectWriteDisposition::kAccepted,
                                         {}};
            };
            run(result, FetchRetention{.groups = 2}, {{5, standalone_fetch(3, {2, 0, 3, 0})}});
            const auto [stream, bytes, fin, lowest] = fetch_stream(result.transport, 3);
            static_cast<void>(bytes);
            static_cast<void>(lowest);
            ok &= expect(result.status.ok && stream && was_reset(result.transport, stream, 0x0) &&
                             was_reset(result.transport, 5, 0x1),
                         "a refused FETCH Object resets the data stream and the request stream");
        }
        // The request stream refuses its FIN after a complete response: it
        // is reset instead.
        {
            Run result;
            result.transport.failing_fin_streams.insert(5);
            run(result, FetchRetention{.groups = 2}, {{5, standalone_fetch(3, {2, 0, 3, 0})}});
            const auto [stream, bytes, fin, lowest] = fetch_stream(result.transport, 3);
            static_cast<void>(bytes);
            static_cast<void>(lowest);
            ok &= expect(result.status.ok && stream && fin && was_reset(result.transport, 5, 0x1),
                         "a refused request-stream FIN after a complete FETCH resets the request stream");
        }
        // The FETCH and its STOP_SENDING arrive together: the FETCH is
        // accepted, then cancelled before any of it goes out.
        {
            Run result;
            run(result, FetchRetention{.groups = 2}, {{5, standalone_fetch(3, {2, 0, 3, 0})}}, 4, 4,
                [&](std::size_t polls) {
                    if (polls == 13) result.transport.peer_stopped_media_streams.insert(5);
                });
            const auto [stream, bytes, fin, lowest] = fetch_stream(result.transport, 3);
            static_cast<void>(lowest);
            ok &= expect(result.status.ok && fetch_ok_on(result.transport, 5, 3, 3) && !stream &&
                             was_reset(result.transport, 5, 0x1) &&
                             std::any_of(result.transport.reset_calls.begin(), result.transport.reset_calls.end(),
                                         [](const auto& call) { return call.first != 5 && call.second == 0x1; }),
                         "a FETCH stopped on arrival is reset on both streams before any Object goes out");
            static_cast<void>(bytes);
            static_cast<void>(fin);
        }
        // The source lost an Object before {3,1}: Group 3 may lack it, so it
        // is not served, nor the Groups before it.
        {
            Run result;
            run(result, FetchRetention{.groups = 2},
                {{5, standalone_fetch(3, {2, 0, 3, 0})}, {9, standalone_fetch(5, {3, 0, 3, 0})}}, 4, 4, {},
                std::nullopt, [](LiveObject& object) {
                    object.follows_loss = object.group_id == 3 && object.object_id == 1;
                });
            ok &= expect(result.status.ok && error_on(result.transport, 5) == std::optional<std::uint64_t>(0x11) &&
                             error_on(result.transport, 9) == std::optional<std::uint64_t>(0x11),
                         "an Object that follows a loss keeps its Group and the older ones from FETCH");
        }
        // Window 0 behaves as v0.4.28: the media FETCHes get v0.4.28's exact
        // REQUEST_ERRORs, and apart from those the session writes, opens, and
        // admits exactly what it does in the same run without the FETCHes.
        {
            const auto refusal = [&](std::uint64_t request_id, std::string_view reason) {
                return openmoq::publisher::transport::encode_request_error_message(draft, request_id, 0x3, 0, reason);
            };
            Run with_fetches;
            run(with_fetches, FetchRetention{},
                {{5, standalone_fetch(3, {2, 0, 3, 0})}, {9, framed(0x16, {5, 0x2, 1, 1, 0})}});
            Run without;
            run(without, FetchRetention{}, {});
            const auto writes_on = [](const MockTransport& transport, std::uint64_t stream) {
                std::vector<std::pair<std::vector<std::uint8_t>, bool>> found;
                for (const auto& write : transport.writes) {
                    if (write.stream_id == stream) found.emplace_back(write.bytes, write.fin);
                }
                return found;
            };
            using Writes = std::vector<std::pair<std::vector<std::uint8_t>, bool>>;
            ok &= expect(writes_on(with_fetches.transport, 5) ==
                             Writes{{refusal(3, "standalone FETCH is only served for the catalog"), true}},
                         "window 0: a standalone media FETCH gets v0.4.28's exact REQUEST_ERROR and a FIN");
            ok &= expect(writes_on(with_fetches.transport, 9) ==
                             Writes{{refusal(5, "joining FETCH is only served for the catalog"), true}},
                         "window 0: a Joining media FETCH gets v0.4.28's exact REQUEST_ERROR and a FIN");
            const auto others = [](const MockTransport& transport) {
                std::vector<std::tuple<std::uint64_t, std::vector<std::uint8_t>, bool>> rest;
                for (const auto& write : transport.writes) {
                    if (write.stream_id != 5 && write.stream_id != 9) {
                        rest.emplace_back(write.stream_id, write.bytes, write.fin);
                    }
                }
                return rest;
            };
            const auto opened = [](const MockTransport& transport) {
                std::vector<std::uint64_t> ids;
                for (const auto& open : transport.opens) ids.push_back(open.stream_id);
                return ids;
            };
            ok &= expect(with_fetches.status.ok && without.status.ok && others(with_fetches.transport) == others(without.transport) &&
                             opened(with_fetches.transport) == opened(without.transport) &&
                             with_fetches.transport.object_write_attempts.size() ==
                                 without.transport.object_write_attempts.size() &&
                             with_fetches.transport.reset_calls == without.transport.reset_calls,
                         "window 0: the FETCHes change nothing else the session writes, opens, admits, or resets");
        }
        // Joining FETCH offsets on the relay's first SUBSCRIBE, with a window
        // of 2 Groups (Groups 1 to 3 kept; Joining Location {3,2}): relative 0,
        // 2 (the oldest kept Group), 3 (Group 0, evicted whole: End of Unknown
        // Range through {0,2}), and 4 (before Group 0), and absolute 2.
        {
            Run result;
            run(result, FetchRetention{.groups = 2}, {}, 4, 4, [&](std::size_t polls) {
                if (polls != 25) return;
                MockTransport& transport = result.transport;
                transport.reads[1].push_back(encode_subscribe_message(1, kTestTrackNamespace, "video", 1, draft));
                transport.reads[5].push_back(framed(0x16, {3, 0x2, 1, 0, 0}));
                transport.reads[9].push_back(framed(0x16, {5, 0x2, 1, 2, 0}));
                transport.reads[13].push_back(framed(0x16, {7, 0x2, 1, 3, 0}));
                transport.reads[17].push_back(framed(0x16, {9, 0x2, 1, 4, 0}));
                transport.reads[21].push_back(framed(0x16, {11, 0x3, 1, 2, 0}));
                for (const std::uint64_t stream : {1, 5, 9, 13, 17, 21}) transport.keep_open_streams.insert(stream);
            }, std::vector<std::uint8_t>{});
            const auto served = [&](std::uint64_t stream, std::uint64_t request_id,
                                    const std::vector<std::pair<std::size_t, std::size_t>>& at) {
                const auto [data, bytes, fin, lowest] = fetch_stream(result.transport, request_id);
                static_cast<void>(lowest);
                return fetch_ok_on(result.transport, stream, 3, 3) && data && fin && bytes == expected_stream(request_id, at);
            };
            ok &= expect(result.status.ok && served(5, 3, {{3, 0}, {3, 1}, {3, 2}}),
                         "Joining FETCH relative 0 serves the current Group up to the Joining Location");
            ok &= expect(served(9, 5, {{1, 0}, {1, 1}, {1, 2}, {2, 0}, {2, 1}, {2, 2}, {3, 0}, {3, 1}, {3, 2}}),
                         "Joining FETCH relative 2 serves from the oldest kept Group");
            const auto [evicted_data, evicted_bytes, evicted_fin, evicted_lowest] = fetch_stream(result.transport, 7);
            static_cast<void>(evicted_lowest);
            ok &= expect(!error_on(result.transport, 13) && fetch_ok_on(result.transport, 13, 3, 3) && evicted_data &&
                             evicted_fin &&
                             evicted_bytes == expected_stream(7,
                                                              {{1, 0}, {1, 1}, {1, 2}, {2, 0}, {2, 1}, {2, 2},
                                                               {3, 0}, {3, 1}, {3, 2}},
                                                              std::make_pair(std::uint64_t{0}, std::uint64_t{2})),
                         "Joining FETCH relative 3 starts in evicted Group 0: End of Unknown Range through {0,2}, "
                         "then Groups 1 to 3");
            ok &= expect(error_on(result.transport, 17) == std::optional<std::uint64_t>(0x11),
                         "Joining FETCH relative 4 starts before Group 0: INVALID_RANGE");
            ok &= expect(served(21, 11, {{2, 0}, {2, 1}, {2, 2}, {3, 0}, {3, 1}, {3, 2}}),
                         "Joining FETCH absolute 2 serves from Group 2");
        }
        // A cancel in the middle of a FETCH: two Objects are out, the third
        // waits for room, and the subscriber stops the request stream. The
        // data stream holds the header and two whole Objects, then both
        // streams are reset and no more of the FETCH is written.
        {
            Run result;
            std::size_t fetch_writes = 0;
            result.transport.on_try_write_object = [&](MockTransport&, const MockTransport::ObjectWriteEvent& event) {
                const bool fetch_write = event.options.transport_priority == 255;
                const bool room = !fetch_write || fetch_writes < 2;
                if (fetch_write && room) ++fetch_writes;
                return ObjectWriteResult{room ? ObjectWriteDisposition::kAccepted : ObjectWriteDisposition::kWouldBlock, {}};
            };
            std::optional<std::uint64_t> data_stream;
            std::size_t attempts_at_cancel = 0;
            const auto fetch_attempts = [&]() {
                return static_cast<std::size_t>(std::count_if(
                    result.transport.object_write_attempts.begin(), result.transport.object_write_attempts.end(),
                    [](const auto& event) { return event.options.transport_priority == 255; }));
            };
            run(result, FetchRetention{.groups = 2}, {{5, standalone_fetch(3, {2, 0, 3, 0})}}, 4, 4,
                [&](std::size_t polls) {
                    if (polls != 50) return;
                    data_stream = std::get<0>(fetch_stream(result.transport, 3));
                    result.transport.peer_stopped_media_streams.insert(5);
                    attempts_at_cancel = fetch_attempts();
                });
            std::vector<std::uint8_t> written;
            for (const auto& write : result.transport.writes) {
                if (data_stream && write.stream_id == *data_stream) written.insert(written.end(), write.bytes.begin(), write.bytes.end());
            }
            ok &= expect(result.status.ok && data_stream && written == expected_stream(3, {{2, 0}, {2, 1}}) &&
                             was_reset(result.transport, data_stream, 0x1) && was_reset(result.transport, 5, 0x1) &&
                             fetch_attempts() == attempts_at_cancel,
                         "a cancel after two Objects: two whole Objects out, both streams reset, no more writes");
        }
        // The publish ends while a FETCH waits for room: both of its streams
        // are reset with SESSION_CLOSED.
        {
            Run result;
            result.transport.on_try_write_object = [&](MockTransport&, const MockTransport::ObjectWriteEvent& event) {
                return ObjectWriteResult{event.options.transport_priority == 255 ? ObjectWriteDisposition::kWouldBlock
                                                                                : ObjectWriteDisposition::kAccepted,
                                         {}};
            };
            run(result, FetchRetention{.groups = 2}, {{5, standalone_fetch(3, {2, 0, 3, 0})}});
            const auto data_stream = std::get<0>(fetch_stream(result.transport, 3));
            ok &= expect(result.status.ok && data_stream && was_reset(result.transport, data_stream, 0x3) &&
                             was_reset(result.transport, 5, 0x3),
                         "a publish that ends during a FETCH resets both FETCH streams with SESSION_CLOSED");
        }
        // A track that ends gives its bytes back, but only once a FETCH being
        // answered from them is complete. max_bytes holds two Groups: with
        // "audio" gone, Groups 0 and 1 of "video" both fit; with it still
        // kept, Group 0 of "video", the oldest, would be evicted.
        for (const bool fetch_in_progress : {false, true}) {
            MockTransport transport;
            transport.reads[3].push_back(encode_server_setup_message({.draft = draft, .max_request_id = 100}));
            transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
            transport.reads[1].push_back(encode_subscribe_message(1, kTestTrackNamespace, "catalog", 1, draft));
            transport.reads[5].push_back(encode_subscribe_message(3, kTestTrackNamespace, "video", 1, draft));
            for (const std::uint64_t stream : {1, 5, 9, 13}) transport.keep_open_streams.insert(stream);
            bool room = false;
            transport.on_try_write_object = [&](MockTransport&, const MockTransport::ObjectWriteEvent& event) {
                return ObjectWriteResult{event.options.transport_priority == 255 && !room
                                             ? ObjectWriteDisposition::kWouldBlock
                                             : ObjectWriteDisposition::kAccepted,
                                         {}};
            };
            const auto group_of = [&](const char* track, std::size_t group, std::size_t id) {
                LiveObject object = media_object(group, id);
                object.track_name = track;
                return object;
            };
            // What the source does at each poll; nothing at the others.
            std::map<std::size_t, std::function<std::optional<LiveObject>()>> steps;
            steps[1] = [] { return LiveObject{.track_name = "catalog", .payload = {'C'}}; };
            for (std::size_t id = 0; id < 3; ++id) {
                steps[2 + id] = [&, id] { return group_of("video", 0, id); };
                steps[5 + id] = [&, id] { return group_of("audio", 0, id); };
                steps[40 + id] = [&, id] { return group_of("video", 1, id); };
            }
            if (fetch_in_progress) {
                steps[10] = [&]() -> std::optional<LiveObject> {
                    transport.reads[9].push_back(standalone_fetch(5, {0, 0, 0, 0}, "audio"));
                    return std::nullopt;
                };
            }
            steps[20] = [] { return LiveObject{.track_name = "audio", .ends_track = true}; };
            steps[30] = [&]() -> std::optional<LiveObject> {
                room = true;
                return std::nullopt;
            };
            steps[50] = [&]() -> std::optional<LiveObject> {
                transport.reads[13].push_back(standalone_fetch(7, {0, 0, 1, 0}));
                return std::nullopt;
            };
            std::size_t polls = 0;
            LiveObjectSource source{
                .tracks = {LiveTrack{.track_name = "catalog"}, LiveTrack{.track_name = "video"},
                           LiveTrack{.track_name = "audio"}},
                .next_object = [&]() -> std::optional<LiveObject> {
                    const auto step = steps.find(++polls);
                    return step == steps.end() ? std::nullopt : step->second();
                },
                .is_finished = [&]() { return polls > 100; },
                .catalog_mode = LiveCatalogMode::kSourceObject,
            };
            MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false,
                                std::chrono::seconds(1));
            session.set_fetch_retention(FetchRetention{.groups = 2, .max_bytes = 12});
            TransportStatus run_status = session.connect(endpoint, tls);
            if (run_status.ok) run_status = session.publish_live_objects(source, draft);
            const std::string label = fetch_in_progress ? "track ended during its FETCH: " : "track ended: ";
            ok &= expect(run_status.ok, label + "the session publishes: " + run_status.message);
            if (fetch_in_progress) {
                const auto [stream, bytes, fin, lowest] = fetch_stream(transport, 5);
                static_cast<void>(lowest);
                std::vector<std::uint8_t> written;
                for (const auto& write : transport.writes) {
                    if (stream && write.stream_id == *stream) {
                        written.insert(written.end(), write.bytes.begin(), write.bytes.end());
                    }
                }
                static_cast<void>(bytes);
                ok &= expect(stream && fin && written == expected_stream(5, {{0, 0}, {0, 1}, {0, 2}}) &&
                                 request_finished(transport, 9) &&
                                 std::none_of(transport.reset_calls.begin(), transport.reset_calls.end(),
                                              [&](const auto& call) { return call.first == 9 || call.first == *stream; }),
                             label + "the FETCH in progress is answered in full, without a reset");
            }
            const auto [stream, bytes, fin, lowest] = fetch_stream(transport, 7);
            static_cast<void>(lowest);
            ok &= expect(stream && fin &&
                             bytes == expected_stream(7, {{0, 0}, {0, 1}, {0, 2}, {1, 0}, {1, 1}, {1, 2}}),
                         label + "its bytes are free, so both Groups of the other track are kept");
        }
    }
    {
        // Draft 18 standalone FETCH of the catalog (section 10.12.1), as a relay
        // whose cached catalog expired sends it. The catalog object is moved to
        // {2, 0}, so a range can end before it. End is the last Object plus 1,
        // and an End Object of 0 asks for the whole End Group.
        constexpr DraftVersion draft = DraftVersion::kDraft18;
        const auto framed = [](std::uint8_t type, const std::vector<std::uint8_t>& body) {
            std::vector<std::uint8_t> message{type, static_cast<std::uint8_t>(body.size() >> 8),
                                              static_cast<std::uint8_t>(body.size() & 0xff)};
            message.insert(message.end(), body.begin(), body.end());
            return message;
        };
        std::vector<std::uint8_t> ns_field{1, static_cast<std::uint8_t>(kTestTrackNamespace.size())};
        ns_field.insert(ns_field.end(), kTestTrackNamespace.begin(), kTestTrackNamespace.end());
        const std::vector<std::uint8_t> other_ns{1, 5, 'o', 't', 'h', 'e', 'r'};
        const auto catalog_fetch = [&](std::uint8_t request_id, const std::vector<std::uint8_t>& ns,
                                       std::vector<std::uint8_t> range) {
            std::vector<std::uint8_t> body{request_id, 1};
            body.insert(body.end(), ns.begin(), ns.end());
            body.insert(body.end(), {7, 'c', 'a', 't', 'a', 'l', 'o', 'g'});
            body.insert(body.end(), range.begin(), range.end());
            body.push_back(0);
            return framed(0x16, body);
        };
        struct Case {
            std::uint64_t stream;
            std::uint8_t request_id;
            bool other_namespace;
            std::vector<std::uint8_t> range;  // Start group, object; End group, object
            std::optional<std::uint64_t> error;  // nullopt: served
            const char* label;
        };
        const std::vector<Case> cases{
            {5, 3, false, {0, 0, 2, 0}, std::nullopt, "End {2, 0}, the whole catalog group, is served"},
            {9, 5, false, {0, 0, 2, 1}, std::nullopt, "End {2, 1}, just past the catalog object, is served"},
            {13, 7, false, {2, 0, 9, 0}, std::nullopt, "a range past the Largest Object is served"},
            {17, 9, false, {0, 0, 1, 0}, 0x3, "End {1, 0}, before the catalog group, gets NOT_SUPPORTED"},
            {21, 11, false, {0, 0, 1, 7}, 0x3, "End {1, 7}, before the catalog object, gets NOT_SUPPORTED"},
            {25, 13, false, {2, 1, 3, 0}, 0x11, "Start {2, 1}, past the catalog object, gets INVALID_RANGE"},
            {29, 15, false, {3, 0, 4, 0}, 0x11, "Start {3, 0}, past the catalog group, gets INVALID_RANGE"},
            {33, 17, true, {0, 0, 2, 0}, 0x3, "a catalog in another namespace gets NOT_SUPPORTED"},
            // Edges, so that a > / >= slip in either bound fails.
            {37, 19, false, {2, 0, 3, 0}, std::nullopt, "Start {2, 0}, exactly at the catalog object, is served"},
            {41, 21, false, {2, 0, 2, 0}, std::nullopt, "Start {2, 0} with End {2, 0}, the whole group, is served"},
            {49, 25, false, {2, 0, 1, 0}, 0x11, "Start {2, 0} after End {1, 0} gets INVALID_RANGE"},
            {53, 27, false, {1, 3, 1, 3}, 0x11, "Start {1, 3} at End {1, 3}, an empty range, gets INVALID_RANGE"},
            {57, 29, true, {2, 0, 1, 0}, 0x3, "an inverted range in another namespace still gets NOT_SUPPORTED"},
        };

        PublishPlan plan = make_span_backed_plan(draft);
        for (auto& object : plan.objects) {
            if (object.track_name == "catalog") object.group_id = 2;
        }
        MockTransport transport;
        transport.reads[3].push_back(encode_server_setup_message({.draft = draft, .max_request_id = 100}));
        transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
        transport.reads[1].push_back(encode_subscribe_message(1, kTestTrackNamespace, "catalog", 1, draft));
        transport.keep_open_streams.insert(1);
        for (const Case& c : cases) {
            transport.reads[c.stream].push_back(catalog_fetch(c.request_id, c.other_namespace ? other_ns : ns_field, c.range));
            transport.keep_open_streams.insert(c.stream);
        }
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "D18 standalone catalog FETCH session connects");
        static_cast<void>(session.publish(materialize_publish_plan(plan, source_bytes)));

        for (const Case& c : cases) {
            std::optional<std::uint64_t> error;
            bool fetch_ok = false;
            for (const auto& write : transport.writes) {
                if (write.stream_id != c.stream || !write.fin) continue;
                openmoq::publisher::transport::RequestError request_error;
                if (openmoq::publisher::transport::decode_request_error(write.bytes, draft, request_error)) {
                    error = request_error.error_code;
                }
                fetch_ok = fetch_ok || message_type(write.bytes) == 0x18;
            }
            ok &= expect(c.error ? error == c.error : (fetch_ok && !error), std::string("D18 standalone catalog FETCH: ") + c.label);
        }
        const auto served = std::count_if(cases.begin(), cases.end(), [](const Case& c) { return !c.error; });
        ok &= expect(std::count_if(transport.writes.begin(), transport.writes.end(), [](const auto& write) {
                         return (write.stream_id & 0x3) == 0x2 && write.fin && message_type(write.bytes) == 0x05;
                     }) == served,
                     "D18 each served standalone catalog FETCH sends the catalog object on its own FETCH_HEADER stream");
    }

    // Draft 18 section 6.2 (drafts 22 and 23 section 4.1): a publisher MAY send
    // PUBLISH_NAMESPACE to any subscriber, as moq-relay does unasked. This
    // publisher refuses it with REQUEST_ERROR and keeps the session; a malformed
    // one still closes it (the draft-23 MALFORMED_MESSAGE case above).
    for (const DraftVersion draft : {DraftVersion::kDraft18, DraftVersion::kDraft22, DraftVersion::kDraft23}) {
        // PUBLISH_NAMESPACE written byte by byte from the draft figures (draft 18
        // Figure 17, drafts 22 and 23 Figure 18): Type 0x6, Length 9, Request ID,
        // a one-field Track Namespace of five bytes, no parameters. Length is 16
        // bits in drafts 18 and 22 and a vi64 (one byte here) in draft 23.
        const auto publish_namespace = [&](std::uint8_t request_id, const char (&name)[6]) {
            std::vector<std::uint8_t> message{0x06};
            if (draft == DraftVersion::kDraft23) {
                message.push_back(0x09);
            } else {
                message.insert(message.end(), {0x00, 0x09});
            }
            message.insert(message.end(), {request_id, 0x01, 0x05});
            message.insert(message.end(), name, name + 5);
            message.push_back(0x00);
            return message;
        };
        const std::string label = openmoq::publisher::to_string(draft);
        MockTransport transport;
        transport.reads[3].push_back(encode_server_setup_message({.draft = draft, .max_request_id = 100}));
        transport.keep_open_streams.insert(3);
        transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
        // Two relay announcements: the second shows the session survived the first.
        transport.reads[1].push_back(publish_namespace(1, "other"));
        transport.reads[5].push_back(publish_namespace(3, "third"));
        transport.keep_open_streams.insert(1);
        transport.keep_open_streams.insert(5);
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, label + " PUBLISH_NAMESPACE from the peer connects");
        static_cast<void>(session.publish(materialize_publish_plan(make_span_backed_plan(draft), source_bytes)));
        const auto refused_on = [&](std::uint64_t stream) {
            return std::any_of(transport.writes.begin(), transport.writes.end(), [&](const auto& write) {
                openmoq::publisher::transport::RequestError error;
                return write.stream_id == stream && write.fin &&
                       openmoq::publisher::transport::decode_request_error(write.bytes, draft, error) &&
                       error.error_code == 0x3;
            });
        };
        ok &= expect(refused_on(1), label + " PUBLISH_NAMESPACE from the peer gets REQUEST_ERROR NOT_SUPPORTED");
        ok &= expect(refused_on(5), label + " a second PUBLISH_NAMESPACE is answered too");
        ok &= expect(transport.last_close_code == 0,
                     label + " PUBLISH_NAMESPACE from the peer does not close the session, saw " +
                         std::to_string(transport.last_close_code));
    }

    {
        // Draft 16 section 4: a limited endpoint answers FETCH and TRACK_STATUS
        // with NOT_SUPPORTED instead of ignoring them.
        constexpr DraftVersion draft = DraftVersion::kDraft16;
        MockTransport transport;
        transport.reads[0].push_back(encode_server_setup_message({.draft = draft, .max_request_id = 8}));
        transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
        std::vector<std::uint8_t> requests{0x0d, 0, 2, 1, 0,   // TRACK_STATUS, Request ID 1
                                           0x16, 0, 2, 3, 0};  // FETCH, Request ID 3
        append_bytes(requests, encode_subscribe_message(5, kTestTrackNamespace, "catalog", 1, draft));
        transport.reads[0].push_back(requests);
        MoqtSession session(transport, std::string(kTestTrackNamespace));
        ok &= expect(session.connect(endpoint, tls).ok, "D16 unsupported request session connects");
        static_cast<void>(session.publish(
            materialize_publish_plan(make_span_backed_plan(draft), source_bytes)));
        std::size_t not_supported = 0;
        for (const auto& write : transport.writes) {
            openmoq::publisher::transport::RequestError error;
            if (write.stream_id == 0 &&
                openmoq::publisher::transport::decode_request_error(write.bytes, draft, error) &&
                error.error_code == 0x3) {
                ++not_supported;
            }
        }
        ok &= expect(not_supported == 2, "D16 TRACK_STATUS and FETCH each get NOT_SUPPORTED");
    }

    if (std::getenv("OPENMOQ_D22_ONLY") != nullptr) return ok ? 0 : 1;
    std::string authority;
    std::string path;
    std::uint64_t max_request_id = 1;

    {
        // Draft-21 LOCATION_FILTER {StartGroup=1, StartObject=0, EndGroupDelta=0,
        // EndObject=1} is inclusive of {1,1} and excludes later objects.
        MockTransport transport;
        transport.keep_open_streams.insert(1);
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft21, 0));
        transport.reads[1].push_back(encode_subscribe_message(
            1, kTestTrackNamespace, "events", 1, DraftVersion::kDraft21,
            0, 0, 128, 0, 1, 0, 0x04, 1, std::size_t{1}));
        PublishPlan plan = make_scheduling_plan({
            {.track_name = "events", .group_id = 1, .subgroup_id = 0, .object_id = 0, .marker = 'A'},
            {.track_name = "events", .group_id = 1, .subgroup_id = 0, .object_id = 1, .marker = 'B'},
            {.track_name = "events", .group_id = 1, .subgroup_id = 0, .object_id = 2, .marker = 'C'},
            {.track_name = "events", .group_id = 2, .subgroup_id = 0, .object_id = 0, .marker = 'D'},
        });
        plan.draft = openmoq::publisher::draft_profile(DraftVersion::kDraft21);
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "expected draft-21 end-object session connect to succeed");
        const TransportStatus end_object_status = session.publish(plan);
        ok &= expect(end_object_status.ok, "expected draft-21 end-object publish to succeed: " + end_object_status.message);
        std::string markers;
        for (const auto& attempt : transport.object_write_attempts) {
            if (!attempt.bytes.empty()) {
                markers.push_back(static_cast<char>(attempt.bytes.back()));
            }
        }
        ok &= expect(markers == "AB",
                     "expected draft-21 LOCATION_FILTER EndObject to stop delivery after {1,1}, got '" + markers + "'");
    }

    for (int property_case = 0; property_case < 4; ++property_case) {
        MockTransport transport;
        transport.keep_open_streams.insert(1);
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        transport.reads[1].push_back(encode_subscribe_message(91, kTestTrackNamespace, "vide_1", 1, DraftVersion::kDraft18));
        auto plan = make_multi_object_subgroup_plan();
        plan.draft = openmoq::publisher::draft_profile(DraftVersion::kDraft18);
        plan.objects[1].properties = {{8, std::uint64_t{1000}}, {16, std::uint64_t{42}}};
        if (property_case == 1) {
            plan.objects[1].properties.clear();
            plan.objects[2].properties = {{16, std::uint64_t{43}}};
        } else if (property_case == 2) {
            plan.objects[1].properties = {{9, std::uint64_t{1}}};
        } else if (property_case == 3) {
            plan.objects[1].properties.clear();
        }
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        auto property_status = session.connect(endpoint, tls);
        if (property_status.ok) property_status = session.publish(plan);
        ok &= expect(property_status.ok == (property_case == 0 || property_case == 3), "property stream validation status");
        std::vector<std::vector<std::uint8_t>> data;
        std::set<std::uint64_t> data_streams;
        for (const auto& write : transport.writes) {
            if (is_data_stream_write(write)) data_streams.insert(write.stream_id);
            if (data_streams.contains(write.stream_id) && !write.bytes.empty()) data.push_back(write.bytes);
        }
        if (property_case == 0 || property_case == 3) {
            ok &= expect(data.size() == 3, "three captured objects in property subgroup");
            if (data.size() == 3) {
                ok &= expect(data[0][0] == (property_case == 0 ? 0x79 : 0x78), "captured subgroup property mode");
                const std::vector<std::uint8_t> expected = property_case == 0
                    ? std::vector<std::uint8_t>{0, 0, 2, 'V', '1'}
                    : std::vector<std::uint8_t>{0, 2, 'V', '1'};
                ok &= expect(data[1] == expected, "captured empty property object or unchanged baseline");
                if (property_case == 0) {
                    const std::vector<std::uint8_t> suffix{0, 5, 8, 0x83, 0xe8, 8, 42, 2, 'V', '0'};
                    ok &= expect(data[0].size() >= suffix.size() && std::equal(suffix.begin(), suffix.end(), data[0].end() - suffix.size()), "captured LOC property golden object");
                }
            }
        } else {
            ok &= expect(data.size() == (property_case == 1 ? 1 : 0), "invalid properties are rejected before writing object");
        }
    }

    ok &= expect(
        openmoq::publisher::transport::priority_scheduler_internal::
            object_transport_priority_for_testing(0, 0) == 2,
        "expected the highest object tuple to start after control and request classes");
    ok &= expect(
        openmoq::publisher::transport::priority_scheduler_internal::
            object_transport_priority_for_testing(255, 255) == 255,
        "expected the lowest object tuple to saturate without uint8 overflow");
    ok &= expect(
        openmoq::publisher::transport::priority_scheduler_internal::
            object_transport_priority_for_testing(42, 0) <
            openmoq::publisher::transport::priority_scheduler_internal::
                object_transport_priority_for_testing(42, 255),
        "expected transport mapping to retain publisher priority where one class permits it");
    ok &= expect(
        openmoq::publisher::transport::priority_scheduler_internal::
            object_transport_priority_for_testing(42, 255) <=
            openmoq::publisher::transport::priority_scheduler_internal::
                object_transport_priority_for_testing(43, 0),
        "expected transport mapping to preserve subscriber-priority precedence");

    for (const DraftVersion draft :
         {DraftVersion::kDraft16, DraftVersion::kDraft18, DraftVersion::kDraft21, DraftVersion::kDraft22}) {
        MockTransport transport;
        transport.state_ = ConnectionState::kConnected;
        transport.on_try_write_object =
            [](MockTransport&,
               const MockTransport::ObjectWriteEvent& event) {
                if (!event.bytes.empty() &&
                    (event.bytes.back() == 'A' ||
                     event.bytes.back() == 'B')) {
                    return ObjectWriteResult{
                        ObjectWriteDisposition::kAccepted, {}};
                }
                return ObjectWriteResult{
                    ObjectWriteDisposition::kWouldBlock,
                    "stalled live SRT transport"};
            };
        std::size_t control_poll_count = 0;
        const TransportStatus stalled_status =
            openmoq::publisher::transport::live_srt_internal::
                exercise_live_srt_publish_flow_for_testing(
                    transport,
                    draft,
                    &control_poll_count,
                    true,
                    0,
                    128,
                    std::chrono::steady_clock::now);
        const std::uint64_t expected_reset_code =
            draft == DraftVersion::kDraft16 ? 0x01 : 0x05;
        ok &= expect(!stalled_status.ok &&
                         stalled_status.message ==
                             "live SRT resource limit exceeded: source is too far behind and no decodable keyframe boundary exists within 16 MiB/2 s",
                     "expected stalled built-in SRT admission to surface its stable resource diagnostic");
        ok &= expect(control_poll_count == 1 &&
                         transport.object_write_attempts.size() == 3 &&
                         std::count_if(
                             transport.object_write_attempts.begin(),
                             transport.object_write_attempts.end(),
                             [](const MockTransport::ObjectWriteEvent& event) {
                                 return event.fin;
                             }) == 1,
                     "expected terminal SRT overflow to stop after one nonblocking subgroup FIN attempt");
        ok &= expect(transport.reset_calls ==
                         std::vector<std::pair<std::uint64_t,
                                               std::uint64_t>>{
                             {2, expected_reset_code},
                             {6, expected_reset_code}},
                     "expected terminal SRT overflow to cancel every affected open subgroup");
        const auto expected_done =
            openmoq::publisher::transport::encode_publish_done_message(
                draft,
                1,
                2,
                draft == DraftVersion::kDraft16 ? 0x06 : 0x05,
                "subscriber exceeded publisher resource limit");
        const std::uint64_t response_stream_id =
            draft == DraftVersion::kDraft16 ? 0 : 5;
        ok &= expect(std::count_if(
                         transport.writes.begin(),
                         transport.writes.end(),
                         [&](const MockTransport::WriteEvent& write) {
                             return write.stream_id == response_stream_id &&
                                    write.bytes == expected_done &&
                                    write.fin ==
                                        (draft18_family(draft)) &&
                                    write.reset_count_before_write == 2;
                         }) == 1,
                     "expected draft-specific TOO_FAR_BEHIND PUBLISH_DONE after every SRT subgroup reset");
    }

    for (const DraftVersion draft :
         {DraftVersion::kDraft16, DraftVersion::kDraft18, DraftVersion::kDraft21, DraftVersion::kDraft22}) {
        MockTransport transport;
        transport.state_ = ConnectionState::kConnected;
        transport.failing_reset_streams.insert(2);
        transport.on_try_write_object =
            [](MockTransport&,
               const MockTransport::ObjectWriteEvent& event) {
                if (!event.bytes.empty() &&
                    (event.bytes.back() == 'A' ||
                     event.bytes.back() == 'B')) {
                    return ObjectWriteResult{
                        ObjectWriteDisposition::kAccepted, {}};
                }
                return ObjectWriteResult{
                    ObjectWriteDisposition::kWouldBlock,
                    "stalled live SRT transport"};
            };
        std::size_t control_poll_count = 0;
        const TransportStatus stalled_status =
            openmoq::publisher::transport::live_srt_internal::
                exercise_live_srt_publish_flow_for_testing(
                    transport,
                    draft,
                    &control_poll_count,
                    true,
                    0,
                    128,
                    std::chrono::steady_clock::now);
        const std::uint64_t expected_reset_code =
            draft == DraftVersion::kDraft16 ? 0x01 : 0x05;
        const auto forbidden_done =
            openmoq::publisher::transport::encode_publish_done_message(
                draft,
                1,
                2,
                draft == DraftVersion::kDraft16 ? 0x06 : 0x05,
                "subscriber exceeded publisher resource limit");
        ok &= expect(
            !stalled_status.ok &&
                stalled_status.message ==
                    "live SRT resource limit exceeded: source is too far behind and no decodable keyframe boundary exists within 16 MiB/2 s",
            "expected a reset failure to preserve the stable SRT resource diagnostic");
        ok &= expect(
            transport.reset_calls ==
                std::vector<std::pair<std::uint64_t, std::uint64_t>>{
                    {2, expected_reset_code}, {6, expected_reset_code}},
            "expected resource termination to attempt every subgroup reset after one fails");
        ok &= expect(
            std::none_of(
                transport.writes.begin(),
                transport.writes.end(),
                [&](const MockTransport::WriteEvent& write) {
                    return write.bytes == forbidden_done;
                }),
            "expected resource termination to suppress PUBLISH_DONE when any subgroup reset fails");
    }

    for (const auto& update :
         {encode_request_update_message(
              DraftVersion::kDraft16, 3, 0, 0x10, 1),
          encode_request_update_filter_message(
              DraftVersion::kDraft16, 3, 1, 0x03, 2, 0)}) {
        MockTransport transport;
        transport.state_ = ConnectionState::kConnected;
        transport.keep_open_streams.insert(0);
        transport.reads[0].push_back(update);
        transport.on_try_write_object =
            [](MockTransport& current,
               const MockTransport::ObjectWriteEvent&) {
                if (current.object_write_attempts.size() > 1) {
                    return ObjectWriteResult{
                        ObjectWriteDisposition::kFailed,
                        "bounded stalled SRT update-release test"};
                }
                return ObjectWriteResult{
                    ObjectWriteDisposition::kWouldBlock,
                    "release retained SRT object by update"};
            };
        std::size_t control_poll_count = 0;
        status = openmoq::publisher::transport::live_srt_internal::
            exercise_live_srt_publish_flow_for_testing(
                transport,
                DraftVersion::kDraft16,
                &control_poll_count,
                false,
                100,
                1,
                std::chrono::steady_clock::now);
        const auto request_ok =
            openmoq::publisher::transport::encode_request_ok_message(
                DraftVersion::kDraft16, 3);
        ok &= expect(status.ok && control_poll_count == 1 &&
                         transport.object_write_attempts.size() == 1,
                     "expected stalled draft-16 SRT object to be released by Forward/filter update");
        ok &= expect(std::count_if(
                         transport.writes.begin(),
                         transport.writes.end(),
                         [&](const MockTransport::WriteEvent& write) {
                             return write.stream_id == 0 &&
                                    write.bytes == request_ok;
                         }) == 1,
                     "expected stalled draft-16 polling to nonblocking-read and acknowledge REQUEST_UPDATE");
    }

    {
        using Clock = std::chrono::steady_clock;
        Clock::time_point now{};
        MockTransport transport;
        transport.state_ = ConnectionState::kConnected;
        transport.keep_open_streams.insert(0);
        std::vector<std::uint8_t> updates = encode_request_update_message(
            DraftVersion::kDraft16, 3, 100, 0x02, 1);
        append_bytes(
            updates,
            encode_request_update_message(
                DraftVersion::kDraft16, 5, 200, 0x20, 1));
        transport.reads[0].push_back(std::move(updates));
        transport.on_try_write_object =
            [&now](MockTransport& current,
                   const MockTransport::ObjectWriteEvent&) {
                if (current.object_write_attempts.size() == 1) {
                    now += std::chrono::milliseconds(10);
                    return ObjectWriteResult{
                        ObjectWriteDisposition::kWouldBlock,
                        "refresh retained SRT scheduling options"};
                }
                return ObjectWriteResult{
                    ObjectWriteDisposition::kAccepted, {}};
            };
        std::size_t control_poll_count = 0;
        status = openmoq::publisher::transport::live_srt_internal::
            exercise_live_srt_publish_flow_for_testing(
                transport,
                DraftVersion::kDraft16,
                &control_poll_count,
                false,
                5,
                1,
                [&now]() { return now; });
        ok &= expect(status.ok && control_poll_count == 1 &&
                         transport.object_write_attempts.size() == 2,
                     "expected stalled SRT admission to retry after timeout/priority REQUEST_UPDATE");
        if (transport.object_write_attempts.size() == 2) {
            const auto& first = transport.object_write_attempts[0];
            const auto& second = transport.object_write_attempts[1];
            ok &= expect(
                first.stream_id == second.stream_id &&
                    first.bytes == second.bytes &&
                    first.options.object_deadline ==
                        Clock::time_point{} + std::chrono::milliseconds(5) &&
                    second.options.object_deadline ==
                        Clock::time_point{} + std::chrono::milliseconds(100) &&
                    first.options.transport_priority <
                        second.options.transport_priority,
                "expected stalled SRT update to refresh only deadline/priority while preserving bytes and stream");
        }
    }

    {
        using Clock = std::chrono::steady_clock;
        Clock::time_point now =
            Clock::time_point{} + std::chrono::milliseconds(1);
        MockTransport transport;
        transport.state_ = ConnectionState::kConnected;
        transport.on_try_write_object =
            [](MockTransport&,
               const MockTransport::ObjectWriteEvent&) {
                return ObjectWriteResult{
                    ObjectWriteDisposition::kAccepted, {}};
            };
        const TransportStatus queue_wait_status =
            openmoq::publisher::transport::live_srt_internal::
                exercise_live_srt_publish_flow_for_testing(
                    transport,
                    DraftVersion::kDraft16,
                    nullptr,
                    false,
                    5,
                    1,
                    [&now]() { return now; },
                    [&now]() {
                        now = Clock::time_point{} +
                              std::chrono::milliseconds(10);
                    });
        ok &= expect(
            queue_wait_status.ok &&
                transport.object_write_attempts.empty(),
            "expected live SRT queue wait to consume the immutable object deadline before transport admission");
    }

    {
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            1, kTestTrackNamespace, "publisher-low", 1,
            DraftVersion::kDraft16, 0, 0, 20, 1));
        transport.reads[0].push_back(encode_subscribe_message(
            3, kTestTrackNamespace, "publisher-high", 1,
            DraftVersion::kDraft16, 0, 0, 20, 1));
        const PublishPlan plan = make_scheduling_plan({
            {.track_name = "publisher-low", .group_id = 1,
             .subgroup_id = 0, .object_id = 0, .marker = 'A'},
            {.track_name = "publisher-high", .group_id = 9,
             .subgroup_id = 2, .object_id = 4, .marker = 'P'},
        });
        openmoq::publisher::transport::priority_scheduler_internal::
            clear_publisher_priorities_for_testing();
        openmoq::publisher::transport::priority_scheduler_internal::
            set_publisher_priority_for_testing(1, 201);
        openmoq::publisher::transport::priority_scheduler_internal::
            set_publisher_priority_for_testing(3, 7);

        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected publisher-priority session connect to succeed");
        status = session.publish(plan);
        openmoq::publisher::transport::priority_scheduler_internal::
            clear_publisher_priorities_for_testing();
        ok &= expect(status.ok, "expected publisher-priority publish to succeed");
        ok &= expect(transport.reliable_stream_priorities ==
                         std::vector<std::pair<std::uint64_t, std::uint8_t>>{{0, 0}},
                     "expected draft-16 session to explicitly assign its control stream class 0");
        const std::map<std::uint8_t, ScheduledObjectIdentity> identities{
            {'A', {1, 1, 0, 0}},
            {'P', {3, 9, 2, 4}},
        };
        ok &= expect(
            scheduled_identities(transport.object_write_attempts, identities) ==
                std::vector<ScheduledObjectIdentity>({{3, 9, 2, 4},
                                                      {1, 1, 0, 0}}),
            "expected production scheduler request 3/group 9/subgroup 2/object 4 to win by publisher priority");
    }

    {
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            1, kTestTrackNamespace, "low", 1, DraftVersion::kDraft16,
            0, 0, 200, 1));
        transport.reads[0].push_back(encode_subscribe_message(
            3, kTestTrackNamespace, "high", 1, DraftVersion::kDraft16,
            0, 0, 7, 1));
        const PublishPlan plan = make_scheduling_plan({
            {.track_name = "low", .group_id = 1, .subgroup_id = 0,
             .object_id = 0, .media_time_us = 0, .marker = 'L'},
            {.track_name = "high", .group_id = 9, .subgroup_id = 0,
             .object_id = 0, .media_time_us = 9000, .marker = 'H'},
        });

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            false,
                            std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected subscriber-priority session connect to succeed");
        status = session.publish(plan);
        ok &= expect(status.ok, "expected subscriber-priority publish to succeed");
        const std::map<std::uint8_t, ScheduledObjectIdentity> identities{
            {'L', {1, 1, 0, 0}},
            {'H', {3, 9, 0, 0}},
        };
        ok &= expect(
            scheduled_identities(transport.writes, identities) ==
                std::vector<ScheduledObjectIdentity>({{3, 9, 0, 0},
                                                      {1, 1, 0, 0}}),
            "expected literal request 3/group 9 before request 1/group 1 by subscriber priority");
    }

    {
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            1, kTestTrackNamespace, "events", 1, DraftVersion::kDraft16,
            0, 0, 20, 1));
        const PublishPlan plan = make_scheduling_plan({
            {.track_name = "events", .group_id = 9, .subgroup_id = 0,
             .object_id = 0, .media_time_us = 0, .marker = 'N'},
            {.track_name = "events", .group_id = 2, .subgroup_id = 0,
             .object_id = 0, .media_time_us = 9000, .marker = 'A'},
        });

        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected ascending-order session connect to succeed");
        status = session.publish(plan);
        ok &= expect(status.ok, "expected ascending-order publish to succeed");
        const std::map<std::uint8_t, ScheduledObjectIdentity> identities{
            {'N', {1, 9, 0, 0}},
            {'A', {1, 2, 0, 0}},
        };
        ok &= expect(
            scheduled_identities(transport.writes, identities) ==
                std::vector<ScheduledObjectIdentity>({{1, 2, 0, 0},
                                                      {1, 9, 0, 0}}),
            "expected ascending request 1 to write literal group 2 before group 9");
    }

    {
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            1, kTestTrackNamespace, "events", 1, DraftVersion::kDraft16,
            0, 0, 20, 2));
        const PublishPlan plan = make_scheduling_plan({
            {.track_name = "events", .group_id = 2, .subgroup_id = 0,
             .object_id = 0, .media_time_us = 0, .marker = 'A'},
            {.track_name = "events", .group_id = 9, .subgroup_id = 0,
             .object_id = 0, .media_time_us = 9000, .marker = 'D'},
        });

        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected descending-order session connect to succeed");
        status = session.publish(plan);
        ok &= expect(status.ok, "expected descending-order publish to succeed");
        const std::map<std::uint8_t, ScheduledObjectIdentity> identities{
            {'A', {1, 2, 0, 0}},
            {'D', {1, 9, 0, 0}},
        };
        ok &= expect(
            scheduled_identities(transport.writes, identities) ==
                std::vector<ScheduledObjectIdentity>({{1, 9, 0, 0},
                                                      {1, 2, 0, 0}}),
            "expected descending request 1 to write literal group 9 before group 2");
    }

    {
        // Reproduces the audio-starvation-behind-a-dense-video-track scenario
        // (moqxr PR fixing red5-moq-relay bug report): a fast, equal-priority
        // "video" track with ten evenly spaced objects (media_time 0..900),
        // and a "audio" track with a single object sitting between video's
        // 4th and 5th object (media_time 450). With real-deadline tie-break,
        // "audio" must be served exactly where its deadline falls in the
        // interleave, not only after every video object has drained.
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            1, kTestTrackNamespace, "video", 1, DraftVersion::kDraft16,
            0, 0, 128, 1));
        transport.reads[0].push_back(encode_subscribe_message(
            3, kTestTrackNamespace, "audio", 1, DraftVersion::kDraft16,
            0, 0, 128, 1));
        std::vector<SchedulingObjectSpec> specs;
        for (int i = 0; i < 10; ++i) {
            specs.push_back({.track_name = "video",
                             .group_id = 0,
                             .subgroup_id = 0,
                             .object_id = static_cast<std::size_t>(i),
                             .media_time_us = static_cast<std::uint64_t>(i * 100),
                             .marker = static_cast<std::uint8_t>('0' + i)});
        }
        specs.push_back({.track_name = "audio",
                         .group_id = 0,
                         .subgroup_id = 0,
                         .object_id = 0,
                         .media_time_us = 450,
                         .marker = 'A'});
        const PublishPlan plan = make_scheduling_plan(specs);

        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected cross-track deadline session connect to succeed");
        status = session.publish(plan);
        ok &= expect(status.ok, "expected cross-track deadline publish to succeed");

        std::vector<std::uint8_t> markers;
        for (const auto& write : transport.writes) {
            if (write.stream_id == 0 || write.bytes.empty()) {
                continue;
            }
            const std::uint8_t marker = write.bytes.back();
            if ((marker >= '0' && marker <= '9') || marker == 'A') {
                markers.push_back(marker);
            }
        }
        const auto audio_it = std::find(markers.begin(), markers.end(), 'A');
        ok &= expect(audio_it != markers.end(),
                     "expected cross-track audio object to be served");
        const auto position = std::distance(markers.begin(), audio_it);
        ok &= expect(position == 5,
                     "expected audio (deadline 450) to interleave between video objects "
                     "4 (400) and 5 (500), not after the whole video backlog drains");
    }

    {
        // Paced publish with a higher-priority audio track (subscriber priority 0)
        // and a lower-priority video track. The scheduler must not sleep on a
        // not-yet-due audio object while a video object is already due: video
        // object '0' (50 ms) is due long before audio object 'E' (400 ms).
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            1, kTestTrackNamespace, "video", 1, DraftVersion::kDraft16, 0, 0, 128, 1));
        transport.reads[0].push_back(encode_subscribe_message(
            3, kTestTrackNamespace, "audio", 1, DraftVersion::kDraft16, 0, 0, 0, 1));
        std::vector<SchedulingObjectSpec> specs;
        for (int i = 0; i < 4; ++i) {
            specs.push_back({.track_name = "video", .group_id = 0, .subgroup_id = 0,
                             .object_id = static_cast<std::size_t>(i),
                             .media_time_us = static_cast<std::uint64_t>(50000 + i * 100000),
                             .marker = static_cast<std::uint8_t>('0' + i)});
        }
        for (int i = 0; i < 5; ++i) {
            specs.push_back({.track_name = "audio", .group_id = 0, .subgroup_id = 0,
                             .object_id = static_cast<std::size_t>(i),
                             .media_time_us = static_cast<std::uint64_t>(i * 100000),
                             .marker = static_cast<std::uint8_t>('A' + i)});
        }
        const PublishPlan plan = make_scheduling_plan(specs);
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, /*paced=*/true);
        ok &= expect(session.connect(endpoint, tls).ok, "expected paced priority session connect to succeed");
        status = session.publish(plan);
        ok &= expect(status.ok, "expected paced priority publish to succeed");

        std::vector<std::uint8_t> markers;
        for (const auto& write : transport.writes) {
            if (write.stream_id == 0 || write.bytes.empty()) {
                continue;
            }
            const std::uint8_t marker = write.bytes.back();
            if ((marker >= '0' && marker <= '3') || (marker >= 'A' && marker <= 'E')) {
                markers.push_back(marker);
            }
        }
        const auto video_first = std::find(markers.begin(), markers.end(), '0');
        const auto audio_last = std::find(markers.begin(), markers.end(), 'E');
        ok &= expect(video_first != markers.end() && audio_last != markers.end(),
                     "expected paced priority test to serve both tracks");
        ok &= expect(video_first < audio_last,
                     "expected a due lower-priority video object to be served before the last, "
                     "not-yet-due higher-priority audio object (no head-of-line blocking in paced mode)");
    }

    {
        // Growing-timeline objects are paced with the media they describe, never
        // sent before the media object they list, and plain metadata is unaffected.
        const auto run_timeline_case = [&](std::uint8_t timeline_priority, bool timeline_paced, bool paced_publish) {
            MockTransport transport;
            queue_draft16_scheduling_prefix(transport);
            transport.reads[0].push_back(encode_subscribe_message(
                1, kTestTrackNamespace, "video", 1, DraftVersion::kDraft16, 0, 0, 128, 1));
            transport.reads[0].push_back(encode_subscribe_message(
                3, kTestTrackNamespace, "timeline", 1, DraftVersion::kDraft16, 0, 0, timeline_priority, 1));
            std::vector<SchedulingObjectSpec> specs;
            for (int i = 0; i < 3; ++i) {
                specs.push_back({.track_name = "video", .group_id = 0, .subgroup_id = 0,
                                 .object_id = static_cast<std::size_t>(i),
                                 .media_time_us = static_cast<std::uint64_t>(i * 100000),
                                 .marker = static_cast<std::uint8_t>('0' + i)});
            }
            specs.push_back({.track_name = "timeline", .group_id = 0, .subgroup_id = 0, .object_id = 0,
                             .media_time_us = 200000, .marker = 'T', .metadata = true,
                             .pace_with_media = timeline_paced, .after_object_indices = {2}});
            const PublishPlan plan = make_scheduling_plan(specs);
            MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, paced_publish);
            ok &= expect(session.connect(endpoint, tls).ok, "expected timeline session connect to succeed");
            status = session.publish(plan);
            ok &= expect(status.ok, "expected timeline publish to succeed");
            std::vector<std::uint8_t> markers;
            for (const auto& write : transport.writes) {
                if (write.stream_id == 0 || write.bytes.empty()) {
                    continue;
                }
                const std::uint8_t marker = write.bytes.back();
                if ((marker >= '0' && marker <= '2') || marker == 'T') {
                    markers.push_back(marker);
                }
            }
            return markers;
        };

        const auto waits = run_timeline_case(128, true, true);
        ok &= expect(!waits.empty() && waits.back() == 'T' && waits.size() == 4,
                     "expected a paced timeline object to be sent after the media it describes");

        const auto gated = run_timeline_case(0, true, true);
        ok &= expect(!gated.empty() && gated.back() == 'T' && gated.size() == 4,
                     "expected a higher-priority timeline object to wait for its media (not sent on priority alone)");

        const auto plain = run_timeline_case(0, false, true);
        ok &= expect(!plain.empty() && plain.front() == 'T',
                     "expected plain metadata (not paced with media) to still be sent immediately");

        {
            // A shared timeline lists objects of two tracks and waits for both: audio
            // (priority 0) is sent first, but the timeline must still follow video.
            MockTransport transport;
            queue_draft16_scheduling_prefix(transport);
            transport.reads[0].push_back(encode_subscribe_message(
                1, kTestTrackNamespace, "video", 1, DraftVersion::kDraft16, 0, 0, 128, 1));
            transport.reads[0].push_back(encode_subscribe_message(
                3, kTestTrackNamespace, "audio", 1, DraftVersion::kDraft16, 0, 0, 0, 1));
            transport.reads[0].push_back(encode_subscribe_message(
                5, kTestTrackNamespace, "timeline", 1, DraftVersion::kDraft16, 0, 0, 0, 1));
            std::vector<SchedulingObjectSpec> specs;
            specs.push_back({.track_name = "video", .group_id = 0, .subgroup_id = 0, .object_id = 0,
                             .media_time_us = 100000, .marker = 'V'});
            specs.push_back({.track_name = "audio", .group_id = 0, .subgroup_id = 0, .object_id = 0,
                             .media_time_us = 100000, .marker = 'A'});
            specs.push_back({.track_name = "timeline", .group_id = 0, .subgroup_id = 0, .object_id = 0,
                             .media_time_us = 100000, .marker = 'T', .metadata = true,
                             .pace_with_media = true, .after_object_indices = {0, 1}});
            const PublishPlan plan = make_scheduling_plan(specs);
            MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, true);
            ok &= expect(session.connect(endpoint, tls).ok, "expected shared timeline session to connect");
            ok &= expect(session.publish(plan).ok, "expected shared timeline publish to succeed");
            std::vector<std::uint8_t> markers;
            for (const auto& write : transport.writes) {
                if (write.stream_id != 0 && !write.bytes.empty() &&
                    (write.bytes.back() == 'V' || write.bytes.back() == 'A' || write.bytes.back() == 'T')) {
                    markers.push_back(write.bytes.back());
                }
            }
            const auto video_at = std::find(markers.begin(), markers.end(), 'V');
            const auto timeline_at = std::find(markers.begin(), markers.end(), 'T');
            ok &= expect(video_at != markers.end() && timeline_at != markers.end() && video_at < timeline_at,
                         "expected a shared timeline to wait for every track it lists, not just the last one");
        }

        {
            // A media subscription that is not forwarding (forward=0) never sends its
            // objects, so a timeline-only reader must not wait for them.
            MockTransport transport;
            queue_draft16_scheduling_prefix(transport);
            transport.reads[0].push_back(encode_subscribe_message(
                1, kTestTrackNamespace, "video", 0, DraftVersion::kDraft16, 0, 0, 128, 1));
            transport.reads[0].push_back(encode_subscribe_message(
                3, kTestTrackNamespace, "timeline", 1, DraftVersion::kDraft16, 0, 0, 0, 1));
            std::vector<SchedulingObjectSpec> specs;
            for (int i = 0; i < 3; ++i) {
                specs.push_back({.track_name = "video", .group_id = 0, .subgroup_id = 0,
                                 .object_id = static_cast<std::size_t>(i),
                                 .media_time_us = static_cast<std::uint64_t>(i * 100000),
                                 .marker = static_cast<std::uint8_t>('0' + i)});
            }
            specs.push_back({.track_name = "timeline", .group_id = 0, .subgroup_id = 0, .object_id = 0,
                             .media_time_us = 200000, .marker = 'T', .metadata = true,
                             .pace_with_media = true, .after_object_indices = {2}});
            const PublishPlan plan = make_scheduling_plan(specs);
            // The non-forwarding subscription never completes, so end the session
            // (as a closing peer would) once the timeline object has been written.
            transport.on_read = [](MockTransport& mock, std::uint64_t) {
                for (const auto& write : mock.writes) {
                    if (write.stream_id != 0 && !write.bytes.empty() && write.bytes.back() == 'T') {
                        mock.missing_read_error = "peer closed";
                    }
                }
            };
            MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, true,
                                false, std::chrono::seconds(3));
            ok &= expect(session.connect(endpoint, tls).ok, "expected non-forwarding media session to connect");
            static_cast<void>(session.publish(plan));
            bool timeline_sent = false;
            for (const auto& write : transport.writes) {
                if (write.stream_id != 0 && !write.bytes.empty() && write.bytes.back() == 'T') {
                    timeline_sent = true;
                }
            }
            ok &= expect(timeline_sent,
                         "expected a timeline object not to wait on a media subscription that is not forwarding");
        }
    }

    {
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            1, kTestTrackNamespace, "ascending", 1, DraftVersion::kDraft16,
            0, 0, 20, 1));
        transport.reads[0].push_back(encode_subscribe_message(
            3, kTestTrackNamespace, "descending", 1, DraftVersion::kDraft16,
            0, 0, 20, 2));
        const PublishPlan plan = make_scheduling_plan({
            {.track_name = "ascending", .group_id = 9, .subgroup_id = 0,
             .object_id = 0, .marker = 'B'},
            {.track_name = "ascending", .group_id = 2, .subgroup_id = 0,
             .object_id = 0, .marker = 'A'},
            {.track_name = "descending", .group_id = 2, .subgroup_id = 0,
             .object_id = 0, .marker = 'C'},
            {.track_name = "descending", .group_id = 9, .subgroup_id = 0,
             .object_id = 0, .marker = 'D'},
        });

        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected opposite-order fairness session connect to succeed");
        status = session.publish(plan);
        ok &= expect(status.ok, "expected opposite-order fairness publish to succeed");
        const std::map<std::uint8_t, ScheduledObjectIdentity> identities{
            {'A', {1, 2, 0, 0}},
            {'B', {1, 9, 0, 0}},
            {'C', {3, 2, 0, 0}},
            {'D', {3, 9, 0, 0}},
        };
        ok &= expect(
            scheduled_identities(transport.object_write_attempts, identities) ==
                std::vector<ScheduledObjectIdentity>({{1, 2, 0, 0},
                                                      {3, 9, 0, 0},
                                                      {1, 9, 0, 0},
                                                      {3, 2, 0, 0}}),
            "expected fair request tie without comparing opposite group directions");
    }

    {
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            1, kTestTrackNamespace, "events", 1, DraftVersion::kDraft16,
            0, 0, 20, 1));
        const PublishPlan plan = make_scheduling_plan({
            {.track_name = "events", .group_id = 4, .subgroup_id = 9,
             .object_id = 0, .media_time_us = 0, .marker = 'N'},
            {.track_name = "events", .group_id = 4, .subgroup_id = 2,
             .object_id = 0, .media_time_us = 9000, .marker = 'S'},
        });

        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected subgroup-order session connect to succeed");
        status = session.publish(plan);
        ok &= expect(status.ok, "expected subgroup-order publish to succeed");
        const std::map<std::uint8_t, ScheduledObjectIdentity> identities{
            {'N', {1, 4, 9, 0}},
            {'S', {1, 4, 2, 0}},
        };
        ok &= expect(
            scheduled_identities(transport.writes, identities) ==
                std::vector<ScheduledObjectIdentity>({{1, 4, 2, 0},
                                                      {1, 4, 9, 0}}),
            "expected request 1/group 4/subgroup 2 before subgroup 9");
    }

    {
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            1, kTestTrackNamespace, "events", 1, DraftVersion::kDraft16,
            0, 0, 20, 1));
        const PublishPlan plan = make_scheduling_plan({
            {.track_name = "events", .group_id = 4, .subgroup_id = 2,
             .object_id = 9, .media_time_us = 0, .marker = 'N'},
            {.track_name = "events", .group_id = 4, .subgroup_id = 2,
             .object_id = 2, .media_time_us = 9000, .marker = 'O'},
        });

        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected object-order session connect to succeed");
        status = session.publish(plan);
        ok &= expect(status.ok, "expected object-order publish to succeed");
        const std::map<std::uint8_t, ScheduledObjectIdentity> identities{
            {'N', {1, 4, 2, 9}},
            {'O', {1, 4, 2, 2}},
        };
        ok &= expect(
            scheduled_identities(transport.writes, identities) ==
                std::vector<ScheduledObjectIdentity>({{1, 4, 2, 2},
                                                      {1, 4, 2, 9}}),
            "expected request 1/group 4/subgroup 2/object 2 before object 9");
    }

    {
        using Clock = std::chrono::steady_clock;
        Clock::time_point now{};
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            1, kTestTrackNamespace, "high", 1, DraftVersion::kDraft16,
            1000, 0, 1, 1));
        transport.reads[0].push_back(encode_subscribe_message(
            3, kTestTrackNamespace, "low", 1, DraftVersion::kDraft16,
            1000, 0, 100, 1));
        const PublishPlan plan = make_scheduling_plan({
            {.track_name = "high", .group_id = 1, .subgroup_id = 0,
             .object_id = 0, .media_time_us = 0, .marker = 'H'},
            {.track_name = "low", .group_id = 1, .subgroup_id = 0,
             .object_id = 0, .media_time_us = 9000, .marker = 'L'},
        });
        bool blocked_high_once = false;
        transport.on_try_write_object =
            [&blocked_high_once, &now](MockTransport&,
                                       const MockTransport::ObjectWriteEvent& event) {
                now += std::chrono::milliseconds(10);
                if (!blocked_high_once && !event.bytes.empty() &&
                    event.bytes.back() == 'H') {
                    blocked_high_once = true;
                    return ObjectWriteResult{ObjectWriteDisposition::kWouldBlock,
                                             "high-priority test stream blocked"};
                }
                return ObjectWriteResult{ObjectWriteDisposition::kAccepted, {}};
            };

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            false,
                            std::chrono::seconds(1),
                            {},
                            [&now]() { return now; });
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected blocked-priority session connect to succeed");
        status = session.publish(plan);
        ok &= expect(status.ok, "expected blocked-priority publish to succeed");
        const std::map<std::uint8_t, ScheduledObjectIdentity> identities{
            {'H', {1, 1, 0, 0}},
            {'L', {3, 1, 0, 0}},
        };
        ok &= expect(
            scheduled_identities(transport.object_write_attempts, identities) ==
                std::vector<ScheduledObjectIdentity>({{1, 1, 0, 0},
                                                      {3, 1, 0, 0},
                                                      {1, 1, 0, 0}}),
            "expected blocked request 1, eligible request 3, then retried request 1");
        if (transport.object_write_attempts.size() >= 3) {
            ok &= expect(
                transport.object_write_attempts[0].stream_id ==
                    transport.object_write_attempts[2].stream_id,
                "expected blocked retry to retain the original subgroup stream");
            ok &= expect(
                transport.object_write_attempts[0].options.object_deadline ==
                    transport.object_write_attempts[2].options.object_deadline,
                "expected blocked retry to retain first availability and absolute deadline");
        }
        ok &= expect(transport.reset_calls.empty(),
                     "expected would-block scheduling not to reset any subgroup");
    }

    {
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            1, kTestTrackNamespace, "events", 1, DraftVersion::kDraft16,
            1000, 0, 1, 1));
        const PublishPlan plan = make_scheduling_plan({
            {.track_name = "events", .group_id = 1, .subgroup_id = 0,
             .object_id = 0, .marker = 'H'},
            {.track_name = "events", .group_id = 1, .subgroup_id = 1,
             .object_id = 0, .marker = 'L'},
        });
        bool blocked_high_once = false;
        transport.on_try_write_object =
            [&](MockTransport&,
                const MockTransport::ObjectWriteEvent& event) {
                if (!blocked_high_once && !event.bytes.empty() &&
                    event.bytes.back() == 'H') {
                    blocked_high_once = true;
                    return ObjectWriteResult{
                        ObjectWriteDisposition::kWouldBlock,
                        "same-request high-priority subgroup blocked"};
                }
                return ObjectWriteResult{
                    ObjectWriteDisposition::kAccepted, {}};
            };

        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected same-request blocked scheduler session connect to succeed");
        status = session.publish(plan);
        ok &= expect(status.ok,
                     "expected same-request blocked scheduler publish to succeed");
        const std::map<std::uint8_t, ScheduledObjectIdentity> identities{
            {'H', {1, 1, 0, 0}},
            {'L', {1, 1, 1, 0}},
        };
        ok &= expect(
            scheduled_identities(transport.object_write_attempts,
                                 identities) ==
                std::vector<ScheduledObjectIdentity>({{1, 1, 0, 0},
                                                      {1, 1, 1, 0},
                                                      {1, 1, 0, 0}}),
            "expected a blocked subgroup frontier not to hide a lower-priority eligible subgroup in the same request");
    }

    {
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            1, kTestTrackNamespace, "blocked-high", 1, DraftVersion::kDraft16,
            0, 0, 1, 1));
        transport.reads[0].push_back(encode_subscribe_message(
            3, kTestTrackNamespace, "blocked-low", 1, DraftVersion::kDraft16,
            0, 0, 100, 1));
        const PublishPlan plan = make_scheduling_plan({
            {.track_name = "blocked-high", .group_id = 1, .subgroup_id = 0,
             .object_id = 0, .marker = 'H'},
            {.track_name = "blocked-low", .group_id = 1, .subgroup_id = 0,
             .object_id = 0, .marker = 'L'},
        });
        std::atomic<bool> release{false};
        std::atomic<std::size_t> attempts{0};
        bool saw_high_while_blocked = false;
        bool saw_low_while_blocked = false;
        transport.on_try_write_object =
            [&](MockTransport&, const MockTransport::ObjectWriteEvent& event) {
                attempts.fetch_add(1, std::memory_order_relaxed);
                if (release.load(std::memory_order_acquire)) {
                    return ObjectWriteResult{ObjectWriteDisposition::kAccepted, {}};
                }
                if (!event.bytes.empty() && event.bytes.back() == 'H') {
                    saw_high_while_blocked = true;
                }
                if (!event.bytes.empty() && event.bytes.back() == 'L') {
                    saw_low_while_blocked = true;
                }
                return ObjectWriteResult{ObjectWriteDisposition::kWouldBlock,
                                         "all-candidates-blocked test"};
            };

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            false,
                            std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected all-blocked session connect to succeed");
        std::thread releaser([&]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(8));
            release.store(true, std::memory_order_release);
        });
        status = session.publish(plan);
        releaser.join();
        ok &= expect(status.ok, "expected all-blocked scheduler to make cooperative progress");
        ok &= expect(saw_high_while_blocked && saw_low_while_blocked,
                     "expected each eligible candidate to be attempted before the cooperative retry");
        ok &= expect(attempts.load(std::memory_order_relaxed) < 64,
                     "expected all-blocked retries to avoid a hot busy-spin");
        ok &= expect(transport.reset_calls.empty(),
                     "expected all-blocked retries not to reset either subgroup");
    }

    for (const DraftVersion draft :
         {DraftVersion::kDraft16, DraftVersion::kDraft18, DraftVersion::kDraft21, DraftVersion::kDraft22}) {
        using Clock = std::chrono::steady_clock;
        Clock::time_point now{};
        MockTransport transport;
        if (draft == DraftVersion::kDraft16) {
            queue_draft16_scheduling_prefix(transport);
            transport.reads[0].push_back(encode_subscribe_message(
                1, kTestTrackNamespace, "stalled-high", 1, draft,
                0, 0, 1, 1));
            transport.reads[0].push_back(encode_subscribe_message(
                3, kTestTrackNamespace, "stalled-low", 1, draft,
                0, 0, 100, 1));
        } else {
            transport.keep_open_streams.insert(1);
            transport.keep_open_streams.insert(5);
            transport.reads[3].push_back(encode_draft18_setup_response());
            transport.reads[0].push_back(
                encode_publish_namespace_ok_message(draft, 0));
            transport.reads[1].push_back(encode_subscribe_message(
                91, kTestTrackNamespace, "stalled-high", 1, draft,
                0, 0, 1, 1));
            transport.reads[5].push_back(encode_subscribe_message(
                93, kTestTrackNamespace, "stalled-low", 1, draft,
                0, 0, 100, 1));
        }
        PublishPlan plan = make_scheduling_plan({
            {.track_name = "stalled-high", .group_id = 1, .subgroup_id = 0,
             .object_id = 0, .marker = 'H'},
            {.track_name = "stalled-low", .group_id = 1, .subgroup_id = 0,
             .object_id = 0, .marker = 'L'},
            {.track_name = "stalled-low", .group_id = 1, .subgroup_id = 1,
             .object_id = 0, .marker = 'M'},
        });
        plan.draft = openmoq::publisher::draft_profile(draft);
        std::set<std::uint64_t> low_stream_ids;
        transport.on_try_write_object =
            [&](MockTransport& current,
                const MockTransport::ObjectWriteEvent& event) {
                now += std::chrono::milliseconds(600);
                if (!event.bytes.empty() &&
                    (event.bytes.back() == 'L' ||
                     event.bytes.back() == 'M')) {
                    low_stream_ids.insert(event.stream_id);
                }
                if (!current.reset_calls.empty() && !event.bytes.empty() &&
                    event.bytes.back() == 'H') {
                    return ObjectWriteResult{
                        ObjectWriteDisposition::kAccepted, {}};
                }
                return ObjectWriteResult{
                    ObjectWriteDisposition::kWouldBlock,
                    "permanently blocked until resource eviction"};
            };

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            false,
                            std::chrono::seconds(1),
                            {},
                            [&now]() { return now; });
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected resource-stall session connect to succeed");
        status = session.publish(plan);
        ok &= expect(status.ok,
                     "expected persistent all-block resource stall to terminate the lowest-priority subscription");
        const std::uint64_t expected_reset_code =
            draft == DraftVersion::kDraft16 ? 0x01 : 0x05;
        ok &= expect(low_stream_ids.size() == 2 &&
                         std::all_of(
                             low_stream_ids.begin(),
                             low_stream_ids.end(),
                             [&](std::uint64_t stream_id) {
                                 return std::find(
                                            transport.reset_calls.begin(),
                                            transport.reset_calls.end(),
                                            std::pair{stream_id,
                                                      expected_reset_code}) !=
                                        transport.reset_calls.end();
                             }),
                     "expected every opened subgroup in the stalled request to receive the draft-specific resource reset");
        const std::uint64_t low_request_id =
            draft == DraftVersion::kDraft16 ? 3 : 93;
        const std::uint64_t response_stream_id =
            draft == DraftVersion::kDraft16 ? 0 : 5;
        const std::uint64_t too_far_behind =
            draft == DraftVersion::kDraft16 ? 0x06 : 0x05;
        const auto expected_done =
            openmoq::publisher::transport::encode_publish_done_message(
                draft,
                low_request_id,
                2,
                too_far_behind,
                "subscriber exceeded publisher resource limit");
        ok &= expect(std::count_if(
                         transport.writes.begin(),
                         transport.writes.end(),
                         [&](const MockTransport::WriteEvent& write) {
                             return write.stream_id == response_stream_id &&
                                    write.bytes == expected_done &&
                                    write.reset_count_before_write >= 2;
                         }) == 1,
                     "expected TOO_FAR_BEHIND PUBLISH_DONE only after every opened subgroup reset");
    }

    {
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            1, kTestTrackNamespace, "scale", 1, DraftVersion::kDraft16,
            0, 0, 10, 1));
        std::vector<SchedulingObjectSpec> objects;
        constexpr std::size_t kScaleObjectCount = 128;
        objects.reserve(kScaleObjectCount);
        for (std::size_t index = 0; index < kScaleObjectCount; ++index) {
            objects.push_back({.track_name = "scale",
                               .group_id = 1,
                               .subgroup_id = index,
                               .object_id = 0,
                               .media_time_us = index,
                               .marker = static_cast<std::uint8_t>(index)});
        }
        const PublishPlan plan = make_scheduling_plan(objects);
        openmoq::publisher::transport::priority_scheduler_internal::
            begin_priority_comparison_count_for_testing();
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected retained-heap scale session connect to succeed");
        status = session.publish(plan);
        const std::uint64_t comparison_count =
            openmoq::publisher::transport::priority_scheduler_internal::
                end_priority_comparison_count_for_testing();
        ok &= expect(status.ok &&
                         transport.object_write_attempts.size() ==
                             kScaleObjectCount,
                     "expected retained scheduler heap to admit every scale object once");
        ok &= expect(comparison_count < 5000,
                     "expected retained scheduler heap to avoid rebuilding all eligible candidates after each admission");
    }

    {
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            1, kTestTrackNamespace, "loop", 1, DraftVersion::kDraft16,
            0, 0, 10, 1));
        const PublishPlan plan = make_scheduling_plan({
            {.track_name = "loop", .group_id = 1, .subgroup_id = 0,
             .object_id = 0, .marker = 'L'},
        });
        constexpr std::size_t kLoopCycles = 64;
        transport.on_try_write_object =
            [](MockTransport& current,
               const MockTransport::ObjectWriteEvent&) {
                if (current.object_write_attempts.size() > kLoopCycles) {
                    return ObjectWriteResult{
                        ObjectWriteDisposition::kFailed,
                        "bounded loop test complete"};
                }
                return ObjectWriteResult{
                    ObjectWriteDisposition::kAccepted, {}};
            };
        openmoq::publisher::transport::priority_scheduler_internal::
            begin_generation_availability_storage_tracking_for_testing();
        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            true,
                            std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected bounded loop-storage session connect to succeed");
        status = session.publish(plan);
        const std::size_t peak_entries =
            openmoq::publisher::transport::priority_scheduler_internal::
                end_generation_availability_storage_tracking_for_testing();
        ok &= expect(!status.ok &&
                         status.message == "bounded loop test complete" &&
                         transport.object_write_attempts.size() ==
                             kLoopCycles + 1,
                     "expected loop-storage test to stop after the configured cycle count");
        ok &= expect(peak_entries <= 4,
                     "expected loop generation availability storage to remain bounded across many cycles");
    }

    {
        // --loop must advance each sent fragment's tfdt by the cycle length in
        // the track timescale, leaving the plan's own payload untouched.
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            1, kTestTrackNamespace, "video", 1, DraftVersion::kDraft16,
            0, 0, 10, 1));
        std::vector<std::uint8_t> tfdt_payload;
        append_be32(tfdt_payload, 3003);
        std::vector<std::uint8_t> traf = make_box("traf", [&] {
            std::vector<std::uint8_t> tfhd;
            append_be32(tfhd, 1);
            std::vector<std::uint8_t> children = make_full_box("tfhd", tfhd);
            const auto tfdt = make_full_box("tfdt", tfdt_payload);
            children.insert(children.end(), tfdt.begin(), tfdt.end());
            return children;
        }());
        std::vector<std::uint8_t> mfhd;
        append_be32(mfhd, 1);
        std::vector<std::uint8_t> moof_children = make_full_box("mfhd", mfhd);
        moof_children.insert(moof_children.end(), traf.begin(), traf.end());
        std::vector<std::uint8_t> fragment = make_box("moof", moof_children);
        const auto mdat = make_box("mdat", {0x42});
        fragment.insert(fragment.end(), mdat.begin(), mdat.end());

        PublishPlan plan = make_scheduling_plan({
            {.track_name = "video", .group_id = 1, .subgroup_id = 0,
             .object_id = 0, .marker = 'V'},
        });
        plan.tracks[0].packaging = "cmaf";
        plan.tracks[0].timescale = 90000;
        plan.objects[0].media_duration_us = 1'000'000;
        plan.objects[0].owned_payload = fragment;

        constexpr std::size_t kLoopCycles = 4;
        std::vector<std::uint32_t> sent_tfdt;
        transport.on_try_write_object =
            [&](MockTransport& current,
                const MockTransport::ObjectWriteEvent& event) {
                const std::string_view type = "tfdt";
                const auto it = std::search(event.bytes.begin(), event.bytes.end(),
                                            type.begin(), type.end());
                if (it != event.bytes.end() && event.bytes.end() - it >= 12) {
                    const std::size_t value = static_cast<std::size_t>(it - event.bytes.begin()) + 8;
                    sent_tfdt.push_back((std::uint32_t{event.bytes[value]} << 24U) |
                                        (std::uint32_t{event.bytes[value + 1]} << 16U) |
                                        (std::uint32_t{event.bytes[value + 2]} << 8U) |
                                        std::uint32_t{event.bytes[value + 3]});
                }
                if (current.object_write_attempts.size() >= kLoopCycles) {
                    return ObjectWriteResult{
                        ObjectWriteDisposition::kFailed,
                        "loop timestamp test complete"};
                }
                return ObjectWriteResult{
                    ObjectWriteDisposition::kAccepted, {}};
            };
        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            true,
                            std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected loop timestamp session connect to succeed");
        status = session.publish(plan);
        ok &= expect(!status.ok && status.message == "loop timestamp test complete",
                     "expected loop timestamp test to stop after the configured cycle count");
        ok &= expect(sent_tfdt == std::vector<std::uint32_t>{3003, 93003, 183003, 273003},
                     "expected each loop cycle to advance tfdt by one second at 90 kHz");
        ok &= expect(plan.objects[0].owned_payload == fragment,
                     "expected loop rebasing to leave the plan payload unchanged");
    }

    {
        // LOCMAF and LOC carry their timestamps outside a tfdt: the LOCMAF
        // base media decode time (field 10) in the payload, and the LOC
        // presentation timestamp in object property 16. Both must advance by
        // one cycle (1 s at 90 kHz) per loop, growing their varints as needed.
        std::string captured_warnings;
        const auto capture_loop_objects = [&](MockTransport& transport, const PublishPlan& plan, bool forward) {
            constexpr std::size_t kLoopCycles = 4;
            std::vector<std::vector<std::uint8_t>> sent;
            transport.on_try_write_object =
                [&](MockTransport& current, const MockTransport::ObjectWriteEvent& event) {
                    sent.push_back(event.bytes);
                    if (current.object_write_attempts.size() >= kLoopCycles) {
                        return ObjectWriteResult{ObjectWriteDisposition::kFailed, "loop capture complete"};
                    }
                    return ObjectWriteResult{ObjectWriteDisposition::kAccepted, {}};
                };
            MoqtSession session(transport, std::string(kTestTrackNamespace), forward, false, false, true,
                                std::chrono::seconds(1));
            ok &= expect(session.connect(endpoint, tls).ok, "expected loop capture session connect to succeed");
            std::ostringstream captured_stderr;
            std::streambuf* real_cerr_buf = std::cerr.rdbuf(captured_stderr.rdbuf());
            const TransportStatus capture_status = session.publish(plan);
            std::cerr.rdbuf(real_cerr_buf);
            captured_warnings = captured_stderr.str();
            ok &= expect(!capture_status.ok && capture_status.message == "loop capture complete",
                         "expected loop capture to stop after the configured cycle count: " + capture_status.message);
            return sent;
        };
        const auto ends_with = [](const std::vector<std::uint8_t>& bytes, const std::vector<std::uint8_t>& suffix) {
            return bytes.size() >= suffix.size() && std::equal(suffix.begin(), suffix.end(), bytes.end() - suffix.size());
        };

        {
            MockTransport transport;
            queue_draft16_scheduling_prefix(transport);
            transport.reads[0].push_back(encode_subscribe_message(
                1, kTestTrackNamespace, "locmaf", 1, DraftVersion::kDraft16, 0, 0, 10, 1));
            PublishPlan plan = make_scheduling_plan({
                {.track_name = "locmaf", .group_id = 1, .subgroup_id = 0, .object_id = 0, .marker = 'M'},
            });
            plan.tracks[0].packaging = "locmaf";
            plan.tracks[0].timescale = 90000;
            plan.objects[0].media_duration_us = 1'000'000;
            // Full anchor: type 2, 2 bytes of properties (field 10 = 5), then the payload.
            plan.objects[0].owned_payload = {2, 2, 0x0A, 0x05, 'M'};
            const auto sent = capture_loop_objects(transport, plan, false);
            ok &= expect(sent.size() == 4 && ends_with(sent[0], {2, 2, 0x0A, 0x05, 'M'}) &&
                             ends_with(sent[1], {2, 4, 0x0A, 0xC1, 0x5F, 0x95, 'M'}) &&
                             ends_with(sent[2], {2, 4, 0x0A, 0xC2, 0xBF, 0x25, 'M'}) &&
                             ends_with(sent[3], {2, 4, 0x0A, 0xC4, 0x1E, 0xB5, 'M'}),
                         "expected each loop cycle to advance the LOCMAF base media decode time");
        }

        {
            MockTransport transport;
            transport.keep_open_streams.insert(1);
            transport.reads[3].push_back(encode_draft18_setup_response());
            transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
            transport.reads[1].push_back(encode_subscribe_message(91, kTestTrackNamespace, "loc", 1, DraftVersion::kDraft18));
            PublishPlan plan = make_scheduling_plan({
                {.track_name = "loc", .group_id = 1, .subgroup_id = 0, .object_id = 0, .marker = 'L'},
            });
            plan.draft = openmoq::publisher::draft_profile(DraftVersion::kDraft18);
            plan.tracks[0].packaging = "loc";
            plan.tracks[0].timescale = 90000;
            plan.objects[0].media_duration_us = 1'000'000;
            plan.objects[0].properties = {{16, std::uint64_t{3003}}};
            const auto sent = capture_loop_objects(transport, plan, false);
            // properties length, id delta 16, PTS, payload length, payload.
            ok &= expect(sent.size() == 4 && ends_with(sent[0], {3, 16, 0x8B, 0xBB, 1, 'L'}) &&
                             ends_with(sent[1], {4, 16, 0xC1, 0x6B, 0x4B, 1, 'L'}) &&
                             ends_with(sent[2], {4, 16, 0xC2, 0xCA, 0xDB, 1, 'L'}) &&
                             ends_with(sent[3], {4, 16, 0xC4, 0x2A, 0x6B, 1, 'L'}),
                         "expected each loop cycle to advance the LOC presentation timestamp");
        }

        const auto count_of = [](const std::string& text, std::string_view needle) {
            std::size_t count = 0;
            for (auto at = text.find(needle); at != std::string::npos; at = text.find(needle, at + needle.size())) {
                ++count;
            }
            return count;
        };

        {
            // Forward mode sends through forward_published_tracks, not
            // serve_subscriptions; it must rebase the same way.
            MockTransport transport;
            transport.reads[0].push_back(encode_server_setup_message({.draft = DraftVersion::kDraft16, .max_request_id = 8}));
            transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft16, 0));
            transport.reads[0].push_back(encode_publish_ok_message(DraftVersion::kDraft16, 2, 1));
            PublishPlan plan = make_scheduling_plan({
                {.track_name = "locmaf", .group_id = 1, .subgroup_id = 0, .object_id = 0, .marker = 'F'},
            });
            plan.tracks[0].packaging = "locmaf";
            plan.tracks[0].timescale = 90000;
            plan.objects[0].media_duration_us = 1'000'000;
            plan.objects[0].owned_payload = {2, 2, 0x0A, 0x05, 'F'};
            const auto sent = capture_loop_objects(transport, plan, true);
            ok &= expect(sent.size() == 4 && ends_with(sent[0], {2, 2, 0x0A, 0x05, 'F'}) &&
                             ends_with(sent[1], {2, 4, 0x0A, 0xC1, 0x5F, 0x95, 'F'}) &&
                             ends_with(sent[3], {2, 4, 0x0A, 0xC4, 0x1E, 0xB5, 'F'}),
                         "expected forward-mode loop cycles to advance the LOCMAF base media decode time");
        }

        {
            // A payload that cannot be parsed is sent unchanged, with one
            // warning for the track rather than one per object. A timeline
            // track in the plan gets its own warning that it is not rebased.
            MockTransport transport;
            queue_draft16_scheduling_prefix(transport);
            transport.reads[0].push_back(encode_subscribe_message(
                1, kTestTrackNamespace, "broken", 1, DraftVersion::kDraft16, 0, 0, 10, 1));
            PublishPlan plan = make_scheduling_plan({
                {.track_name = "broken", .group_id = 1, .subgroup_id = 0, .object_id = 0, .marker = 'X'},
                {.track_name = "timeline", .group_id = 0, .subgroup_id = 0, .object_id = 0, .marker = 'T'},
            });
            plan.tracks[0].packaging = "cmaf";
            plan.tracks[0].timescale = 90000;
            plan.tracks[1].packaging = "mediatimeline";
            plan.objects[0].media_duration_us = 1'000'000;
            plan.objects[1].kind = CmsfObjectKind::kMetadata;
            const auto sent = capture_loop_objects(transport, plan, false);
            ok &= expect(sent.size() == 4 && std::all_of(sent.begin(), sent.end(), [&](const auto& bytes) {
                             return ends_with(bytes, {1, 'X'});
                         }),
                         "expected an unparseable looped payload to be sent unchanged");
            ok &= expect(count_of(captured_warnings, "could not rebase looped media timestamps for track broken") == 1,
                         "expected one rebase warning for the track, got: " + captured_warnings);
            ok &= expect(count_of(captured_warnings, "timeline track timeline is not rebased across loop cycles") == 1,
                         "expected one warning for the looped timeline track, got: " + captured_warnings);
        }

        {
            // The warning covers both timeline packagings, not just mediatimeline.
            MockTransport transport;
            queue_draft16_scheduling_prefix(transport);
            transport.reads[0].push_back(encode_subscribe_message(
                1, kTestTrackNamespace, "broken", 1, DraftVersion::kDraft16, 0, 0, 10, 1));
            PublishPlan plan = make_scheduling_plan({
                {.track_name = "broken", .group_id = 1, .subgroup_id = 0, .object_id = 0, .marker = 'X'},
                {.track_name = "events", .group_id = 0, .subgroup_id = 0, .object_id = 0, .marker = 'E'},
            });
            plan.tracks[0].packaging = "cmaf";
            plan.tracks[0].timescale = 90000;
            plan.tracks[1].packaging = "eventtimeline";
            plan.objects[0].media_duration_us = 1'000'000;
            plan.objects[1].kind = CmsfObjectKind::kMetadata;
            capture_loop_objects(transport, plan, false);
            ok &= expect(count_of(captured_warnings, "timeline track events is not rebased across loop cycles") == 1,
                         "expected one warning for the looped eventtimeline track, got: " + captured_warnings);
        }

        {
            // A timeline track with nothing to resend (only an initialization
            // object) is never looped, so it must not draw the warning.
            MockTransport transport;
            queue_draft16_scheduling_prefix(transport);
            transport.reads[0].push_back(encode_subscribe_message(
                1, kTestTrackNamespace, "broken", 1, DraftVersion::kDraft16, 0, 0, 10, 1));
            PublishPlan plan = make_scheduling_plan({
                {.track_name = "broken", .group_id = 1, .subgroup_id = 0, .object_id = 0, .marker = 'X'},
                {.track_name = "timeline", .group_id = 0, .subgroup_id = 0, .object_id = 0, .marker = 'T'},
            });
            plan.tracks[0].packaging = "cmaf";
            plan.tracks[0].timescale = 90000;
            plan.tracks[1].packaging = "mediatimeline";
            plan.objects[0].media_duration_us = 1'000'000;
            plan.objects[1].kind = CmsfObjectKind::kInitialization;
            capture_loop_objects(transport, plan, false);
            ok &= expect(count_of(captured_warnings, "timeline track") == 0,
                         "expected no timeline warning when the track has no loopable objects, got: " +
                             captured_warnings);
        }

        {
            // Without --loop nothing is rebased, so neither warning applies.
            MockTransport transport;
            queue_draft16_scheduling_prefix(transport);
            transport.reads[0].push_back(encode_subscribe_message(
                1, kTestTrackNamespace, "broken", 1, DraftVersion::kDraft16, 0, 0, 10, 1));
            transport.on_try_write_object =
                [](MockTransport&, const MockTransport::ObjectWriteEvent&) {
                    return ObjectWriteResult{ObjectWriteDisposition::kFailed, "single send complete"};
                };
            PublishPlan plan = make_scheduling_plan({
                {.track_name = "broken", .group_id = 1, .subgroup_id = 0, .object_id = 0, .marker = 'X'},
                {.track_name = "timeline", .group_id = 0, .subgroup_id = 0, .object_id = 0, .marker = 'T'},
            });
            plan.tracks[0].packaging = "cmaf";
            plan.tracks[0].timescale = 90000;
            plan.tracks[1].packaging = "mediatimeline";
            plan.objects[0].media_duration_us = 1'000'000;
            plan.objects[1].kind = CmsfObjectKind::kMetadata;
            MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, false,
                                std::chrono::seconds(1));
            ok &= expect(session.connect(endpoint, tls).ok, "expected non-loop session connect to succeed");
            std::ostringstream captured_stderr;
            std::streambuf* real_cerr_buf = std::cerr.rdbuf(captured_stderr.rdbuf());
            session.publish(plan);
            std::cerr.rdbuf(real_cerr_buf);
            const std::string warnings = captured_stderr.str();
            ok &= expect(count_of(warnings, "could not rebase") == 0 && count_of(warnings, "timeline track") == 0,
                         "expected no loop warnings when --loop is off, got: " + warnings);
        }

        {
            // rebase_failed is per track: one unparseable track must neither
            // silence the warning for, nor stop rebasing of, a healthy one.
            MockTransport transport;
            queue_draft16_scheduling_prefix(transport);
            transport.reads[0].push_back(encode_subscribe_message(
                1, kTestTrackNamespace, "broken", 1, DraftVersion::kDraft16, 0, 0, 10, 1));
            transport.reads[0].push_back(encode_subscribe_message(
                3, kTestTrackNamespace, "good", 1, DraftVersion::kDraft16, 0, 0, 10, 1));
            PublishPlan plan = make_scheduling_plan({
                {.track_name = "broken", .group_id = 1, .subgroup_id = 0, .object_id = 0, .marker = 'X'},
                {.track_name = "good", .group_id = 1, .subgroup_id = 0, .object_id = 0, .marker = 'M'},
            });
            plan.tracks[0].packaging = "cmaf";
            plan.tracks[0].timescale = 90000;
            plan.tracks[1].packaging = "locmaf";
            plan.tracks[1].timescale = 90000;
            plan.objects[0].media_duration_us = 1'000'000;
            plan.objects[1].media_duration_us = 1'000'000;
            plan.objects[1].owned_payload = {2, 2, 0x0A, 0x05, 'M'};
            const auto sent = capture_loop_objects(transport, plan, false);
            const auto advanced = std::vector<std::uint8_t>{2, 4, 0x0A, 0xC1, 0x5F, 0x95, 'M'};
            ok &= expect(std::any_of(sent.begin(), sent.end(),
                                     [&](const auto& bytes) { return ends_with(bytes, advanced); }),
                         "expected the healthy track to keep rebasing after another track failed");
            ok &= expect(count_of(captured_warnings, "could not rebase looped media timestamps for track broken") == 1 &&
                             count_of(captured_warnings, "for track good") == 0,
                         "expected the rebase warning for only the broken track, got: " + captured_warnings);
        }
    }

    {
        using Clock = std::chrono::steady_clock;
        Clock::time_point now{};
        MockTransport transport;
        transport.keep_open_streams.insert(0);
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            1, kTestTrackNamespace, "anchor", 1,
            DraftVersion::kDraft16, 100, 0, 128, 1));
        const PublishPlan plan = make_scheduling_plan({
            {.track_name = "anchor", .group_id = 1,
             .subgroup_id = 0, .object_id = 0, .marker = 'A'},
            {.track_name = "historical", .group_id = 1,
             .subgroup_id = 0, .object_id = 0, .marker = 'H'},
        });
        std::size_t anchor_writes = 0;
        bool late_subscription_queued = false;
        transport.on_try_write_object =
            [&](MockTransport& current,
                const MockTransport::ObjectWriteEvent& event) {
                const std::uint8_t marker = event.bytes.empty()
                                                ? 0
                                                : event.bytes.back();
                if (marker == 'H') {
                    std::size_t offset = 0;
                    std::uint64_t stream_type = 0;
                    std::uint64_t track_alias = 0;
                    std::uint64_t group_id = 0;
                    if (!decode_varint(event.bytes, offset, stream_type) ||
                        !decode_varint(event.bytes, offset, track_alias) ||
                        !decode_varint(event.bytes, offset, group_id) ||
                        group_id != 3 ||
                        event.options.object_deadline !=
                            Clock::time_point{} +
                                std::chrono::milliseconds(13)) {
                        return ObjectWriteResult{
                            ObjectWriteDisposition::kFailed,
                            "late subscription skipped reachable cycle-1 origin"};
                    }
                    return ObjectWriteResult{
                        ObjectWriteDisposition::kFailed,
                        "bounded exact generation-origin test complete"};
                }
                if (marker != 'A') {
                    return ObjectWriteResult{
                        ObjectWriteDisposition::kFailed,
                        "unexpected object in generation-origin test"};
                }
                ++anchor_writes;
                if (anchor_writes == 1) {
                    now = Clock::time_point{} +
                          std::chrono::milliseconds(8);
                } else if (anchor_writes == 2) {
                    now = Clock::time_point{} +
                          std::chrono::milliseconds(12);
                    current.reads[0].push_back(encode_subscribe_message(
                        3, kTestTrackNamespace, "historical", 1,
                        DraftVersion::kDraft16, 5, 0, 0, 1));
                    late_subscription_queued = true;
                } else if (late_subscription_queued) {
                    return ObjectWriteResult{
                        ObjectWriteDisposition::kFailed,
                        "anchor outran late generation-origin subscription"};
                }
                return ObjectWriteResult{
                    ObjectWriteDisposition::kAccepted, {}};
            };

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            true,
                            std::chrono::seconds(1),
                            {},
                            [&now]() { return now; });
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected late-subscription origin session connect to succeed");
        status = session.publish(plan);
        ok &= expect(
            !status.ok &&
                status.message ==
                    "bounded exact generation-origin test complete",
            "expected late subscription to start at the oldest retained generation with its exact origin");
    }

    {
        using Clock = std::chrono::steady_clock;
        Clock::time_point now{};
        MockTransport transport;
        transport.keep_open_streams.insert(0);
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            1, kTestTrackNamespace, "fast", 1,
            DraftVersion::kDraft16, 50, 0, 128, 1));
        transport.reads[0].push_back(encode_subscribe_message(
            3, kTestTrackNamespace, "slow", 1,
            DraftVersion::kDraft16, 50, 0, 128, 1));
        const PublishPlan plan = make_scheduling_plan({
            {.track_name = "fast", .group_id = 1,
             .subgroup_id = 0, .object_id = 0, .marker = 'F'},
            {.track_name = "slow", .group_id = 1,
             .subgroup_id = 0, .object_id = 0, .marker = 'S'},
        });
        transport.on_try_write_object =
            [&](MockTransport& current,
                const MockTransport::ObjectWriteEvent& event) {
                if (event.bytes.empty()) {
                    return ObjectWriteResult{
                        ObjectWriteDisposition::kFailed,
                        "missing object bytes in two-speed generation test"};
                }
                std::size_t offset = 0;
                std::uint64_t stream_type = 0;
                std::uint64_t track_alias = 0;
                std::uint64_t group_id = 0;
                if (!decode_varint(event.bytes, offset, stream_type) ||
                    !decode_varint(event.bytes, offset, track_alias) ||
                    !decode_varint(event.bytes, offset, group_id)) {
                    return ObjectWriteResult{
                        ObjectWriteDisposition::kFailed,
                        "invalid object header in two-speed generation test"};
                }

                const std::uint8_t marker = event.bytes.back();
                if (marker == 'F') {
                    if (group_id == 1) {
                        now = Clock::time_point{} +
                              std::chrono::milliseconds(10);
                    } else if (group_id == 3) {
                        now = Clock::time_point{} +
                              std::chrono::milliseconds(20);
                    } else if (group_id == 5) {
                        now = Clock::time_point{} +
                              std::chrono::milliseconds(30);
                        current.reads[0].push_back(
                            encode_request_update_message(
                                DraftVersion::kDraft16,
                                7,
                                0,
                                0x10,
                                1));
                    } else {
                        return ObjectWriteResult{
                            ObjectWriteDisposition::kFailed,
                            "fast request outran two-speed generation test"};
                    }
                    return ObjectWriteResult{
                        ObjectWriteDisposition::kAccepted, {}};
                }

                if (marker != 'S') {
                    return ObjectWriteResult{
                        ObjectWriteDisposition::kFailed,
                        "unexpected marker in two-speed generation test"};
                }
                if (group_id == 1) {
                    current.reads[0].push_back(
                        encode_request_update_message(
                            DraftVersion::kDraft16,
                            5,
                            0,
                            0x20,
                            1));
                    return ObjectWriteResult{
                        ObjectWriteDisposition::kAccepted, {}};
                }
                if (group_id == 3) {
                    return ObjectWriteResult{
                        ObjectWriteDisposition::kAccepted, {}};
                }
                if (group_id == 5 &&
                    event.options.object_deadline ==
                        Clock::time_point{} +
                            std::chrono::milliseconds(70)) {
                    return ObjectWriteResult{
                        ObjectWriteDisposition::kFailed,
                        "bounded two-speed generation test complete"};
                }
                return ObjectWriteResult{
                    ObjectWriteDisposition::kFailed,
                    "two-speed request recreated compacted cycle origin"};
            };

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            true,
                            std::chrono::seconds(1),
                            {},
                            [&now]() { return now; });
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected two-speed generation session connect to succeed");
        status = session.publish(plan);
        ok &= expect(
            !status.ok &&
                status.message ==
                    "bounded two-speed generation test complete",
            "expected cycles 1 through 3 to retain cycle 2's exact availability origin");
    }

    {
        using Clock = std::chrono::steady_clock;
        Clock::time_point now{};
        MockTransport transport;
        transport.keep_open_streams.insert(0);
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            1, kTestTrackNamespace, "leader", 1,
            DraftVersion::kDraft16, 50, 0, 0, 1));
        transport.reads[0].push_back(encode_subscribe_message(
            3, kTestTrackNamespace, "lagger", 1,
            DraftVersion::kDraft16, 50, 0, 255, 1));
        const PublishPlan plan = make_scheduling_plan({
            {.track_name = "leader", .group_id = 1,
             .subgroup_id = 0, .object_id = 0, .marker = 'H'},
            {.track_name = "lagger", .group_id = 1,
             .subgroup_id = 0, .object_id = 0, .marker = 'L'},
        });
        bool lagger_unsubscribe_queued = false;
        std::size_t empty_reads_after_unsubscribe = 0;
        transport.on_read =
            [&](MockTransport& current, std::uint64_t stream_id) {
                if (stream_id != 0 || !lagger_unsubscribe_queued ||
                    current.reads.contains(stream_id)) {
                    return;
                }
                ++empty_reads_after_unsubscribe;
                if (empty_reads_after_unsubscribe == 3) {
                    current.missing_read_error =
                        "parked leader was not resumed after lagger removal";
                }
            };
        transport.on_try_write_object =
            [&](MockTransport& current,
                const MockTransport::ObjectWriteEvent& event) {
                if (event.bytes.empty() || event.bytes.back() != 'H') {
                    return ObjectWriteResult{
                        ObjectWriteDisposition::kFailed,
                        "lagger advanced before cap-bound removal"};
                }
                std::size_t offset = 0;
                std::uint64_t stream_type = 0;
                std::uint64_t track_alias = 0;
                std::uint64_t group_id = 0;
                if (!decode_varint(event.bytes, offset, stream_type) ||
                    !decode_varint(event.bytes, offset, track_alias) ||
                    !decode_varint(event.bytes, offset, group_id)) {
                    return ObjectWriteResult{
                        ObjectWriteDisposition::kFailed,
                        "invalid cap-bound leader object header"};
                }
                if (group_id < 129) {
                    now = Clock::time_point{} +
                          std::chrono::milliseconds((group_id + 1) / 2);
                    return ObjectWriteResult{
                        ObjectWriteDisposition::kAccepted, {}};
                }
                if (group_id == 129) {
                    now = Clock::time_point{} +
                          std::chrono::milliseconds(1000);
                    current.reads[0].push_back(encode_unsubscribe_message(
                        DraftVersion::kDraft16, 3));
                    lagger_unsubscribe_queued = true;
                    return ObjectWriteResult{
                        ObjectWriteDisposition::kAccepted, {}};
                }
                if (group_id == 131 &&
                    event.options.object_deadline ==
                        Clock::time_point{} +
                            std::chrono::milliseconds(1050)) {
                    return ObjectWriteResult{
                        ObjectWriteDisposition::kFailed,
                        "cap-bound generation leader resumed"};
                }
                return ObjectWriteResult{
                    ObjectWriteDisposition::kFailed,
                    "cap-bound leader lost its next generation origin"};
            };

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            true,
                            std::chrono::seconds(1),
                            {},
                            [&now]() { return now; });
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected cap-bound generation session connect to succeed");
        status = session.publish(plan);
        ok &= expect(
            !status.ok &&
                status.message == "cap-bound generation leader resumed",
            "expected removing the minimum-cycle request to resume the parked generation leader");
        ok &= expect(lagger_unsubscribe_queued,
                     "expected cap-bound test to remove the lagging request");
    }

    for (const DraftVersion draft :
         {DraftVersion::kDraft14, DraftVersion::kDraft17}) {
        MockTransport transport;
        if (draft == DraftVersion::kDraft14) {
            transport.reads[0].push_back(encode_server_setup_message({
                .draft = draft,
                .max_request_id = 8,
            }));
        } else {
            transport.reads[3].push_back(encode_setup_message({
                .draft = draft,
            }));
        }
        transport.reads[0].push_back(
            encode_publish_namespace_ok_message(draft, 0));
        const std::uint64_t subscribe_stream_id =
            draft == DraftVersion::kDraft14 ? 0 : 1;
        transport.reads[subscribe_stream_id].push_back(encode_subscribe_message(
            1, kTestTrackNamespace, "archived", 1,
            draft));
        PublishPlan plan = make_scheduling_plan({
            {.track_name = "archived", .group_id = 1, .subgroup_id = 0,
             .object_id = 0, .marker = 'A'},
        });
        plan.draft = openmoq::publisher::draft_profile(draft);
        openmoq::publisher::transport::priority_scheduler_internal::
            begin_generation_availability_storage_tracking_for_testing();
        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            false,
                            std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected archived availability-isolation session connect to succeed");
        status = session.publish(plan);
        const std::size_t peak_entries =
            openmoq::publisher::transport::priority_scheduler_internal::
                end_generation_availability_storage_tracking_for_testing();
        ok &= expect(status.ok,
                     "expected archived availability-isolation publish to succeed: " + status.message);
        ok &= expect(peak_entries == 0,
                     "expected archived drafts not to construct priority/deadline availability state");
    }

    {
        using Clock = std::chrono::steady_clock;
        Clock::time_point now{};
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            1, kTestTrackNamespace, "high", 1, DraftVersion::kDraft16,
            0, 0, 1, 1));
        transport.reads[0].push_back(encode_subscribe_message(
            3, kTestTrackNamespace, "deadline", 1, DraftVersion::kDraft16,
            5, 0, 100, 1));
        const PublishPlan plan = make_scheduling_plan({
            {.track_name = "high", .group_id = 1, .subgroup_id = 0,
             .object_id = 0, .marker = 'H'},
            {.track_name = "deadline", .group_id = 1, .subgroup_id = 0,
             .object_id = 0, .marker = 'D'},
        });
        transport.on_try_write_object =
            [&now](MockTransport&,
                   const MockTransport::ObjectWriteEvent& event) {
                if (!event.bytes.empty() && event.bytes.back() == 'H') {
                    now += std::chrono::milliseconds(10);
                }
                return ObjectWriteResult{ObjectWriteDisposition::kAccepted, {}};
            };

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            false,
                            std::chrono::seconds(1),
                            {},
                            [&now]() { return now; });
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected priority-wait deadline session connect to succeed");
        status = session.publish(plan);
        ok &= expect(status.ok, "expected priority-wait deadline publish to succeed");
        const std::map<std::uint8_t, ScheduledObjectIdentity> identities{
            {'H', {1, 1, 0, 0}},
            {'D', {3, 1, 0, 0}},
        };
        ok &= expect(
            scheduled_identities(transport.object_write_attempts, identities) ==
                std::vector<ScheduledObjectIdentity>({{1, 1, 0, 0}}),
            "expected lower-priority object deadline to age from availability before scheduler selection");
    }

    {
        using Clock = std::chrono::steady_clock;
        Clock::time_point now{};
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            1, kTestTrackNamespace, "events", 1, DraftVersion::kDraft16,
            5, 0, 1, 1));
        const PublishPlan plan = make_scheduling_plan({
            {.track_name = "events", .group_id = 1, .subgroup_id = 0,
             .object_id = 0, .marker = 'A'},
            {.track_name = "events", .group_id = 1, .subgroup_id = 0,
             .object_id = 1, .marker = 'B'},
            {.track_name = "events", .group_id = 1, .subgroup_id = 0,
             .object_id = 2, .marker = 'C'},
        });
        transport.on_try_write_object =
            [&now](MockTransport&,
                   const MockTransport::ObjectWriteEvent& event) {
                if (!event.bytes.empty() && event.bytes.back() == 'A') {
                    now += std::chrono::milliseconds(10);
                }
                return ObjectWriteResult{ObjectWriteDisposition::kAccepted, {}};
            };

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            false,
                            std::chrono::seconds(1),
                            {},
                            [&now]() { return now; });
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected predecessor-wait object deadline session connect to succeed");
        status = session.publish(plan);
        ok &= expect(status.ok,
                     "expected predecessor-wait object deadline publish to succeed");
        ok &= expect(transport.object_write_attempts.size() == 1 &&
                         transport.object_write_attempts.front().bytes.back() == 'A',
                     "expected every provided object deadline to age while its subgroup predecessor runs");
        ok &= expect(std::any_of(transport.reset_calls.begin(),
                                 transport.reset_calls.end(),
                                 [](const auto& reset) {
                                     return reset.second == 0x02;
                                 }),
                     "expected predecessor-aged object expiry to reset its open subgroup");
    }

    {
        using Clock = std::chrono::steady_clock;
        Clock::time_point now{};
        MockTransport transport;
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        transport.reads[1].push_back(encode_subscribe_message(
            91, kTestTrackNamespace, "events", 1, DraftVersion::kDraft18,
            0, 5, 1, 1));
        PublishPlan plan = make_scheduling_plan({
            {.track_name = "events", .group_id = 1, .subgroup_id = 0,
             .object_id = 0, .marker = 'A'},
            {.track_name = "events", .group_id = 1, .subgroup_id = 0,
             .object_id = 1, .marker = 'B'},
        });
        plan.draft = openmoq::publisher::draft_profile(DraftVersion::kDraft18);
        transport.on_try_write_object =
            [&now](MockTransport&,
                   const MockTransport::ObjectWriteEvent& event) {
                if (!event.bytes.empty() && event.bytes.back() == 'A') {
                    now += std::chrono::milliseconds(10);
                }
                return ObjectWriteResult{ObjectWriteDisposition::kAccepted, {}};
            };

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            false,
                            std::chrono::seconds(1),
                            {},
                            [&now]() { return now; });
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected predecessor-wait subgroup deadline session connect to succeed");
        status = session.publish(plan);
        ok &= expect(status.ok,
                     "expected predecessor-wait subgroup deadline publish to succeed");
        ok &= expect(transport.object_write_attempts.size() == 1 &&
                         transport.object_write_attempts.front().bytes.back() == 'A',
                     "expected provided subgroup completion deadline to age while its predecessor runs");
        ok &= expect(std::any_of(transport.reset_calls.begin(),
                                 transport.reset_calls.end(),
                                 [](const auto& reset) {
                                     return reset.second == 0x02;
                                 }),
                     "expected predecessor-aged subgroup completion expiry to reset its stream");
    }

    {
        using Clock = std::chrono::steady_clock;
        Clock::time_point now{};
        MockTransport transport;
        transport.keep_open_streams.insert(0);
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            1, kTestTrackNamespace, "events", 1, DraftVersion::kDraft16,
            5, 0, 1, 1, 0, 0, 0x04, 1));
        const PublishPlan plan = make_scheduling_plan({
            {.track_name = "events", .group_id = 1, .subgroup_id = 0,
             .object_id = 0, .marker = 'H'},
            {.track_name = "events", .group_id = 2, .subgroup_id = 0,
             .object_id = 0, .marker = 'G'},
        });
        bool update_queued = false;
        transport.on_try_write_object =
            [&](MockTransport& current,
                const MockTransport::ObjectWriteEvent& event) {
                if (!update_queued && !event.bytes.empty() &&
                    event.bytes.back() == 'H') {
                    now += std::chrono::milliseconds(10);
                    current.reads[0].push_back(
                        encode_request_update_filter_message(
                            DraftVersion::kDraft16, 3, 1, 0x03, 0, 0));
                    update_queued = true;
                    return ObjectWriteResult{
                        ObjectWriteDisposition::kWouldBlock,
                        "advance generation clock before filter rebuild"};
                }
                return ObjectWriteResult{
                    ObjectWriteDisposition::kAccepted, {}};
            };

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            false,
                            std::chrono::seconds(1),
                            {},
                            [&now]() { return now; });
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected generation-owned filter session connect to succeed");
        status = session.publish(plan);
        ok &= expect(status.ok &&
                         scheduled_identities(
                             transport.object_write_attempts,
                             {{'H', {1, 1, 0, 0}},
                              {'G', {1, 2, 0, 0}}}) ==
                             std::vector<ScheduledObjectIdentity>{
                                 {1, 1, 0, 0}},
                     "expected filter rebuild to reuse generation-owned object availability instead of refreshing it");
    }

    {
        using Clock = std::chrono::steady_clock;
        Clock::time_point now{};
        MockTransport transport;
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        transport.reads[1].push_back(encode_subscribe_message(
            91, kTestTrackNamespace, "events", 1, DraftVersion::kDraft18,
            0, 5, 1, 1));
        PublishPlan plan = make_scheduling_plan({
            {.track_name = "events", .group_id = 1, .subgroup_id = 0,
             .object_id = 0, .marker = 'A'},
            {.track_name = "events", .group_id = 1, .subgroup_id = 0,
             .object_id = 1, .marker = 'B'},
        });
        plan.draft = openmoq::publisher::draft_profile(DraftVersion::kDraft18);
        bool blocked_once = false;
        transport.on_try_write_object =
            [&](MockTransport&,
                const MockTransport::ObjectWriteEvent& event) {
                if (!blocked_once && !event.bytes.empty() &&
                    event.bytes.back() == 'A') {
                    blocked_once = true;
                    now += std::chrono::milliseconds(10);
                    return ObjectWriteResult{
                        ObjectWriteDisposition::kWouldBlock,
                        "block predecessor past subgroup completion deadline"};
                }
                return ObjectWriteResult{
                    ObjectWriteDisposition::kAccepted, {}};
            };

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            false,
                            std::chrono::seconds(1),
                            {},
                            [&now]() { return now; });
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected blocked subgroup-completion session connect to succeed");
        status = session.publish(plan);
        ok &= expect(status.ok &&
                         transport.object_write_attempts.size() == 1 &&
                         transport.object_write_attempts.front().bytes.back() ==
                             'A',
                     "expected subgroup completion deadline to constrain a blocked predecessor write");
        ok &= expect(std::any_of(
                         transport.reset_calls.begin(),
                         transport.reset_calls.end(),
                         [](const auto& reset) {
                             return reset.second == 0x02;
                         }),
                     "expected blocked predecessor to reset at the generation-owned subgroup completion deadline");
    }

    {
        using Clock = std::chrono::steady_clock;
        Clock::time_point now{};
        MockTransport transport;
        transport.keep_open_streams.insert(0);
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            1, kTestTrackNamespace, "events", 1, DraftVersion::kDraft16,
            100, 0, 1, 1));
        const PublishPlan plan = make_scheduling_plan({
            {.track_name = "events", .group_id = 1, .subgroup_id = 0,
             .object_id = 0, .marker = 'S'},
        });
        bool update_queued = false;
        transport.on_try_write_object =
            [&](MockTransport& current,
                const MockTransport::ObjectWriteEvent&) {
                if (!update_queued) {
                    current.reads[0].push_back(encode_request_update_message(
                        DraftVersion::kDraft16, 3, 5, 0x02, 1));
                    now += std::chrono::milliseconds(10);
                    update_queued = true;
                    return ObjectWriteResult{
                        ObjectWriteDisposition::kWouldBlock,
                        "shorten retained object timeout"};
                }
                return ObjectWriteResult{
                    ObjectWriteDisposition::kAccepted, {}};
            };

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            false,
                            std::chrono::seconds(1),
                            {},
                            [&now]() { return now; });
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected shortened-timeout session connect to succeed");
        status = session.publish(plan);
        ok &= expect(status.ok &&
                         transport.object_write_attempts.size() == 1 &&
                         std::any_of(transport.reset_calls.begin(),
                                     transport.reset_calls.end(),
                                     [](const auto& reset) {
                                         return reset.second == 0x02;
                                     }),
                     "expected a shortened REQUEST_UPDATE timeout to expire the retained object from its original availability");
    }

    {
        using Clock = std::chrono::steady_clock;
        Clock::time_point now{};
        MockTransport transport;
        transport.keep_open_streams.insert(0);
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            1, kTestTrackNamespace, "events", 1, DraftVersion::kDraft16,
            5, 0, 1, 1));
        const PublishPlan plan = make_scheduling_plan({
            {.track_name = "events", .group_id = 1, .subgroup_id = 0,
             .object_id = 0, .marker = 'L'},
        });
        bool update_queued = false;
        transport.on_try_write_object =
            [&](MockTransport& current,
                const MockTransport::ObjectWriteEvent&) {
                if (!update_queued) {
                    current.reads[0].push_back(encode_request_update_message(
                        DraftVersion::kDraft16, 3, 100, 0x02, 1));
                    now += std::chrono::milliseconds(10);
                    update_queued = true;
                    return ObjectWriteResult{
                        ObjectWriteDisposition::kWouldBlock,
                        "lengthen retained object timeout"};
                }
                return ObjectWriteResult{
                    ObjectWriteDisposition::kAccepted, {}};
            };

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            false,
                            std::chrono::seconds(1),
                            {},
                            [&now]() { return now; });
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected lengthened-timeout session connect to succeed");
        status = session.publish(plan);
        ok &= expect(status.ok &&
                         transport.object_write_attempts.size() == 2 &&
                         transport.object_write_attempts[0].stream_id ==
                             transport.object_write_attempts[1].stream_id &&
                         transport.object_write_attempts[0].bytes ==
                             transport.object_write_attempts[1].bytes &&
                         transport.object_write_attempts[1]
                                 .options.object_deadline ==
                             Clock::time_point{} +
                                 std::chrono::milliseconds(100),
                     "expected a lengthened REQUEST_UPDATE timeout to refresh only options on the retained bytes and stream");
    }

    {
        using Clock = std::chrono::steady_clock;
        Clock::time_point now{};
        MockTransport transport;
        transport.keep_open_streams.insert(1);
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        transport.reads[1].push_back(encode_subscribe_message(
            91, kTestTrackNamespace, "events", 1, DraftVersion::kDraft18,
            0, 0, 1, 1));
        PublishPlan plan = make_scheduling_plan({
            {.track_name = "events", .group_id = 1, .subgroup_id = 0,
             .object_id = 0, .marker = 'Z'},
        });
        plan.draft =
            openmoq::publisher::draft_profile(DraftVersion::kDraft18);
        bool update_queued = false;
        transport.on_try_write_object =
            [&](MockTransport& current,
                const MockTransport::ObjectWriteEvent&) {
                if (!update_queued) {
                    current.reads[1].push_back(encode_request_update_message(
                        DraftVersion::kDraft18, 93, 5, 0x02));
                    now += std::chrono::milliseconds(10);
                    update_queued = true;
                    return ObjectWriteResult{
                        ObjectWriteDisposition::kWouldBlock,
                        "arm retained draft-18 object timeout"};
                }
                return ObjectWriteResult{
                    ObjectWriteDisposition::kAccepted, {}};
            };

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            false,
                            std::chrono::seconds(1),
                            {},
                            [&now]() { return now; });
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected draft-18 zero-timeout update session connect to succeed");
        status = session.publish(plan);
        ok &= expect(status.ok &&
                         transport.object_write_attempts.size() == 1 &&
                         std::any_of(transport.reset_calls.begin(),
                                     transport.reset_calls.end(),
                                     [](const auto& reset) {
                                         return reset.second == 0x02;
                                     }),
                     "expected draft-18 zero-to-nonzero timeout update to age from immutable availability");
    }

    {
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            1, kTestTrackNamespace, "events", 1, DraftVersion::kDraft16,
            0, 0, 20, 1, 0, 1));
        const PublishPlan plan = make_scheduling_plan({
            {.track_name = "events", .group_id = 0, .subgroup_id = 0,
             .object_id = 0, .marker = 'X'},
            {.track_name = "events", .group_id = 0, .subgroup_id = 0,
             .object_id = 1, .marker = 'O'},
        });

        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected filtered-predecessor session connect to succeed");
        status = session.publish(plan);
        ok &= expect(status.ok, "expected filtered-predecessor publish to succeed");
        const std::map<std::uint8_t, ScheduledObjectIdentity> identities{
            {'X', {1, 0, 0, 0}},
            {'O', {1, 0, 0, 1}},
        };
        ok &= expect(
            scheduled_identities(transport.object_write_attempts, identities) ==
                std::vector<ScheduledObjectIdentity>({{1, 0, 0, 1}}),
            "expected an object before the subscription start not to block its eligible successor");
    }

    {
        MockTransport transport;
        transport.keep_open_streams.insert(0);
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            1, kTestTrackNamespace, "high", 1, DraftVersion::kDraft16,
            1000, 0, 1, 1));
        transport.reads[0].push_back(encode_subscribe_message(
            3, kTestTrackNamespace, "middle", 1, DraftVersion::kDraft16,
            1000, 0, 50, 1));
        transport.reads[0].push_back(encode_subscribe_message(
            5, kTestTrackNamespace, "low", 1, DraftVersion::kDraft16,
            1000, 0, 100, 1));
        const PublishPlan plan = make_scheduling_plan({
            {.track_name = "high", .group_id = 1, .subgroup_id = 0,
             .object_id = 0, .marker = 'H'},
            {.track_name = "middle", .group_id = 1, .subgroup_id = 0,
             .object_id = 0, .marker = 'M'},
            {.track_name = "low", .group_id = 1, .subgroup_id = 0,
             .object_id = 0, .marker = 'L'},
        });
        bool update_queued = false;
        transport.on_try_write_object =
            [&update_queued](MockTransport& current,
                             const MockTransport::ObjectWriteEvent& event) {
                if (!update_queued && !event.bytes.empty() &&
                    event.bytes.back() == 'H') {
                    current.reads[0].push_back(
                        encode_request_update_message(
                            DraftVersion::kDraft16, 7, 200, 0x20, 1));
                    update_queued = true;
                    return ObjectWriteResult{ObjectWriteDisposition::kWouldBlock,
                                             "update-priority test stream blocked"};
                }
                return ObjectWriteResult{ObjectWriteDisposition::kAccepted, {}};
            };

        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected update-priority session connect to succeed");
        status = session.publish(plan);
        ok &= expect(status.ok, "expected update-priority publish to succeed");
        const std::map<std::uint8_t, ScheduledObjectIdentity> identities{
            {'H', {1, 1, 0, 0}},
            {'M', {3, 1, 0, 0}},
            {'L', {5, 1, 0, 0}},
        };
        ok &= expect(
            scheduled_identities(transport.object_write_attempts, identities) ==
                std::vector<ScheduledObjectIdentity>({{1, 1, 0, 0},
                                                      {3, 1, 0, 0},
                                                      {5, 1, 0, 0},
                                                      {1, 1, 0, 0}}),
            "expected draft-16 REQUEST_UPDATE priority to reorder the not-yet-admitted retry");
        if (transport.object_write_attempts.size() >= 4) {
            ok &= expect(
                transport.object_write_attempts[0].options.transport_priority <
                    transport.object_write_attempts[3].options.transport_priority,
                "expected REQUEST_UPDATE to reprioritize the session-owned object in the transport");
        }
        const auto request_update_ok =
            openmoq::publisher::transport::encode_request_ok_message(
                DraftVersion::kDraft16, 7);
        ok &= expect(std::count_if(
                         transport.writes.begin(),
                         transport.writes.end(),
                         [&](const MockTransport::WriteEvent& write) {
                             return write.stream_id == 0 && write.bytes == request_update_ok;
                         }) == 1,
                     "expected exactly one draft-16 REQUEST_OK carrying update request id 7");
    }

    {
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            1, kTestTrackNamespace, "events", 0, DraftVersion::kDraft16,
            1000, 0, 1, 1));
        transport.reads[0].push_back(encode_request_update_message(
            DraftVersion::kDraft16, 3, 9, 0x32, 1));
        const PublishPlan plan = make_scheduling_plan({
            {.track_name = "events", .group_id = 1, .subgroup_id = 0,
             .object_id = 0, .marker = 'U'},
        });

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            false,
                            std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected draft-16 rejected-update session connect to succeed");
        status = session.publish(plan);
        ok &= expect(!status.ok && transport.last_close_code == 0x03,
                     "expected unnegotiated NEW_GROUP to close the session with PROTOCOL_VIOLATION");
        ok &= expect(std::none_of(
                         transport.writes.begin(),
                         transport.writes.end(),
                         [](const MockTransport::WriteEvent& write) {
                             const auto type = message_type(write.bytes);
                             return type == 0x05 || type == 0x0b;
                         }),
                     "expected unnegotiated NEW_GROUP not to emit REQUEST_ERROR or PUBLISH_DONE");
        ok &= expect(transport.object_write_attempts.empty(),
                     "expected rejected update not to admit subscription objects");
    }

    for (const DraftVersion draft :
         {DraftVersion::kDraft16, DraftVersion::kDraft18, DraftVersion::kDraft21, DraftVersion::kDraft22}) {
        MockTransport transport;
        const std::uint64_t subscription_request_id =
            draft == DraftVersion::kDraft16 ? 1 : 91;
        const std::uint64_t update_request_id =
            draft == DraftVersion::kDraft16 ? 3 : 93;
        const std::uint64_t response_stream_id =
            draft == DraftVersion::kDraft16 ? 0 : 1;
        if (draft == DraftVersion::kDraft16) {
            queue_draft16_scheduling_prefix(transport);
            transport.reads[0].push_back(encode_subscribe_message(
                subscription_request_id,
                kTestTrackNamespace,
                "events",
                1,
                draft,
                1000,
                0,
                1,
                1));
            transport.reads[0].push_back(
                encode_request_update_authorization_message(
                    draft, update_request_id, subscription_request_id));
        } else {
            transport.reads[3].push_back(encode_draft18_setup_response());
            transport.reads[0].push_back(
                encode_publish_namespace_ok_message(draft, 0));
            transport.reads[1].push_back(encode_subscribe_message(
                subscription_request_id,
                kTestTrackNamespace,
                "events",
                1,
                draft,
                1000,
                0,
                1,
                1));
            transport.reads[1].push_back(
                encode_request_update_authorization_message(
                    draft, update_request_id, std::nullopt));
        }
        PublishPlan plan = make_scheduling_plan({
            {.track_name = "events", .group_id = 1, .subgroup_id = 0,
             .object_id = 0, .marker = 'A'},
        });
        plan.draft = openmoq::publisher::draft_profile(draft);

        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected repeated-authorization update session connect to succeed");
        status = session.publish(plan);
        ok &= expect(status.ok &&
                         transport.object_write_attempts.size() == 1,
                     "expected repeated valid AUTHORIZATION_TOKEN parameters to preserve the subscription");
        const auto expected_ok =
            openmoq::publisher::transport::encode_request_ok_message(
                draft, update_request_id);
        ok &= expect(std::count_if(
                         transport.writes.begin(),
                         transport.writes.end(),
                         [&](const MockTransport::WriteEvent& write) {
                             return write.stream_id == response_stream_id &&
                                    write.bytes == expected_ok;
                         }) == 1,
                     "expected repeated valid AUTHORIZATION_TOKEN parameters to receive REQUEST_OK");
    }

    for (const DraftVersion draft :
         {DraftVersion::kDraft16, DraftVersion::kDraft18, DraftVersion::kDraft21, DraftVersion::kDraft22}) {
        for (const std::uint64_t parameter_type : {0x03ULL, 0x21ULL}) {
            MockTransport transport;
            const std::uint64_t subscription_request_id =
                draft == DraftVersion::kDraft16 ? 1 : 91;
            const std::uint64_t update_request_id =
                draft == DraftVersion::kDraft16 ? 3 : 93;
            if (draft == DraftVersion::kDraft16) {
                queue_draft16_scheduling_prefix(transport);
                transport.reads[0].push_back(encode_subscribe_message(
                    subscription_request_id,
                    kTestTrackNamespace,
                    "events",
                    1,
                    draft,
                    1000,
                    0,
                    1,
                    1));
                transport.reads[0].push_back(
                    encode_malformed_request_update_parameter(
                        draft,
                        update_request_id,
                        subscription_request_id,
                        parameter_type));
            } else {
                transport.reads[3].push_back(encode_draft18_setup_response());
                transport.reads[0].push_back(
                    encode_publish_namespace_ok_message(draft, 0));
                transport.reads[1].push_back(encode_subscribe_message(
                    subscription_request_id,
                    kTestTrackNamespace,
                    "events",
                    1,
                    draft,
                    1000,
                    0,
                    1,
                    1));
                transport.reads[1].push_back(
                    encode_malformed_request_update_parameter(
                        draft,
                        update_request_id,
                        std::nullopt,
                        parameter_type));
            }
            PublishPlan plan = make_scheduling_plan({
                {.track_name = "events", .group_id = 1,
                 .subgroup_id = 0, .object_id = 0, .marker = 'E'},
            });
            plan.draft = openmoq::publisher::draft_profile(draft);

            MoqtSession session(transport,
                                std::string(kTestTrackNamespace),
                                false,
                                false,
                                false,
                                false,
                                std::chrono::seconds(1));
            ok &= expect(session.connect(endpoint, tls).ok,
                         "expected malformed update session connect to succeed");
            status = session.publish(plan);
            ok &= expect(!status.ok && transport.last_close_code == 0x06,
                         "expected malformed known REQUEST_UPDATE key/value encoding to close with KEY_VALUE_FORMATTING_ERROR");
        }
    }

    for (const DraftVersion draft :
         {DraftVersion::kDraft16, DraftVersion::kDraft18, DraftVersion::kDraft21, DraftVersion::kDraft22}) {
        MockTransport transport;
        const std::uint64_t subscription_request_id =
            draft == DraftVersion::kDraft16 ? 1 : 91;
        const std::uint64_t update_request_id =
            draft == DraftVersion::kDraft16 ? 3 : 93;
        if (draft == DraftVersion::kDraft16) {
            queue_draft16_scheduling_prefix(transport);
            transport.reads[0].push_back(encode_subscribe_message(
                subscription_request_id,
                kTestTrackNamespace,
                "events",
                1,
                draft,
                1000,
                0,
                1,
                1));
            transport.reads[0].push_back(
                encode_duplicate_request_update_parameter(
                    draft,
                    update_request_id,
                    subscription_request_id));
        } else {
            transport.reads[3].push_back(encode_draft18_setup_response());
            transport.reads[0].push_back(
                encode_publish_namespace_ok_message(draft, 0));
            transport.reads[1].push_back(encode_subscribe_message(
                subscription_request_id,
                kTestTrackNamespace,
                "events",
                1,
                draft,
                1000,
                0,
                1,
                1));
            transport.reads[1].push_back(
                encode_duplicate_request_update_parameter(
                    draft,
                    update_request_id,
                    std::nullopt));
        }
        PublishPlan plan = make_scheduling_plan({
            {.track_name = "events", .group_id = 1,
             .subgroup_id = 0, .object_id = 0, .marker = 'E'},
        });
        plan.draft = openmoq::publisher::draft_profile(draft);

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            false,
                            std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected duplicate update session connect to succeed");
        status = session.publish(plan);
        ok &= expect(!status.ok && transport.last_close_code == 0x03,
                     "expected duplicate non-repeatable REQUEST_UPDATE parameter to close with PROTOCOL_VIOLATION");
    }

    {
        MockTransport transport;
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        transport.reads[1].push_back(encode_subscribe_message(
            91,
            kTestTrackNamespace,
            "events",
            1,
            DraftVersion::kDraft18,
            1000,
            0,
            1,
            1));
        transport.reads[1].push_back(
            encode_draft18_request_update_delta_overflow(93));
        PublishPlan plan = make_scheduling_plan({
            {.track_name = "events", .group_id = 1,
             .subgroup_id = 0, .object_id = 0, .marker = 'E'},
        });
        plan.draft =
            openmoq::publisher::draft_profile(DraftVersion::kDraft18);

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            false,
                            std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected overflowing update session connect to succeed");
        status = session.publish(plan);
        ok &= expect(!status.ok && transport.last_close_code == 0x03,
                     "expected draft-18 REQUEST_UPDATE parameter delta overflow to close with PROTOCOL_VIOLATION");
    }

    {
        MockTransport transport;
        transport.keep_open_streams.insert(0);
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            1, kTestTrackNamespace, "events", 1, DraftVersion::kDraft16,
            1000, 0, 1, 1));
        const PublishPlan plan = make_scheduling_plan({
            {.track_name = "events", .group_id = 1, .subgroup_id = 0,
             .object_id = 0, .marker = 'X'},
            {.track_name = "events", .group_id = 1, .subgroup_id = 0,
             .object_id = 1, .marker = 'Y'},
        });
        bool update_queued = false;
        transport.on_try_write_object =
            [&update_queued](MockTransport& current,
                             const MockTransport::ObjectWriteEvent& event) {
                if (!update_queued && !event.bytes.empty() &&
                    event.bytes.back() == 'X') {
                    current.reads[0].push_back(encode_request_update_filter_message(
                        DraftVersion::kDraft16, 3, 1, 0x03, 1, 1));
                    update_queued = true;
                    return ObjectWriteResult{ObjectWriteDisposition::kWouldBlock,
                                             "filter-update predecessor blocked"};
                }
                return ObjectWriteResult{ObjectWriteDisposition::kAccepted, {}};
            };

        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected filter-update session connect to succeed");
        status = session.publish(plan);
        ok &= expect(status.ok, "expected narrowed filter update to succeed");
        const std::map<std::uint8_t, ScheduledObjectIdentity> identities{
            {'X', {1, 1, 0, 0}},
            {'Y', {1, 1, 0, 1}},
        };
        ok &= expect(
            scheduled_identities(transport.object_write_attempts, identities) ==
                std::vector<ScheduledObjectIdentity>({{1, 1, 0, 0},
                                                      {1, 1, 0, 1}}),
            "expected a newly excluded would-block object to be dropped before its valid successor");
        ok &= expect(transport.reset_calls.empty(),
                     "expected successful filter narrowing not to reset already-admitted subgroup bytes");
    }

    {
        MockTransport transport;
        transport.keep_open_streams.insert(1);
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        transport.reads[1].push_back(encode_subscribe_message(
            91, kTestTrackNamespace, "events", 1, DraftVersion::kDraft18,
            1000, 0, 1, 1));
        PublishPlan plan = make_scheduling_plan({
            {.track_name = "events", .group_id = 1, .subgroup_id = 0,
             .object_id = 0, .marker = 'R'},
        });
        plan.draft = openmoq::publisher::draft_profile(DraftVersion::kDraft18);

        bool update_queued = false;
        transport.on_try_write_object =
            [&update_queued](MockTransport& current,
                             const MockTransport::ObjectWriteEvent& event) {
                if (!update_queued && !event.bytes.empty() &&
                    event.bytes.back() == 'R') {
                    current.reads[1].push_back(encode_request_update_message(
                        DraftVersion::kDraft18, 93, 200, 0x20));
                    update_queued = true;
                    return ObjectWriteResult{ObjectWriteDisposition::kWouldBlock,
                                             "retained request stream update pending"};
                }
                return ObjectWriteResult{ObjectWriteDisposition::kAccepted, {}};
            };

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            false,
                            std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected draft-18 retained-update session connect to succeed");
        status = session.publish(plan);
        ok &= expect(status.ok,
                     "expected draft-18 REQUEST_UPDATE on retained SUBSCRIBE stream to succeed");
        ok &= expect(
            transport.reliable_stream_priorities ==
                std::vector<std::pair<std::uint64_t, std::uint8_t>>{{2, 0}, {0, 1}, {1, 1}},
            "expected draft-18 session to assign control, local request, and peer request roles explicitly");
        const auto expected_ok =
            openmoq::publisher::transport::encode_request_ok_message(
                DraftVersion::kDraft18, 93);
        ok &= expect(std::count_if(
                         transport.writes.begin(),
                         transport.writes.end(),
                         [&](const MockTransport::WriteEvent& write) {
                             return write.stream_id == 1 && write.bytes == expected_ok;
                         }) == 1,
                     "expected exactly one draft-18 REQUEST_OK without a request id on retained stream 1");
        ok &= expect(transport.object_write_attempts.size() == 2 &&
                         transport.object_write_attempts[0].stream_id ==
                             transport.object_write_attempts[1].stream_id &&
                         transport.object_write_attempts[0].options.transport_priority <
                             transport.object_write_attempts[1].options.transport_priority,
                     "expected retained draft-18 update to reprioritize the same session-owned object");
    }

    {
        MockTransport transport;
        transport.keep_open_streams.insert(0);
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            1, kTestTrackNamespace, "events", 1, DraftVersion::kDraft16,
            1000, 0, 1, 1));
        const PublishPlan plan = make_scheduling_plan({
            {.track_name = "events", .group_id = 1, .subgroup_id = 0,
             .object_id = 0, .marker = 'F'},
        });
        std::size_t attempts = 0;
        bool pause_queued = false;
        std::size_t reads_after_pause = 0;
        std::size_t attempts_when_resume_queued = 0;
        transport.on_try_write_object =
            [&](MockTransport& current,
                const MockTransport::ObjectWriteEvent&) {
                ++attempts;
                if (!pause_queued) {
                    current.reads[0].push_back(encode_request_update_message(
                        DraftVersion::kDraft16, 3, 0, 0x10, 1));
                    pause_queued = true;
                    return ObjectWriteResult{
                        ObjectWriteDisposition::kWouldBlock,
                        "pause retained candidate"};
                }
                return ObjectWriteResult{ObjectWriteDisposition::kAccepted, {}};
            };
        transport.on_read = [&](MockTransport& current, std::uint64_t stream_id) {
            if (!pause_queued || stream_id != 0 || ++reads_after_pause != 3) {
                return;
            }
            attempts_when_resume_queued = attempts;
            current.reads[0].push_back(encode_request_update_message(
                DraftVersion::kDraft16, 5, 1, 0x10, 1));
        };

        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected draft-16 Forward park/resume session connect to succeed");
        status = session.publish(plan);
        ok &= expect(status.ok,
                     "expected draft-16 Forward park/resume update sequence to succeed");
        ok &= expect(attempts_when_resume_queued == 1 && attempts == 2,
                     "expected draft-16 Forward 1-to-0 to park and 0-to-1 to resume the retained candidate");
    }

    {
        MockTransport transport;
        transport.keep_open_streams.insert(1);
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        transport.reads[1].push_back(encode_subscribe_message(
            91, kTestTrackNamespace, "events", 1, DraftVersion::kDraft18,
            1000, 0, 1, 1));
        PublishPlan plan = make_scheduling_plan({
            {.track_name = "events", .group_id = 1, .subgroup_id = 0,
             .object_id = 0, .marker = 'F'},
        });
        plan.draft = openmoq::publisher::draft_profile(DraftVersion::kDraft18);
        std::size_t attempts = 0;
        bool pause_queued = false;
        std::size_t reads_after_pause = 0;
        std::size_t attempts_when_resume_queued = 0;
        transport.on_try_write_object =
            [&](MockTransport& current,
                const MockTransport::ObjectWriteEvent&) {
                ++attempts;
                if (!pause_queued) {
                    current.reads[1].push_back(encode_request_update_message(
                        DraftVersion::kDraft18, 93, 0, 0x10));
                    pause_queued = true;
                    return ObjectWriteResult{
                        ObjectWriteDisposition::kWouldBlock,
                        "pause retained candidate"};
                }
                return ObjectWriteResult{ObjectWriteDisposition::kAccepted, {}};
            };
        transport.on_read = [&](MockTransport& current, std::uint64_t stream_id) {
            if (!pause_queued || stream_id != 1 || ++reads_after_pause != 3) {
                return;
            }
            attempts_when_resume_queued = attempts;
            current.reads[1].push_back(encode_request_update_message(
                DraftVersion::kDraft18, 95, 1, 0x10));
        };

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            false,
                            std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected draft-18 Forward park/resume session connect to succeed");
        status = session.publish(plan);
        ok &= expect(status.ok,
                     "expected draft-18 Forward park/resume update sequence to succeed");
        ok &= expect(attempts_when_resume_queued == 1 && attempts == 2,
                     "expected draft-18 Forward 1-to-0 to park and 0-to-1 to resume the retained candidate");
    }

    for (const DraftVersion draft :
         {DraftVersion::kDraft16, DraftVersion::kDraft18, DraftVersion::kDraft21, DraftVersion::kDraft22}) {
        MockTransport transport;
        const std::uint64_t request_stream_id =
            draft == DraftVersion::kDraft16 ? 0 : 1;
        if (draft == DraftVersion::kDraft16) {
            transport.keep_open_streams.insert(0);
            queue_draft16_scheduling_prefix(transport);
            transport.reads[0].push_back(encode_subscribe_message(
                1, kTestTrackNamespace, "initially-paused", 0, draft,
                1000, 0, 1, 1));
        } else {
            transport.keep_open_streams.insert(1);
            transport.reads[3].push_back(encode_draft18_setup_response());
            transport.reads[0].push_back(
                encode_publish_namespace_ok_message(draft, 0));
            transport.reads[1].push_back(encode_subscribe_message(
                91, kTestTrackNamespace, "initially-paused", 0, draft,
                1000, 0, 1, 1));
        }
        PublishPlan plan = make_scheduling_plan({
            {.track_name = "initially-paused", .group_id = 1,
             .subgroup_id = 0, .object_id = 0, .marker = 'I'},
        });
        plan.draft = openmoq::publisher::draft_profile(draft);
        std::size_t request_reads = 0;
        bool resume_queued = false;
        std::size_t attempts_before_resume = 0;
        transport.on_read = [&](MockTransport& current,
                                std::uint64_t stream_id) {
            if (stream_id != request_stream_id) {
                return;
            }
            ++request_reads;
            const std::size_t resume_read =
                draft == DraftVersion::kDraft16 ? 5 : 3;
            if (request_reads != resume_read) {
                return;
            }
            attempts_before_resume = current.object_write_attempts.size();
            resume_queued = true;
            current.reads[request_stream_id].push_back(
                encode_request_update_message(
                    draft,
                    draft == DraftVersion::kDraft16 ? 3 : 93,
                    1,
                    0x10,
                    draft == DraftVersion::kDraft16
                        ? std::optional<std::uint64_t>{1}
                        : std::nullopt));
        };

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            false,
                            std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected initial Forward=0 session connect to succeed");
        status = session.publish(plan);
        ok &= expect(status.ok && resume_queued &&
                         attempts_before_resume == 0 &&
                         transport.object_write_attempts.size() == 1,
                     "expected initial Forward=0 to stay parked until REQUEST_UPDATE resumes it");
    }

    {
        MockTransport transport;
        transport.keep_open_streams.insert(0);
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            1, kTestTrackNamespace, "pending-paused", 1,
            DraftVersion::kDraft16, 1000, 0, 1, 1));
        transport.reads[0].push_back(encode_request_update_message(
            DraftVersion::kDraft16, 3, 0, 0x10, 1));
        const PublishPlan plan = make_scheduling_plan({
            {.track_name = "pending-paused", .group_id = 1,
             .subgroup_id = 0, .object_id = 0, .marker = 'P'},
        });
        std::size_t control_reads = 0;
        bool resume_queued = false;
        std::size_t attempts_before_resume = 0;
        transport.on_read = [&](MockTransport& current,
                                std::uint64_t stream_id) {
            if (stream_id != 0 || ++control_reads != 6) {
                return;
            }
            attempts_before_resume = current.object_write_attempts.size();
            resume_queued = true;
            current.reads[0].push_back(encode_request_update_message(
                DraftVersion::kDraft16, 5, 1, 0x10, 1));
        };

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            false,
                            std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected pending Forward=0 session connect to succeed");
        status = session.publish(plan);
        ok &= expect(status.ok && resume_queued &&
                         attempts_before_resume == 0 &&
                         transport.object_write_attempts.size() == 1,
                     "expected draft-16 pending Forward=0 update to seed scheduler pause state");
    }

    {
        MockTransport transport;
        transport.keep_open_streams.insert(1);
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        std::vector<std::uint8_t> coalesced = encode_subscribe_message(
            91, kTestTrackNamespace, "events", 1, DraftVersion::kDraft18,
            1000, 0, 100, 1);
        append_bytes(coalesced,
                     encode_request_update_message(
                         DraftVersion::kDraft18, 93, 7, 0x20));
        transport.reads[1].push_back(std::move(coalesced));

        PublishPlan plan = make_scheduling_plan({
            {.track_name = "events", .group_id = 1, .subgroup_id = 0,
             .object_id = 0, .marker = 'C'},
        });
        plan.draft = openmoq::publisher::draft_profile(DraftVersion::kDraft18);

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            false,
                            std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected coalesced draft-18 request session connect to succeed");
        status = session.publish(plan);
        ok &= expect(status.ok,
                     "expected coalesced SUBSCRIBE and REQUEST_UPDATE frames to succeed");
        ok &= expect(transport.object_write_attempts.size() == 1 &&
                         transport.object_write_attempts.front()
                                 .options.transport_priority ==
                             openmoq::publisher::transport::
                                 priority_scheduler_internal::
                                     object_transport_priority_for_testing(7, 128),
                     "expected retained coalesced REQUEST_UPDATE to affect first object admission");
        const auto update_ok =
            openmoq::publisher::transport::encode_request_ok_message(
                DraftVersion::kDraft18, 93);
        ok &= expect(std::count_if(
                         transport.writes.begin(),
                         transport.writes.end(),
                         [&](const MockTransport::WriteEvent& write) {
                             return write.stream_id == 1 &&
                                    write.bytes == update_ok;
                         }) == 1,
                     "expected exactly one response to the coalesced REQUEST_UPDATE frame");
    }

    {
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            2, kTestTrackNamespace, "events", 0, DraftVersion::kDraft16));
        const PublishPlan plan = make_scheduling_plan({
            {.track_name = "events", .group_id = 1, .subgroup_id = 0,
             .object_id = 0, .marker = 'P'},
        });

        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected draft-16 parity session connect to succeed");
        status = session.publish(plan);
        ok &= expect(!status.ok && transport.last_close_code == 0x04,
                     "expected draft-16 peer request parity failure to close with INVALID_REQUEST_ID");
    }

    {
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            1, kTestTrackNamespace, "events", 1, DraftVersion::kDraft16,
            0, 0, 20, 1, 0, 0, 0x04, 1));
        transport.reads[0].push_back(encode_request_update_filter_message(
            DraftVersion::kDraft16, 3, 1, 0x04, 0, 0, 4));
        const PublishPlan plan = make_scheduling_plan({
            {.track_name = "events", .group_id = 3, .subgroup_id = 0,
             .object_id = 7, .marker = 'E'},
        });

        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected draft-16 end-extension session connect to succeed");
        status = session.publish(plan);
        ok &= expect(status.ok,
                     "expected draft-16 subscription end extension to succeed");
        const auto expected_ok =
            openmoq::publisher::transport::encode_request_ok_message(
                DraftVersion::kDraft16, 3, 3, 7);
        ok &= expect(std::count_if(
                         transport.writes.begin(),
                         transport.writes.end(),
                         [&](const MockTransport::WriteEvent& write) {
                             return write.stream_id == 0 &&
                                    write.bytes == expected_ok;
                         }) == 1,
                     "expected draft-16 end-extension REQUEST_OK to include current LARGEST_OBJECT");
    }

    {
        MockTransport transport;
        transport.keep_open_streams.insert(1);
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        std::vector<std::uint8_t> coalesced = encode_subscribe_message(
            91, kTestTrackNamespace, "events", 1, DraftVersion::kDraft18,
            0, 0, 20, 1, 0, 0, 0x04, 1);
        append_bytes(coalesced, encode_request_update_filter_message(
                                    DraftVersion::kDraft18,
                                    93,
                                    std::nullopt,
                                    0x04,
                                    0,
                                    0,
                                    4));
        transport.reads[1].push_back(std::move(coalesced));
        PublishPlan plan = make_scheduling_plan({
            {.track_name = "events", .group_id = 1, .subgroup_id = 0,
             .object_id = 0, .marker = 'A'},
            {.track_name = "events", .group_id = 3, .subgroup_id = 0,
             .object_id = 7, .marker = 'E'},
        });
        plan.draft = openmoq::publisher::draft_profile(DraftVersion::kDraft18);

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            false,
                            std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected draft-18 end-extension session connect to succeed");
        status = session.publish(plan);
        ok &= expect(status.ok,
                     "expected draft-18 subscription end extension to succeed");
        const auto expected_ok =
            openmoq::publisher::transport::encode_request_ok_message(
                DraftVersion::kDraft18, 93, 3, 7);
        ok &= expect(std::count_if(
                         transport.writes.begin(),
                         transport.writes.end(),
                         [&](const MockTransport::WriteEvent& write) {
                             return write.stream_id == 1 &&
                                    write.bytes == expected_ok;
                         }) == 1,
                     "expected draft-18 end-extension REQUEST_OK to include current LARGEST_OBJECT without an id");
    }

    {
        // Draft-21: raising only EndObject within the same End Group extends the
        // subscription end (§9.5.1), so REQUEST_OK must carry LARGEST_OBJECT.
        MockTransport transport;
        transport.keep_open_streams.insert(1);
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft21, 0));
        transport.reads[1].push_back(encode_subscribe_message(
            91, kTestTrackNamespace, "events", 1, DraftVersion::kDraft21,
            0, 0, 20, 1, 0, 0, 0x04, 1, std::size_t{0}));
        bool update_queued = false;
        transport.on_try_write_object = [&](MockTransport& current,
                                            const MockTransport::ObjectWriteEvent&) {
            if (!update_queued) {
                current.reads[1].push_back(encode_request_update_filter_message(
                    DraftVersion::kDraft21, 93, std::nullopt, 0x04, 0, 0, 1, std::size_t{5}));
                update_queued = true;
            }
            return ObjectWriteResult{ObjectWriteDisposition::kAccepted, {}};
        };
        PublishPlan plan = make_scheduling_plan({
            {.track_name = "events", .group_id = 1, .subgroup_id = 0, .object_id = 0, .marker = 'A'},
            {.track_name = "events", .group_id = 3, .subgroup_id = 0, .object_id = 7, .marker = 'E'},
        });
        plan.draft = openmoq::publisher::draft_profile(DraftVersion::kDraft21);
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, false,
                            std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "expected draft-21 EndObject extension connect to succeed");
        status = session.publish(plan);
        ok &= expect(status.ok, "expected draft-21 EndObject extension to succeed: " + status.message);
        const auto expected_ok =
            openmoq::publisher::transport::encode_request_ok_message(DraftVersion::kDraft21, 93, 1, 0);
        ok &= expect(std::count_if(transport.writes.begin(), transport.writes.end(),
                                   [&](const MockTransport::WriteEvent& write) {
                                       return write.stream_id == 1 && write.bytes == expected_ok;
                                   }) == 1,
                     "expected draft-21 EndObject-only extension REQUEST_OK to include the largest sent object");
    }

    {
        // Draft-21 #1833 (section 3.3.1): a publisher does not end a subscription
        // because the Largest Object passes the end of its Location Filter. With
        // paced publishing the track continues after the filter end at group 1,
        // so PUBLISH_DONE waits until the track's last object is published.
        constexpr DraftVersion draft = DraftVersion::kDraft21;
        const auto ticks = std::make_shared<std::atomic<std::int64_t>>(0);
        const auto origin = std::chrono::steady_clock::time_point{} + std::chrono::hours(1);
        const openmoq::publisher::transport::NowFunction clock = [ticks, origin] {
            return origin + std::chrono::milliseconds(ticks->fetch_add(1));
        };
        MockTransport transport;
        transport.write_clock = [ticks, origin] { return origin + std::chrono::milliseconds(ticks->load()); };
        transport.keep_open_streams.insert(1);
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
        transport.reads[1].push_back(encode_subscribe_message(
            91, kTestTrackNamespace, "events", 1, draft, 0, 0, 20, 1, 0, 0, 0x04, 1));
        PublishPlan plan = make_scheduling_plan({
            {.track_name = "events", .group_id = 1, .subgroup_id = 0, .object_id = 0, .media_time_us = 0, .marker = 'A'},
            {.track_name = "events", .group_id = 2, .subgroup_id = 0, .object_id = 0, .media_time_us = 200000, .marker = 'B'},
            {.track_name = "events", .group_id = 3, .subgroup_id = 0, .object_id = 0, .media_time_us = 400000, .marker = 'C'},
            {.track_name = "events", .group_id = 4, .subgroup_id = 0, .object_id = 0, .media_time_us = 600000, .marker = 'D'},
        });
        plan.draft = openmoq::publisher::draft_profile(draft);
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, /*paced=*/true,
                            /*loop=*/false, std::chrono::seconds(5), {}, clock);
        ok &= expect(session.connect(endpoint, tls).ok, "expected draft-21 filter-end connect to succeed");
        status = session.publish(plan);
        ok &= expect(status.ok, "expected draft-21 filter-end publish to succeed: " + status.message);
        std::optional<std::chrono::steady_clock::time_point> done_at;
        for (const auto& write : transport.writes) {
            if (write.stream_id == 1 && !write.bytes.empty() && write.bytes[0] == 0x0b) {
                done_at = write.at;
            }
        }
        ok &= expect(done_at.has_value(), "expected draft-21 bounded subscription to end with PUBLISH_DONE");
        ok &= expect(done_at.has_value() && *done_at >= origin + std::chrono::milliseconds(600),
                     "expected draft-21 PUBLISH_DONE to wait for the track's last object, not the filter end");
    }

    {
        // VOD ack site: an end-extending REQUEST_UPDATE reports LARGEST_OBJECT,
        // so FILL_PARAMETERS on it must open, then reset, a fill fetch stream.
        constexpr DraftVersion draft = DraftVersion::kDraft21;
        MockTransport transport;
        transport.keep_open_streams.insert(1);
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
        transport.reads[1].push_back(encode_subscribe_message(
            91, kTestTrackNamespace, "events", 1, draft, 0, 0, 20, 1, 0, 0, 0x04, 1));
        std::vector<std::uint8_t> update_payload = encode_moqint(draft, 93);
        append_bytes(update_payload, encode_moqint(draft, 2));
        append_bytes(update_payload, encode_moqint(draft, 0x21));  // LOCATION_FILTER {0,0,4}
        const std::vector<std::uint8_t> filter =
            encode_draft18_family_filter_value(draft, 0x04, 0, 0, 4);
        if (draft != DraftVersion::kDraft22) {  // draft-22 LOCATION_FILTER carries no Length
            append_bytes(update_payload, encode_moqint(draft, filter.size()));
        }
        append_bytes(update_payload, filter);
        append_bytes(update_payload, encode_moqint(draft, 0x23 - 0x21));  // FILL_PARAMETERS
        append_bytes(update_payload, encode_moqint(draft, 1));  // Length
        append_bytes(update_payload, encode_moqint(draft, 0));  // Number of Parameters
        std::vector<std::uint8_t> update_message = encode_moqint(draft, 0x02);
        append_be16(update_message, static_cast<std::uint16_t>(update_payload.size()));
        append_bytes(update_message, update_payload);
        bool update_queued = false;
        transport.on_try_write_object = [&](MockTransport& current,
                                            const MockTransport::ObjectWriteEvent&) {
            if (!update_queued) {
                current.reads[1].push_back(update_message);
                update_queued = true;
            }
            return ObjectWriteResult{ObjectWriteDisposition::kAccepted, {}};
        };
        PublishPlan plan = make_scheduling_plan({
            {.track_name = "events", .group_id = 1, .subgroup_id = 0, .object_id = 0, .marker = 'A'},
            {.track_name = "events", .group_id = 3, .subgroup_id = 0, .object_id = 7, .marker = 'E'},
        });
        plan.draft = openmoq::publisher::draft_profile(draft);
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, false,
                            std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "expected draft-21 VOD fill connect to succeed");
        status = session.publish(plan);
        ok &= expect(status.ok, "expected draft-21 VOD fill publish to succeed: " + status.message);
        std::optional<std::uint64_t> fill_stream;
        for (const auto& write : transport.writes) {
            if (write.bytes == std::vector<std::uint8_t>{0x05, 93}) {
                fill_stream = write.stream_id;
            }
        }
        ok &= expect(fill_stream.has_value() &&
                         std::find(transport.reset_calls.begin(), transport.reset_calls.end(),
                                   std::pair<std::uint64_t, std::uint64_t>{*fill_stream, 0x00}) !=
                             transport.reset_calls.end(),
                     "expected the draft-21 VOD end-extension ack to open and reset a fill fetch stream");
    }

    {
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            3, kTestTrackNamespace, "events", 0, DraftVersion::kDraft16));
        const PublishPlan plan = make_scheduling_plan({
            {.track_name = "events", .group_id = 1, .subgroup_id = 0,
             .object_id = 0, .marker = 'S'},
        });

        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected draft-16 sequence session connect to succeed");
        status = session.publish(plan);
        ok &= expect(!status.ok && transport.last_close_code == 0x04,
                     "expected draft-16 skipped peer request id to close with INVALID_REQUEST_ID");
    }

    {
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            101, kTestTrackNamespace, "events", 0, DraftVersion::kDraft16));
        const PublishPlan plan = make_scheduling_plan({
            {.track_name = "events", .group_id = 1, .subgroup_id = 0,
             .object_id = 0, .marker = 'L'},
        });

        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected draft-16 request-limit session connect to succeed");
        status = session.publish(plan);
        ok &= expect(!status.ok && transport.last_close_code == 0x07,
                     "expected draft-16 advertised request limit failure to close with TOO_MANY_REQUESTS");
    }

    {
        MockTransport transport;
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        transport.reads[1].push_back(encode_subscribe_message(
            92, kTestTrackNamespace, "events", 0, DraftVersion::kDraft18));
        PublishPlan plan = make_scheduling_plan({
            {.track_name = "events", .group_id = 1, .subgroup_id = 0,
             .object_id = 0, .marker = 'P'},
        });
        plan.draft = openmoq::publisher::draft_profile(DraftVersion::kDraft18);

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            false,
                            std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected draft-18 parity session connect to succeed");
        status = session.publish(plan);
        ok &= expect(!status.ok && transport.last_close_code == 0x04,
                     "expected draft-18 peer request parity failure to close with INVALID_REQUEST_ID");
    }

    {
        MockTransport transport;
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        transport.reads[1].push_back(encode_subscribe_message(
            91, kTestTrackNamespace, "events", 0, DraftVersion::kDraft18));
        transport.reads[5].push_back(encode_subscribe_message(
            91, kTestTrackNamespace, "events", 0, DraftVersion::kDraft18));
        PublishPlan plan = make_scheduling_plan({
            {.track_name = "events", .group_id = 1, .subgroup_id = 0,
             .object_id = 0, .marker = 'D'},
        });
        plan.draft = openmoq::publisher::draft_profile(DraftVersion::kDraft18);

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            false,
                            std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected draft-18 duplicate-id session connect to succeed");
        status = session.publish(plan);
        ok &= expect(!status.ok && transport.last_close_code == 0x04,
                     "expected duplicate draft-18 peer request id to close with INVALID_REQUEST_ID");
    }

    {
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            1, kTestTrackNamespace, "events", 1, DraftVersion::kDraft16,
            0, 0, 0, 1));
        const PublishPlan plan = make_scheduling_plan({
            {.track_name = "events", .group_id = 5, .subgroup_id = 0,
             .object_id = 0, .marker = 'Z'},
        });

        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected zero-timeout admission session connect to succeed");
        status = session.publish(plan);
        ok &= expect(status.ok, "expected zero-timeout object publish to succeed");
        ok &= expect(transport.object_write_attempts.size() == 1,
                     "expected a timeout-free object to use bounded try_write_object");
        if (!transport.object_write_attempts.empty()) {
            const auto& options = transport.object_write_attempts.front().options;
            ok &= expect(!options.object_deadline.has_value() &&
                             !options.subgroup_deadline.has_value(),
                         "expected zero timeout to retain absent object and subgroup deadlines");
            ok &= expect(options.transport_priority >= 2,
                         "expected object traffic never to outrank control or request classes");
        }
    }

    {
        MockTransport transport;
        transport.reads[3].push_back(encode_setup_message({
            .draft = DraftVersion::kDraft17,
        }));
        transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft17, 0));
        transport.reads[4].push_back(
            encode_publish_ok_message(DraftVersion::kDraft17, 2, 1));
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "events"}},
            .next_object = []() -> std::optional<LiveObject> {
                return std::nullopt;
            },
        };
        MoqtSession session(
            transport, std::string(kTestTrackNamespace), true, false, false,
            std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected draft-17 priority-isolation session connect to succeed");
        status = session.publish_live_objects(source, DraftVersion::kDraft17);
        ok &= expect(status.ok,
                     "expected draft-17 priority-isolation publish to succeed: " + status.message);
        ok &= expect(transport.reliable_stream_priorities.empty(),
                     "expected draft-17 reliable writes to retain archived transport behavior");
    }

    {
        MockTransport transport;
        transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft14,
            .max_request_id = 8,
        }));
        queue_subscribe_requests(transport, DraftVersion::kDraft14, kTestTrackNamespace, {{1, "catalog"}, {3, "vide_1"}});
        MoqtSession session(transport, std::string(kTestTrackNamespace), false);

        auto status = session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected session connect to succeed");

        const PublishPlan materialized =
            materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft14), source_bytes);

        status = session.publish(materialized);
        ok &= expect(status.ok, "expected publish to succeed with relay subscribe flow");
        ok &= expect(transport.reliable_stream_priorities.empty(),
                     "expected draft-14 reliable writes to retain archived transport behavior");
        ok &= expect(transport.writes.size() == 9,
                     "expected setup, namespace, two subscribe_ok, two object streams, two publish_done, namespace_done");
        ok &= expect(!transport.writes[0].bytes.empty() && transport.writes[0].bytes.front() == 0x20,
                     "expected binary CLIENT_SETUP message type");
        authority.clear();
        path.clear();
        max_request_id = 1;
        ok &= expect(
            decode_setup_fields(transport.writes[0].bytes,
                                DraftVersion::kDraft14,
                                openmoq::publisher::transport::TransportKind::kRawQuic,
                                authority,
                                path,
                                max_request_id),
                     "expected draft-14 CLIENT_SETUP to decode");
        ok &= expect(authority == "example.com:4433", "expected draft-14 CLIENT_SETUP authority");
        ok &= expect(path == "/", "expected draft-14 CLIENT_SETUP path");
        ok &= expect(max_request_id == kExpectedClientMaxRequestId, "expected draft-14 CLIENT_SETUP max_request_id");
        ok &= expect(message_type(transport.writes[1].bytes) == 0x06, "expected PUBLISH_NAMESPACE");
        ok &= expect(transport.writes[1].bytes == std::vector<std::uint8_t>({0x06, 0x00, 0x0b, 0x00, 0x01, 0x07, 0x69, 0x6e,
                                                                             0x74, 0x65, 0x72, 0x6f, 0x70, 0x00}),
                     "expected namespace write to use the configured track namespace");
        ok &= expect(message_type(transport.writes[2].bytes) == 0x04, "expected first SUBSCRIBE_OK");
        ok &= expect(message_type(transport.writes[3].bytes) == 0x04, "expected second SUBSCRIBE_OK");
        const auto object_indices = object_write_indices(transport);
        ok &= expect(object_indices.size() == 2, "expected two object stream writes");
        ok &= expect(!transport.writes[object_indices[0]].bytes.empty() &&
                         transport.writes[object_indices[0]].bytes.front() == 0x18,
                     "expected first draft-14 object stream to use draft-14 subgroup header with end-of-group");
        std::uint64_t stream_type = 0;
        std::uint64_t track_alias = 0;
        std::uint64_t group_id = 0;
        std::uint64_t object_id_delta = 0;
        std::uint64_t payload_length = 0;
        std::vector<std::uint8_t> payload;
        ok &= expect(decode_object_stream_fields(transport.writes[object_indices[0]].bytes,
                                                 stream_type,
                                                 track_alias,
                                                 group_id,
                                                 object_id_delta,
                                                 payload_length,
                                                 payload),
                     "expected first object stream to decode");
        ok &= expect(stream_type == 0x18, "expected draft-14 subgroup stream type with end-of-group");
        ok &= expect(group_id == 0, "expected catalog group id");
        ok &= expect(object_id_delta == 0, "expected catalog object id delta before payload length");
        ok &= expect(payload_length == 4, "expected catalog payload length to be encoded after object id delta");
        ok &= expect(payload == std::vector<std::uint8_t>({'I', 'N', 'I', 'T'}),
                     "expected catalog payload bytes after subgroup object fields");
        ok &= expect(transport.writes[object_indices[0]].fin, "expected first object stream write to set FIN");
        ok &= expect(!transport.writes[object_indices[1]].bytes.empty() &&
                         transport.writes[object_indices[1]].bytes.front() == 0x18,
                     "expected second draft-14 object stream to use draft-14 subgroup header with end-of-group");
        payload.clear();
        ok &= expect(decode_object_stream_fields(transport.writes[object_indices[1]].bytes,
                                                 stream_type,
                                                 track_alias,
                                                 group_id,
                                                 object_id_delta,
                                                 payload_length,
                                                 payload),
                     "expected second object stream to decode");
        ok &= expect(group_id == 1, "expected media group id");
        ok &= expect(object_id_delta == 0, "expected media object id delta before payload length");
        ok &= expect(payload_length == 3, "expected media payload length to be encoded after object id delta");
        ok &= expect(payload == std::vector<std::uint8_t>({'M', 'S', 'G'}),
                     "expected media payload bytes after subgroup object fields");
        ok &= expect(transport.writes[object_indices[1]].fin, "expected second object stream write to set FIN");
        ok &= expect(control_message_count(transport, 0x0b) == 2, "expected two PUBLISH_DONE messages");
        ok &= expect(message_type(transport.writes[8].bytes) == 0x09, "expected PUBLISH_NAMESPACE_DONE");
        ok &= expect(transport.writes[8].bytes == std::vector<std::uint8_t>({0x09, 0x00, 0x09, 0x01, 0x07, 0x69, 0x6e,
                                                                             0x74, 0x65, 0x72, 0x6f, 0x70}),
                     "expected draft-14 PUBLISH_NAMESPACE_DONE to contain the configured track namespace");
        ok &= expect(std::find(transport.read_timeouts.begin(), transport.read_timeouts.end(), std::chrono::seconds(30)) !=
                         transport.read_timeouts.end(),
                     "expected default subscriber wait timeout to be 30 seconds");
    }

    {
        MockTransport transport;
        transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft14,
            .max_request_id = 8,
        }));
        transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft14, 0));
        transport.reads[0].push_back(encode_subscribe_message(1, kTestTrackNamespace, "vide_1", 1));

        bool injected_unsubscribe = false;
        transport.on_read = [&](MockTransport& current, std::uint64_t stream_id) {
            if (stream_id != 0 || injected_unsubscribe) {
                return;
            }
            std::size_t object_payload_writes = 0;
            for (const auto& write : current.writes) {
                if (write.stream_id != 0 && !write.bytes.empty()) {
                    ++object_payload_writes;
                }
            }
            if (object_payload_writes == 1) {
                current.reads[0].push_back(encode_unsubscribe_message(DraftVersion::kDraft14, 1));
                injected_unsubscribe = true;
            }
        };

        MoqtSession session(transport, std::string(kTestTrackNamespace), false);
        auto status = session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected unsubscribe session connect to succeed");

        status = session.publish(make_multi_object_subgroup_plan());
        ok &= expect(status.ok, "expected UNSUBSCRIBE flow to finish cleanly");
        ok &= expect(injected_unsubscribe, "expected test to inject UNSUBSCRIBE after first object");
        std::size_t object_payload_writes = 0;
        bool saw_stream_fin = false;
        for (const auto& write : transport.writes) {
            if (write.stream_id == 0) {
                continue;
            }
            if (write.bytes.empty() && write.fin) {
                saw_stream_fin = true;
            } else if (!write.bytes.empty()) {
                ++object_payload_writes;
            }
        }
        ok &= expect(object_payload_writes == 1, "expected UNSUBSCRIBE to stop further object writes");
        ok &= expect(saw_stream_fin, "expected UNSUBSCRIBE to FIN the open data stream");
        ok &= expect(control_message_count(transport, 0x0b) == 1,
                     "expected UNSUBSCRIBE to emit PUBLISH_DONE for active subscription");
    }

    {
        MockTransport transport;
        transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft14,
            .max_request_id = 8,
        }));
        transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft14, 0));
        transport.reads[0].push_back(encode_subscribe_message(1, kTestTrackNamespace, "catalog", 0));
        transport.reads[0].push_back(encode_subscribe_message(3, kTestTrackNamespace, "vide_1", 0));

        bool saw_media_before_media_subscribe = false;
        transport.on_read = [&](const MockTransport& current, std::uint64_t stream_id) {
            if (stream_id != 0 || current.read_count != 4) {
                return;
            }

            for (const auto& write : current.writes) {
                if (write.stream_id != 6) {
                    continue;
                }
                std::uint64_t stream_type = 0;
                std::uint64_t track_alias = 0;
                std::uint64_t group_id = 0;
                std::uint64_t object_id_delta = 0;
                std::uint64_t payload_length = 0;
                std::vector<std::uint8_t> payload;
                if (decode_object_stream_fields(write.bytes,
                                                stream_type,
                                                track_alias,
                                                group_id,
                                                object_id_delta,
                                                payload_length,
                                                payload) &&
                    track_alias == 1) {
                    saw_media_before_media_subscribe = true;
                }
            }
        };

        MoqtSession session(transport, std::string(kTestTrackNamespace), false);

        auto status = session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected delayed-subscriber session connect to succeed");

        const PublishPlan materialized =
            materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft14), source_bytes);
        status = session.publish(materialized);
        ok &= expect(status.ok, "expected publish to succeed with delayed media subscriber");
        ok &= expect(!saw_media_before_media_subscribe,
                     "expected forward=0 to avoid sending media before the media subscriber arrives");
    }

    {
        MockTransport transport;
        transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft14,
            .max_request_id = 12,
        }));
        transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft14, 0));
        transport.reads[0].push_back(encode_subscribe_message(1, kTestTrackNamespace, "vide_1", 0));
        transport.reads[0].push_back(encode_subscribe_message(3, kTestTrackNamespace, "soun_2", 0));
        MoqtSession session(transport, std::string(kTestTrackNamespace), false);

        auto status = session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected multitrack subscribe session connect to succeed");

        status = session.publish(make_multitrack_plan(DraftVersion::kDraft14));
        ok &= expect(status.ok, "expected publish to interleave multitrack subscribed objects");

        std::vector<std::vector<std::uint8_t>> served_payloads;
        for (const auto& write : transport.writes) {
            if (write.stream_id == 0) {
                continue;
            }
            std::uint64_t stream_type = 0;
            std::uint64_t track_alias = 0;
            std::uint64_t group_id = 0;
            std::uint64_t object_id_delta = 0;
            std::uint64_t payload_length = 0;
            std::vector<std::uint8_t> payload;
            if (!decode_object_stream_fields(write.bytes,
                                             stream_type,
                                             track_alias,
                                             group_id,
                                             object_id_delta,
                                             payload_length,
                                             payload)) {
                continue;
            }
            served_payloads.push_back(payload);
        }
        ok &= expect(served_payloads == std::vector<std::vector<std::uint8_t>>({{'V', '0'}, {'A', '0'}, {'V', '1'}, {'A', '1'}}),
                     "expected subscribed multitrack payloads to alternate by media order");
    }

    {
        MockTransport transport;
        transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft14,
            .max_request_id = 12,
        }));
        transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft14, 0));
        transport.reads[0].push_back(encode_subscribe_message(1, kTestTrackNamespace, "vide_1", 0));

        bool queued_delayed_audio_subscribe = false;
        transport.on_read = [&](const MockTransport& current, std::uint64_t stream_id) {
            if (queued_delayed_audio_subscribe || stream_id != 0 || current.read_count != 4) {
                return;
            }
            transport.reads[0].push_back(encode_subscribe_message(3, kTestTrackNamespace, "soun_2", 0));
            queued_delayed_audio_subscribe = true;
        };

        MoqtSession session(transport, std::string(kTestTrackNamespace), false);

        auto status = session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected delayed multitrack subscribe session connect to succeed");

        status = session.publish(make_multitrack_plan(DraftVersion::kDraft14));
        ok &= expect(status.ok, "expected delayed second multitrack subscribe to succeed");

        std::vector<std::vector<std::uint8_t>> served_payloads;
        for (const auto& write : transport.writes) {
            if (write.stream_id == 0) {
                continue;
            }
            std::uint64_t stream_type = 0;
            std::uint64_t track_alias = 0;
            std::uint64_t group_id = 0;
            std::uint64_t object_id_delta = 0;
            std::uint64_t payload_length = 0;
            std::vector<std::uint8_t> payload;
            if (!decode_object_stream_fields(write.bytes,
                                             stream_type,
                                             track_alias,
                                             group_id,
                                             object_id_delta,
                                             payload_length,
                                             payload)) {
                continue;
            }
            served_payloads.push_back(payload);
        }
        ok &= expect(served_payloads == std::vector<std::vector<std::uint8_t>>({{'V', '0'}, {'A', '0'}, {'V', '1'}, {'A', '1'}}),
                     "expected delayed second multitrack subscribe to join future interleaved media order");
    }

    {
        MockTransport transport;
        transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft14,
            .max_request_id = 8,
        }));
        queue_publish_ok_responses(transport, DraftVersion::kDraft14, {2, 4});
        MoqtSession session(transport, std::string(kTestTrackNamespace), true);

        auto status = session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected auto-forward session connect to succeed");

        const PublishPlan materialized =
            materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft14), source_bytes);
        status = session.publish(materialized);
        ok &= expect(status.ok, "expected publish to succeed with auto-forward flow");
        ok &= expect(transport.writes.size() == 9,
                     "expected setup, namespace, two publish requests, two object streams, two publish_done, namespace_done");
        if (transport.writes.size() >= 9) {
            ok &= expect(message_type(transport.writes[1].bytes) == 0x06,
                         "expected PUBLISH_NAMESPACE before auto-forward track publish");
            ok &= expect(message_type(transport.writes[2].bytes) == 0x1d, "expected first PUBLISH");
            ok &= expect(message_type(transport.writes[3].bytes) == 0x1d, "expected second PUBLISH");
            ok &= expect(transport.writes[4].stream_id == 2, "expected first auto-forward object stream on stream 2");
            ok &= expect(transport.writes[5].stream_id == 6, "expected second auto-forward object stream on stream 6");
            ok &= expect(message_type(transport.writes[6].bytes) == 0x0b, "expected first auto-forward PUBLISH_DONE");
            ok &= expect(message_type(transport.writes[7].bytes) == 0x0b, "expected second auto-forward PUBLISH_DONE");
            ok &= expect(message_type(transport.writes[8].bytes) == 0x09,
                         "expected auto-forward PUBLISH_NAMESPACE_DONE");
        }
    }

    {
        MockTransport transport;
        transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft14,
            .max_request_id = 8,
        }));
        transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft14, 0));
        transport.reads[0].push_back(encode_publish_ok_message(DraftVersion::kDraft14, 2, 1));
        transport.reads[0].push_back(encode_subscribe_message(3, kTestTrackNamespace, "vide_1", 0));
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, true);

        auto status = session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected publish-catalog session connect to succeed");

        const PublishPlan materialized =
            materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft14), source_bytes);
        status = session.publish(materialized);
        ok &= expect(status.ok, "expected publish to succeed with proactive catalog publish");
        ok &= expect(transport.writes.size() == 9,
                     "expected setup, namespace, catalog publish, catalog object, catalog publish_done, media subscribe_ok, media object, media publish_done, namespace_done");
        if (transport.writes.size() >= 9) {
            ok &= expect(message_type(transport.writes[2].bytes) == 0x1d,
                         "expected catalog PUBLISH before subscriber-driven media flow");
            ok &= expect(transport.writes[3].stream_id == 2,
                         "expected proactive catalog object stream on stream 2");
            ok &= expect(message_type(transport.writes[4].bytes) == 0x0b,
                         "expected proactive catalog PUBLISH_DONE");
            ok &= expect(message_type(transport.writes[5].bytes) == 0x04,
                         "expected subscriber-driven media SUBSCRIBE_OK after proactive catalog publish");
            ok &= expect(transport.writes[6].stream_id == 6,
                         "expected subscriber-driven media object stream on stream 6");
            ok &= expect(message_type(transport.writes[7].bytes) == 0x0b,
                         "expected subscriber-driven media PUBLISH_DONE");
            ok &= expect(message_type(transport.writes[8].bytes) == 0x09,
                         "expected namespace done after proactive catalog publish and media subscribe");
        }
    }

    {
        MockTransport transport;
        transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft14,
            .max_request_id = 8,
        }));
        transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft14, 0));
        transport.reads[0].push_back(encode_publish_ok_message(DraftVersion::kDraft14, 2, 1));
        transport.reads[0].push_back(encode_subscribe_message(3, kTestTrackNamespace, "vide_1", 0));
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, true);

        auto status = session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected catalog-content session connect to succeed");

        PublishPlan catalog_content_plan = make_span_backed_plan(DraftVersion::kDraft14);
        const std::string catalog_text =
            "{\"version\":\"1\",\"generatedAt\":1751000000000,\"tracks\":[{\"name\":\"vide_1\",\"packaging\":\"cmaf\","
            "\"role\":\"video\",\"isLive\":true,\"initRef\":\"vide_1-init\",\"bitrate\":2000000}],"
            "\"initDataList\":[{\"id\":\"vide_1-init\",\"type\":\"inline\",\"data\":\"AAAA\"}]}";
        catalog_content_plan.objects[0].payload = ByteSpan{.offset = 0, .size = catalog_text.size()};
        catalog_content_plan.objects[1].payload = ByteSpan{.offset = catalog_text.size(), .size = 3};
        std::vector<std::uint8_t> catalog_source_bytes(catalog_text.begin(), catalog_text.end());
        catalog_source_bytes.insert(catalog_source_bytes.end(), {'V', 'I', 'D'});
        const PublishPlan materialized = materialize_publish_plan(catalog_content_plan, catalog_source_bytes);

        status = session.publish(materialized);
        ok &= expect(status.ok, "expected publish to succeed with catalog content validation");
        ok &= expect(transport.writes.size() >= 4,
                     "expected catalog-content flow to emit catalog object stream");
        if (transport.writes.size() >= 4) {
            std::uint64_t stream_type = 0;
            std::uint64_t track_alias = 0;
            std::uint64_t group_id = 0;
            std::uint64_t object_id_delta = 0;
            std::uint64_t payload_length = 0;
            std::vector<std::uint8_t> payload;
            ok &= expect(
                decode_object_stream_fields(transport.writes[3].bytes,
                                            stream_type,
                                            track_alias,
                                            group_id,
                                            object_id_delta,
                                            payload_length,
                                            payload),
                "expected catalog-content object stream fields to decode");
            const std::string served_catalog(payload.begin(), payload.end());
            ok &= expect(served_catalog.find("\"version\":\"1\"") != std::string::npos,
                         "expected served catalog payload to include MSF v1 string version");
            ok &= expect(served_catalog.find("\"name\":\"vide_1\"") != std::string::npos,
                         "expected served catalog payload to include vide_1 track");
            ok &= expect(served_catalog.find("\"isLive\":true") != std::string::npos,
                         "expected served catalog payload to mark the track isLive");
            const std::string generated_at_prefix = "\"generatedAt\":";
            const std::size_t generated_at_pos = served_catalog.find(generated_at_prefix);
            ok &= expect(generated_at_pos != std::string::npos,
                         "expected served live catalog payload to include generatedAt");
            if (generated_at_pos != std::string::npos) {
                const std::size_t value_start = generated_at_pos + generated_at_prefix.size();
                const std::size_t value_end = served_catalog.find_first_not_of("0123456789", value_start);
                const std::string generated_at_value =
                    served_catalog.substr(value_start, value_end - value_start);
                ok &= expect(generated_at_value.size() == 13,
                             "expected generatedAt to be a plausible epoch-milliseconds value");
                ok &= expect(!generated_at_value.empty() && std::stoull(generated_at_value) != 0,
                             "expected generatedAt to not be zero");
            }
            ok &= expect(served_catalog.find("\"trackDuration\"") == std::string::npos,
                         "expected no trackDuration in a live catalog");
            ok &= expect(all_init_refs_resolve(served_catalog),
                         "expected every initRef in the served live catalog to resolve to an initDataList id");
            ok &= expect(served_catalog.find("\"data\":\"AAAA\"") != std::string::npos,
                         "expected served catalog payload to include initDataList data");
        }
    }

    {
        MockTransport transport;
        transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft14,
            .max_request_id = 8,
        }));
        transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft14, 0));
        transport.reads[0].push_back(encode_publish_ok_message(DraftVersion::kDraft14, 2, 0));
        std::vector<std::uint8_t> control =
            encode_archived_subscribe_update_message(1, 0);
        const auto media_subscribe = encode_subscribe_message(3, kTestTrackNamespace, "vide_1", 0);
        control.insert(control.end(), media_subscribe.begin(), media_subscribe.end());
        transport.reads[0].push_back(control);
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, true);

        auto status = session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected publish-catalog alias-update session connect to succeed");

        const PublishPlan materialized =
            materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft14), source_bytes);
        status = session.publish(materialized);
        ok &= expect(status.ok, "expected publish to succeed with alias-based catalog SUBSCRIBE_UPDATE activation");
        ok &= expect(transport.writes.size() == 9,
                     "expected setup, namespace, catalog publish, catalog object, catalog publish_done, media subscribe_ok, media object, media publish_done, namespace_done");
        if (transport.writes.size() >= 9) {
            ok &= expect(message_type(transport.writes[2].bytes) == 0x1d,
                         "expected catalog PUBLISH before alias-based update activation");
            ok &= expect(message_type(transport.writes[3].bytes) == 0x04,
                         "expected media SUBSCRIBE_OK while catalog activation is pending");
            ok &= expect(object_write_indices(transport).size() == 2,
                         "expected catalog and media object stream writes after alias-based activation");
            ok &= expect(control_message_count(transport, 0x0b) == 2,
                         "expected catalog and media PUBLISH_DONE after alias-based activation");
            ok &= expect(message_type(transport.writes[8].bytes) == 0x09,
                         "expected namespace done after alias-based catalog activation");
        }
    }

    {
        MockTransport transport;
        transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft14,
            .max_request_id = 8,
        }));
        std::vector<std::uint8_t> interleaved_control = encode_publish_namespace_ok_message(DraftVersion::kDraft14, 0);
        const auto catalog_publish_ok = encode_publish_ok_message(DraftVersion::kDraft14, 2, 0);
        interleaved_control.insert(interleaved_control.end(), catalog_publish_ok.begin(), catalog_publish_ok.end());
        const auto catalog_subscribe = encode_subscribe_message(5, kTestTrackNamespace, "catalog", 0);
        interleaved_control.insert(interleaved_control.end(), catalog_subscribe.begin(), catalog_subscribe.end());
        const auto catalog_subscribe_update = encode_legacy_subscribe_update_message(0);
        interleaved_control.insert(interleaved_control.end(),
                                   catalog_subscribe_update.begin(),
                                   catalog_subscribe_update.end());
        const auto media_publish_ok = encode_publish_ok_message(DraftVersion::kDraft14, 4, 1);
        interleaved_control.insert(interleaved_control.end(), media_publish_ok.begin(), media_publish_ok.end());
        transport.reads[0].push_back(interleaved_control);
        MoqtSession session(transport, std::string(kTestTrackNamespace), true);

        auto status = session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected legacy update session connect to succeed");

        const PublishPlan materialized =
            materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft14), source_bytes);
        status = session.publish(materialized);
        ok &= expect(status.ok, "expected publish to succeed with legacy alias-based SUBSCRIBE_UPDATE");
    }

    {
        MockTransport transport;
        transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft14,
            .max_request_id = 8,
        }));
        std::vector<std::uint8_t> interleaved_control = encode_publish_namespace_ok_message(DraftVersion::kDraft14, 0);
        const auto catalog_publish_ok = encode_publish_ok_message(DraftVersion::kDraft14, 2, 0);
        interleaved_control.insert(interleaved_control.end(), catalog_publish_ok.begin(), catalog_publish_ok.end());
        const auto catalog_subscribe = encode_subscribe_message(5, kTestTrackNamespace, "catalog", 0);
        interleaved_control.insert(interleaved_control.end(), catalog_subscribe.begin(), catalog_subscribe.end());
        const auto catalog_subscribe_update =
            encode_archived_subscribe_update_message(7, 5);
        interleaved_control.insert(interleaved_control.end(),
                                   catalog_subscribe_update.begin(),
                                   catalog_subscribe_update.end());
        const auto media_publish_ok = encode_publish_ok_message(DraftVersion::kDraft14, 4, 1);
        interleaved_control.insert(interleaved_control.end(), media_publish_ok.begin(), media_publish_ok.end());
        transport.reads[0].push_back(interleaved_control);
        MoqtSession session(transport, std::string(kTestTrackNamespace), true);

        auto status = session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected interleaved control session connect to succeed");

        const PublishPlan materialized =
            materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft14), source_bytes);
        status = session.publish(materialized);
        ok &= expect(status.ok, "expected publish to succeed with interleaved SUBSCRIBE and SUBSCRIBE_UPDATE");
        ok &= expect(transport.writes.size() == 10,
                     "expected setup, namespace, two publish requests, media object, media publish_done, subscribe_ok, catalog object, catalog publish_done, namespace_done");
        if (transport.writes.size() >= 10) {
            ok &= expect(message_type(transport.writes[2].bytes) == 0x1d,
                         "expected first interleaved-flow PUBLISH");
            ok &= expect(message_type(transport.writes[3].bytes) == 0x1d,
                         "expected second interleaved-flow PUBLISH");
            ok &= expect(transport.writes[4].stream_id == 2,
                         "expected forwarded media object stream before deferred subscribe handling");
            ok &= expect(message_type(transport.writes[5].bytes) == 0x0b,
                         "expected forwarded media PUBLISH_DONE before deferred subscribe handling");
            ok &= expect(message_type(transport.writes[6].bytes) == 0x04,
                         "expected deferred catalog SUBSCRIBE_OK after publish acknowledgements");
            ok &= expect(transport.writes[7].stream_id == 6,
                         "expected deferred catalog object stream after SUBSCRIBE_OK");
            ok &= expect(message_type(transport.writes[8].bytes) == 0x0b,
                         "expected deferred catalog PUBLISH_DONE");
            ok &= expect(message_type(transport.writes[9].bytes) == 0x09,
                         "expected namespace done after deferred subscribe handling");
        }
    }

    {
        MockTransport transport;
        transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft14,
            .max_request_id = 8,
        }));
        queue_publish_ok_responses(transport, DraftVersion::kDraft14, {2, 4}, 0);
        transport.reads[0].push_back(encode_subscribe_message(5, kTestTrackNamespace, "catalog", 0));
        transport.reads[0].push_back(encode_subscribe_message(7, kTestTrackNamespace, "vide_1", 0));
        MoqtSession session(transport, std::string(kTestTrackNamespace), true);

        auto status = session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected downgraded auto-forward session connect to succeed");

        const PublishPlan materialized =
            materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft14), source_bytes);
        status = session.publish(materialized);
        ok &= expect(status.ok, "expected publish to succeed after PUBLISH_OK forward downgrade");
        ok &= expect(transport.writes.size() == 11,
                     "expected setup, namespace, two publish requests, two subscribe_ok, two object streams, two publish_done, namespace_done");
        if (transport.writes.size() >= 11) {
            ok &= expect(message_type(transport.writes[2].bytes) == 0x1d, "expected first downgraded PUBLISH");
            ok &= expect(message_type(transport.writes[3].bytes) == 0x1d, "expected second downgraded PUBLISH");
            ok &= expect(message_type(transport.writes[4].bytes) == 0x04,
                         "expected downgraded catalog SUBSCRIBE_OK");
            ok &= expect(message_type(transport.writes[5].bytes) == 0x04,
                         "expected downgraded media SUBSCRIBE_OK");
            ok &= expect(object_write_indices(transport).size() == 2,
                         "expected downgraded catalog and media object stream writes");
            ok &= expect(control_message_count(transport, 0x0b) == 2,
                         "expected downgraded catalog and media PUBLISH_DONE");
            ok &= expect(message_type(transport.writes[10].bytes) == 0x09,
                         "expected downgraded auto-forward PUBLISH_NAMESPACE_DONE");
        }
    }

    MockTransport failing_transport;
    MoqtSession failing_session(failing_transport, std::string(kTestTrackNamespace));
    status = failing_session.connect(endpoint, tls);
    ok &= expect(status.ok, "expected second session connect to succeed");

    status = failing_session.publish(make_span_backed_plan(DraftVersion::kDraft14));
    ok &= expect(!status.ok, "expected span-backed publish to fail before full transport integration");

    // The largest DELIVERY_TIMEOUT negotiated on any subscription bounds how
    // long the transport may hold close() while the last objects drain
    // (draft -16 9.15 / -18 10.11); the session hands it to the transport.
    {
        MockTransport transport;
        transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft16,
            .max_request_id = 8,
        }));
        transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft16, 0));
        transport.reads[0].push_back(
            encode_subscribe_message(1, kTestTrackNamespace, "catalog", 1, DraftVersion::kDraft16, 1500));
        transport.reads[0].push_back(
            encode_subscribe_message(3, kTestTrackNamespace, "vide_1", 1, DraftVersion::kDraft16, 4000));
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        status = session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected delivery-timeout session connect to succeed");
        status = session.publish(materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft16), source_bytes));
        ok &= expect(status.ok, "expected delivery-timeout publish to succeed");
        ok &= expect(transport.delivery_timeouts ==
                         std::vector<std::chrono::milliseconds>({std::chrono::milliseconds(1500),
                                                                 std::chrono::milliseconds(4000)}),
                     "expected each negotiated DELIVERY_TIMEOUT to be handed to the transport");
    }

    {
        // Draft 16 section 9.2.2.2: a session-owned object that remains
        // blocked beyond DELIVERY_TIMEOUT resets its already-open subgroup
        // exactly once. The second object proves that the expired subgroup is
        // remembered rather than reopened on a fresh stream.
        using Clock = std::chrono::steady_clock;
        Clock::time_point now{};
        MockTransport transport;
        transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft16,
            .max_request_id = 8,
        }));
        transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft16, 0));
        transport.reads[0].push_back(
            encode_subscribe_message(1,
                                     kTestTrackNamespace,
                                     "events",
                                     1,
                                     DraftVersion::kDraft16,
                                     100));
        transport.on_try_write_object =
            [&now](MockTransport&, const MockTransport::ObjectWriteEvent&) {
                now += std::chrono::milliseconds(101);
                return ObjectWriteResult{ObjectWriteDisposition::kWouldBlock,
                                         "test transport stalled"};
            };

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            false,
                            std::chrono::seconds(1),
                            {},
                            [&now]() { return now; });
        status = session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected draft-16 deadline session connect to succeed");
        status = session.publish(make_delivery_deadline_plan(DraftVersion::kDraft16));
        ok &= expect(status.ok, "expected draft-16 object expiry to complete the subscription");
        ok &= expect(transport.object_write_attempts.size() == 1,
                     "expected the later object in an expired draft-16 subgroup not to be retried");
        ok &= expect(transport.reset_calls.size() == 1,
                     "expected exactly one draft-16 DELIVERY_TIMEOUT reset");
        if (!transport.object_write_attempts.empty() && !transport.reset_calls.empty()) {
            const auto stream_id = transport.object_write_attempts.front().stream_id;
            ok &= expect(transport.reset_calls.front() == std::pair<std::uint64_t, std::uint64_t>{stream_id, 0x02},
                         "expected draft-16 expiry to reset the exact subgroup stream with 0x02");
            ok &= expect(transport.object_write_attempts.front().options.object_deadline ==
                             Clock::time_point{} + std::chrono::milliseconds(100),
                         "expected draft-16 object deadline to retain the first-availability timestamp");
            ok &= expect(!transport.object_write_attempts.front().options.subgroup_deadline.has_value(),
                         "expected draft-16 not to arm a draft-18 subgroup deadline");
        }
        const auto unidirectional_opens = static_cast<std::size_t>(std::count_if(
            transport.opens.begin(), transport.opens.end(), [](const MockTransport::OpenEvent& event) {
                return event.direction == StreamDirection::kUnidirectional;
            }));
        ok &= expect(unidirectional_opens == 1,
                     "expected an expired draft-16 subgroup never to reopen");
    }

    {
        // Draft 18 section 8 keeps OBJECT_DELIVERY_TIMEOUT independent from
        // the longer subgroup value. The complete application-provided
        // subgroup owns a 500 ms completion deadline, while the first object's
        // stalled admission still expires at its earlier 100 ms deadline.
        using Clock = std::chrono::steady_clock;
        Clock::time_point now{};
        MockTransport transport;
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        transport.reads[1].push_back(
            encode_subscribe_message(1,
                                     kTestTrackNamespace,
                                     "events",
                                     1,
                                     DraftVersion::kDraft18,
                                     100,
                                     500));
        transport.on_try_write_object =
            [&now](MockTransport&, const MockTransport::ObjectWriteEvent&) {
                now += std::chrono::milliseconds(101);
                return ObjectWriteResult{ObjectWriteDisposition::kWouldBlock,
                                         "test transport stalled"};
            };

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            false,
                            std::chrono::seconds(1),
                            {},
                            [&now]() { return now; });
        status = session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected draft-18 object-deadline session connect to succeed");
        status = session.publish(make_delivery_deadline_plan(DraftVersion::kDraft18));
        ok &= expect(status.ok, "expected draft-18 object expiry to complete the subscription");
        ok &= expect(transport.object_write_attempts.size() == 1,
                     "expected draft-18 object expiry to suppress the later subgroup object");
        const auto delivery_timeout_resets = static_cast<std::size_t>(std::count_if(
            transport.reset_calls.begin(), transport.reset_calls.end(),
            [](const auto& reset) { return reset.second == 0x02; }));
        ok &= expect(delivery_timeout_resets == 1,
                     "expected exactly one draft-18 object-timeout reset");
        const auto delivery_reset = std::find_if(
            transport.reset_calls.begin(), transport.reset_calls.end(),
            [](const auto& reset) { return reset.second == 0x02; });
        if (!transport.object_write_attempts.empty() && delivery_reset != transport.reset_calls.end()) {
            const auto& attempt = transport.object_write_attempts.front();
            ok &= expect(attempt.options.object_deadline ==
                             Clock::time_point{} + std::chrono::milliseconds(100),
                         "expected draft-18 object timeout to use its independent 100 ms value");
            ok &= expect(attempt.options.subgroup_deadline ==
                             Clock::time_point{} +
                                 std::chrono::milliseconds(500),
                         "expected every remaining object to inherit the generation-owned subgroup completion deadline");
            ok &= expect(*delivery_reset ==
                             std::pair<std::uint64_t, std::uint64_t>{attempt.stream_id, 0x02},
                         "expected draft-18 object expiry to reset the exact subgroup stream with 0x02");
        }
    }

    {
        // Reverse the draft-18 timeout values. The complete batch subgroup is
        // application-available at the generation boundary, so its 100 ms
        // completion deadline constrains the first write as well as the final
        // object while it waits behind that predecessor.
        using Clock = std::chrono::steady_clock;
        Clock::time_point now{};
        MockTransport transport;
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        transport.reads[1].push_back(
            encode_subscribe_message(1,
                                     kTestTrackNamespace,
                                     "events",
                                     1,
                                     DraftVersion::kDraft18,
                                     500,
                                     100));
        transport.on_try_write_object =
            [&now](MockTransport&, const MockTransport::ObjectWriteEvent& event) {
                if (!event.fin) {
                    now += std::chrono::milliseconds(101);
                }
                return ObjectWriteResult{ObjectWriteDisposition::kAccepted, {}};
            };

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            false,
                            std::chrono::seconds(1),
                            {},
                            [&now]() { return now; });
        status = session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected draft-18 subgroup-deadline session connect to succeed");
        status = session.publish(make_delivery_deadline_plan(DraftVersion::kDraft18));
        ok &= expect(status.ok, "expected draft-18 final subgroup publication to succeed");
        ok &= expect(transport.object_write_attempts.size() == 1,
                     "expected final subgroup object to expire while waiting for its predecessor");
        ok &= expect(std::any_of(transport.reset_calls.begin(),
                                 transport.reset_calls.end(),
                                 [](const auto& reset) {
                                     return reset.second == 0x02;
                                 }),
                     "expected the aged subgroup-completion deadline to reset the open stream");
    }

    {
        // A timeout can win on the packet-loop thread after admission has
        // returned. The next application object must observe that stable
        // per-stream state before writing: the expired subgroup is retired
        // without failing the subscription, while an independent subgroup
        // still publishes and the later expired-key object stays suppressed.
        MockTransport transport;
        transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft16,
            .max_request_id = 8,
        }));
        transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft16, 0));
        transport.reads[0].push_back(
            encode_subscribe_message(1,
                                     kTestTrackNamespace,
                                     "events",
                                     1,
                                     DraftVersion::kDraft16,
                                     1000));
        transport.on_try_write_object =
            [](MockTransport& current, const MockTransport::ObjectWriteEvent& event) {
                if (current.object_write_attempts.size() == 1) {
                    current.expired_media_streams.insert(event.stream_id);
                }
                return ObjectWriteResult{ObjectWriteDisposition::kAccepted, {}};
            };

        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        status = session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected pre-admission-expiry session connect to succeed");
        status = session.publish(make_transport_expiry_plan(DraftVersion::kDraft16));
        ok &= expect(status.ok, "expected transport-owned expiry to remain nonfatal");
        ok &= expect(transport.object_write_attempts.size() == 2,
                     "expected both later objects for the expired subgroup to be suppressed while another subgroup publishes");
        if (transport.object_write_attempts.size() == 2) {
            ok &= expect(transport.object_write_attempts[0].stream_id !=
                             transport.object_write_attempts[1].stream_id,
                         "expected the post-expiry write to belong to the independent subgroup");
        }
    }

    {
        // Close the check-versus-write race: the stream is healthy at the
        // pre-admission query, then expires while try_write_object decides its
        // result. The post-failure query must distinguish timeout from a
        // terminal transport failure and let another subgroup continue.
        MockTransport transport;
        transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft16,
            .max_request_id = 8,
        }));
        transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft16, 0));
        transport.reads[0].push_back(
            encode_subscribe_message(1,
                                     kTestTrackNamespace,
                                     "events",
                                     1,
                                     DraftVersion::kDraft16,
                                     1000));
        transport.on_try_write_object =
            [](MockTransport& current, const MockTransport::ObjectWriteEvent& event) {
                if (current.object_write_attempts.size() == 2) {
                    current.expired_media_streams.insert(event.stream_id);
                    return ObjectWriteResult{ObjectWriteDisposition::kFailed,
                                             "simulated packet-loop expiry"};
                }
                return ObjectWriteResult{ObjectWriteDisposition::kAccepted, {}};
            };

        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        status = session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected check-write-race session connect to succeed");
        status = session.publish(make_transport_expiry_plan(DraftVersion::kDraft16));
        ok &= expect(status.ok,
                     "expected kFailed paired with stable stream expiry to retire only that subgroup");
        ok &= expect(transport.object_write_attempts.size() == 3,
                     "expected one raced failure, one continuing subgroup write, and no expired-key reopen");
        ok &= expect(transport.acknowledged_expired_media_streams.size() == 1 &&
                         transport.expired_media_streams.empty(),
                     "expected the session to acknowledge active expiry only after retiring its owning subgroup");
        if (transport.object_write_attempts.size() == 3) {
            ok &= expect(transport.object_write_attempts[0].stream_id ==
                             transport.object_write_attempts[1].stream_id &&
                             transport.object_write_attempts[2].stream_id !=
                                 transport.object_write_attempts[0].stream_id,
                         "expected the race on the original stream followed by progress on an independent stream");
        }
    }

    {
        // STOP_SENDING retires only the affected subgroup and must remain
        // visible after the backend discards its queued bytes.  Later objects
        // in that subgroup are suppressed, while another subgroup continues.
        MockTransport transport;
        transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft16,
            .max_request_id = 8,
        }));
        transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft16, 0));
        transport.reads[0].push_back(
            encode_subscribe_message(1,
                                     kTestTrackNamespace,
                                     "events",
                                     1,
                                     DraftVersion::kDraft16,
                                     1000));
        transport.on_try_write_object =
            [](MockTransport& current,
               const MockTransport::ObjectWriteEvent& event) {
                if (current.object_write_attempts.size() == 1) {
                    current.peer_stopped_media_streams.insert(event.stream_id);
                }
                return ObjectWriteResult{ObjectWriteDisposition::kAccepted, {}};
            };

        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        status = session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected peer-stop session connect to succeed");
        status = session.publish(make_transport_expiry_plan(DraftVersion::kDraft16));
        ok &= expect(status.ok, "expected peer STOP_SENDING to retire only its subgroup");
        ok &= expect(transport.object_write_attempts.size() == 2,
                     "expected later stopped-subgroup objects suppressed while an independent subgroup publishes");
        if (transport.object_write_attempts.size() == 2) {
            ok &= expect(transport.object_write_attempts[0].stream_id !=
                             transport.object_write_attempts[1].stream_id,
                         "expected peer stop to prevent reopening the original subgroup stream");
        }
        ok &= expect(transport.acknowledged_peer_stopped_media_streams.size() == 1 &&
                         transport.peer_stopped_media_streams.empty(),
                     "expected the session to acknowledge the stable peer-stop event after retiring its subgroup");
    }

    {
        // Draft-18 explicitly permits renewed delivery after a Forward 0->1
        // REQUEST_UPDATE.  The stopped QUIC stream remains retired; the next
        // object in that subgroup is admitted on a fresh stream.
        MockTransport transport;
        transport.keep_open_streams.insert(1);
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        transport.reads[1].push_back(encode_subscribe_message(
            91, kTestTrackNamespace, "events", 1, DraftVersion::kDraft18,
            1000, 0, 1, 1));
        PublishPlan plan = make_scheduling_plan({
            {.track_name = "events", .group_id = 7, .subgroup_id = 3,
             .object_id = 0, .marker = 'A'},
            {.track_name = "events", .group_id = 7, .subgroup_id = 3,
             .object_id = 1, .marker = 'B'},
        });
        plan.draft = openmoq::publisher::draft_profile(DraftVersion::kDraft18);
        transport.on_try_write_object =
            [](MockTransport& current,
               const MockTransport::ObjectWriteEvent& event) {
                if (current.object_write_attempts.size() == 1) {
                    current.peer_stopped_media_streams.insert(event.stream_id);
                    current.reads[1].push_back(encode_request_update_message(
                        DraftVersion::kDraft18, 93, 0, 0x10));
                    current.reads[1].push_back(encode_request_update_message(
                        DraftVersion::kDraft18, 95, 1, 0x10));
                }
                return ObjectWriteResult{ObjectWriteDisposition::kAccepted, {}};
            };

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            false,
                            std::chrono::seconds(1));
        status = session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected draft-18 peer-stop renewal connect to succeed");
        status = session.publish(plan);
        ok &= expect(status.ok, "expected draft-18 Forward renewal after STOP_SENDING to succeed");
        ok &= expect(transport.object_write_attempts.size() == 2 &&
                         transport.object_write_attempts[0].stream_id !=
                             transport.object_write_attempts[1].stream_id,
                     "expected Forward 0-to-1 renewal to use a fresh subgroup stream");
        ok &= expect(transport.acknowledged_peer_stopped_media_streams.size() == 1 &&
                         transport.peer_stopped_media_streams.empty(),
                     "expected draft-18 renewal to retain subgroup state after consuming the backend peer-stop event");
    }

    {
        // Forward renewal removes only the renewable peer-stop reason. A
        // normally FIN-completed subgroup remains permanently closed.
        MockTransport transport;
        transport.keep_open_streams.insert(1);
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        transport.reads[1].push_back(encode_subscribe_message(
            91, kTestTrackNamespace, "events", 1, DraftVersion::kDraft18,
            1000, 0, 1, 1));
        PublishPlan plan = make_scheduling_plan({
            {.track_name = "events", .group_id = 8, .subgroup_id = 4,
             .object_id = 0, .marker = 'A'},
            {.track_name = "events", .group_id = 8, .subgroup_id = 4,
             .object_id = 0, .marker = 'B'},
        });
        plan.draft = openmoq::publisher::draft_profile(DraftVersion::kDraft18);
        transport.on_try_write_object =
            [](MockTransport& current,
               const MockTransport::ObjectWriteEvent&) {
                if (current.object_write_attempts.size() == 1) {
                    current.reads[1].push_back(encode_request_update_message(
                        DraftVersion::kDraft18, 93, 0, 0x10));
                    current.reads[1].push_back(encode_request_update_message(
                        DraftVersion::kDraft18, 95, 1, 0x10));
                }
                return ObjectWriteResult{
                    ObjectWriteDisposition::kAccepted, {}};
            };

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            false,
                            std::chrono::seconds(1));
        status = session.connect(endpoint, tls);
        ok &= expect(status.ok,
                     "expected permanent-FIN renewal session connect to succeed");
        status = session.publish(plan);
        ok &= expect(status.ok &&
                         transport.object_write_attempts.size() == 1,
                     "expected draft-18 Forward renewal not to reopen a normally FIN-completed subgroup");
    }

    {
        // Every object below completes its subgroup before the following
        // callback reports STOP_SENDING for that now-retired stream.  A
        // session-wide snapshot must consume these ownerless late events;
        // sender-local stream-key scans cannot see them after FIN.  The last
        // event is delivered immediately before close to cover the
        // callback-quiesced shutdown drain as well.
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            1,
            kTestTrackNamespace,
            "events",
            1,
            DraftVersion::kDraft16,
            1000));
        std::vector<SchedulingObjectSpec> objects;
        constexpr std::size_t kLatePeerStopCount = 24;
        objects.reserve(kLatePeerStopCount);
        for (std::size_t index = 0; index < kLatePeerStopCount; ++index) {
            objects.push_back({
                .track_name = "events",
                .group_id = 7,
                .subgroup_id = index,
                .object_id = 0,
                .marker = static_cast<std::uint8_t>(index + 1),
            });
        }
        std::optional<std::uint64_t> previous_finished_stream;
        transport.on_try_write_object =
            [&previous_finished_stream](
                MockTransport& current,
                const MockTransport::ObjectWriteEvent& event) {
                if (previous_finished_stream.has_value()) {
                    current.peer_stopped_media_streams.insert(
                        *previous_finished_stream);
                }
                previous_finished_stream = event.stream_id;
                return ObjectWriteResult{
                    ObjectWriteDisposition::kAccepted, {}};
            };

        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        status = session.connect(endpoint, tls);
        ok &= expect(status.ok,
                     "expected late peer-stop session connect to succeed");
        status = session.publish(make_scheduling_plan(std::move(objects)));
        ok &= expect(status.ok,
                     "expected FIN-retired subgroups to publish successfully");
        ok &= expect(
            transport.acknowledged_peer_stopped_media_streams.size() ==
                    kLatePeerStopCount - 1 &&
                transport.peer_stopped_media_streams.empty(),
            "expected the running session to drain each completed-stream peer stop before the next object");
        if (previous_finished_stream.has_value()) {
            transport.peer_stopped_media_streams.insert(
                *previous_finished_stream);
        }
        status = session.close();
        ok &= expect(status.ok,
                     "expected late peer-stop session close to succeed");
        ok &= expect(
            transport.acknowledged_peer_stopped_media_streams.size() ==
                    kLatePeerStopCount &&
                transport.peer_stopped_media_streams.empty(),
            "expected repeated STOP_SENDING after FIN retirement to be consumed without retained growth");
    }

    {
        // Expiry can race after the application has already accepted FIN and
        // erased its stream-to-subgroup key.  The session-wide snapshot must
        // still drain each ownerless event while publishing, plus the final
        // event during close, rather than retaining stream IDs indefinitely.
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            1,
            kTestTrackNamespace,
            "events",
            1,
            DraftVersion::kDraft16,
            1000));
        std::vector<SchedulingObjectSpec> objects;
        constexpr std::size_t kLateExpiryCount = 24;
        objects.reserve(kLateExpiryCount);
        for (std::size_t index = 0; index < kLateExpiryCount; ++index) {
            objects.push_back({
                .track_name = "events",
                .group_id = 11,
                .subgroup_id = index,
                .object_id = 0,
                .marker = static_cast<std::uint8_t>(index + 1),
            });
        }
        std::optional<std::uint64_t> previous_finished_stream;
        transport.on_try_write_object =
            [&previous_finished_stream](
                MockTransport& current,
                const MockTransport::ObjectWriteEvent& event) {
                if (previous_finished_stream.has_value()) {
                    current.expired_media_streams.insert(
                        *previous_finished_stream);
                }
                previous_finished_stream = event.stream_id;
                return ObjectWriteResult{
                    ObjectWriteDisposition::kAccepted, {}};
            };

        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        status = session.connect(endpoint, tls);
        ok &= expect(status.ok,
                     "expected late-expiry session connect to succeed");
        status = session.publish(make_scheduling_plan(std::move(objects)));
        ok &= expect(status.ok,
                     "expected FIN-retired expiry fixture to publish successfully");
        ok &= expect(
            transport.acknowledged_expired_media_streams.size() ==
                    kLateExpiryCount - 1 &&
                transport.expired_media_streams.empty(),
            "expected the running session to drain repeated expiry events after FIN retirement");
        if (previous_finished_stream.has_value()) {
            transport.expired_media_streams.insert(*previous_finished_stream);
        }
        status = session.close();
        ok &= expect(status.ok &&
                         transport.acknowledged_expired_media_streams.size() ==
                             kLateExpiryCount &&
                         transport.expired_media_streams.empty(),
                     "expected close to drain the final ownerless expiry event without retained growth");
    }

    {
        // Once a FIN is accepted the subgroup is permanently complete. A
        // duplicate late application publication for that exact key must not
        // open a second stream; an intervening subgroup remains unaffected.
        MockTransport transport;
        transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft16,
            .max_request_id = 8,
        }));
        transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft16, 0));
        transport.reads[0].push_back(
            encode_subscribe_message(1,
                                     kTestTrackNamespace,
                                     "events",
                                     1,
                                     DraftVersion::kDraft16,
                                     1000));

        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        status = session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected completed-subgroup session connect to succeed");
        status = session.publish(make_completed_subgroup_reopen_plan(DraftVersion::kDraft16));
        ok &= expect(status.ok, "expected a duplicate completed-key publication to be ignored nonfatally");
        ok &= expect(transport.object_write_attempts.size() == 2,
                     "expected a completed subgroup not to reopen while another subgroup publishes");
    }

    for (const std::uint8_t group_order : {std::uint8_t{1},
                                           std::uint8_t{2}}) {
        // Long-running live-style tracks normally complete adjacent group
        // IDs, although the scheduler can visit them in either negotiated
        // direction and the source plan itself can be out of order. Exact
        // completion ranges must stay compact without changing admissions.
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            1, kTestTrackNamespace, "retention", 1,
            DraftVersion::kDraft16, 0, 0, 128, group_order));
        constexpr std::size_t kCompletionChurnCount = 1024;
        std::vector<SchedulingObjectSpec> objects;
        objects.reserve(kCompletionChurnCount);
        for (std::size_t index = 0; index < kCompletionChurnCount; ++index) {
            const std::size_t shuffled =
                (index % 2 == 0) ? index / 2
                                 : kCompletionChurnCount - 1 - index / 2;
            objects.push_back({
                .track_name = "retention",
                .group_id = shuffled,
                .subgroup_id = 0,
                .object_id = 0,
                .marker = static_cast<std::uint8_t>(index),
            });
        }
        objects.push_back({
            .track_name = "retention",
            .group_id = kCompletionChurnCount / 2,
            .subgroup_id = 0,
            .object_id = 0,
            .marker = 0xff,
        });
        openmoq::publisher::transport::priority_scheduler_internal::
            begin_subgroup_completion_storage_tracking_for_testing();
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected subgroup-retention session connect to succeed");
        status = session.publish(make_scheduling_plan(std::move(objects)));
        const std::size_t peak_entries =
            openmoq::publisher::transport::priority_scheduler_internal::
                end_subgroup_completion_storage_tracking_for_testing();
        ok &= expect(status.ok &&
                         transport.object_write_attempts.size() ==
                             kCompletionChurnCount,
                     "expected every high-churn subgroup to publish exactly once");
        ok &= expect(peak_entries <= 4,
                     "expected ascending and descending contiguous completion history to remain compact");
    }

    {
        // Peer-stopped keys use their own compact range history so a long
        // request remains bounded until a draft-18 renewal clears that
        // reason; they must not accumulate one exact Key allocation per FIN.
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            1, kTestTrackNamespace, "peer-retention", 1,
            DraftVersion::kDraft16, 0, 0, 128, 1));
        constexpr std::size_t kPeerStopCompletionChurnCount = 512;
        std::vector<SchedulingObjectSpec> objects;
        objects.reserve(kPeerStopCompletionChurnCount * 2);
        for (std::size_t group_id = 0;
             group_id < kPeerStopCompletionChurnCount;
             ++group_id) {
            objects.push_back({
                .track_name = "peer-retention",
                .group_id = group_id,
                .subgroup_id = 0,
                .object_id = 0,
                .marker = static_cast<std::uint8_t>(group_id),
            });
            objects.push_back({
                .track_name = "peer-retention",
                .group_id = group_id,
                .subgroup_id = 0,
                .object_id = 1,
                .marker = static_cast<std::uint8_t>(group_id + 1),
            });
        }
        transport.on_try_write_object =
            [](MockTransport& current,
               const MockTransport::ObjectWriteEvent& event) {
                current.peer_stopped_media_streams.insert(event.stream_id);
                return ObjectWriteResult{
                    ObjectWriteDisposition::kAccepted, {}};
            };
        openmoq::publisher::transport::priority_scheduler_internal::
            begin_subgroup_completion_storage_tracking_for_testing();
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected peer-stop retention session connect to succeed");
        status = session.publish(make_scheduling_plan(std::move(objects)));
        const std::size_t peak_entries =
            openmoq::publisher::transport::priority_scheduler_internal::
                end_subgroup_completion_storage_tracking_for_testing();
        ok &= expect(status.ok &&
                         transport.object_write_attempts.size() ==
                             kPeerStopCompletionChurnCount &&
                         transport.acknowledged_peer_stopped_media_streams.size() ==
                             kPeerStopCompletionChurnCount,
                     "expected each peer-stopped subgroup to retire without admitting its successor");
        ok &= expect(peak_entries <= 4,
                     "expected peer-stopped subgroup completion ranges to remain compact under churn");
    }

    {
        // Arbitrarily sparse history cannot be represented exactly in fixed
        // memory. Keep every key exact up to the documented range cap, admit
        // the next unseen key (never mistake a gap for completion), and then
        // fail explicitly rather than reopen a duplicate or grow without
        // bound. Storage instrumentation counts both outer-map and range
        // nodes, not only the logical range counter.
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(encode_subscribe_message(
            1, kTestTrackNamespace, "sparse-retention", 1,
            DraftVersion::kDraft16, 0, 0, 128, 1));
        constexpr std::size_t kSparseRangeCapacity = 256;
        std::vector<SchedulingObjectSpec> objects;
        objects.reserve(kSparseRangeCapacity + 2);
        for (std::size_t index = 0; index <= kSparseRangeCapacity; ++index) {
            objects.push_back({
                .track_name = "sparse-retention",
                .group_id = 17,
                .subgroup_id = index * 2,
                .object_id = 0,
                .marker = static_cast<std::uint8_t>(index),
            });
        }
        objects.push_back({
            .track_name = "sparse-retention",
            .group_id = 17,
            .subgroup_id = 0,
            .object_id = 0,
            .marker = 0xff,
        });
        openmoq::publisher::transport::priority_scheduler_internal::
            begin_subgroup_completion_storage_tracking_for_testing();
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected sparse-retention session connect to succeed");
        status = session.publish(make_scheduling_plan(std::move(objects)));
        const std::size_t peak_entries =
            openmoq::publisher::transport::priority_scheduler_internal::
                end_subgroup_completion_storage_tracking_for_testing();
        ok &= expect(
            !status.ok &&
                status.message ==
                    "subgroup completion history exceeded bounded sparse range capacity" &&
                transport.object_write_attempts.size() ==
                    kSparseRangeCapacity + 1,
            "expected sparse overflow to admit unseen keys, suppress the duplicate, and return the stable capacity failure");
        ok &= expect(
            peak_entries == kSparseRangeCapacity * 2,
            "expected the global sparse cap to bound both subgroup-map and exact range-node storage");
    }

    for (const bool expire_streams : {true, false}) {
        // The final transport event is deliberately the operation's last
        // action: there is no subsequent serve or finish_group call available
        // to surface sparse completion-history exhaustion. Dispatch must both
        // acknowledge that event and return the sticky terminal failure.
        MockTransport transport;
        transport.state_ = ConnectionState::kConnected;
        transport.on_try_write_object =
            [expire_streams](MockTransport& current,
                             const MockTransport::ObjectWriteEvent& event) {
                if (expire_streams) {
                    current.expired_media_streams.insert(event.stream_id);
                } else {
                    current.peer_stopped_media_streams.insert(event.stream_id);
                }
                return ObjectWriteResult{
                    ObjectWriteDisposition::kAccepted, {}};
            };
        status = openmoq::publisher::transport::priority_scheduler_internal::
            exercise_terminal_completion_overflow_for_testing(
                transport, !expire_streams);
        const std::size_t acknowledged =
            expire_streams
                ? transport.acknowledged_expired_media_streams.size()
                : transport.acknowledged_peer_stopped_media_streams.size();
        ok &= expect(
            !status.ok &&
                status.message ==
                    "subgroup completion history exceeded bounded sparse range capacity",
            expire_streams
                ? "expected terminal expiry overflow to propagate without a later sender operation"
                : "expected terminal peer-stop overflow to propagate without a later sender operation");
        ok &= expect(
            acknowledged == 257 && transport.expired_media_streams.empty() &&
                transport.peer_stopped_media_streams.empty(),
            expire_streams
                ? "expected every expiry event, including terminal overflow, to be acknowledged"
                : "expected every peer-stop event, including terminal overflow, to be acknowledged");
    }

    {
        // Draft 16 section 3: SUBSCRIBE_NAMESPACE opens its own bidirectional
        // stream. Its Request ID (1) counts in the peer's sequence, so the
        // SUBSCRIBE requests that follow on the control stream (3, 5) must not
        // be rejected as out of order, and the stream gets one REQUEST_OK.
        MockTransport transport;
        transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft16,
            .max_request_id = 8,
        }));
        queue_subscribe_requests(transport, DraftVersion::kDraft16, kTestTrackNamespace,
                                 {{3, "catalog"}, {5, "vide_1"}}, false, 1);
        transport.reads[1].push_back(
            encode_subscribe_namespace_message(DraftVersion::kDraft16, 1, kTestTrackNamespace));
        MoqtSession session(transport, std::string(kTestTrackNamespace));
        ok &= expect(session.connect(endpoint, tls).ok, "draft-16 SUBSCRIBE_NAMESPACE stream session connects");
        const TransportStatus namespace_stream_status = session.publish(
            materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft16), source_bytes));
        ok &= expect(namespace_stream_status.ok,
                     "draft-16 SUBSCRIBE_NAMESPACE on its own stream counts toward the request id sequence");
        std::size_t request_ok_count = 0;
        for (const auto& write : transport.writes) {
            if (write.stream_id == 1 && message_type(write.bytes) == 0x07) ++request_ok_count;
        }
        ok &= expect(request_ok_count == 1, "draft-16 SUBSCRIBE_NAMESPACE stream gets exactly one REQUEST_OK");
    }

    {
        MockTransport transport;
        transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft16,
            .max_request_id = 8,
        }));
        queue_subscribe_requests(transport, DraftVersion::kDraft16, kTestTrackNamespace, {{3, "catalog"}}, false, 1);
        transport.reads[1].push_back(
            encode_subscribe_message(1, kTestTrackNamespace, "vide_1", 1, DraftVersion::kDraft16));
        MoqtSession session(transport, std::string(kTestTrackNamespace));
        ok &= expect(session.connect(endpoint, tls).ok, "draft-16 stray bidirectional stream session connects");
        const TransportStatus stray_status = session.publish(
            materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft16), source_bytes));
        ok &= expect(!stray_status.ok,
                     "draft-16 bidirectional stream not opened by SUBSCRIBE_NAMESPACE is a protocol violation");
    }

    MockTransport draft16_transport;
    draft16_transport.reads[0].push_back(encode_server_setup_message({
        .draft = DraftVersion::kDraft16,
        .max_request_id = 8,
    }));
    queue_subscribe_requests(draft16_transport,
                             DraftVersion::kDraft16,
                             kTestTrackNamespace,
                             {{1, "catalog"}, {3, "vide_1"}},
                             false,
                             1);
    MoqtSession draft16_session(draft16_transport, std::string(kTestTrackNamespace));
    status = draft16_session.connect(endpoint, tls);
    ok &= expect(status.ok, "expected draft-16 session connect to succeed");

    const PublishPlan draft16_materialized =
        materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft16), source_bytes);
    status = draft16_session.publish(draft16_materialized);
    ok &= expect(status.ok, "expected draft-16 publish to succeed");
    ok &= expect(draft16_transport.writes.size() == 9, "expected draft-16 relay subscribe control/object sequence");
    ok &= expect(!draft16_transport.writes[0].bytes.empty() && draft16_transport.writes[0].bytes.front() == 0x20,
                 "expected draft-16 binary CLIENT_SETUP message type");
    authority.clear();
    path.clear();
    max_request_id = 1;
    ok &= expect(
        decode_setup_fields(draft16_transport.writes[0].bytes,
                            DraftVersion::kDraft16,
                            openmoq::publisher::transport::TransportKind::kRawQuic,
                            authority,
                            path,
                            max_request_id),
        "expected draft-16 CLIENT_SETUP to decode");
    ok &= expect(authority == "example.com:4433", "expected draft-16 CLIENT_SETUP authority");
    ok &= expect(path == "/", "expected draft-16 CLIENT_SETUP path");
    ok &= expect(max_request_id == kExpectedClientMaxRequestId, "expected draft-16 CLIENT_SETUP max_request_id");

    {
        using namespace openmoq::publisher::cat4moq;
        AuthorizationConfig auth;
        auth.setup_credential = Credential{{0xa1}};
        auth.action_credential = Credential{{0xee}};
        std::vector<Resource> resources;
        auth.credential_provider = [&](const Resource& resource) {
            resources.push_back(resource);
            if (resource.action == Action::kPublishNamespace) return Credential{{0xa2}};
            if (resource.track_name == "catalog") return Credential{{0xa3}};
            if (resource.track_name == "vide_1") return Credential{{0xa4}};
            throw std::runtime_error("secret credential must not be logged");
        };
        MockTransport transport;
        transport.reads[0].push_back(encode_server_setup_message({.draft = DraftVersion::kDraft16, .max_request_id = 8}));
        queue_publish_ok_responses(transport, DraftVersion::kDraft16, {2, 4});
        MoqtSession session(transport, "org/stream", true, false, false, false, std::chrono::seconds(30), auth);
        ok &= expect(session.connect(endpoint, tls).ok, "credential provider session connects");
        status = session.publish(draft16_materialized);
        ok &= expect(status.ok, "credential provider publication succeeds");
        ok &= expect(resources.size() == 3, "provider must select namespace and each published track independently");
        for (const auto& resource : resources) {
            ok &= expect(resource.track_namespace == std::vector<std::string>{"org", "stream"}, "provider receives namespace components");
        }
        if (transport.writes.size() >= 4) {
            ok &= expect(transport.writes[1].bytes == openmoq::publisher::transport::encode_namespace_message({
                .draft = DraftVersion::kDraft16, .track_namespace = "org/stream", .request_id = 0,
                .authorization_token = std::vector<std::uint8_t>{3, 1, 0xa2}}), "namespace uses selected credential");
            ok &= expect(cat4moq_test::decode(transport.writes[0].bytes, DraftVersion::kDraft16).parameters.at(3) ==
                std::vector<std::uint8_t>{3, 1, 0xa1}, "setup uses separate structured credential");
            for (std::size_t i = 2; i < 4; ++i) {
                const auto frame = cat4moq_test::decode(transport.writes[i].bytes, DraftVersion::kDraft16);
                const auto expected = frame.track_name == "catalog" ? std::uint8_t{0xa3} : std::uint8_t{0xa4};
                ok &= expect(frame.parameters.at(3) == std::vector<std::uint8_t>{3, 1, expected}, "track uses resource-specific credential");
            }
        } else ok &= expect(false, "provider publication writes setup and requests");

        for (const std::string unusual_namespace : {"", "///"}) {
            AuthorizationConfig unusual_auth;
            std::vector<Resource> observed;
            unusual_auth.credential_provider = [&](const Resource& resource) {
                observed.push_back(resource);
                return Credential{{0xa1}};
            };
            MockTransport unusual_transport;
            unusual_transport.reads[0].push_back(encode_server_setup_message({.draft = DraftVersion::kDraft16, .max_request_id = 8}));
            queue_publish_ok_responses(unusual_transport, DraftVersion::kDraft16, {2, 4});
            MoqtSession unusual_session(unusual_transport, unusual_namespace, true, false, false, false,
                                        std::chrono::seconds(30), unusual_auth);
            ok &= expect(unusual_session.connect(endpoint, tls).ok, "empty-component namespace connects");
            ok &= expect(unusual_session.publish(draft16_materialized).ok, "empty-component namespace publishes");
            const auto frame = cat4moq_test::decode(unusual_transport.writes.at(1).bytes, DraftVersion::kDraft16);
            ok &= expect(!observed.empty() && observed[0].track_namespace == frame.track_namespace,
                         "provider namespace exactly matches wire components for empty/slash-only names");
        }

        {
            // A cnf-bound credential travels with a DPoP proof on SETUP and on every request.
            static constexpr const char* kDpopTestKeyPem =
                "-----BEGIN PRIVATE KEY-----\n"
                "MIGHAgEAMBMGByqGSM49AgEGCCqGSM49AwEHBG0wawIBAQQgU3h+w6OcQb7NjtQ7\n"
                "6aieEEHRnxoVYpDlWpCL05Z90DqhRANCAASPODFHeV2mkUnOM2ZV8dKYrtDudx2H\n"
                "3j9HRjWk4R/IkLcCEfFyvYPuTzwqIhB6kV8vu8VnscyTUEw/WNV6tvXV\n"
                "-----END PRIVATE KEY-----\n";
            AuthorizationConfig bound;
            bound.setup_credential = Credential{{0xa1}};
            bound.action_credential = Credential{{0xa2}};
            bound.dpop_signer = DpopSigner::from_pem(kDpopTestKeyPem);
            MockTransport transport;
            transport.reads[0].push_back(encode_server_setup_message({.draft = DraftVersion::kDraft16, .max_request_id = 8}));
            queue_publish_ok_responses(transport, DraftVersion::kDraft16, {2, 4});
            MoqtSession session(transport, "org/stream", true, false, false, false, std::chrono::seconds(30), bound);
            ok &= expect(session.connect(endpoint, tls).ok, "cnf-bound session connects");
            ok &= expect(session.publish(draft16_materialized).ok, "cnf-bound publication succeeds");
            if (transport.writes.size() >= 4) {
                std::set<std::string> jtis;
                for (std::size_t i = 0; i < 4; ++i) {
                    const auto frame = cat4moq_test::decode(transport.writes[i].bytes, DraftVersion::kDraft16);
                    ok &= expect(frame.authorization_tokens.size() == 2, "credential and proof on every authorized message");
                    if (frame.authorization_tokens.size() != 2) continue;
                    const auto& proof = frame.authorization_tokens[1];
                    ok &= expect(proof.size() > 2 && proof[0] == 3 && proof[1] == 17, "proof is a USE_VALUE token of type 17");
                    const std::string jwt(proof.begin() + 2, proof.end());
                    const auto first_dot = jwt.find('.');
                    const auto second_dot = jwt.find('.', first_dot + 1);
                    const auto payload_bytes = decode_base64_token(jwt.substr(first_dot + 1, second_dot - first_dot - 1), true);
                    const std::string payload(payload_bytes.begin(), payload_bytes.end());
                    const auto jti_at = payload.find("\"jti\":\"");
                    jtis.insert(payload.substr(jti_at, payload.find('"', jti_at + 7) - jti_at));
                    const char* expected_actx = i == 0 ? "\"action\":\"SETUP\"}"
                        : i == 1 ? "\"action\":\"PUB_NS\",\"tns\":[\"org\",\"stream\"]}"
                        : frame.track_name == "catalog" ? "\"action\":\"PUBLISH\",\"tns\":[\"org\",\"stream\"],\"tn\":\"catalog\"}"
                        : "\"action\":\"PUBLISH\",\"tns\":[\"org\",\"stream\"],\"tn\":\"vide_1\"}";
                    ok &= expect(payload.find(expected_actx) != std::string::npos, "proof actx names the message's action and target");
                }
                ok &= expect(jtis.size() == 4, "every proof carries a fresh jti");
            } else ok &= expect(false, "cnf-bound publication writes setup and requests");
        }

        auth.credential_provider = [](const Resource&) -> Credential { throw std::runtime_error("secret credential"); };
        MockTransport denied;
        denied.reads[0].push_back(encode_server_setup_message({.draft = DraftVersion::kDraft16, .max_request_id = 8}));
        MoqtSession denied_session(denied, "org/stream", true, false, false, false, std::chrono::seconds(30), auth);
        ok &= expect(denied_session.connect(endpoint, tls).ok, "denied provider transport connects");
        status = denied_session.publish(draft16_materialized);
        ok &= expect(!status.ok && status.message.find("secret") == std::string::npos && denied.writes.size() == 1,
                     "provider failure aborts before unauthorized namespace and sanitizes diagnostics");
    }

    {
        const std::vector<std::uint8_t> raw_cwt{0xa1, 0x18, 0x64, 0x81, 0x83};
        const auto auth_token = openmoq::publisher::cat4moq::wrap_cat_token(raw_cwt);
        openmoq::publisher::cat4moq::AuthorizationConfig auth_config;
        auth_config.setup_token = auth_token;
        auth_config.action_token = auth_token;

        MockTransport auth_transport;
        auth_transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft16,
            .max_request_id = 8,
        }));
        queue_subscribe_requests(auth_transport,
                                 DraftVersion::kDraft16,
                                 kTestTrackNamespace,
                                 {{1, "catalog"}, {3, "vide_1"}},
                                 false,
                                 1);
        MoqtSession auth_session(auth_transport,
                                 std::string(kTestTrackNamespace),
                                 false,
                                 false,
                                 false,
                                 false,
                                 std::chrono::seconds(30),
                                 auth_config);
        status = auth_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected auth session connect to succeed");
        status = auth_session.publish(draft16_materialized);
        ok &= expect(status.ok, "expected auth session publish to succeed");
        ok &= expect(auth_transport.writes.size() >= 2,
                     "expected auth session to write setup and namespace messages");
        if (auth_transport.writes.size() >= 2) {
            ok &= expect(cat4moq_test::decode(auth_transport.writes[0].bytes, DraftVersion::kDraft16).parameters.at(3) == auth_token.bytes,
                         "expected setup message to include configured CAT token");
            ok &= expect(cat4moq_test::decode(auth_transport.writes[1].bytes, DraftVersion::kDraft16).parameters.at(3) == auth_token.bytes,
                         "expected namespace publish to include configured CAT token");
        }

        MockTransport auth_forward_transport;
        auth_forward_transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft16,
            .max_request_id = 8,
        }));
        queue_publish_ok_responses(auth_forward_transport, DraftVersion::kDraft16, {2, 4});
        MoqtSession auth_forward_session(auth_forward_transport,
                                         std::string(kTestTrackNamespace),
                                         true,
                                         false,
                                         false,
                                         false,
                                         std::chrono::seconds(30),
                                         auth_config);
        status = auth_forward_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected auth forward session connect to succeed");
        status = auth_forward_session.publish(draft16_materialized);
        ok &= expect(status.ok, "expected auth forward session publish to succeed");
        ok &= expect(auth_forward_transport.writes.size() >= 3,
                     "expected auth forward session to write setup, namespace, and publish messages");
        if (auth_forward_transport.writes.size() >= 3) {
            ok &= expect(cat4moq_test::decode(auth_forward_transport.writes[2].bytes, DraftVersion::kDraft16).parameters.at(3) == auth_token.bytes,
                         "expected publish track request to include configured CAT token");
        }
    }

    const auto draft14_wt_setup = encode_setup_message({
        .draft = DraftVersion::kDraft14,
        .transport = openmoq::publisher::transport::TransportKind::kWebTransport,
        .authority = "example.com:4433",
        .path = "/moq",
        .max_request_id = kExpectedClientMaxRequestId,
    });
    authority.clear();
    path.clear();
    max_request_id = 1;
    ok &= expect(decode_setup_fields(draft14_wt_setup,
                                     DraftVersion::kDraft14,
                                     openmoq::publisher::transport::TransportKind::kWebTransport,
                                     authority,
                                     path,
                                     max_request_id),
                 "expected draft-14 WebTransport CLIENT_SETUP to decode");
    ok &= expect(authority.empty(), "expected draft-14 WebTransport CLIENT_SETUP to omit authority");
    ok &= expect(path.empty(), "expected draft-14 WebTransport CLIENT_SETUP to omit path");
    ok &= expect(max_request_id == kExpectedClientMaxRequestId,
                 "expected draft-14 WebTransport CLIENT_SETUP max_request_id");

    const auto draft16_wt_setup = encode_setup_message({
        .draft = DraftVersion::kDraft16,
        .transport = openmoq::publisher::transport::TransportKind::kWebTransport,
        .authority = "example.com:4433",
        .path = "/moq",
        .max_request_id = kExpectedClientMaxRequestId,
    });
    authority.clear();
    path.clear();
    max_request_id = 1;
    ok &= expect(decode_setup_fields(draft16_wt_setup,
                                     DraftVersion::kDraft16,
                                     openmoq::publisher::transport::TransportKind::kWebTransport,
                                     authority,
                                     path,
                                     max_request_id),
                 "expected draft-16 WebTransport CLIENT_SETUP to decode");
    ok &= expect(authority.empty(), "expected draft-16 WebTransport CLIENT_SETUP to omit authority");
    ok &= expect(path.empty(), "expected draft-16 WebTransport CLIENT_SETUP to omit path");
    ok &= expect(max_request_id == kExpectedClientMaxRequestId,
                 "expected draft-16 WebTransport CLIENT_SETUP max_request_id");
    ok &= expect(message_type(draft16_transport.writes[1].bytes) == 0x06, "expected draft-16 PUBLISH_NAMESPACE");
    ok &= expect(draft16_transport.writes[1].bytes == std::vector<std::uint8_t>({0x06, 0x00, 0x0b, 0x00, 0x01, 0x07,
                                                                                  0x69, 0x6e, 0x74, 0x65, 0x72, 0x6f,
                                                                                  0x70, 0x00}),
                 "expected draft-16 namespace write to use the configured track namespace");
    ok &= expect(message_type(draft16_transport.writes[2].bytes) == 0x04, "expected first draft-16 SUBSCRIBE_OK");
    ok &= expect(message_type(draft16_transport.writes[3].bytes) == 0x04, "expected second draft-16 SUBSCRIBE_OK");
    ok &= expect(object_write_indices(draft16_transport).size() == 2, "expected two draft-16 object stream writes");
    ok &= expect(control_message_count(draft16_transport, 0x0b) == 2,
                 "expected two draft-16 PUBLISH_DONE messages");
    ok &= expect(message_type(draft16_transport.writes[8].bytes) == 0x09,
                 "expected draft-16 PUBLISH_NAMESPACE_DONE");
    ok &= expect(draft16_transport.writes[8].bytes == std::vector<std::uint8_t>({0x09, 0x00, 0x01, 0x00}),
                 "expected draft-16 PUBLISH_NAMESPACE_DONE to contain only the request ID");

    {
        MockTransport draft16_publish_reject_transport;
        draft16_publish_reject_transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft16,
            .max_request_id = 8,
        }));
        draft16_publish_reject_transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft16, 0));
        draft16_publish_reject_transport.reads[0].push_back(
            openmoq::publisher::transport::encode_request_error_message(
                DraftVersion::kDraft16, 2, 0x2, 0, "publish rejected"));
        MoqtSession draft16_publish_reject_session(
            draft16_publish_reject_transport, std::string(kTestTrackNamespace), true);
        status = draft16_publish_reject_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected draft-16 publish-reject session connect to succeed");
        status = draft16_publish_reject_session.publish(draft16_materialized);
        ok &= expect(!status.ok, "expected draft-16 publish to fail on REQUEST_ERROR publish rejection");
        ok &= expect(status.failure_kind == FailureKind::kEndpointPermanent,
                     "expected a relay publish rejection to skip same-endpoint retries");
        ok &= expect(status.message != "timed out waiting for publish acknowledgements",
                     "expected draft-16 publish REQUEST_ERROR to fail directly, not via ack timeout");
    }

    {
        MockTransport draft14_duplicate_publish_ok_id_transport;
        draft14_duplicate_publish_ok_id_transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft14,
            .max_request_id = 8,
        }));
        draft14_duplicate_publish_ok_id_transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft14, 0));
        draft14_duplicate_publish_ok_id_transport.reads[0].push_back(
            encode_publish_ok_message(DraftVersion::kDraft14, 2, 1));
        draft14_duplicate_publish_ok_id_transport.reads[0].push_back(
            encode_publish_ok_message(DraftVersion::kDraft14, 2, 1));
        MoqtSession draft14_duplicate_publish_ok_id_session(
            draft14_duplicate_publish_ok_id_transport, std::string(kTestTrackNamespace), true);
        status = draft14_duplicate_publish_ok_id_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected draft-14 duplicate-publish-ok-id session connect to succeed");
        status = draft14_duplicate_publish_ok_id_session.publish(
            materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft14), source_bytes));
        ok &= expect(!status.ok, "expected draft-14 publish to fail on duplicate PUBLISH_OK request_id");
        ok &= expect(status.message == "received duplicate publish response request_id",
                     "expected strict duplicate publish response failure for draft-14");
    }

    {
        MockTransport draft14_duplicate_publish_error_id_transport;
        draft14_duplicate_publish_error_id_transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft14,
            .max_request_id = 8,
        }));
        draft14_duplicate_publish_error_id_transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft14, 0));
        // First response succeeds for request_id=2.
        draft14_duplicate_publish_error_id_transport.reads[0].push_back(
            encode_publish_ok_message(DraftVersion::kDraft14, 2, 1));
        // Then a duplicate response for same request_id=2 appears as PUBLISH_ERROR.
        std::vector<std::uint8_t> duplicate_publish_error_payload = encode_varint(2);
        const auto error_code = encode_varint(0x2);
        const auto reason = encode_varint(5);
        duplicate_publish_error_payload.insert(duplicate_publish_error_payload.end(), error_code.begin(), error_code.end());
        duplicate_publish_error_payload.insert(duplicate_publish_error_payload.end(), reason.begin(), reason.end());
        duplicate_publish_error_payload.insert(duplicate_publish_error_payload.end(), {'d', 'u', 'p', 'e', '2'});
        std::vector<std::uint8_t> duplicate_publish_error = encode_varint(0x1f);
        const std::vector<std::uint8_t> duplicate_publish_error_length =
            encode_varint(duplicate_publish_error_payload.size());
        duplicate_publish_error.insert(
            duplicate_publish_error.end(),
            duplicate_publish_error_length.begin(),
            duplicate_publish_error_length.end());
        duplicate_publish_error.insert(
            duplicate_publish_error.end(), duplicate_publish_error_payload.begin(), duplicate_publish_error_payload.end());
        draft14_duplicate_publish_error_id_transport.reads[0].push_back(duplicate_publish_error);

        MoqtSession draft14_duplicate_publish_error_id_session(
            draft14_duplicate_publish_error_id_transport, std::string(kTestTrackNamespace), true);
        status = draft14_duplicate_publish_error_id_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected draft-14 duplicate-publish-error-id session connect to succeed");
        status = draft14_duplicate_publish_error_id_session.publish(
            materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft14), source_bytes));
        ok &= expect(!status.ok, "expected draft-14 publish to fail on duplicate publish response ID");
        ok &= expect(status.message == "received duplicate publish response request_id",
                     "expected duplicate publish response rejection for draft-14 PUBLISH_ERROR");
    }

    {
        MockTransport draft16_invalid_publish_ok_id_transport;
        draft16_invalid_publish_ok_id_transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft16,
            .max_request_id = 8,
        }));
        draft16_invalid_publish_ok_id_transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft16, 0));
        // request_id=1 is odd/invalid for client-initiated publish requests.
        draft16_invalid_publish_ok_id_transport.reads[0].push_back(
            encode_publish_ok_message(DraftVersion::kDraft16, 1, 1));
        MoqtSession draft16_invalid_publish_ok_id_session(
            draft16_invalid_publish_ok_id_transport, std::string(kTestTrackNamespace), true);
        status = draft16_invalid_publish_ok_id_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected draft-16 invalid-publish-ok-id session connect to succeed");
        status = draft16_invalid_publish_ok_id_session.publish(draft16_materialized);
        ok &= expect(!status.ok, "expected draft-16 publish to fail on invalid PUBLISH_OK request_id");
        ok &= expect(status.message == "received invalid request_id in PUBLISH_OK",
                     "expected strict invalid publish request_id failure");
        ok &= expect(draft16_invalid_publish_ok_id_transport.last_close_code == 0x3,
                     "expected invalid PUBLISH_OK request_id to close with PROTOCOL_VIOLATION");
    }

    {
        MockTransport draft16_unknown_publish_ok_param_transport;
        draft16_unknown_publish_ok_param_transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft16,
            .max_request_id = 8,
        }));
        draft16_unknown_publish_ok_param_transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft16, 0));
        std::vector<std::uint8_t> payload = encode_varint(2);
        const std::vector<std::uint8_t> parameter_count = encode_varint(1);
        const std::vector<std::uint8_t> unknown_parameter_delta = encode_varint(0x11);
        const std::vector<std::uint8_t> unknown_parameter_length = encode_varint(0);
        payload.insert(payload.end(), parameter_count.begin(), parameter_count.end());
        payload.insert(payload.end(), unknown_parameter_delta.begin(), unknown_parameter_delta.end());
        payload.insert(payload.end(), unknown_parameter_length.begin(), unknown_parameter_length.end());
        std::vector<std::uint8_t> invalid_publish_ok = encode_varint(0x1e);
        append_be16(invalid_publish_ok, static_cast<std::uint16_t>(payload.size()));
        invalid_publish_ok.insert(invalid_publish_ok.end(), payload.begin(), payload.end());
        draft16_unknown_publish_ok_param_transport.reads[0].push_back(invalid_publish_ok);

        MoqtSession draft16_unknown_publish_ok_param_session(
            draft16_unknown_publish_ok_param_transport, std::string(kTestTrackNamespace), true);
        status = draft16_unknown_publish_ok_param_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected draft-16 unknown-param session connect to succeed");
        status = draft16_unknown_publish_ok_param_session.publish(draft16_materialized);
        ok &= expect(!status.ok, "expected draft-16 publish to fail on unknown PUBLISH_OK parameter");
        ok &= expect(status.message == "received invalid PUBLISH_OK",
                     "expected unknown PUBLISH_OK parameter to fail decode");
        ok &= expect(draft16_unknown_publish_ok_param_transport.last_close_code == 0x3,
                     "expected unknown PUBLISH_OK parameter to close with PROTOCOL_VIOLATION");
    }

    {
        MockTransport draft16_duplicate_publish_ok_id_transport;
        draft16_duplicate_publish_ok_id_transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft16,
            .max_request_id = 8,
        }));
        draft16_duplicate_publish_ok_id_transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft16, 0));
        draft16_duplicate_publish_ok_id_transport.reads[0].push_back(
            encode_publish_ok_message(DraftVersion::kDraft16, 2, 1));
        draft16_duplicate_publish_ok_id_transport.reads[0].push_back(
            encode_publish_ok_message(DraftVersion::kDraft16, 2, 1));
        MoqtSession draft16_duplicate_publish_ok_id_session(
            draft16_duplicate_publish_ok_id_transport, std::string(kTestTrackNamespace), true);
        status = draft16_duplicate_publish_ok_id_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected draft-16 duplicate-publish-ok-id session connect to succeed");
        status = draft16_duplicate_publish_ok_id_session.publish(draft16_materialized);
        ok &= expect(!status.ok, "expected draft-16 publish to fail on duplicate PUBLISH_OK request_id");
        ok &= expect(status.message == "received duplicate publish response request_id",
                     "expected strict duplicate publish response failure");
    }

    {
        const auto subscribe_namespace = encode_subscribe_namespace_message(DraftVersion::kDraft16, 7, kTestTrackNamespace);
        std::size_t message_size = 0;
        ok &= expect(openmoq::publisher::transport::next_control_message(
                         subscribe_namespace, DraftVersion::kDraft16, message_size),
                     "expected draft-16 SUBSCRIBE_NAMESPACE to frame with uint16 length");
        ok &= expect(message_size == subscribe_namespace.size(),
                     "expected draft-16 SUBSCRIBE_NAMESPACE frame size to match bytes");

        SubscribeNamespaceMessage decoded;
        ok &= expect(openmoq::publisher::transport::decode_subscribe_namespace_message(
                         subscribe_namespace, DraftVersion::kDraft16, decoded),
                     "expected draft-16 SUBSCRIBE_NAMESPACE with Subscribe Options to decode");
        ok &= expect(decoded.request_id == 7, "expected draft-16 SUBSCRIBE_NAMESPACE request_id");
        ok &= expect(decoded.track_namespace_prefix.size() == 1 &&
                         decoded.track_namespace_prefix.front() == kTestTrackNamespace,
                     "expected draft-16 SUBSCRIBE_NAMESPACE prefix");
    }

    {
        const auto subscribe_namespace = encode_subscribe_namespace_message(DraftVersion::kDraft18, 7, kTestTrackNamespace);
        std::size_t message_size = 0;
        ok &= expect(message_type(subscribe_namespace) == 0x50,
                     "expected draft-18 SUBSCRIBE_NAMESPACE type 0x50");
        ok &= expect(openmoq::publisher::transport::next_control_message(
                         subscribe_namespace, DraftVersion::kDraft18, message_size),
                     "expected draft-18 SUBSCRIBE_NAMESPACE to frame with uint16 length");
        ok &= expect(message_size == subscribe_namespace.size(),
                     "expected draft-18 SUBSCRIBE_NAMESPACE frame size to match bytes");

        SubscribeNamespaceMessage decoded;
        ok &= expect(openmoq::publisher::transport::decode_subscribe_namespace_message(
                         subscribe_namespace, DraftVersion::kDraft18, decoded),
                     "expected draft-18 SUBSCRIBE_NAMESPACE to decode");
        ok &= expect(decoded.request_id == 7, "expected draft-18 SUBSCRIBE_NAMESPACE request_id");
        ok &= expect(decoded.track_namespace_prefix.size() == 1 &&
                         decoded.track_namespace_prefix.front() == kTestTrackNamespace,
                     "expected draft-18 SUBSCRIBE_NAMESPACE prefix");
    }

    {
        openmoq::publisher::transport::PublishOk empty_publish_ok;
        ok &= expect(openmoq::publisher::transport::decode_publish_ok(
                         encode_publish_ok_message(DraftVersion::kDraft16, 9), DraftVersion::kDraft16, empty_publish_ok),
                     "expected empty draft-16 PUBLISH_OK parameters to decode");
        ok &= expect(empty_publish_ok.request_id == 9, "expected draft-16 PUBLISH_OK request_id");
        ok &= expect(empty_publish_ok.forward == 1, "expected draft-16 PUBLISH_OK default FORWARD=1");
        ok &= expect(empty_publish_ok.subscriber_priority == 128,
                     "expected draft-16 PUBLISH_OK default SUBSCRIBER_PRIORITY=128");

        openmoq::publisher::transport::PublishOk forward_zero_publish_ok;
        ok &= expect(openmoq::publisher::transport::decode_publish_ok(
                         encode_publish_ok_message(DraftVersion::kDraft16, 11, 0),
                         DraftVersion::kDraft16,
                         forward_zero_publish_ok),
                     "expected draft-16 PUBLISH_OK FORWARD parameter to decode");
        ok &= expect(forward_zero_publish_ok.forward == 0, "expected draft-16 PUBLISH_OK FORWARD=0");

        const std::vector<std::uint8_t> invalid_forward_publish_ok = {
            0x1e, 0x00, 0x04, 0x0b, 0x01, 0x10, 0x02,
        };
        openmoq::publisher::transport::PublishOk invalid_forward;
        ok &= expect(!openmoq::publisher::transport::decode_publish_ok(
                         invalid_forward_publish_ok, DraftVersion::kDraft16, invalid_forward),
                     "expected invalid draft-16 PUBLISH_OK FORWARD value to be rejected");
    }

    {
        const auto request_error =
            openmoq::publisher::transport::encode_request_error_message(
                DraftVersion::kDraft16, 7, 2, 25, "track does not exist");
        openmoq::publisher::transport::RequestError decoded{};
        ok &= expect(openmoq::publisher::transport::decode_request_error(
                         request_error, DraftVersion::kDraft16, decoded),
                     "expected draft-16 REQUEST_ERROR with retry_interval to decode");
        ok &= expect(decoded.request_id == 7, "expected draft-16 REQUEST_ERROR request_id");
        ok &= expect(decoded.error_code == 2, "expected draft-16 REQUEST_ERROR error_code");
        ok &= expect(decoded.retry_interval == 25, "expected draft-16 REQUEST_ERROR retry_interval");
        ok &= expect(decoded.reason == "track does not exist", "expected draft-16 REQUEST_ERROR reason");
    }

    const std::vector<std::uint8_t> split_server_setup = encode_server_setup_message({
        .draft = DraftVersion::kDraft14,
        .max_request_id = 23,
    });
    MockTransport segmented_transport;
    segmented_transport.reads[0].push_back(
        std::vector<std::uint8_t>(split_server_setup.begin(), split_server_setup.begin() + 3));
    segmented_transport.reads[0].push_back(
        std::vector<std::uint8_t>(split_server_setup.begin() + 3, split_server_setup.end()));
    queue_subscribe_requests(segmented_transport, DraftVersion::kDraft14, kTestTrackNamespace, {{1, "catalog"}, {3, "vide_1"}});
    MoqtSession segmented_session(segmented_transport, std::string(kTestTrackNamespace));
    status = segmented_session.connect(endpoint, tls);
    ok &= expect(status.ok, "expected segmented setup connect to succeed");
    status = segmented_session.publish(materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft14), source_bytes));
    ok &= expect(status.ok, "expected segmented SERVER_SETUP path to publish successfully");

    MockTransport extra_server_setup_param_transport;
    extra_server_setup_param_transport.reads[0].push_back(
        std::vector<std::uint8_t>({0x21, 0x00, 0x0f, 0xc0, 0x00, 0x00, 0x00, 0xff, 0x00, 0x00, 0x0e, 0x02,
                                   0x02, 0x40, 0x64, 0x04, 0x44, 0x00}));
    queue_subscribe_requests(extra_server_setup_param_transport,
                             DraftVersion::kDraft14,
                             kTestTrackNamespace,
                             {{1, "catalog"}, {3, "vide_1"}});
    MoqtSession extra_server_setup_param_session(extra_server_setup_param_transport, std::string(kTestTrackNamespace));
    status = extra_server_setup_param_session.connect(endpoint, tls);
    ok &= expect(status.ok, "expected SERVER_SETUP with extra even-numbered parameter to connect successfully");
    status = extra_server_setup_param_session.publish(
        materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft14), source_bytes));
    ok &= expect(status.ok, "expected publish to succeed after SERVER_SETUP with extra even-numbered parameter");

    MockTransport explicit_draft16_server_setup_transport;
    explicit_draft16_server_setup_transport.reads[0].push_back(
        std::vector<std::uint8_t>({0x21, 0x00, 0x0c, 0xc0, 0x00, 0x00, 0x00, 0xff, 0x00, 0x00, 0x10, 0x01,
                                   0x02, 0x40, 0x64}));
    explicit_draft16_server_setup_transport.reads[0].push_back(
        encode_publish_namespace_ok_message(DraftVersion::kDraft16, 0));
    MoqtSession explicit_draft16_server_setup_session(explicit_draft16_server_setup_transport,
                                                      std::string(kTestTrackNamespace),
                                                      false,
                                                      false,
                                                      false,
                                                      std::chrono::seconds(5));
    status = explicit_draft16_server_setup_session.connect(endpoint, tls);
    ok &= expect(status.ok, "expected explicit-version draft-16 SERVER_SETUP to connect successfully");
    status = explicit_draft16_server_setup_session.publish(make_multitrack_plan(DraftVersion::kDraft16));
    ok &= expect(status.ok, "expected publish to succeed after explicit-version draft-16 SERVER_SETUP");

    ok &= expect(bytes_equal(encode_varint(0), {0x00}), "expected single-byte varint encoding");
    ok &= expect(bytes_equal(encode_varint(63), {0x3f}), "expected max one-byte varint encoding");
    ok &= expect(bytes_equal(encode_varint(64), {0x40, 0x40}), "expected two-byte varint encoding");
    ok &= expect(bytes_equal(encode_varint(16383), {0x7f, 0xff}), "expected max two-byte varint encoding");
    ok &= expect(bytes_equal(encode_varint(16384), {0x80, 0x00, 0x40, 0x00}), "expected four-byte varint encoding");
    ok &= expect(bytes_equal(encode_varint(1073741824ULL), {0xc0, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00}),
                 "expected eight-byte varint encoding");
    ok &= expect(encode_varint(4611686018427387904ULL).empty(), "expected oversized varint encoding to fail");

    const auto draft14_setup = encode_setup_message({
        .draft = DraftVersion::kDraft14,
        .authority = "example.com:4433",
        .path = "/moq",
        .max_request_id = 0,
    });
    const auto draft16_setup = encode_setup_message({
        .draft = DraftVersion::kDraft16,
        .authority = "example.com:4433",
        .path = "/moq",
        .max_request_id = 0,
    });
    if (!bytes_equal(draft14_setup,
                     {0x20, 0x00, 0x24, 0x01, 0xc0, 0x00, 0x00, 0x00, 0xff, 0x00, 0x00, 0x0e, 0x03, 0x05, 0x10,
                      0x65, 0x78, 0x61, 0x6d, 0x70, 0x6c, 0x65, 0x2e, 0x63, 0x6f, 0x6d, 0x3a, 0x34, 0x34, 0x33,
                      0x33, 0x01, 0x04, 0x2f, 0x6d, 0x6f, 0x71, 0x02, 0x00})) {
        std::cerr << "draft14 actual: " << hex_dump(draft14_setup) << '\n';
        ok = false;
    }
    if (!bytes_equal(draft16_setup,
                     {0x20, 0x00, 0x1b, 0x03, 0x01, 0x04, 0x2f, 0x6d, 0x6f, 0x71, 0x01, 0x00, 0x03, 0x10, 0x65,
                      0x78, 0x61, 0x6d, 0x70, 0x6c, 0x65, 0x2e, 0x63, 0x6f, 0x6d, 0x3a, 0x34, 0x34, 0x33, 0x33})) {
        std::cerr << "draft16 actual: " << hex_dump(draft16_setup) << '\n';
        ok = false;
    }

    {
        MockTransport draft18_transport;
        draft18_transport.reads[3].push_back(encode_draft18_setup_response());
        draft18_transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        draft18_transport.reads[4].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft18, 2));
        draft18_transport.reads[8].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft18, 4));

        MoqtSession draft18_session(draft18_transport, std::string(kTestTrackNamespace), true);
        status = draft18_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected draft-18 session connect to succeed");

        const PublishPlan draft18_materialized =
            materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft18), source_bytes);
        status = draft18_session.publish(draft18_materialized);
        ok &= expect(status.ok, "expected draft-18 publish to succeed");
        ok &= expect(draft18_transport.writes.size() >= 4, "expected draft-18 request-stream writes");
        if (draft18_transport.writes.size() >= 4) {
            ok &= expect(draft18_transport.writes[0].stream_id == 2,
                         "expected draft-18 setup on client unidirectional control stream");
            ok &= expect(draft18_transport.writes[1].stream_id == 0 &&
                             message_type(draft18_transport.writes[1].bytes) == 0x06,
                         "expected draft-18 PUBLISH_NAMESPACE on dedicated request stream");
            ok &= expect(draft18_transport.writes[2].stream_id == 4 &&
                             message_type(draft18_transport.writes[2].bytes) == 0x1d,
                         "expected first draft-18 PUBLISH on dedicated request stream");
            ok &= expect(draft18_transport.writes[3].stream_id == 8 &&
                             message_type(draft18_transport.writes[3].bytes) == 0x1d,
                         "expected second draft-18 PUBLISH on dedicated request stream");
        }
        ok &= expect(draft18_transport.opens.size() >= 4 &&
                         draft18_transport.opens[0].direction == StreamDirection::kUnidirectional &&
                         draft18_transport.opens[1].direction == StreamDirection::kBidirectional,
                     "expected draft-18 to use uni setup then bidi request streams");
    }

    {
        MockTransport draft18_wt_transport;
        draft18_wt_transport.reads[3].push_back(encode_draft18_setup_response());
        EndpointConfig wt_endpoint = endpoint;
        wt_endpoint.transport = openmoq::publisher::transport::TransportKind::kWebTransport;
        wt_endpoint.path = "/moq";

        MoqtSession draft18_wt_session(draft18_wt_transport, std::string(kTestTrackNamespace), true);
        status = draft18_wt_session.connect(wt_endpoint, tls);
        ok &= expect(status.ok, "expected draft-18 WebTransport session connect to succeed");

        const PublishPlan draft18_materialized =
            materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft18), source_bytes);
        status = draft18_wt_session.publish(draft18_materialized);
        ok &= expect(!status.ok, "expected draft-18 WebTransport publish to stop after setup without request fixtures");
        ok &= expect(!draft18_wt_transport.writes.empty(), "expected draft-18 WebTransport SETUP write");
        if (!draft18_wt_transport.writes.empty()) {
            const auto& setup = draft18_wt_transport.writes.front().bytes;
            std::size_t offset = 0;
            std::uint64_t type = 0;
            ok &= expect(decode_vi64(setup, offset, type) && type == 0x2f00,
                         "expected draft-18 WebTransport setup type SETUP");
            ok &= expect(offset + 2 == setup.size() && setup[offset] == 0 && setup[offset + 1] == 0,
                         "expected draft-18 WebTransport SETUP to omit AUTHORITY and PATH options");
        }
    }

    {
        MockTransport draft18_legacy_setup_transport;
        draft18_legacy_setup_transport.reads[3].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft16,
            .max_request_id = 0,
        }));

        MoqtSession draft18_legacy_setup_session(
            draft18_legacy_setup_transport, std::string(kTestTrackNamespace), true);
        status = draft18_legacy_setup_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected draft-18 legacy-setup session connect to defer setup");

        const PublishPlan draft18_materialized =
            materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft18), source_bytes);
        status = draft18_legacy_setup_session.publish(draft18_materialized);
        ok &= expect(!status.ok, "expected draft-18 to reject legacy SERVER_SETUP");
        ok &= expect(status.message == "received invalid SETUP message",
                     "expected draft-18 legacy SERVER_SETUP rejection to name SETUP");
        ok &= expect(draft18_legacy_setup_transport.last_close_code == 0x3,
                     "expected invalid draft-18 SETUP to close with PROTOCOL_VIOLATION");
    }

    {
        MockTransport draft18_subscribe_tracks_transport;
        draft18_subscribe_tracks_transport.reads[3].push_back(encode_draft18_setup_response());
        draft18_subscribe_tracks_transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        draft18_subscribe_tracks_transport.reads[1].push_back(
            encode_subscribe_tracks_message(91, kTestTrackNamespace));
        draft18_subscribe_tracks_transport.reads[4].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 2));
        draft18_subscribe_tracks_transport.reads[8].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 4));

        MoqtSession draft18_subscribe_tracks_session(
            draft18_subscribe_tracks_transport,
            std::string(kTestTrackNamespace),
            false,
            false,
            false,
            std::chrono::seconds(1));
        status = draft18_subscribe_tracks_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected draft-18 SUBSCRIBE_TRACKS session connect to succeed");

        const PublishPlan draft18_materialized =
            materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft18), source_bytes);
        status = draft18_subscribe_tracks_session.publish(draft18_materialized);
        ok &= expect(status.ok, "expected draft-18 SUBSCRIBE_TRACKS publish to succeed");

        bool saw_subscribe_tracks_ok = false;
        bool saw_first_publish = false;
        bool saw_second_publish = false;
        for (const auto& write : draft18_subscribe_tracks_transport.writes) {
            if (write.stream_id == 1 && message_type(write.bytes) == 0x07) {
                saw_subscribe_tracks_ok = true;
            }
            if (write.stream_id == 4 && message_type(write.bytes) == 0x1d) {
                saw_first_publish = true;
            }
            if (write.stream_id == 8 && message_type(write.bytes) == 0x1d) {
                saw_second_publish = true;
            }
        }
        ok &= expect(saw_subscribe_tracks_ok, "expected SUBSCRIBE_TRACKS response stream REQUEST_OK");
        ok &= expect(saw_first_publish && saw_second_publish,
                     "expected SUBSCRIBE_TRACKS to publish matching draft-18 tracks on request streams");
    }

    {
        // Draft-21 reserves 0x1E ("PUBLISH_OK in <= 17"); PUBLISH is answered with
        // REQUEST_OK, so a 0x1E response on the PUBLISH stream is a violation.
        MockTransport transport;
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft21, 0));
        std::vector<std::uint8_t> payload = encode_moqint(DraftVersion::kDraft21, 91);
        append_bytes(payload, encode_moqint(DraftVersion::kDraft21, 1));
        append_bytes(payload, encode_moqint(DraftVersion::kDraft21, kTestTrackNamespace.size()));
        payload.insert(payload.end(), kTestTrackNamespace.begin(), kTestTrackNamespace.end());
        append_bytes(payload, encode_moqint(DraftVersion::kDraft21, 0));
        std::vector<std::uint8_t> subscribe_tracks = encode_moqint(DraftVersion::kDraft21, 0x51);
        append_be16(subscribe_tracks, static_cast<std::uint16_t>(payload.size()));
        subscribe_tracks.insert(subscribe_tracks.end(), payload.begin(), payload.end());
        transport.reads[1].push_back(subscribe_tracks);
        transport.reads[4].push_back(std::vector<std::uint8_t>{0x1e, 0x00, 0x00});

        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "expected draft-21 reserved PUBLISH_OK connect to succeed");
        const PublishPlan materialized =
            materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft21), source_bytes);
        const TransportStatus reserved_status = session.publish(materialized);
        ok &= expect(!reserved_status.ok && transport.last_close_code == 0x3,
                     "expected draft-21 reserved 0x1E PUBLISH response to close with PROTOCOL_VIOLATION");
    }

    {
        // A draft-21 SUBSCRIBE_TRACKS may carry a LOCATION_FILTER for the tracks
        // it publishes (§9.18.1, §3.5). Rather than over-deliver, this publisher
        // declines it with REQUEST_ERROR NOT_SUPPORTED and keeps the session.
        MockTransport transport;
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft21, 0));
        std::vector<std::uint8_t> payload = encode_moqint(DraftVersion::kDraft21, 91);
        append_bytes(payload, encode_moqint(DraftVersion::kDraft21, 1));
        append_bytes(payload, encode_moqint(DraftVersion::kDraft21, kTestTrackNamespace.size()));
        payload.insert(payload.end(), kTestTrackNamespace.begin(), kTestTrackNamespace.end());
        append_bytes(payload, encode_moqint(DraftVersion::kDraft21, 1));     // one parameter
        append_bytes(payload, encode_moqint(DraftVersion::kDraft21, 0x21));  // LOCATION_FILTER
        append_bytes(payload, encode_moqint(DraftVersion::kDraft21, 2));
        append_bytes(payload, encode_moqint(DraftVersion::kDraft21, 12));
        append_bytes(payload, encode_moqint(DraftVersion::kDraft21, 5));
        std::vector<std::uint8_t> subscribe_tracks = encode_moqint(DraftVersion::kDraft21, 0x51);
        append_be16(subscribe_tracks, static_cast<std::uint16_t>(payload.size()));
        subscribe_tracks.insert(subscribe_tracks.end(), payload.begin(), payload.end());
        transport.reads[1].push_back(subscribe_tracks);

        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "expected draft-21 filtered SUBSCRIBE_TRACKS connect to succeed");
        const PublishPlan materialized =
            materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft21), source_bytes);
        static_cast<void>(session.publish(materialized));
        bool saw_not_supported = false;
        bool saw_publish = false;
        for (const auto& write : transport.writes) {
            if (write.stream_id == 1 && message_type(write.bytes) == 0x05) {
                openmoq::publisher::transport::RequestError error;
                saw_not_supported =
                    openmoq::publisher::transport::decode_request_error(write.bytes, DraftVersion::kDraft21, error) &&
                    error.error_code == 0x3;
            }
            saw_publish = saw_publish || message_type(write.bytes) == 0x1d;
        }
        ok &= expect(saw_not_supported, "expected filtered draft-21 SUBSCRIBE_TRACKS to receive REQUEST_ERROR NOT_SUPPORTED");
        ok &= expect(!saw_publish, "expected declined draft-21 SUBSCRIBE_TRACKS to publish no tracks");
        ok &= expect(transport.last_close_code == 0,
                     "expected declining SUBSCRIBE_TRACKS not to close the session with an error");
    }

    {
        // A {0,0} Next Object LOCATION_FILTER matches PUBLISH's own delivery start
        // (§9.8: "Delivery starts at the Next Object"), so it is accepted.
        MockTransport transport;
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft21, 0));
        std::vector<std::uint8_t> payload = encode_moqint(DraftVersion::kDraft21, 91);
        append_bytes(payload, encode_moqint(DraftVersion::kDraft21, 1));
        append_bytes(payload, encode_moqint(DraftVersion::kDraft21, kTestTrackNamespace.size()));
        payload.insert(payload.end(), kTestTrackNamespace.begin(), kTestTrackNamespace.end());
        append_bytes(payload, encode_moqint(DraftVersion::kDraft21, 1));     // one parameter
        append_bytes(payload, encode_moqint(DraftVersion::kDraft21, 0x21));  // LOCATION_FILTER {0,0}
        append_bytes(payload, encode_moqint(DraftVersion::kDraft21, 2));
        append_bytes(payload, encode_moqint(DraftVersion::kDraft21, 0));
        append_bytes(payload, encode_moqint(DraftVersion::kDraft21, 0));
        std::vector<std::uint8_t> subscribe_tracks = encode_moqint(DraftVersion::kDraft21, 0x51);
        append_be16(subscribe_tracks, static_cast<std::uint16_t>(payload.size()));
        subscribe_tracks.insert(subscribe_tracks.end(), payload.begin(), payload.end());
        transport.reads[1].push_back(subscribe_tracks);
        transport.reads[4].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft21, 2));
        transport.reads[8].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft21, 4));

        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "expected draft-21 Next Object SUBSCRIBE_TRACKS connect to succeed");
        const PublishPlan materialized =
            materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft21), source_bytes);
        status = session.publish(materialized);
        bool saw_ok = false;
        bool saw_publish = false;
        for (const auto& write : transport.writes) {
            saw_ok = saw_ok || (write.stream_id == 1 && message_type(write.bytes) == 0x07);
            saw_publish = saw_publish || message_type(write.bytes) == 0x1d;
        }
        ok &= expect(status.ok && saw_ok && saw_publish,
                     "expected a Next Object draft-21 SUBSCRIBE_TRACKS filter to be accepted and publish tracks");
    }

    {
        MockTransport draft18_subscribe_transport;
        draft18_subscribe_transport.reads[3].push_back(encode_draft18_setup_response());
        draft18_subscribe_transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        const std::vector<std::uint8_t> subscribe_message =
            encode_subscribe_message(91, kTestTrackNamespace, "vide_1", 1, DraftVersion::kDraft18);
        const auto subscribe_split = subscribe_message.begin() + 4;
        const std::vector<std::uint8_t> subscribe_prefix(subscribe_message.begin(), subscribe_split);
        const std::vector<std::uint8_t> subscribe_suffix(subscribe_split, subscribe_message.end());

        MoqtSession draft18_subscribe_session(
            draft18_subscribe_transport,
            std::string(kTestTrackNamespace),
            false,
            false,
            false,
            std::chrono::seconds(1));
        status = draft18_subscribe_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected draft-18 SUBSCRIBE session connect to succeed");

        bool injected_subscribe = false;
        draft18_subscribe_transport.on_accept_timeout =
            [&](MockTransport& transport, StreamDirection direction) {
                if (!injected_subscribe && direction == StreamDirection::kBidirectional) {
                    transport.reads[1].push_back(subscribe_prefix);
                    transport.reads[1].push_back(subscribe_suffix);
                    injected_subscribe = true;
                }
            };

        const PublishPlan draft18_materialized =
            materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft18), source_bytes);
        status = draft18_subscribe_session.publish(draft18_materialized);
        ok &= expect(status.ok, "expected draft-18 SUBSCRIBE request stream publish to succeed");
        ok &= expect(injected_subscribe, "expected draft-18 SUBSCRIBE to arrive during the control-stream wait");

        bool saw_subscribe_ok_on_request_stream = false;
        bool saw_object_on_unidirectional_stream = false;
        bool saw_publish_done_on_request_stream = false;
        for (const auto& write : draft18_subscribe_transport.writes) {
            if (write.stream_id == 1 && message_type(write.bytes) == 0x04) {
                saw_subscribe_ok_on_request_stream = true;
            }
            if ((write.stream_id & 0x2ULL) != 0 && message_type(write.bytes) != 0x2f00) {
                saw_object_on_unidirectional_stream = true;
            }
            if (write.stream_id == 1 && message_type(write.bytes) == 0x0b) {
                saw_publish_done_on_request_stream = true;
            }
        }
        ok &= expect(saw_subscribe_ok_on_request_stream,
                     "expected draft-18 SUBSCRIBE_OK on the inbound request stream");
        ok &= expect(saw_object_on_unidirectional_stream,
                     "expected draft-18 SUBSCRIBE objects on unidirectional streams");
        ok &= expect(saw_publish_done_on_request_stream,
                     "expected draft-18 PUBLISH_DONE on the inbound request stream");
    }

    {
        MockTransport draft18_subscribe_namespace_transport;
        draft18_subscribe_namespace_transport.reads[3].push_back(encode_draft18_setup_response());
        draft18_subscribe_namespace_transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        draft18_subscribe_namespace_transport.reads[1].push_back(
            encode_subscribe_namespace_message(DraftVersion::kDraft18, 91, kTestTrackNamespace));

        MoqtSession draft18_subscribe_namespace_session(
            draft18_subscribe_namespace_transport,
            std::string(kTestTrackNamespace),
            false,
            false,
            false,
            std::chrono::seconds(1));
        status = draft18_subscribe_namespace_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected draft-18 SUBSCRIBE_NAMESPACE session connect to succeed");

        const PublishPlan draft18_materialized =
            materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft18), source_bytes);
        status = draft18_subscribe_namespace_session.publish(draft18_materialized);
        ok &= expect(status.ok, "expected draft-18 SUBSCRIBE_NAMESPACE request stream publish to succeed");

        bool saw_namespace_request_ok = false;
        for (const auto& write : draft18_subscribe_namespace_transport.writes) {
            if (write.stream_id == 1 && message_type(write.bytes) == 0x07) {
                saw_namespace_request_ok = true;
            }
        }
        ok &= expect(saw_namespace_request_ok,
                     "expected draft-18 SUBSCRIBE_NAMESPACE REQUEST_OK on the inbound request stream");
    }

    for (const DraftVersion draft : {DraftVersion::kDraft18, DraftVersion::kDraft21, DraftVersion::kDraft22}) {
        const std::string draft_name = draft == DraftVersion::kDraft18 ? "draft-18" : "draft-21";
        const auto run_missing_request = [&](bool namespace_request) {
            MockTransport transport;
            transport.reads[3].push_back(draft == DraftVersion::kDraft18
                                             ? encode_draft18_setup_response()
                                             : encode_server_setup_message({.draft = draft, .max_request_id = 32}));
            transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
            if (namespace_request) {
                transport.reads[1].push_back(
                    encode_subscribe_namespace_message(draft, 91, "unknown-prefix"));
            } else {
                transport.reads[1].push_back(
                    encode_subscribe_message(91, kTestTrackNamespace, "unknown-track", 1, draft));
            }

            MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false,
                               std::chrono::seconds(1));
            if (!session.connect(endpoint, tls).ok) return false;
            const PublishPlan materialized = materialize_publish_plan(
                make_span_backed_plan(draft), source_bytes);
            if (!session.publish(materialized).ok) return false;

            for (const auto& write : transport.writes) {
                if (write.stream_id != 1 || message_type(write.bytes) != 0x05) continue;
                openmoq::publisher::transport::RequestError error;
                if (openmoq::publisher::transport::decode_request_error(write.bytes, draft, error)) {
                    return error.error_code == 0x10;
                }
            }
            return false;
        };
        ok &= expect(run_missing_request(false), draft_name + " uses DOES_NOT_EXIST for an unknown track");
        ok &= expect(run_missing_request(true), draft_name + " uses DOES_NOT_EXIST for an unknown namespace prefix");
    }

    {
        MockTransport transport;
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        transport.reads[1].push_back(
            encode_subscribe_namespace_message(DraftVersion::kDraft18, 91, kTestTrackNamespace));
        transport.reads[5].push_back(
            encode_subscribe_namespace_message(DraftVersion::kDraft18, 93, kTestTrackNamespace));
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false,
                            std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "expected namespace-overlap test connect to succeed");
        const PublishPlan materialized =
            materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft18), source_bytes);
        const TransportStatus publish_status = session.publish(materialized);
        std::optional<std::uint64_t> second_namespace_error;
        for (const auto& write : transport.writes) {
            if (write.stream_id != 5 || message_type(write.bytes) != 0x05) continue;
            openmoq::publisher::transport::RequestError error;
            if (openmoq::publisher::transport::decode_request_error(
                    write.bytes, DraftVersion::kDraft18, error)) {
                second_namespace_error = error.error_code;
            }
        }
        ok &= expect(publish_status.ok, "expected namespace overlap to be a request-level rejection");
        ok &= expect(second_namespace_error == 0x30,
                     "expected overlapping draft-18 SUBSCRIBE_NAMESPACE to use PREFIX_OVERLAP");
    }

    {
        MockTransport transport;
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        transport.reads[1].push_back(
            encode_subscribe_message(91, kTestTrackNamespace, "vide_1", 1, DraftVersion::kDraft18));
        transport.reads[5].push_back(
            encode_subscribe_message(93, kTestTrackNamespace, "vide_1", 1, DraftVersion::kDraft18));
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false,
                            std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "expected duplicate-subscription test connect to succeed");
        const PublishPlan materialized =
            materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft18), source_bytes);
        const TransportStatus publish_status = session.publish(materialized);
        std::optional<std::uint64_t> second_subscribe_error;
        for (const auto& write : transport.writes) {
            if (write.stream_id != 5 || message_type(write.bytes) != 0x05) continue;
            openmoq::publisher::transport::RequestError error;
            if (openmoq::publisher::transport::decode_request_error(
                    write.bytes, DraftVersion::kDraft18, error)) {
                second_subscribe_error = error.error_code;
            }
        }
        ok &= expect(publish_status.ok, "expected duplicate SUBSCRIBE to be a request-level rejection");
        ok &= expect(second_subscribe_error == 0x19,
                     "expected duplicate draft-18 SUBSCRIBE to use DUPLICATE_SUBSCRIPTION");
    }

    {
        MockTransport draft18_legacy_subscribe_namespace_transport;
        draft18_legacy_subscribe_namespace_transport.reads[3].push_back(encode_draft18_setup_response());
        draft18_legacy_subscribe_namespace_transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        std::vector<std::uint8_t> legacy_subscribe_namespace =
            encode_subscribe_namespace_message(DraftVersion::kDraft18, 91, kTestTrackNamespace);
        legacy_subscribe_namespace[0] = 0x11;
        draft18_legacy_subscribe_namespace_transport.reads[1].push_back(legacy_subscribe_namespace);

        MoqtSession draft18_legacy_subscribe_namespace_session(
            draft18_legacy_subscribe_namespace_transport,
            std::string(kTestTrackNamespace),
            false,
            false,
            false,
            std::chrono::seconds(1));
        status = draft18_legacy_subscribe_namespace_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected draft-18 legacy SUBSCRIBE_NAMESPACE session connect to succeed");

        const PublishPlan draft18_materialized =
            materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft18), source_bytes);
        status = draft18_legacy_subscribe_namespace_session.publish(draft18_materialized);
        ok &= expect(!status.ok, "expected draft-18 legacy SUBSCRIBE_NAMESPACE type to fail");
        ok &= expect(status.message == "received unsupported request stream",
                     "expected draft-18 legacy SUBSCRIBE_NAMESPACE to be treated as unsupported request type");
    }

    {
        MockTransport draft18_control_subscribe_transport;
        draft18_control_subscribe_transport.reads[3].push_back(encode_draft18_setup_response());
        draft18_control_subscribe_transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        draft18_control_subscribe_transport.reads[3].push_back(
            encode_subscribe_message(91, kTestTrackNamespace, "vide_1", 0, DraftVersion::kDraft18));

        MoqtSession draft18_control_subscribe_session(
            draft18_control_subscribe_transport,
            std::string(kTestTrackNamespace),
            false,
            false,
            false,
            std::chrono::seconds(1));
        status = draft18_control_subscribe_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected draft-18 misplaced-control SUBSCRIBE session connect to succeed");

        const PublishPlan draft18_materialized =
            materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft18), source_bytes);
        status = draft18_control_subscribe_session.publish(draft18_materialized);
        ok &= expect(!status.ok, "expected draft-18 SUBSCRIBE on control stream to fail");
        ok &= expect(status.message == "draft-18 request message received on control stream",
                     "expected explicit draft-18 control-stream request rejection");
    }

    {
        MockTransport draft18_bad_response_transport;
        draft18_bad_response_transport.reads[3].push_back(encode_draft18_setup_response());
        // Inject SUBSCRIBE (0x03) on namespace request stream where REQUEST_OK/REQUEST_ERROR is expected.
        draft18_bad_response_transport.reads[0].push_back(
            encode_subscribe_message(1, kTestTrackNamespace, "catalog", 0, DraftVersion::kDraft18));
        MoqtSession draft18_bad_response_session(draft18_bad_response_transport, std::string(kTestTrackNamespace), true);
        status = draft18_bad_response_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected draft-18 bad-response session connect to succeed");

        const PublishPlan draft18_materialized =
            materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft18), source_bytes);
        status = draft18_bad_response_session.publish(draft18_materialized);
        ok &= expect(!status.ok, "expected draft-18 publish to fail on unexpected request-stream response");
        ok &= expect(status.message == "unexpected response type for request stream",
                     "expected strict request-stream response validation message");
    }

    {
        MockTransport draft18_wrong_type_transport;
        draft18_wrong_type_transport.reads[3].push_back(encode_draft18_setup_response());
        // Namespace request stream receives the removed standalone PUBLISH_OK
        // type instead of draft-18 REQUEST_OK.
        std::vector<std::uint8_t> removed_publish_ok_type =
            encode_publish_ok_message(DraftVersion::kDraft18, 9, 1);
        removed_publish_ok_type[0] = 0x1e;
        draft18_wrong_type_transport.reads[0].push_back(removed_publish_ok_type);

        MoqtSession draft18_wrong_type_session(draft18_wrong_type_transport, std::string(kTestTrackNamespace), true);
        status = draft18_wrong_type_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected draft-18 wrong-type session connect to succeed");

        const PublishPlan draft18_materialized =
            materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft18), source_bytes);
        status = draft18_wrong_type_session.publish(draft18_materialized);
        ok &= expect(!status.ok, "expected draft-18 publish to fail on wrong response type");
        ok &= expect(status.message == "unexpected response type for request stream",
                     "expected strict request/response type correlation failure message");
    }

    {
        MockTransport draft18_goaway_transport;
        draft18_goaway_transport.reads[3].push_back(encode_draft18_setup_response());
        // GOAWAY message on namespace request stream:
        // type=0x10, length=0.
        draft18_goaway_transport.reads[0].push_back(std::vector<std::uint8_t>{0x10, 0x00, 0x00});

        MoqtSession draft18_goaway_session(draft18_goaway_transport, std::string(kTestTrackNamespace), true);
        status = draft18_goaway_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected draft-18 GOAWAY session connect to succeed");

        const PublishPlan draft18_materialized =
            materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft18), source_bytes);
        status = draft18_goaway_session.publish(draft18_materialized);
        ok &= expect(!status.ok, "expected draft-18 publish to surface request-stream GOAWAY migration");
        ok &= expect(status.message == "request stream received GOAWAY migration",
                     "expected explicit GOAWAY request-stream migration message");
        ok &= expect(status.failure_kind == FailureKind::kRetryable,
                     "expected request-stream GOAWAY to re-establish publication");
        ok &= expect(draft18_goaway_transport.state() == ConnectionState::kConnected,
                     "expected request-stream GOAWAY not to close draft-18 session");
        ok &= expect(!draft18_goaway_transport.reset_calls.empty() &&
                         draft18_goaway_transport.reset_calls.back().first == 0,
                     "expected request-stream GOAWAY to reset the old request stream");
    }

    {
        MockTransport draft18_duplicate_response_transport;
        draft18_duplicate_response_transport.reads[3].push_back(encode_draft18_setup_response());
        draft18_duplicate_response_transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        draft18_duplicate_response_transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));

        MoqtSession draft18_duplicate_response_session(
            draft18_duplicate_response_transport, std::string(kTestTrackNamespace), true);
        status = draft18_duplicate_response_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected draft-18 duplicate-response session connect to succeed");

        const PublishPlan draft18_materialized =
            materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft18), source_bytes);
        status = draft18_duplicate_response_session.publish(draft18_materialized);
        ok &= expect(!status.ok, "expected draft-18 publish to fail on duplicate response");
        ok &= expect(status.message == "multiple responses on request stream",
                     "expected duplicate request-stream response failure message");
    }

    {
        // After a successful draft-18 publish, close() resets all request stream IDs.
        // MockTransport draft-18 stream IDs: 2=local setup/control, 0=PUBLISH_NAMESPACE,
        // 4=first PUBLISH, 8=second PUBLISH.
        MockTransport d18_retain_transport;
        d18_retain_transport.reads[3].push_back(encode_draft18_setup_response());
        d18_retain_transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        d18_retain_transport.reads[4].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft18, 2));
        d18_retain_transport.reads[8].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft18, 4));

        MoqtSession d18_retain_session(d18_retain_transport, std::string(kTestTrackNamespace), true);
        TransportStatus st = d18_retain_session.connect(endpoint, tls);
        ok &= expect(st.ok, "draft-18 retain: connect should succeed");

        const PublishPlan d18_plan =
            materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft18), source_bytes);
        st = d18_retain_session.publish(d18_plan);
        ok &= expect(st.ok, "draft-18 retain: publish should succeed");

        st = d18_retain_session.close();
        ok &= expect(st.ok, "draft-18 retain: close should succeed");

        const auto& resets = d18_retain_transport.reset_calls;
        ok &= expect(resets.size() == 3,
                     "expected 3 reset_stream calls on close (1 namespace + 2 track)");

        std::set<std::uint64_t> reset_ids;
        for (const auto& [sid, ec] : resets) {
            reset_ids.insert(sid);
            ok &= expect(ec == 0, "expected error_code 0 for all resets");
        }
        ok &= expect(reset_ids.count(0) == 1, "expected namespace stream 0 to be reset");
        ok &= expect(reset_ids.count(4) == 1, "expected track stream 4 to be reset");
        ok &= expect(reset_ids.count(8) == 1, "expected track stream 8 to be reset");
    }

    {
        // Calling close() twice must not re-reset already-cleared stream IDs.
        MockTransport d18_dc_transport;
        d18_dc_transport.reads[3].push_back(encode_draft18_setup_response());
        d18_dc_transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        d18_dc_transport.reads[4].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft18, 2));
        d18_dc_transport.reads[8].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft18, 4));

        MoqtSession d18_dc_session(d18_dc_transport, std::string(kTestTrackNamespace), true);
        d18_dc_session.connect(endpoint, tls);
        const PublishPlan d18_plan2 =
            materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft18), source_bytes);
        d18_dc_session.publish(d18_plan2);

        d18_dc_session.close();
        const std::size_t after_first = d18_dc_transport.reset_calls.size();
        d18_dc_session.close();
        ok &= expect(d18_dc_transport.reset_calls.size() == after_first,
                     "second close() must not re-reset already-cleared stream IDs");
    }

    MockTransport close_transport;
    MoqtSession close_session(close_transport, std::string(kTestTrackNamespace));
    status = close_session.connect(endpoint, tls);
    ok &= expect(status.ok, "expected close session connect to succeed");
    status = close_session.close(7);
    ok &= expect(status.ok, "expected close to succeed");
    ok &= expect(close_transport.last_close_code == 7, "expected close code to propagate");

    {
        MockTransport timeout_transport;
        timeout_transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft14,
            .max_request_id = 8,
        }));
        queue_subscribe_requests(timeout_transport,
                                 DraftVersion::kDraft14,
                                 kTestTrackNamespace,
                                 {{1, "catalog"}, {3, "vide_1"}});
        MoqtSession timeout_session(
            timeout_transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(11));
        status = timeout_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected custom-timeout session connect to succeed");
        status = timeout_session.publish(
            materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft14), source_bytes));
        ok &= expect(status.ok, "expected publish to succeed with custom subscriber timeout");
        ok &= expect(std::find(timeout_transport.read_timeouts.begin(),
                               timeout_transport.read_timeouts.end(),
                               std::chrono::seconds(11)) != timeout_transport.read_timeouts.end(),
                     "expected custom subscriber timeout to reach transport reads");
    }

    {
        MockTransport idle_publish_transport;
        idle_publish_transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft16,
            .max_request_id = 8,
        }));
        idle_publish_transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft16, 0));
        MoqtSession idle_publish_session(
            idle_publish_transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(5));
        status = idle_publish_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected idle-publish session connect to succeed");
        status = idle_publish_session.publish(make_multitrack_plan(DraftVersion::kDraft16));
        ok &= expect(status.ok, "expected idle publish without subscribers to exit cleanly");
        ok &= expect(!idle_publish_transport.writes.empty() &&
                         message_type(idle_publish_transport.writes.back().bytes) == 0x09,
                     "expected idle publish flow to send PUBLISH_NAMESPACE_DONE");
        ok &= expect(std::find(idle_publish_transport.read_timeouts.begin(),
                               idle_publish_transport.read_timeouts.end(),
                               std::chrono::seconds(5)) != idle_publish_transport.read_timeouts.end(),
                     "expected idle publish to honor the configured subscriber timeout");
    }

    {
        MockTransport closed_idle_publish_transport;
        closed_idle_publish_transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft16,
            .max_request_id = 8,
        }));
        closed_idle_publish_transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft16, 0));
        closed_idle_publish_transport.missing_read_error = "webtransport connection closed";
        MoqtSession closed_idle_publish_session(
            closed_idle_publish_transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(5));
        status = closed_idle_publish_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected closed-idle session connect to succeed");
        status = closed_idle_publish_session.publish(make_multitrack_plan(DraftVersion::kDraft16));
        ok &= expect(status.ok, "expected idle publish to exit cleanly when the control stream closes");
        ok &= expect(!closed_idle_publish_transport.writes.empty() &&
                         message_type(closed_idle_publish_transport.writes.back().bytes) == 0x09,
                     "expected closed-idle publish flow to send PUBLISH_NAMESPACE_DONE");
    }

    for (const DraftVersion draft : {DraftVersion::kDraft14, DraftVersion::kDraft16}) {
        MockTransport live_transport;
        live_transport.reads[0].push_back(encode_server_setup_message({
            .draft = draft,
            .max_request_id = 8,
        }));
        live_transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));

        openmoq::publisher::cat4moq::AuthorizationConfig live_auth;
        std::vector<openmoq::publisher::cat4moq::Resource> live_resources;
        live_auth.credential_provider = [&](const auto& resource) {
            live_resources.push_back(resource);
            return openmoq::publisher::cat4moq::Credential{{static_cast<std::uint8_t>(resource.track_name ? 0xa4 : 0xa2)}};
        };
        MoqtSession live_session(
            live_transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1), live_auth);
        status = live_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected live session connect to succeed");

        const auto live_bytes = make_live_init_mp4();
        std::string live_input_bytes(live_bytes.begin(), live_bytes.end());
        std::istringstream live_input(live_input_bytes);
        status = live_session.publish_live(live_input, draft, false);
        ok &= expect(status.ok, "expected live publish to avoid blocking on preannounce PUBLISH_OK");
        ok &= expect(live_resources.size() == 2 && live_resources[1].track_name == "vide_1",
                     "live stdin selects namespace and media credentials independently");
        for (const auto& write : live_transport.writes) {
            if (message_type(write.bytes) == 0x1d) {
                ok &= expect(cat4moq_test::decode(write.bytes, draft).parameters.at(3) ==
                    std::vector<std::uint8_t>{3, 1, 0xa4}, "live stdin PUBLISH uses selected media credential");
            }
        }
        ok &= expect(control_message_count(live_transport, 0x1d) == 1,
                     "expected live publish to preannounce one media track");
        ok &= expect(!live_transport.writes.empty() &&
                         message_type(live_transport.writes.back().bytes) == 0x09,
                     "expected live publish to finish with PUBLISH_NAMESPACE_DONE");
    }

    {
        // stdin live input publishes growing media timeline tracks when asked to:
        // the catalog lists the timeline and timeline objects follow the media.
        const auto run_live_timeline = [&](bool timeline_enabled) {
            MockTransport live_transport;
            queue_draft16_scheduling_prefix(live_transport);
            MoqtSession live_session(live_transport, std::string(kTestTrackNamespace), /*auto_forward=*/true, /*publish_catalog=*/true,
                                     false, std::chrono::seconds(1));
            if (timeline_enabled) {
                live_session.set_msf_timeline(true, false);
            }
            ok &= expect(live_session.connect(endpoint, tls).ok, "expected live timeline session to connect");
            const auto live_bytes = concat({make_live_init_mp4(), make_live_media_fragment(0, 0xA1),
                                            make_live_media_fragment(1000, 0xA2), make_live_media_fragment(2000, 0xA3)});
            std::istringstream live_input(std::string(live_bytes.begin(), live_bytes.end()));
            const auto live_status = live_session.publish_live(live_input, DraftVersion::kDraft16, true);
            ok &= expect(live_status.ok, "expected live timeline publish to succeed: " + live_status.message);
            std::string all_bytes;
            for (const auto& write : live_transport.writes) {
                all_bytes.append(write.bytes.begin(), write.bytes.end());
            }
            for (const auto& write : live_transport.object_write_attempts) {
                all_bytes.append(write.bytes.begin(), write.bytes.end());
            }
            return all_bytes;
        };
        const std::string without_timeline = run_live_timeline(false);
        ok &= expect(without_timeline.find("[[") == std::string::npos,
                     "expected no timeline object on stdin live input by default");
        const std::string with_timeline = run_live_timeline(true);
        ok &= expect(with_timeline.find("timeline") != std::string::npos,
                     "expected the stdin live publish to announce a media timeline track");
        // The stdin reader trims each track's queue to its latest two groups, so
        // whether group 0 is sent before the reader reaches group 2 depends on
        // timing. Groups 1 and 2 are always sent; only they are asserted, and
        // not at the start of the list, which group 0's record would occupy.
        ok &= expect(with_timeline.find("[41,[1,0],") != std::string::npos &&
                         with_timeline.find("[83,[2,0],") != std::string::npos,
                     "expected a timeline object listing the published media Locations");
    }

    {
        // Regression for the stack owner's required behavior: once publish_live()
        // has sent PUBLISH_NAMESPACE, a relay that never acknowledges it must NOT
        // cause the session to tear down. moqxr should still publish its tracks
        // and enter the await-subscriptions loop, exiting only via the normal
        // subscriber-timeout idle path (or when the RTMP/stdin source ends), not
        // because the ack never arrived. Before the fix, collect_control_
        // acknowledgements()'s read_stream timeout ("timed out waiting for
        // stream data") was propagated straight out of publish_live() as fatal.
        MockTransport no_ack_transport;
        no_ack_transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft16,
            .max_request_id = 8,
        }));
        // Deliberately no PUBLISH_NAMESPACE_OK/REQUEST_OK queued for stream 0:
        // once the setup message is consumed, every further read on the control
        // stream reports the same failure a real transport reports for a
        // genuine per-read timeout with a healthy connection.
        no_ack_transport.missing_read_error = "timed out waiting for stream data";

        MoqtSession no_ack_session(
            no_ack_transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        status = no_ack_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected no-ack session connect to succeed");

        const auto no_ack_bytes = make_live_init_mp4();
        std::string no_ack_input_bytes(no_ack_bytes.begin(), no_ack_bytes.end());
        std::istringstream no_ack_input(no_ack_input_bytes);
        status = no_ack_session.publish_live(no_ack_input, DraftVersion::kDraft16, false);
        ok &= expect(status.ok,
                     "expected publish_live to tolerate a missing namespace acknowledgement "
                     "rather than tearing the session down");
        ok &= expect(control_message_count(no_ack_transport, 0x1d) == 1,
                     "expected publish_live to still preannounce media tracks after a missing ack");
        ok &= expect(!no_ack_transport.writes.empty() &&
                         message_type(no_ack_transport.writes.back().bytes) == 0x09,
                     "expected publish_live to still reach a clean PUBLISH_NAMESPACE_DONE exit "
                     "via the normal idle await-subscribe timeout, not an error return");
    }

    {
        // Companion regression: an acknowledgement that arrives late (after
        // collect_control_acknowledgements() has already given up and
        // publish_live() has moved on) must be consumed harmlessly by the main
        // control-message loop rather than being lost or mis-parsed as a
        // protocol violation. PUBLISH_NAMESPACE_OK/REQUEST_OK (type 0x07) is not
        // one of the message types process_control_messages() acts on, so it
        // should simply be drained off pending_control_bytes_ once it shows up.
        MockTransport late_ack_transport;
        late_ack_transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft16,
            .max_request_id = 8,
        }));
        // No ack queued yet -- the first collect_control_acknowledgements() read
        // times out (same mechanism as the no-ack case above). on_read injects
        // the ack just before the *second* read of stream 0, modeling a relay
        // that answers slightly later than the initial short wait -- this is
        // read by the main await-subscribe loop, not by
        // collect_control_acknowledgements() (which has already returned).
        std::size_t stream0_reads = 0;
        late_ack_transport.on_read = [&stream0_reads](MockTransport& transport, std::uint64_t stream_id) {
            if (stream_id != 0) {
                return;
            }
            ++stream0_reads;
            if (stream0_reads == 2) {
                transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft16, 0));
            }
        };

        MoqtSession late_ack_session(
            late_ack_transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        status = late_ack_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected late-ack session connect to succeed");

        const auto late_ack_bytes = make_live_init_mp4();
        std::string late_ack_input_bytes(late_ack_bytes.begin(), late_ack_bytes.end());
        std::istringstream late_ack_input(late_ack_input_bytes);
        status = late_ack_session.publish_live(late_ack_input, DraftVersion::kDraft16, false);
        ok &= expect(status.ok,
                     "expected a late-arriving namespace acknowledgement to be consumed without "
                     "surfacing as a protocol violation");
        ok &= expect(stream0_reads >= 2,
                     "expected the main loop to perform a second read that picks up the late ack");
        ok &= expect(!late_ack_transport.writes.empty() &&
                         message_type(late_ack_transport.writes.back().bytes) == 0x09,
                     "expected the late-ack session to still reach a clean PUBLISH_NAMESPACE_DONE exit");
    }

    {
        // Phase 5 regression: CMSF 4.1.2 makes an absent contentProtectionRefIDs
        // mean "not protected", so a CENC-protected track (encv/sinf/schm/schi/
        // tenc) whose init segment carries no pssh anywhere makes
        // build_live_catalog() throw std::runtime_error rather than silently
        // publishing a catalog that misdescribes encrypted media as clear. The
        // stdin live path (publish_live) must catch that and return a failure
        // status instead of letting the exception unwind past this function --
        // in production, Publisher::publish_live's teardown (session->close(0)
        // + clear_active_session(), which populates stats_.last_error) only
        // runs when publish_live() returns rather than throws. This asserts
        // three things: (1) a failure status comes back rather than the
        // process aborting on an uncaught exception, (2) the message names the
        // missing pssh, and (3) the session is left in a state where the
        // caller's normal teardown (modeled here by close(0), matching
        // publisher_api.cpp's `active->session->close(0)`) still runs
        // cleanly and is observable on the transport -- so a future
        // regression that returns failure without leaving the session in a
        // closeable state still fails this test.
        MockTransport cenc_no_pssh_transport;
        cenc_no_pssh_transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft14,
            .max_request_id = 8,
        }));
        cenc_no_pssh_transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft14, 0));

        MoqtSession cenc_no_pssh_session(
            cenc_no_pssh_transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        status = cenc_no_pssh_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected CENC-no-pssh live session connect to succeed");

        const auto cenc_no_pssh_bytes = make_live_init_mp4_cenc_no_pssh();
        std::string cenc_no_pssh_input_bytes(cenc_no_pssh_bytes.begin(), cenc_no_pssh_bytes.end());
        std::istringstream cenc_no_pssh_input(cenc_no_pssh_input_bytes);
        status = cenc_no_pssh_session.publish_live(cenc_no_pssh_input, DraftVersion::kDraft14, false);
        ok &= expect(!status.ok,
                     "expected a CENC-protected track with no pssh to refuse the stdin live "
                     "publish rather than letting build_live_catalog's throw escape");
        ok &= expect(status.message.find("pssh") != std::string::npos,
                     "expected the failure status to name the missing pssh");
        ok &= expect(control_message_count(cenc_no_pssh_transport, 0x06) == 0,
                     "expected the refusal to bail out before announcing the namespace");

        const TransportStatus cenc_no_pssh_close_status = cenc_no_pssh_session.close(0);
        ok &= expect(cenc_no_pssh_close_status.ok,
                     "expected the caller's normal teardown (close(0)) to still succeed after "
                     "the guard returns a failure status");
        ok &= expect(cenc_no_pssh_transport.state() == ConnectionState::kClosed &&
                         cenc_no_pssh_transport.last_close_code == 0,
                     "expected teardown to actually reach the transport -- proving the session "
                     "was left in a closeable state rather than mid-unwind");
    }

    {
        // MSF section 11.3: after a live catalog has actually been published
        // through publish_live(), end_broadcast() must write a genuine final
        // catalog object onto the wire (not just send PUBLISH_DONE for media).
        //
        // C1 (final review): a prior round deferred the catalog
        // subscription's PUBLISH_DONE only when catalog_republish_interval_
        // was set (> 0). end_broadcast() can open a further catalog stream
        // on the same alias regardless of that knob, so at the DEFAULT
        // config (as configured here) the deferral must be unconditional --
        // section 10.11 forbids PUBLISH_DONE before every stream a
        // subscription will ever open has closed. This is verified two ways
        // below: (a) via on_read, observing mid-flight that the catalog
        // object goes out before PUBLISH_DONE does -- proving PUBLISH_DONE
        // is deferred to publish_live()'s own exit rather than sent
        // synchronously while processing the catalog SUBSCRIBE, which is
        // exactly the gap end_broadcast() could otherwise land a stream
        // into; and (b) the original assertion, retargeted: PUBLISH_DONE
        // must still be sent by the time publish_live() returns, just not
        // "immediately" in the old, unsafe sense.
        MockTransport end_broadcast_transport;
        end_broadcast_transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft14,
            .max_request_id = 8,
        }));
        end_broadcast_transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft14, 0));
        end_broadcast_transport.reads[0].push_back(
            encode_subscribe_message(1, kTestTrackNamespace, "catalog", 0));

        bool catalog_object_seen = false;
        bool observed_catalog_object_before_publish_done = false;
        end_broadcast_transport.on_read = [&](MockTransport& transport, std::uint64_t) {
            bool has_catalog_object = false;
            bool has_publish_done = false;
            for (const auto& write : transport.writes) {
                if (write.stream_id != 0) {
                    has_catalog_object = true;
                } else if (message_type(write.bytes) == 0x0b) {
                    has_publish_done = true;
                }
            }
            if (has_catalog_object) {
                catalog_object_seen = true;
                if (!has_publish_done) {
                    observed_catalog_object_before_publish_done = true;
                }
            }
        };

        // auto_forward=true so the loop keeps polling control (and calling
        // read_stream, which fires on_read above) for subscriber_timeout_
        // after EOF instead of exiting on the very next tick -- that grace
        // window is what gives on_read a chance to observe the wire between
        // send_catalog() and the deferred PUBLISH_DONE.
        MoqtSession end_broadcast_session(
            end_broadcast_transport, std::string(kTestTrackNamespace), true, false, false, std::chrono::seconds(1));
        status = end_broadcast_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected end-broadcast live session connect to succeed");

        const auto live_bytes = make_live_init_mp4();
        std::string live_input_bytes(live_bytes.begin(), live_bytes.end());
        std::istringstream live_input(live_input_bytes);
        status = end_broadcast_session.publish_live(live_input, DraftVersion::kDraft14, false);
        ok &= expect(status.ok, "expected end-broadcast live publish to succeed");
        ok &= expect(catalog_object_seen, "expected the catalog object to actually be sent");
        ok &= expect(observed_catalog_object_before_publish_done,
                     "expected at least one moment where the catalog object had gone out but "
                     "PUBLISH_DONE had not -- proving PUBLISH_DONE is deferred to publish_live()'s "
                     "own exit rather than sent synchronously while processing the catalog "
                     "SUBSCRIBE, even at the default catalog_republish_interval_ (section 10.11 "
                     "MUST NOT: end_broadcast() must still be free to open a further catalog "
                     "stream without racing an already-sent PUBLISH_DONE)");
        ok &= expect(control_message_count(end_broadcast_transport, 0x0b) >= 1,
                     "expected the live catalog subscription to still eventually receive "
                     "PUBLISH_DONE by the time publish_live() returns");

        const std::size_t writes_before_end = end_broadcast_transport.writes.size();
        status = end_broadcast_session.end_broadcast(
            openmoq::publisher::EndBroadcastMode::kTerminate, DraftVersion::kDraft14);
        ok &= expect(status.ok, "expected end_broadcast to succeed after a live catalog publish");
        ok &= expect(end_broadcast_transport.writes.size() > writes_before_end,
                     "expected end_broadcast to write the final catalog onto the wire");

        bool found_final_catalog = false;
        for (std::size_t i = writes_before_end; i < end_broadcast_transport.writes.size(); ++i) {
            std::uint64_t stream_type = 0;
            std::uint64_t track_alias = 0;
            std::uint64_t group_id = 0;
            std::uint64_t object_id_delta = 0;
            std::uint64_t payload_length = 0;
            std::vector<std::uint8_t> payload;
            if (decode_object_stream_fields(end_broadcast_transport.writes[i].bytes,
                                            stream_type,
                                            track_alias,
                                            group_id,
                                            object_id_delta,
                                            payload_length,
                                            payload)) {
                const std::string text(payload.begin(), payload.end());
                if (text.find("\"isComplete\":true") != std::string::npos) {
                    found_final_catalog = true;
                    ok &= expect(track_alias == 0, "expected the final catalog on the catalog track alias");
                    ok &= expect(group_id == 1,
                                 "expected the final catalog in a new group after the initial one");
                    ok &= expect(text.find("\"tracks\":[]") != std::string::npos,
                                 "expected the final catalog to carry an empty tracks array");
                }
            }
        }
        ok &= expect(found_final_catalog,
                     "expected end_broadcast to publish an isComplete final catalog on the wire");
    }

    {
        // The catalog timeout pair is negotiated inside publish_live(), but
        // the final independent catalog is sent later by end_broadcast().
        // Keep both draft-18 values across that boundary: stalling the final
        // object beyond its shorter object deadline must reset the exact new
        // catalog stream with DELIVERY_TIMEOUT rather than taking the legacy
        // timeout-free write path.
        using Clock = std::chrono::steady_clock;
        Clock::time_point now{};
        bool final_catalog_phase = false;
        MockTransport transport;
        transport.missing_read_error = "timed out waiting for stream data";
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        transport.reads[1].push_back(
            encode_subscribe_message(1,
                                     kTestTrackNamespace,
                                     "catalog",
                                     0,
                                     DraftVersion::kDraft18,
                                     100,
                                     250));
        transport.on_try_write_object =
            [&now, &final_catalog_phase](MockTransport&,
                                         const MockTransport::ObjectWriteEvent&) {
                if (final_catalog_phase) {
                    now += std::chrono::milliseconds(101);
                    return ObjectWriteResult{ObjectWriteDisposition::kWouldBlock,
                                             "stall final catalog"};
                }
                return ObjectWriteResult{ObjectWriteDisposition::kAccepted, {}};
            };

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            true,
                            false,
                            false,
                            false,
                            std::chrono::seconds(1),
                            {},
                            [&now]() { return now; });
        status = session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected draft-18 final-catalog deadline session connect to succeed");

        const auto live_bytes = make_live_init_mp4();
        std::string live_input_bytes(live_bytes.begin(), live_bytes.end());
        std::istringstream live_input(live_input_bytes);
        status = session.publish_live(live_input, DraftVersion::kDraft18, false);
        ok &= expect(status.ok, "expected initial draft-18 live catalog publish to succeed");

        const std::size_t attempts_before_final = transport.object_write_attempts.size();
        const std::size_t resets_before_final = transport.reset_calls.size();
        final_catalog_phase = true;
        status = session.end_broadcast(
            openmoq::publisher::EndBroadcastMode::kTerminate, DraftVersion::kDraft18);
        ok &= expect(status.ok, "expected final catalog deadline expiry to remain nonfatal");
        ok &= expect(transport.object_write_attempts.size() == attempts_before_final + 1,
                     "expected end_broadcast to forward the retained timeout pair through object admission");
        ok &= expect(transport.reset_calls.size() == resets_before_final + 1,
                     "expected one final-catalog delivery-timeout reset");
        if (transport.object_write_attempts.size() == attempts_before_final + 1 &&
            transport.reset_calls.size() == resets_before_final + 1) {
            const auto& attempt = transport.object_write_attempts.back();
            ok &= expect(attempt.options.object_deadline ==
                             Clock::time_point{} + std::chrono::milliseconds(100),
                         "expected final catalog to retain the 100 ms object timeout");
            ok &= expect(attempt.options.subgroup_deadline ==
                             Clock::time_point{} + std::chrono::milliseconds(250),
                         "expected final catalog to retain the independent 250 ms subgroup timeout");
            ok &= expect(transport.reset_calls.back() ==
                             std::pair<std::uint64_t, std::uint64_t>{attempt.stream_id, 0x02},
                         "expected final catalog expiry to reset its exact stream with 0x02");
        }
    }

    {
        // Fix round 1, Finding 1: draft-ietf-moq-transport-19 section 10.11
        // forbids sending PUBLISH_DONE for a subscription until every stream
        // it will ever open has closed. With catalog_republish_interval set,
        // more independent-catalog streams can open after the first one, so
        // PUBLISH_DONE for the catalog subscription must be deferred rather
        // than sent immediately (as it still correctly is when the interval
        // is zero, per the test above and the many other catalog-subscribe
        // tests in this file).
        //
        // Catalog object writes and control writes are disambiguated by
        // stream_id rather than by decoding message contents: a catalog
        // object write always lands on a freshly opened, non-control
        // stream_id (see SubgroupSenderState::serve), while PUBLISH_DONE is
        // always written to control_stream_id_ (0 here, since draft-14 does
        // not use request streams). Decoding PUBLISH_DONE's bytes with
        // decode_object_stream_fields can spuriously "succeed" (both are
        // varint sequences), so stream_id is the only reliable signal.
        //
        // auto-forward mode is used (rather than await-subscribe) so the
        // loop keeps polling for subscriber_timeout_ after EOF (see
        // eof_deadline in the auto-forward loop) instead of exiting on the
        // very next tick -- that grace window is what gives
        // maybe_republish_catalog() a chance to actually fire more than
        // once before the loop, and the deferred PUBLISH_DONE, exit.
        MockTransport republish_transport;
        republish_transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft14,
            .max_request_id = 8,
        }));
        republish_transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft14, 0));
        republish_transport.reads[0].push_back(
            encode_subscribe_message(1, kTestTrackNamespace, "catalog", 0));

        MoqtSession republish_session(
            republish_transport, std::string(kTestTrackNamespace), true, false, false, std::chrono::seconds(2));
        republish_session.set_catalog_republish_interval(std::chrono::seconds(1));
        status = republish_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected republish-interval session connect to succeed");

        const auto live_bytes = make_live_init_mp4();
        std::string live_input_bytes(live_bytes.begin(), live_bytes.end());
        std::istringstream live_input(live_input_bytes);
        status = republish_session.publish_live(live_input, DraftVersion::kDraft14, false);
        ok &= expect(status.ok, "expected republish-interval live publish to succeed");

        std::vector<std::size_t> catalog_object_indices;
        std::vector<std::size_t> catalog_publish_done_indices;
        for (std::size_t i = 0; i < republish_transport.writes.size(); ++i) {
            const auto& write = republish_transport.writes[i];
            if (write.stream_id != 0) {
                // Every non-control-stream write in this test is a catalog
                // object write: no media track was subscribed.
                catalog_object_indices.push_back(i);
                continue;
            }
            if (message_type(write.bytes) == 0x0b) {
                catalog_publish_done_indices.push_back(i);
            }
        }

        ok &= expect(!catalog_object_indices.empty(),
                     "expected at least the initial catalog object to have been written");
        ok &= expect(catalog_object_indices.size() >= 2,
                     "expected catalog_republish_interval to cause at least one republish before "
                     "the 2-second subscriber_timeout grace window closed");
        ok &= expect(catalog_publish_done_indices.size() == 1,
                     "expected exactly one PUBLISH_DONE for the catalog subscription");

        if (!catalog_object_indices.empty() && catalog_publish_done_indices.size() == 1) {
            ok &= expect(catalog_publish_done_indices.front() > catalog_object_indices.back(),
                         "expected PUBLISH_DONE to be deferred until after every catalog object "
                         "write, not sent immediately after the first one (section 10.11 MUST NOT)");
        }
    }

    {
        // Fix round 2, Finding 1 residual: the deferred catalog PUBLISH_DONE
        // must still be sent when publish_live() exits via an error path
        // (drain_queue()/process_control_messages()/maybe_republish_catalog()/
        // read_stream() failing partway through the loop), not just via the
        // graceful end-of-loop cleanup -- that is exactly what
        // DeferredCatalogPublishDoneGuard exists for.
        //
        // Getting a *deterministic* error exit out of MockTransport took two
        // discarded attempts, recorded here since each cost real debugging
        // time: (1) forcing the error via MockTransport::missing_read_error
        // alone races the await-subscribe loop's own graceful is_eof exit
        // check, which (with no media in this test's input) usually wins,
        // making the test flaky and, in several runs, unable to reach the
        // error path at all; (2) delaying queue->eof with a custom
        // sleep-before-EOF streambuf to try to win that race predictably
        // still did not reliably reach a second control read in practice.
        //
        // This version sidesteps the race entirely: a second, malformed
        // control message (type 0x03 SUBSCRIBE with a 1-byte payload, too
        // short for decode_subscribe_message to parse) is delivered in the
        // *same* chunk as the valid catalog SUBSCRIBE, so both are processed
        // within process_control_messages()'s first pass over that chunk,
        // before the loop ever re-checks is_eof. This deterministically
        // reaches `return {protocol_violation(transport_, "received invalid
        // SUBSCRIBE"), 0};` -- one of the early-return sites the reviewer
        // enumerated.
        //
        // What this test can and cannot observe: protocol_violation() calls
        // transport.close() before returning the failure, so by the time
        // DeferredCatalogPublishDoneGuard's destructor tries to write the
        // deferred PUBLISH_DONE, the mock transport is already closed and
        // the write correctly, silently fails (logged, not propagated, per
        // the guard's contract) -- there is no way to observe a
        // *successful* wire write here, because a real connection closed by
        // a protocol violation genuinely cannot carry any more data,
        // deferred or not. What this test verifies instead: (a) the catalog
        // object was actually sent before the error (proving send_catalog()
        // ran), (b) publish_live() truly exited via the error path and not
        // the graceful one, and (c) the guard's destructor actually *ran and
        // attempted* the deferred send -- observed via its warning
        // diagnostic on stderr, which only fires from inside the guard when
        // catalog_publish_done_deferred was still true at function exit.
        // I could not find, within reasonable effort, a MockTransport-
        // drivable error path that both reaches one of the early-return
        // sites and leaves the transport open enough to observe a
        // subsequent successful write; every reproducible decode-triggered
        // failure in this code goes through protocol_violation().
        MockTransport error_exit_transport;
        error_exit_transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft14,
            .max_request_id = 8,
        }));
        error_exit_transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft14, 0));
        std::vector<std::uint8_t> subscribe_then_malformed =
            encode_subscribe_message(1, kTestTrackNamespace, "catalog", 0);
        const std::vector<std::uint8_t> malformed_subscribe{0x03, 0x00, 0x01, 0xff};
        subscribe_then_malformed.insert(subscribe_then_malformed.end(), malformed_subscribe.begin(),
                                        malformed_subscribe.end());
        error_exit_transport.reads[0].push_back(subscribe_then_malformed);

        MoqtSession error_exit_session(
            error_exit_transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        error_exit_session.set_catalog_republish_interval(std::chrono::seconds(1));
        status = error_exit_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected error-exit session connect to succeed");

        const auto live_bytes = make_live_init_mp4();
        std::string live_input_bytes(live_bytes.begin(), live_bytes.end());
        std::istringstream live_input(live_input_bytes);

        std::ostringstream captured_stderr;
        std::streambuf* real_cerr_buf = std::cerr.rdbuf(captured_stderr.rdbuf());
        status = error_exit_session.publish_live(live_input, DraftVersion::kDraft14, false);
        std::cerr.rdbuf(real_cerr_buf);

        ok &= expect(!status.ok && status.message == "received invalid SUBSCRIBE",
                     "expected the malformed SUBSCRIBE to surface as an error from publish_live, "
                     "proving this test actually exercises an error-exit path and not the graceful one");

        bool saw_catalog_object = false;
        for (const auto& write : error_exit_transport.writes) {
            if (write.stream_id != 0) {
                saw_catalog_object = true;
            }
        }
        ok &= expect(saw_catalog_object, "expected the catalog object to have been sent before the error");
        ok &= expect(captured_stderr.str().find("failed to send deferred catalog PUBLISH_DONE") != std::string::npos,
                     "expected DeferredCatalogPublishDoneGuard's destructor to run and attempt the "
                     "deferred send on this error-exit path, logging its failure since the transport "
                     "is already closed by protocol_violation() by that point");
    }

    {
        // Regression: a session driven entirely through the batch publish()
        // path never calls catalog_publisher_.publish(), so it never learns
        // which track alias is "catalog" (build_published_tracks() assigns
        // alias 0 to whichever track appears first in the plan, which need
        // not be catalog). end_broadcast() must not guess: it should send
        // only the media PUBLISH_DONE and never inject a catalog JSON
        // payload onto some other track's alias.
        MockTransport batch_transport;
        batch_transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft14,
            .max_request_id = 8,
        }));
        queue_publish_ok_responses(batch_transport, DraftVersion::kDraft14, {2, 4});
        MoqtSession batch_session(batch_transport, std::string(kTestTrackNamespace), true);

        status = batch_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected batch-only session connect to succeed");
        status = batch_session.publish(
            materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft14), source_bytes));
        ok &= expect(status.ok, "expected batch-only publish to succeed");

        status = batch_session.end_broadcast(
            openmoq::publisher::EndBroadcastMode::kTerminate, DraftVersion::kDraft14);
        ok &= expect(status.ok, "expected end_broadcast to succeed on a batch-only session");

        bool leaked_catalog_write = false;
        for (const auto& write : batch_transport.writes) {
            std::uint64_t stream_type = 0;
            std::uint64_t track_alias = 0;
            std::uint64_t group_id = 0;
            std::uint64_t object_id_delta = 0;
            std::uint64_t payload_length = 0;
            std::vector<std::uint8_t> payload;
            if (decode_object_stream_fields(write.bytes, stream_type, track_alias, group_id, object_id_delta,
                                            payload_length, payload)) {
                const std::string text(payload.begin(), payload.end());
                if (text.find("\"isComplete\":true") != std::string::npos) {
                    leaked_catalog_write = true;
                }
            }
        }
        ok &= expect(!leaked_catalog_write,
                     "expected end_broadcast on a batch-only session to skip the unverified catalog alias");
    }

    {
        MockTransport object_live_transport;
        object_live_transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft14,
            .max_request_id = 8,
        }));
        object_live_transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft14, 0));
        object_live_transport.reads[0].push_back(
            encode_subscribe_message(1, kTestTrackNamespace, "events", 0));
        object_live_transport.reads[0].push_back({});

        std::vector<LiveObject> objects = {
            LiveObject{
                .track_name = "events",
                .group_id = 7,
                .subgroup_id = 0,
                .object_id = 3,
                .payload = {'O', 'K'},
            },
        };
        std::size_t object_index = 0;
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "events"}},
            .next_object = [&objects, &object_index]() -> std::optional<LiveObject> {
                if (object_index >= objects.size()) {
                    return std::nullopt;
                }
                return objects[object_index++];
            },
        };

        MoqtSession object_live_session(
            object_live_transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        // Preannounce is opt-in; this case exists to exercise it.
        object_live_session.set_preannounce_tracks(true);
        status = object_live_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected arbitrary live-object session connect to succeed");
        status = object_live_session.publish_live_objects(source, DraftVersion::kDraft14);
        ok &= expect(status.ok, "expected arbitrary live-object publish to succeed");
        ok &= expect(control_message_count(object_live_transport, 0x1d) == 1,
                     "expected arbitrary live-object publish to preannounce its track");
        ok &= expect(object_live_session.publish_stats().bytes_published == 2,
                     "expected arbitrary live-object bytes to be counted");
        ok &= expect(object_live_session.publish_stats().objects_published == 1,
                     "expected arbitrary live-object count to be updated");
        ok &= expect(!object_live_transport.writes.empty() &&
                         message_type(object_live_transport.writes.back().bytes) == 0x09,
                     "expected arbitrary live-object publish to finish with PUBLISH_NAMESPACE_DONE");
    }

    {
        // Default (preannounce off): no PUBLISH is emitted before a subscriber
        // exists. The same flow as above with the opt-in left at its default, so a
        // regression in the gate shows up as a count change rather than silently.
        MockTransport default_no_preannounce_transport;
        default_no_preannounce_transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft14,
            .max_request_id = 8,
        }));
        default_no_preannounce_transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft14, 0));
        default_no_preannounce_transport.reads[0].push_back({});

        std::vector<LiveObject> objects = {
            LiveObject{
                .track_name = "events",
                .group_id = 7,
                .subgroup_id = 0,
                .object_id = 3,
                .payload = {'O', 'K'},
            },
        };
        std::size_t object_index = 0;
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "events"}},
            .next_object = [&objects, &object_index]() -> std::optional<LiveObject> {
                if (object_index >= objects.size()) {
                    return std::nullopt;
                }
                return objects[object_index++];
            },
        };

        MoqtSession default_no_preannounce_session(default_no_preannounce_transport,
                                                   std::string(kTestTrackNamespace),
                                                   false,
                                                   false,
                                                   false,
                                                   std::chrono::seconds(1));
        status = default_no_preannounce_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected default live-object session connect to succeed");
        status = default_no_preannounce_session.publish_live_objects(source, DraftVersion::kDraft14);
        ok &= expect(control_message_count(default_no_preannounce_transport, 0x1d) == 0,
                     "expected no PUBLISH preannounce when preannounce_tracks is left at its default");
    }

    {
        // Regression: draft-18 assigns a track alias in PUBLISH, so an
        // auto-forward live-object publisher must establish every track on a
        // request stream before it emits subgroup objects using those aliases.
        MockTransport draft18_object_live_transport;
        draft18_object_live_transport.reads[3].push_back(encode_draft18_setup_response());
        draft18_object_live_transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        draft18_object_live_transport.reads[4].push_back(
            encode_publish_ok_message(DraftVersion::kDraft18, 2, 1));
        draft18_object_live_transport.reads[8].push_back(
            encode_publish_ok_message(DraftVersion::kDraft18, 4, 1));

        std::vector<LiveObject> objects = {
            LiveObject{
                .track_name = "catalog",
                .group_id = 0,
                .subgroup_id = 0,
                .object_id = 0,
                .payload = {'{', '}'},
            },
            LiveObject{
                .track_name = "video0_vide_1",
                .group_id = 1,
                .subgroup_id = 0,
                .object_id = 0,
                .payload = {'M'},
            },
        };
        std::size_t object_index = 0;
        LiveObjectSource source{
            .tracks = {
                LiveTrack{.track_name = "catalog"},
                LiveTrack{.track_name = "video0_vide_1"},
            },
            .next_object = [&objects, &object_index]() -> std::optional<LiveObject> {
                if (object_index >= objects.size()) {
                    return std::nullopt;
                }
                return objects[object_index++];
            },
            .catalog_mode = LiveCatalogMode::kSourceObject,
        };

        MoqtSession draft18_object_live_session(
            draft18_object_live_transport,
            std::string(kTestTrackNamespace),
            true,
            true,
            false,
            std::chrono::seconds(1));
        status = draft18_object_live_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected draft-18 auto-forward live-object session connect to succeed");
        status = draft18_object_live_session.publish_live_objects(source, DraftVersion::kDraft18);
        ok &= expect(status.ok, "expected draft-18 auto-forward live-object publish to succeed");
        ok &= expect(!draft18_object_live_transport.reads.contains(4) &&
                         !draft18_object_live_transport.reads.contains(8),
                     "expected draft-18 live-object publish to wait for both PUBLISH_OK responses");
        ok &= expect(draft18_object_live_session.publish_stats().objects_published == 2,
                     "expected draft-18 auto-forward to publish catalog and media objects");

        std::size_t catalog_publish_index = draft18_object_live_transport.writes.size();
        std::size_t media_publish_index = draft18_object_live_transport.writes.size();
        std::size_t first_object_index = draft18_object_live_transport.writes.size();
        std::size_t publish_done_count = 0;
        bool publish_done_with_fin = true;
        for (std::size_t index = 0; index < draft18_object_live_transport.writes.size(); ++index) {
            const auto& write = draft18_object_live_transport.writes[index];
            if (write.stream_id == 4 && message_type(write.bytes) == 0x1d) {
                catalog_publish_index = index;
            } else if (write.stream_id == 8 && message_type(write.bytes) == 0x1d) {
                media_publish_index = index;
            } else if (write.stream_id >= 6 && (write.stream_id & 0x3ULL) == 0x2ULL) {
                first_object_index = std::min(first_object_index, index);
            }
            if ((write.stream_id == 4 || write.stream_id == 8) && message_type(write.bytes) == 0x0b) {
                ++publish_done_count;
                publish_done_with_fin = publish_done_with_fin && write.fin;
            }
        }
        ok &= expect(first_object_index < draft18_object_live_transport.writes.size(),
                     "expected draft-18 auto-forward to emit an object stream");
        ok &= expect(catalog_publish_index < first_object_index,
                     "expected draft-18 catalog PUBLISH before the first live object");
        ok &= expect(media_publish_index < first_object_index,
                     "expected draft-18 media PUBLISH before the first live object");
        ok &= expect(publish_done_count == 2 && publish_done_with_fin,
                     "expected one final PUBLISH_DONE per draft-18 PUBLISH stream");
    }

    {
        // A successful PUBLISH with Forward=0 establishes the aliases but
        // does not authorize auto-forward object delivery.
        MockTransport draft18_no_forward_transport;
        draft18_no_forward_transport.reads[3].push_back(encode_draft18_setup_response());
        draft18_no_forward_transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        draft18_no_forward_transport.reads[4].push_back(
            encode_publish_ok_message(DraftVersion::kDraft18, 2, 0));
        draft18_no_forward_transport.reads[8].push_back(
            encode_publish_ok_message(DraftVersion::kDraft18, 4, 0));

        std::vector<LiveObject> objects = {
            LiveObject{
                .track_name = "catalog",
                .group_id = 0,
                .subgroup_id = 0,
                .object_id = 0,
                .payload = {'{', '}'},
            },
            LiveObject{
                .track_name = "video0_vide_1",
                .group_id = 1,
                .subgroup_id = 0,
                .object_id = 0,
                .payload = {'M'},
            },
        };
        std::size_t object_index = 0;
        LiveObjectSource source{
            .tracks = {
                LiveTrack{.track_name = "catalog"},
                LiveTrack{.track_name = "video0_vide_1"},
            },
            .next_object = [&objects, &object_index]() -> std::optional<LiveObject> {
                if (object_index >= objects.size()) {
                    return std::nullopt;
                }
                return objects[object_index++];
            },
            .catalog_mode = LiveCatalogMode::kSourceObject,
        };

        MoqtSession draft18_no_forward_session(
            draft18_no_forward_transport,
            std::string(kTestTrackNamespace),
            true,
            true,
            false,
            std::chrono::seconds(1));
        status = draft18_no_forward_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected draft-18 Forward=0 live-object session connect to succeed");
        status = draft18_no_forward_session.publish_live_objects(source, DraftVersion::kDraft18);
        ok &= expect(status.ok, "expected draft-18 Forward=0 live-object publish to succeed");

        const bool sent_object = std::any_of(
            draft18_no_forward_transport.writes.begin(),
            draft18_no_forward_transport.writes.end(),
            [](const MockTransport::WriteEvent& write) {
                return write.stream_id >= 6 && (write.stream_id & 0x3ULL) == 0x2ULL;
            });
        ok &= expect(!sent_object, "expected draft-18 Forward=0 to suppress auto-forward objects");
        ok &= expect(draft18_no_forward_session.publish_stats().objects_published == 0,
                     "expected draft-18 Forward=0 not to count suppressed objects");
        ok &= expect(object_index == 0,
                     "expected draft-18 Forward=0 to leave source objects queued for a later subscriber");
    }

    {
        MockTransport draft18_invalid_publish_ok_transport;
        draft18_invalid_publish_ok_transport.reads[3].push_back(encode_draft18_setup_response());
        draft18_invalid_publish_ok_transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        draft18_invalid_publish_ok_transport.reads[4].push_back(
            encode_publish_ok_message(DraftVersion::kDraft18, 2, 2));
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "events"}},
            .next_object = []() -> std::optional<LiveObject> { return std::nullopt; },
        };

        MoqtSession draft18_invalid_publish_ok_session(
            draft18_invalid_publish_ok_transport, std::string(kTestTrackNamespace), true);
        status = draft18_invalid_publish_ok_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected invalid draft-18 PUBLISH_OK session connect to succeed");
        status = draft18_invalid_publish_ok_session.publish_live_objects(source, DraftVersion::kDraft18);
        ok &= expect(!status.ok && status.message == "invalid draft-18 PUBLISH_OK",
                     "expected invalid draft-18 PUBLISH_OK to be rejected without generic fallback");
        ok &= expect(draft18_invalid_publish_ok_transport.last_close_code == 0x3,
                     "expected invalid draft-18 PUBLISH_OK to close with PROTOCOL_VIOLATION");
    }

    {
        MockTransport transport;
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        transport.reads[3].push_back(encode_request_update_message(
            DraftVersion::kDraft18, 91, 0, 0x10));
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "events"}},
            .next_object = []() -> std::optional<LiveObject> {
                return std::nullopt;
            },
        };

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            std::chrono::seconds(1));
        status = session.connect(endpoint, tls);
        ok &= expect(status.ok,
                     "expected misplaced live REQUEST_UPDATE session connect to succeed");
        status = session.publish_live_objects(source, DraftVersion::kDraft18);
        ok &= expect(!status.ok &&
                         status.message ==
                             "draft-18 request message received on control stream",
                     "expected live dispatcher to reject draft-18 REQUEST_UPDATE on the control stream");
        ok &= expect(transport.last_close_code == 0x3,
                     "expected misplaced live REQUEST_UPDATE to close with PROTOCOL_VIOLATION");
    }

    for (const DraftVersion draft :
         {DraftVersion::kDraft16, DraftVersion::kDraft18, DraftVersion::kDraft21, DraftVersion::kDraft22}) {
        MockTransport transport;
        const std::uint64_t response_stream_id =
            draft == DraftVersion::kDraft16 ? 0 : 1;
        if (draft == DraftVersion::kDraft16) {
            transport.keep_open_streams.insert(0);
            transport.reads[0].push_back(encode_server_setup_message({
                .draft = draft,
                .max_request_id = 16,
            }));
            transport.reads[0].push_back(
                encode_publish_namespace_ok_message(draft, 0));
            transport.reads[0].push_back(encode_subscribe_message(
                1, kTestTrackNamespace, "events", 0, draft,
                1000, 0, 100, 1));
            transport.reads[0].push_back(encode_request_update_message(
                draft, 3, 7, 0x20, 1));
            transport.reads[0].push_back(encode_request_update_message(
                draft, 5, 1, 0x10, 1));
        } else {
            transport.keep_open_streams.insert(1);
            transport.reads[3].push_back(encode_draft18_setup_response());
            transport.reads[0].push_back(
                encode_publish_namespace_ok_message(draft, 0));
            std::vector<std::uint8_t> coalesced =
                encode_subscribe_message(
                    91, kTestTrackNamespace, "events", 0, draft,
                    1000, 0, 100, 1);
            append_bytes(coalesced,
                         encode_request_update_message(
                             draft, 93, 7, 0x20));
            append_bytes(coalesced,
                         encode_request_update_message(
                             draft, 95, 1, 0x10));
            transport.reads[1].push_back(std::move(coalesced));
        }

        std::size_t object_index = 0;
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "events"}},
            .next_object = [&object_index]() -> std::optional<LiveObject> {
                if (object_index++ != 0) {
                    return std::nullopt;
                }
                return LiveObject{
                    .track_name = "events",
                    .group_id = 1,
                    .subgroup_id = 0,
                    .object_id = 0,
                    .payload = {'M'},
                };
            },
        };

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            std::chrono::seconds(1));
        status = session.connect(endpoint, tls);
        ok &= expect(status.ok,
                     "expected live subscriber-update session connect to succeed");
        status = session.publish_live_objects(source, draft);
        ok &= expect(status.ok && object_index == 2 &&
                         session.publish_stats().objects_published == 1,
                     "expected live subscriber Forward update to release exactly one queued object");
        ok &= expect(!transport.object_write_attempts.empty() &&
                         transport.object_write_attempts.front()
                                 .options.transport_priority ==
                             openmoq::publisher::transport::
                                 priority_scheduler_internal::
                                     object_transport_priority_for_testing(
                                         7, 128),
                     "expected live subscriber priority update to reach object admission");
        if (draft == DraftVersion::kDraft16) {
            const auto priority_ok =
                openmoq::publisher::transport::encode_request_ok_message(
                    draft, 3);
            const auto forward_ok =
                openmoq::publisher::transport::encode_request_ok_message(
                    draft, 5);
            ok &= expect(std::any_of(
                             transport.writes.begin(),
                             transport.writes.end(),
                             [&](const MockTransport::WriteEvent& write) {
                                 return write.stream_id == response_stream_id &&
                                        write.bytes == priority_ok;
                             }) &&
                             std::any_of(
                                 transport.writes.begin(),
                                 transport.writes.end(),
                                 [&](const MockTransport::WriteEvent& write) {
                                     return write.stream_id == response_stream_id &&
                                            write.bytes == forward_ok;
                                 }),
                         "expected draft-16 live REQUEST_UPDATE acknowledgements before publication to use each fresh request id and the short wire shape");
        } else {
            const auto request_ok =
                openmoq::publisher::transport::encode_request_ok_message(
                    draft, 93);
            ok &= expect(std::count_if(
                             transport.writes.begin(),
                             transport.writes.end(),
                             [&](const MockTransport::WriteEvent& write) {
                                 return write.stream_id == response_stream_id &&
                                        write.bytes == request_ok;
                             }) == 2,
                         "expected two short ID-less REQUEST_OK frames before publication on the retained draft-18 subscriber stream");
        }
    }

    {
        MockTransport transport;
        transport.keep_open_streams.insert(0);
        queue_draft16_scheduling_prefix(transport);
        std::vector<std::uint8_t> subscriptions = encode_subscribe_message(
            1, kTestTrackNamespace, "events", 1, DraftVersion::kDraft16,
            0, 0, 100, 1, 1, 0, 0x04, 1);
        append_bytes(subscriptions, encode_subscribe_message(
            3, kTestTrackNamespace, "events", 1, DraftVersion::kDraft16,
            0, 0, 100, 1, 2, 0, 0x04, 2));
        transport.reads[0].push_back(std::move(subscriptions));

        std::vector<LiveObject> objects{
            {.track_name = "events", .group_id = 1, .subgroup_id = 0,
             .object_id = 0, .payload = {'A'},
             .subgroup_contains_group_largest = true,
             .final_in_subgroup = true},
            {.track_name = "events", .group_id = 2, .subgroup_id = 0,
             .object_id = 0, .payload = {'B'},
             .subgroup_contains_group_largest = true,
             .final_in_subgroup = true},
            {.track_name = "events", .group_id = 3, .subgroup_id = 0,
             .object_id = 0, .payload = {'C'},
             .subgroup_contains_group_largest = true,
             .final_in_subgroup = true},
        };
        std::size_t object_index = 0;
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "events"}},
            .next_object = [&]() -> std::optional<LiveObject> {
                if (object_index >= objects.size()) {
                    return std::nullopt;
                }
                return objects[object_index++];
            },
        };

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected live filter-union session connect to succeed");
        status = session.publish_live_objects(source, DraftVersion::kDraft16);
        std::vector<std::uint8_t> admitted_markers;
        for (const auto& attempt : transport.object_write_attempts) {
            if (!attempt.bytes.empty()) {
                admitted_markers.push_back(attempt.bytes.back());
            }
        }
        ok &= expect(status.ok && admitted_markers ==
                         std::vector<std::uint8_t>{'A', 'B'},
                     "expected the union of active subscriber filters to admit groups 1 and 2 but reject group 3");
    }

    for (const DraftVersion draft :
         {DraftVersion::kDraft16, DraftVersion::kDraft18, DraftVersion::kDraft21, DraftVersion::kDraft22}) {
        MockTransport transport;
        const std::uint64_t response_stream_id =
            draft == DraftVersion::kDraft16 ? 0 : 1;
        if (draft == DraftVersion::kDraft16) {
            transport.keep_open_streams.insert(0);
            queue_draft16_scheduling_prefix(transport);
            transport.reads[0].push_back(encode_subscribe_message(
                1, kTestTrackNamespace, "events", 1, draft,
                0, 0, 100, 1, 0, 0, 0x04, 4));
        } else {
            transport.keep_open_streams.insert(1);
            transport.reads[3].push_back(encode_draft18_setup_response());
            transport.reads[0].push_back(
                encode_publish_namespace_ok_message(draft, 0));
            transport.reads[1].push_back(encode_subscribe_message(
                91, kTestTrackNamespace, "events", 1, draft,
                0, 0, 100, 1, 0, 0, 0x04, 4));
        }

        transport.on_try_write_object =
            [&](MockTransport& current,
                const MockTransport::ObjectWriteEvent&) {
                if (draft == DraftVersion::kDraft16) {
                    current.reads[0].push_back(
                        encode_request_update_message(
                            draft, 3, 7, 0x20, 1));
                } else {
                    current.reads[1].push_back(
                        encode_request_update_message(
                            draft, 93, 7, 0x20));
                }
                return ObjectWriteResult{
                    ObjectWriteDisposition::kAccepted, {}};
            };

        std::size_t object_index = 0;
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "events"}},
            .next_object = [&]() -> std::optional<LiveObject> {
                if (object_index++ != 0) {
                    return std::nullopt;
                }
                return LiveObject{
                    .track_name = "events",
                    .group_id = 3,
                    .subgroup_id = 0,
                    .object_id = 7,
                    .payload = {'X'},
                    .subgroup_contains_group_largest = true,
                    .final_in_subgroup = true,
                };
            },
        };

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected live post-publication priority-update session connect to succeed");
        status = session.publish_live_objects(source, draft);
        const std::uint64_t update_request_id =
            draft == DraftVersion::kDraft16 ? 3 : 93;
        const auto expected_ok =
            openmoq::publisher::transport::encode_request_ok_message(
                draft, update_request_id, 3, 7);
        ok &= expect(status.ok &&
                         session.publish_stats().objects_published == 1 &&
                         std::count_if(
                             transport.writes.begin(),
                             transport.writes.end(),
                             [&](const MockTransport::WriteEvent& write) {
                                 return write.stream_id == response_stream_id &&
                                        write.bytes == expected_ok;
                             }) == 1,
                     "expected a post-publication priority REQUEST_OK to carry the current largest known object in the draft-specific shape");
    }

    for (const std::uint8_t forward : {std::uint8_t{1}, std::uint8_t{0}}) {
        // Draft-21 §3.4.1: FILL_PARAMETERS on a REQUEST_UPDATE while Forward is 1
        // and Largest Object is known must open a fill fetch stream; with no
        // fetchable history the publisher signals failure by resetting it right
        // after the FETCH_HEADER. Forward=0 opens nothing.
        constexpr DraftVersion draft = DraftVersion::kDraft21;
        MockTransport transport;
        transport.keep_open_streams.insert(1);
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
        transport.reads[1].push_back(encode_subscribe_message(
            91, kTestTrackNamespace, "events", forward, draft,
            0, 0, 100, 1, 0, 0, 0x04, 4));
        transport.on_try_write_object =
            [&](MockTransport& current, const MockTransport::ObjectWriteEvent&) {
                current.reads[1].push_back(encode_request_update_message(draft, 93, 0, 0x23));
                return ObjectWriteResult{ObjectWriteDisposition::kAccepted, {}};
            };
        bool update_queued_without_writes = false;
        std::size_t object_index = 0;
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "events"}},
            .next_object = [&]() -> std::optional<LiveObject> {
                if (object_index++ != 0) {
                    if (forward == 0 && !update_queued_without_writes) {
                        transport.reads[1].push_back(encode_request_update_message(draft, 93, 0, 0x23));
                        update_queued_without_writes = true;
                    }
                    return std::nullopt;
                }
                return LiveObject{
                    .track_name = "events",
                    .group_id = 3,
                    .subgroup_id = 0,
                    .object_id = 7,
                    .payload = {'X'},
                    .subgroup_contains_group_largest = true,
                    .final_in_subgroup = true,
                };
            },
        };
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "expected draft-21 fill session connect to succeed");
        status = session.publish_live_objects(source, draft);
        const std::vector<std::uint8_t> fetch_header{0x05, 93};
        std::optional<std::uint64_t> fill_stream;
        for (const auto& write : transport.writes) {
            if (write.bytes == fetch_header) {
                fill_stream = write.stream_id;
            }
        }
        if (forward == 1) {
            ok &= expect(status.ok, "expected draft-21 fill publish to succeed: " + status.message);
            ok &= expect(fill_stream.has_value() &&
                             std::find(transport.reset_calls.begin(), transport.reset_calls.end(),
                                       std::pair<std::uint64_t, std::uint64_t>{*fill_stream, 0x00}) !=
                                 transport.reset_calls.end(),
                         "expected draft-21 FILL_PARAMETERS to open a fill fetch stream and reset it with INTERNAL_ERROR");
        } else {
            ok &= expect(!fill_stream.has_value(), "expected FILL_PARAMETERS with Forward=0 to open no fill fetch stream");
        }
    }

    for (const DraftVersion draft : {DraftVersion::kDraft21, DraftVersion::kDraft18}) {
        for (const bool live : {true, false}) {
            // Draft-21 SUBSCRIBE_OK reports the largest object already sent on
            // the track (§9.20.18); a later SUBSCRIBE with FILL_PARAMETERS then
            // gets a fill fetch stream that is opened and reset. Draft 18
            // rejects the second SUBSCRIBE to the track as a duplicate.
            const bool draft21 = openmoq::publisher::is_draft21_or_later(draft);
            MockTransport transport;
            transport.keep_open_streams.insert(1);
            transport.keep_open_streams.insert(5);
            transport.reads[3].push_back(encode_draft18_setup_response());
            transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
            transport.reads[1].push_back(encode_subscribe_message(
                91, kTestTrackNamespace, "events", 1, draft, 0, 0, 100, 1, 0, 0, 0x04, 4));
            bool second_queued = false;
            transport.on_try_write_object =
                [&](MockTransport& current, const MockTransport::ObjectWriteEvent&) {
                    if (!second_queued) {
                        current.reads[5].push_back(encode_subscribe_message(
                            95, kTestTrackNamespace, "events", 1, draft, 0, 0, 100, 1, 0, 0, 0x04, 4,
                            std::nullopt, draft21));
                        second_queued = true;
                    }
                    return ObjectWriteResult{ObjectWriteDisposition::kAccepted, {}};
                };
            MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, false,
                                std::chrono::seconds(1));
            ok &= expect(session.connect(endpoint, tls).ok, "expected SUBSCRIBE_OK largest session connect to succeed");
            if (live) {
                std::size_t object_index = 0;
                LiveObjectSource source{
                    .tracks = {LiveTrack{.track_name = "events"}},
                    .next_object = [&]() -> std::optional<LiveObject> {
                        const std::size_t index = object_index++;
                        if (index > 1) {
                            return std::nullopt;
                        }
                        return LiveObject{.track_name = "events", .group_id = 3, .subgroup_id = 0,
                                          .object_id = 7 + index, .payload = {static_cast<std::uint8_t>('X' + index)},
                                          .subgroup_contains_group_largest = index == 1,
                                          .final_in_subgroup = index == 1};
                    },
                };
                status = session.publish_live_objects(source, draft);
            } else {
                PublishPlan plan = make_scheduling_plan({
                    {.track_name = "events", .group_id = 3, .subgroup_id = 0, .object_id = 7, .marker = 'X'},
                    {.track_name = "events", .group_id = 3, .subgroup_id = 0, .object_id = 8, .marker = 'Y'},
                });
                plan.draft = openmoq::publisher::draft_profile(draft);
                status = session.publish(plan);
            }
            const std::string label = openmoq::publisher::to_string(draft) + (live ? " live" : " VOD");
            ok &= expect(status.ok, "expected " + label + " SUBSCRIBE_OK largest publish to succeed: " + status.message);
            std::optional<std::vector<std::uint8_t>> first_ok;
            std::optional<std::vector<std::uint8_t>> second_ok;
            for (const auto& write : transport.writes) {
                if (message_type(write.bytes) == 0x04) {
                    (write.stream_id == 1 ? first_ok : second_ok) = write.bytes;
                }
            }
            bool first_without_largest = false;
            bool second_matches = false;
            std::optional<std::uint64_t> second_request_error;
            for (std::uint64_t alias = 0; alias < 8; ++alias) {
                using openmoq::publisher::transport::encode_subscribe_ok_message;
                first_without_largest = first_without_largest ||
                    first_ok == encode_subscribe_ok_message(draft, 91, alias, 0, 0, false);
                second_matches = second_matches ||
                    second_ok == encode_subscribe_ok_message(draft, 95, alias, 3, 7, draft21);
            }
            for (const auto& write : transport.writes) {
                if (write.stream_id == 5 && message_type(write.bytes) == 0x05) {
                    openmoq::publisher::transport::RequestError error;
                    if (openmoq::publisher::transport::decode_request_error(write.bytes, draft, error)) {
                        second_request_error = error.error_code;
                    }
                }
            }
            ok &= expect(first_without_largest, "expected " + label + " SUBSCRIBE_OK before any object to omit LARGEST_OBJECT");
            ok &= expect(second_queued &&
                             (draft21 ? second_matches : second_request_error == 0x19),
                         "expected " + label + " second SUBSCRIBE to " +
                             (draft21 ? "report LARGEST_OBJECT {3,7}" : "be rejected as a duplicate"));
            std::optional<std::uint64_t> fill_stream;
            for (const auto& write : transport.writes) {
                if (write.bytes == std::vector<std::uint8_t>{0x05, 95}) {
                    fill_stream = write.stream_id;
                }
            }
            if (draft21) {
                ok &= expect(fill_stream.has_value() &&
                                 std::find(transport.reset_calls.begin(), transport.reset_calls.end(),
                                           std::pair<std::uint64_t, std::uint64_t>{*fill_stream, 0x00}) !=
                                     transport.reset_calls.end(),
                             "expected " + label + " SUBSCRIBE with FILL_PARAMETERS to open and reset a fill fetch stream");
            }
        }
    }

    {
        // Draft 21 section 9.20.18: once the catalog was sent, a later catalog
        // SUBSCRIBE_OK reports its LARGEST_OBJECT {0, 0}. The new subscriber
        // gets the catalog in a new Group, which its filter includes.
        constexpr DraftVersion draft = DraftVersion::kDraft21;
        MockTransport transport;
        transport.keep_open_streams.insert(1);
        transport.keep_open_streams.insert(5);
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
        transport.reads[1].push_back(encode_subscribe_message(91, kTestTrackNamespace, "catalog", 1, draft));
        bool second_queued = false;
        transport.on_try_write_object =
            [&](MockTransport& current, const MockTransport::ObjectWriteEvent&) {
                if (!second_queued) {
                    current.reads[5].push_back(encode_subscribe_message(95, kTestTrackNamespace, "catalog", 1, draft));
                    second_queued = true;
                }
                return ObjectWriteResult{ObjectWriteDisposition::kAccepted, {}};
            };
        std::vector<LiveObject> objects = {
            LiveObject{.track_name = "catalog", .group_id = 0, .subgroup_id = 0, .object_id = 0, .payload = {'{', '}'}},
            LiveObject{.track_name = "video0_vide_1", .group_id = 1, .subgroup_id = 0, .object_id = 0, .payload = {'M'}},
        };
        std::size_t object_index = 0;
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "catalog"}, LiveTrack{.track_name = "video0_vide_1"}},
            .next_object = [&]() -> std::optional<LiveObject> {
                if (object_index >= objects.size()) {
                    return std::nullopt;
                }
                return objects[object_index++];
            },
            .catalog_mode = LiveCatalogMode::kSourceObject,
        };
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, true, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "expected draft-21 catalog SUBSCRIBE_OK connect to succeed");
        status = session.publish_live_objects(source, draft);
        std::optional<std::vector<std::uint8_t>> second_ok;
        for (const auto& write : transport.writes) {
            if (write.stream_id == 5 && message_type(write.bytes) == 0x04) {
                second_ok = write.bytes;
            }
        }
        ok &= expect(second_queued &&
                         second_ok == openmoq::publisher::transport::encode_subscribe_ok_message(draft, 95, 0, 0, 0, true),
                     "expected a draft-21 catalog SUBSCRIBE_OK to report LARGEST_OBJECT {0,0} after the catalog was sent");
        const auto groups = data_stream_groups(transport, draft);
        ok &= expect(groups.contains(0) && groups.at(0) == std::vector<std::uint64_t>{0, 1},
                     "expected the later draft-21 catalog subscriber to get the catalog in Group 1");
    }

    {
        // A draft-22 catalog SUBSCRIBE carrying the MSF current-group join as
        // moq-dev/moq and Shaka Player encode it: FORWARD=1, NextObject, and
        // FILL_PARAMETERS {count 1, LOCATION_FILTER Relative Start, StartGroup 1}.
        // It must be answered, not treated as a protocol violation.
        constexpr DraftVersion draft = DraftVersion::kDraft22;
        const std::vector<std::uint8_t> payload{
            95, 0x01, 0x07, 'i', 'n', 't', 'e', 'r', 'o', 'p', 0x07, 'c', 'a', 't', 'a', 'l', 'o', 'g',
            0x03, 0x10, 0x01, 0x11, 0x05, 0x02, 0x04, 0x01, 0x21, 0x01, 0x01};
        std::vector<std::uint8_t> fill_subscribe{0x03};
        append_be16(fill_subscribe, static_cast<std::uint16_t>(payload.size()));
        append_bytes(fill_subscribe, payload);
        MockTransport transport;
        transport.keep_open_streams.insert(1);
        transport.keep_open_streams.insert(5);
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
        transport.reads[1].push_back(encode_subscribe_message(91, kTestTrackNamespace, "catalog", 1, draft));
        bool second_queued = false;
        transport.on_try_write_object =
            [&](MockTransport& current, const MockTransport::ObjectWriteEvent&) {
                if (!second_queued) {
                    current.reads[5].push_back(fill_subscribe);
                    second_queued = true;
                }
                return ObjectWriteResult{ObjectWriteDisposition::kAccepted, {}};
            };
        std::vector<LiveObject> objects = {
            LiveObject{.track_name = "catalog", .group_id = 0, .subgroup_id = 0, .object_id = 0, .payload = {'{', '}'}},
            LiveObject{.track_name = "video0_vide_1", .group_id = 1, .subgroup_id = 0, .object_id = 0, .payload = {'M'}},
        };
        std::size_t object_index = 0;
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "catalog"}, LiveTrack{.track_name = "video0_vide_1"}},
            .next_object = [&]() -> std::optional<LiveObject> {
                if (object_index >= objects.size()) {
                    return std::nullopt;
                }
                return objects[object_index++];
            },
            .catalog_mode = LiveCatalogMode::kSourceObject,
        };
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, true, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "expected draft-22 catalog fill SUBSCRIBE connect to succeed");
        status = session.publish_live_objects(source, draft);
        ok &= expect(status.ok && transport.last_close_code != 3,
                     "expected a draft-22 catalog SUBSCRIBE with a counted FILL_PARAMETERS not to end the session: " +
                         status.message);
        bool second_ok = false;
        for (const auto& write : transport.writes) {
            second_ok = second_ok || (write.stream_id == 5 && message_type(write.bytes) == 0x04);
        }
        ok &= expect(second_queued && second_ok,
                     "expected the draft-22 catalog SUBSCRIBE with FILL_PARAMETERS to receive SUBSCRIBE_OK");
    }

    {
        // MSF 11.3: a source's closing catalog (ends_broadcast) goes out only
        // after every media track's PUBLISH_DONE, and the catalog track's own
        // PUBLISH_DONE follows it.
        constexpr DraftVersion draft = DraftVersion::kDraft22;
        MockTransport transport;
        transport.keep_open_streams.insert(1);
        transport.keep_open_streams.insert(5);
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
        transport.reads[1].push_back(encode_subscribe_message(91, kTestTrackNamespace, "catalog", 1, draft));
        transport.reads[5].push_back(encode_subscribe_message(95, kTestTrackNamespace, "video", 1, draft));
        const std::vector<std::uint8_t> closing_payload = {'E', 'N', 'D', 'C', 'A', 'T'};
        std::vector<LiveObject> objects = {
            LiveObject{.track_name = "catalog", .group_id = 0, .payload = {'C', 'A', 'T'}},
            LiveObject{.track_name = "video", .group_id = 1, .payload = {'V', '1'}},
            LiveObject{.track_name = "video", .group_id = 2, .payload = {'V', '2'}},
            LiveObject{.track_name = "catalog", .group_id = 1, .payload = closing_payload, .ends_broadcast = true},
        };
        std::size_t object_index = 0;
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "catalog"}, LiveTrack{.track_name = "video"}},
            .next_object = [&]() -> std::optional<LiveObject> {
                if (object_index >= objects.size()) {
                    return std::nullopt;
                }
                return objects[object_index++];
            },
            .catalog_mode = LiveCatalogMode::kSourceObject,
        };
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "expected draft-22 closing-catalog connect to succeed");
        status = session.publish_live_objects(source, draft);
        ok &= expect(status.ok, "expected draft-22 closing-catalog publish to succeed: " + status.message);

        const auto [media_done, catalog_done, closing_write, closing_fin] =
            find_broadcast_end_writes(transport,
                                      5,
                                      openmoq::publisher::transport::encode_publish_done_message(draft, 95, 2),
                                      1,
                                      openmoq::publisher::transport::encode_publish_done_message(draft, 91, 2),
                                      closing_payload);
        ok &= expect(media_done && closing_write && catalog_done &&
                         *media_done < *closing_write && *closing_write < *catalog_done,
                     "expected media PUBLISH_DONE, then the closing catalog, then the catalog PUBLISH_DONE");
        ok &= expect(closing_fin && catalog_done && *closing_fin < *catalog_done,
                     "expected the closing catalog stream to end before the catalog PUBLISH_DONE");
        ok &= expect(session.publish_stats().objects_published == 4,
                     "expected both catalogs and both media objects to publish");
    }

    {
        // MSF 11.3 on draft 16, where every SUBSCRIBE and its PUBLISH_DONE share
        // the control stream: the closing catalog must still reach a catalog
        // subscriber that was already served, between the media and catalog
        // PUBLISH_DONE messages.
        constexpr DraftVersion draft = DraftVersion::kDraft16;
        MockTransport transport;
        transport.keep_open_streams.insert(0);
        queue_draft16_scheduling_prefix(transport);
        std::vector<std::uint8_t> subscriptions =
            encode_subscribe_message(1, kTestTrackNamespace, "catalog", 1, draft);
        append_bytes(subscriptions, encode_subscribe_message(3, kTestTrackNamespace, "video", 1, draft));
        transport.reads[0].push_back(std::move(subscriptions));
        const std::vector<std::uint8_t> closing_payload = {'E', 'N', 'D', 'C', 'A', 'T'};
        std::vector<LiveObject> objects = {
            LiveObject{.track_name = "catalog", .group_id = 0, .payload = {'C', 'A', 'T'}},
            LiveObject{.track_name = "video", .group_id = 1, .payload = {'V', '1'}},
            LiveObject{.track_name = "video", .group_id = 2, .payload = {'V', '2'}},
            LiveObject{.track_name = "catalog", .group_id = 1, .payload = closing_payload, .ends_broadcast = true},
        };
        std::size_t object_index = 0;
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "catalog"}, LiveTrack{.track_name = "video"}},
            .next_object = [&]() -> std::optional<LiveObject> {
                if (object_index >= objects.size()) {
                    return std::nullopt;
                }
                return objects[object_index++];
            },
            .catalog_mode = LiveCatalogMode::kSourceObject,
        };
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "expected draft-16 closing-catalog connect to succeed");
        status = session.publish_live_objects(source, draft);
        ok &= expect(status.ok, "expected draft-16 closing-catalog publish to succeed: " + status.message);

        const auto [media_done, catalog_done, closing_write, closing_fin] =
            find_broadcast_end_writes(transport,
                                      0,
                                      openmoq::publisher::transport::encode_publish_done_message(draft, 3, 2),
                                      0,
                                      openmoq::publisher::transport::encode_publish_done_message(draft, 1, 2),
                                      closing_payload);
        ok &= expect(media_done && closing_write && catalog_done &&
                         *media_done < *closing_write && *closing_write < *catalog_done,
                     "expected draft-16 media PUBLISH_DONE, then the closing catalog, then the catalog PUBLISH_DONE");
        ok &= expect(session.publish_stats().objects_published == 4,
                     "expected draft-16 to publish both catalogs and both media objects");
    }

    {
        // A source ends a track and adds another while the session continues
        // (draft 22: one request stream per subscription).
        constexpr DraftVersion draft = DraftVersion::kDraft22;
        MockTransport transport;
        transport.keep_open_streams.insert(1);
        transport.keep_open_streams.insert(5);
        transport.keep_open_streams.insert(9);
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
        transport.reads[1].push_back(encode_subscribe_message(91, kTestTrackNamespace, "catalog", 1, draft));
        transport.reads[5].push_back(encode_subscribe_message(95, kTestTrackNamespace, "video", 1, draft));
        std::vector<LiveObject> objects = {
            LiveObject{.track_name = "catalog", .group_id = 0, .payload = {'C', '0'}},
            LiveObject{.track_name = "video", .group_id = 1, .payload = {'V', '1'}},
            LiveObject{.track_name = "video", .group_id = 2, .payload = {'V', '2'}},
            LiveObject{.track_name = "audio", .adds_track = LiveTrack{.track_name = "audio"}},
            LiveObject{.track_name = "catalog", .group_id = 1, .payload = {'C', '1'}},
            LiveObject{.track_name = "video", .ends_track = true},
            LiveObject{.track_name = "audio", .group_id = 1, .payload = {'A', '1'}},
        };
        std::size_t object_index = 0;
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "catalog"}, LiveTrack{.track_name = "video"}},
            .next_object = [&]() -> std::optional<LiveObject> {
                if (object_index >= objects.size()) {
                    return std::nullopt;
                }
                if (objects[object_index].adds_track.has_value()) {
                    // A subscriber that read the catalog update asks for the new track.
                    transport.reads[9].push_back(encode_subscribe_message(99, kTestTrackNamespace, "audio", 1, draft));
                }
                return objects[object_index++];
            },
            .catalog_mode = LiveCatalogMode::kSourceObject,
        };
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "expected track change connect to succeed");
        status = session.publish_live_objects(source, draft);
        ok &= expect(status.ok, "expected a publish with track changes to succeed: " + status.message);

        bool audio_accepted = false;
        std::size_t video_done = 0;
        const auto expected_video_done =
            openmoq::publisher::transport::encode_publish_done_message(draft, 95, 2);
        for (const auto& write : transport.writes) {
            audio_accepted = audio_accepted || (write.stream_id == 9 && message_type(write.bytes) == 0x04);
            video_done += (write.stream_id == 5 && write.bytes == expected_video_done) ? 1 : 0;
        }
        ok &= expect(audio_accepted, "expected the SUBSCRIBE for the added track to succeed");
        ok &= expect(video_done == 1, "expected the ended track to receive exactly one PUBLISH_DONE");
        ok &= expect(session.publish_stats().objects_published == 5,
                     "expected both catalogs and the media of both tracks to publish, got " +
                         std::to_string(session.publish_stats().objects_published));
    }

    {
        // Track changes the publisher refuses.
        constexpr DraftVersion draft = DraftVersion::kDraft16;
        struct Case {
            const char* name;
            std::vector<LiveObject> changes;
            LiveCatalogMode mode;
            const char* fragment;
        };
        const std::vector<Case> cases = {
            {"duplicate add",
             {LiveObject{.track_name = "video", .adds_track = LiveTrack{.track_name = "video"}}},
             LiveCatalogMode::kSourceObject, "already used"},
            {"mismatched name",
             {LiveObject{.track_name = "audio", .adds_track = LiveTrack{.track_name = "other"}}},
             LiveCatalogMode::kSourceObject, "does not match"},
            {"add and end together",
             {LiveObject{.track_name = "audio", .adds_track = LiveTrack{.track_name = "audio"}, .ends_track = true}},
             LiveCatalogMode::kSourceObject, "cannot add and end"},
            {"end of an unknown track",
             {LiveObject{.track_name = "audio", .ends_track = true}},
             LiveCatalogMode::kSourceObject, "ends unknown track"},
            {"end of the catalog",
             {LiveObject{.track_name = "catalog", .ends_track = true}},
             LiveCatalogMode::kSourceObject, "catalog track cannot"},
            {"object after the end",
             {LiveObject{.track_name = "video", .ends_track = true},
              LiveObject{.track_name = "video", .group_id = 3, .payload = {'V'}}},
             LiveCatalogMode::kSourceObject, "ended track"},
            {"second end",
             {LiveObject{.track_name = "video", .ends_track = true},
              LiveObject{.track_name = "video", .ends_track = true}},
             LiveCatalogMode::kSourceObject, "already ended"},
            {"re-add of an ended name",
             {LiveObject{.track_name = "video", .ends_track = true},
              LiveObject{.track_name = "video", .adds_track = LiveTrack{.track_name = "video"}}},
             LiveCatalogMode::kSourceObject, "already used"},
            {"generated catalog",
             {LiveObject{.track_name = "audio", .adds_track = LiveTrack{.track_name = "audio"}}},
             LiveCatalogMode::kGenerated, "source-owned catalog"},
        };
        for (const auto& test_case : cases) {
            MockTransport transport;
            transport.keep_open_streams.insert(0);
            queue_draft16_scheduling_prefix(transport);
            std::vector<std::uint8_t> subscriptions =
                encode_subscribe_message(1, kTestTrackNamespace, "catalog", 1, draft);
            append_bytes(subscriptions, encode_subscribe_message(3, kTestTrackNamespace, "video", 1, draft));
            transport.reads[0].push_back(std::move(subscriptions));
            std::vector<LiveObject> objects = {
                LiveObject{.track_name = "catalog", .group_id = 0, .payload = {'C'}},
                LiveObject{.track_name = "video", .group_id = 1, .payload = {'V'}},
            };
            objects.insert(objects.end(), test_case.changes.begin(), test_case.changes.end());
            std::size_t object_index = 0;
            LiveObjectSource source{
                .tracks = {LiveTrack{.track_name = "catalog"}, LiveTrack{.track_name = "video"}},
                .next_object = [&]() -> std::optional<LiveObject> {
                    if (object_index >= objects.size()) {
                        return std::nullopt;
                    }
                    return objects[object_index++];
                },
                .catalog_mode = test_case.mode,
            };
            MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false,
                                std::chrono::seconds(1));
            ok &= expect(session.connect(endpoint, tls).ok, "expected track change refusal connect to succeed");
            status = session.publish_live_objects(source, draft);
            ok &= expect(!status.ok && status.message.find(test_case.fragment) != std::string::npos,
                         std::string("expected the publish to refuse: ") + test_case.name + " (got: " +
                             status.message + ")");
        }
    }

    {
        // ends_broadcast is only meaningful on the catalog track.
        constexpr DraftVersion draft = DraftVersion::kDraft22;
        MockTransport transport;
        transport.keep_open_streams.insert(1);
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
        transport.reads[1].push_back(encode_subscribe_message(91, kTestTrackNamespace, "video", 1, draft));
        bool emitted = false;
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "video"}},
            .next_object = [&]() -> std::optional<LiveObject> {
                if (emitted) {
                    return std::nullopt;
                }
                emitted = true;
                return LiveObject{.track_name = "video", .payload = {'V'}, .ends_broadcast = true};
            },
        };
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "expected non-catalog ends_broadcast connect to succeed");
        status = session.publish_live_objects(source, draft);
        ok &= expect(!status.ok && status.message.find("ends_broadcast") != std::string::npos,
                     "expected ends_broadcast on a non-catalog track to fail: " + status.message);
    }

    {
        // MSF 11.3 on the PUBLISH path: with auto-forward on draft 18, the
        // tracks end through publisher-initiated PUBLISH requests. The media
        // PUBLISH_DONE precedes the closing catalog, and the catalog
        // PUBLISH_DONE follows it.
        constexpr DraftVersion draft = DraftVersion::kDraft18;
        MockTransport transport;
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
        transport.reads[4].push_back(encode_publish_ok_message(draft, 2, 1));
        transport.reads[8].push_back(encode_publish_ok_message(draft, 4, 1));
        const std::vector<std::uint8_t> closing_payload = {'E', 'N', 'D', 'C', 'A', 'T'};
        std::vector<LiveObject> objects = {
            LiveObject{.track_name = "catalog", .group_id = 0, .payload = {'C', 'A', 'T'}},
            LiveObject{.track_name = "video", .group_id = 1, .payload = {'V', '1'}},
            LiveObject{.track_name = "video", .group_id = 2, .payload = {'V', '2'}},
            LiveObject{.track_name = "catalog", .group_id = 1, .payload = closing_payload, .ends_broadcast = true},
        };
        std::size_t object_index = 0;
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "catalog"}, LiveTrack{.track_name = "video"}},
            .next_object = [&]() -> std::optional<LiveObject> {
                if (object_index >= objects.size()) {
                    return std::nullopt;
                }
                return objects[object_index++];
            },
            .catalog_mode = LiveCatalogMode::kSourceObject,
        };
        MoqtSession session(transport, std::string(kTestTrackNamespace), true, true, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "expected draft-18 PUBLISH closing-catalog connect to succeed");
        status = session.publish_live_objects(source, draft);
        ok &= expect(status.ok, "expected draft-18 PUBLISH closing-catalog publish to succeed: " + status.message);

        const auto [media_done, catalog_done, closing_write, closing_fin] =
            find_broadcast_end_writes(transport,
                                      8,
                                      openmoq::publisher::transport::encode_publish_done_message(draft, 4, 2),
                                      4,
                                      openmoq::publisher::transport::encode_publish_done_message(draft, 2, 2),
                                      closing_payload);
        ok &= expect(media_done && closing_write && catalog_done &&
                         *media_done < *closing_write && *closing_write < *catalog_done,
                     "expected draft-18 media PUBLISH_DONE, then the closing catalog, then the catalog PUBLISH_DONE");
        ok &= expect(session.publish_stats().objects_published == 4,
                     "expected draft-18 PUBLISH to publish both catalogs and both media objects");
    }

    {
        // Without a closing catalog, the catalog PUBLISH_DONE still follows
        // the media ones, even when the catalog subscription came first.
        constexpr DraftVersion draft = DraftVersion::kDraft22;
        MockTransport transport;
        transport.keep_open_streams.insert(1);
        transport.keep_open_streams.insert(5);
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
        transport.reads[1].push_back(encode_subscribe_message(91, kTestTrackNamespace, "catalog", 1, draft));
        transport.reads[5].push_back(encode_subscribe_message(95, kTestTrackNamespace, "video", 1, draft));
        std::vector<LiveObject> objects = {
            LiveObject{.track_name = "catalog", .group_id = 0, .payload = {'C', 'A', 'T'}},
            LiveObject{.track_name = "video", .group_id = 1, .payload = {'V', '1'}},
        };
        std::size_t object_index = 0;
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "catalog"}, LiveTrack{.track_name = "video"}},
            .next_object = [&]() -> std::optional<LiveObject> {
                if (object_index >= objects.size()) {
                    return std::nullopt;
                }
                return objects[object_index++];
            },
            .catalog_mode = LiveCatalogMode::kSourceObject,
        };
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "expected draft-22 catalog-last connect to succeed");
        status = session.publish_live_objects(source, draft);
        ok &= expect(status.ok, "expected draft-22 catalog-last publish to succeed: " + status.message);

        const auto [media_done, catalog_done, closing_write, closing_fin] =
            find_broadcast_end_writes(transport,
                                      5,
                                      openmoq::publisher::transport::encode_publish_done_message(draft, 95, 1),
                                      1,
                                      openmoq::publisher::transport::encode_publish_done_message(draft, 91, 1),
                                      {});
        ok &= expect(media_done && catalog_done && *media_done < *catalog_done,
                     "expected the catalog PUBLISH_DONE after the media PUBLISH_DONE without a closing catalog");
    }

    {
        // Before draft 22 an ordinary catalog update does not re-send to a
        // subscriber already served, but the closing catalog must: draft 21
        // still sends media PUBLISH_DONE, closing catalog, catalog PUBLISH_DONE.
        constexpr DraftVersion draft = DraftVersion::kDraft21;
        MockTransport transport;
        transport.keep_open_streams.insert(1);
        transport.keep_open_streams.insert(5);
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
        transport.reads[1].push_back(encode_subscribe_message(91, kTestTrackNamespace, "catalog", 1, draft));
        transport.reads[5].push_back(encode_subscribe_message(95, kTestTrackNamespace, "video", 1, draft));
        const std::vector<std::uint8_t> closing_payload = {'E', 'N', 'D', 'C', 'A', 'T'};
        std::vector<LiveObject> objects = {
            LiveObject{.track_name = "catalog", .group_id = 0, .payload = {'C', 'A', 'T'}},
            LiveObject{.track_name = "video", .group_id = 1, .payload = {'V', '1'}},
            LiveObject{.track_name = "catalog", .group_id = 1, .payload = closing_payload, .ends_broadcast = true},
        };
        std::size_t object_index = 0;
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "catalog"}, LiveTrack{.track_name = "video"}},
            .next_object = [&]() -> std::optional<LiveObject> {
                if (object_index >= objects.size()) {
                    return std::nullopt;
                }
                return objects[object_index++];
            },
            .catalog_mode = LiveCatalogMode::kSourceObject,
        };
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "expected draft-21 closing-catalog connect to succeed");
        status = session.publish_live_objects(source, draft);
        ok &= expect(status.ok, "expected draft-21 closing-catalog publish to succeed: " + status.message);

        const auto [media_done, catalog_done, closing_write, closing_fin] =
            find_broadcast_end_writes(transport,
                                      5,
                                      openmoq::publisher::transport::encode_publish_done_message(draft, 95, 1),
                                      1,
                                      openmoq::publisher::transport::encode_publish_done_message(draft, 91, 2),
                                      closing_payload);
        ok &= expect(media_done && closing_write && catalog_done &&
                         *media_done < *closing_write && *closing_write < *catalog_done,
                     "expected draft-21 media PUBLISH_DONE, then the closing catalog to the served subscriber, "
                     "then the catalog PUBLISH_DONE");
        ok &= expect(closing_fin && catalog_done && *closing_fin < *catalog_done,
                     "expected the draft-21 closing catalog stream to end before the catalog PUBLISH_DONE");
    }

    {
        // Without a catalog subscriber, the closing catalog has no recipient:
        // nothing carries its payload, and the media PUBLISH_DONE still goes out.
        constexpr DraftVersion draft = DraftVersion::kDraft22;
        MockTransport transport;
        transport.keep_open_streams.insert(5);
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
        transport.reads[5].push_back(encode_subscribe_message(95, kTestTrackNamespace, "video", 1, draft));
        const std::vector<std::uint8_t> closing_payload = {'E', 'N', 'D', 'C', 'A', 'T'};
        std::vector<LiveObject> objects = {
            LiveObject{.track_name = "catalog", .group_id = 0, .payload = {'C', 'A', 'T'}},
            LiveObject{.track_name = "video", .group_id = 1, .payload = {'V', '1'}},
            LiveObject{.track_name = "catalog", .group_id = 1, .payload = closing_payload, .ends_broadcast = true},
        };
        std::size_t object_index = 0;
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "catalog"}, LiveTrack{.track_name = "video"}},
            .next_object = [&]() -> std::optional<LiveObject> {
                if (object_index >= objects.size()) {
                    return std::nullopt;
                }
                return objects[object_index++];
            },
            .catalog_mode = LiveCatalogMode::kSourceObject,
        };
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "expected subscriber-less closing-catalog connect to succeed");
        status = session.publish_live_objects(source, draft);
        ok &= expect(status.ok, "expected subscriber-less closing-catalog publish to succeed: " + status.message);

        const auto publish_done_type =
            message_type(openmoq::publisher::transport::encode_publish_done_message(draft, 0, 0));
        const auto publish_done_count =
            std::count_if(transport.writes.begin(), transport.writes.end(), [&](const auto& write) {
                return message_type(write.bytes) == publish_done_type;
            });
        const auto [media_done, catalog_done, closing_write, closing_fin] =
            find_broadcast_end_writes(transport,
                                      5,
                                      openmoq::publisher::transport::encode_publish_done_message(draft, 95, 1),
                                      1,
                                      {},
                                      closing_payload);
        ok &= expect(!closing_write, "expected no closing catalog write without a catalog subscriber");
        ok &= expect(media_done && publish_done_count == 1,
                     "expected only the media PUBLISH_DONE without a catalog subscriber");
    }

    {
        // ends_broadcast must be the source's last object: a source that
        // returns another object after it makes the publish fail.
        constexpr DraftVersion draft = DraftVersion::kDraft22;
        MockTransport transport;
        transport.keep_open_streams.insert(1);
        transport.keep_open_streams.insert(5);
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
        transport.reads[1].push_back(encode_subscribe_message(91, kTestTrackNamespace, "catalog", 1, draft));
        transport.reads[5].push_back(encode_subscribe_message(95, kTestTrackNamespace, "video", 1, draft));
        std::vector<LiveObject> objects = {
            LiveObject{.track_name = "catalog", .group_id = 0, .payload = {'C', 'A', 'T'}},
            LiveObject{.track_name = "video", .group_id = 1, .payload = {'V', '1'}},
            LiveObject{.track_name = "catalog", .group_id = 1, .payload = {'E', 'N', 'D'}, .ends_broadcast = true},
            LiveObject{.track_name = "video", .group_id = 2, .payload = {'V', '2'}},
        };
        std::size_t object_index = 0;
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "catalog"}, LiveTrack{.track_name = "video"}},
            .next_object = [&]() -> std::optional<LiveObject> {
                if (object_index >= objects.size()) {
                    return std::nullopt;
                }
                return objects[object_index++];
            },
            .catalog_mode = LiveCatalogMode::kSourceObject,
        };
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "expected object-after-ends_broadcast connect to succeed");
        status = session.publish_live_objects(source, draft);
        ok &= expect(!status.ok && status.message.find("ends_broadcast") != std::string::npos,
                     "expected an object after ends_broadcast to fail the publish: " + status.message);
    }

    {
        // §3.4.1: fill failure never affects the subscription, so a fill stream
        // that cannot even be opened must not end the session.
        constexpr DraftVersion draft = DraftVersion::kDraft21;
        MockTransport transport;
        transport.keep_open_streams.insert(1);
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
        transport.reads[1].push_back(encode_subscribe_message(
            91, kTestTrackNamespace, "events", 1, draft, 0, 0, 100, 1, 0, 0, 0x04, 4));
        transport.on_try_write_object =
            [&](MockTransport& current, const MockTransport::ObjectWriteEvent&) {
                current.reads[1].push_back(encode_request_update_message(draft, 93, 0, 0x23));
                current.fail_next_uni_open = true;
                return ObjectWriteResult{ObjectWriteDisposition::kAccepted, {}};
            };
        std::size_t object_index = 0;
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "events"}},
            .next_object = [&]() -> std::optional<LiveObject> {
                if (object_index++ != 0) {
                    return std::nullopt;
                }
                return LiveObject{.track_name = "events", .group_id = 3, .subgroup_id = 0, .object_id = 7,
                                  .payload = {'X'}, .subgroup_contains_group_largest = true,
                                  .final_in_subgroup = true};
            },
        };
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "expected draft-21 failed-fill connect to succeed");
        status = session.publish_live_objects(source, draft);
        ok &= expect(status.ok, "expected a fill stream that cannot open to leave the session running: " + status.message);
    }

    for (const bool coalesced : {false, true}) {
        MockTransport transport;
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        std::vector<std::uint8_t> subscribe = encode_subscribe_message(
            91, kTestTrackNamespace, "events", 1, DraftVersion::kDraft18,
            0, 0, 100, 1);
        std::vector<std::uint8_t> update = encode_request_update_message(
            DraftVersion::kDraft18, 93, 7, 0x20);
        if (coalesced) {
            append_bytes(subscribe, std::move(update));
            transport.reads[1].push_back(std::move(subscribe));
        } else {
            transport.reads[1].push_back(std::move(subscribe));
            transport.reads[1].push_back(std::move(update));
        }
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "events"}},
            .next_object = []() -> std::optional<LiveObject> {
                return std::nullopt;
            },
        };

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            false,
                            false,
                            false,
                            std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected EOF retained-update session connect to succeed");
        status = session.publish_live_objects(source, DraftVersion::kDraft18);
        const auto expected_ok =
            openmoq::publisher::transport::encode_request_ok_message(
                DraftVersion::kDraft18, 93);
        ok &= expect(status.ok && std::count_if(
                         transport.writes.begin(),
                         transport.writes.end(),
                         [&](const MockTransport::WriteEvent& write) {
                             return write.stream_id == 1 &&
                                    write.bytes == expected_ok;
                         }) == 1,
                     coalesced
                         ? "expected coalesced trailing update accepted at source EOF to be drained in the same pass"
                         : "expected complete update arriving with request-stream FIN to be processed before FIN");
    }

    {
        MockTransport draft18_forward_update_transport;
        draft18_forward_update_transport.reads[3].push_back(encode_draft18_setup_response());
        draft18_forward_update_transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        draft18_forward_update_transport.reads[4].push_back(
            encode_publish_ok_message(DraftVersion::kDraft18, 2, 0));

        std::size_t publish_stream_read_count = 0;
        draft18_forward_update_transport.on_read = [&](MockTransport& transport, std::uint64_t stream_id) {
            if (stream_id != 4 || ++publish_stream_read_count != 2) {
                return;
            }
            transport.reads[4].push_back(
                encode_request_update_message(DraftVersion::kDraft18, 1, 1));
        };

        std::size_t object_index = 0;
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "events"}},
            .next_object = [&object_index]() -> std::optional<LiveObject> {
                if (object_index++ != 0) {
                    return std::nullopt;
                }
                return LiveObject{
                    .track_name = "events",
                    .group_id = 1,
                    .subgroup_id = 0,
                    .object_id = 0,
                    .payload = {'M'},
                };
            },
        };

        MoqtSession draft18_forward_update_session(
            draft18_forward_update_transport,
            std::string(kTestTrackNamespace),
            true,
            false,
            false,
            std::chrono::seconds(1));
        status = draft18_forward_update_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected draft-18 forward-update session connect to succeed");
        status = draft18_forward_update_session.publish_live_objects(source, DraftVersion::kDraft18);
        ok &= expect(status.ok, "expected draft-18 Forward=1 REQUEST_UPDATE publish to succeed");
        ok &= expect(draft18_forward_update_session.publish_stats().objects_published == 1,
                     "expected Forward=1 REQUEST_UPDATE to release the queued object");

        const auto expected_update_ok =
            openmoq::publisher::transport::encode_request_ok_message(
                DraftVersion::kDraft18, 1);
        const bool sent_update_ok = std::count_if(
            draft18_forward_update_transport.writes.begin(),
            draft18_forward_update_transport.writes.end(),
            [&](const MockTransport::WriteEvent& write) {
                return write.stream_id == 4 && write.bytes == expected_update_ok;
            }) == 1;
        ok &= expect(sent_update_ok,
                     "expected one ID-less REQUEST_OK on the retained PUBLISH stream");
    }

    {
        // File-input publish through a relay: PUBLISH_OK forward=0 on every
        // track, then the relay flips forward=1 for the catalog with a
        // REQUEST_UPDATE on its PUBLISH request stream. The file path must
        // read that update (it used to ignore it and deliver nothing).
        MockTransport file_forward_transport;
        file_forward_transport.reads[3].push_back(encode_draft18_setup_response());
        file_forward_transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        file_forward_transport.reads[4].push_back(
            encode_publish_ok_message(DraftVersion::kDraft18, 2, 0));
        file_forward_transport.reads[8].push_back(
            encode_publish_ok_message(DraftVersion::kDraft18, 4, 0));

        std::size_t catalog_stream_read_count = 0;
        bool update_queued = false;
        file_forward_transport.on_read = [&](MockTransport& transport, std::uint64_t stream_id) {
            if (stream_id != 4 || update_queued || ++catalog_stream_read_count < 2) {
                return;
            }
            update_queued = true;
            transport.reads[4].push_back(
                encode_request_update_message(DraftVersion::kDraft18, 1, 1));
        };

        MoqtSession file_forward_session(
            file_forward_transport,
            std::string(kTestTrackNamespace),
            true,
            false,
            false,
            std::chrono::seconds(1));
        status = file_forward_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected draft-18 file-forward session connect to succeed");

        const PublishPlan file_forward_plan =
            materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft18), source_bytes);
        static_cast<void>(file_forward_session.publish(file_forward_plan));
        ok &= expect(update_queued, "expected the file publish path to poll the PUBLISH request stream");
        ok &= expect(std::any_of(file_forward_transport.writes.begin(), file_forward_transport.writes.end(),
                                 [](const auto& write) { return is_data_stream_write(write); }),
                     "expected forward=1 REQUEST_UPDATE to release the catalog object");

        const auto expected_file_update_ok =
            openmoq::publisher::transport::encode_request_ok_message(
                DraftVersion::kDraft18, 1);
        ok &= expect(std::count_if(
                         file_forward_transport.writes.begin(),
                         file_forward_transport.writes.end(),
                         [&](const MockTransport::WriteEvent& write) {
                             return write.stream_id == 4 && write.bytes == expected_file_update_ok;
                         }) == 1,
                     "expected one REQUEST_OK answering the file-path REQUEST_UPDATE");
    }

    {
        // Draft-16 file-input publish: PUBLISH_OK forward=0 on every track,
        // then the relay flips forward=1 for the catalog with a control-stream
        // REQUEST_UPDATE naming the PUBLISH request id (issue #54).
        MockTransport draft16_file_forward_transport;
        draft16_file_forward_transport.reads[0].push_back(
            encode_server_setup_message({.draft = DraftVersion::kDraft16, .max_request_id = 8}));
        queue_publish_ok_responses(draft16_file_forward_transport, DraftVersion::kDraft16, {2, 4}, 0);
        draft16_file_forward_transport.reads[0].push_back(
            encode_request_update_message(DraftVersion::kDraft16, 1, 1, 0x10, 2));

        MoqtSession draft16_file_forward_session(
            draft16_file_forward_transport,
            std::string(kTestTrackNamespace),
            true,
            false,
            false,
            std::chrono::seconds(1));
        status = draft16_file_forward_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected draft-16 file-forward session connect to succeed");

        const PublishPlan draft16_file_forward_plan =
            materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft16), source_bytes);
        static_cast<void>(draft16_file_forward_session.publish(draft16_file_forward_plan));
        ok &= expect(std::any_of(draft16_file_forward_transport.writes.begin(),
                                 draft16_file_forward_transport.writes.end(),
                                 [](const auto& write) { return is_data_stream_write(write); }),
                     "expected draft-16 control-stream REQUEST_UPDATE forward=1 to release the catalog object");
    }

    {
        // The relay's REQUEST_UPDATE (peer request id 1) is consumed while the
        // publish waits for forward=1; a later downstream SUBSCRIBE (id 3)
        // for a track still at forward=0 must continue that sequence rather
        // than restart it, or the session is closed with INVALID_REQUEST_ID.
        MockTransport draft16_handoff_transport;
        draft16_handoff_transport.reads[0].push_back(
            encode_server_setup_message({.draft = DraftVersion::kDraft16, .max_request_id = 8}));
        queue_publish_ok_responses(draft16_handoff_transport, DraftVersion::kDraft16, {2, 4}, 0);
        draft16_handoff_transport.reads[0].push_back(
            encode_request_update_message(DraftVersion::kDraft16, 1, 1, 0x10, 2));
        draft16_handoff_transport.reads[0].push_back(
            encode_subscribe_message(3, kTestTrackNamespace, "vide_1", 1, DraftVersion::kDraft16));

        MoqtSession draft16_handoff_session(
            draft16_handoff_transport,
            std::string(kTestTrackNamespace),
            true,
            false,
            false,
            std::chrono::seconds(1));
        status = draft16_handoff_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected draft-16 request-id hand-off session connect to succeed");
        const PublishPlan draft16_handoff_plan =
            materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft16), source_bytes);
        static_cast<void>(draft16_handoff_session.publish(draft16_handoff_plan));
        ok &= expect(draft16_handoff_transport.last_close_code != 0x04,
                     "expected the draft-16 request-id sequence to continue across the forward-to-subscribe hand-off");
    }

    {
        // A second subscriber arrives after the single pass is over: the relay
        // flips vide_1 to forward=1 only then, and the track is replayed from
        // the start of the plan instead of the update being lost.
        MockTransport draft16_late_flip_transport;
        draft16_late_flip_transport.reads[0].push_back(
            encode_server_setup_message({.draft = DraftVersion::kDraft16, .max_request_id = 8}));
        queue_publish_ok_responses(draft16_late_flip_transport, DraftVersion::kDraft16, {2, 4}, 0);
        draft16_late_flip_transport.reads[0].push_back(
            encode_request_update_message(DraftVersion::kDraft16, 1, 1, 0x10, 2));

        std::size_t control_reads = 0;
        bool late_update_queued = false;
        draft16_late_flip_transport.on_read = [&](MockTransport& current, std::uint64_t stream_id) {
            // The first pass polls the control stream a handful of times; the
            // late-flip wait keeps polling every millisecond after it.
            if (stream_id != 0 || late_update_queued || ++control_reads < 60) {
                return;
            }
            late_update_queued = true;
            current.reads[0].push_back(encode_request_update_message(DraftVersion::kDraft16, 3, 1, 0x10, 4));
        };

        MoqtSession draft16_late_flip_session(
            draft16_late_flip_transport,
            std::string(kTestTrackNamespace),
            true,
            false,
            false,
            std::chrono::seconds(2));
        status = draft16_late_flip_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected draft-16 late-flip session connect to succeed");
        const PublishPlan draft16_late_flip_plan =
            materialize_publish_plan(make_span_backed_plan(DraftVersion::kDraft16), source_bytes);
        static_cast<void>(draft16_late_flip_session.publish(draft16_late_flip_plan));
        ok &= expect(late_update_queued, "expected the late-flip wait to keep polling the control stream");
        std::set<std::uint64_t> data_streams;
        for (const auto& write : draft16_late_flip_transport.writes) {
            if (is_data_stream_write(write)) {
                data_streams.insert(write.stream_id);
            }
        }
        ok &= expect(data_streams.size() >= 2,
                     "expected a track switched to forward=1 after the first pass to be replayed");
    }

    {
        MockTransport draft18_priority_update_transport;
        draft18_priority_update_transport.reads[3].push_back(encode_draft18_setup_response());
        draft18_priority_update_transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        draft18_priority_update_transport.reads[4].push_back(
            encode_publish_ok_message(DraftVersion::kDraft18, 2, 1));

        std::size_t publish_stream_read_count = 0;
        draft18_priority_update_transport.on_read = [&](MockTransport& transport, std::uint64_t stream_id) {
            if (stream_id != 4 || ++publish_stream_read_count != 2) {
                return;
            }
            transport.reads[4].push_back(
                encode_request_update_message(DraftVersion::kDraft18, 1, 7, 0x20));
        };

        std::size_t object_index = 0;
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "events"}},
            .next_object = [&object_index]() -> std::optional<LiveObject> {
                if (object_index++ != 0) {
                    return std::nullopt;
                }
                return LiveObject{
                    .track_name = "events",
                    .group_id = 1,
                    .subgroup_id = 0,
                    .object_id = 0,
                    .payload = {'M'},
                };
            },
        };

        MoqtSession draft18_priority_update_session(
            draft18_priority_update_transport,
            std::string(kTestTrackNamespace),
            true,
            false,
            false,
            std::chrono::seconds(1));
        status = draft18_priority_update_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected draft-18 priority-update session connect to succeed");
        status = draft18_priority_update_session.publish_live_objects(source, DraftVersion::kDraft18);
        ok &= expect(status.ok, "expected draft-18 subscriber-priority update to succeed");
        ok &= expect(object_index == 2 &&
                         draft18_priority_update_session.publish_stats().objects_published == 1,
                     "expected the priority-updated PUBLISH subscription to send its object");
        ok &= expect(!draft18_priority_update_transport.object_write_attempts.empty() &&
                         draft18_priority_update_transport.object_write_attempts.front()
                                 .options.transport_priority ==
                             openmoq::publisher::transport::priority_scheduler_internal::
                                 object_transport_priority_for_testing(7, 128),
                     "expected PUBLISH REQUEST_UPDATE priority to reach object admission");
        ok &= expect(std::count_if(
                         draft18_priority_update_transport.writes.begin(),
                         draft18_priority_update_transport.writes.end(),
                         [](const MockTransport::WriteEvent& write) {
                             return write.stream_id == 4 && message_type(write.bytes) == 0x07;
                         }) == 1,
                     "expected successful PUBLISH update to receive exactly one REQUEST_OK");
    }

    {
        MockTransport draft18_invalid_scope_update_transport;
        draft18_invalid_scope_update_transport.reads[3].push_back(encode_draft18_setup_response());
        draft18_invalid_scope_update_transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        draft18_invalid_scope_update_transport.reads[4].push_back(
            encode_publish_ok_message(DraftVersion::kDraft18, 2, 1));

        std::size_t publish_stream_read_count = 0;
        draft18_invalid_scope_update_transport.on_read = [&](MockTransport& transport, std::uint64_t stream_id) {
            if (stream_id != 4 || ++publish_stream_read_count != 2) {
                return;
            }
            transport.reads[4].push_back(
                encode_request_update_message(DraftVersion::kDraft18, 1, 1, 0x22));
        };
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "events"}},
            .next_object = []() -> std::optional<LiveObject> { return std::nullopt; },
        };

        MoqtSession draft18_invalid_scope_update_session(
            draft18_invalid_scope_update_transport, std::string(kTestTrackNamespace), true);
        status = draft18_invalid_scope_update_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected invalid-scope draft-18 update session connect to succeed");
        status = draft18_invalid_scope_update_session.publish_live_objects(source, DraftVersion::kDraft18);
        ok &= expect(!status.ok && status.message == "invalid REQUEST_UPDATE on PUBLISH stream",
                     "expected invalid-scope draft-18 update parameter to be a protocol violation");
        ok &= expect(draft18_invalid_scope_update_transport.last_close_code == 0x3,
                     "expected invalid-scope draft-18 update to close with PROTOCOL_VIOLATION");
    }

    {
        MockTransport transport;
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        transport.reads[4].push_back(
            encode_publish_ok_message(DraftVersion::kDraft18, 2, 1));
        std::size_t reads = 0;
        transport.on_read = [&](MockTransport& current, std::uint64_t stream_id) {
            if (stream_id == 4 && ++reads == 2) {
                current.reads[4].push_back(
                    encode_request_update_message(
                        DraftVersion::kDraft18, 1, 9, 0x32));
            }
        };
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "events"}},
            .next_object = []() -> std::optional<LiveObject> {
                return std::nullopt;
            },
        };
        MoqtSession session(
            transport, std::string(kTestTrackNamespace), true, false, false,
            std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected unsuccessful-update session connect to succeed");
        status = session.publish_live_objects(source, DraftVersion::kDraft18);
        ok &= expect(!status.ok && transport.last_close_code == 0x03,
                     "expected unnegotiated PUBLISH NEW_GROUP to close the session with PROTOCOL_VIOLATION");
        ok &= expect(std::none_of(
                         transport.writes.begin(),
                         transport.writes.end(),
                         [](const MockTransport::WriteEvent& write) {
                             return write.stream_id == 4 &&
                                    (message_type(write.bytes) == 0x05 ||
                                     message_type(write.bytes) == 0x0b);
                         }),
                     "expected unnegotiated PUBLISH NEW_GROUP not to emit REQUEST_ERROR or PUBLISH_DONE");
    }

    {
        MockTransport transport;
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        transport.reads[4].push_back(
            encode_publish_ok_message(DraftVersion::kDraft18, 2, 1));
        std::size_t reads = 0;
        transport.on_read = [&](MockTransport& current, std::uint64_t stream_id) {
            if (stream_id == 4 && ++reads == 2) {
                current.reads[4].push_back(
                    encode_request_update_message(
                        DraftVersion::kDraft18, 2, 1));
            }
        };
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "events"}},
            .next_object = []() -> std::optional<LiveObject> {
                return std::nullopt;
            },
        };
        MoqtSession session(
            transport, std::string(kTestTrackNamespace), true, false, false,
            std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected stale-update session connect to succeed");
        status = session.publish_live_objects(source, DraftVersion::kDraft18);
        ok &= expect(!status.ok &&
                         status.message ==
                             "peer request id has invalid parity",
                     "expected REQUEST_UPDATE to use the peer request-id space");
        ok &= expect(transport.last_close_code == 0x4,
                     "expected wrong-parity REQUEST_UPDATE id to close with INVALID_REQUEST_ID");
    }

    {
        // Phase 5 regression, DASH live path: a LiveObjectSource's next_object()
        // can throw the same CMSF 4.1.2 refusal (a CENC-protected track with no
        // pssh anywhere in the init segment) that build_live_catalog() throws
        // on the stdin path -- e.g. a DASH ingest session building its catalog
        // lazily inside next_object(). publish_live_objects() must catch that
        // std::runtime_error and return a failure status rather than letting it
        // unwind past this function, for the same teardown reason as the
        // stdin-path guard above: the caller's normal teardown only runs when
        // this returns rather than throws. Asserts the same three things: a
        // failure status (not a process abort on an uncaught exception), a
        // message naming the missing pssh, and that the caller's teardown
        // (close(0)) still runs cleanly and is observable on the transport
        // afterward.
        MockTransport cenc_no_pssh_objects_transport;
        cenc_no_pssh_objects_transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft14,
            .max_request_id = 8,
        }));
        cenc_no_pssh_objects_transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft14, 0));
        cenc_no_pssh_objects_transport.reads[0].push_back(
            encode_subscribe_message(1, kTestTrackNamespace, "events", 0));
        cenc_no_pssh_objects_transport.reads[0].push_back({});

        LiveObjectSource cenc_no_pssh_source{
            .tracks = {LiveTrack{.track_name = "events"}},
            .next_object = []() -> std::optional<LiveObject> {
                throw std::runtime_error(
                    "track 'events' is protected (CENC) but no pssh system was found in the "
                    "initialization segment; refusing to publish a catalog with no "
                    "contentProtections entry for encrypted content");
            },
        };

        MoqtSession cenc_no_pssh_objects_session(cenc_no_pssh_objects_transport,
                                                 std::string(kTestTrackNamespace),
                                                 false,
                                                 false,
                                                 false,
                                                 std::chrono::seconds(1));
        status = cenc_no_pssh_objects_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected CENC-no-pssh DASH live-object session connect to succeed");

        status = cenc_no_pssh_objects_session.publish_live_objects(cenc_no_pssh_source, DraftVersion::kDraft14);
        ok &= expect(!status.ok,
                     "expected a next_object() CMSF 4.1.2 refusal to fail the DASH live-object "
                     "publish rather than letting the throw escape publish_live_objects");
        ok &= expect(status.message.find("pssh") != std::string::npos,
                     "expected the failure status to name the missing pssh");

        const TransportStatus cenc_no_pssh_objects_close_status = cenc_no_pssh_objects_session.close(0);
        ok &= expect(cenc_no_pssh_objects_close_status.ok,
                     "expected the caller's normal teardown (close(0)) to still succeed after "
                     "the guard returns a failure status");
        ok &= expect(cenc_no_pssh_objects_transport.state() == ConnectionState::kClosed &&
                         cenc_no_pssh_objects_transport.last_close_code == 0,
                     "expected teardown to actually reach the transport -- proving the session "
                     "was left in a closeable state rather than mid-unwind");
    }

    {
        MockTransport invalid_catalog_transport;
        invalid_catalog_transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft16,
            .max_request_id = 8,
        }));
        invalid_catalog_transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft16, 0));

        LiveObjectSource source{
            .tracks = {
                LiveTrack{.track_name = "catalog"},
                LiveTrack{.track_name = "video"},
            },
            .next_object = []() -> std::optional<LiveObject> {
                return LiveObject{
                    .track_name = "video",
                    .group_id = 0,
                    .object_id = 0,
                    .payload = {'V'},
                };
            },
            .catalog_mode = LiveCatalogMode::kSourceObject,
        };

        MoqtSession invalid_catalog_session(
            invalid_catalog_transport,
            std::string(kTestTrackNamespace),
            true,
            false,
            false,
            std::chrono::seconds(1));
        status = invalid_catalog_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected source-catalog validation session connect to succeed");
        status = invalid_catalog_session.publish_live_objects(source, DraftVersion::kDraft16);
        ok &= expect(!status.ok, "expected source-catalog mode to reject a media object first");
        ok &= expect(status.message.find("first object") != std::string::npos,
                     "expected source-catalog ordering failure to identify the first object");
    }

    {
        MockTransport empty_catalog_transport;
        empty_catalog_transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft16,
            .max_request_id = 8,
        }));
        empty_catalog_transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft16, 0));

        LiveObjectSource source{
            .tracks = {
                LiveTrack{.track_name = "catalog"},
                LiveTrack{.track_name = "video"},
            },
            .next_object = []() -> std::optional<LiveObject> {
                return LiveObject{
                    .track_name = "catalog",
                    .group_id = 0,
                    .object_id = 0,
                };
            },
            .catalog_mode = LiveCatalogMode::kSourceObject,
        };

        MoqtSession empty_catalog_session(
            empty_catalog_transport,
            std::string(kTestTrackNamespace),
            true,
            false,
            false,
            std::chrono::seconds(1));
        status = empty_catalog_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected empty-catalog validation session connect to succeed");
        status = empty_catalog_session.publish_live_objects(source, DraftVersion::kDraft16);
        ok &= expect(!status.ok, "expected source-catalog mode to reject an empty catalog");
        ok &= expect(status.message.find("non-empty") != std::string::npos,
                     "expected empty-catalog failure to identify the payload contract");
    }

    {
        MockTransport missing_catalog_transport;
        missing_catalog_transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft16,
            .max_request_id = 8,
        }));
        missing_catalog_transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft16, 0));

        LiveObjectSource source{
            .tracks = {
                LiveTrack{.track_name = "catalog"},
                LiveTrack{.track_name = "video"},
            },
            .next_object = []() { return std::nullopt; },
            .catalog_mode = LiveCatalogMode::kSourceObject,
        };

        MoqtSession missing_catalog_session(
            missing_catalog_transport,
            std::string(kTestTrackNamespace),
            true,
            false,
            false,
            std::chrono::seconds(1));
        status = missing_catalog_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected missing-catalog validation session connect to succeed");
        status = missing_catalog_session.publish_live_objects(source, DraftVersion::kDraft16);
        ok &= expect(!status.ok && status.message.find("before producing") != std::string::npos,
                     "expected source EOF before its catalog to fail");
    }

    {
        MockTransport media_first_transport;
        media_first_transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft16,
            .max_request_id = 8,
        }));
        media_first_transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft16, 0));
        media_first_transport.reads[0].push_back(
            encode_subscribe_message(
                1, kTestTrackNamespace, "video", 1, DraftVersion::kDraft16));
        media_first_transport.reads[0].push_back({});
        media_first_transport.reads[0].push_back(
            encode_subscribe_message(
                3, kTestTrackNamespace, "catalog", 1, DraftVersion::kDraft16));
        media_first_transport.reads[0].push_back({});
        std::size_t object_writes_before_catalog_subscribe = 0;
        media_first_transport.on_read = [&](MockTransport& transport,
                                            std::uint64_t stream_id) {
            if (stream_id == 0 && transport.read_count == 5) {
                object_writes_before_catalog_subscribe =
                    static_cast<std::size_t>(std::count_if(
                        transport.writes.begin(),
                        transport.writes.end(),
                        [](const auto& write) { return write.stream_id != 0; }));
            }
        };

        std::vector<LiveObject> objects = {
            LiveObject{.track_name = "catalog", .payload = {'C'}},
            LiveObject{.track_name = "video", .payload = {'V'}},
        };
        std::size_t object_index = 0;
        LiveObjectSource source{
            .tracks = {
                LiveTrack{.track_name = "catalog"},
                LiveTrack{.track_name = "video"},
            },
            .next_object = [&]() -> std::optional<LiveObject> {
                if (object_index >= objects.size()) {
                    return std::nullopt;
                }
                return objects[object_index++];
            },
            .catalog_mode = LiveCatalogMode::kSourceObject,
        };

        MoqtSession media_first_session(
            media_first_transport,
            std::string(kTestTrackNamespace),
            false,
            false,
            false,
            std::chrono::seconds(1));
        status = media_first_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected media-first subscription session connect to succeed");
        status = media_first_session.publish_live_objects(source, DraftVersion::kDraft16);
        ok &= expect(status.ok, "expected media-first subscription publish to succeed");
        ok &= expect(object_writes_before_catalog_subscribe == 1,
                     "expected only media to publish before the catalog subscription");
        ok &= expect(media_first_session.publish_stats().objects_published == 2,
                     "expected media object plus retained catalog replay for late catalog subscription");
    }

    {
        using openmoq::publisher::MediaFragment;
        using openmoq::publisher::SourceSampleTiming;
        using openmoq::publisher::transport::live_srt_internal::encode_loc_fragments_for_testing;
        TrackDescription track{.track_id = 1, .handler_type = "vide", .codec = "avc1.42001e", .sample_entry_type = "avc1", .track_name = "video"};
        track.timescale = 90000;
        track.codec_private = make_box("avcC", {1, 66, 0, 30, 0xff, 0xe1, 0, 2, 0x67, 0x42, 1, 0, 2, 0x68, 0xce});
        auto be32 = [](std::uint32_t value) { std::vector<std::uint8_t> bytes; append_be32(bytes, value); return bytes; };
        auto full_box = [&](std::string_view type, std::uint8_t version, std::uint32_t flags, std::vector<std::uint8_t> payload) {
            auto prefix = be32((static_cast<std::uint32_t>(version) << 24) | flags);
            return make_box(type, concat({prefix, payload}));
        };
        auto make_fragment = [&](std::uint64_t dts, std::int64_t pts, std::uint64_t sequence, bool independent) {
            const auto tfhd = full_box("tfhd", 0, 0x020038, concat({be32(1), be32(3000), be32(6), be32(independent ? 0x02000000 : 0x01010000)}));
            const auto tfdt = full_box("tfdt", 0, 0, be32(0));
            auto trun = full_box("trun", 0, 1, concat({be32(1), be32(0)}));
            auto moof = make_box("moof", make_box("traf", concat({tfhd, tfdt, trun})));
            trun = full_box("trun", 0, 1, concat({be32(1), be32(static_cast<std::uint32_t>(moof.size() + 8))}));
            moof = make_box("moof", make_box("traf", concat({tfhd, tfdt, trun})));
            MediaFragment fragment;
            fragment.track_name = "video";
            fragment.payload.owned_bytes = concat({moof, make_box("mdat", {0, 0, 0, 2, static_cast<std::uint8_t>(independent ? 0x65 : 0x41), 0x88})});
            fragment.source_timing = SourceSampleTiming{dts, pts, 0, 90000, sequence};
            return fragment;
        };
        const std::vector<MediaFragment> fragments{make_fragment(90000, 93000, 0, true), make_fragment(93000, 90000, 1, false), make_fragment(96000, 96000, 2, true)};
        const auto encoded = encode_loc_fragments_for_testing(fragments, {track});
        ok &= expect(encoded.size() == 3 && encoded[0].earliest_presentation_time_us == 1033333 && encoded[1].earliest_presentation_time_us == 1000000 && encoded[2].group_id == 1, "LOC SRT preserves original PTS including reordered video");
        ok &= expect(encoded.size() == 3 && encoded[0].start_time_us == 1000000 && encoded[1].start_time_us == 1033333, "LOC SRT schedules in source decode order");
        ok &= expect(encoded.size() == 3 && encoded[0].duration_us == 33333 && encoded[2].duration_us == 33333, "LOC SRT uses measured DTS durations and final tail estimate");
        const std::vector<MediaFragment> gap{make_fragment(90000, 90000, 0, true), make_fragment(96000, 96000, 2, false), make_fragment(99000, 99000, 3, true), make_fragment(102000, 102000, 4, false)};
        const auto recovered = encode_loc_fragments_for_testing(gap, {track});
        ok &= expect(recovered.size() == 2 && recovered[0].is_video_keyframe && recovered[0].object_id == 0, "LOC SRT queue sequence gap suppresses dependent video until next independent sample");
    }

    {
        // HEVC over SRT: the converter strips only parameter sets that match the announced hvcC.
        // The track is the one SRT discovery builds from x265 parameter sets.
        using openmoq::publisher::MediaFragment;
        using openmoq::publisher::SourceSampleTiming;
        using openmoq::publisher::transport::live_srt_internal::encode_loc_fragments_for_testing;
        using openmoq::publisher::transport::live_srt_internal::no_srt_tracks_message;
        const std::vector<std::uint8_t> vps{0x40, 0x01, 0x0C, 0x01, 0xFF, 0xFF, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00, 0x03,
                                            0x00, 0x00, 0x03, 0x00, 0x5D, 0x95, 0x98, 0x09};
        const std::vector<std::uint8_t> sps{0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03,
                                            0x00, 0x5D, 0xA0, 0x02, 0x80, 0x80, 0x2D, 0x16, 0x59, 0x59, 0xA4, 0x93, 0x2B, 0xC0, 0x5A, 0x02,
                                            0x00, 0x00, 0x03, 0x00, 0x02, 0x00, 0x00, 0x03, 0x00, 0x3C, 0x10};
        const std::vector<std::uint8_t> pps{0x44, 0x01, 0xC1, 0x72, 0xB4, 0x62, 0x40};
        const std::vector<std::uint8_t> idr{0x26, 0x01, 0x80}, trail{0x02, 0x01, 0x80};
        std::vector<std::uint8_t> keyframe;
        for (const auto& unit : {vps, sps, pps, idr}) {
            keyframe.insert(keyframe.end(), {0, 0, 0, 1});
            keyframe.insert(keyframe.end(), unit.begin(), unit.end());
        }
        TrackDescription track = openmoq::publisher::live_srt_internal::hevc_track_for_testing(keyframe);
        track.timescale = 90000;
        ok &= expect(track.codec == "hvc1.1.6.L93.90", "LOC SRT HEVC announces the codec string of its x265 SPS");
        auto be32 = [](std::uint32_t value) { std::vector<std::uint8_t> bytes; append_be32(bytes, value); return bytes; };
        auto full_box = [&](std::string_view type, std::uint8_t version, std::uint32_t flags, std::vector<std::uint8_t> payload) {
            auto prefix = be32((static_cast<std::uint32_t>(version) << 24) | flags);
            return make_box(type, concat({prefix, payload}));
        };
        auto length_prefixed = [&](const std::vector<std::vector<std::uint8_t>>& nals) {
            std::vector<std::uint8_t> bytes;
            for (const auto& unit : nals) { append_be32(bytes, static_cast<std::uint32_t>(unit.size())); bytes.insert(bytes.end(), unit.begin(), unit.end()); }
            return bytes;
        };
        auto make_fragment = [&](std::uint64_t dts, std::uint64_t sequence, const std::vector<std::vector<std::uint8_t>>& nals, bool independent) {
            const auto sample = length_prefixed(nals);
            const auto tfhd = full_box("tfhd", 0, 0x020038, concat({be32(1), be32(3000), be32(static_cast<std::uint32_t>(sample.size())), be32(independent ? 0x02000000 : 0x01010000)}));
            const auto tfdt = full_box("tfdt", 0, 0, be32(0));
            auto trun = full_box("trun", 0, 1, concat({be32(1), be32(0)}));
            auto moof = make_box("moof", make_box("traf", concat({tfhd, tfdt, trun})));
            trun = full_box("trun", 0, 1, concat({be32(1), be32(static_cast<std::uint32_t>(moof.size() + 8))}));
            moof = make_box("moof", make_box("traf", concat({tfhd, tfdt, trun})));
            MediaFragment fragment;
            fragment.track_name = "video";
            fragment.payload.owned_bytes = concat({moof, make_box("mdat", sample)});
            fragment.source_timing = SourceSampleTiming{dts, static_cast<std::int64_t>(dts), 0, 90000, sequence};
            return fragment;
        };
        const std::vector<MediaFragment> matching{make_fragment(90000, 0, {vps, sps, pps, idr}, true), make_fragment(93000, 1, {trail}, false)};
        const auto encoded = encode_loc_fragments_for_testing(matching, {track});
        ok &= expect(encoded.size() == 2 && encoded[0].payload.owned_bytes == length_prefixed({idr}) && encoded[0].is_video_keyframe && !encoded[1].is_video_keyframe,
                     "LOC SRT HEVC strips matching in-band parameter sets and detects keyframes from the bitstream");
        bool changed_rejected = false;
        try {
            auto other_sps = sps;
            other_sps.back() ^= 0x01U;
            const std::vector<MediaFragment> changed{make_fragment(90000, 0, {vps, other_sps, pps, idr}, true)};
            static_cast<void>(encode_loc_fragments_for_testing(changed, {track}));
        } catch (const std::runtime_error&) { changed_rejected = true; }
        ok &= expect(changed_rejected, "LOC SRT HEVC rejects parameter sets that differ from the announced hvcC");
        ok &= expect(no_srt_tracks_message(MediaPackaging::kLoc).find("H.264") != std::string::npos &&
                     no_srt_tracks_message(MediaPackaging::kLoc).find("HEVC") != std::string::npos &&
                     no_srt_tracks_message(MediaPackaging::kCmaf) == "no live tracks available from SRT source",
                     "LOC SRT names the supported codecs when no supported track is found");
    }

    for (int invalid = 0; invalid < 8; ++invalid) {
        // 4: mismatched Codec String; 5: matching optional Codec String;
        // 6: duplicate Codec String; 7: track codec (and matching Codec String)
        // that is not valid UTF-8.
        const bool valid = invalid == 0 || invalid == 5;
        MockTransport transport;
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        transport.reads[4].push_back(encode_publish_ok_message(DraftVersion::kDraft18, 2, 1));
        const std::vector<std::uint8_t> config{1, 66, 0, 30, 0xff, 0xe1, 0, 2, 0x67, 0x42, 1, 0, 2, 0x68, 0xce};
        LiveTrack track{.track_name = "video", .media_type = openmoq::publisher::LiveMediaType::kVideo,
                        .packaging = openmoq::publisher::LivePackaging::kLoc, .codec = "avc1.42001e", .init_data = config};
        if (invalid == 3) track.media_type = openmoq::publisher::LiveMediaType::kUnset;
        if (invalid == 7) track.codec = "avc1.42001e\xc0\xae";  // trailing "." as an overlong two-byte form
        bool emitted = false;
        LiveObjectSource source{.tracks = {track}, .next_object = [&]() -> std::optional<LiveObject> {
            if (emitted) return std::nullopt;
            emitted = true;
            auto object_config = config;
            if (invalid == 2) object_config.back() ^= 1;
            LiveObject object{.track_name = "video", .payload = {0, 0, 0, 2, 0x65, 0x88},
                .properties = {{8, std::uint64_t{1000}}, {16, std::uint64_t{42}},
                               {9, std::vector<std::uint8_t>{static_cast<std::uint8_t>(invalid == 1 ? 0xc0 : 0xe0)}},
                               {13, object_config}}};
            if (invalid >= 4) {
                const std::string codec = invalid == 4 ? "avc1.42001f" : track.codec;
                object.properties.push_back({17, std::vector<std::uint8_t>(codec.begin(), codec.end())});
                if (invalid == 6) object.properties.push_back({17, std::vector<std::uint8_t>(codec.begin(), codec.end())});
            }
            return object;
        }};
        if (invalid == 0) {
            auto track_status = encode_subscribe_message(1, kTestTrackNamespace, "video", 1, DraftVersion::kDraft18);
            track_status[0] = 0x0d;
            transport.reads[1].push_back(track_status);
            transport.keep_open_streams.insert(1);
        }
        MoqtSession session(transport, std::string(kTestTrackNamespace), true, false, false, std::chrono::seconds(1));
        status = session.connect(endpoint, tls);
        if (status.ok) status = session.publish_live_objects(source, DraftVersion::kDraft18);
        ok &= expect(status.ok == valid, "LOC arbitrary source validates independent start, matching configuration, and codec string: " + status.message);
        if (invalid == 0) {
            // MSF-02 (the default): the PUBLISH ends with VIDEO_CONFIG, the source's init_data.
            std::vector<std::uint8_t> video_config{0x0d, static_cast<std::uint8_t>(config.size())};
            video_config.insert(video_config.end(), config.begin(), config.end());
            ok &= expect(std::any_of(transport.writes.begin(), transport.writes.end(), [&](const auto& write) {
                             return message_type(write.bytes) == 0x1d && ends_with(write.bytes, video_config);
                         }),
                         "LOC arbitrary source PUBLISH carries VIDEO_CONFIG as a Track Property");
            ok &= expect(std::any_of(transport.writes.begin(), transport.writes.end(), [&](const auto& write) {
                             return write.stream_id == 1 && message_type(write.bytes) == 0x07 &&
                                    ends_with(write.bytes, video_config);
                         }),
                         "LOC arbitrary source TRACK_STATUS_OK carries VIDEO_CONFIG as a Track Property");
        }
        ok &= expect(session.publish_stats().objects_published == (valid ? 1 : 0), "invalid LOC source never publishes media");
        if (invalid == 6) ok &= expect(status.message.find("duplicate") != std::string::npos, "duplicate LOC codec string rejected as duplicate: " + status.message);
        if (invalid == 7) ok &= expect(status.message.find("UTF-8") != std::string::npos, "malformed LOC codec string rejected as UTF-8: " + status.message);
    }

    for (int variant = 0; variant < 3; ++variant) {
        // VP9 has no codec description: the track carries no init data and objects carry no Video Config.
        // 1: the track declares init data; 2: an object carries a Video Config anyway.
        MockTransport transport;
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        transport.reads[4].push_back(encode_publish_ok_message(DraftVersion::kDraft18, 2, 1));
        LiveTrack track{.track_name = "video", .media_type = openmoq::publisher::LiveMediaType::kVideo,
                        .packaging = openmoq::publisher::LivePackaging::kLoc, .codec = "vp09.00.10.08"};
        if (variant == 1) track.init_data = {1, 2, 3};
        bool emitted = false;
        LiveObjectSource source{.tracks = {track}, .next_object = [&]() -> std::optional<LiveObject> {
            if (emitted) return std::nullopt;
            emitted = true;
            LiveObject object{.track_name = "video", .payload = {0x82, 0x49, 0x83},
                .properties = {{8, std::uint64_t{1000}}, {16, std::uint64_t{42}}, {9, std::vector<std::uint8_t>{0xe0}}}};
            if (variant == 2) object.properties.push_back({13, std::vector<std::uint8_t>{1, 2, 3}});
            const std::string codec = "vp09.00.10.08";
            object.properties.push_back({17, std::vector<std::uint8_t>(codec.begin(), codec.end())});
            return object;
        }};
        MoqtSession session(transport, std::string(kTestTrackNamespace), true, false, false, std::chrono::seconds(1));
        status = session.connect(endpoint, tls);
        if (status.ok) status = session.publish_live_objects(source, DraftVersion::kDraft18);
        ok &= expect(status.ok == (variant == 0), "LOC VP9 source needs no codec configuration: " + status.message);
        if (variant == 1) ok &= expect(status.message.find("HEVC") != std::string::npos && status.message.find("AVC or AAC") == std::string::npos,
                                       "LOC source rejection names every supported codec: " + status.message);
        ok &= expect(session.publish_stats().objects_published == (variant == 0 ? 1 : 0), "invalid VP9 source never publishes media");
    }

    {
        MockTransport transport;
        transport.reads[3].push_back(encode_draft18_setup_response());
        MoqtSession session(transport);
        session.set_media_packaging(MediaPackaging::kLoc);
        status = session.connect(endpoint, tls);
        std::ifstream fixture(std::filesystem::path(__FILE__).parent_path() / "fixtures/locmaf-publisher.mp4", std::ios::binary);
        std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(fixture)), std::istreambuf_iterator<char>());
        const std::vector<std::uint8_t> stsd{'s', 't', 's', 'd'};
        const auto type = std::search(bytes.begin(), bytes.end(), stsd.begin(), stsd.end());
        if (type != bytes.end()) *(type + 11) = 2;
        std::istringstream input(std::string(bytes.begin(), bytes.end()));
        status = session.publish_live(input, DraftVersion::kDraft18, true);
        ok &= expect(!status.ok && status.message.find("description") != std::string::npos, "LOC stdin validates init before catalog: " + status.message);
        ok &= expect(session.publish_stats().objects_published == 0, "invalid LOC stdin init emits no objects");
    }

    for (const bool audio_only : {false, true}) {
        MockTransport transport;
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        transport.reads[4].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft18, 2));
        transport.reads[8].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft18, 4));
        MoqtSession session(transport, std::string(kTestTrackNamespace), true, false, false, std::chrono::seconds(1));
        session.set_media_packaging(MediaPackaging::kLoc);
        status = session.connect(endpoint, tls);
        std::ifstream input(std::filesystem::path(__FILE__).parent_path() /
                            (audio_only ? "fixtures/locmaf-audio.mp4" : "fixtures/locmaf-publisher.mp4"), std::ios::binary);
        status = session.publish_live(input, DraftVersion::kDraft18, true);
        ok &= expect(status.ok, "LOC stdin fixture publish: " + status.message);
        std::size_t property_streams = 0;
        std::set<std::uint64_t> seen;
        for (const auto& write : transport.writes) {
            if (!is_data_stream_write(write) || !seen.insert(write.stream_id).second) continue;
            ok &= expect((write.bytes.front() & 1) == 1, "LOC stdin opens streams with PROPERTIES");
            ++property_streams;
        }
        ok &= expect(property_streams > 0 && session.publish_stats().objects_published >= 2, "LOC stdin emits multiple encoded media samples");
    }

    for (const bool audio_only : {false, true}) {
        MockTransport transport;
        transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft16, .max_request_id = 8,
        }));
        transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft16, 0));
        MoqtSession session(transport, std::string(kTestTrackNamespace), true, false, false,
                            std::chrono::seconds(1));
        session.set_media_packaging(MediaPackaging::kLocmaf);
        status = session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected LOCMAF stdin session connect");
        std::ifstream input(std::filesystem::path(__FILE__).parent_path() /
                            (audio_only ? "fixtures/locmaf-audio.mp4" : "fixtures/locmaf-publisher.mp4"),
                            std::ios::binary);
        ok &= expect(input.good(), "expected real LOCMAF stdin fixture");
        status = session.publish_live(input, DraftVersion::kDraft16, false);
        ok &= expect(status.ok, "expected LOCMAF stdin publish: " + status.message);
        std::size_t full_objects = 0;
        for (const auto& write : transport.writes) {
            if (write.stream_id == 0 || write.bytes.empty()) continue;
            std::uint64_t type, alias, group, object, length;
            std::vector<std::uint8_t> payload;
            if (decode_object_stream_fields(write.bytes, type, alias, group, object, length, payload)) {
                ok &= expect(!payload.empty() && payload.front() == 2,
                             "expected each stdin media group to carry a full LOCMAF object");
                ++full_objects;
            }
        }
        ok &= expect(full_objects >= 2 && session.publish_stats().objects_published == full_objects,
                     "expected LOCMAF stdin media objects without prefix markers");
    }

    for (const auto locmaf_version : {LocmafVersion::k03, LocmafVersion::k04}) {
        // The catalog a live stdin LOCMAF session publishes signals the
        // configured version: locmafVersion for 0.3, packagingMetadata for 0.4.
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.reads[0].push_back(
            encode_subscribe_message(1, kTestTrackNamespace, "catalog", 1, DraftVersion::kDraft16));
        MoqtSession session(transport, std::string(kTestTrackNamespace), /*auto_forward=*/true,
                            /*publish_catalog=*/true, false, std::chrono::seconds(1));
        session.set_media_packaging(MediaPackaging::kLocmaf);
        session.set_locmaf_version(locmaf_version);
        ok &= expect(session.connect(endpoint, tls).ok, "expected LOCMAF version session connect");
        std::ifstream input(std::filesystem::path(__FILE__).parent_path() / "fixtures/locmaf-publisher.mp4",
                            std::ios::binary);
        const auto live_status = session.publish_live(input, DraftVersion::kDraft16, true);
        ok &= expect(live_status.ok, "expected LOCMAF version stdin publish: " + live_status.message);
        std::string all_bytes;
        for (const auto& write : transport.writes) all_bytes.append(write.bytes.begin(), write.bytes.end());
        for (const auto& write : transport.object_write_attempts) {
            all_bytes.append(write.bytes.begin(), write.bytes.end());
        }
        const auto written = [&](std::string_view text) { return all_bytes.find(text) != std::string::npos; };
        ok &= expect(written("\"packaging\":\"locmaf\""), "expected a LOCMAF stdin catalog write");
        if (locmaf_version == LocmafVersion::k04) {
            ok &= expect(written("\"packagingMetadata\":\"version=0.4\"") && !written("locmafVersion"),
                         "expected LOCMAF 0.4 stdin catalog to signal packagingMetadata version=0.4 only");
        } else {
            ok &= expect(written("\"locmafVersion\":\"0.3\"") && !written("packagingMetadata"),
                         "expected LOCMAF 0.3 stdin catalog to signal locmafVersion only");
        }
        // The media must match the catalog: a 0.4 full header carries the
        // fixture's nonzero mfhd sequence number as ID 18, a 0.3 header never.
        std::size_t headers = 0;
        bool all_match = true;
        for (const auto& write : transport.writes) {
            if (write.stream_id == 0 || write.bytes.empty()) continue;
            std::uint64_t type, alias, group, object, length;
            std::vector<std::uint8_t> payload;
            if (!decode_object_stream_fields(write.bytes, type, alias, group, object, length, payload) ||
                payload.empty() || payload.front() != 2) {
                continue;
            }
            using openmoq::publisher::transport::decode_vi64;
            std::size_t offset = 1;
            std::uint64_t block = 0;
            bool has_sequence = false;
            if (!decode_vi64(payload, offset, block) || block > payload.size() - offset) {
                all_match = false;
                continue;
            }
            const std::size_t end = offset + static_cast<std::size_t>(block);
            while (offset < end) {
                std::uint64_t id = 0, value = 0;
                if (!decode_vi64(payload, offset, id) || !decode_vi64(payload, offset, value)) break;
                if (id & 1U) offset += static_cast<std::size_t>(value);  // odd ID: value was the byte length
                if (id == 18) has_sequence = value != 0;
            }
            ++headers;
            all_match &= has_sequence == (locmaf_version == LocmafVersion::k04);
        }
        ok &= expect(headers >= 2 && all_match,
                     "expected LOCMAF stdin media headers to carry ID 18 exactly when the catalog says 0.4");
    }

    {
        MockTransport locmaf_transport;
        MoqtSession session(locmaf_transport);
        session.set_media_packaging(MediaPackaging::kLocmaf);
        status = session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected LOCMAF constraint session connect");
        std::istringstream input;
        status = session.publish_live(input, DraftVersion::kDraft16, true, true);
        ok &= expect(!status.ok && status.message.find("single subgroup") != std::string::npos,
                     "expected LOCMAF per-object stream rejection before input/setup");
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "video"}},
            .next_object = []() -> std::optional<LiveObject> { return std::nullopt; },
            .catalog_mode = LiveCatalogMode::kSourceObject,
        };
        status = session.publish_live_objects(source, DraftVersion::kDraft16);
        ok &= expect(!status.ok && status.message.find("source-owned catalog") != std::string::npos,
                     "expected LOCMAF opaque source catalog rejection before setup");
        PublishPlan invalid_plan;
        invalid_plan.draft = openmoq::publisher::draft_profile(DraftVersion::kDraft16);
        invalid_plan.tracks.push_back(TrackDescription{.track_name = "video", .packaging = "locmaf"});
        invalid_plan.objects.push_back(CmsfObject{.kind = CmsfObjectKind::kMedia,
            .track_name = "video", .subgroup_id = 1, .owned_payload = {2}});
        status = session.publish(invalid_plan);
        ok &= expect(!status.ok && status.message.find("single subgroup") != std::string::npos,
                     "expected LOCMAF batch nonzero subgroup rejection before setup");
        ok &= expect(locmaf_transport.writes.empty(),
                     "expected invalid LOCMAF options to emit no setup or media");
    }

    for (const bool locmaf : {false, true}) {
        MockTransport grouped_live_transport;
        grouped_live_transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft16,
            .max_request_id = 8,
        }));
        grouped_live_transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft16, 0));
        grouped_live_transport.reads[0].push_back(
            encode_subscribe_message(1, kTestTrackNamespace, "video", 1, DraftVersion::kDraft16));
        for (int i = 0; i < 4; ++i) {
            grouped_live_transport.reads[0].push_back({});
        }

        std::vector<LiveObject> objects = {
            LiveObject{.track_name = "video", .group_id = 0, .object_id = 0,
                       .payload = {'V', '0'}, .final_in_subgroup = locmaf},
            LiveObject{.track_name = "video", .group_id = 0, .object_id = 1,
                       .payload = {'V', '1'}, .final_in_subgroup = locmaf},
            LiveObject{.track_name = "video", .group_id = 1, .object_id = 0,
                       .payload = {'V', '2'}, .final_in_subgroup = locmaf},
        };
        std::size_t object_index = 0;
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "video", .packaging = locmaf
                ? openmoq::publisher::LivePackaging::kLocmaf : openmoq::publisher::LivePackaging::kRaw}},
            .next_object = [&]() -> std::optional<LiveObject> {
                if (object_index >= objects.size()) {
                    return std::nullopt;
                }
                return objects[object_index++];
            },
        };

        MoqtSession grouped_live_session(
            grouped_live_transport,
            std::string(kTestTrackNamespace),
            false,
            false,
            false,
            std::chrono::seconds(1));
        status = grouped_live_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected grouped live-object session connect to succeed");
        status = grouped_live_session.publish_live_objects(source, DraftVersion::kDraft16);
        ok &= expect(status.ok, "expected grouped live-object publish to succeed");

        std::vector<MockTransport::WriteEvent> media_writes;
        for (const auto& write : grouped_live_transport.writes) {
            if (write.stream_id != 0) {
                media_writes.push_back(write);
            }
        }
        ok &= expect(media_writes.size() == 5,
                     "expected two group streams with explicit FIN writes");
        if (media_writes.size() == 5) {
            ok &= expect(media_writes[0].stream_id == media_writes[1].stream_id &&
                             !media_writes[0].fin && !media_writes[1].fin,
                         "expected same-group live objects on one open subgroup stream");
            ok &= expect(media_writes[2].stream_id == media_writes[0].stream_id &&
                             media_writes[2].bytes.empty() && media_writes[2].fin,
                         "expected previous subgroup stream to finish at the group boundary");
            ok &= expect(media_writes[3].stream_id != media_writes[0].stream_id &&
                             !media_writes[3].fin,
                         "expected next group to open a new subgroup stream");
            ok &= expect(media_writes[4].stream_id == media_writes[3].stream_id &&
                             media_writes[4].bytes.empty() && media_writes[4].fin,
                         "expected final live subgroup stream to finish at end of source");
        }
    }

    {
        MockTransport dash_live_transport;
        dash_live_transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft16,
            .max_request_id = 16,
        }));
        dash_live_transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft16, 0));
        dash_live_transport.reads[0].push_back(
            encode_subscribe_message(
                1, kTestTrackNamespace, "catalog", 1, DraftVersion::kDraft16));
        dash_live_transport.reads[0].push_back({});
        dash_live_transport.reads[0].push_back(
            encode_subscribe_message(
                3, kTestTrackNamespace, "video0_vide_1", 1, DraftVersion::kDraft16));
        // Keep the mock control stream open while each queued source object is considered.
        for (int i = 0; i < 4; ++i) {
            dash_live_transport.reads[0].push_back({});
        }

        bool catalog_subscribe_read = false;
        bool media_subscribe_read = false;
        dash_live_transport.on_read = [&](MockTransport& transport, std::uint64_t stream_id) {
            if (stream_id == 0 && transport.read_count >= 3) {
                catalog_subscribe_read = true;
            }
            if (stream_id == 0 && transport.read_count >= 5) {
                media_subscribe_read = true;
            }
        };

        std::vector<LiveObject> objects = {
            LiveObject{.track_name = "catalog", .group_id = 0, .object_id = 0, .payload = {'C'}},
            LiveObject{.track_name = "video0_vide_1", .group_id = 0, .object_id = 0, .payload = {'V', '0'}},
            LiveObject{.track_name = "video1_vide_2", .group_id = 0, .object_id = 0, .payload = {'V', '1'}},
            LiveObject{.track_name = "video2_vide_3", .group_id = 0, .object_id = 0, .payload = {'V', '2'}},
        };
        std::size_t object_index = 0;
        bool consumed_before_subscribe = false;
        bool media_consumed_before_media_subscribe = false;
        LiveObjectSource source{
            .tracks = {
                LiveTrack{.track_name = "catalog"},
                LiveTrack{.track_name = "video0_vide_1"},
                LiveTrack{.track_name = "video1_vide_2"},
                LiveTrack{.track_name = "video2_vide_3"},
            },
            .next_object = [&]() -> std::optional<LiveObject> {
                consumed_before_subscribe = consumed_before_subscribe || !catalog_subscribe_read;
                media_consumed_before_media_subscribe =
                    media_consumed_before_media_subscribe || (object_index > 0 && !media_subscribe_read);
                if (object_index >= objects.size()) {
                    return std::nullopt;
                }
                return objects[object_index++];
            },
        };

        MoqtSession dash_live_session(
            dash_live_transport,
            std::string(kTestTrackNamespace),
            false,
            true,
            false,
            std::chrono::seconds(1));
        // Preannounce is opt-in; this case asserts the PUBLISH count it produces.
        dash_live_session.set_preannounce_tracks(true);
        status = dash_live_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected FFmpeg-style DASH session connect to succeed");
        status = dash_live_session.publish_live_objects(source, DraftVersion::kDraft16);
        ok &= expect(status.ok, "expected FFmpeg-style DASH publish to enter await-subscribe mode");
        ok &= expect(catalog_subscribe_read && media_subscribe_read && !consumed_before_subscribe,
                     "expected FFmpeg-style DASH media consumption to wait for SUBSCRIBE");
        ok &= expect(!media_consumed_before_media_subscribe,
                     "expected catalog-first subscription to preserve queued media until media SUBSCRIBE");
        ok &= expect(control_message_count(dash_live_transport, 0x1d) == 4,
                     "expected catalog plus three FFmpeg-style DASH tracks to be published");
        ok &= expect(control_message_count(dash_live_transport, 0x04) == 2,
                     "expected FFmpeg-style DASH subscriber to receive SUBSCRIBE_OK");
        ok &= expect(dash_live_session.publish_stats().objects_published == 2,
                     "expected catalog and subscribed FFmpeg-style DASH representation only");
    }

    {
        MockTransport live_draft18_transport;
        live_draft18_transport.reads[3].push_back(encode_draft18_setup_response());
        live_draft18_transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));

        MoqtSession live_draft18_session(
            live_draft18_transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        status = live_draft18_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected draft-18 live session connect to succeed");

        const auto live_bytes = make_live_init_mp4();
        std::string live_input_bytes(live_bytes.begin(), live_bytes.end());
        std::istringstream live_input(live_input_bytes);
        status = live_draft18_session.publish_live(live_input, DraftVersion::kDraft18, false);
        ok &= expect(status.ok, "expected draft-18 live publish namespace request stream to succeed");
        ok &= expect(live_draft18_transport.writes.size() >= 2 &&
                         live_draft18_transport.writes[1].stream_id == 0 &&
                         message_type(live_draft18_transport.writes[1].bytes) == 0x06,
                     "expected draft-18 live PUBLISH_NAMESPACE on a request stream");
        ok &= expect(control_message_count(live_draft18_transport, 0x1d) == 0,
                     "expected draft-18 live publish to avoid legacy control-stream PUBLISH");
    }

    {
        MockTransport live_draft18_subscribe_tracks_transport;
        live_draft18_subscribe_tracks_transport.reads[3].push_back(encode_draft18_setup_response());
        live_draft18_subscribe_tracks_transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        live_draft18_subscribe_tracks_transport.reads[1].push_back(
            encode_subscribe_tracks_message(91, kTestTrackNamespace));
        live_draft18_subscribe_tracks_transport.reads[4].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 2));
        live_draft18_subscribe_tracks_transport.reads[8].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 4));

        MoqtSession live_draft18_subscribe_tracks_session(
            live_draft18_subscribe_tracks_transport,
            std::string(kTestTrackNamespace),
            false,
            false,
            false,
            std::chrono::seconds(1));
        status = live_draft18_subscribe_tracks_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected draft-18 live SUBSCRIBE_TRACKS session connect to succeed");

        const auto live_bytes = make_live_init_mp4();
        std::string live_input_bytes(live_bytes.begin(), live_bytes.end());
        std::istringstream live_input(live_input_bytes);
        status = live_draft18_subscribe_tracks_session.publish_live(live_input, DraftVersion::kDraft18, false);
        ok &= expect(status.ok, "expected draft-18 live SUBSCRIBE_TRACKS publish to succeed");

        bool saw_subscribe_tracks_ok = false;
        bool saw_catalog_publish = false;
        bool saw_media_publish = false;
        for (const auto& write : live_draft18_subscribe_tracks_transport.writes) {
            if (write.stream_id == 1 && message_type(write.bytes) == 0x07) {
                saw_subscribe_tracks_ok = true;
            }
            if (write.stream_id == 4 && message_type(write.bytes) == 0x1d) {
                saw_catalog_publish = true;
            }
            if (write.stream_id == 8 && message_type(write.bytes) == 0x1d) {
                saw_media_publish = true;
            }
        }
        ok &= expect(saw_subscribe_tracks_ok, "expected live SUBSCRIBE_TRACKS response stream REQUEST_OK");
        ok &= expect(saw_catalog_publish && saw_media_publish,
                     "expected live SUBSCRIBE_TRACKS to PUBLISH catalog and media tracks");
    }

    {
        // Forward mode (--forward 1) on a control-stream draft: draft-16 section
        // 9.13 makes "objects immediately, possibly before PUBLISH_OK" the
        // FORWARD=1 semantics of a PUBLISH, so the media track must be
        // PUBLISHed before its first object is pushed -- otherwise the relay
        // receives data for an alias nothing has established.
        MockTransport forward_transport;
        forward_transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft16,
            .max_request_id = 8,
        }));
        forward_transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft16, 0));

        MoqtSession forward_session(
            forward_transport, std::string(kTestTrackNamespace), true, false, false, std::chrono::seconds(1));
        status = forward_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected forward-mode draft-16 session connect to succeed");

        const auto forward_bytes = concat({make_live_init_mp4(), make_live_media_fragment(0, 0xAB)});
        std::string forward_input_bytes(forward_bytes.begin(), forward_bytes.end());
        std::istringstream forward_input(forward_input_bytes);
        status = forward_session.publish_live(forward_input, DraftVersion::kDraft16, true);
        ok &= expect(status.ok, "expected forward-mode draft-16 live publish to succeed");
        ok &= expect(control_message_count(forward_transport, 0x1d) == 1,
                     "expected forward mode to PUBLISH the media track on the control stream");
        ok &= expect(forward_session.publish_stats().objects_published >= 1,
                     "expected forward mode to push the media fragment");

        std::optional<std::size_t> first_publish;
        std::optional<std::size_t> first_data;
        for (std::size_t i = 0; i < forward_transport.writes.size(); ++i) {
            const auto& write = forward_transport.writes[i];
            if (!first_publish && write.stream_id == 0 && message_type(write.bytes) == 0x1d) {
                first_publish = i;
            }
            if (!first_data && is_data_stream_write(write)) {
                first_data = i;
            }
        }
        ok &= expect(first_publish && first_data && *first_publish < *first_data,
                     "expected forward-mode PUBLISH to be written before the first data stream");
    }

    {
        // draft-16 sections 5.1 and 9.11: a PUBLISH-initiated subscription has a
        // Forward State. PUBLISH_OK with FORWARD=0 means "send nothing yet", and
        // the subscriber later flips it with a REQUEST_UPDATE whose Existing
        // Request ID is the PUBLISH request id. The live path used to know only
        // SUBSCRIBE request ids and closed the session with PROTOCOL_VIOLATION on
        // that update (red5-moq-relay answers PUBLISH_OK forward=0 while no viewer
        // is attached and sends REQUEST_UPDATE forward=1 when the first arrives).
        MockTransport paused_transport;
        paused_transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft16,
            .max_request_id = 8,
        }));
        paused_transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft16, 0));
        paused_transport.reads[0].push_back(encode_publish_ok_message(DraftVersion::kDraft16, 2, 0));

        MoqtSession paused_session(
            paused_transport, std::string(kTestTrackNamespace), true, false, false, std::chrono::seconds(1));
        status = paused_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected paused-publish draft-16 session connect to succeed");

        const auto paused_bytes = concat({make_live_init_mp4(), make_live_media_fragment(0, 0xAB)});
        std::string paused_input_bytes(paused_bytes.begin(), paused_bytes.end());
        std::istringstream paused_input(paused_input_bytes);
        status = paused_session.publish_live(paused_input, DraftVersion::kDraft16, true);
        ok &= expect(status.ok, "expected PUBLISH_OK forward=0 to be accepted, not treated as an error");
        ok &= expect(paused_session.publish_stats().objects_published == 0,
                     "expected Forward State 0 from PUBLISH_OK to hold every object back");
        ok &= expect(std::none_of(paused_transport.writes.begin(), paused_transport.writes.end(),
                                  [](const auto& write) { return is_data_stream_write(write); }),
                     "expected no data stream while the PUBLISH subscription is at Forward State 0");
    }

    {
        MockTransport resumed_transport;
        resumed_transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft16,
            .max_request_id = 8,
        }));
        resumed_transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft16, 0));
        std::vector<std::uint8_t> resume_control = encode_publish_ok_message(DraftVersion::kDraft16, 2, 0);
        // REQUEST_UPDATE{request_id=1, existing_request_id=2, FORWARD=1}
        append_bytes(resume_control, encode_request_update_message(DraftVersion::kDraft16, 1, 1, 0x10, 2));
        resumed_transport.reads[0].push_back(std::move(resume_control));

        MoqtSession resumed_session(
            resumed_transport, std::string(kTestTrackNamespace), true, false, false, std::chrono::seconds(1));
        status = resumed_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected resumed-publish draft-16 session connect to succeed");

        const auto resumed_bytes = concat({make_live_init_mp4(), make_live_media_fragment(0, 0xAB)});
        std::string resumed_input_bytes(resumed_bytes.begin(), resumed_bytes.end());
        std::istringstream resumed_input(resumed_input_bytes);
        status = resumed_session.publish_live(resumed_input, DraftVersion::kDraft16, true);
        ok &= expect(status.ok,
                     "expected a REQUEST_UPDATE naming the PUBLISH request id to be applied, "
                     "not rejected as an invalid existing subscription");
        ok &= expect(resumed_session.publish_stats().objects_published >= 1,
                     "expected REQUEST_UPDATE forward=1 to resume the PUBLISHed track");

        std::optional<std::size_t> request_ok;
        std::optional<std::size_t> first_data;
        std::size_t request_ok_count = 0;
        for (std::size_t i = 0; i < resumed_transport.writes.size(); ++i) {
            const auto& write = resumed_transport.writes[i];
            if (write.stream_id == 0 && message_type(write.bytes) == 0x07) {
                ++request_ok_count;
                if (!request_ok) {
                    request_ok = i;
                }
            }
            if (!first_data && is_data_stream_write(write)) {
                first_data = i;
            }
        }
        ok &= expect(request_ok_count == 1,
                     "expected exactly one REQUEST_OK in reply to the REQUEST_UPDATE (draft-16 section 9.11)");
        ok &= expect(request_ok && resumed_transport.writes[*request_ok].bytes.size() >= 4 &&
                         resumed_transport.writes[*request_ok].bytes[3] == 0x01,
                     "expected the REQUEST_OK to carry the REQUEST_UPDATE's request id (1)");
        ok &= expect(request_ok && first_data && *request_ok < *first_data,
                     "expected the REQUEST_OK before the first object of the resumed track");
    }

    {
        MockTransport unknown_transport;
        unknown_transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft16,
            .max_request_id = 8,
        }));
        unknown_transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft16, 0));
        std::vector<std::uint8_t> unknown_control = encode_publish_ok_message(DraftVersion::kDraft16, 2, 0);
        // Existing Request ID 9 names nothing this session ever requested.
        append_bytes(unknown_control, encode_request_update_message(DraftVersion::kDraft16, 1, 1, 0x10, 9));
        unknown_transport.reads[0].push_back(std::move(unknown_control));

        MoqtSession unknown_session(
            unknown_transport, std::string(kTestTrackNamespace), true, false, false, std::chrono::seconds(1));
        status = unknown_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected unknown-existing-id draft-16 session connect to succeed");

        const auto unknown_bytes = concat({make_live_init_mp4(), make_live_media_fragment(0, 0xAB)});
        std::string unknown_input_bytes(unknown_bytes.begin(), unknown_bytes.end());
        std::istringstream unknown_input(unknown_input_bytes);
        status = unknown_session.publish_live(unknown_input, DraftVersion::kDraft16, true);
        ok &= expect(!status.ok && unknown_transport.last_close_code == 0x03,
                     "expected a REQUEST_UPDATE with an unknown Existing Request ID to still close "
                     "the session with PROTOCOL_VIOLATION (draft-16 section 9.11)");
    }

    {
        // Forward mode on a request-stream draft: each media track is PUBLISHed
        // on its own request stream before any object is pushed. The catalog is
        // not preannounced -- it stays SUBSCRIBE-driven, as on draft-14/16.
        MockTransport forward_draft18_transport;
        forward_draft18_transport.reads[3].push_back(encode_draft18_setup_response());
        forward_draft18_transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        forward_draft18_transport.reads[4].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft18, 2));

        MoqtSession forward_draft18_session(
            forward_draft18_transport, std::string(kTestTrackNamespace), true, false, false, std::chrono::seconds(1));
        status = forward_draft18_session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected forward-mode draft-18 session connect to succeed");

        const auto forward_bytes = concat({make_live_init_mp4(), make_live_media_fragment(0, 0xCD)});
        std::string forward_input_bytes(forward_bytes.begin(), forward_bytes.end());
        std::istringstream forward_input(forward_input_bytes);
        status = forward_draft18_session.publish_live(forward_input, DraftVersion::kDraft18, true);
        ok &= expect(status.ok, "expected forward-mode draft-18 live publish to succeed");
        ok &= expect(control_message_count(forward_draft18_transport, 0x1d) == 0,
                     "expected forward-mode draft-18 to keep PUBLISH off the control stream");

        std::optional<std::size_t> media_publish;
        std::optional<std::size_t> first_data;
        std::size_t request_stream_publishes = 0;
        for (std::size_t i = 0; i < forward_draft18_transport.writes.size(); ++i) {
            const auto& write = forward_draft18_transport.writes[i];
            if (write.stream_id != 0 && (write.stream_id & 0x3ULL) == 0 && message_type(write.bytes) == 0x1d) {
                ++request_stream_publishes;
                if (!media_publish && write.stream_id == 4) {
                    media_publish = i;
                }
            }
            if (!first_data && is_data_stream_write(write)) {
                first_data = i;
            }
        }
        ok &= expect(request_stream_publishes == 1 && media_publish,
                     "expected forward-mode draft-18 to PUBLISH only the media track, on the first request stream");
        ok &= expect(media_publish && first_data && *media_publish < *first_data,
                     "expected forward-mode draft-18 PUBLISH before the first data stream");
        ok &= expect(forward_draft18_session.publish_stats().objects_published >= 1,
                     "expected forward-mode draft-18 to push the media fragment");
    }

    {
        MockTransport transport;
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(
            encode_publish_namespace_ok_message(DraftVersion::kDraft18, 0));
        std::vector<std::uint8_t> publish_response =
            encode_publish_ok_message(DraftVersion::kDraft18, 2, 1);
        append_bytes(publish_response, encode_request_update_message(
            DraftVersion::kDraft18, 1, 7, 0x20));
        transport.reads[4].push_back(std::move(publish_response));

        MoqtSession session(transport,
                            std::string(kTestTrackNamespace),
                            true,
                            false,
                            false,
                            std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected stdin retained-PUBLISH-update session connect to succeed");
        const auto live_bytes = concat(
            {make_live_init_mp4(), make_live_media_fragment(0, 0xCE)});
        std::string input_bytes(live_bytes.begin(), live_bytes.end());
        std::istringstream input(input_bytes);
        status = session.publish_live(
            input, DraftVersion::kDraft18, true);
        const auto media_attempt = std::find_if(
            transport.object_write_attempts.begin(),
            transport.object_write_attempts.end(),
            [](const MockTransport::ObjectWriteEvent& attempt) {
                return !attempt.bytes.empty() && attempt.bytes.back() == 0xCE;
            });
        const auto expected_ok =
            openmoq::publisher::transport::encode_request_ok_message(
                DraftVersion::kDraft18, 1);
        ok &= expect(status.ok &&
                         media_attempt != transport.object_write_attempts.end() &&
                         media_attempt->options.transport_priority ==
                             openmoq::publisher::transport::
                                 priority_scheduler_internal::
                                     object_transport_priority_for_testing(
                                         7, 128) &&
                         std::count_if(
                             transport.writes.begin(),
                             transport.writes.end(),
                             [&](const MockTransport::WriteEvent& write) {
                                 return write.stream_id == 4 &&
                                        write.bytes == expected_ok;
                             }) == 1,
                     "expected stdin draft-18 to retain, apply, and acknowledge REQUEST_UPDATE bytes trailing PUBLISH_OK");
    }

    {
        // Regression: draft-16 SUBSCRIBE wire bytes captured from the Akamai
        // test relay. Namespace=["moqxr"], track="catalog", one parameter:
        // SUBSCRIPTION_FILTER (0x21) with filter type Largest Object (0x02).
        const std::vector<std::uint8_t> akamai_subscribe = {
            0x03, 0x00, 0x14, 0x01, 0x01, 0x05, 0x6d, 0x6f, 0x71, 0x78, 0x72,
            0x07, 0x63, 0x61, 0x74, 0x61, 0x6c, 0x6f, 0x67, 0x01, 0x21, 0x01, 0x02,
        };
        SubscribeMessage draft16_msg;
        ok &= expect(openmoq::publisher::transport::decode_subscribe_message(
                         akamai_subscribe, DraftVersion::kDraft16, draft16_msg),
                     "expected draft-16 SUBSCRIBE from Akamai relay to decode");
        ok &= expect(draft16_msg.request_id == 1, "expected request_id=1");
        ok &= expect(draft16_msg.track_namespace.size() == 1 &&
                         draft16_msg.track_namespace.front() == "moqxr",
                     "expected namespace [\"moqxr\"]");
        ok &= expect(draft16_msg.track_name == "catalog", "expected track_name=catalog");
        ok &= expect(draft16_msg.filter_type == 0x02, "expected filter_type=Largest Object (0x02)");
        ok &= expect(draft16_msg.subscriber_priority == 128, "expected default subscriber_priority=128");
        ok &= expect(draft16_msg.forward == 1, "expected default forward=1");

        // And confirm that parsing the same bytes as draft-14 still fails, so
        // nothing is silently cross-wired.
        SubscribeMessage draft14_msg;
        ok &= expect(!openmoq::publisher::transport::decode_subscribe_message(
                         akamai_subscribe, DraftVersion::kDraft14, draft14_msg),
                     "expected draft-14 decoder to reject draft-16 SUBSCRIBE bytes");

        // Spec §9.2: unknown Message Parameter MUST cause PROTOCOL_VIOLATION.
        // Parameter type 0x40 is not defined for SUBSCRIBE in draft-16 — the
        // decoder should reject it rather than silently skip. Built by
        // replacing the SUBSCRIPTION_FILTER parameter with an unknown even
        // parameter (0x40) with a varint value.
        const std::vector<std::uint8_t> unknown_param_subscribe = {
            0x03, 0x00, 0x14, 0x01, 0x01, 0x05, 0x6d, 0x6f, 0x71, 0x78, 0x72,
            0x07, 0x63, 0x61, 0x74, 0x61, 0x6c, 0x6f, 0x67, 0x01, 0x40, 0x40, 0x00,
        };
        SubscribeMessage unknown_msg;
        ok &= expect(!openmoq::publisher::transport::decode_subscribe_message(
                         unknown_param_subscribe, DraftVersion::kDraft16, unknown_msg),
                     "expected unknown draft-16 Message Parameter to be rejected");

        // Spec §9.2.2.4: GROUP_ORDER=0 is not a legal wire value.
        // Message: same namespace/track, 1 parameter: GROUP_ORDER (0x22) with
        // value 0. Length: req(1)+tuple(1)+"moqxr"(6)+"catalog"(8)+nparams(1)+
        // delta(1)+value(1) = 19 = 0x13.
        const std::vector<std::uint8_t> group_order_zero_subscribe = {
            0x03, 0x00, 0x13, 0x01, 0x01, 0x05, 0x6d, 0x6f, 0x71, 0x78, 0x72,
            0x07, 0x63, 0x61, 0x74, 0x61, 0x6c, 0x6f, 0x67, 0x01, 0x22, 0x00,
        };
        SubscribeMessage group_order_zero_msg;
        ok &= expect(!openmoq::publisher::transport::decode_subscribe_message(
                         group_order_zero_subscribe, DraftVersion::kDraft16, group_order_zero_msg),
                     "expected GROUP_ORDER=0 wire value to be rejected");

        // Spec §9.2.2.2: DELIVERY_TIMEOUT=0 is not a legal wire value.
        // Message: same namespace/track, 1 parameter: DELIVERY_TIMEOUT (0x02)
        // with value 0. Length: req(1)+tuple(1)+"moqxr"(6)+"catalog"(8)+
        // nparams(1)+delta(1)+value(1) = 19 = 0x13.
        const std::vector<std::uint8_t> delivery_timeout_zero_subscribe = {
            0x03, 0x00, 0x13, 0x01, 0x01, 0x05, 0x6d, 0x6f, 0x71, 0x78, 0x72,
            0x07, 0x63, 0x61, 0x74, 0x61, 0x6c, 0x6f, 0x67, 0x01, 0x02, 0x00,
        };
        SubscribeMessage delivery_timeout_zero_msg;
        ok &= expect(!openmoq::publisher::transport::decode_subscribe_message(
                         delivery_timeout_zero_subscribe, DraftVersion::kDraft16, delivery_timeout_zero_msg),
                     "expected DELIVERY_TIMEOUT=0 wire value to be rejected");
    }

    {
        // Spec §2.2: objects from the same subgroup MUST NOT be sent on
        // different streams. Serve a plan where vide_1 carries three objects
        // in group 0, subgroup 0 and verify the publisher opens a single
        // unidirectional stream and appends the objects onto it with
        // delta-encoded Object IDs.
        MockTransport transport;
        transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft14,
            .max_request_id = 8,
        }));
        transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft14, 0));
        transport.reads[0].push_back(encode_subscribe_message(1, kTestTrackNamespace, "vide_1", 0));
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        status = session.connect(endpoint, tls);
        ok &= expect(status.ok, "expected multi-object-subgroup session connect to succeed");
        status = session.publish(make_multi_object_subgroup_plan());
        ok &= expect(status.ok, "expected multi-object-subgroup publish to succeed");

        // Extract the unidirectional-stream writes (stream_id >= 2 for client
        // uni, and the writes are ordered in open-sequence). There should be
        // exactly three writes on the same stream_id.
        std::vector<std::size_t> vide_1_stream_writes;
        std::uint64_t first_uni_stream_id = std::numeric_limits<std::uint64_t>::max();
        for (std::size_t index = 0; index < transport.writes.size(); ++index) {
            const auto& write = transport.writes[index];
            if (write.stream_id == 0) {
                continue;  // control stream
            }
            if (first_uni_stream_id == std::numeric_limits<std::uint64_t>::max()) {
                first_uni_stream_id = write.stream_id;
            }
            if (write.stream_id == first_uni_stream_id) {
                vide_1_stream_writes.push_back(index);
            }
        }

        ok &= expect(vide_1_stream_writes.size() == 3,
                     "expected three writes on the single vide_1 subgroup stream");

        if (vide_1_stream_writes.size() == 3) {
            ok &= expect(!transport.writes[vide_1_stream_writes[0]].fin,
                         "expected first write to not FIN the subgroup stream");
            ok &= expect(!transport.writes[vide_1_stream_writes[1]].fin,
                         "expected second write to not FIN the subgroup stream");
            ok &= expect(transport.writes[vide_1_stream_writes[2]].fin,
                         "expected final write to FIN the subgroup stream");

            // First write: draft-14 subgroup header (type=0x18 end-of-group set, mode=0) +
            // first object {Object ID Delta=0, payload_len=2, payload="V0"}.
            const auto& w0 = transport.writes[vide_1_stream_writes[0]].bytes;
            ok &= expect(!w0.empty() && w0.front() == 0x18,
                         "expected first write to begin with draft-14 subgroup header | END_OF_GROUP");

            // Second and third writes: no header, just {Object ID Delta, payload_len, payload}.
            // Delta for sequential object IDs 0 -> 1 -> 2 is 0 each time.
            const auto& w1 = transport.writes[vide_1_stream_writes[1]].bytes;
            ok &= expect(w1 == std::vector<std::uint8_t>{0x00, 0x02, 'V', '1'},
                         "expected second write to be Object ID Delta=0, payload_len=2, 'V1'");
            const auto& w2 = transport.writes[vide_1_stream_writes[2]].bytes;
            ok &= expect(w2 == std::vector<std::uint8_t>{0x00, 0x02, 'V', '2'},
                         "expected third write to be Object ID Delta=0, payload_len=2, 'V2'");
        }

        // PUBLISH_DONE stream_count should be 1 (one subgroup stream opened),
        // not 3 (one per object). Per spec §9.14 the stream_count field counts
        // data streams, not objects.
        std::optional<std::vector<std::uint8_t>> publish_done_bytes;
        for (const auto& write : transport.writes) {
            if (!write.bytes.empty() && write.bytes.front() == 0x0b) {
                publish_done_bytes = write.bytes;
                break;
            }
        }
        ok &= expect(publish_done_bytes.has_value(), "expected PUBLISH_DONE to be sent");
        if (publish_done_bytes.has_value()) {
            // PUBLISH_DONE payload: type(0x0b) + len(uint16 BE) +
            // request_id(i) + status(i=0x02 Track_Ended) + stream_count(i) +
            // reason_len(i=0). For request_id=1 and stream_count=1 the full
            // bytes are [0x0b, 0x00, 0x04, 0x01, 0x02, 0x01, 0x00].
            const std::vector<std::uint8_t> expected = {0x0b, 0x00, 0x04, 0x01, 0x02, 0x01, 0x00};
            ok &= expect(*publish_done_bytes == expected,
                         "expected PUBLISH_DONE.stream_count = 1 for a single-subgroup delivery");
        }
    }

    {
        MockTransport transport;
        transport.state_ = ConnectionState::kConnected;
        const TransportStatus rst = transport.reset_stream(42, 0);
        ok &= expect(rst.ok, "mock reset_stream should succeed");
        ok &= expect(transport.reset_calls.size() == 1, "expected one reset_stream call");
        ok &= expect(transport.reset_calls[0].first == 42, "expected stream_id 42");
        ok &= expect(transport.reset_calls[0].second == 0, "expected error_code 0");
    }

    {
        // Stop-hang regression: close() from another thread must make a running
        // publish_live_objects loop return promptly. Against pre-fix code this
        // hangs forever; the future wait_for bounds the failure.
        // auto_forward=true drives objects without needing a subscriber. The
        // draft-14 setup writes PUBLISH_NAMESPACE then collects 1 namespace ack,
        // so queue server setup + namespace_ok. After that, with no further
        // queued reads, the mock returns a benign "timed out" for stream 0, so
        // the loop reaches next_object() every iteration and spins endlessly;
        // only a stop (close) can end it.
        MockTransport transport;
        transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft14,
            .max_request_id = 8,
        }));
        transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft14, 0));
        MoqtSession session(transport, std::string(kTestTrackNamespace),
                            /*auto_forward=*/true, /*publish_catalog=*/false,
                            /*paced=*/false, std::chrono::seconds(1));

        auto connect_status = session.connect(endpoint, tls);
        ok &= expect(connect_status.ok, "expected stop-cancel session connect to succeed");

        LiveObjectSource source;
        source.tracks = {LiveTrack{.track_name = "events"}};
        std::atomic<int> object_calls{0};
        source.next_object = [&object_calls]() -> std::optional<LiveObject> {
            // Endless objects so the loop never reaches natural EOF; only a
            // stop (close) can end it.
            const int n = object_calls.fetch_add(1);
            return LiveObject{.track_name = "events", .group_id = 1,
                              .object_id = static_cast<std::size_t>(n),
                              .payload = {'O', 'K'}};
        };

        std::promise<TransportStatus> result_promise;
        auto result_future = result_promise.get_future();
        std::thread worker([&]() {
            result_promise.set_value(session.publish_live_objects(source, DraftVersion::kDraft14));
        });
        // Let the loop spin a few iterations, then cancel from this thread.
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        session.close(0);

        const auto wait_status = result_future.wait_for(std::chrono::seconds(3));
        ok &= expect(wait_status == std::future_status::ready,
                     "expected publish_live_objects to return within 3s after close()");
        if (wait_status == std::future_status::ready) {
            worker.join();
            ok &= expect(object_calls.load() > 0,
                         "expected the loop to actually serve objects before stop");
            ok &= expect(result_future.get().ok,
                         "expected stop-initiated publish_live_objects to return success");
        } else {
            worker.detach();  // broken build: leak rather than hang the whole suite
        }
    }

    {
        // Flush fallback: if post-stop flush writes block, publish_live_objects
        // must still return promptly. close() tears down the transport, which
        // makes the blocked write fail; the stop-swallow path returns success.
        MockTransport transport;
        transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft14,
            .max_request_id = 8,
        }));
        transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft14, 0));
        MoqtSession session(transport, std::string(kTestTrackNamespace),
                            /*auto_forward=*/true, /*publish_catalog=*/false,
                            /*paced=*/false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected flush-fallback session connect to succeed");

        LiveObjectSource source;
        source.tracks = {LiveTrack{.track_name = "events"}};
        std::atomic<int> object_calls{0};
        source.next_object = [&object_calls]() -> std::optional<LiveObject> {
            const int n = object_calls.fetch_add(1);
            return LiveObject{.track_name = "events", .group_id = 1,
                              .object_id = static_cast<std::size_t>(n),
                              .payload = {'O', 'K'}};
        };

        std::promise<TransportStatus> result_promise;
        auto result_future = result_promise.get_future();
        std::thread worker([&]() {
            result_promise.set_value(session.publish_live_objects(source, DraftVersion::kDraft14));
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        transport.block_writes.store(true);  // any flush write now blocks
        session.close(0);                     // tears down transport -> unblocks via failure

        const auto wait_status = result_future.wait_for(std::chrono::seconds(4));
        ok &= expect(wait_status == std::future_status::ready,
                     "expected publish_live_objects to return promptly despite blocked flush");
        transport.release_writes.store(true);  // belt-and-suspenders unblock
        if (wait_status == std::future_status::ready) {
            worker.join();
            ok &= expect(result_future.get().ok,
                         "expected stop with blocked flush to still return success");
        } else {
            worker.detach();
        }
    }

    {
        // Graceful flush: with a healthy transport, a stop still returns success
        // and the loop served at least one object.
        MockTransport transport;
        transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft14,
            .max_request_id = 8,
        }));
        transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft14, 0));
        MoqtSession session(transport, std::string(kTestTrackNamespace),
                            /*auto_forward=*/true, /*publish_catalog=*/false,
                            /*paced=*/false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected graceful-flush session connect to succeed");

        LiveObjectSource source;
        source.tracks = {LiveTrack{.track_name = "events"}};
        std::atomic<int> object_calls{0};
        source.next_object = [&object_calls]() -> std::optional<LiveObject> {
            const int n = object_calls.fetch_add(1);
            return LiveObject{.track_name = "events", .group_id = 1,
                              .object_id = static_cast<std::size_t>(n),
                              .payload = {'O', 'K'}};
        };

        std::promise<TransportStatus> result_promise;
        auto result_future = result_promise.get_future();
        std::thread worker([&]() {
            result_promise.set_value(session.publish_live_objects(source, DraftVersion::kDraft14));
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        session.close(0);
        const auto wait_status = result_future.wait_for(std::chrono::seconds(3));
        ok &= expect(wait_status == std::future_status::ready,
                     "expected graceful-flush publish to return after close()");
        if (wait_status == std::future_status::ready) {
            worker.join();
            ok &= expect(result_future.get().ok, "expected graceful-flush return success");
            ok &= expect(object_calls.load() > 0,
                         "expected graceful flush after serving objects");
        } else {
            worker.detach();
        }
    }

    {
        // No false positive: a transport error WITHOUT a stop request must still
        // return failure. next_object returns an object for an unknown track,
        // which the loop rejects with failure at runtime; close() is never called.
        MockTransport transport;
        transport.reads[0].push_back(encode_server_setup_message({
            .draft = DraftVersion::kDraft14,
            .max_request_id = 8,
        }));
        transport.reads[0].push_back(encode_publish_namespace_ok_message(DraftVersion::kDraft14, 0));
        MoqtSession session(transport, std::string(kTestTrackNamespace),
                            /*auto_forward=*/true, /*publish_catalog=*/false,
                            /*paced=*/false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok,
                     "expected no-false-positive session connect to succeed");

        LiveObjectSource source;
        source.tracks = {LiveTrack{.track_name = "events"}};
        source.next_object = []() -> std::optional<LiveObject> {
            return LiveObject{.track_name = "not_a_declared_track", .group_id = 1,
                              .object_id = 0, .payload = {'X'}};
        };

        const TransportStatus result = session.publish_live_objects(source, DraftVersion::kDraft14);
        ok &= expect(!result.ok,
                     "expected an unknown-track error without stop to return failure");
    }

    ok &= test_live_stdin_initial_group_id(endpoint, tls);
    ok &= test_live_stdin_catalog_framerate_from_fragments(endpoint, tls);
    ok &= test_live_stdin_loc_audio_group_frames(endpoint, tls);
    ok &= test_live_stdin_loc_audio_group_fill_skipped(endpoint, tls);
    ok &= test_live_srt_object_ends_subgroup();
    ok &= test_publish_request_stream_stop_sending_ends_subscription(endpoint, tls);
    ok &= test_paused_preannounce(endpoint, tls, source_bytes);
    ok &= test_draft18_resubscribe_after_subscription_ends(endpoint, tls);
    ok &= test_paused_preannounce_live(endpoint, tls);
    ok &= test_publish_ok_range_filter_survives_forward_update(endpoint, tls);
    ok &= test_peer_publish_namespace_on_live_paths(endpoint, tls);
    ok &= test_live_stdin_video_alt_group(endpoint, tls);
    ok &= test_publisher_priorities_live_objects(endpoint, tls);
    ok &= test_publisher_priorities_live_stdin(endpoint, tls);
    ok &= test_loc_decoder_config_track_property(endpoint, tls);
    ok &= test_live_stdin_groups_per_video_track(endpoint, tls);
    ok &= test_live_stdin_resubscribe_after_stop_sending(endpoint, tls);
    ok &= test_live_stdin_stop_sending_cancels_subgroups(endpoint, tls);

    // A live publisher ends a subscription when the subscriber ends it, with
    // UNSUBSCRIBE on draft 16 and STOP_SENDING or RESET_STREAM on the draft 18
    // request stream, and serves a later SUBSCRIBE for the same track. Each
    // case subscribes, lets Objects flow, ends the subscription, lets the loop
    // run idle, then subscribes again. It expects no subgroup stream while the
    // track has no subscription, a SUBSCRIBE_OK for the new request, and
    // Objects after it.
    {
        constexpr std::size_t kLastGroup = 30;
        constexpr std::size_t kUnsubscribeAfterGroup = 2;
        constexpr std::size_t kIdleControlReads = 6;
        enum class EndBy { kUnsubscribe, kStopSending, kResetStream };
        for (const auto end_by : {EndBy::kUnsubscribe, EndBy::kStopSending, EndBy::kResetStream}) {
            const bool d18 = end_by != EndBy::kUnsubscribe;
            const DraftVersion draft = d18 ? DraftVersion::kDraft18 : DraftVersion::kDraft16;
            const std::string label = std::string("live resubscribe ") +
                                      (!d18 ? "draft-16"
                                       : end_by == EndBy::kStopSending ? "draft-18 STOP_SENDING"
                                                                        : "draft-18 RESET_STREAM");
            const std::uint64_t first_request = d18 ? 91 : 1;
            const std::uint64_t second_request = d18 ? 95 : 3;
            const std::uint64_t first_stream = d18 ? 1 : 0;
            const std::uint64_t second_stream = d18 ? 5 : 0;
            const std::uint64_t control_stream = d18 ? 3 : 0;

            MockTransport transport;
            if (d18) {
                transport.reads[3].push_back(encode_draft18_setup_response());
                transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
                transport.keep_open_streams = {1, 3, 5};
            } else {
                queue_draft16_scheduling_prefix(transport);
                transport.keep_open_streams = {0};
            }
            transport.reads[first_stream].push_back(encode_subscribe_message(
                first_request, kTestTrackNamespace, "video", 1, draft));

            bool unsubscribed = false;
            bool resubscribed = false;
            std::size_t idle_reads = 0;
            std::size_t opens_at_unsubscribe = 0;
            std::size_t opens_at_resubscribe = 0;
            std::size_t writes_at_resubscribe = 0;
            // The relay ends the first subscription once group 2 is accepted.
            transport.on_try_write_object =
                [&](MockTransport& current, const MockTransport::ObjectWriteEvent& event) {
                    if (!unsubscribed && !event.bytes.empty() &&
                        event.bytes.back() == static_cast<std::uint8_t>('@' + kUnsubscribeAfterGroup)) {
                        unsubscribed = true;
                        opens_at_unsubscribe = current.opens.size();
                        if (end_by == EndBy::kStopSending) {
                            // What picoquic reports for STOP_SENDING on any stream.
                            current.peer_stopped_media_streams.insert(first_stream);
                        } else if (end_by == EndBy::kResetStream) {
                            current.peer_reset_errors.emplace(first_stream, 0x1);
                        } else {
                            current.reads[0].push_back(encode_unsubscribe_message(draft, first_request));
                        }
                    }
                    return ObjectWriteResult{ObjectWriteDisposition::kAccepted, {}};
                };
            // After a few more control polls, the relay subscribes again.
            transport.on_read = [&](MockTransport& current, std::uint64_t stream_id) {
                if (!unsubscribed || resubscribed || stream_id != control_stream) {
                    return;
                }
                if (++idle_reads < kIdleControlReads) {
                    return;
                }
                resubscribed = true;
                opens_at_resubscribe = current.opens.size();
                writes_at_resubscribe = current.writes.size();
                current.reads[second_stream].push_back(encode_subscribe_message(
                    second_request, kTestTrackNamespace, "video", 1, draft));
            };

            std::size_t next_group = 1;
            LiveObjectSource source{
                .tracks = {LiveTrack{.track_name = "video"}},
                .next_object = [&]() -> std::optional<LiveObject> {
                    if (next_group > kLastGroup) {
                        return std::nullopt;
                    }
                    const std::size_t group = next_group++;
                    return LiveObject{.track_name = "video", .group_id = group, .subgroup_id = 0,
                                      .object_id = 0,
                                      .payload = {static_cast<std::uint8_t>('@' + group)},
                                      .subgroup_contains_group_largest = true,
                                      .final_in_subgroup = true};
                },
                // A live source: no Object yet is not the end of the stream.
                .is_finished = [&]() { return next_group > kLastGroup; },
            };

            MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false,
                                std::chrono::seconds(5));
            ok &= expect(session.connect(endpoint, tls).ok, "expected " + label + " connect to succeed");
            status = session.publish_live_objects(source, draft);
            ok &= expect(status.ok, "expected " + label + " publish to succeed: " + status.message);
            ok &= expect(unsubscribed && resubscribed,
                         "expected " + label + " to reach the unsubscribe and the new SUBSCRIBE");

            // 1. No subgroup stream while the track has no subscription.
            const std::size_t opens_while_unsubscribed = opens_at_resubscribe - opens_at_unsubscribe;
            ok &= expect(opens_while_unsubscribed == 0,
                         "expected " + label + " to open no subgroup stream after the subscription ended; opened " +
                             std::to_string(opens_while_unsubscribed));

            // 2. SUBSCRIBE_OK for the new request, on its response stream, with
            // or without LARGEST_OBJECT (group 0 here).
            const auto is_subscribe_ok = [&](const std::vector<std::uint8_t>& bytes) {
                for (std::size_t group = 0; group <= kLastGroup; ++group) {
                    if (bytes == openmoq::publisher::transport::encode_subscribe_ok_message(
                                     draft, second_request, 0, group, 0, group != 0)) {
                        return true;
                    }
                }
                return false;
            };
            bool answered_ok = false;
            std::optional<std::uint64_t> request_error;
            for (std::size_t index = writes_at_resubscribe; index < transport.writes.size(); ++index) {
                const auto& write = transport.writes[index];
                if (write.stream_id != second_stream) {
                    continue;
                }
                answered_ok = answered_ok || is_subscribe_ok(write.bytes);
                openmoq::publisher::transport::RequestError error;
                if (d18 && message_type(write.bytes) == 0x05 &&
                    openmoq::publisher::transport::decode_request_error(write.bytes, draft, error)) {
                    request_error = error.error_code;
                }
            }
            ok &= expect(answered_ok,
                         "expected " + label + " to answer the new SUBSCRIBE with SUBSCRIBE_OK" +
                             (request_error ? "; got REQUEST_ERROR code " + std::to_string(*request_error) : ""));

            // 3. Objects resume after the new SUBSCRIBE.
            std::size_t objects_after = 0;
            for (std::size_t index = writes_at_resubscribe; index < transport.writes.size(); ++index) {
                const auto& write = transport.writes[index];
                if ((write.stream_id & 0x3U) == 0x2U && !write.bytes.empty()) {
                    ++objects_after;
                }
            }
            ok &= expect(objects_after > 0, "expected " + label + " to deliver Objects after the new SUBSCRIBE");

            // 4. Draft 18: the cancelled request stream is reset, and its
            // STOP_SENDING is not left for the media stream handling.
            if (d18) {
                ok &= expect(reset_with_cancelled(transport, first_stream),
                             "expected " + label + " to reset the cancelled request stream with CANCELLED (0x1)");
                ok &= expect(transport.peer_stopped_media_streams.empty(),
                             "expected " + label + " to acknowledge the request stream STOP_SENDING");
            }
        }
    }

    // Draft 18: a STOP_SENDING on the request stream ends the subscription
    // however it interleaves with the loop: when media dispatch reads it, or
    // when it arrives with a new SUBSCRIBE for the track in one control read.
    // Either way, the new SUBSCRIBE gets SUBSCRIBE_OK, and the open subgroup
    // stream and the request stream are reset with CANCELLED.
    for (const bool with_subscribe : {false, true}) {
        constexpr DraftVersion draft = DraftVersion::kDraft18;
        constexpr std::uint64_t kLastGroup = 30;
        constexpr std::size_t kIdleControlReads = 6;
        const std::string label = with_subscribe ? "STOP_SENDING with a new SUBSCRIBE in one control read"
                                                 : "STOP_SENDING during media dispatch";
        MockTransport transport;
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
        transport.keep_open_streams = {1, 3, 5};
        transport.reads[1].push_back(encode_subscribe_message(91, kTestTrackNamespace, "video", 1, draft));

        bool armed = false;
        bool stopped = false;
        bool resubscribed = false;
        std::size_t idle_reads = 0;
        std::size_t writes_at_resubscribe = 0;
        std::optional<std::uint64_t> open_subgroup;
        const auto resubscribe = [&](MockTransport& current) {
            resubscribed = true;
            writes_at_resubscribe = current.writes.size();
            current.reads[5].push_back(encode_subscribe_message(95, kTestTrackNamespace, "video", 1, draft));
        };
        transport.on_try_write_object = [&](MockTransport& current, const MockTransport::ObjectWriteEvent& event) {
            if (!armed && !event.bytes.empty() && event.bytes.back() == static_cast<std::uint8_t>('@' + 2)) {
                armed = true;
                open_subgroup = event.stream_id;
                if (with_subscribe) {
                    resubscribe(current);
                }
            }
            return ObjectWriteResult{ObjectWriteDisposition::kAccepted, {}};
        };
        transport.on_media_stream_expiry_events = [&]() {
            if (!with_subscribe && armed && !stopped) {
                stopped = true;
                transport.peer_stopped_media_streams.insert(1);
            }
        };
        transport.on_read = [&](MockTransport& current, std::uint64_t stream_id) {
            if (with_subscribe && stream_id == 5 && !stopped) {
                stopped = true;
                current.peer_stopped_media_streams.insert(1);
            }
            if (!with_subscribe && stopped && !resubscribed && stream_id == 3 &&
                ++idle_reads >= kIdleControlReads) {
                resubscribe(current);
            }
        };

        std::uint64_t next_group = 1;
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "video"}},
            .next_object = [&]() -> std::optional<LiveObject> {
                if (next_group > kLastGroup) {
                    return std::nullopt;
                }
                const std::uint64_t group = next_group++;
                return LiveObject{.track_name = "video", .group_id = group, .subgroup_id = 0, .object_id = 0,
                                  .payload = {static_cast<std::uint8_t>('@' + group)},
                                  .final_in_subgroup = false};
            },
            .is_finished = [&]() { return next_group > kLastGroup; },
        };

        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false,
                            std::chrono::seconds(5));
        ok &= expect(session.connect(endpoint, tls).ok, "expected " + label + " connect to succeed");
        status = session.publish_live_objects(source, draft);
        ok &= expect(status.ok, "expected " + label + " publish to succeed: " + status.message);
        ok &= expect(stopped && resubscribed, "expected " + label + " to reach the stop and the new SUBSCRIBE");

        std::optional<std::uint64_t> response;
        for (std::size_t index = writes_at_resubscribe; index < transport.writes.size() && !response; ++index) {
            const auto& write = transport.writes[index];
            const auto type = message_type(write.bytes);
            if (write.stream_id == 5 && (type == 0x04 || type == 0x05)) {
                response = type;
            }
        }
        ok &= expect(response == 0x04, "expected " + label + " to answer the new SUBSCRIBE with SUBSCRIBE_OK");
        ok &= expect(open_subgroup.has_value() && reset_with_cancelled(transport, *open_subgroup),
                     "expected " + label + " to reset the open subgroup stream with CANCELLED (0x1)");
        ok &= expect(reset_with_cancelled(transport, 1),
                     "expected " + label + " to reset the request stream with CANCELLED (0x1)");
    }

    // On UNSUBSCRIBE, the publisher resets the open subgroup stream with
    // CANCELLED (0x1). The subgroup stays open after the first Object, so the
    // UNSUBSCRIBE arrives while its stream is open.
    {
        const DraftVersion draft = DraftVersion::kDraft16;
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.keep_open_streams = {0};
        transport.reads[0].push_back(encode_subscribe_message(1, kTestTrackNamespace, "video", 1, draft));
        std::optional<std::uint64_t> open_stream;
        transport.on_try_write_object =
            [&](MockTransport& current, const MockTransport::ObjectWriteEvent& event) -> ObjectWriteResult {
                if (!open_stream.has_value()) {
                    open_stream = event.stream_id;
                    current.reads[0].push_back(encode_unsubscribe_message(draft, 1));
                }
                return {ObjectWriteDisposition::kAccepted, {}};
            };

        // One Object per Group, never final in its Subgroup: the Group's
        // stream stays open until the next Group starts.
        std::uint64_t next_group = 1;
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "video"}},
            .next_object = [&]() -> std::optional<LiveObject> {
                if (next_group > 8) {
                    return std::nullopt;
                }
                const std::uint64_t group = next_group++;
                return LiveObject{.track_name = "video", .group_id = group, .subgroup_id = 0, .object_id = 0,
                                  .payload = {static_cast<std::uint8_t>('@' + group)},
                                  .final_in_subgroup = false};
            },
        };

        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false,
                            std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "expected unsubscribe reset connect to succeed");
        status = session.publish_live_objects(source, draft);
        ok &= expect(status.ok, "expected unsubscribe reset publish to succeed: " + status.message);
        ok &= expect(open_stream.has_value() && reset_with_cancelled(transport, *open_stream),
                     "expected UNSUBSCRIBE to reset the open subgroup stream with CANCELLED (0x1)");
        ok &= expect(transport.object_write_attempts.size() == 1,
                     "expected no Object after UNSUBSCRIBE; attempted " +
                         std::to_string(transport.object_write_attempts.size()) + " Object writes");
    }

    // A stalled Object write or subgroup FIN must not stop the publisher from
    // answering control messages. Field case (moq2ts, moqx relay, draft 16):
    // the writes stopped being admitted, the publisher slept in its
    // would-block loop, and the relay's next SUBSCRIBE was never answered.
    // Here the "video" writes from Group 2 on (or the FIN of Group 1, whose
    // stream stays open after its Object) would block, as when the peer grants
    // no more credit, and the relay then subscribes to "audio". The write or
    // FIN stays blocked until the SUBSCRIBE_OK goes out, for at most 2000
    // attempts.
    for (const bool stall_fin : {false, true}) {
        const DraftVersion draft = DraftVersion::kDraft16;
        const std::string label = stall_fin ? "stalled-FIN" : "stalled-write";
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.keep_open_streams = {0};
        transport.reads[0].push_back(encode_subscribe_message(1, kTestTrackNamespace, "video", 1, draft));
        // "audio" is the source's second track, alias 1.
        const auto subscribe_ok = openmoq::publisher::transport::encode_subscribe_ok_message(draft, 3, 1, 0, 0, false);
        std::size_t blocked_attempts = 0;
        bool answered = false;
        transport.on_try_write_object =
            [&](MockTransport& current, const MockTransport::ObjectWriteEvent& event) -> ObjectWriteResult {
                const bool stalls = stall_fin ? event.bytes.empty() && event.fin
                                              : !event.bytes.empty() && event.bytes.back() != static_cast<std::uint8_t>('A');
                if (!stalls || answered || blocked_attempts > 2000) {
                    return {ObjectWriteDisposition::kAccepted, {}};
                }
                if (blocked_attempts++ == 0) {
                    current.reads[0].push_back(encode_subscribe_message(3, kTestTrackNamespace, "audio", 1, draft));
                }
                answered = wrote(current, 0, subscribe_ok);
                return {ObjectWriteDisposition::kWouldBlock, "media admission budget is full"};
            };

        const std::size_t last_group = stall_fin ? 3 : 60;
        std::size_t next_group = 1;
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "video"}, LiveTrack{.track_name = "audio"}},
            .next_object = [&]() -> std::optional<LiveObject> {
                if (next_group > last_group) {
                    return std::nullopt;
                }
                const std::size_t group = next_group++;
                return LiveObject{.track_name = "video", .group_id = group, .subgroup_id = 0, .object_id = 0,
                                  .payload = {static_cast<std::uint8_t>('@' + group)},
                                  .final_in_subgroup = !stall_fin};
            },
        };

        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false,
                            std::chrono::seconds(5));
        ok &= expect(session.connect(endpoint, tls).ok, "expected " + label + " connect to succeed");
        status = session.publish_live_objects(source, draft);
        ok &= expect(status.ok, "expected " + label + " publish to succeed: " + status.message);
        ok &= expect(blocked_attempts > 0 && answered,
                     "expected the publisher to answer a SUBSCRIBE queued while a " + label + " would block");
    }

    // Once the publish loop has ended, a SUBSCRIBE that arrives while the
    // closing catalog write would block is not accepted: nothing would send
    // it a PUBLISH_DONE.
    {
        const DraftVersion draft = DraftVersion::kDraft16;
        const std::vector<std::uint8_t> closing_payload = {'E', 'N', 'D'};
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.keep_open_streams = {0};
        std::vector<std::uint8_t> subscriptions = encode_subscribe_message(1, kTestTrackNamespace, "catalog", 1, draft);
        append_bytes(subscriptions, encode_subscribe_message(3, kTestTrackNamespace, "video", 1, draft));
        transport.reads[0].push_back(std::move(subscriptions));
        std::size_t closing_attempts = 0;
        transport.on_try_write_object =
            [&](MockTransport& current, const MockTransport::ObjectWriteEvent& event) -> ObjectWriteResult {
                if (!ends_with(event.bytes, closing_payload)) {
                    return {ObjectWriteDisposition::kAccepted, {}};
                }
                if (++closing_attempts == 1) {
                    current.reads[0].push_back(encode_subscribe_message(5, kTestTrackNamespace, "audio", 1, draft));
                }
                if (closing_attempts < 50) {
                    return {ObjectWriteDisposition::kWouldBlock, "media admission budget is full"};
                }
                return {ObjectWriteDisposition::kAccepted, {}};
            };
        const std::vector<LiveObject> objects = {
            LiveObject{.track_name = "catalog", .group_id = 0, .payload = {'C', 'A', 'T'}},
            LiveObject{.track_name = "video", .group_id = 1, .payload = {'V', '1'}},
            LiveObject{.track_name = "catalog", .group_id = 1, .payload = closing_payload, .ends_broadcast = true},
        };
        std::size_t object_index = 0;
        const LiveObjectSource source = listed_object_source(
            {LiveTrack{.track_name = "catalog"}, LiveTrack{.track_name = "video"}, LiveTrack{.track_name = "audio"}},
            objects, object_index);
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "expected closing-flush SUBSCRIBE connect to succeed");
        status = session.publish_live_objects(source, draft);
        ok &= expect(status.ok, "expected closing-flush SUBSCRIBE publish to succeed: " + status.message);
        ok &= expect(closing_attempts >= 50, "expected the closing catalog to stall, then go out");
        // "audio" is the source's third track, alias 2.
        ok &= expect(!wrote(transport, 0, openmoq::publisher::transport::encode_subscribe_ok_message(draft, 5, 2, 0, 0, false)),
                     "expected no SUBSCRIBE_OK for a SUBSCRIBE read after the publish loop ended");
    }

    // After the relay closes the control stream, the post-loop flush still
    // retries a subgroup FIN that would block, and the publish ends with
    // PUBLISH_DONE. Here the control FIN arrives after the first Object, and
    // the FIN of its open subgroup would block four times.
    {
        const DraftVersion draft = DraftVersion::kDraft16;
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.keep_open_streams = {0};
        transport.reads[0].push_back(encode_subscribe_message(1, kTestTrackNamespace, "video", 1, draft));
        std::size_t fin_attempts = 0;
        transport.on_try_write_object =
            [&](MockTransport& current, const MockTransport::ObjectWriteEvent& event) -> ObjectWriteResult {
                if (!event.bytes.empty()) {
                    if (current.keep_open_streams.erase(0) != 0) {
                        current.reads[0].push_back({});
                    }
                    return {ObjectWriteDisposition::kAccepted, {}};
                }
                if (event.fin && ++fin_attempts < 5) {
                    return {ObjectWriteDisposition::kWouldBlock, "media admission budget is full"};
                }
                return {ObjectWriteDisposition::kAccepted, {}};
            };
        std::uint64_t next_group = 1;
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "video"}},
            .next_object = [&]() -> std::optional<LiveObject> {
                if (next_group > 50) {
                    return std::nullopt;
                }
                const std::uint64_t group = next_group++;
                return LiveObject{.track_name = "video", .group_id = group, .subgroup_id = 0, .object_id = 0,
                                  .payload = {static_cast<std::uint8_t>('@' + group)},
                                  .final_in_subgroup = false};
            },
        };
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "expected control-FIN flush connect to succeed");
        status = session.publish_live_objects(source, draft);
        ok &= expect(status.ok, "expected a flush FIN that would block after a control FIN to succeed: " +
                                    status.message);
        ok &= expect(fin_attempts == 5, "expected the flush to retry the FIN until accepted; attempts " +
                                            std::to_string(fin_attempts));
        ok &= expect(wrote(transport, 0, openmoq::publisher::transport::encode_publish_done_message(draft, 1, 1)),
                     "expected PUBLISH_DONE after a control FIN");
    }

    // A SUBSCRIBE with the Next Group Start filter starts at {Largest
    // Object.Group + 1, 0}, so a track that gains a subscription while its
    // Groups flow skips the rest of the Group in progress (field case N1). An
    // "audio" subscription keeps the loop reading the source throughout.
    // Case 1: the "video" subscription ended before; case 2: the first "video"
    // subscription; case 3: the Largest Object filter starts at {Largest
    // Object.Group, Largest Object.Object + 1}, inside the Group by
    // definition; case 4: the first subscription of all, during an unlimited
    // wait that drains the source. Each Group holds 3 Objects; the payload is
    // {'@' + Group, '0' + Object}.
    {
        const DraftVersion draft = DraftVersion::kDraft16;
        for (const int variant : {1, 2, 3, 4}) {
            const bool after_unsubscribe = variant == 1 || variant == 3;
            const bool unlimited_wait = variant == 4;
            const std::uint64_t filter_type = variant == 3 ? 0x02 : 0x01;
            const std::string label = variant == 1   ? "Next Group Start after an unsubscribe"
                                      : variant == 2 ? "Next Group Start as the first subscription"
                                      : variant == 3 ? "Largest Object after an unsubscribe"
                                                     : "Next Group Start during an unlimited wait";
            MockTransport transport;
            queue_draft16_scheduling_prefix(transport);
            transport.keep_open_streams = {0};
            if (!unlimited_wait) {
                std::vector<std::uint8_t> subscriptions =
                    encode_subscribe_message(1, kTestTrackNamespace, "audio", 1, draft);
                if (after_unsubscribe) {
                    append_bytes(subscriptions, encode_subscribe_message(3, kTestTrackNamespace, "video", 1, draft));
                }
                transport.reads[0].push_back(std::move(subscriptions));
            }
            bool unsubscribed = false;
            transport.on_try_write_object =
                [&](MockTransport& current, const MockTransport::ObjectWriteEvent& event) -> ObjectWriteResult {
                    if (after_unsubscribe && !unsubscribed && ends_with(event.bytes, {'@' + 1, '2'})) {
                        unsubscribed = true;
                        current.reads[0].push_back(encode_unsubscribe_message(draft, 3));
                    }
                    return {ObjectWriteDisposition::kAccepted, {}};
                };
            // The new "video" SUBSCRIBE arrives once Object 1 of this Group
            // is read.
            const std::size_t subscribe_group = after_unsubscribe ? 3 : 2;
            const std::uint64_t subscribe_request = after_unsubscribe ? 5 : unlimited_wait ? 1 : 3;
            std::size_t next = 0;
            LiveObjectSource source{
                .tracks = {LiveTrack{.track_name = "video"}, LiveTrack{.track_name = "audio"}},
                .next_object = [&]() -> std::optional<LiveObject> {
                    if (next >= 15) {
                        return std::nullopt;
                    }
                    const std::size_t group = 1 + next / 3;
                    const std::size_t object = next % 3;
                    ++next;
                    if (group == subscribe_group && object == 1) {
                        transport.reads[0].push_back(encode_subscribe_message(
                            subscribe_request, kTestTrackNamespace, "video", 1, draft, 0, 0, 128, 0, 0, 0,
                            filter_type));
                    }
                    return LiveObject{.track_name = "video", .group_id = group, .subgroup_id = 0, .object_id = object,
                                      .payload = {static_cast<std::uint8_t>('@' + group),
                                                  static_cast<std::uint8_t>('0' + object)},
                                      .final_in_subgroup = object == 2};
                },
            };
            MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false,
                                std::chrono::seconds(1));
            session.set_await_subscriber_indefinitely(unlimited_wait);
            ok &= expect(session.connect(endpoint, tls).ok, "expected " + label + " connect to succeed");
            status = session.publish_live_objects(source, draft);
            ok &= expect(status.ok, "expected " + label + " publish to succeed: " + status.message);
            std::string delivered;
            for (const auto& attempt : transport.object_write_attempts) {
                if (attempt.bytes.size() >= 2) {
                    delivered += " " + std::to_string(attempt.bytes[attempt.bytes.size() - 2] - '@') + "/" +
                                 static_cast<char>(attempt.bytes.back());
                }
            }
            const std::string expected = variant == 1   ? " 1/0 1/1 1/2 4/0 4/1 4/2 5/0 5/1 5/2"
                                         : variant == 3 ? " 1/0 1/1 1/2 3/2 4/0 4/1 4/2 5/0 5/1 5/2"
                                                        : " 3/0 3/1 3/2 4/0 4/1 4/2 5/0 5/1 5/2";
            ok &= expect(delivered == expected,
                         "expected " + label + " to deliver Group/Object" + expected + "; got" + delivered);
            // SUBSCRIBE_OK reports the Largest Object the filter resolves
            // against, {subscribe_group, 1}, in LARGEST_OBJECT.
            ok &= expect(wrote(transport, 0,
                               openmoq::publisher::transport::encode_subscribe_ok_message(
                                   draft, subscribe_request, 0, subscribe_group, 1, true)),
                         "expected " + label + " SUBSCRIBE_OK to carry LARGEST_OBJECT {" +
                             std::to_string(subscribe_group) + ", 1}");
        }
    }

    // A late catalog subscriber gets the current catalog (field case D7: a
    // relay drops its catalog track when the last subscriber leaves, then
    // subscribes upstream again). The catalog SUBSCRIBE_OK reports Largest
    // Object {0, 0}, and the latest catalog goes out again in a new Group, 1,
    // on a fresh stream. The closing catalog still follows, in its own Group,
    // moved up to 2. In the last case the catalog SUBSCRIBE comes after the
    // media one: the catalog was never sent, so it goes out once, in Group 0.
    {
        const DraftVersion draft = DraftVersion::kDraft16;
        const std::vector<std::uint8_t> catalog_payload = {'C', 'A', 'T'};
        const std::vector<std::uint8_t> closing_payload = {'E', 'N', 'D'};
        // Catalog alias 0, Groups below 64: the header is {type, alias, Group}.
        const auto catalog_groups = [&](const MockTransport& transport, const std::vector<std::uint8_t>& payload) {
            std::string groups;
            for (const auto& write : transport.writes) {
                if ((write.stream_id & 0x3U) == 0x2U && write.bytes.size() > 3 && write.bytes[1] == 0 &&
                    ends_with(write.bytes, payload)) {
                    groups += " " + std::to_string(write.bytes[2]);
                }
            }
            return groups;
        };

        {
            MockTransport transport;
            queue_draft16_scheduling_prefix(transport);
            transport.keep_open_streams = {0};
            std::vector<std::uint8_t> subscriptions =
                encode_subscribe_message(1, kTestTrackNamespace, "catalog", 1, draft);
            append_bytes(subscriptions, encode_subscribe_message(3, kTestTrackNamespace, "video", 1, draft));
            transport.reads[0].push_back(std::move(subscriptions));
            bool catalog_unsubscribed = false;
            bool catalog_resubscribed = false;
            std::size_t idle_reads = 0;
            transport.on_try_write_object =
                [&](MockTransport& current, const MockTransport::ObjectWriteEvent& event) -> ObjectWriteResult {
                    if (!catalog_unsubscribed && ends_with(event.bytes, catalog_payload)) {
                        catalog_unsubscribed = true;
                        current.reads[0].push_back(encode_unsubscribe_message(draft, 1));
                    }
                    return {ObjectWriteDisposition::kAccepted, {}};
                };
            transport.on_read = [&](MockTransport& current, std::uint64_t stream_id) {
                if (stream_id != 0 || !catalog_unsubscribed || catalog_resubscribed || ++idle_reads < 4) {
                    return;
                }
                catalog_resubscribed = true;
                current.reads[0].push_back(encode_subscribe_message(5, kTestTrackNamespace, "catalog", 1, draft));
            };
            const std::vector<LiveObject> objects = {
                LiveObject{.track_name = "catalog", .group_id = 0, .payload = catalog_payload},
                LiveObject{.track_name = "video", .group_id = 1, .payload = {'V', '1'}},
                LiveObject{.track_name = "video", .group_id = 2, .payload = {'V', '2'}},
                LiveObject{.track_name = "video", .group_id = 3, .payload = {'V', '3'}},
                LiveObject{.track_name = "video", .group_id = 4, .payload = {'V', '4'}},
                LiveObject{.track_name = "catalog", .group_id = 1, .payload = closing_payload, .ends_broadcast = true},
            };
            std::size_t object_index = 0;
            LiveObjectSource source = listed_object_source(
                {LiveTrack{.track_name = "catalog"}, LiveTrack{.track_name = "video"}}, objects, object_index);
            // The last video Group and the closing catalog wait for the
            // catalog resubscription.
            source.next_object = [&]() -> std::optional<LiveObject> {
                if (object_index >= objects.size() || (object_index >= 4 && !catalog_resubscribed)) {
                    return std::nullopt;
                }
                return objects[object_index++];
            };
            source.is_finished = [&]() { return object_index >= objects.size(); };
            MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false,
                                std::chrono::seconds(1));
            ok &= expect(session.connect(endpoint, tls).ok, "expected catalog resubscribe connect to succeed");
            status = session.publish_live_objects(source, draft);
            ok &= expect(status.ok, "expected catalog resubscribe publish to succeed: " + status.message);
            ok &= expect(catalog_resubscribed, "expected the catalog resubscribe case to resubscribe");
            const std::string catalogs = catalog_groups(transport, catalog_payload);
            ok &= expect(catalogs == " 0 1",
                         "expected the catalog again, in Group 1, for the new subscription; got Groups" + catalogs);
            const std::string closings = catalog_groups(transport, closing_payload);
            ok &= expect(closings == " 2", "expected the closing catalog once, in Group 2; got Groups" + closings);
            ok &= expect(wrote(transport, 0, openmoq::publisher::transport::encode_subscribe_ok_message(draft, 5, 0, 0, 0, true)),
                         "expected the new catalog SUBSCRIBE_OK to report LARGEST_OBJECT {0,0}");
            // The catalog track opened three streams: Group 0, Group 1, and
            // the closing Group 2.
            ok &= expect(wrote(transport, 0, openmoq::publisher::transport::encode_publish_done_message(draft, 5, 3)),
                         "expected PUBLISH_DONE for the new catalog subscription to count the three catalog streams");
        }

        // A catalog subscription whose filter excludes the retained Group (an
        // Absolute Start after it) is not sent it: the resend stream is shared
        // by every catalog subscription, so it must not carry a Group that
        // this subscriber asked to skip.
        {
            MockTransport transport;
            queue_draft16_scheduling_prefix(transport);
            transport.keep_open_streams = {0};
            std::vector<std::uint8_t> subscriptions =
                encode_subscribe_message(1, kTestTrackNamespace, "catalog", 1, draft);
            append_bytes(subscriptions, encode_subscribe_message(3, kTestTrackNamespace, "video", 1, draft));
            transport.reads[0].push_back(std::move(subscriptions));
            bool catalog_unsubscribed = false;
            bool catalog_resubscribed = false;
            std::size_t idle_reads = 0;
            transport.on_try_write_object =
                [&](MockTransport& current, const MockTransport::ObjectWriteEvent& event) -> ObjectWriteResult {
                    if (!catalog_unsubscribed && ends_with(event.bytes, catalog_payload)) {
                        catalog_unsubscribed = true;
                        current.reads[0].push_back(encode_unsubscribe_message(draft, 1));
                    }
                    return {ObjectWriteDisposition::kAccepted, {}};
                };
            transport.on_read = [&](MockTransport& current, std::uint64_t stream_id) {
                if (stream_id != 0 || !catalog_unsubscribed || catalog_resubscribed || ++idle_reads < 4) {
                    return;
                }
                catalog_resubscribed = true;
                // Absolute Start at Group 5, after the catalog's Group 0.
                current.reads[0].push_back(encode_subscribe_message(
                    5, kTestTrackNamespace, "catalog", 1, draft, 0, 0, 128, 0, 5, 0, 0x03));
            };
            const std::vector<LiveObject> objects = {
                LiveObject{.track_name = "catalog", .group_id = 0, .payload = catalog_payload},
                LiveObject{.track_name = "video", .group_id = 1, .payload = {'V', '1'}},
                LiveObject{.track_name = "video", .group_id = 2, .payload = {'V', '2'}},
                LiveObject{.track_name = "video", .group_id = 3, .payload = {'V', '3'}},
                LiveObject{.track_name = "video", .group_id = 4, .payload = {'V', '4'}},
                LiveObject{.track_name = "catalog", .group_id = 1, .payload = closing_payload, .ends_broadcast = true},
            };
            std::size_t object_index = 0;
            LiveObjectSource source = listed_object_source(
                {LiveTrack{.track_name = "catalog"}, LiveTrack{.track_name = "video"}}, objects, object_index);
            source.next_object = [&]() -> std::optional<LiveObject> {
                if (object_index >= objects.size() || (object_index >= 4 && !catalog_resubscribed)) {
                    return std::nullopt;
                }
                return objects[object_index++];
            };
            source.is_finished = [&]() { return object_index >= objects.size(); };
            MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false,
                                std::chrono::seconds(1));
            ok &= expect(session.connect(endpoint, tls).ok, "expected filtered catalog resubscribe connect to succeed");
            status = session.publish_live_objects(source, draft);
            ok &= expect(status.ok, "expected filtered catalog resubscribe publish to succeed: " + status.message);
            ok &= expect(catalog_resubscribed, "expected the filtered catalog case to resubscribe");
            const std::string catalogs = catalog_groups(transport, catalog_payload);
            ok &= expect(catalogs == " 0",
                         "expected no catalog resend for a subscription that starts after the catalog Group; got Groups" +
                             catalogs);
        }

        {
            MockTransport transport;
            queue_draft16_scheduling_prefix(transport);
            transport.keep_open_streams = {0};
            transport.reads[0].push_back(encode_subscribe_message(1, kTestTrackNamespace, "video", 1, draft));
            bool catalog_subscribed = false;
            transport.on_try_write_object =
                [&](MockTransport& current, const MockTransport::ObjectWriteEvent& event) -> ObjectWriteResult {
                    if (!catalog_subscribed && ends_with(event.bytes, {'V', '2'})) {
                        catalog_subscribed = true;
                        current.reads[0].push_back(
                            encode_subscribe_message(3, kTestTrackNamespace, "catalog", 1, draft));
                    }
                    return {ObjectWriteDisposition::kAccepted, {}};
                };
            const std::vector<LiveObject> objects = {
                LiveObject{.track_name = "catalog", .group_id = 0, .payload = catalog_payload},
                LiveObject{.track_name = "video", .group_id = 1, .payload = {'V', '1'}},
                LiveObject{.track_name = "video", .group_id = 2, .payload = {'V', '2'}},
                LiveObject{.track_name = "video", .group_id = 3, .payload = {'V', '3'}},
                LiveObject{.track_name = "video", .group_id = 4, .payload = {'V', '4'}},
            };
            std::size_t object_index = 0;
            const LiveObjectSource source = listed_object_source(
                {LiveTrack{.track_name = "catalog"}, LiveTrack{.track_name = "video"}}, objects, object_index);
            MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false,
                                std::chrono::seconds(1));
            ok &= expect(session.connect(endpoint, tls).ok, "expected late first catalog SUBSCRIBE connect to succeed");
            status = session.publish_live_objects(source, draft);
            ok &= expect(status.ok, "expected late first catalog SUBSCRIBE publish to succeed: " + status.message);
            const std::string catalogs = catalog_groups(transport, catalog_payload);
            ok &= expect(catalogs == " 0",
                         "expected a late first catalog SUBSCRIBE to get the catalog once, in Group 0; got Groups" +
                             catalogs);
            // Read from the source but never sent, the catalog has no Largest
            // Object yet, so the subscription starts at {0, 0} and includes it.
            ok &= expect(wrote(transport, 0, openmoq::publisher::transport::encode_subscribe_ok_message(draft, 3, 0, 0, 0, false)),
                         "expected a late first catalog SUBSCRIBE_OK to omit LARGEST_OBJECT before the catalog is sent");
        }
    }

    // A relay that dropped its catalog subscription fetches the Group its
    // cache knows, after the publisher resent the latest catalog in a new
    // Group (draft 18). The catalog of Group 0 goes out, the relay stops its
    // catalog request stream, and the source's next catalog, Group 1, is read
    // while no catalog subscription exists, so it is not sent. The relay
    // subscribes again: its SUBSCRIBE_OK reports Largest Object {0, 0}, and
    // the latest catalog goes out in Group max(1, 0) + 1 = 2. The relay then
    // sends a standalone FETCH for {0, 0} to {0, 1}, the Group its cache
    // holds. The session keeps the catalog object sent before the latest, so
    // that FETCH is served with Group 0; a FETCH of Group 2 is served with the
    // latest; a FETCH of Group 1, never sent, ends before the latest and holds
    // no retained object, so it gets NOT_SUPPORTED.
    {
        constexpr DraftVersion draft = DraftVersion::kDraft18;
        const std::vector<std::uint8_t> catalog_payload = {'C', 'A', 'T'};
        const std::vector<std::uint8_t> new_catalog_payload = {'N', 'E', 'W'};
        const auto framed = [](std::uint8_t type, const std::vector<std::uint8_t>& body) {
            std::vector<std::uint8_t> message{type, static_cast<std::uint8_t>(body.size() >> 8),
                                              static_cast<std::uint8_t>(body.size() & 0xff)};
            message.insert(message.end(), body.begin(), body.end());
            return message;
        };
        // Standalone FETCH (Fetch Type 1) of "catalog"; range is Start Group,
        // Start Object, End Group, End Object, with End the last Object plus 1.
        const auto catalog_fetch = [&](std::uint8_t request_id, std::vector<std::uint8_t> range, bool descending) {
            std::vector<std::uint8_t> body{request_id, 1, 1, static_cast<std::uint8_t>(kTestTrackNamespace.size())};
            body.insert(body.end(), kTestTrackNamespace.begin(), kTestTrackNamespace.end());
            body.insert(body.end(), {7, 'c', 'a', 't', 'a', 'l', 'o', 'g'});
            body.insert(body.end(), range.begin(), range.end());
            if (descending) {
                body.insert(body.end(), {1, 0x22, 2});  // one parameter: GROUP_ORDER Descending
            } else {
                body.push_back(0);
            }
            return framed(0x16, body);
        };
        struct Fetch {
            std::uint64_t stream;
            std::uint8_t request_id;
            std::vector<std::uint8_t> range;
            bool descending = false;
        };
        const Fetch cached_group{13, 7, {0, 0, 0, 1}};
        const Fetch resend_group{17, 9, {2, 0, 2, 1}};
        const Fetch unsent_group{21, 11, {1, 0, 1, 1}};
        // Ranges that hold both retained catalog objects.
        const Fetch both_ascending{25, 13, {0, 0, 2, 1}};
        const Fetch both_descending{29, 15, {0, 0, 2, 0}, true};

        MockTransport transport;
        transport.reads[3].push_back(encode_server_setup_message({.draft = draft, .max_request_id = 100}));
        transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
        transport.reads[1].push_back(encode_subscribe_message(1, kTestTrackNamespace, "catalog", 1, draft));
        transport.reads[5].push_back(encode_subscribe_message(3, kTestTrackNamespace, "video", 1, draft));
        transport.keep_open_streams = {1, 5, 9, cached_group.stream, resend_group.stream, unsent_group.stream,
                                       both_ascending.stream, both_descending.stream};
        bool catalog_unsubscribed = false;
        bool catalog_resubscribed = false;
        bool fetches_queued = false;
        transport.on_try_write_object =
            [&](MockTransport& current, const MockTransport::ObjectWriteEvent& event) -> ObjectWriteResult {
                if (!catalog_unsubscribed && ends_with(event.bytes, catalog_payload)) {
                    // Draft 18 section 5.1.1: STOP_SENDING on the request
                    // stream ends the catalog subscription.
                    catalog_unsubscribed = true;
                    current.peer_stopped_media_streams.insert(1);
                }
                if (catalog_resubscribed && !fetches_queued && ends_with(event.bytes, new_catalog_payload)) {
                    fetches_queued = true;
                    for (const Fetch* fetch :
                         {&cached_group, &resend_group, &unsent_group, &both_ascending, &both_descending}) {
                        current.reads[fetch->stream].push_back(
                            catalog_fetch(fetch->request_id, fetch->range, fetch->descending));
                    }
                }
                return {ObjectWriteDisposition::kAccepted, {}};
            };
        const auto answered = [&](std::uint64_t stream) {
            return std::any_of(transport.writes.begin(), transport.writes.end(), [&](const auto& write) {
                return write.stream_id == stream && write.fin;
            });
        };
        const std::vector<LiveObject> objects = {
            LiveObject{.track_name = "catalog", .group_id = 0, .payload = catalog_payload},
            LiveObject{.track_name = "video", .group_id = 1, .payload = {'V', '1'}},
            LiveObject{.track_name = "video", .group_id = 2, .payload = {'V', '2'}},
            LiveObject{.track_name = "catalog", .group_id = 1, .payload = new_catalog_payload},
            LiveObject{.track_name = "video", .group_id = 3, .payload = {'V', '3'}},
        };
        std::size_t object_index = 0;
        LiveObjectSource source = listed_object_source(
            {LiveTrack{.track_name = "catalog"}, LiveTrack{.track_name = "video"}}, objects, object_index);
        // Once the Group 1 catalog is read, the catalog SUBSCRIBE arrives
        // again; the last video Group waits for the three FETCHes to be
        // answered (bounded, so that a missing answer fails instead of hangs).
        std::size_t gated_polls = 0;
        source.next_object = [&]() -> std::optional<LiveObject> {
            if (object_index == 4 && !catalog_resubscribed) {
                catalog_resubscribed = true;
                transport.reads[9].push_back(encode_subscribe_message(5, kTestTrackNamespace, "catalog", 1, draft));
                return std::nullopt;
            }
            if (object_index >= 4 && object_index < objects.size() &&
                !(answered(cached_group.stream) && answered(resend_group.stream) &&
                  answered(unsent_group.stream) && answered(both_ascending.stream) &&
                  answered(both_descending.stream)) &&
                ++gated_polls < 5000) {
                return std::nullopt;
            }
            if (object_index >= objects.size()) {
                return std::nullopt;
            }
            return objects[object_index++];
        };
        source.is_finished = [&]() { return object_index >= objects.size(); };
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false,
                            std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "expected D18 relay-cache catalog FETCH connect to succeed");
        status = session.publish_live_objects(source, draft);
        ok &= expect(status.ok, "expected D18 relay-cache catalog FETCH publish to succeed: " + status.message);
        ok &= expect(catalog_unsubscribed && catalog_resubscribed && fetches_queued,
                     "expected the D18 relay-cache case to unsubscribe, resubscribe, and fetch after the resend");

        // The resubscription's SUBSCRIBE_OK reports Largest Object {0, 0}:
        // the Group 1 catalog was never sent.
        bool resubscribe_largest_00 = false;
        for (std::uint64_t alias = 0; alias < 8; ++alias) {
            resubscribe_largest_00 =
                resubscribe_largest_00 ||
                wrote(transport, 9, openmoq::publisher::transport::encode_subscribe_ok_message(draft, 5, alias, 0, 0, true));
        }
        ok &= expect(resubscribe_largest_00,
                     "expected the D18 catalog resubscription SUBSCRIBE_OK to report LARGEST_OBJECT {0,0}");

        // FETCH_OK and no REQUEST_ERROR on the request stream, and a
        // FETCH_HEADER stream (0x05, Request ID) whose one Object (flags 0x1c,
        // Group, Object 0, priority, length) carries this Group and payload.
        const auto served_with = [&](const Fetch& fetch, std::uint8_t group, const std::vector<std::uint8_t>& payload) {
            bool fetch_ok = false;
            bool request_error = false;
            for (const auto& write : transport.writes) {
                if (write.stream_id != fetch.stream || !write.fin) continue;
                openmoq::publisher::transport::RequestError error;
                request_error = request_error ||
                                openmoq::publisher::transport::decode_request_error(write.bytes, draft, error);
                fetch_ok = fetch_ok || message_type(write.bytes) == 0x18;
            }
            std::vector<std::uint8_t> tail{static_cast<std::uint8_t>(payload.size())};
            tail.insert(tail.end(), payload.begin(), payload.end());
            const bool object = std::any_of(transport.writes.begin(), transport.writes.end(), [&](const auto& write) {
                return (write.stream_id & 0x3U) == 0x2U && write.fin && write.bytes.size() >= 5 &&
                       write.bytes[0] == 0x05 && write.bytes[1] == fetch.request_id && write.bytes[2] == 0x1c &&
                       write.bytes[3] == group && write.bytes[4] == 0 && ends_with(write.bytes, tail);
            });
            return fetch_ok && !request_error && object;
        };
        ok &= expect(served_with(cached_group, 0, catalog_payload),
                     "expected a D18 catalog FETCH {0,0}-{0,1} after the resend to be served with the previous "
                     "catalog, Group 0 \"CAT\"");
        ok &= expect(served_with(resend_group, 2, new_catalog_payload),
                     "expected a D18 catalog FETCH {2,0}-{2,1} to be served with the resent catalog, Group 2 \"NEW\"");

        // A range holding both retained objects gets both, in the requested
        // Group order: an Object left out would be read as not existing (draft
        // 18 section 10.12.3). The second Object's Group ID Delta is 2-0-1 = 1.
        const auto stream_carries = [&](const Fetch& fetch, const std::vector<std::uint8_t>& expected) {
            return std::any_of(transport.writes.begin(), transport.writes.end(), [&](const auto& write) {
                return (write.stream_id & 0x3U) == 0x2U && write.fin && write.bytes == expected;
            });
        };
        const auto fetch_ok_at = [&](const Fetch& fetch) {
            return wrote(transport, fetch.stream,
                         openmoq::publisher::transport::encode_fetch_ok_message(draft, false, 2, 1));
        };
        ok &= expect(fetch_ok_at(both_ascending) &&
                         stream_carries(both_ascending, {0x05, 13, 0x1c, 0, 0, 128, 3, 'C', 'A', 'T',
                                                         0x1c, 1, 0, 128, 3, 'N', 'E', 'W'}),
                     "expected an ascending D18 catalog FETCH {0,0}-{2,1} to carry Group 0 then Group 2");
        ok &= expect(fetch_ok_at(both_descending) &&
                         stream_carries(both_descending, {0x05, 15, 0x1c, 2, 0, 128, 3, 'N', 'E', 'W',
                                                          0x1c, 1, 0, 128, 3, 'C', 'A', 'T'}),
                     "expected a descending D18 catalog FETCH {0,0}-{2,0} to carry Group 2 then Group 0");

        std::optional<std::uint64_t> unsent_error;
        for (const auto& write : transport.writes) {
            openmoq::publisher::transport::RequestError error;
            if (write.stream_id == unsent_group.stream && write.fin &&
                openmoq::publisher::transport::decode_request_error(write.bytes, draft, error)) {
                unsent_error = error.error_code;
            }
        }
        ok &= expect(unsent_error == std::optional<std::uint64_t>(0x3),
                     "expected a D18 catalog FETCH {1,0}-{1,1} of the never-sent Group 1 to get NOT_SUPPORTED");

        // Group of each subgroup stream that carries this payload, from the
        // stream's header (type, alias, Group).
        const auto catalog_groups = [&](const std::vector<std::uint8_t>& payload) {
            std::map<std::uint64_t, std::uint64_t> group_by_stream;
            std::set<std::uint64_t> seen;
            std::string groups;
            for (const auto& write : transport.writes) {
                if ((write.stream_id & 0x3U) != 0x2U) continue;
                if (seen.insert(write.stream_id).second && is_data_stream_write(write)) {
                    std::size_t offset = 0;
                    std::uint64_t type = 0, alias = 0, group = 0;
                    using openmoq::publisher::transport::decode_vi64;
                    if (decode_vi64(write.bytes, offset, type) && decode_vi64(write.bytes, offset, alias) &&
                        decode_vi64(write.bytes, offset, group)) {
                        group_by_stream[write.stream_id] = group;
                    }
                }
                const auto it = group_by_stream.find(write.stream_id);
                if (it != group_by_stream.end() && ends_with(write.bytes, payload)) {
                    groups += " " + std::to_string(it->second);
                }
            }
            return groups;
        };
        const std::string sent = catalog_groups(catalog_payload) + " |" + catalog_groups(new_catalog_payload);
        ok &= expect(sent == " 0 | 2",
                     "expected the D18 catalog on the wire in Group 0 (\"CAT\") and Group 2 (\"NEW\") only, never "
                     "Group 1; got" + sent);
    }

    // The resend of a catalog Group starts at Object 0. A second catalog
    // subscription, while the first stays, arrives after Object 1 (a delta)
    // was read but not sent: it gets Objects 0 and 1, on one fresh stream,
    // and not the delta alone.
    {
        const DraftVersion draft = DraftVersion::kDraft16;
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.keep_open_streams = {0};
        std::vector<std::uint8_t> subscriptions = encode_subscribe_message(1, kTestTrackNamespace, "catalog", 1, draft);
        append_bytes(subscriptions, encode_subscribe_message(3, kTestTrackNamespace, "video", 1, draft));
        transport.reads[0].push_back(std::move(subscriptions));
        transport.on_try_write_object =
            [&](MockTransport& current, const MockTransport::ObjectWriteEvent& event) -> ObjectWriteResult {
                if (ends_with(event.bytes, {'V', '2'})) {
                    current.reads[0].push_back(encode_subscribe_message(5, kTestTrackNamespace, "catalog", 1, draft));
                }
                return {ObjectWriteDisposition::kAccepted, {}};
            };
        const std::vector<LiveObject> objects = {
            LiveObject{.track_name = "catalog", .group_id = 0, .payload = {'C', '0'}, .final_in_subgroup = false},
            LiveObject{.track_name = "video", .group_id = 1, .payload = {'V', '1'}},
            LiveObject{.track_name = "catalog", .group_id = 0, .object_id = 1, .payload = {'D', '1'},
                       .final_in_subgroup = false},
            LiveObject{.track_name = "video", .group_id = 2, .payload = {'V', '2'}},
            LiveObject{.track_name = "video", .group_id = 3, .payload = {'V', '3'}},
        };
        std::size_t object_index = 0;
        const LiveObjectSource source = listed_object_source(
            {LiveTrack{.track_name = "catalog"}, LiveTrack{.track_name = "video"}}, objects, object_index);
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "expected catalog delta resend connect to succeed");
        status = session.publish_live_objects(source, draft);
        ok &= expect(status.ok, "expected catalog delta resend publish to succeed: " + status.message);
        std::vector<std::uint64_t> c0_streams;
        std::vector<std::uint64_t> d1_streams;
        for (const auto& write : transport.writes) {
            if ((write.stream_id & 0x3U) == 0x2U) {
                if (ends_with(write.bytes, {'C', '0'})) {
                    c0_streams.push_back(write.stream_id);
                } else if (ends_with(write.bytes, {'D', '1'})) {
                    d1_streams.push_back(write.stream_id);
                }
            }
        }
        ok &= expect(c0_streams.size() == 2 && d1_streams.size() == 1 && d1_streams[0] == c0_streams[1],
                     "expected the second catalog subscription to get Objects 0 and 1 on one fresh stream");
    }

    // A catalog subscription that ends while its catalog write would block
    // must not count as served: a later catalog subscription still gets the
    // catalog, on a fresh stream, because the ended subscription reset the
    // first one.
    {
        const DraftVersion draft = DraftVersion::kDraft16;
        const std::vector<std::uint8_t> catalog_payload = {'C', 'A', 'T'};
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.keep_open_streams = {0};
        std::vector<std::uint8_t> subscriptions = encode_subscribe_message(1, kTestTrackNamespace, "catalog", 1, draft);
        append_bytes(subscriptions, encode_subscribe_message(3, kTestTrackNamespace, "video", 1, draft));
        transport.reads[0].push_back(std::move(subscriptions));
        bool catalog_unsubscribed = false;
        bool catalog_resubscribed = false;
        transport.on_try_write_object =
            [&](MockTransport& current, const MockTransport::ObjectWriteEvent& event) -> ObjectWriteResult {
                if (ends_with(event.bytes, catalog_payload) && !catalog_unsubscribed) {
                    catalog_unsubscribed = true;
                    current.reads[0].push_back(encode_unsubscribe_message(draft, 1));
                    return {ObjectWriteDisposition::kWouldBlock, "media admission budget is full"};
                }
                if (ends_with(event.bytes, {'V', '3'}) && !catalog_resubscribed) {
                    catalog_resubscribed = true;
                    current.reads[0].push_back(encode_subscribe_message(5, kTestTrackNamespace, "catalog", 1, draft));
                }
                return {ObjectWriteDisposition::kAccepted, {}};
            };
        const std::vector<LiveObject> objects = {
            LiveObject{.track_name = "catalog", .group_id = 0, .payload = catalog_payload},
            LiveObject{.track_name = "video", .group_id = 1, .payload = {'V', '1'}},
            LiveObject{.track_name = "video", .group_id = 2, .payload = {'V', '2'}},
            LiveObject{.track_name = "video", .group_id = 3, .payload = {'V', '3'}},
            LiveObject{.track_name = "video", .group_id = 4, .payload = {'V', '4'}},
        };
        std::size_t object_index = 0;
        const LiveObjectSource source = listed_object_source(
            {LiveTrack{.track_name = "catalog"}, LiveTrack{.track_name = "video"}}, objects, object_index);
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "expected stalled catalog unsubscribe connect to succeed");
        status = session.publish_live_objects(source, draft);
        ok &= expect(status.ok, "expected stalled catalog unsubscribe publish to succeed: " + status.message);
        ok &= expect(catalog_unsubscribed && catalog_resubscribed,
                     "expected the stalled catalog case to unsubscribe and resubscribe");
        const std::size_t delivered = payload_writes(transport, catalog_payload);
        ok &= expect(delivered == 1, "expected the later catalog subscription to get the catalog once; got " +
                                         std::to_string(delivered));
    }

    // A catalog subscription that ends before it is served leaves nothing to
    // serve: with no catalog subscription left, the catalog is never sent.
    {
        const DraftVersion draft = DraftVersion::kDraft16;
        const std::vector<std::uint8_t> catalog_payload = {'C', 'A', 'T'};
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.keep_open_streams = {0};
        transport.reads[0].push_back(encode_subscribe_message(1, kTestTrackNamespace, "video", 1, draft));
        bool catalog_ended = false;
        transport.on_try_write_object =
            [&](MockTransport& current, const MockTransport::ObjectWriteEvent& event) -> ObjectWriteResult {
                if (ends_with(event.bytes, {'V', '1'}) && !catalog_ended) {
                    catalog_ended = true;
                    std::vector<std::uint8_t> messages =
                        encode_subscribe_message(3, kTestTrackNamespace, "catalog", 1, draft);
                    append_bytes(messages, encode_unsubscribe_message(draft, 3));
                    current.reads[0].push_back(std::move(messages));
                }
                return {ObjectWriteDisposition::kAccepted, {}};
            };
        const std::vector<LiveObject> objects = {
            LiveObject{.track_name = "catalog", .group_id = 0, .payload = catalog_payload},
            LiveObject{.track_name = "video", .group_id = 1, .payload = {'V', '1'}},
            LiveObject{.track_name = "video", .group_id = 2, .payload = {'V', '2'}},
            LiveObject{.track_name = "video", .group_id = 3, .payload = {'V', '3'}},
        };
        std::size_t object_index = 0;
        const LiveObjectSource source = listed_object_source(
            {LiveTrack{.track_name = "catalog"}, LiveTrack{.track_name = "video"}}, objects, object_index);
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "expected ended unserved catalog connect to succeed");
        status = session.publish_live_objects(source, draft);
        ok &= expect(status.ok, "expected ended unserved catalog publish to succeed: " + status.message);
        ok &= expect(catalog_ended, "expected the catalog subscription to start and end");
        ok &= expect(payload_writes(transport, catalog_payload) == 0,
                     "expected no catalog for a catalog subscription that ended before it was served");
    }

    // A catalog resend that would block stops when its subscription ends:
    // the publisher resets its stream with CANCELLED and does not deliver it.
    {
        const DraftVersion draft = DraftVersion::kDraft16;
        const std::vector<std::uint8_t> catalog_payload = {'C', 'A', 'T'};
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.keep_open_streams = {0};
        std::vector<std::uint8_t> subscriptions = encode_subscribe_message(1, kTestTrackNamespace, "catalog", 1, draft);
        append_bytes(subscriptions, encode_subscribe_message(3, kTestTrackNamespace, "video", 1, draft));
        transport.reads[0].push_back(std::move(subscriptions));
        std::size_t catalog_attempts = 0;
        std::optional<std::uint64_t> resend_stream;
        transport.on_try_write_object =
            [&](MockTransport& current, const MockTransport::ObjectWriteEvent& event) -> ObjectWriteResult {
                if (ends_with(event.bytes, {'V', '2'}) && catalog_attempts == 1) {
                    current.reads[0].push_back(encode_unsubscribe_message(draft, 1));
                    current.reads[0].push_back(encode_subscribe_message(5, kTestTrackNamespace, "catalog", 1, draft));
                }
                if (!ends_with(event.bytes, catalog_payload)) {
                    return {ObjectWriteDisposition::kAccepted, {}};
                }
                ++catalog_attempts;
                if (catalog_attempts == 1) {
                    return {ObjectWriteDisposition::kAccepted, {}};
                }
                // The resend: end its subscription on the first attempt, and
                // admit it only after 20 attempts.
                if (!resend_stream.has_value()) {
                    resend_stream = event.stream_id;
                    current.reads[0].push_back(encode_unsubscribe_message(draft, 5));
                }
                return catalog_attempts < 20
                           ? ObjectWriteResult{ObjectWriteDisposition::kWouldBlock, "media admission budget is full"}
                           : ObjectWriteResult{ObjectWriteDisposition::kAccepted, {}};
            };
        const std::vector<LiveObject> objects = {
            LiveObject{.track_name = "catalog", .group_id = 0, .payload = catalog_payload},
            LiveObject{.track_name = "video", .group_id = 1, .payload = {'V', '1'}},
            LiveObject{.track_name = "video", .group_id = 2, .payload = {'V', '2'}},
            LiveObject{.track_name = "video", .group_id = 3, .payload = {'V', '3'}},
            LiveObject{.track_name = "video", .group_id = 4, .payload = {'V', '4'}},
        };
        std::size_t object_index = 0;
        const LiveObjectSource source = listed_object_source(
            {LiveTrack{.track_name = "catalog"}, LiveTrack{.track_name = "video"}}, objects, object_index);
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "expected cancelled catalog resend connect to succeed");
        status = session.publish_live_objects(source, draft);
        ok &= expect(status.ok, "expected cancelled catalog resend publish to succeed: " + status.message);
        const std::size_t delivered = payload_writes(transport, catalog_payload);
        ok &= expect(delivered == 1, "expected no catalog resend after its subscription ended; delivered " +
                                         std::to_string(delivered));
        ok &= expect(resend_stream.has_value() && reset_with_cancelled(transport, *resend_stream),
                     "expected the cancelled catalog resend stream to be reset with CANCELLED (0x1)");
    }

    // Draft 22 sends each catalog Object as it is read. When the catalog
    // Group's subgroup was reset (its only subscription ended) and a new
    // catalog subscription got the catalog in a new Group, a later delta in
    // the source's Group moves up to that new Group and goes out on its stream.
    {
        constexpr DraftVersion draft = DraftVersion::kDraft22;
        MockTransport transport;
        transport.keep_open_streams = {1, 5, 9};
        transport.reads[3].push_back(encode_draft18_setup_response());
        transport.reads[0].push_back(encode_publish_namespace_ok_message(draft, 0));
        transport.reads[1].push_back(encode_subscribe_message(91, kTestTrackNamespace, "catalog", 1, draft));
        transport.reads[5].push_back(encode_subscribe_message(95, kTestTrackNamespace, "video", 1, draft));
        transport.on_try_write_object =
            [&](MockTransport& current, const MockTransport::ObjectWriteEvent& event) -> ObjectWriteResult {
                if (ends_with(event.bytes, {'V', '1'})) {
                    current.peer_reset_errors.emplace(1, 0x1);
                } else if (ends_with(event.bytes, {'V', '2'})) {
                    current.reads[9].push_back(encode_subscribe_message(99, kTestTrackNamespace, "catalog", 1, draft));
                }
                return {ObjectWriteDisposition::kAccepted, {}};
            };
        const std::vector<LiveObject> objects = {
            LiveObject{.track_name = "catalog", .group_id = 0, .payload = {'C', '0'}, .final_in_subgroup = false},
            LiveObject{.track_name = "video", .group_id = 1, .payload = {'V', '1'}},
            LiveObject{.track_name = "video", .group_id = 2, .payload = {'V', '2'}},
            LiveObject{.track_name = "video", .group_id = 3, .payload = {'V', '3'}},
            LiveObject{.track_name = "catalog", .group_id = 0, .object_id = 1, .payload = {'D', '1'},
                       .final_in_subgroup = false},
            LiveObject{.track_name = "video", .group_id = 4, .payload = {'V', '4'}},
        };
        std::size_t object_index = 0;
        const LiveObjectSource source = listed_object_source(
            {LiveTrack{.track_name = "catalog"}, LiveTrack{.track_name = "video"}}, objects, object_index);
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "expected draft-22 catalog delta connect to succeed");
        status = session.publish_live_objects(source, draft);
        ok &= expect(status.ok, "expected draft-22 catalog delta publish to succeed: " + status.message);
        ok &= expect(payload_writes(transport, {'D', '1'}) == 1 && payload_writes(transport, {'C', '0'}) == 2,
                     "expected the draft-22 delta to go out once, after Object 0 in the new catalog Group; got " +
                         std::to_string(payload_writes(transport, {'D', '1'})) + " deltas and " +
                         std::to_string(payload_writes(transport, {'C', '0'})) + " Objects 0");
        std::vector<std::uint64_t> c0_streams;
        std::optional<std::uint64_t> d1_stream;
        for (const auto& write : transport.writes) {
            if ((write.stream_id & 0x3U) != 0x2U) continue;
            if (ends_with(write.bytes, {'C', '0'})) c0_streams.push_back(write.stream_id);
            if (ends_with(write.bytes, {'D', '1'})) d1_stream = write.stream_id;
        }
        ok &= expect(c0_streams.size() == 2 && d1_stream == c0_streams[1],
                     "expected the draft-22 delta on the new catalog Group's stream");
        const auto groups = data_stream_groups(transport, draft);
        ok &= expect(groups.contains(0) && groups.at(0) == std::vector<std::uint64_t>{0, 1},
                     "expected the draft-22 catalog in Groups 0 and 1 only");
    }

    // The subscriber deadline bounds only the wait for the first
    // subscription. A live publisher whose last subscriber leaves keeps
    // serving past the deadline, so a SUBSCRIBE 1.5 s later, after the 1 s
    // subscriber timeout, is answered.
    {
        const DraftVersion draft = DraftVersion::kDraft16;
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.keep_open_streams = {0};
        transport.reads[0].push_back(encode_subscribe_message(1, kTestTrackNamespace, "video", 1, draft));
        const auto start = std::chrono::steady_clock::now();
        std::atomic<bool> first_object_sent{false};
        std::atomic<bool> subscribed_late{false};
        transport.on_try_write_object =
            [&](MockTransport& current, const MockTransport::ObjectWriteEvent&) -> ObjectWriteResult {
                if (!first_object_sent.exchange(true)) {
                    current.reads[0].push_back(encode_unsubscribe_message(draft, 1));
                }
                return {ObjectWriteDisposition::kAccepted, {}};
            };
        transport.on_read = [&](MockTransport& current, std::uint64_t stream_id) {
            if (stream_id != 0 || subscribed_late.load() || !first_object_sent.load() ||
                std::chrono::steady_clock::now() - start < std::chrono::milliseconds(1500)) {
                return;
            }
            subscribed_late.store(true);
            // The server (relay) Request IDs run 1, 3, ...
            current.reads[0].push_back(encode_subscribe_message(3, kTestTrackNamespace, "video", 1, draft));
        };

        // A live source: Group 1 at once, nothing more until the late
        // SUBSCRIBE, then Groups 2 to 4.
        std::size_t next_group = 1;
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "video"}},
            .next_object = [&]() -> std::optional<LiveObject> {
                if (next_group > 4 || (next_group > 1 && !subscribed_late.load())) {
                    return std::nullopt;
                }
                const std::size_t group = next_group++;
                return LiveObject{.track_name = "video", .group_id = group, .subgroup_id = 0, .object_id = 0,
                                  .payload = {static_cast<std::uint8_t>('@' + group)}};
            },
            .is_finished = [&]() { return next_group > 4; },
        };

        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false,
                            std::chrono::seconds(1));
        ok &= expect(session.connect(endpoint, tls).ok, "expected resubscribe after the timeout connect to succeed");
        std::promise<TransportStatus> result_promise;
        std::future<TransportStatus> result_future = result_promise.get_future();
        std::thread worker([&]() { result_promise.set_value(session.publish_live_objects(source, draft)); });
        const bool returned = result_future.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
        if (!returned) {
            static_cast<void>(session.close(0));
        }
        worker.join();
        ok &= expect(returned, "expected a resubscribe after the timeout to end with its source");
        ok &= expect(subscribed_late.load(), "expected the publisher to still serve after 1.5 s");
        // LARGEST_OBJECT is Group 1, read before the SUBSCRIBE.
        ok &= expect(wrote(transport, 0, openmoq::publisher::transport::encode_subscribe_ok_message(draft, 3, 0, 1, 0, true)),
                     "expected the SUBSCRIBE after the timeout to get SUBSCRIBE_OK");
        ok &= expect(transport.object_write_attempts.size() == 4,
                     "expected the Groups after the late SUBSCRIBE to be delivered; attempted " +
                         std::to_string(transport.object_write_attempts.size()) + " Object writes");
    }

    // After the first subscription, a live source that ends while no
    // subscriber is left still ends the publish: the source keeps being read,
    // and its Objects are dropped, instead of waiting for a subscriber that may
    // never come.
    {
        const DraftVersion draft = DraftVersion::kDraft16;
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.keep_open_streams = {0};
        transport.reads[0].push_back(encode_subscribe_message(1, kTestTrackNamespace, "video", 1, draft));
        bool unsubscribed = false;
        transport.on_try_write_object =
            [&](MockTransport& current, const MockTransport::ObjectWriteEvent&) -> ObjectWriteResult {
                if (!unsubscribed) {
                    unsubscribed = true;
                    current.reads[0].push_back(encode_unsubscribe_message(draft, 1));
                }
                return {ObjectWriteDisposition::kAccepted, {}};
            };
        std::size_t next_group = 1;
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "video"}},
            .next_object = [&]() -> std::optional<LiveObject> {
                if (next_group > 5) {
                    return std::nullopt;
                }
                const std::size_t group = next_group++;
                return LiveObject{.track_name = "video", .group_id = group, .subgroup_id = 0, .object_id = 0,
                                  .payload = {static_cast<std::uint8_t>('@' + group)}};
            },
            .is_finished = [&]() { return next_group > 5; },
        };
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false,
                            std::chrono::seconds(5));
        ok &= expect(session.connect(endpoint, tls).ok, "expected drain-after-unsubscribe connect to succeed");
        std::promise<TransportStatus> result_promise;
        std::future<TransportStatus> result_future = result_promise.get_future();
        std::thread worker([&]() { result_promise.set_value(session.publish_live_objects(source, draft)); });
        const bool returned = result_future.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
        if (!returned) {
            static_cast<void>(session.close(0));
        }
        worker.join();
        ok &= expect(returned, "expected a live publish to end with its source after the last subscriber left");
        ok &= expect(next_group > 5, "expected the source to be read to its end after the last subscriber left");
        ok &= expect(transport.object_write_attempts.size() == 1,
                     "expected no Object after the last subscriber left; attempted " +
                         std::to_string(transport.object_write_attempts.size()) + " Object writes");
    }

    // With await_subscriber_indefinitely, the first subscription has no
    // deadline: here it arrives 1.5 s in, after the 1 s subscriber timeout.
    // Meanwhile the publisher reads and drops the source, so the source is
    // never held back, and keeps the latest catalog for that subscriber.
    {
        const DraftVersion draft = DraftVersion::kDraft16;
        MockTransport transport;
        queue_draft16_scheduling_prefix(transport);
        transport.keep_open_streams = {0};
        const std::vector<LiveObject> objects = {
            LiveObject{.track_name = "catalog", .group_id = 0, .payload = {'O', 'L', 'D'}},
            LiveObject{.track_name = "video", .group_id = 1, .payload = {'V', '1'}},
            LiveObject{.track_name = "catalog", .group_id = 1, .payload = {'N', 'E', 'W'}},
            LiveObject{.track_name = "video", .group_id = 2, .payload = {'V', '2'}},
            LiveObject{.track_name = "video", .group_id = 3, .payload = {'V', '3'}},
        };
        const auto start = std::chrono::steady_clock::now();
        std::atomic<std::size_t> object_index{0};
        std::atomic<bool> subscribed{false};
        transport.on_read = [&](MockTransport& current, std::uint64_t stream_id) {
            if (stream_id != 0 || subscribed.load() || object_index.load() < 4 ||
                std::chrono::steady_clock::now() - start < std::chrono::milliseconds(1500)) {
                return;
            }
            subscribed.store(true);
            std::vector<std::uint8_t> subscriptions =
                encode_subscribe_message(1, kTestTrackNamespace, "catalog", 1, draft);
            append_bytes(subscriptions, encode_subscribe_message(3, kTestTrackNamespace, "video", 1, draft));
            current.reads[0].push_back(std::move(subscriptions));
        };
        LiveObjectSource source{
            .tracks = {LiveTrack{.track_name = "catalog"}, LiveTrack{.track_name = "video"}},
            // The last Group waits for the subscription.
            .next_object = [&]() -> std::optional<LiveObject> {
                const std::size_t index = object_index.load();
                if (index >= objects.size() || (index >= 4 && !subscribed.load())) {
                    return std::nullopt;
                }
                object_index.store(index + 1);
                return objects[index];
            },
            .is_finished = [&]() { return object_index.load() >= objects.size(); },
            .catalog_mode = LiveCatalogMode::kSourceObject,
        };
        MoqtSession session(transport, std::string(kTestTrackNamespace), false, false, false, std::chrono::seconds(1));
        session.set_await_subscriber_indefinitely(true);
        ok &= expect(session.connect(endpoint, tls).ok, "expected unlimited-wait drain connect to succeed");
        std::promise<TransportStatus> result_promise;
        std::future<TransportStatus> result_future = result_promise.get_future();
        std::thread worker([&]() { result_promise.set_value(session.publish_live_objects(source, draft)); });
        const bool returned = result_future.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
        if (!returned) {
            static_cast<void>(session.close(0));
        }
        worker.join();
        ok &= expect(returned && subscribed.load(),
                     "expected an unlimited wait to serve a first subscriber after the subscriber timeout");
        ok &= expect(payload_writes(transport, {'N', 'E', 'W'}) == 1 && payload_writes(transport, {'O', 'L', 'D'}) == 0,
                     "expected the first catalog subscriber to get only the latest catalog");
        ok &= expect(payload_writes(transport, {'V', '1'}) == 0 && payload_writes(transport, {'V', '2'}) == 0 &&
                         payload_writes(transport, {'V', '3'}) == 1,
                     "expected media read before the first subscriber to be dropped");
    }
    ok &= test_live_stdin_catalog_reaches_every_subscriber(endpoint, tls);
    ok &= test_live_stdin_catalog_resume_reports_current_largest(endpoint, tls);
    ok &= test_live_stdin_draft18_subscribe_ok_reports_largest(endpoint, tls);
    ok &= test_live_objects_catalog_late_subscriber(endpoint, tls);

    return ok ? 0 : 1;
}
