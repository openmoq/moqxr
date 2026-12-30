#include "openmoq/publisher/transport/moqt_control_messages.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iostream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

using openmoq::publisher::DraftVersion;
using openmoq::publisher::is_draft18_or_later;
using openmoq::publisher::transport::MaxRequestIdMessage;
using openmoq::publisher::transport::NamespaceMessage;
using openmoq::publisher::transport::PublishError;
using openmoq::publisher::transport::PublishNamespaceOk;
using openmoq::publisher::transport::PublishOk;
using openmoq::publisher::transport::RequestError;
using openmoq::publisher::transport::RequestUpdateDecodeError;
using openmoq::publisher::transport::RequestUpdateMessage;
using openmoq::publisher::transport::ServerSetupMessage;
using openmoq::publisher::transport::SetupMessage;
using openmoq::publisher::transport::SubscribeMessage;
using openmoq::publisher::transport::SubscribeNamespaceMessage;
using openmoq::publisher::transport::SubscribeTracksMessage;
using openmoq::publisher::transport::TrackMessage;
using openmoq::publisher::transport::TransportKind;
using openmoq::publisher::transport::decode_max_request_id_message;
using openmoq::publisher::transport::decode_publish_error;
using openmoq::publisher::transport::decode_publish_ok;
using openmoq::publisher::transport::decode_request_error;
using openmoq::publisher::transport::decode_request_ok;
using openmoq::publisher::transport::decode_request_update_message;
using openmoq::publisher::transport::decode_server_setup_message;
using openmoq::publisher::transport::decode_setup_response_message;
using openmoq::publisher::transport::decode_subscribe_message;
using openmoq::publisher::transport::decode_subscribe_namespace_message;
using openmoq::publisher::transport::decode_subscribe_tracks_message;
using openmoq::publisher::transport::decode_varint;
using openmoq::publisher::transport::encode_namespace_message;
using openmoq::publisher::transport::encode_publish_done_message;
using openmoq::publisher::transport::encode_publish_namespace_done_message;
using openmoq::publisher::transport::encode_request_error_message;
using openmoq::publisher::transport::encode_request_ok_message;
using openmoq::publisher::transport::encode_server_setup_message;
using openmoq::publisher::transport::encode_setup_message;
using openmoq::publisher::transport::encode_subgroup_header;
using openmoq::publisher::transport::encode_subgroup_object;
using openmoq::publisher::transport::encode_subscribe_error_message;
using openmoq::publisher::transport::encode_subscribe_namespace_ok_message;
using openmoq::publisher::transport::encode_subscribe_ok_message;
using openmoq::publisher::transport::encode_track_message;
using openmoq::publisher::transport::next_control_message;

constexpr std::uint64_t kDraft14Version = 0xff00000eULL;
constexpr std::uint64_t kDraft16Version = 0xff000010ULL;
constexpr std::uint64_t kDraft17Version = 0xff000011ULL;
constexpr std::uint64_t kDraft18Version = 0xff000012ULL;

bool expect(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        return false;
    }
    return true;
}

void append_varint(std::vector<std::uint8_t>& out, std::uint64_t value) {
    if (value <= 63) {
        out.push_back(static_cast<std::uint8_t>(value));
    } else if (value <= 16383) {
        out.push_back(static_cast<std::uint8_t>(0x40 | ((value >> 8) & 0x3f)));
        out.push_back(static_cast<std::uint8_t>(value & 0xff));
    } else if (value <= 1073741823ULL) {
        out.push_back(static_cast<std::uint8_t>(0x80 | ((value >> 24) & 0x3f)));
        out.push_back(static_cast<std::uint8_t>((value >> 16) & 0xff));
        out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xff));
        out.push_back(static_cast<std::uint8_t>(value & 0xff));
    } else {
        out.push_back(static_cast<std::uint8_t>(0xc0 | ((value >> 56) & 0x3f)));
        out.push_back(static_cast<std::uint8_t>((value >> 48) & 0xff));
        out.push_back(static_cast<std::uint8_t>((value >> 40) & 0xff));
        out.push_back(static_cast<std::uint8_t>((value >> 32) & 0xff));
        out.push_back(static_cast<std::uint8_t>((value >> 24) & 0xff));
        out.push_back(static_cast<std::uint8_t>((value >> 16) & 0xff));
        out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xff));
        out.push_back(static_cast<std::uint8_t>(value & 0xff));
    }
}

void append_vi64(std::vector<std::uint8_t>& out, std::uint64_t value) {
    if (value <= 127) {
        out.push_back(static_cast<std::uint8_t>(value));
    } else if (value <= 16383) {
        out.push_back(static_cast<std::uint8_t>(0x80 | ((value >> 8) & 0x3f)));
        out.push_back(static_cast<std::uint8_t>(value & 0xff));
    } else if (value <= 2097151ULL) {
        out.push_back(static_cast<std::uint8_t>(0xc0 | ((value >> 16) & 0x1f)));
        out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xff));
        out.push_back(static_cast<std::uint8_t>(value & 0xff));
    } else {
        out.push_back(static_cast<std::uint8_t>(0xe0 | ((value >> 24) & 0x0f)));
        out.push_back(static_cast<std::uint8_t>((value >> 16) & 0xff));
        out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xff));
        out.push_back(static_cast<std::uint8_t>(value & 0xff));
    }
}

bool uses_vi64(DraftVersion draft) {
    return draft == DraftVersion::kDraft17 || is_draft18_or_later(draft);
}

void append_moqint(std::vector<std::uint8_t>& out, DraftVersion draft, std::uint64_t value) {
    uses_vi64(draft) ? append_vi64(out, value) : append_varint(out, value);
}

void append_string(std::vector<std::uint8_t>& out, DraftVersion draft, std::string_view value) {
    append_moqint(out, draft, value.size());
    out.insert(out.end(), value.begin(), value.end());
}

void append_track_namespace(std::vector<std::uint8_t>& out, DraftVersion draft, const std::vector<std::string_view>& tuple) {
    append_moqint(out, draft, tuple.size());
    for (std::string_view part : tuple) {
        append_string(out, draft, part);
    }
}

void append_uint16_length_message(std::vector<std::uint8_t>& out,
                                  std::uint64_t type,
                                  const std::vector<std::uint8_t>& payload) {
    append_varint(out, type);
    out.push_back(static_cast<std::uint8_t>((payload.size() >> 8) & 0xff));
    out.push_back(static_cast<std::uint8_t>(payload.size() & 0xff));
    out.insert(out.end(), payload.begin(), payload.end());
}

// Control message Length: 16 bits before draft-23, vi64 from draft-23.
void append_control_length(std::vector<std::uint8_t>& out, DraftVersion draft, std::size_t length) {
    if (openmoq::publisher::is_draft23_or_later(draft)) {
        append_vi64(out, length);
        return;
    }
    out.push_back(static_cast<std::uint8_t>((length >> 8) & 0xff));
    out.push_back(static_cast<std::uint8_t>(length & 0xff));
}

// A draft-18+ control message: Type, the draft's Length, then the payload.
std::vector<std::uint8_t> frame(DraftVersion draft, std::uint64_t type, const std::vector<std::uint8_t>& payload) {
    std::vector<std::uint8_t> bytes;
    append_moqint(bytes, draft, type);
    append_control_length(bytes, draft, payload.size());
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return bytes;
}

void append_varint_length_message(std::vector<std::uint8_t>& out,
                                  std::uint64_t type,
                                  const std::vector<std::uint8_t>& payload) {
    append_varint(out, type);
    append_varint(out, payload.size());
    out.insert(out.end(), payload.begin(), payload.end());
}

bool read_varint(std::span<const std::uint8_t> bytes, std::size_t& offset, std::uint64_t& value) {
    return decode_varint(bytes, offset, value);
}

bool read_vi64(std::span<const std::uint8_t> bytes, std::size_t& offset, std::uint64_t& value) {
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
    } else if ((first & 0xf8) == 0xf0) {
        length = 5;
        prefix_mask = 0x07;
    } else if ((first & 0xfc) == 0xf8) {
        length = 6;
        prefix_mask = 0x03;
    } else if ((first & 0xfe) == 0xfc) {
        length = 7;
        prefix_mask = 0x01;
    } else if (first == 0xfe) {
        length = 8;
        prefix_mask = 0;
    } else {
        length = 9;
        prefix_mask = 0;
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

bool read_moqint(std::span<const std::uint8_t> bytes,
                 std::size_t& offset,
                 DraftVersion draft,
                 std::uint64_t& value) {
    return uses_vi64(draft) ? read_vi64(bytes, offset, value) : read_varint(bytes, offset, value);
}

bool read_string(std::span<const std::uint8_t> bytes,
                 std::size_t& offset,
                 std::size_t end,
                 DraftVersion draft,
                 std::string& value) {
    std::uint64_t length = 0;
    if (!read_moqint(bytes, offset, draft, length) || offset + length > end) {
        return false;
    }
    value.assign(reinterpret_cast<const char*>(bytes.data() + offset), static_cast<std::size_t>(length));
    offset += static_cast<std::size_t>(length);
    return true;
}

bool read_track_namespace(std::span<const std::uint8_t> bytes,
                          std::size_t& offset,
                          std::size_t end,
                          DraftVersion draft,
                          std::vector<std::string>& tuple) {
    std::uint64_t count = 0;
    if (!read_moqint(bytes, offset, draft, count)) {
        return false;
    }
    tuple.clear();
    for (std::uint64_t i = 0; i < count; ++i) {
        std::string part;
        if (!read_string(bytes, offset, end, draft, part)) {
            return false;
        }
        tuple.push_back(part);
    }
    return true;
}

struct Uint16Frame {
    std::uint64_t type = 0;
    std::size_t payload_offset = 0;
    std::size_t payload_end = 0;
};

bool read_uint16_frame(std::span<const std::uint8_t> bytes, Uint16Frame& frame) {
    auto read_with = [&](auto reader) {
        std::size_t offset = 0;
        if (!reader(bytes, offset, frame.type) || offset + 2 > bytes.size()) {
            return false;
        }
        const std::size_t payload_length =
            (static_cast<std::size_t>(bytes[offset]) << 8) | static_cast<std::size_t>(bytes[offset + 1]);
        offset += 2;
        if (offset + payload_length != bytes.size()) {
            return false;
        }
        frame.payload_offset = offset;
        frame.payload_end = offset + payload_length;
        return true;
    };
    return read_with(read_varint) || read_with(read_vi64);
}

bool expect_uint16_frame(std::span<const std::uint8_t> bytes,
                         std::uint64_t expected_type,
                         Uint16Frame& frame,
                         const std::string& label) {
    return expect(read_uint16_frame(bytes, frame), label + " frame parses") &&
           expect(frame.type == expected_type, label + " type");
}

bool expect_varint_frame(std::span<const std::uint8_t> bytes,
                         std::uint64_t expected_type,
                         Uint16Frame& frame,
                         const std::string& label) {
    std::size_t offset = 0;
    std::uint64_t payload_length = 0;
    return expect(read_varint(bytes, offset, frame.type), label + " type parses") &&
           expect(frame.type == expected_type, label + " type") &&
           expect(read_varint(bytes, offset, payload_length), label + " length parses") &&
           expect(offset + payload_length == bytes.size(), label + " length fits") &&
           [&]() {
               frame.payload_offset = offset;
               frame.payload_end = offset + static_cast<std::size_t>(payload_length);
               return true;
           }();
}

std::uint64_t draft_version_number(DraftVersion draft) {
    switch (draft) {
        case DraftVersion::kDraft14:
            return kDraft14Version;
        case DraftVersion::kDraft16:
            return kDraft16Version;
        case DraftVersion::kDraft17:
            return kDraft17Version;
        case DraftVersion::kDraft18:
            return kDraft18Version;
        case DraftVersion::kDraft21:
            return 0xff000015ULL;
        case DraftVersion::kDraft22:
            return 0xff000016ULL;
        case DraftVersion::kDraft23:
            return 0xff000017ULL;
    }
    return 0;
}

std::string draft_label(DraftVersion draft) {
    switch (draft) {
        case DraftVersion::kDraft14:
            return "draft-14";
        case DraftVersion::kDraft16:
            return "draft-16";
        case DraftVersion::kDraft17:
            return "draft-17";
        case DraftVersion::kDraft18:
            return "draft-18";
        case DraftVersion::kDraft21:
            return "draft-21";
        case DraftVersion::kDraft22:
            return "draft-22";
        case DraftVersion::kDraft23:
            return "draft-23";
    }
    return "unknown";
}

void append_message_uint8(std::vector<std::uint8_t>& out, DraftVersion draft, std::uint8_t value) {
    // draft-17 and draft-18 define FORWARD (0x10), SUBSCRIBER_PRIORITY (0x20)
    // and GROUP_ORDER (0x22) as uint8; earlier drafts encode them as varints.
    if (draft == DraftVersion::kDraft17 || is_draft18_or_later(draft)) {
        out.push_back(value);
    } else {
        append_moqint(out, draft, value);
    }
}

// Optional off-spec encodings for the uint8 message parameters, used by the
// negative tests below: a two-byte varint where draft-17/18 require a single
// uint8 byte.
struct SubscribeParamEncoding {
    bool priority_as_varint = false;     // vi64 0x80 0xC8 instead of the uint8 byte 200
    bool group_order_as_varint = false;  // vi64 0x80 0x01 instead of the uint8 byte 1
};

std::vector<std::uint8_t> build_subscribe_message(DraftVersion draft, SubscribeParamEncoding encoding = {}) {
    std::vector<std::uint8_t> payload;
    append_moqint(payload, draft, 77);
    if (draft == DraftVersion::kDraft17) {
        append_moqint(payload, draft, 0);  // required request id delta
    }
    append_track_namespace(payload, draft, {"live", "alpha"});
    append_string(payload, draft, "catalog");

    if (draft == DraftVersion::kDraft14) {
        payload.push_back(128);  // subscriber priority
        payload.push_back(1);    // ascending group order
        payload.push_back(1);    // forward
        append_varint(payload, 3);
        append_varint(payload, 9);
        append_varint(payload, 4);
        append_varint(payload, 0);
    } else {
        append_moqint(payload, draft, 4);   // parameter count
        append_moqint(payload, draft, 16);  // FORWARD, delta from 0x00
        append_message_uint8(payload, draft, 1);
        append_moqint(payload, draft, 16);  // SUBSCRIBER_PRIORITY, delta from 0x10 to 0x20
        if (encoding.priority_as_varint) {
            payload.push_back(0x80);
            payload.push_back(200);
        } else {
            append_message_uint8(payload, draft, 200);
        }
        append_moqint(payload, draft, 1);   // SUBSCRIPTION_FILTER, delta from 0x20 to 0x21
        std::vector<std::uint8_t> filter;
        append_moqint(filter, draft, 3);
        append_moqint(filter, draft, 9);
        append_moqint(filter, draft, 4);
        append_moqint(payload, draft, filter.size());
        payload.insert(payload.end(), filter.begin(), filter.end());
        append_moqint(payload, draft, 1);   // GROUP_ORDER, delta from 0x21 to 0x22
        if (encoding.group_order_as_varint) {
            payload.push_back(0x80);
            payload.push_back(1);
        } else {
            append_message_uint8(payload, draft, 1);
        }
    }

    std::vector<std::uint8_t> bytes;
    append_uint16_length_message(bytes, 0x03, payload);
    return bytes;
}

// SUBSCRIBE (draft-16+) carrying DELIVERY_TIMEOUT (0x02) and, when requested,
// draft-18 SUBGROUP_DELIVERY_TIMEOUT (0x06), ahead of the usual FORWARD /
// SUBSCRIBER_PRIORITY / SUBSCRIPTION_FILTER / GROUP_ORDER set.
std::vector<std::uint8_t> build_subscribe_message_with_delivery_timeouts(DraftVersion draft,
                                                                         std::uint64_t object_timeout_ms,
                                                                         std::uint64_t subgroup_timeout_ms,
                                                                         bool include_subgroup_timeout = false) {
    std::vector<std::uint8_t> payload;
    append_moqint(payload, draft, 77);
    append_track_namespace(payload, draft, {"live", "alpha"});
    append_string(payload, draft, "catalog");
    const bool with_subgroup = include_subgroup_timeout || subgroup_timeout_ms != 0;
    append_moqint(payload, draft, with_subgroup ? 6 : 5);  // parameter count
    append_moqint(payload, draft, 0x02);                   // DELIVERY_TIMEOUT, delta from 0x00
    append_moqint(payload, draft, object_timeout_ms);
    std::uint64_t previous = 0x02;
    if (with_subgroup) {
        append_moqint(payload, draft, 0x06 - previous);    // SUBGROUP_DELIVERY_TIMEOUT
        append_moqint(payload, draft, subgroup_timeout_ms);
        previous = 0x06;
    }
    append_moqint(payload, draft, 0x10 - previous);  // FORWARD
    append_message_uint8(payload, draft, 1);
    append_moqint(payload, draft, 0x20 - 0x10);  // SUBSCRIBER_PRIORITY
    append_message_uint8(payload, draft, 200);
    append_moqint(payload, draft, 1);            // SUBSCRIPTION_FILTER
    std::vector<std::uint8_t> filter;
    append_moqint(filter, draft, 3);
    append_moqint(filter, draft, 9);
    append_moqint(filter, draft, 4);
    append_moqint(payload, draft, filter.size());
    payload.insert(payload.end(), filter.begin(), filter.end());
    append_moqint(payload, draft, 1);            // GROUP_ORDER
    append_message_uint8(payload, draft, 1);

    std::vector<std::uint8_t> bytes;
    append_uint16_length_message(bytes, 0x03, payload);
    return bytes;
}

// PUBLISH_OK (draft-16+) carrying OBJECT_DELIVERY_TIMEOUT (0x02) and, when
// requested, SUBGROUP_DELIVERY_TIMEOUT (0x06, draft-18).
std::vector<std::uint8_t> build_publish_ok_message_with_delivery_timeouts(DraftVersion draft,
                                                                          std::uint64_t object_timeout_ms,
                                                                          std::uint64_t subgroup_timeout_ms,
                                                                          bool include_subgroup_timeout = false) {
    std::vector<std::uint8_t> payload;
    if (!is_draft18_or_later(draft)) {
        append_moqint(payload, draft, 55);
    }
    const bool with_subgroup = include_subgroup_timeout || subgroup_timeout_ms != 0;
    append_moqint(payload, draft, with_subgroup ? 6 : 5);  // parameter count
    append_moqint(payload, draft, 0x02);                   // OBJECT_DELIVERY_TIMEOUT
    append_moqint(payload, draft, object_timeout_ms);
    std::uint64_t previous = 0x02;
    if (with_subgroup) {
        append_moqint(payload, draft, 0x06 - previous);    // SUBGROUP_DELIVERY_TIMEOUT
        append_moqint(payload, draft, subgroup_timeout_ms);
        previous = 0x06;
    }
    append_moqint(payload, draft, 0x10 - previous);        // FORWARD
    append_message_uint8(payload, draft, 1);
    append_moqint(payload, draft, 0x20 - 0x10);            // SUBSCRIBER_PRIORITY
    append_message_uint8(payload, draft, 200);
    append_moqint(payload, draft, 1);                      // SUBSCRIPTION_FILTER
    std::vector<std::uint8_t> filter;
    append_moqint(filter, draft, 3);
    append_moqint(filter, draft, 12);
    append_moqint(filter, draft, 5);
    append_moqint(payload, draft, filter.size());
    payload.insert(payload.end(), filter.begin(), filter.end());
    append_moqint(payload, draft, 1);                      // GROUP_ORDER
    append_message_uint8(payload, draft, 1);

    std::vector<std::uint8_t> bytes;
    append_moqint(bytes, draft, is_draft18_or_later(draft) ? 0x07 : 0x1e);
    append_control_length(bytes, draft, payload.size());
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return bytes;
}

std::vector<std::uint8_t> build_subscribe_namespace_message(DraftVersion draft) {
    std::vector<std::uint8_t> payload;
    append_moqint(payload, draft, 91);
    append_track_namespace(payload, draft, {"live", "alpha"});
    if (draft == DraftVersion::kDraft16) {
        append_moqint(payload, draft, 1);  // subscribe options
    }
    append_moqint(payload, draft, 0);  // parameters

    std::vector<std::uint8_t> bytes;
    append_moqint(bytes, draft, is_draft18_or_later(draft) ? 0x50 : 0x11);
    if (draft == DraftVersion::kDraft16 || is_draft18_or_later(draft)) {
        append_control_length(bytes, draft, payload.size());
    } else {
        append_varint(bytes, payload.size());
    }
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return bytes;
}

enum class ForwardEncoding {
    kUint8,      // spec-conformant single byte
    kVarint,     // vi64 0x80 0x01: two-byte varint where draft-18 requires uint8
    kTruncated,  // parameter type present but the value byte is missing
};

std::vector<std::uint8_t> build_subscribe_tracks_message(ForwardEncoding forward_encoding = ForwardEncoding::kUint8) {
    constexpr DraftVersion draft = DraftVersion::kDraft18;
    std::vector<std::uint8_t> payload;
    append_moqint(payload, draft, 93);
    append_track_namespace(payload, draft, {"live", "alpha"});
    append_moqint(payload, draft, 1);     // one parameter
    append_moqint(payload, draft, 0x10);  // FORWARD
    switch (forward_encoding) {
        case ForwardEncoding::kUint8:
            append_message_uint8(payload, draft, 0);
            break;
        case ForwardEncoding::kVarint:
            payload.push_back(0x80);
            payload.push_back(1);
            break;
        case ForwardEncoding::kTruncated:
            break;
    }

    std::vector<std::uint8_t> bytes;
    append_moqint(bytes, draft, 0x51);
    append_control_length(bytes, draft, payload.size());
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return bytes;
}

std::vector<std::uint8_t> build_request_update_message(DraftVersion draft,
                                                       bool include_group_order = false,
                                                       bool zero_draft16_timeout = false) {
    std::vector<std::uint8_t> payload;
    append_moqint(payload, draft, 101);
    if (draft == DraftVersion::kDraft16) {
        append_moqint(payload, draft, 77);
    }

    const std::uint64_t parameter_count =
        (is_draft18_or_later(draft) ? 6 : 5) + (include_group_order ? 1 : 0);
    append_moqint(payload, draft, parameter_count);
    std::uint64_t previous_type = 0;
    auto append_numeric = [&](std::uint64_t type, std::uint64_t value) {
        append_moqint(payload, draft, type - previous_type);
        if (is_draft18_or_later(draft) &&
            (type == 0x10 || type == 0x20 || type == 0x22)) {
            payload.push_back(static_cast<std::uint8_t>(value));
        } else {
            append_moqint(payload, draft, value);
        }
        previous_type = type;
    };

    append_numeric(0x02, zero_draft16_timeout ? 0 : 900);
    if (is_draft18_or_later(draft)) {
        append_numeric(0x06, 250);
    }
    append_numeric(0x10, 1);
    append_numeric(0x20, 200);

    append_moqint(payload, draft, 0x21 - previous_type);
    std::vector<std::uint8_t> filter;
    append_moqint(filter, draft, 0x04);
    append_moqint(filter, draft, 12);
    append_moqint(filter, draft, 5);
    // Draft-16 carries an absolute End Group; drafts 17/18 carry End Group
    // Delta from the Start Group (§5.1.2), so End Group 20 is delta 8.
    append_moqint(filter, draft, draft == DraftVersion::kDraft16 ? 20 : 8);
    append_moqint(payload, draft, filter.size());
    payload.insert(payload.end(), filter.begin(), filter.end());
    previous_type = 0x21;
    if (include_group_order) {
        append_numeric(0x22, 1);
    }
    append_numeric(0x32, 21);

    std::vector<std::uint8_t> bytes;
    append_moqint(bytes, draft, 0x02);
    append_control_length(bytes, draft, payload.size());
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return bytes;
}

std::vector<std::uint8_t> build_request_update_parameter_edge_case(
    DraftVersion draft,
    std::size_t authorization_token_count,
    bool include_expires,
    bool malformed_authorization_token = false) {
    std::vector<std::uint8_t> payload;
    append_moqint(payload, draft, 101);
    if (draft == DraftVersion::kDraft16) {
        append_moqint(payload, draft, 77);
    }
    append_moqint(payload,
                  draft,
                  authorization_token_count + (include_expires ? 1 : 0));

    std::uint64_t previous_type = 0;
    for (std::size_t index = 0; index < authorization_token_count; ++index) {
        append_moqint(payload, draft, 0x03 - previous_type);
        std::vector<std::uint8_t> token;
        // USE_VALUE carries a token type followed by the token value.
        append_moqint(token, draft, malformed_authorization_token ? 0x01 : 0x03);
        if (!malformed_authorization_token) {
            append_moqint(token, draft, 0);
            token.push_back(static_cast<std::uint8_t>('a' + index));
        }
        append_moqint(payload, draft, token.size());
        payload.insert(payload.end(), token.begin(), token.end());
        previous_type = 0x03;
    }
    if (include_expires) {
        append_moqint(payload, draft, 0x08 - previous_type);
        append_moqint(payload, draft, 500);
    }

    std::vector<std::uint8_t> bytes;
    append_moqint(bytes, draft, 0x02);
    append_control_length(bytes, draft, payload.size());
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return bytes;
}

std::vector<std::uint8_t> build_request_update_duplicate_parameter(
    DraftVersion draft) {
    std::vector<std::uint8_t> payload;
    append_moqint(payload, draft, 101);
    if (draft == DraftVersion::kDraft16) {
        append_moqint(payload, draft, 77);
    }
    append_moqint(payload, draft, 2);
    append_moqint(payload, draft, 0x10);
    if (is_draft18_or_later(draft)) {
        payload.push_back(1);
    } else {
        append_moqint(payload, draft, 1);
    }
    append_moqint(payload, draft, 0);
    if (is_draft18_or_later(draft)) {
        payload.push_back(1);
    } else {
        append_moqint(payload, draft, 1);
    }

    std::vector<std::uint8_t> bytes;
    append_moqint(bytes, draft, 0x02);
    append_control_length(bytes, draft, payload.size());
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return bytes;
}

std::vector<std::uint8_t> build_draft18_request_update_delta_overflow() {
    std::vector<std::uint8_t> payload;
    append_moqint(payload, DraftVersion::kDraft18, 101);
    append_moqint(payload, DraftVersion::kDraft18, 2);
    append_moqint(payload, DraftVersion::kDraft18, 0x32);
    append_moqint(payload, DraftVersion::kDraft18, 1);
    // The nine-byte VI64 form below is UINT64_MAX. Adding it to the
    // preceding parameter type would overflow instead of advancing the
    // required monotonically ordered type sequence.
    payload.insert(payload.end(), 9, 0xff);

    std::vector<std::uint8_t> bytes;
    append_moqint(bytes, DraftVersion::kDraft18, 0x02);
    append_control_length(bytes, DraftVersion::kDraft18, payload.size());
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return bytes;
}

std::vector<std::uint8_t> build_publish_ok_message(DraftVersion draft) {
    std::vector<std::uint8_t> payload;
    if (!is_draft18_or_later(draft)) {
        append_moqint(payload, draft, 55);
    }
    if (draft == DraftVersion::kDraft14) {
        payload.push_back(1);    // forward
        payload.push_back(128);  // subscriber priority
        payload.push_back(1);    // group order
        append_varint(payload, 3);
        append_varint(payload, 12);
        append_varint(payload, 5);
        append_varint(payload, 0);
    } else {
        append_moqint(payload, draft, 4);   // parameter count
        append_moqint(payload, draft, 16);  // FORWARD
        append_message_uint8(payload, draft, 1);
        append_moqint(payload, draft, 16);  // SUBSCRIBER_PRIORITY
        append_message_uint8(payload, draft, 200);
        append_moqint(payload, draft, 1);   // SUBSCRIPTION_FILTER
        std::vector<std::uint8_t> filter;
        append_moqint(filter, draft, 3);
        append_moqint(filter, draft, 12);
        append_moqint(filter, draft, 5);
        append_moqint(payload, draft, filter.size());
        payload.insert(payload.end(), filter.begin(), filter.end());
        append_moqint(payload, draft, 1);   // GROUP_ORDER
        append_message_uint8(payload, draft, 1);
    }

    std::vector<std::uint8_t> bytes;
    if (draft == DraftVersion::kDraft14) {
        append_varint_length_message(bytes, 0x1e, payload);
    } else {
        append_moqint(bytes, draft, is_draft18_or_later(draft) ? 0x07 : 0x1e);
        append_control_length(bytes, draft, payload.size());
        bytes.insert(bytes.end(), payload.begin(), payload.end());
    }
    return bytes;
}

std::vector<std::uint8_t> build_publish_error_message(DraftVersion draft) {
    std::vector<std::uint8_t> payload;
    append_varint(payload, 55);
    append_varint(payload, 2);
    append_string(payload, draft, "nope");

    std::vector<std::uint8_t> bytes;
    if (draft == DraftVersion::kDraft14) {
        append_varint_length_message(bytes, 0x1f, payload);
    } else {
        append_uint16_length_message(bytes, 0x1f, payload);
    }
    return bytes;
}

bool test_setup_serdes_for_all_drafts() {
    bool ok = true;
    for (DraftVersion draft : {DraftVersion::kDraft14, DraftVersion::kDraft16, DraftVersion::kDraft17, DraftVersion::kDraft18}) {
        const std::string label = draft_label(draft) + " setup";
        const SetupMessage setup{
            .draft = draft,
            .transport = TransportKind::kRawQuic,
            .authority = "relay.example.com:4433",
            .path = "/moq/live",
            .max_request_id = 32,
        };
        const std::vector<std::uint8_t> bytes = encode_setup_message(setup);
        Uint16Frame frame;
        ok &= expect_uint16_frame(bytes, uses_vi64(draft) ? 0x2f00 : 0x20, frame, label);

        std::size_t offset = frame.payload_offset;
        if (uses_vi64(draft)) {
            bool saw_path = false;
            bool saw_authority = false;
            std::uint64_t previous_option_type = 0;
            std::uint64_t option_index = 0;
            while (offset < frame.payload_end) {
                std::uint64_t option_delta = 0;
                std::uint64_t option_length = 0;
                ok &= expect(read_moqint(bytes, offset, draft, option_delta), label + " option delta type");
                if (option_index == 0) {
                    ok &= expect(option_delta == 0x01, label + " first setup option is PATH delta");
                } else if (option_index == 1) {
                    ok &= expect(option_delta == 0x04, label + " second setup option is AUTHORITY delta");
                }
                const std::uint64_t option_type = previous_option_type + option_delta;
                ok &= expect(read_moqint(bytes, offset, draft, option_length), label + " option length");
                ok &= expect(offset + option_length <= frame.payload_end, label + " option length fits");
                saw_path = saw_path || option_type == 0x01;
                saw_authority = saw_authority || option_type == 0x05;
                offset += static_cast<std::size_t>(option_length);
                previous_option_type = option_type;
                ++option_index;
            }
            ok &= expect(saw_path, label + " path option placement");
            ok &= expect(saw_authority, label + " authority option placement");
        } else {
            if (draft == DraftVersion::kDraft14) {
                std::uint64_t version_count = 0;
                std::uint64_t version = 0;
                ok &= expect(read_varint(bytes, offset, version_count) && version_count == 1, label + " version count");
                ok &= expect(read_varint(bytes, offset, version) && version == draft_version_number(draft), label + " version");
            }
            std::uint64_t parameter_count = 0;
            ok &= expect(read_varint(bytes, offset, parameter_count) && parameter_count == 3, label + " parameter count");
            ok &= expect(offset == frame.payload_end || parameter_count == 3, label + " payload remains valid");
        }

        const std::vector<std::uint8_t> server_bytes =
            uses_vi64(draft)
                ? encode_setup_message({.draft = draft, .transport = TransportKind::kWebTransport})
                : encode_server_setup_message({.draft = draft, .max_request_id = 32});
        ServerSetupMessage server;
        ok &= expect(decode_setup_response_message(server_bytes, draft, server), label + " setup response decode");
        ok &= expect(server.draft == draft, label + " server setup draft");
        if (!uses_vi64(draft)) {
            ok &= expect(server.max_request_id == 32, label + " server setup max request id");
        }
    }
    ServerSetupMessage legacy_server_setup;
    ok &= expect(!decode_setup_response_message(encode_server_setup_message({.draft = DraftVersion::kDraft16}),
                                                DraftVersion::kDraft18,
                                                legacy_server_setup),
                 "draft-18 setup response rejects legacy SERVER_SETUP");

    const std::vector<std::uint8_t> relay_setup_with_unknown_even_option{
        0xaf, 0x00, 0x00, 0x02, 0x02, 0x64,
    };
    ServerSetupMessage relay_server_setup;
    ok &= expect(decode_setup_response_message(relay_setup_with_unknown_even_option,
                                               DraftVersion::kDraft18,
                                               relay_server_setup),
                 "draft-18 setup response ignores unknown even option");
    return ok;
}

// MOQT_IMPLEMENTATION (option/parameter 0x07, drafts 14-23 section "MOQT
// IMPLEMENTATION") is the last option in SETUP, and is absent unless asked for.
bool test_setup_implementation_option() {
    bool ok = true;
    const std::string implementation = "openmoq-publisher/0.4.12";
    for (DraftVersion draft : {DraftVersion::kDraft14, DraftVersion::kDraft16, DraftVersion::kDraft17,
                               DraftVersion::kDraft18, DraftVersion::kDraft21, DraftVersion::kDraft22,
                               DraftVersion::kDraft23}) {
        for (TransportKind transport : {TransportKind::kRawQuic, TransportKind::kWebTransport}) {
            const bool raw = transport == TransportKind::kRawQuic;
            const std::string label = draft_label(draft) + (raw ? " raw" : " webtransport") + " MOQT_IMPLEMENTATION";
            SetupMessage setup{
                .draft = draft,
                .transport = transport,
                .authority = "relay.example.com:4433",
                .path = "/moq/live",
                .max_request_id = 32,
            };
            const std::vector<std::uint8_t> without = encode_setup_message(setup);
            setup.implementation = implementation;
            const std::vector<std::uint8_t> with = encode_setup_message(setup);

            const auto contains_implementation = [&](const std::vector<std::uint8_t>& bytes) {
                return std::search(bytes.begin(), bytes.end(), implementation.begin(), implementation.end()) !=
                       bytes.end();
            };
            ok &= expect(!contains_implementation(without), label + " is not sent by default");
            ok &= expect(contains_implementation(with), label + " is sent when requested");
            std::size_t message_size = 0;
            ok &= expect(next_control_message(without, draft, message_size) && message_size == without.size(),
                         label + " default SETUP frames exactly");
            ok &= expect(next_control_message(with, draft, message_size) && message_size == with.size(),
                         label + " SETUP frames exactly with the option");
            if (with.size() < implementation.size() + 2) continue;

            // The option closes the message: [type or delta][length][value].
            const std::size_t value_at = with.size() - implementation.size();
            ok &= expect(std::equal(implementation.begin(), implementation.end(), with.begin() + value_at),
                         label + " value ends the SETUP message");
            ok &= expect(with[value_at - 1] == implementation.size(), label + " value is length prefixed");
            // Draft 14 and 15+ differ: 14 and 16 send a parameter count, 16 and 17+ delta-encode the type.
            std::uint8_t expected_type = 0x07;
            if (draft == DraftVersion::kDraft16) expected_type = raw ? 2 : 5;  // after AUTHORITY (5) or MAX_REQUEST_ID (2)
            if (draft != DraftVersion::kDraft14 && draft != DraftVersion::kDraft16) expected_type = raw ? 2 : 7;  // after AUTHORITY or from 0
            ok &= expect(with[value_at - 2] == expected_type, label + " option type is 0x07");

            if (draft == DraftVersion::kDraft14 || draft == DraftVersion::kDraft16) {
                const auto parameter_count = [&](const std::vector<std::uint8_t>& bytes) {
                    Uint16Frame frame;
                    std::size_t offset = 0;
                    std::uint64_t count = 0;
                    std::uint64_t scratch = 0;
                    if (!expect_uint16_frame(bytes, 0x20, frame, label + " frame")) return std::uint64_t{0};
                    offset = frame.payload_offset;
                    if (draft == DraftVersion::kDraft14) {
                        read_varint(bytes, offset, scratch);  // version count
                        read_varint(bytes, offset, scratch);  // version
                    }
                    read_varint(bytes, offset, count);
                    return count;
                };
                ok &= expect(parameter_count(with) == parameter_count(without) + 1,
                             label + " parameter count includes the option");
            }
        }
    }
    return ok;
}

// Draft 23 section 12.2 names the session termination code for each malformed input.
// The decoders still only say "no", but record why, for take_decode_fault().
bool test_track_status_and_fetch_messages() {
    using namespace openmoq::publisher::transport;
    bool ok = true;
    constexpr DraftVersion draft = DraftVersion::kDraft18;

    // TRACK_STATUS has the SUBSCRIBE layout under type 0xD (section 10.14).
    const auto subscribe_layout = [](std::uint8_t type) {
        std::vector<std::uint8_t> body{5, 1, 7, 'i', 'n', 't', 'e', 'r', 'o', 'p', 6, 'v', 'i', 'd', 'e', '_', '1', 0};
        std::vector<std::uint8_t> message{type, 0, static_cast<std::uint8_t>(body.size())};
        message.insert(message.end(), body.begin(), body.end());
        return message;
    };
    const auto track_status = subscribe_layout(0x0d);
    SubscribeMessage decoded;
    ok &= expect(decode_track_status_message(track_status, draft, decoded), "draft-18 TRACK_STATUS decodes");
    ok &= expect(decoded.request_id == 5 && decoded.track_name == "vide_1", "TRACK_STATUS fields decode");
    ok &= expect(!decode_track_status_message(track_status, DraftVersion::kDraft16, decoded),
                 "TRACK_STATUS decodes only on drafts 18 and later");
    ok &= expect(!decode_track_status_message(subscribe_layout(0x03), draft, decoded),
                 "a SUBSCRIBE is not a TRACK_STATUS");

    // Joining FETCH: Request ID 7, relative (0x2), joining request 1, start 0, no parameters.
    const std::vector<std::uint8_t> joining{0x16, 0, 5, 7, 2, 1, 0, 0};
    FetchMessage fetch;
    ok &= expect(decode_fetch_message(joining, draft, fetch), "draft-18 Joining FETCH decodes");
    ok &= expect(fetch.request_id == 7 && fetch.fetch_type == 2 && fetch.joining_request_id == 1 &&
                     fetch.joining_start == 0,
                 "Joining FETCH fields decode");
    ok &= expect(!decode_fetch_message(joining, DraftVersion::kDraft22, fetch), "FETCH decodes only on draft 18");
    // Standalone FETCH: Request ID 9, type 0x1, namespace "interop", track
    // "catalog", Start {2, 1}, End {3, 0}, no parameters.
    const std::vector<std::uint8_t> standalone{0x16, 0, 24, 9, 1, 1, 7, 'i', 'n', 't', 'e', 'r', 'o', 'p',
                                               7, 'c', 'a', 't', 'a', 'l', 'o', 'g', 2, 1, 3, 0, 0};
    FetchMessage standalone_fetch;
    ok &= expect(decode_fetch_message(standalone, draft, standalone_fetch), "draft-18 standalone FETCH decodes");
    ok &= expect(standalone_fetch.request_id == 9 && standalone_fetch.fetch_type == 1 &&
                     standalone_fetch.track_namespace == std::vector<std::string>{"interop"} &&
                     standalone_fetch.track_name == "catalog" && standalone_fetch.start_group == 2 &&
                     standalone_fetch.start_object == 1 && standalone_fetch.end_group == 3 &&
                     standalone_fetch.end_object == 0,
                 "standalone FETCH fields decode");
    const std::vector<std::uint8_t> bad_type{0x16, 0, 4, 7, 4, 0, 0};
    ok &= expect(!decode_fetch_message(bad_type, draft, fetch), "an unknown Fetch Type does not decode");
    const std::vector<std::uint8_t> trailing{0x16, 0, 6, 7, 2, 1, 0, 0, 0};
    ok &= expect(!decode_fetch_message(trailing, draft, fetch), "trailing bytes in FETCH do not decode");

    // FETCH_OK: End Of Track 0, End Location {0, 1}, no parameters.
    ok &= expect(encode_fetch_ok_message(draft, false, 0, 1) ==
                     std::vector<std::uint8_t>({0x18, 0, 4, 0, 0, 1, 0}),
                 "FETCH_OK encodes End Of Track, End Location and an empty parameter list");
    return ok;
}

bool test_draft23_decode_faults() {
    using openmoq::publisher::transport::GoawayMessage;
    using openmoq::publisher::transport::decode_goaway_message;
    using openmoq::publisher::transport::diagnose_malformed_request;
    using openmoq::publisher::transport::take_decode_fault;
    using openmoq::publisher::transport::validate_publisher_datagram;
    using Bytes = std::vector<std::uint8_t>;
    bool ok = true;
    constexpr DraftVersion d23 = DraftVersion::kDraft23;

    const auto vi = [](std::uint64_t value) {
        Bytes bytes;
        if (value == std::numeric_limits<std::uint64_t>::max()) {
            bytes.assign(9, 0xff);
        } else {
            append_vi64(bytes, value);
        }
        return bytes;
    };
    const auto cat = [](std::initializer_list<Bytes> parts) {
        Bytes result;
        for (const auto& part : parts) result.insert(result.end(), part.begin(), part.end());
        return result;
    };
    const auto text = [](std::string_view value) { return Bytes(value.begin(), value.end()); };
    const auto field = [&](const Bytes& value) { return cat({vi(value.size()), value}); };
    const auto msg = [&](std::uint64_t type, const Bytes& body) { return cat({vi(type), vi(body.size()), body}); };
    const auto names = [&](const std::vector<Bytes>& fields) {
        Bytes result = vi(fields.size());
        for (const auto& value : fields) result = cat({result, field(value)});
        return result;
    };
    const std::vector<Bytes> media{text("media")};
    const auto subscribe = [&](const std::vector<Bytes>& fields, const Bytes& parameters) {
        return msg(0x03, cat({vi(1), names(fields), field(text("track")), parameters}));
    };
    const auto one_parameter = [&](std::uint64_t type, const Bytes& value) { return cat({vi(1), vi(type), value}); };

    // SUBSCRIBE: Track Namespace (8.7) and Message Parameters (9.19).
    const std::vector<std::pair<std::string, std::pair<Bytes, std::uint64_t>>> subscribe_faults{
        {"empty namespace field", {subscribe({Bytes{}}, vi(0)), 0x302}},
        {"33 namespace fields", {subscribe(std::vector<Bytes>(33, text("a")), vi(0)), 0x302}},
        {"namespace field over 4096 bytes", {subscribe({Bytes(4100, 'a')}, vi(0)), 0x401}},
        {"unknown parameter", {subscribe(media, one_parameter(0x7e, vi(1))), 0x305}},
        {"LARGEST_OBJECT outside SUBSCRIBE", {subscribe(media, one_parameter(9, cat({vi(2), Bytes{0, 0}}))), 0x305}},
        {"GROUP_ORDER 7", {subscribe(media, one_parameter(0x22, Bytes{7})), 0x305}},
        {"PAUSED 2", {subscribe(media, one_parameter(0x11, Bytes{2})), 0x305}},
        {"INCLUDE_PROPERTIES 2", {subscribe(media, one_parameter(0x35, Bytes{2})), 0x305}},
        {"LOCATION_FILTER type 9", {subscribe(media, one_parameter(0x21, vi(9))), 0x305}},
        {"LOCATION_FILTER start plus delta overflows",
         {subscribe(media, one_parameter(0x21, cat({vi(3), vi(std::numeric_limits<std::uint64_t>::max()), vi(0), vi(1)}))),
          0x400}},
        {"FILL_PARAMETERS with a parameter it may not carry",
         {subscribe(media, one_parameter(0x23, cat({vi(1), vi(2), vi(5)}))), 0x305}},
        {"repeated GROUP_ORDER", {subscribe(media, cat({vi(2), vi(0x22), Bytes{1}, vi(0), Bytes{1}})), 0x305}},
    };
    for (const auto& [label, input] : subscribe_faults) {
        SubscribeMessage decoded;
        ok &= expect(!decode_subscribe_message(input.first, d23, decoded), "d23 SUBSCRIBE rejects " + label);
        const std::uint64_t fault = take_decode_fault();
        ok &= expect(fault == input.second, "d23 SUBSCRIBE " + label + " names code " + std::to_string(input.second) +
                                                ", saw " + std::to_string(fault));
        ok &= expect(take_decode_fault() == 0, "reading the fault clears it (" + label + ")");
        // Earlier drafts keep PROTOCOL_VIOLATION, so they record nothing.
        SubscribeMessage earlier;
        static_cast<void>(decode_subscribe_message(input.first, DraftVersion::kDraft22, earlier));
        ok &= expect(take_decode_fault() == 0, "draft 22 records no fault for " + label);
    }
    {
        SubscribeMessage decoded;
        ok &= expect(decode_subscribe_message(subscribe(media, vi(0)), d23, decoded), "d23 well-formed SUBSCRIBE decodes");
        ok &= expect(take_decode_fault() == 0, "a successful decode records no fault");
    }

    // SETUP options (8.3): DELTA_ENCODING_OVERFLOW and MALFORMED_KEY_VALUE.
    const std::vector<std::pair<std::string, std::pair<Bytes, std::uint64_t>>> setup_faults{
        {"option type delta overflow",
         {msg(0x2f00, cat({vi(std::numeric_limits<std::uint64_t>::max()), vi(0), vi(1), vi(0)})), 0x400}},
        {"MAX_CONTROL_MESSAGE_SIZE with a truncated value", {msg(0x2f00, cat({vi(9), vi(1), Bytes{0x80}})), 0x6}},
    };
    for (const auto& [label, input] : setup_faults) {
        ServerSetupMessage setup;
        ok &= expect(!decode_setup_response_message(input.first, d23, setup), "d23 SETUP rejects " + label);
        const std::uint64_t fault = take_decode_fault();
        ok &= expect(fault == input.second, "d23 SETUP " + label + " names code " + std::to_string(input.second) +
                                                ", saw " + std::to_string(fault));
    }

    // GOAWAY (9.2): the New Session URI is at most 8192 bytes.
    {
        GoawayMessage goaway;
        ok &= expect(!decode_goaway_message(msg(0x10, cat({vi(8193), Bytes(8193, 'u'), vi(0)})), d23, goaway),
                     "d23 GOAWAY rejects a New Session URI over 8192 bytes");
        ok &= expect(take_decode_fault() == 0x401, "d23 GOAWAY URI over 8192 bytes is FIELD_LENGTH_EXCEEDED");
        ok &= expect(decode_goaway_message(msg(0x10, cat({vi(0), vi(0)})), d23, goaway), "d23 empty GOAWAY decodes");
    }

    // Object Datagram (11.2.1): flags {type, alias, group, object id, priority, ...}.
    const std::vector<std::pair<std::string, std::pair<Bytes, std::uint64_t>>> datagram_faults{
        {"unknown type", {Bytes{0x40, 7, 0, 0, 0, 'x'}, 0x200}},
        {"reserved bit 4", {Bytes{0x10, 7, 0, 0, 0, 'x'}, 0x200}},
        {"STATUS with END_OF_GROUP", {Bytes{0x22, 7, 0, 0, 0, 0}, 0x200}},
        {"PROPERTIES with a length of 0", {Bytes{0x01, 7, 0, 0, 0, 0, 'x'}, 0x201}},
        {"Properties on a non-Normal status", {Bytes{0x21, 7, 0, 0, 0, 2, 2, 5, 3}, 0x202}},
    };
    for (const auto& [label, input] : datagram_faults) {
        ok &= expect(!validate_publisher_datagram(input.first, d23), "d23 datagram rejects " + label);
        const std::uint64_t fault = take_decode_fault();
        ok &= expect(fault == input.second, "d23 datagram " + label + " names code " + std::to_string(input.second) +
                                                ", saw " + std::to_string(fault));
        static_cast<void>(validate_publisher_datagram(input.first, DraftVersion::kDraft22));
        ok &= expect(take_decode_fault() == 0, "draft 22 datagram " + label + " records no fault");
    }

    // REQUEST_OK / REQUEST_ERROR (9.3, 9.4, 8.5).
    {
        PublishNamespaceOk request_ok;
        ok &= expect(decode_request_ok(msg(0x07, vi(0)), d23, request_ok), "d23 empty REQUEST_OK decodes");
        ok &= expect(!decode_request_ok(msg(0x07, cat({vi(0), Bytes{0x21, 1, 'x'}})), d23, request_ok),
                     "d23 REQUEST_OK for PUBLISH_NAMESPACE rejects Track Properties");
        ok &= expect(take_decode_fault() == 0x301, "d23 REQUEST_OK with Track Properties is INVALID_FIELD");

        RequestError error;
        const auto request_error = [&](std::uint64_t code, const Bytes& reason, const Bytes& details) {
            return msg(0x05, cat({vi(code), vi(0), field(reason), details}));
        };
        ok &= expect(!decode_request_error(request_error(0x10, Bytes(1025, 'x'), {}), d23, error),
                     "d23 REQUEST_ERROR rejects a reason phrase over 1024 bytes");
        ok &= expect(take_decode_fault() == 0x401, "d23 reason phrase over 1024 bytes is FIELD_LENGTH_EXCEEDED");
        ok &= expect(decode_request_error(request_error(0x10, Bytes(1024, 'x'), {}), d23, error),
                     "d23 REQUEST_ERROR accepts a reason phrase of 1024 bytes");
        ok &= expect(!decode_request_error(request_error(0x34, {}, {}), d23, error),
                     "d23 REQUEST_ERROR REDIRECT requires its Error Detail");
        ok &= expect(take_decode_fault() == 0x300, "d23 REDIRECT without its detail is MALFORMED_MESSAGE");
        const auto redirect = [&](const Bytes& track_name) {
            return cat({vi(1), field(cat({field({}), names(media), field(track_name)}))});
        };
        ok &= expect(decode_request_error(request_error(0x34, {}, redirect({})), d23, error) &&
                         !error.redirect_has_track_name,
                     "d23 REDIRECT without a Track Name decodes");
        ok &= expect(decode_request_error(request_error(0x34, {}, redirect(text("x"))), d23, error) &&
                         error.redirect_has_track_name,
                     "d23 REDIRECT reports a Track Name for the caller to judge");
    }

    // A request-opening message that cannot be served (section 6.3, 8.7, 9).
    ok &= expect(diagnose_malformed_request(msg(0x06, Bytes{0}), d23) == 0x300,
                 "a PUBLISH_NAMESPACE with no Track Namespace is MALFORMED_MESSAGE");
    ok &= expect(diagnose_malformed_request(Bytes{0x06, 5, 0}, d23) == 0x300,
                 "a Length larger than the message is MALFORMED_MESSAGE");
    ok &= expect(diagnose_malformed_request(subscribe(media, vi(0)), d23) == 0, "a well-formed request is not malformed");
    ok &= expect(diagnose_malformed_request(subscribe({Bytes{}}, vi(0)), d23) == 0x302,
                 "an empty namespace field in a request is INVALID_TRACK_NAMESPACE");
    ok &= expect(diagnose_malformed_request(Bytes{0x06, 1, 0}, DraftVersion::kDraft22) == 0,
                 "earlier drafts name no code");
    return ok;
}

bool test_publisher_control_message_encoders_for_all_drafts() {
    bool ok = true;
    for (DraftVersion draft : {DraftVersion::kDraft14, DraftVersion::kDraft16, DraftVersion::kDraft17, DraftVersion::kDraft18}) {
        const std::string label = draft_label(draft);

        const NamespaceMessage namespace_message{.draft = draft, .track_namespace = "live/alpha", .request_id = 42};
        Uint16Frame frame;
        std::size_t offset = 0;
        std::vector<std::string> tuple;
        ok &= expect_uint16_frame(encode_namespace_message(namespace_message), 0x06, frame, label + " publish namespace");
        offset = frame.payload_offset;
        std::uint64_t request_id = 0;
        std::uint64_t parameter_count = 99;
        ok &= expect(read_moqint(encode_namespace_message(namespace_message), offset, draft, request_id) &&
                         request_id == 42,
                     label + " publish namespace request id");
        const auto namespace_bytes = encode_namespace_message(namespace_message);
        offset = frame.payload_offset;
        ok &= expect(read_moqint(namespace_bytes, offset, draft, request_id) && request_id == 42,
                     label + " publish namespace request id stable");
        if (draft == DraftVersion::kDraft17) {
            std::uint64_t required_request_id_delta = 99;
            ok &= expect(read_moqint(namespace_bytes, offset, draft, required_request_id_delta) &&
                             required_request_id_delta == 0,
                         label + " publish namespace required request id delta");
        }
        ok &= expect(read_track_namespace(namespace_bytes, offset, frame.payload_end, draft, tuple) &&
                         tuple == std::vector<std::string>({"live", "alpha"}),
                     label + " publish namespace tuple placement");
        ok &= expect(read_moqint(namespace_bytes, offset, draft, parameter_count) && parameter_count == 0 &&
                         offset == frame.payload_end,
                     label + " publish namespace params");

        const TrackMessage track{
            .draft = draft,
            .track_name = "catalog",
            .track_namespace = "live/alpha",
            .request_id = 44,
            .track_alias = 7,
            .largest_group_id = 3,
            .largest_object_id = 5,
            .content_exists = true,
        };
        const auto track_bytes = encode_track_message(track);
        if (draft == DraftVersion::kDraft14) {
            ok &= expect_varint_frame(track_bytes, 0x1d, frame, label + " publish track");
        } else {
            ok &= expect_uint16_frame(track_bytes, 0x1d, frame, label + " publish track");
        }
        offset = frame.payload_offset;
        std::string track_name;
        std::uint64_t alias = 0;
        ok &= expect(read_moqint(track_bytes, offset, draft, request_id) && request_id == 44, label + " track request id");
        if (draft == DraftVersion::kDraft17) {
            std::uint64_t required_request_id_delta = 99;
            ok &= expect(read_moqint(track_bytes, offset, draft, required_request_id_delta) &&
                             required_request_id_delta == 0,
                         label + " track required request id delta");
        }
        ok &= expect(read_track_namespace(track_bytes, offset, frame.payload_end, draft, tuple) &&
                         tuple == std::vector<std::string>({"live", "alpha"}),
                     label + " track namespace tuple placement");
        ok &= expect(read_string(track_bytes, offset, frame.payload_end, draft, track_name) && track_name == "catalog",
                     label + " track name placement");
        ok &= expect(read_moqint(track_bytes, offset, draft, alias) && alias == 7, label + " track alias placement");
        if (draft == DraftVersion::kDraft14) {
            ok &= expect(offset + 3 <= frame.payload_end, label + " draft-14 track fixed fields");
            ok &= expect(track_bytes[offset++] == 1, label + " draft-14 group order");
            ok &= expect(track_bytes[offset++] == 1, label + " draft-14 content exists");
            std::uint64_t largest_group = 0;
            std::uint64_t largest_object = 0;
            ok &= expect(read_varint(track_bytes, offset, largest_group) && largest_group == 3,
                         label + " draft-14 largest group");
            ok &= expect(read_varint(track_bytes, offset, largest_object) && largest_object == 5,
                         label + " draft-14 largest object");
            ok &= expect(track_bytes[offset++] == 1, label + " draft-14 forward preference");
        }
        ok &= expect(read_moqint(track_bytes, offset, draft, parameter_count) && parameter_count == 0 &&
                         offset == frame.payload_end,
                     label + " track params at end");
        PublishNamespaceOk ok_message;
        if (draft == DraftVersion::kDraft14) {
            std::vector<std::uint8_t> payload;
            append_varint(payload, 44);
            std::vector<std::uint8_t> namespace_ok_bytes;
            append_uint16_length_message(namespace_ok_bytes, 0x07, payload);
            ok &= expect(decode_request_ok(namespace_ok_bytes, draft, ok_message), label + " publish namespace ok decode");
            ok &= expect(ok_message.request_id == 44, label + " publish namespace ok request id");
        } else {
            ok &= expect(decode_request_ok(encode_request_ok_message(draft, 44), draft, ok_message), label + " request ok decode");
            ok &= expect(ok_message.request_id == (uses_vi64(draft) ? 0 : 44), label + " request ok request id");
        }
        RequestError request_error;
        if (draft == DraftVersion::kDraft14) {
            std::vector<std::uint8_t> payload;
            append_varint(payload, 44);
            append_varint(payload, 9);
            append_string(payload, draft, "denied");
            std::vector<std::uint8_t> namespace_error_bytes;
            append_uint16_length_message(namespace_error_bytes, 0x08, payload);
            ok &= expect(decode_request_error(namespace_error_bytes, draft, request_error), label + " publish namespace error decode");
        } else {
            ok &= expect(decode_request_error(encode_request_error_message(draft, 44, 9, 1, "denied"), draft, request_error),
                         label + " request error decode");
        }
        ok &= expect(request_error.request_id == (uses_vi64(draft) ? 0 : 44), label + " request error request id");
        ok &= expect(request_error.error_code == 9 && request_error.reason == "denied", label + " request error fields");

        ok &= expect_uint16_frame(encode_publish_done_message(draft, 44, 2), 0x0b, frame, label + " publish done");
        if (uses_vi64(draft)) {
            const auto namespace_done = encode_publish_namespace_done_message(namespace_message);
            ok &= expect_uint16_frame(namespace_done, 0x0e, frame, label + " namespace done");
            offset = frame.payload_offset;
            ok &= expect(read_track_namespace(namespace_done, offset, frame.payload_end, draft, tuple) &&
                             tuple == std::vector<std::string>({"live", "alpha"}),
                         label + " namespace done suffix placement");
            ok &= expect(offset == frame.payload_end, label + " namespace done boundary");
        } else {
            ok &= expect_uint16_frame(encode_publish_namespace_done_message(namespace_message), 0x09, frame,
                                      label + " publish namespace done");
        }
        const auto subscribe_ok = encode_subscribe_ok_message(draft, 44, 7, 3, 5, true);
        ok &= expect_uint16_frame(subscribe_ok, 0x04, frame, label + " subscribe ok");
        if (draft != DraftVersion::kDraft14) {
            offset = frame.payload_offset;
            if (!uses_vi64(draft)) {
                ok &= expect(read_moqint(subscribe_ok, offset, draft, request_id) && request_id == 44,
                             label + " subscribe ok request id");
            }
            ok &= expect(read_moqint(subscribe_ok, offset, draft, alias) && alias == 7,
                         label + " subscribe ok track alias");
            ok &= expect(read_moqint(subscribe_ok, offset, draft, parameter_count) && parameter_count == 1,
                         label + " subscribe ok largest-object parameter count");
            std::uint64_t largest_object_delta = 0;
            std::uint64_t largest_object_length = 0;
            std::uint64_t largest_group = 0;
            std::uint64_t largest_object = 0;
            ok &= expect(read_moqint(subscribe_ok, offset, draft, largest_object_delta) && largest_object_delta == 0x09,
                         label + " subscribe ok largest-object parameter delta");
            // LARGEST_OBJECT is a bare Location on draft-17+; draft 16 length-prefixes it.
            std::size_t largest_object_end = frame.payload_end;
            if (!uses_vi64(draft)) {
                ok &= expect(read_moqint(subscribe_ok, offset, draft, largest_object_length),
                             label + " subscribe ok largest-object length");
                largest_object_end = offset + static_cast<std::size_t>(largest_object_length);
            }
            ok &= expect(read_moqint(subscribe_ok, offset, draft, largest_group) && largest_group == 3,
                         label + " subscribe ok largest group");
            ok &= expect(read_moqint(subscribe_ok, offset, draft, largest_object) && largest_object == 5,
                         label + " subscribe ok largest object");
            ok &= expect(offset == largest_object_end && offset == frame.payload_end,
                         label + " subscribe ok largest-object payload boundary");
        }
        ok &= expect_uint16_frame(encode_subscribe_error_message(44, 2, "missing"), 0x05,
                                  frame, label + " subscribe error");
    }
    return ok;
}

bool test_peer_control_message_decoders_for_all_drafts() {
    bool ok = true;
    for (DraftVersion draft : {DraftVersion::kDraft14, DraftVersion::kDraft16, DraftVersion::kDraft18}) {
        const std::string label = draft_label(draft);

        SubscribeNamespaceMessage subscribe_namespace;
        ok &= expect(decode_subscribe_namespace_message(build_subscribe_namespace_message(draft), draft, subscribe_namespace),
                     label + " subscribe namespace decode");
        ok &= expect(subscribe_namespace.request_id == 91, label + " subscribe namespace request id");
        ok &= expect(subscribe_namespace.track_namespace_prefix == std::vector<std::string>({"live", "alpha"}),
                     label + " subscribe namespace tuple");
        if (is_draft18_or_later(draft)) {
            std::vector<std::uint8_t> legacy_subscribe_namespace = build_subscribe_namespace_message(draft);
            legacy_subscribe_namespace[0] = 0x11;
            ok &= expect(!decode_subscribe_namespace_message(legacy_subscribe_namespace, draft, subscribe_namespace),
                         label + " rejects legacy subscribe namespace type");
        }

        SubscribeMessage subscribe;
        ok &= expect(decode_subscribe_message(build_subscribe_message(draft), draft, subscribe),
                     label + " subscribe decode");
        ok &= expect(subscribe.request_id == 77, label + " subscribe request id");
        ok &= expect(subscribe.track_namespace == std::vector<std::string>({"live", "alpha"}),
                     label + " subscribe namespace tuple");
        ok &= expect(subscribe.track_name == "catalog", label + " subscribe track name");
        ok &= expect(subscribe.forward == 1 &&
                         subscribe.subscriber_priority == (draft == DraftVersion::kDraft14 ? 128 : 200) &&
                         subscribe.group_order == 1 &&
                         subscribe.filter_type == 3 && subscribe.start_group_id == 9 &&
                         subscribe.start_object_id == 4,
                     label + " subscribe filter fields");

        SubscribeTracksMessage subscribe_tracks;
        if (is_draft18_or_later(draft)) {
            ok &= expect(decode_subscribe_tracks_message(build_subscribe_tracks_message(), draft, subscribe_tracks),
                         label + " subscribe tracks decode");
            ok &= expect(subscribe_tracks.request_id == 93, label + " subscribe tracks request id");
            ok &= expect(subscribe_tracks.track_namespace_prefix == std::vector<std::string>({"live", "alpha"}),
                         label + " subscribe tracks namespace tuple");
            ok &= expect(subscribe_tracks.forward == 0, label + " subscribe tracks forward parameter");
        } else {
            ok &= expect(!decode_subscribe_tracks_message(build_subscribe_tracks_message(), draft, subscribe_tracks),
                         label + " subscribe tracks rejected outside draft-18");
        }

        PublishOk publish_ok;
        ok &= expect(decode_publish_ok(build_publish_ok_message(draft), draft, publish_ok), label + " publish ok decode");
        ok &= expect(publish_ok.request_id == (is_draft18_or_later(draft) ? 0 : 55) &&
                         publish_ok.forward == 1 &&
                         publish_ok.subscriber_priority == (draft == DraftVersion::kDraft14 ? 128 : 200) &&
                         publish_ok.filter_type == 3,
                     label + " publish ok fields");

        PublishError publish_error;
        ok &= expect(decode_publish_error(build_publish_error_message(draft), draft, publish_error), label + " publish error decode");
        ok &= expect(publish_error.request_id == 55 && publish_error.error_code == 2 && publish_error.reason == "nope",
                     label + " publish error fields");

        MaxRequestIdMessage max_request_id;
        std::vector<std::uint8_t> max_payload;
        append_varint(max_payload, 900);
        std::vector<std::uint8_t> max_bytes;
        append_uint16_length_message(max_bytes, 0x15, max_payload);
        ok &= expect(decode_max_request_id_message(max_bytes, max_request_id), label + " max request id decode");
        ok &= expect(max_request_id.max_request_id == 900, label + " max request id field");
    }
    return ok;
}

bool test_request_update_decoding() {
    bool ok = true;

    RequestUpdateMessage draft16_update;
    ok &= expect(decode_request_update_message(
                     build_request_update_message(DraftVersion::kDraft16),
                     DraftVersion::kDraft16,
                     draft16_update),
                 "draft-16 REQUEST_UPDATE decodes its control-stream wire shape");
    ok &= expect(draft16_update.request_id == 101 && draft16_update.existing_request_id == 77,
                 "draft-16 REQUEST_UPDATE carries fresh and existing request ids");
    ok &= expect(draft16_update.object_delivery_timeout_ms == 900 &&
                     !draft16_update.subgroup_delivery_timeout_ms.has_value() &&
                     draft16_update.subscriber_priority == 200 && draft16_update.forward == 1,
                 "draft-16 REQUEST_UPDATE decodes optional numeric parameters");
    ok &= expect(draft16_update.subscription_filter.has_value() &&
                     draft16_update.subscription_filter->filter_type == 4 &&
                     draft16_update.subscription_filter->start_group_id == 12 &&
                     draft16_update.subscription_filter->start_object_id == 5 &&
                     draft16_update.subscription_filter->end_group_id == 20 &&
                     draft16_update.new_group_request == 21,
                 "draft-16 REQUEST_UPDATE decodes filter and new-group parameters");

    RequestUpdateMessage draft18_update;
    ok &= expect(decode_request_update_message(
                     build_request_update_message(DraftVersion::kDraft18),
                     DraftVersion::kDraft18,
                     draft18_update),
                 "draft-18 REQUEST_UPDATE decodes its retained-stream wire shape");
    ok &= expect(draft18_update.request_id == 101 && !draft18_update.existing_request_id.has_value(),
                 "draft-18 REQUEST_UPDATE uses stream association instead of an existing request id");
    ok &= expect(draft18_update.object_delivery_timeout_ms == 900 &&
                     draft18_update.subgroup_delivery_timeout_ms == 250 &&
                     draft18_update.subscriber_priority == 200 && draft18_update.forward == 1,
                 "draft-18 REQUEST_UPDATE decodes varint and uint8 parameters");
    ok &= expect(draft18_update.subscription_filter.has_value() &&
                     draft18_update.subscription_filter->filter_type == 4 &&
                     draft18_update.subscription_filter->end_group_id == 20,
                 "draft-18 REQUEST_UPDATE decodes its subscription filter");

    RequestUpdateMessage ignored_scope;
    ok &= expect(decode_request_update_message(
                     build_request_update_message(DraftVersion::kDraft16, true),
                     DraftVersion::kDraft16,
                     ignored_scope),
                 "draft-16 ignores GROUP_ORDER outside its parameter scope");
    ok &= expect(!decode_request_update_message(
                      build_request_update_message(DraftVersion::kDraft18, true),
                      DraftVersion::kDraft18,
                      ignored_scope),
                 "draft-18 rejects GROUP_ORDER outside its parameter scope");
    ok &= expect(!decode_request_update_message(
                      build_request_update_message(DraftVersion::kDraft16, false, true),
                      DraftVersion::kDraft16,
                      ignored_scope),
                 "draft-16 rejects a zero DELIVERY_TIMEOUT in REQUEST_UPDATE");
    RequestUpdateMessage repeated_authorization;
    ok &= expect(decode_request_update_message(
                     build_request_update_parameter_edge_case(
                         DraftVersion::kDraft16, 2, true),
                     DraftVersion::kDraft16,
                     repeated_authorization) &&
                     repeated_authorization.has_authorization_token,
                 "draft-16 accepts repeated well-formed AUTHORIZATION_TOKEN and ignores EXPIRES");
    ok &= expect(decode_request_update_message(
                     build_request_update_parameter_edge_case(
                         DraftVersion::kDraft18, 2, false),
                     DraftVersion::kDraft18,
                     repeated_authorization) &&
                     repeated_authorization.has_authorization_token,
                 "draft-18 accepts repeated well-formed AUTHORIZATION_TOKEN parameters");
    ok &= expect(!decode_request_update_message(
                      build_request_update_parameter_edge_case(
                          DraftVersion::kDraft18, 0, true),
                      DraftVersion::kDraft18,
                      repeated_authorization),
                 "draft-18 rejects EXPIRES outside REQUEST_UPDATE_OK");
    ok &= expect(!decode_request_update_message(
                      build_request_update_parameter_edge_case(
                          DraftVersion::kDraft16, 1, false, true),
                      DraftVersion::kDraft16,
                      repeated_authorization) &&
                     !decode_request_update_message(
                         build_request_update_parameter_edge_case(
                             DraftVersion::kDraft18, 1, false, true),
                         DraftVersion::kDraft18,
                         repeated_authorization),
                 "REQUEST_UPDATE rejects malformed AUTHORIZATION_TOKEN structures");

    for (const DraftVersion draft :
         {DraftVersion::kDraft16, DraftVersion::kDraft18}) {
        RequestUpdateDecodeError decode_error =
            RequestUpdateDecodeError::kNone;
        ok &= expect(!decode_request_update_message(
                          build_request_update_duplicate_parameter(draft),
                          draft,
                          ignored_scope,
                          &decode_error) &&
                         decode_error == RequestUpdateDecodeError::kSemantic,
                     "REQUEST_UPDATE classifies a repeated non-repeatable parameter as a protocol violation");
    }

    RequestUpdateDecodeError overflow_error =
        RequestUpdateDecodeError::kNone;
    ok &= expect(!decode_request_update_message(
                      build_draft18_request_update_delta_overflow(),
                      DraftVersion::kDraft18,
                      ignored_scope,
                      &overflow_error) &&
                     overflow_error == RequestUpdateDecodeError::kSemantic,
                 "draft-18 REQUEST_UPDATE classifies parameter-type delta overflow as a protocol violation");
    ok &= expect(!decode_request_update_message(
                      build_request_update_message(DraftVersion::kDraft16),
                      DraftVersion::kDraft14,
                      ignored_scope) &&
                     !decode_request_update_message(
                         build_request_update_message(DraftVersion::kDraft18),
                         DraftVersion::kDraft17,
                         ignored_scope),
                 "REQUEST_UPDATE decoder is limited to draft 16 and draft 18");

    return ok;
}

bool test_request_update_response_wire_shapes() {
    bool ok = true;

    const std::vector<std::uint8_t> draft16_ok = {0x07, 0x00, 0x03, 0x40, 0x65, 0x00};
    ok &= expect(encode_request_ok_message(DraftVersion::kDraft16, 101) == draft16_ok,
                 "draft-16 REQUEST_UPDATE_OK carries the update request id");

    const std::vector<std::uint8_t> draft18_ok = {0x07, 0x00, 0x01, 0x00};
    ok &= expect(encode_request_ok_message(DraftVersion::kDraft18, 101) == draft18_ok,
                 "draft-18 REQUEST_UPDATE_OK omits a request id on the retained stream");

    const std::vector<std::uint8_t> draft16_extended_ok = {
        0x07, 0x00, 0x07, 0x40, 0x65, 0x01, 0x09, 0x02, 0x0c, 0x05,
    };
    ok &= expect(encode_request_ok_message(
                     DraftVersion::kDraft16, 101, 12, 5) ==
                     draft16_extended_ok,
                 "draft-16 end-extension REQUEST_OK carries request id and LARGEST_OBJECT");

    const std::vector<std::uint8_t> draft18_extended_ok = {
        0x07, 0x00, 0x04, 0x01, 0x09, 0x0c, 0x05,
    };
    ok &= expect(encode_request_ok_message(
                     DraftVersion::kDraft18, 101, 12, 5) ==
                     draft18_extended_ok,
                 "draft-18 end-extension REQUEST_OK carries LARGEST_OBJECT without request id");

    std::vector<std::uint8_t> draft16_error = {
        0x05, 0x00, 0x12, 0x40, 0x65, 0x02, 0x00, 0x0d,
    };
    constexpr std::string_view reason = "update failed";
    draft16_error.insert(draft16_error.end(), reason.begin(), reason.end());
    ok &= expect(encode_request_error_message(DraftVersion::kDraft16, 101, 2, 0, reason) == draft16_error,
                 "draft-16 REQUEST_UPDATE_ERROR carries only the update request id and error fields");

    std::vector<std::uint8_t> draft18_error = {0x05, 0x00, 0x10, 0x02, 0x00, 0x0d};
    draft18_error.insert(draft18_error.end(), reason.begin(), reason.end());
    ok &= expect(encode_request_error_message(DraftVersion::kDraft18, 101, 2, 0, reason) == draft18_error,
                 "draft-18 REQUEST_UPDATE_ERROR omits a request id on the retained stream");

    return ok;
}

bool test_subgroup_header_and_object_serdes_for_all_drafts() {
    bool ok = true;
    for (DraftVersion draft : {DraftVersion::kDraft14, DraftVersion::kDraft16, DraftVersion::kDraft18}) {
        const std::string label = draft_label(draft);
        const auto header = encode_subgroup_header(draft, 7, 3, 0, true);
        std::size_t offset = 0;
        std::uint64_t type = 0;
        std::uint64_t alias = 0;
        std::uint64_t group = 0;
        ok &= expect(read_varint(header, offset, type), label + " subgroup header type");
        ok &= expect(type == (draft == DraftVersion::kDraft14 ? 0x18 : 0x38), label + " subgroup header type value");
        ok &= expect(read_varint(header, offset, alias) && alias == 7, label + " subgroup header alias placement");
        ok &= expect(read_varint(header, offset, group) && group == 3, label + " subgroup header group placement");
        ok &= expect(offset == header.size(), label + " subgroup header contains no object fields");

        const auto first_object_header = encode_subgroup_header(draft, 7, 3, 0, true, false, true);
        offset = 0;
        ok &= expect(read_moqint(first_object_header, offset, draft, type), label + " first-object subgroup header type");
        const std::uint64_t expected_first_object_type =
            draft == DraftVersion::kDraft14 ? 0x18 :
            draft == DraftVersion::kDraft16 ? 0x38 : 0x78;
        ok &= expect(type == expected_first_object_type,
                     label + " sets FIRST_OBJECT only on supported drafts");

        const std::vector<std::uint8_t> payload = {0xaa, 0xbb, 0xcc};
        const auto first = encode_subgroup_object(draft, std::nullopt, 5, payload);
        offset = 0;
        std::uint64_t object_delta = 0;
        std::uint64_t payload_length = 0;
        ok &= expect(read_varint(first, offset, object_delta) && object_delta == 5,
                     label + " first object absolute id placement");
        ok &= expect(read_varint(first, offset, payload_length) && payload_length == payload.size(),
                     label + " object payload length placement");
        ok &= expect(offset + payload_length == first.size(), label + " payload object has no status before payload");
        ok &= expect(std::vector<std::uint8_t>(first.begin() + static_cast<std::ptrdiff_t>(offset), first.end()) == payload,
                     label + " payload bytes placement");

        const auto second = encode_subgroup_object(draft, 5, 7, payload);
        offset = 0;
        ok &= expect(read_varint(second, offset, object_delta) && object_delta == 1,
                     label + " subsequent object id delta placement");

        const auto empty = encode_subgroup_object(draft, std::nullopt, 0, {});
        offset = 0;
        std::uint64_t object_status = 99;
        ok &= expect(read_varint(empty, offset, object_delta) && object_delta == 0, label + " empty object id");
        ok &= expect(read_varint(empty, offset, payload_length) && payload_length == 0, label + " empty payload length");
        if (is_draft18_or_later(draft)) {
            ok &= expect(read_varint(empty, offset, object_status) && object_status == 0,
                         label + " empty object status after zero length");
        }
        ok &= expect(offset == empty.size(), label + " empty object status/payload boundary");
    }
    const auto draft21_first_object_header =
        encode_subgroup_header(DraftVersion::kDraft21, 7, 3, 0, true, false, true);
    std::size_t draft21_offset = 0;
    std::uint64_t draft21_type = 0;
    ok &= expect(read_moqint(draft21_first_object_header, draft21_offset,
                              DraftVersion::kDraft21, draft21_type) && draft21_type == 0x78,
                 "draft-21 sets FIRST_OBJECT on a subgroup's first object");
    return ok;
}

bool test_control_message_framing_and_parameter_regressions() {
    bool ok = true;

    std::vector<std::uint8_t> fetch_error_payload;
    append_varint(fetch_error_payload, 22);
    append_varint(fetch_error_payload, 3);
    append_string(fetch_error_payload, DraftVersion::kDraft16, "fetch failed");
    std::vector<std::uint8_t> fetch_error;
    append_uint16_length_message(fetch_error, 0x19, fetch_error_payload);
    std::size_t message_size = 0;
    ok &= expect(next_control_message(fetch_error, DraftVersion::kDraft14, message_size),
                 "FETCH_ERROR frames as uint16-length control message");
    ok &= expect(message_size == fetch_error.size(), "FETCH_ERROR message size");

    std::vector<std::uint8_t> duplicate_parameter_payload;
    append_varint(duplicate_parameter_payload, 77);
    append_track_namespace(duplicate_parameter_payload, DraftVersion::kDraft16, {"live", "alpha"});
    append_string(duplicate_parameter_payload, DraftVersion::kDraft16, "catalog");
    append_varint(duplicate_parameter_payload, 2);
    append_varint(duplicate_parameter_payload, 0x10);
    append_varint(duplicate_parameter_payload, 1);
    append_varint(duplicate_parameter_payload, 0);
    append_varint(duplicate_parameter_payload, 0);
    std::vector<std::uint8_t> duplicate_parameter_subscribe;
    append_uint16_length_message(duplicate_parameter_subscribe, 0x03, duplicate_parameter_payload);
    SubscribeMessage subscribe;
    ok &= expect(!decode_subscribe_message(duplicate_parameter_subscribe, DraftVersion::kDraft16, subscribe),
                 "draft-16 rejects duplicate delta-encoded parameter type");

    std::vector<std::uint8_t> draft14_bad_group_order_subscribe =
        build_subscribe_message(DraftVersion::kDraft14);
    for (std::size_t index = 0; index + 3 < draft14_bad_group_order_subscribe.size(); ++index) {
        if (draft14_bad_group_order_subscribe[index] == 128 &&
            draft14_bad_group_order_subscribe[index + 1] == 1 &&
            draft14_bad_group_order_subscribe[index + 2] == 1 &&
            draft14_bad_group_order_subscribe[index + 3] == 3) {
            draft14_bad_group_order_subscribe[index + 1] = 0;
            break;
        }
    }
    ok &= expect(!decode_subscribe_message(
                     draft14_bad_group_order_subscribe, DraftVersion::kDraft14, subscribe),
                 "draft-14 SUBSCRIBE rejects group order 0");

    {
        // Draft-21 PUBLISH_OK (REQUEST_OK) may carry only EXPIRES; subscription
        // parameters moved to PUBLISH/REQUEST_UPDATE (§9.20.17-19, §9.20.1).
        PublishOk rejected;
        ok &= expect(!decode_publish_ok(build_publish_ok_message(DraftVersion::kDraft21), DraftVersion::kDraft21, rejected),
                     "draft-21 PUBLISH_OK rejects subscription parameters");
        for (const std::uint64_t parameter_type : {0x10ULL, 0x20ULL, 0x22ULL}) {
            std::vector<std::uint8_t> payload;
            append_moqint(payload, DraftVersion::kDraft21, 1);
            append_moqint(payload, DraftVersion::kDraft21, parameter_type);
            append_message_uint8(payload, DraftVersion::kDraft21, 1);
            std::vector<std::uint8_t> bytes;
            append_moqint(bytes, DraftVersion::kDraft21, 0x07);
            bytes.push_back(0);
            bytes.push_back(static_cast<std::uint8_t>(payload.size()));
            bytes.insert(bytes.end(), payload.begin(), payload.end());
            PublishOk single;
            ok &= expect(!decode_publish_ok(bytes, DraftVersion::kDraft21, single),
                         "draft-21 PUBLISH_OK rejects parameter " + std::to_string(parameter_type));
        }

        std::vector<std::uint8_t> payload;
        append_moqint(payload, DraftVersion::kDraft21, 1);
        append_moqint(payload, DraftVersion::kDraft21, 0x08);  // EXPIRES
        append_moqint(payload, DraftVersion::kDraft21, 30000);
        std::vector<std::uint8_t> bytes;
        append_moqint(bytes, DraftVersion::kDraft21, 0x07);
        bytes.push_back(0);
        bytes.push_back(static_cast<std::uint8_t>(payload.size()));
        bytes.insert(bytes.end(), payload.begin(), payload.end());
        PublishOk accepted;
        ok &= expect(decode_publish_ok(bytes, DraftVersion::kDraft21, accepted) &&
                         accepted.request_id == 0 && accepted.forward == 1 && accepted.subscriber_priority == 128,
                     "draft-21 PUBLISH_OK with only EXPIRES decodes with subscription defaults");
    }

    std::vector<std::uint8_t> draft14_bad_group_order_publish_ok =
        build_publish_ok_message(DraftVersion::kDraft14);
    if (draft14_bad_group_order_publish_ok.size() > 5) {
        draft14_bad_group_order_publish_ok[5] = 0;
    }
    PublishOk publish_ok;
    ok &= expect(!decode_publish_ok(draft14_bad_group_order_publish_ok, DraftVersion::kDraft14, publish_ok),
                 "draft-14 PUBLISH_OK rejects group order 0");

    // Delivery timeouts are retained so the session can size its close drain
    // (draft -16 9.15 / -18 10.11: wait the larger of the delivery timeouts).
    {
        SubscribeMessage timed_subscribe;
        ok &= expect(decode_subscribe_message(build_subscribe_message_with_delivery_timeouts(DraftVersion::kDraft16, 1500, 0),
                                              DraftVersion::kDraft16, timed_subscribe),
                     "draft-16 SUBSCRIBE with DELIVERY_TIMEOUT decodes");
        ok &= expect(timed_subscribe.delivery_timeouts.object_ms == 1500,
                     "draft-16 object delivery timeout remains independent");
        ok &= expect(timed_subscribe.delivery_timeouts.subgroup_ms == 0,
                     "draft-16 subgroup delivery timeout remains absent");
        ok &= expect(timed_subscribe.forward == 1, "draft-16 SUBSCRIBE retains DELIVERY_TIMEOUT fields");

        SubscribeMessage untimed_subscribe;
        ok &= expect(decode_subscribe_message(build_subscribe_message(DraftVersion::kDraft16), DraftVersion::kDraft16,
                                              untimed_subscribe),
                     "draft-16 SUBSCRIBE without DELIVERY_TIMEOUT decodes");
        ok &= expect(untimed_subscribe.delivery_timeouts.object_ms == 0 &&
                         untimed_subscribe.delivery_timeouts.subgroup_ms == 0,
                     "absent DELIVERY_TIMEOUT decodes as zero timeouts");

        PublishOk timed_publish_ok;
        ok &= expect(decode_publish_ok(build_publish_ok_message_with_delivery_timeouts(DraftVersion::kDraft16, 900, 0),
                                       DraftVersion::kDraft16, timed_publish_ok),
                     "draft-16 PUBLISH_OK with DELIVERY_TIMEOUT decodes");
        ok &= expect(timed_publish_ok.delivery_timeouts.object_ms == 900,
                     "draft-16 PUBLISH_OK retains DELIVERY_TIMEOUT value");
        ok &= expect(timed_publish_ok.delivery_timeouts.subgroup_ms == 0,
                     "draft-16 PUBLISH_OK has no subgroup delivery timeout");

        SubscribeMessage draft18_subscribe;
        ok &= expect(decode_subscribe_message(
                         build_subscribe_message_with_delivery_timeouts(DraftVersion::kDraft18, 700, 2500),
                         DraftVersion::kDraft18,
                         draft18_subscribe),
                     "draft-18 SUBSCRIBE with both delivery timeouts decodes");
        ok &= expect(draft18_subscribe.delivery_timeouts.object_ms == 700,
                     "draft-18 object delivery timeout remains independent");
        ok &= expect(draft18_subscribe.delivery_timeouts.subgroup_ms == 2500,
                     "draft-18 subgroup delivery timeout remains independent");

        PublishOk draft18_publish_ok;
        ok &= expect(decode_publish_ok(build_publish_ok_message_with_delivery_timeouts(DraftVersion::kDraft18, 700, 2500),
                                       DraftVersion::kDraft18, draft18_publish_ok),
                     "draft-18 PUBLISH_OK with both delivery timeouts decodes");
        ok &= expect(draft18_publish_ok.delivery_timeouts.object_ms == 700,
                     "draft-18 PUBLISH_OK object delivery timeout remains independent");
        ok &= expect(draft18_publish_ok.delivery_timeouts.subgroup_ms == 2500,
                     "draft-18 PUBLISH_OK subgroup delivery timeout remains independent");

        SubscribeMessage draft18_object_zero_subscribe;
        ok &= expect(decode_subscribe_message(
                         build_subscribe_message_with_delivery_timeouts(DraftVersion::kDraft18, 0, 2500, true),
                         DraftVersion::kDraft18,
                         draft18_object_zero_subscribe),
                     "draft-18 SUBSCRIBE accepts explicit zero object delivery timeout");
        ok &= expect(draft18_object_zero_subscribe.delivery_timeouts.object_ms == 0 &&
                         draft18_object_zero_subscribe.delivery_timeouts.subgroup_ms == 2500,
                     "draft-18 SUBSCRIBE retains zero object and non-zero subgroup timeouts");

        SubscribeMessage draft18_subgroup_zero_subscribe;
        ok &= expect(decode_subscribe_message(
                         build_subscribe_message_with_delivery_timeouts(DraftVersion::kDraft18, 700, 0, true),
                         DraftVersion::kDraft18,
                         draft18_subgroup_zero_subscribe),
                     "draft-18 SUBSCRIBE accepts explicit zero subgroup delivery timeout");
        ok &= expect(draft18_subgroup_zero_subscribe.delivery_timeouts.object_ms == 700 &&
                         draft18_subgroup_zero_subscribe.delivery_timeouts.subgroup_ms == 0,
                     "draft-18 SUBSCRIBE retains non-zero object and zero subgroup timeouts");

        PublishOk draft18_object_zero_publish_ok;
        ok &= expect(decode_publish_ok(
                         build_publish_ok_message_with_delivery_timeouts(DraftVersion::kDraft18, 0, 2500, true),
                         DraftVersion::kDraft18,
                         draft18_object_zero_publish_ok),
                     "draft-18 PUBLISH_OK accepts explicit zero object delivery timeout");
        ok &= expect(draft18_object_zero_publish_ok.delivery_timeouts.object_ms == 0 &&
                         draft18_object_zero_publish_ok.delivery_timeouts.subgroup_ms == 2500,
                     "draft-18 PUBLISH_OK retains zero object and non-zero subgroup timeouts");

        PublishOk draft18_subgroup_zero_publish_ok;
        ok &= expect(decode_publish_ok(
                         build_publish_ok_message_with_delivery_timeouts(DraftVersion::kDraft18, 700, 0, true),
                         DraftVersion::kDraft18,
                         draft18_subgroup_zero_publish_ok),
                     "draft-18 PUBLISH_OK accepts explicit zero subgroup delivery timeout");
        ok &= expect(draft18_subgroup_zero_publish_ok.delivery_timeouts.object_ms == 700 &&
                         draft18_subgroup_zero_publish_ok.delivery_timeouts.subgroup_ms == 0,
                     "draft-18 PUBLISH_OK retains non-zero object and zero subgroup timeouts");

        SubscribeMessage draft16_subgroup_timeout_subscribe;
        ok &= expect(!decode_subscribe_message(
                         build_subscribe_message_with_delivery_timeouts(DraftVersion::kDraft16, 1500, 2500, true),
                         DraftVersion::kDraft16,
                         draft16_subgroup_timeout_subscribe),
                     "draft-16 SUBSCRIBE rejects unknown subgroup delivery timeout parameter");

        PublishOk draft16_subgroup_timeout_publish_ok;
        ok &= expect(!decode_publish_ok(
                         build_publish_ok_message_with_delivery_timeouts(DraftVersion::kDraft16, 1500, 2500, true),
                         DraftVersion::kDraft16,
                         draft16_subgroup_timeout_publish_ok),
                     "draft-16 PUBLISH_OK rejects unknown subgroup delivery timeout parameter");
    }

    std::vector<std::uint8_t> request_ok_payload;
    append_varint(request_ok_payload, 44);
    append_varint(request_ok_payload, 1);
    append_varint(request_ok_payload, 0x10);
    append_varint(request_ok_payload, 1);
    std::vector<std::uint8_t> request_ok;
    append_uint16_length_message(request_ok, 0x07, request_ok_payload);
    PublishNamespaceOk namespace_ok;
    ok &= expect(decode_request_ok(request_ok, DraftVersion::kDraft16, namespace_ok),
                 "draft-16 REQUEST_OK decodes delta-encoded parameters");
    ok &= expect(namespace_ok.request_id == 44, "draft-16 REQUEST_OK request id with parameters");

    std::vector<std::uint8_t> draft18_request_ok_payload;
    append_moqint(draft18_request_ok_payload, DraftVersion::kDraft18, 2);
    append_moqint(draft18_request_ok_payload, DraftVersion::kDraft18, 0x21);
    append_moqint(draft18_request_ok_payload, DraftVersion::kDraft18, 0);
    append_moqint(draft18_request_ok_payload, DraftVersion::kDraft18, 1);
    append_moqint(draft18_request_ok_payload, DraftVersion::kDraft18, 7);
    std::vector<std::uint8_t> draft18_request_ok;
    append_moqint(draft18_request_ok, DraftVersion::kDraft18, 0x07);
    append_control_length(draft18_request_ok, DraftVersion::kDraft18, draft18_request_ok_payload.size());
    draft18_request_ok.insert(
        draft18_request_ok.end(), draft18_request_ok_payload.begin(), draft18_request_ok_payload.end());
    ok &= expect(decode_request_ok(draft18_request_ok, DraftVersion::kDraft18, namespace_ok),
                 "draft-18 REQUEST_OK decodes multi-parameter delta KVPs");

    std::vector<std::uint8_t> draft18_subscribe_namespace_payload;
    append_moqint(draft18_subscribe_namespace_payload, DraftVersion::kDraft18, 2);
    append_track_namespace(draft18_subscribe_namespace_payload, DraftVersion::kDraft18, {"live"});
    append_moqint(draft18_subscribe_namespace_payload, DraftVersion::kDraft18, 2);
    append_moqint(draft18_subscribe_namespace_payload, DraftVersion::kDraft18, 0x21);
    append_moqint(draft18_subscribe_namespace_payload, DraftVersion::kDraft18, 0);
    append_moqint(draft18_subscribe_namespace_payload, DraftVersion::kDraft18, 1);
    append_moqint(draft18_subscribe_namespace_payload, DraftVersion::kDraft18, 7);
    std::vector<std::uint8_t> draft18_subscribe_namespace;
    append_moqint(draft18_subscribe_namespace, DraftVersion::kDraft18, 0x50);
    draft18_subscribe_namespace.push_back(
        static_cast<std::uint8_t>((draft18_subscribe_namespace_payload.size() >> 8) & 0xff));
    draft18_subscribe_namespace.push_back(static_cast<std::uint8_t>(draft18_subscribe_namespace_payload.size() & 0xff));
    draft18_subscribe_namespace.insert(draft18_subscribe_namespace.end(),
                                       draft18_subscribe_namespace_payload.begin(),
                                       draft18_subscribe_namespace_payload.end());
    SubscribeNamespaceMessage subscribe_namespace;
    ok &= expect(decode_subscribe_namespace_message(
                     draft18_subscribe_namespace, DraftVersion::kDraft18, subscribe_namespace),
                 "draft-18 SUBSCRIBE_NAMESPACE decodes multi-parameter delta KVPs");

    const std::vector<std::uint8_t> draft18_namespace_ok =
        encode_subscribe_namespace_ok_message(DraftVersion::kDraft18, 44);
    Uint16Frame frame;
    ok &= expect_uint16_frame(draft18_namespace_ok, 0x07, frame,
                              "draft-18 subscribe namespace ok delegates to REQUEST_OK");

    TrackMessage large_draft14_track{
        .draft = DraftVersion::kDraft14,
        .track_name = std::string(300, 'v'),
        .track_namespace = "live/alpha",
        .request_id = 66,
        .track_alias = 9,
        .largest_group_id = 3,
        .largest_object_id = 5,
        .content_exists = true,
    };
    const auto large_publish = encode_track_message(large_draft14_track);
    ok &= expect_varint_frame(large_publish, 0x1d, frame,
                              "draft-14 PUBLISH uses varint length for large payload");
    message_size = 0;
    ok &= expect(next_control_message(large_publish, DraftVersion::kDraft14, message_size),
                 "draft-14 large PUBLISH frames");
    ok &= expect(message_size == large_publish.size(), "draft-14 large PUBLISH message size");

    std::vector<std::uint8_t> large_publish_ok_payload = build_publish_ok_message(DraftVersion::kDraft14);
    large_publish_ok_payload.insert(large_publish_ok_payload.end(), 300, 0);
    // Rebuild the frame around the oversized payload from the helper's parsed payload.
    std::size_t payload_offset = 0;
    std::uint64_t ignored_type = 0;
    std::uint64_t ignored_length = 0;
    ok &= expect(read_varint(large_publish_ok_payload, payload_offset, ignored_type), "draft-14 helper type");
    ok &= expect(read_varint(large_publish_ok_payload, payload_offset, ignored_length), "draft-14 helper length");
    std::vector<std::uint8_t> oversized_publish_ok_payload(
        large_publish_ok_payload.begin() + static_cast<std::ptrdiff_t>(payload_offset),
        large_publish_ok_payload.end());
    oversized_publish_ok_payload.insert(oversized_publish_ok_payload.end(), 260, 0);
    std::vector<std::uint8_t> oversized_publish_ok;
    append_varint_length_message(oversized_publish_ok, 0x1e, oversized_publish_ok_payload);
    ok &= expect(next_control_message(oversized_publish_ok, DraftVersion::kDraft14, message_size),
                 "draft-14 oversized PUBLISH_OK frames with varint length");
    ok &= expect(message_size == oversized_publish_ok.size(), "draft-14 oversized PUBLISH_OK message size");

    return ok;
}

}  // namespace

// draft-17 and draft-18 define FORWARD (0x10), SUBSCRIBER_PRIORITY (0x20) and
// GROUP_ORDER (0x22) as uint8 message parameters (draft-17 sections 9.3.5,
// 9.3.6, 9.3.8; draft-18 sections 10.2.16-10.2.18). These regressions pin the
// decoder to the single-byte rule: legal uint8 values above 0x3f decode
// correctly, and the varint framing older drafts used is rejected.
bool test_uint8_message_parameter_decoding() {
    bool ok = true;

    for (DraftVersion draft : {DraftVersion::kDraft17, DraftVersion::kDraft18}) {
        const std::string label = draft_label(draft);

        SubscribeMessage subscribe;
        ok &= expect(decode_subscribe_message(build_subscribe_message(draft), draft, subscribe),
                     label + " subscribe decodes uint8 message parameters");
        ok &= expect(subscribe.subscriber_priority == 200 && subscribe.forward == 1 && subscribe.group_order == 1,
                     label + " subscribe uint8 parameter values");

        // A two-byte vi64 encoding of SUBSCRIBER_PRIORITY 200 (0x80 0xC8):
        // the uint8 rule reads 0x80 = 128 as the priority and the stray 0xC8
        // desyncs the parameter framing, so the message must be rejected.
        ok &= expect(!decode_subscribe_message(
                         build_subscribe_message(draft, {.priority_as_varint = true}), draft, subscribe),
                     label + " subscribe rejects varint-encoded SUBSCRIBER_PRIORITY");

        // A two-byte vi64 encoding of GROUP_ORDER 1 (0x80 0x01): the uint8
        // rule reads 0x80 = 128, which is not a legal group order.
        ok &= expect(!decode_subscribe_message(
                         build_subscribe_message(draft, {.group_order_as_varint = true}), draft, subscribe),
                     label + " subscribe rejects varint-encoded GROUP_ORDER");
    }

    SubscribeTracksMessage subscribe_tracks;
    ok &= expect(!decode_subscribe_tracks_message(build_subscribe_tracks_message(ForwardEncoding::kVarint),
                                                  DraftVersion::kDraft18, subscribe_tracks),
                 "draft-18 subscribe tracks rejects varint-encoded FORWARD");
    ok &= expect(!decode_subscribe_tracks_message(build_subscribe_tracks_message(ForwardEncoding::kTruncated),
                                                  DraftVersion::kDraft18, subscribe_tracks),
                 "draft-18 subscribe tracks rejects truncated uint8 FORWARD");

    return ok;
}

bool test_object_properties() {
    using openmoq::publisher::ObjectProperty;
    using openmoq::publisher::serialize_object_properties;
    bool ok = true;
    const std::vector<ObjectProperty> props{{0x10, std::uint64_t{42}}, {8, std::uint64_t{1000}}};
    const std::vector<std::uint8_t> payload{0xaa, 0xbb};
    ok &= expect(serialize_object_properties(props) == std::vector<std::uint8_t>({8, 0x83, 0xe8, 8, 42}), "sorted LOC-05 golden property block");
    const std::vector<ObjectProperty> codec_props{{0x11, std::vector<std::uint8_t>{'a', 'b'}}, {0x10, std::uint64_t{42}}, {8, std::uint64_t{1000}}};
    ok &= expect(serialize_object_properties(codec_props) == std::vector<std::uint8_t>({8, 0x83, 0xe8, 8, 42, 1, 2, 'a', 'b'}), "LOC-05 codec string follows timestamp with delta one");
    ok &= expect(encode_subgroup_header(DraftVersion::kDraft18, 0, 0, 0, false, true) == std::vector<std::uint8_t>({0x31, 0, 0}), "PROPERTIES header bit");
    ok &= expect(encode_subgroup_object(DraftVersion::kDraft18, {}, 0, payload, props) == std::vector<std::uint8_t>({0, 5, 8, 0x83, 0xe8, 8, 42, 2, 0xaa, 0xbb}), "LOC-05 golden object");
    ok &= expect(encode_subgroup_object(DraftVersion::kDraft18, 0, 1, payload, {}, true) == std::vector<std::uint8_t>({0, 0, 2, 0xaa, 0xbb}), "empty properties retain stream framing");
    ok &= expect(encode_subgroup_object(DraftVersion::kDraft18, {}, 0, payload) == std::vector<std::uint8_t>({0, 2, 0xaa, 0xbb}), "default wire unchanged");
    auto stream = encode_subgroup_header(DraftVersion::kDraft18, 0, 0, 0, false, true);
    const auto encoded_object = encode_subgroup_object(DraftVersion::kDraft18, {}, 0, payload, props);
    stream.insert(stream.end(), encoded_object.begin(), encoded_object.end());
    std::size_t offset = 0;
    std::uint64_t decoded = 0;
    for (const std::uint64_t expected : {0x31, 0, 0, 0, 5, 8, 1000, 8, 42, 2}) {
        ok &= expect(read_vi64(stream, offset, decoded) && decoded == expected, "independent stream parser matches golden fields");
    }
    ok &= expect(std::vector<std::uint8_t>(stream.begin() + offset, stream.end()) == payload, "independent parser preserves elementary payload");
    for (const std::uint64_t value : std::vector<std::uint64_t>{0, 127, 128, 16383, 16384, 2097151, 2097152, 268435455, 268435456, 34359738367ULL, 34359738368ULL, 4398046511103ULL, 4398046511104ULL, 562949953421311ULL, 562949953421312ULL, 72057594037927935ULL, 72057594037927936ULL, UINT64_MAX}) {
        const auto block = serialize_object_properties(std::vector<ObjectProperty>{{0, value}});
        offset = 0;
        ok &= expect(read_vi64(block, offset, decoded) && decoded == 0 && read_vi64(block, offset, decoded) && decoded == value && offset == block.size(), "full vi64 integer boundary roundtrip");
    }
    ok &= expect(encode_subgroup_object(DraftVersion::kDraft18, 0, 1, {}, {}, true) == std::vector<std::uint8_t>({0, 0, 0, 0}), "zero payload status follows property and payload lengths");
    const auto max_id = serialize_object_properties(std::vector<ObjectProperty>{{UINT64_MAX, std::vector<std::uint8_t>{}}});
    offset = 0;
    ok &= expect(read_vi64(max_id, offset, decoded) && decoded == UINT64_MAX && read_vi64(max_id, offset, decoded) && decoded == 0 && offset == max_id.size(), "full uint64 property ID");
    const std::vector<ObjectProperty> odd{{9, std::vector<std::uint8_t>{0x80}}, {13, std::vector<std::uint8_t>{1, 2}}};
    ok &= expect(serialize_object_properties(odd) == std::vector<std::uint8_t>({9, 1, 0x80, 4, 2, 1, 2}), "odd absolute ID with even delta has length prefix");
    auto rejects = [&](const std::vector<ObjectProperty>& fields) {
        try { serialize_object_properties(fields); } catch (const std::invalid_argument&) { return true; }
        return false;
    };
    ok &= expect(rejects({{9, std::uint64_t{1}}}), "reject LOC-01 integer frame marking");
    ok &= expect(rejects({{8, std::vector<std::uint8_t>{1}}}), "reject even bytes");
    ok &= expect(rejects({{8, std::uint64_t{1}}, {8, std::uint64_t{2}}}), "reject duplicate IDs");
    ok &= expect(rejects({{13, std::vector<std::uint8_t>(65536)}}), "reject oversized odd value");
    ok &= expect(rejects({{13, std::vector<std::uint8_t>(65535)}}), "reject oversized complete block");
    ok &= expect(serialize_object_properties(std::vector<ObjectProperty>{{13, std::vector<std::uint8_t>(65532)}}).size() == 65536, "accept complete block boundary");
    for (const auto draft : {DraftVersion::kDraft14, DraftVersion::kDraft16, DraftVersion::kDraft17}) {
        bool rejected = false;
        try { encode_subgroup_object(draft, {}, 0, payload, props); } catch (const std::invalid_argument&) { rejected = true; }
        ok &= expect(rejected, "properties require draft18");
    }
    return ok;
}

bool test_draft21_identity() {
    bool ok = true;
    ok &= expect(openmoq::publisher::default_alpn(DraftVersion::kDraft21) == "moqt-21", "draft-21 ALPN token");
    ok &= expect(openmoq::publisher::to_string(DraftVersion::kDraft21) == "draft-21", "draft-21 to_string");
    const SetupMessage setup{.draft = DraftVersion::kDraft21, .max_request_id = 1};
    const std::vector<std::uint8_t> bytes = encode_setup_message(setup);
    Uint16Frame frame;
    ok &= expect(expect_uint16_frame(bytes, 0x2f00, frame, "draft-21 setup"),
                 "draft-21 SETUP uses the vi64 unified SETUP type 0x2f00");

    // A relay may advertise MAX_REQUEST_UPDATES (even option 0x08, value only,
    // draft-21 §9.1.7); the publisher's SETUP decode must accept it.
    std::vector<std::uint8_t> options;
    append_moqint(options, DraftVersion::kDraft21, 0x02);  // MAX_REQUEST_ID
    append_moqint(options, DraftVersion::kDraft21, 64);
    append_moqint(options, DraftVersion::kDraft21, 0x06);  // delta to MAX_REQUEST_UPDATES
    append_moqint(options, DraftVersion::kDraft21, 4);
    std::vector<std::uint8_t> server_setup;
    append_moqint(server_setup, DraftVersion::kDraft21, 0x2f00);
    append_control_length(server_setup, DraftVersion::kDraft21, options.size());
    server_setup.insert(server_setup.end(), options.begin(), options.end());
    ServerSetupMessage decoded;
    ok &= expect(decode_setup_response_message(server_setup, DraftVersion::kDraft21, decoded),
                 "draft-21 server SETUP with MAX_REQUEST_UPDATES decodes");
    ok &= expect(decoded.draft == DraftVersion::kDraft21, "draft-21 server SETUP keeps the negotiated draft");
    ServerSetupMessage as_draft18;
    ok &= expect(!decode_setup_response_message(encode_server_setup_message({.draft = DraftVersion::kDraft21}),
                                                DraftVersion::kDraft16, as_draft18),
                 "draft-21 server SETUP is rejected by a draft-16 session");
    return ok;
}

bool test_draft18_and_21_unknown_setup_option_duplicates() {
    bool ok = true;
    for (const DraftVersion draft : {DraftVersion::kDraft18, DraftVersion::kDraft21, DraftVersion::kDraft22, DraftVersion::kDraft23}) {
        const std::string label = draft_label(draft);
        std::vector<std::uint8_t> payload;
        append_moqint(payload, draft, 0x02);  // MAX_REQUEST_ID
        append_moqint(payload, draft, 64);
        append_moqint(payload, draft, 0x9d - 0x02);  // unknown odd option
        append_moqint(payload, draft, 1);
        payload.push_back(0xaa);
        append_moqint(payload, draft, 0);
        append_moqint(payload, draft, 1);
        payload.push_back(0xbb);
        append_moqint(payload, draft, 0x11c - 0x9d);  // unknown even option
        append_moqint(payload, draft, 3);
        append_moqint(payload, draft, 0x11c - 0x11c);  // duplicate unknown even option
        append_moqint(payload, draft, 7);

        std::vector<std::uint8_t> bytes;
        append_moqint(bytes, draft, 0x2f00);
        append_control_length(bytes, draft, payload.size());
        bytes.insert(bytes.end(), payload.begin(), payload.end());
        ServerSetupMessage decoded;
        ok &= expect(decode_setup_response_message(bytes, draft, decoded),
                     label + " permits repeated unknown SETUP option types");

        std::vector<std::uint8_t> duplicate_known_payload;
        append_moqint(duplicate_known_payload, draft, 0x02);
        append_moqint(duplicate_known_payload, draft, 64);
        append_moqint(duplicate_known_payload, draft, 0);
        append_moqint(duplicate_known_payload, draft, 65);
        std::vector<std::uint8_t> duplicate_known;
        append_moqint(duplicate_known, draft, 0x2f00);
        append_control_length(duplicate_known, draft, duplicate_known_payload.size());
        duplicate_known.insert(duplicate_known.end(), duplicate_known_payload.begin(), duplicate_known_payload.end());
        ok &= expect(!decode_setup_response_message(duplicate_known, draft, decoded),
                     label + " rejects duplicate known non-repeatable SETUP option");
    }
    return ok;
}

bool test_draft18_and_21_track_namespace_constraints() {
    bool ok = true;
    for (const DraftVersion draft : {DraftVersion::kDraft18, DraftVersion::kDraft21, DraftVersion::kDraft22, DraftVersion::kDraft23}) {
        const std::string label = draft_label(draft);
        const auto namespace_request = [draft](const std::vector<std::string>& fields) {
            std::vector<std::string_view> field_views;
            field_views.reserve(fields.size());
            for (const std::string& field : fields) field_views.emplace_back(field);
            std::vector<std::uint8_t> payload;
            append_moqint(payload, draft, 1);
            append_track_namespace(payload, draft, field_views);
            append_moqint(payload, draft, 0);
            std::vector<std::uint8_t> bytes;
            append_moqint(bytes, draft, 0x50);
            append_control_length(bytes, draft, payload.size());
            bytes.insert(bytes.end(), payload.begin(), payload.end());
            return bytes;
        };
        SubscribeNamespaceMessage namespace_message;
        ok &= expect(!decode_subscribe_namespace_message(namespace_request({""}), draft, namespace_message),
                     label + " rejects an empty namespace field");
        std::vector<std::string> too_many_fields(33, "x");
        ok &= expect(!decode_subscribe_namespace_message(namespace_request(too_many_fields), draft, namespace_message),
                     label + " rejects more than 32 namespace fields");
        ok &= expect(!decode_subscribe_namespace_message(namespace_request({std::string(4097, 'x')}), draft, namespace_message),
                     label + " rejects an oversized namespace");

        const auto subscribe_request = [draft](const std::vector<std::string>& fields, std::string_view track_name) {
            std::vector<std::string_view> field_views;
            for (const std::string& field : fields) field_views.emplace_back(field);
            std::vector<std::uint8_t> payload;
            append_moqint(payload, draft, 1);
            append_track_namespace(payload, draft, field_views);
            append_string(payload, draft, track_name);
            append_moqint(payload, draft, 0);
            std::vector<std::uint8_t> bytes;
            append_moqint(bytes, draft, 0x03);
            append_control_length(bytes, draft, payload.size());
            bytes.insert(bytes.end(), payload.begin(), payload.end());
            return bytes;
        };
        SubscribeMessage subscribe_message;
        ok &= expect(!decode_subscribe_message(subscribe_request({"x"}, std::string(4096, 'n')), draft, subscribe_message),
                     label + " rejects a full track name over 4096 bytes");
    }
    return ok;
}

bool test_draft18_and_21_server_setup_rejects_client_only_options() {
    bool ok = true;
    for (const DraftVersion draft : {DraftVersion::kDraft18, DraftVersion::kDraft21, DraftVersion::kDraft22, DraftVersion::kDraft23}) {
        for (const auto [option_type, expected_error] :
             {std::pair<std::uint64_t, std::uint64_t>{0x05, 0x19}, {0x01, 0x08}}) {
            std::vector<std::uint8_t> payload;
            append_moqint(payload, draft, option_type);
            append_moqint(payload, draft, 1);
            payload.push_back('x');
            std::vector<std::uint8_t> bytes;
            append_moqint(bytes, draft, 0x2f00);
            append_control_length(bytes, draft, payload.size());
            bytes.insert(bytes.end(), payload.begin(), payload.end());
            ServerSetupMessage decoded;
            const bool decoded_ok = decode_setup_response_message(bytes, draft, decoded);
            ok &= expect(decoded_ok, draft_label(draft) + " decodes server SETUP carrying a forbidden option");
            ok &= expect(decoded.unsupported_server_option_error_code == expected_error,
                         draft_label(draft) + " identifies the matching server SETUP termination code");
        }
    }
    return ok;
}

// Draft-22 LOCATION_FILTER carries no Length (section 9.20.9); pass
// length_prefixed=false to build that form.
std::vector<std::uint8_t> build_draft21_subscribe_with_raw_location_filter(const std::vector<std::uint8_t>& filter,
                                                                            bool length_prefixed = true) {
    constexpr DraftVersion draft = DraftVersion::kDraft21;
    std::vector<std::uint8_t> payload;
    append_moqint(payload, draft, 9);
    append_track_namespace(payload, draft, {"live"});
    append_string(payload, draft, "video");
    append_moqint(payload, draft, 1);     // one parameter
    append_moqint(payload, draft, 0x21);  // LOCATION_FILTER
    if (length_prefixed) {
        append_moqint(payload, draft, filter.size());
    }
    payload.insert(payload.end(), filter.begin(), filter.end());
    std::vector<std::uint8_t> bytes;
    append_moqint(bytes, draft, 0x03);
    append_control_length(bytes, draft, payload.size());
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return bytes;
}

std::vector<std::uint8_t> build_draft21_subscribe_with_location_filter(const std::vector<std::uint64_t>& fields,
                                                                        bool length_prefixed = true) {
    std::vector<std::uint8_t> filter;
    for (const std::uint64_t field : fields) {
        append_moqint(filter, DraftVersion::kDraft21, field);
    }
    return build_draft21_subscribe_with_raw_location_filter(filter, length_prefixed);
}

bool test_draft22_location_filter() {
    bool ok = true;
    ok &= expect(openmoq::publisher::default_alpn(DraftVersion::kDraft22) == "moqt-22", "draft-22 ALPN");
    ServerSetupMessage setup;
    ok &= expect(decode_setup_response_message(encode_server_setup_message({.draft = DraftVersion::kDraft22}),
                                               DraftVersion::kDraft22, setup) && setup.draft == DraftVersion::kDraft22,
                 "draft-22 SETUP retains selected draft");
    struct Case { std::vector<std::uint64_t> fields; std::uint64_t mapped; };
    for (const auto& c : std::vector<Case>{{{0},0}, {{1,0},1}, {{1,3},2}, {{2,0,0},3},
                                          {{2,12,5},3}, {{3,12,5,3},4}, {{4,12,5,3,7},4}, {{5},2}}) {
        SubscribeMessage message;
        ok &= expect(decode_subscribe_message(build_draft21_subscribe_with_location_filter(c.fields, false),
                                               DraftVersion::kDraft22, message) && message.filter_type == c.mapped,
                     "draft-22 explicit location filter form");
        if (c.fields[0] == 3 || c.fields[0] == 4)
            ok &= expect(message.end_group_id == 15, "draft-22 end group delta");
    }
    for (const auto& fields : std::vector<std::vector<std::uint64_t>>{{}, {6}, {0,1}, {1}, {2,1}, {3,1,2}, {4,1,2,3}, {5,0}}) {
        SubscribeMessage message;
        ok &= expect(!decode_subscribe_message(build_draft21_subscribe_with_location_filter(fields, false),
                                                DraftVersion::kDraft22, message), "invalid draft-22 filter rejected");
    }
    SubscribeMessage prefixed;
    ok &= expect(!decode_subscribe_message(build_draft21_subscribe_with_location_filter({4, 12, 5, 3, 7}),
                                           DraftVersion::kDraft22, prefixed),
                 "length-prefixed filter rejected on draft-22");
    return ok;
}

bool test_draft21_location_filter() {
    bool ok = true;
    struct Case {
        std::vector<std::uint64_t> fields;
        std::uint64_t filter_type;
        std::size_t start_group;
        std::size_t start_object;
        std::size_t end_group;
        std::optional<std::size_t> end_object;
        std::string label;
    };
    const std::vector<Case> cases = {
        {{}, 0x00, 0, 0, 0, std::nullopt, "empty LOCATION_FILTER is unfiltered"},
        {{0}, 0x01, 0, 0, 0, std::nullopt, "StartGroup=0 is Next Group Start"},
        {{3}, 0x02, 0, 0, 0, std::nullopt, "relative StartGroup>0 starts at the next object"},
        {{0, 0}, 0x02, 0, 0, 0, std::nullopt, "StartGroup=StartObject=0 is Next Object"},
        {{12, 5}, 0x03, 12, 5, 0, std::nullopt, "two fields are an absolute start"},
        {{12, 5, 3}, 0x04, 12, 5, 15, std::nullopt, "EndGroupDelta is relative to StartGroup"},
        {{12, 5, 3, 7}, 0x04, 12, 5, 15, std::size_t{7}, "EndObject bounds the end group"},
    };
    for (const Case& c : cases) {
        SubscribeMessage subscribe;
        const bool decoded = decode_subscribe_message(build_draft21_subscribe_with_location_filter(c.fields),
                                                      DraftVersion::kDraft21, subscribe);
        ok &= expect(decoded, "draft-21 decode: " + c.label);
        ok &= expect(decoded && subscribe.filter_type == c.filter_type && subscribe.start_group_id == c.start_group &&
                         subscribe.start_object_id == c.start_object && subscribe.end_group_id == c.end_group &&
                         subscribe.end_object_id == c.end_object,
                     "draft-21 mapping: " + c.label);
    }
    SubscribeMessage rejected;
    ok &= expect(!decode_subscribe_message(build_draft21_subscribe_with_location_filter({1, 2, 3, 4, 5}),
                                           DraftVersion::kDraft21, rejected),
                 "draft-21 LOCATION_FILTER rejects a fifth field");
    // StartGroup = 2^64-5 in the 9-byte vi64 form, StartObject = 0, EndGroupDelta = 10.
    std::vector<std::uint8_t> overflow{0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xfb, 0x00, 0x0a};
    ok &= expect(!decode_subscribe_message(build_draft21_subscribe_with_raw_location_filter(overflow),
                                           DraftVersion::kDraft21, rejected),
                 "draft-21 LOCATION_FILTER rejects StartGroup + EndGroupDelta overflow");
    // 0x0c = StartGroup 12, then 0x80 opens a two-byte vi64 with no second byte.
    ok &= expect(!decode_subscribe_message(build_draft21_subscribe_with_raw_location_filter({0x0c, 0x80}),
                                           DraftVersion::kDraft21, rejected),
                 "draft-21 LOCATION_FILTER rejects a truncated trailing field");

    SubscribeMessage draft18;
    std::vector<std::uint8_t> draft18_filter = build_draft21_subscribe_with_location_filter({3, 12, 5});
    ok &= expect(decode_subscribe_message(draft18_filter, DraftVersion::kDraft18, draft18) &&
                     draft18.filter_type == 0x03 && draft18.start_group_id == 12 && draft18.start_object_id == 5,
                 "draft-18 keeps the Filter Type encoding for the same bytes");
    return ok;
}

std::vector<std::uint8_t> build_draft_request_with_include_properties(DraftVersion draft,
                                                                     std::uint64_t message_type,
                                                                     std::uint8_t include_properties) {
    std::vector<std::uint8_t> payload;
    append_moqint(payload, draft, 11);
    append_track_namespace(payload, draft, {"live"});
    if (message_type == 0x03) {
        append_string(payload, draft, "video");
    }
    append_moqint(payload, draft, 1);     // one parameter
    append_moqint(payload, draft, 0x35);  // INCLUDE_PROPERTIES (uint8)
    payload.push_back(include_properties);
    std::vector<std::uint8_t> bytes;
    append_moqint(bytes, draft, message_type);
    append_control_length(bytes, draft, payload.size());
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return bytes;
}

bool test_draft21_include_properties() {
    bool ok = true;
    for (const std::uint8_t value : {std::uint8_t{0}, std::uint8_t{1}}) {
        SubscribeMessage subscribe;
        ok &= expect(decode_subscribe_message(build_draft_request_with_include_properties(DraftVersion::kDraft21, 0x03, value),
                                              DraftVersion::kDraft21, subscribe),
                     "draft-21 SUBSCRIBE accepts INCLUDE_PROPERTIES=" + std::to_string(value));
        SubscribeTracksMessage tracks;
        ok &= expect(decode_subscribe_tracks_message(
                         build_draft_request_with_include_properties(DraftVersion::kDraft21, 0x51, value),
                         DraftVersion::kDraft21, tracks),
                     "draft-21 SUBSCRIBE_TRACKS accepts INCLUDE_PROPERTIES=" + std::to_string(value));
    }
    SubscribeMessage subscribe;
    ok &= expect(!decode_subscribe_message(build_draft_request_with_include_properties(DraftVersion::kDraft21, 0x03, 2),
                                           DraftVersion::kDraft21, subscribe),
                 "draft-21 SUBSCRIBE rejects INCLUDE_PROPERTIES outside 0..1");
    SubscribeTracksMessage tracks;
    ok &= expect(!decode_subscribe_tracks_message(
                     build_draft_request_with_include_properties(DraftVersion::kDraft21, 0x51, 2),
                     DraftVersion::kDraft21, tracks),
                 "draft-21 SUBSCRIBE_TRACKS rejects INCLUDE_PROPERTIES outside 0..1");
    ok &= expect(!decode_subscribe_message(build_draft_request_with_include_properties(DraftVersion::kDraft18, 0x03, 1),
                                           DraftVersion::kDraft18, subscribe),
                 "draft-18 SUBSCRIBE still rejects the undefined 0x35 parameter");
    return ok;
}

std::vector<std::uint8_t> build_fill_parameters_message(DraftVersion draft, std::uint64_t message_type) {
    std::vector<std::uint8_t> payload;
    append_moqint(payload, draft, 11);
    if (message_type == 0x03) {
        append_track_namespace(payload, draft, {"live"});
        append_string(payload, draft, "video");
    } else if (message_type == 0x51) {
        append_track_namespace(payload, draft, {"live"});
    }
    append_moqint(payload, draft, 1);     // one parameter
    append_moqint(payload, draft, 0x23);  // FILL_PARAMETERS, length-prefixed
    append_moqint(payload, draft, 1);     // Length
    append_moqint(payload, draft, 0);     // Number of Parameters: no overrides
    std::vector<std::uint8_t> bytes;
    append_moqint(bytes, draft, message_type);
    append_control_length(bytes, draft, payload.size());
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return bytes;
}

bool test_draft21_fill_parameters() {
    bool ok = true;
    SubscribeMessage subscribe;
    ok &= expect(decode_subscribe_message(build_fill_parameters_message(DraftVersion::kDraft21, 0x03),
                                          DraftVersion::kDraft21, subscribe),
                 "draft-21 SUBSCRIBE accepts FILL_PARAMETERS");
    ok &= expect(!decode_subscribe_message(build_fill_parameters_message(DraftVersion::kDraft18, 0x03),
                                           DraftVersion::kDraft18, subscribe),
                 "draft-18 SUBSCRIBE still rejects the undefined 0x23 parameter");
    RequestUpdateMessage update;
    ok &= expect(decode_request_update_message(build_fill_parameters_message(DraftVersion::kDraft21, 0x02),
                                               DraftVersion::kDraft21, update) &&
                     update.request_id == 11 && update.fill_requested,
                 "draft-21 REQUEST_UPDATE records a FILL_PARAMETERS request");
    SubscribeTracksMessage tracks;
    ok &= expect(decode_subscribe_tracks_message(build_fill_parameters_message(DraftVersion::kDraft21, 0x51),
                                                 DraftVersion::kDraft21, tracks) &&
                     tracks.fill_requested,
                 "draft-21 SUBSCRIBE_TRACKS records a FILL_PARAMETERS request");
    SubscribeTracksMessage draft18_tracks;
    ok &= expect(decode_subscribe_tracks_message(build_fill_parameters_message(DraftVersion::kDraft18, 0x51),
                                                 DraftVersion::kDraft18, draft18_tracks) &&
                     !draft18_tracks.fill_requested,
                 "draft-18 SUBSCRIBE_TRACKS keeps skipping unknown odd parameters");
    RequestUpdateMessage draft18_update;
    ok &= expect(!decode_request_update_message(build_fill_parameters_message(DraftVersion::kDraft18, 0x02),
                                                DraftVersion::kDraft18, draft18_update),
                 "draft-18 REQUEST_UPDATE still rejects the undefined 0x23 parameter");
    ok &= expect(openmoq::publisher::transport::encode_fetch_header(DraftVersion::kDraft21, 93) ==
                     std::vector<std::uint8_t>{0x05, 93},
                 "draft-21 FETCH_HEADER is type 0x05 followed by the Request ID");
    return ok;
}

// Draft-22 SUBSCRIBE for synthetic/d22 "catalog" (request 14) carrying
// FORWARD=1, a NextObject LOCATION_FILTER and FILL_PARAMETERS with the given
// value. With fill {01 21 01 01} this is byte-for-byte the catalog join that
// moq-dev/moq and Shaka Player send.
std::vector<std::uint8_t> build_draft22_catalog_subscribe(const std::vector<std::uint8_t>& fill) {
    std::vector<std::uint8_t> payload{
        0x0e, 0x02, 0x09, 's', 'y', 'n', 't', 'h', 'e', 't', 'i', 'c', 0x03, 'd', '2', '2',
        0x07, 'c', 'a', 't', 'a', 'l', 'o', 'g',
        0x03, 0x10, 0x01, 0x11, 0x05, 0x02, static_cast<std::uint8_t>(fill.size())};
    payload.insert(payload.end(), fill.begin(), fill.end());
    std::vector<std::uint8_t> bytes{0x03, 0x00, static_cast<std::uint8_t>(payload.size())};
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return bytes;
}

std::vector<std::uint8_t> build_draft22_fill_request_update(const std::vector<std::uint8_t>& fill) {
    std::vector<std::uint8_t> payload{0x0e, 0x01, 0x23, static_cast<std::uint8_t>(fill.size())};
    payload.insert(payload.end(), fill.begin(), fill.end());
    std::vector<std::uint8_t> bytes{0x02, 0x00, static_cast<std::uint8_t>(payload.size())};
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return bytes;
}

bool test_draft22_fill_parameters_parameter_count() {
    constexpr DraftVersion draft = DraftVersion::kDraft22;
    bool ok = true;
    const std::vector<std::uint8_t> current_group_join{0x01, 0x21, 0x01, 0x01};
    const std::vector<std::uint8_t> received = build_draft22_catalog_subscribe(current_group_join);
    const std::vector<std::uint8_t> expected_wire{
        0x03, 0x00, 0x23, 0x0e, 0x02, 0x09, 0x73, 0x79, 0x6e, 0x74, 0x68, 0x65, 0x74, 0x69, 0x63,
        0x03, 0x64, 0x32, 0x32, 0x07, 0x63, 0x61, 0x74, 0x61, 0x6c, 0x6f, 0x67,
        0x03, 0x10, 0x01, 0x11, 0x05, 0x02, 0x04, 0x01, 0x21, 0x01, 0x01};
    ok &= expect(received == expected_wire, "draft-22 catalog SUBSCRIBE fixture matches the captured bytes");

    SubscribeMessage subscribe;
    ok &= expect(decode_subscribe_message(received, draft, subscribe) && subscribe.request_id == 14 &&
                     subscribe.track_name == "catalog" && subscribe.forward == 1 &&
                     subscribe.filter_type == 0x02 && subscribe.fill_requested,
                 "draft-22 SUBSCRIBE accepts a counted FILL_PARAMETERS current-group join");
    ok &= expect(subscribe.location_filter && subscribe.location_filter->type == 0x05 &&
                     subscribe.fill_location_filter && subscribe.fill_location_filter->type == 0x01 &&
                     subscribe.fill_location_filter->start_group == 1,
                 "draft-22 SUBSCRIBE keeps the subscription and fill LOCATION_FILTER forms");
    SubscribeMessage absolute_fill;
    ok &= expect(decode_subscribe_message(build_draft22_catalog_subscribe({0x01, 0x21, 0x04, 0x03, 0x01, 0x02, 0x07}),
                                          draft, absolute_fill) &&
                     absolute_fill.fill_location_filter &&
                     absolute_fill.fill_location_filter->type == 0x04 &&
                     absolute_fill.fill_location_filter->start_group == 3 &&
                     absolute_fill.fill_location_filter->start_object == 1 &&
                     absolute_fill.fill_location_filter->end_group_delta == 2 &&
                     absolute_fill.fill_location_filter->end_object == 7,
                 "draft-22 SUBSCRIBE keeps an Absolute Range fill LOCATION_FILTER");

    SubscribeMessage with_group_order;
    ok &= expect(decode_subscribe_message(build_draft22_catalog_subscribe(
                                              {0x02, 0x21, 0x01, 0x01, 0x01, 0x01}),
                                          draft, with_group_order) &&
                     with_group_order.fill_requested,
                 "draft-22 SUBSCRIBE accepts FILL_PARAMETERS with LOCATION_FILTER and GROUP_ORDER");

    const auto decodes = [&](const std::vector<std::uint8_t>& fill) {
        SubscribeMessage message;
        return decode_subscribe_message(build_draft22_catalog_subscribe(fill), draft, message) &&
               message.fill_requested;
    };
    ok &= expect(decodes({0x00}), "draft-22 FILL_PARAMETERS accepts zero parameters");
    ok &= expect(decodes({0x01, 0x21, 0x00}), "draft-22 FILL_PARAMETERS accepts a type-0 nested LOCATION_FILTER");
    ok &= expect(decodes({0x01, 0x21, 0x05}), "draft-22 FILL_PARAMETERS accepts a type-5 nested LOCATION_FILTER");
    ok &= expect(decodes({0x01, 0x20, 0xc8}),
                 "draft-22 FILL_PARAMETERS reads SUBSCRIBER_PRIORITY as uint8 like the enclosing message");
    ok &= expect(!decodes({}), "draft-22 FILL_PARAMETERS rejects an empty value with no parameter count");
    ok &= expect(!decodes({0x21, 0x01, 0x01}), "draft-22 FILL_PARAMETERS rejects parameters without a count");
    ok &= expect(!decodes({0x02, 0x21, 0x01, 0x01}),
                 "draft-22 FILL_PARAMETERS rejects a count larger than the parameters present");
    ok &= expect(!decodes({0x01, 0x21, 0x01, 0x01, 0x01, 0x01}),
                 "draft-22 FILL_PARAMETERS rejects bytes beyond the counted parameters");
    ok &= expect(!decodes({0x01, 0x10, 0x01}), "draft-22 FILL_PARAMETERS still rejects FORWARD inside the fill");

    RequestUpdateMessage update;
    ok &= expect(decode_request_update_message(build_draft22_fill_request_update(current_group_join), draft,
                                               update) &&
                     update.request_id == 14 && update.fill_requested,
                 "draft-22 REQUEST_UPDATE accepts a counted FILL_PARAMETERS");
    RequestUpdateMessage countless_update;
    ok &= expect(!decode_request_update_message(build_draft22_fill_request_update({0x21, 0x01, 0x01}), draft,
                                                countless_update),
                 "draft-22 REQUEST_UPDATE rejects FILL_PARAMETERS without a count");
    return ok;
}

std::vector<std::uint8_t> build_draft21_subscribe_tracks(std::optional<std::uint8_t> group_order,
                                                         std::optional<std::vector<std::uint64_t>> filter_fields) {
    constexpr DraftVersion draft = DraftVersion::kDraft21;
    std::vector<std::uint8_t> payload;
    append_moqint(payload, draft, 93);
    append_track_namespace(payload, draft, {"live"});
    append_moqint(payload, draft, (filter_fields ? 1 : 0) + (group_order ? 1 : 0));
    std::uint64_t previous = 0;
    if (filter_fields) {
        append_moqint(payload, draft, 0x21);
        std::vector<std::uint8_t> filter;
        for (const std::uint64_t field : *filter_fields) {
            append_moqint(filter, draft, field);
        }
        append_moqint(payload, draft, filter.size());
        payload.insert(payload.end(), filter.begin(), filter.end());
        previous = 0x21;
    }
    if (group_order) {
        append_moqint(payload, draft, 0x22 - previous);
        payload.push_back(*group_order);
    }
    std::vector<std::uint8_t> bytes;
    append_moqint(bytes, draft, 0x51);
    append_control_length(bytes, draft, payload.size());
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return bytes;
}

bool test_draft21_subscribe_tracks_parameters() {
    bool ok = true;
    SubscribeTracksMessage tracks;
    ok &= expect(decode_subscribe_tracks_message(build_draft21_subscribe_tracks(std::uint8_t{2}, std::nullopt),
                                                 DraftVersion::kDraft21, tracks) &&
                     tracks.group_order == 2 && !tracks.subscription_filter.has_value(),
                 "draft-21 SUBSCRIBE_TRACKS decodes GROUP_ORDER");
    ok &= expect(!decode_subscribe_tracks_message(build_draft21_subscribe_tracks(std::uint8_t{3}, std::nullopt),
                                                  DraftVersion::kDraft21, tracks),
                 "draft-21 SUBSCRIBE_TRACKS rejects GROUP_ORDER outside Ascending/Descending");
    SubscribeTracksMessage filtered;
    ok &= expect(decode_subscribe_tracks_message(
                     build_draft21_subscribe_tracks(std::nullopt, std::vector<std::uint64_t>{12, 5}),
                     DraftVersion::kDraft21, filtered) &&
                     filtered.subscription_filter.has_value() && filtered.subscription_filter->filter_type == 0x03 &&
                     filtered.subscription_filter->start_group_id == 12 &&
                     filtered.subscription_filter->start_object_id == 5,
                 "draft-21 SUBSCRIBE_TRACKS decodes a LOCATION_FILTER");
    SubscribeTracksMessage malformed;
    ok &= expect(!decode_subscribe_tracks_message(
                     build_draft21_subscribe_tracks(std::nullopt, std::vector<std::uint64_t>{1, 2, 3, 4, 5}),
                     DraftVersion::kDraft21, malformed),
                 "draft-21 SUBSCRIBE_TRACKS rejects a malformed LOCATION_FILTER");
    return ok;
}

bool test_draft21_publish_done_and_framing() {
    bool ok = true;
    // Draft-21 §9.9 widens PUBLISH_DONE Stream Count to 2^64-1, which needs the
    // 9-byte vi64 form (0xff prefix + 8 bytes).
    const std::vector<std::uint8_t> expected_done{
        0x0b, 0x00, 0x0f, 0x02,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0x04, 'd', 'o', 'n', 'e'};
    ok &= expect(openmoq::publisher::transport::encode_publish_done_message(
                     DraftVersion::kDraft21, 1, std::numeric_limits<std::uint64_t>::max(), 0x2, "done") ==
                     expected_done,
                 "draft-21 PUBLISH_DONE carries a 2^64-1 stream count");

    // GOAWAY and the FETCH family stay opaque uint16-length frames: this
    // publisher never decodes their fields, so draft-21's GOAWAY without a
    // Request ID and the restructured FETCH need no parser.
    for (const std::uint64_t message_type : {0x10ULL, 0x16ULL, 0x17ULL, 0x18ULL, 0x19ULL}) {
        std::vector<std::uint8_t> payload;
        append_string(payload, DraftVersion::kDraft21, "opaque");
        std::vector<std::uint8_t> bytes;
        append_moqint(bytes, DraftVersion::kDraft21, message_type);
        bytes.push_back(0);
        bytes.push_back(static_cast<std::uint8_t>(payload.size()));
        bytes.insert(bytes.end(), payload.begin(), payload.end());
        std::size_t message_size = 0;
        ok &= expect(openmoq::publisher::transport::next_control_message(bytes, DraftVersion::kDraft21, message_size) &&
                         message_size == bytes.size(),
                     "draft-21 frames message type " + std::to_string(message_type) + " as an opaque control message");
    }
    return ok;
}

bool test_parameter_length_wrap_is_rejected() {
    bool ok = true;
    // A parameter length near 2^64 must not wrap offset + length and rewind the
    // parser (which re-parses the same bytes for up to 2^64 parameters).
    for (const DraftVersion draft : {DraftVersion::kDraft18, DraftVersion::kDraft21, DraftVersion::kDraft22, DraftVersion::kDraft23}) {
        std::vector<std::uint8_t> payload;
        append_moqint(payload, draft, 1);
        append_track_namespace(payload, draft, {"live"});
        payload.insert(payload.end(), {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff});  // 2^64-1 params
        payload.insert(payload.end(), {0x2b, 0x00});  // odd type, length 0
        payload.push_back(0x02);                      // delta to 0x2d (odd, length-prefixed)
        payload.insert(payload.end(), {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xf6});  // length 2^64-10
        std::vector<std::uint8_t> bytes;
        append_moqint(bytes, draft, 0x51);
        bytes.push_back(0);
        bytes.push_back(static_cast<std::uint8_t>(payload.size()));
        bytes.insert(bytes.end(), payload.begin(), payload.end());
        SubscribeTracksMessage tracks;
        ok &= expect(!decode_subscribe_tracks_message(bytes, draft, tracks),
                     draft_label(draft) + " SUBSCRIBE_TRACKS rejects a wrapping parameter length");
    }
    return ok;
}

bool test_draft21_subscribe_tracks_rejects_range_filters() {
    bool ok = true;
    // MAX_FILTER_RANGES defaults to 0 (§9.1.6), so a peer MUST NOT send range
    // filters; 0x26/0x28 are even-typed yet length-prefixed, so they must be
    // rejected before the even/odd dispatch rather than mis-framed.
    for (const std::uint64_t filter_type : {0x25ULL, 0x26ULL, 0x27ULL, 0x28ULL, 0x29ULL}) {
        constexpr DraftVersion draft = DraftVersion::kDraft21;
        std::vector<std::uint8_t> payload;
        append_moqint(payload, draft, 93);
        append_track_namespace(payload, draft, {"live"});
        append_moqint(payload, draft, 1);
        append_moqint(payload, draft, filter_type);
        append_moqint(payload, draft, 1);  // nonempty range set
        append_moqint(payload, draft, 0);  // open-ended range from 0
        std::vector<std::uint8_t> bytes;
        append_moqint(bytes, draft, 0x51);
        bytes.push_back(0);
        bytes.push_back(static_cast<std::uint8_t>(payload.size()));
        bytes.insert(bytes.end(), payload.begin(), payload.end());
        SubscribeTracksMessage tracks;
        ok &= expect(decode_subscribe_tracks_message(bytes, draft, tracks) &&
                         tracks.has_unnegotiated_range_filter,
                     "draft-21 SUBSCRIBE_TRACKS identifies unnegotiated range filter " +
                         std::to_string(filter_type));
    }
    return ok;
}

std::vector<std::uint8_t> build_draft21_request_update_with_raw_filter(const std::vector<std::uint8_t>& filter) {
    constexpr DraftVersion draft = DraftVersion::kDraft21;
    std::vector<std::uint8_t> payload;
    append_moqint(payload, draft, 11);
    append_moqint(payload, draft, 1);
    append_moqint(payload, draft, 0x21);
    append_moqint(payload, draft, filter.size());
    payload.insert(payload.end(), filter.begin(), filter.end());
    std::vector<std::uint8_t> bytes;
    append_moqint(bytes, draft, 0x02);
    bytes.push_back(0);
    bytes.push_back(static_cast<std::uint8_t>(payload.size()));
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return bytes;
}

bool test_draft21_request_update_filter_errors() {
    bool ok = true;
    // §9.20.10: StartGroup + EndGroupDelta beyond 2^64-1 is a PROTOCOL_VIOLATION,
    // not a key/value formatting error.
    RequestUpdateMessage update;
    RequestUpdateDecodeError error = RequestUpdateDecodeError::kNone;
    ok &= expect(!decode_request_update_message(
                     build_draft21_request_update_with_raw_filter(
                         {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xfb, 0x00, 0x0a}),
                     DraftVersion::kDraft21, update, &error) &&
                     error == RequestUpdateDecodeError::kSemantic,
                 "draft-21 REQUEST_UPDATE LOCATION_FILTER overflow is a semantic (PROTOCOL_VIOLATION) error");
    RequestUpdateMessage truncated;
    error = RequestUpdateDecodeError::kNone;
    ok &= expect(!decode_request_update_message(build_draft21_request_update_with_raw_filter({0x0c, 0x80}),
                                                DraftVersion::kDraft21, truncated, &error) &&
                     error == RequestUpdateDecodeError::kKeyValueFormatting,
                 "draft-21 REQUEST_UPDATE truncated LOCATION_FILTER stays a key/value formatting error");
    return ok;
}

std::vector<openmoq::publisher::ObjectProperty> priority_property(std::uint64_t priority) {
    return {{0x0e, priority}};
}

bool test_default_publisher_priority_track_property() {
    bool ok = true;
    // DEFAULT_PUBLISHER_PRIORITY (0x0E) is the only Track Property, so its Delta
    // Type is 0x0E; an even type carries a bare vi64 (64 is one byte, 128 two).
    for (const DraftVersion draft : {DraftVersion::kDraft18, DraftVersion::kDraft21, DraftVersion::kDraft22,
                                     DraftVersion::kDraft23}) {
        TrackMessage publish{.draft = draft, .track_name = "t", .track_namespace = "n", .request_id = 2,
                             .track_alias = 3};
        const auto unset = encode_track_message(publish);
        ok &= expect(unset == frame(draft, 0x1d, {2, 1, 1, 'n', 1, 't', 3, 0}),
                     draft_label(draft) + " PUBLISH without a priority keeps its bytes");
        publish.track_properties = priority_property(64);
        ok &= expect(encode_track_message(publish) == frame(draft, 0x1d, {2, 1, 1, 'n', 1, 't', 3, 0, 0x0e, 0x40}),
                     draft_label(draft) + " PUBLISH carries DEFAULT_PUBLISHER_PRIORITY 64 as its Track Properties");
        publish.track_properties = priority_property(128);
        const auto encoded_128 = encode_track_message(publish);
        ok &= expect(encoded_128.size() == unset.size() + 3 &&
                         std::vector<std::uint8_t>(encoded_128.end() - 3, encoded_128.end()) ==
                             std::vector<std::uint8_t>({0x0e, 0x80, 0x80}),
                     draft_label(draft) + " PUBLISH encodes priority 128 as a two-byte vi64");

        ok &= expect(encode_subscribe_ok_message(draft, 9, 1, 3, 7, true, priority_property(64)) ==
                         frame(draft, 0x04, {0x01, 0x01, 0x09, 0x03, 0x07, 0x0e, 0x40}),
                     draft_label(draft) + " SUBSCRIBE_OK puts DEFAULT_PUBLISHER_PRIORITY after LARGEST_OBJECT");
        ok &= expect(encode_subscribe_ok_message(draft, 9, 1, 0, 0, false, priority_property(0)) ==
                         frame(draft, 0x04, {0x01, 0x00, 0x0e, 0x00}),
                     draft_label(draft) + " SUBSCRIBE_OK carries DEFAULT_PUBLISHER_PRIORITY 0");
        ok &= expect(encode_subscribe_ok_message(draft, 9, 1, 3, 7, true, {}) ==
                         encode_subscribe_ok_message(draft, 9, 1, 3, 7, true),
                     draft_label(draft) + " SUBSCRIBE_OK without a priority keeps its bytes");
    }
    // Drafts before 18 have no Track Properties here; the field is ignored.
    for (const DraftVersion draft : {DraftVersion::kDraft14, DraftVersion::kDraft16}) {
        TrackMessage publish{.draft = draft, .track_name = "t", .track_namespace = "n", .request_id = 2,
                             .track_alias = 3};
        const auto unset = encode_track_message(publish);
        publish.track_properties = priority_property(64);
        ok &= expect(encode_track_message(publish) == unset, draft_label(draft) + " PUBLISH ignores the priority");
        ok &= expect(encode_subscribe_ok_message(draft, 9, 1, 3, 7, true, priority_property(64)) ==
                         encode_subscribe_ok_message(draft, 9, 1, 3, 7, true),
                     draft_label(draft) + " SUBSCRIBE_OK ignores the priority");
    }
    return ok;
}

bool test_decoder_config_track_property() {
    bool ok = true;
    // MSF-02 section 12.2: VIDEO_CONFIG (0x0D) and AUDIO_CONFIG (0x0F) are odd
    // types, so each carries a Length and its bytes. Types are delta-encoded in
    // ascending order: with DEFAULT_PUBLISHER_PRIORITY (0x0E), VIDEO_CONFIG
    // goes first and the priority's Delta Type is 1; AUDIO_CONFIG follows the
    // priority with Delta Type 1.
    for (const DraftVersion draft : {DraftVersion::kDraft18, DraftVersion::kDraft21, DraftVersion::kDraft22,
                                     DraftVersion::kDraft23}) {
        TrackMessage publish{.draft = draft, .track_name = "t", .track_namespace = "n", .request_id = 2,
                             .track_alias = 3};
        publish.track_properties = {{0x0d, std::vector<std::uint8_t>{0xaa, 0xbb}}};
        ok &= expect(encode_track_message(publish) ==
                         frame(draft, 0x1d, {2, 1, 1, 'n', 1, 't', 3, 0, 0x0d, 0x02, 0xaa, 0xbb}),
                     draft_label(draft) + " PUBLISH carries VIDEO_CONFIG as a length-prefixed Track Property");
        publish.track_properties = {{0x0e, std::uint64_t{64}}, {0x0d, std::vector<std::uint8_t>{0xaa}}};
        ok &= expect(encode_track_message(publish) ==
                         frame(draft, 0x1d, {2, 1, 1, 'n', 1, 't', 3, 0, 0x0d, 0x01, 0xaa, 0x01, 0x40}),
                     draft_label(draft) + " PUBLISH sorts VIDEO_CONFIG before DEFAULT_PUBLISHER_PRIORITY");
        const std::vector<openmoq::publisher::ObjectProperty> audio{{0x0e, std::uint64_t{64}},
                                                                    {0x0f, std::vector<std::uint8_t>{0x12, 0x10}}};
        ok &= expect(encode_subscribe_ok_message(draft, 9, 1, 0, 0, false, audio) ==
                         frame(draft, 0x04, {0x01, 0x00, 0x0e, 0x40, 0x01, 0x02, 0x12, 0x10}),
                     draft_label(draft) + " SUBSCRIBE_OK puts AUDIO_CONFIG after DEFAULT_PUBLISHER_PRIORITY");
    }
    return ok;
}

bool test_largest_object_parameter_is_a_bare_location() {
    bool ok = true;
    // LARGEST_OBJECT (0x09) is "a Location" (draft-18 10.2.11, draft-21 9.20.18): two vi64s
    // with no length prefix on drafts that define per-parameter encodings (17+). Draft 16
    // still frames it as an odd KVP with a length.
    for (const DraftVersion draft : {DraftVersion::kDraft18, DraftVersion::kDraft21, DraftVersion::kDraft22, DraftVersion::kDraft23}) {
        ok &= expect(openmoq::publisher::transport::encode_subscribe_ok_message(draft, 9, 1, 3, 7, true) ==
                         frame(draft, 0x04, {0x01, 0x01, 0x09, 0x03, 0x07}),
                     draft_label(draft) + " SUBSCRIBE_OK carries LARGEST_OBJECT as a bare Location");
        ok &= expect(encode_request_ok_message(draft, 93, 3, 7) == frame(draft, 0x07, {0x01, 0x09, 0x03, 0x07}),
                     draft_label(draft) + " REQUEST_UPDATE_OK carries LARGEST_OBJECT as a bare Location");
    }
    const std::vector<std::uint8_t> draft16 =
        openmoq::publisher::transport::encode_subscribe_ok_message(DraftVersion::kDraft16, 9, 1, 3, 7, true);
    const std::vector<std::uint8_t> draft16_largest{0x09, 0x02, 0x03, 0x07};
    ok &= expect(std::search(draft16.begin(), draft16.end(), draft16_largest.begin(), draft16_largest.end()) !=
                     draft16.end(),
                 "draft-16 SUBSCRIBE_OK keeps LARGEST_OBJECT length-prefixed");
    return ok;
}

bool test_publisher_datagrams() {
    using openmoq::publisher::transport::validate_publisher_datagram;
    using openmoq::publisher::transport::encode_varint;
    bool ok = true;
    for (const auto draft : {DraftVersion::kDraft14, DraftVersion::kDraft16, DraftVersion::kDraft17,
                             DraftVersion::kDraft18, DraftVersion::kDraft21, DraftVersion::kDraft22,
                             DraftVersion::kDraft23}) {
        const auto validate = [draft](std::initializer_list<std::uint8_t> bytes) {
            return validate_publisher_datagram(std::vector<std::uint8_t>(bytes), draft);
        };
        // Every valid type must have its own mandatory fields, including the
        // draft-14 priority byte. Payload may be empty.
        for (std::uint64_t type = 0; type < 256; ++type) {
            const std::vector<std::uint64_t> valid_types = draft == DraftVersion::kDraft14
                ? std::vector<std::uint64_t>{0, 1, 2, 3, 4, 5, 6, 7, 0x20, 0x21}
                : std::vector<std::uint64_t>{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
                                             0x20, 0x21, 0x24, 0x25, 0x28, 0x29, 0x2c, 0x2d};
            const bool expected = std::find(valid_types.begin(), valid_types.end(), type) != valid_types.end();
            std::vector<std::uint8_t> bytes;
            if (openmoq::publisher::is_draft21_or_later(draft)) {
                append_moqint(bytes, draft, type);
            } else {
                const auto encoded = encode_varint(type);
                bytes.insert(bytes.end(), encoded.begin(), encoded.end());
            }
            append_moqint(bytes, draft, 16384); // multi-byte alias
            append_moqint(bytes, draft, 128); // multi-byte group ID
            if ((type & 4) == 0) append_moqint(bytes, draft, 129);
            if (draft == DraftVersion::kDraft14 || (type & 8) == 0) bytes.push_back(255);
            if ((type & 1) != 0) {
                bytes.insert(bytes.end(), {2, 2, 0}); // numeric property
            }
            if ((type & 0x20) != 0) bytes.push_back(0);
            ok &= expect(validate_publisher_datagram(bytes, draft) == expected,
                         draft_label(draft) + " datagram type " + std::to_string(type));
        }
        ok &= expect(!validate({}), "empty datagram rejected");
        ok &= expect(!validate({0, 1, 2}), "missing ID/priority rejected");
        ok &= expect(!validate({1, 1, 2, 3, 0, 0}), "zero properties length rejected");
        ok &= expect(!validate({1, 1, 2, 3, 0, 3, 1, 2, 0}), "truncated byte property rejected");
        ok &= expect(!validate({0x20, 1, 2, 3, 0, 2}), "unknown status rejected");
        ok &= expect(!validate({0x20, 1, 2, 3, 0, 3, 0}), "status with trailing payload rejected");
        ok &= expect(validate({0x20, 1, 2, 3, 0, 3}), "End of Group status accepted");
        if (draft != DraftVersion::kDraft14) {
            ok &= expect(!validate({0x2d, 1, 2, 2, 2, 0, 3}), "non-Normal status with properties rejected");
        }
        if (draft == DraftVersion::kDraft17 || is_draft18_or_later(draft)) {
            ok &= expect(!validate({0x0c, 0xff}), "truncated vi64 rejected");
            // The older test encoder only handles vi64 through 28 bits.
            std::vector<std::uint8_t> properties{0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xfe};
            append_moqint(properties, draft, 0);
            append_moqint(properties, draft, 2); // wraps delta Type
            append_moqint(properties, draft, 0);
            std::vector<std::uint8_t> bytes{0x0d, 1, 2};
            append_moqint(bytes, draft, properties.size());
            bytes.insert(bytes.end(), properties.begin(), properties.end());
            ok &= expect(!validate_publisher_datagram(bytes, draft), "property Type overflow rejected");
            properties.clear();
            append_moqint(properties, draft, 1);
            append_moqint(properties, draft, 65536);
            properties.resize(properties.size() + 65536);
            bytes = {0x0d, 1, 2};
            append_moqint(bytes, draft, properties.size());
            bytes.insert(bytes.end(), properties.begin(), properties.end());
            ok &= expect(!validate_publisher_datagram(bytes, draft), "oversized property value rejected");
        }
        if (is_draft18_or_later(draft)) {
            std::vector<std::uint8_t> padding;
            if (openmoq::publisher::is_draft21_or_later(draft)) padding = {0xf0, 0x13, 0x2b, 0x3e, 0x29};
            else padding = encode_varint(0x132B3E29);
            ok &= expect(validate_publisher_datagram(padding, draft), "empty padding accepted");
            padding.insert(padding.end(), {0, 0, 0x42});
            ok &= expect(validate_publisher_datagram(padding, draft), "padding contents discarded");
        }
    }
    return ok;
}

bool test_draft22_generic_framing_and_subscribe_range() {
    bool ok = true;
    for (auto draft : {DraftVersion::kDraft18, DraftVersion::kDraft21, DraftVersion::kDraft22, DraftVersion::kDraft23}) {
        for (auto type : {0x7e, 0x0d, 0x22, 0x0f}) {
            std::vector<std::uint8_t> bytes = frame(draft, type, {9});
            const std::size_t message_size = bytes.size();
            bytes.insert(bytes.end(), {0x10, 0, 0});
            std::size_t size = 0;
            ok &= expect(next_control_message(bytes, draft, size) && size == message_size,
                         "generic framing consumes one complete unknown/status message");
            ok &= expect(!next_control_message(std::span(bytes).first(message_size - 1), draft, size),
                         "generic framing waits for the body");
        }
    }
    for (auto type : {0x25, 0x26, 0x27, 0x28, 0x29}) {
        std::vector<std::uint8_t> bytes{3, 0, 9, 1, 1, 1, 'n', 1, 't', 1,
                                       static_cast<std::uint8_t>(type), 0};
        SubscribeMessage sub;
        ok &= expect(decode_subscribe_message(bytes, DraftVersion::kDraft22, sub),
                     "SUBSCRIBE accepts empty range parameter framing");
        ok &= expect(!sub.has_unnegotiated_range_filter, "empty range means no filter in draft22");
        bytes[2] = 10;
        bytes.back() = 1;
        bytes.push_back(0);
        ok &= expect(decode_subscribe_message(bytes, DraftVersion::kDraft22, sub),
                     "SUBSCRIBE accepts nonempty range parameter framing");
        ok &= expect(sub.has_unnegotiated_range_filter, "nonempty range exceeds zero negotiated limit");
        bytes.back() = 0xff;
        bytes[bytes.size() - 2] = 2;
        ok &= expect(!decode_subscribe_message(bytes, DraftVersion::kDraft22, sub),
                     "SUBSCRIBE rejects truncated range length");
    }
    for (auto draft : {DraftVersion::kDraft21, DraftVersion::kDraft22, DraftVersion::kDraft23}) {
        const std::vector<std::uint8_t> empty_range = frame(draft, 0x51, {1,1,1,'n',1,0x26,0});
        SubscribeTracksMessage msg;
        ok &= expect(decode_subscribe_tracks_message(empty_range,draft,msg) && !msg.has_unnegotiated_range_filter,
                     "empty SUBSCRIBE_TRACKS range means no filter");
    }
    return ok;
}

bool test_draft22_wire_api_boundaries() {
    using openmoq::publisher::transport::GoawayMessage;
    using openmoq::publisher::transport::decode_goaway_message;
    using openmoq::publisher::transport::decode_vi64;
    using openmoq::publisher::transport::encode_namespace_notification;
    bool ok = true;
    for (std::size_t length = 5; length <= 9; ++length) {
        std::vector<std::uint8_t> bytes(length, 0xff);
        bytes.front() = static_cast<std::uint8_t>(0xff << (9 - length));
        std::size_t offset = 0;
        std::uint64_t value = 0;
        ok &= expect(decode_vi64(bytes, offset, value) && offset == length,
                     "full vi64 accepts long integer");
        offset = 0;
        ok &= expect(!decode_vi64(std::span(bytes).first(length - 1), offset, value) && offset == 0,
                     "truncated vi64 does not consume bytes");
        if (length == 9) ok &= expect(value == UINT64_MAX, "vi64 preserves full uint64 domain");
    }
    GoawayMessage goaway;
    const std::vector<std::uint8_t> valid{0x10,0,5,3,'u','r','i',7};
    ok &= expect(decode_goaway_message(valid, DraftVersion::kDraft22, goaway) &&
                 goaway.new_session_uri == "uri" && goaway.timeout_ms == 7, "GOAWAY URI and timeout decode");
    ok &= expect(decode_goaway_message(std::vector<std::uint8_t>{0x10,0,2,0,0}, DraftVersion::kDraft22, goaway) &&
                 goaway.new_session_uri.empty(), "GOAWAY empty URI reuses endpoint");
    ok &= expect(!decode_goaway_message(std::vector<std::uint8_t>{0x10,0,1,0}, DraftVersion::kDraft22, goaway),
                 "GOAWAY requires timeout");
    auto trailing = valid; trailing.push_back(0); trailing[2]++;
    ok &= expect(!decode_goaway_message(trailing, DraftVersion::kDraft22, goaway), "GOAWAY rejects trailing payload");
    std::vector<std::uint8_t> oversized_uri{0x10,0,0};
    append_vi64(oversized_uri, 8193);
    oversized_uri.insert(oversized_uri.end(), 8193, 'a'); oversized_uri.push_back(0);
    oversized_uri[1] = static_cast<std::uint8_t>((oversized_uri.size()-3)>>8);
    oversized_uri[2] = static_cast<std::uint8_t>(oversized_uri.size()-3);
    ok &= expect(!decode_goaway_message(oversized_uri, DraftVersion::kDraft22, goaway), "GOAWAY bounds URI at 8192");
    oversized_uri.erase(oversized_uri.end() - 2);
    oversized_uri[3] = 0xa0; oversized_uri[4] = 0;
    oversized_uri[1] = static_cast<std::uint8_t>((oversized_uri.size()-3)>>8);
    oversized_uri[2] = static_cast<std::uint8_t>(oversized_uri.size()-3);
    ok &= expect(decode_goaway_message(oversized_uri, DraftVersion::kDraft22, goaway) &&
                 goaway.new_session_uri.size() == 8192, "GOAWAY accepts maximum URI");
    const std::vector<std::string> suffix{"live","video"};
    ok &= expect(encode_namespace_notification(DraftVersion::kDraft22, suffix) ==
                 std::vector<std::uint8_t>({8,0,12,2,4,'l','i','v','e',5,'v','i','d','e','o'}),
                 "NAMESPACE serializes suffix without request id or prefix");
    ok &= expect(encode_namespace_notification(DraftVersion::kDraft22, {}) == std::vector<std::uint8_t>({8,0,1,0}),
                 "NAMESPACE empty suffix represents matching prefix");
    ok &= expect(encode_namespace_notification(DraftVersion::kDraft22, std::vector<std::string>{""}).empty(),
                 "NAMESPACE rejects empty tuple field");
    ok &= expect(encode_namespace_notification(DraftVersion::kDraft22, std::vector<std::string>(33,"n")).empty(),
                 "NAMESPACE rejects excessive tuple count");
    ok &= expect(encode_namespace_notification(DraftVersion::kDraft22, std::vector<std::string>{std::string(4097,'n')}).empty(),
                 "NAMESPACE rejects excessive suffix length");
    for (auto draft : {DraftVersion::kDraft18,DraftVersion::kDraft21,DraftVersion::kDraft22, DraftVersion::kDraft23}) {
        for (std::uint8_t alias_type : {0,2}) {
            const std::vector<std::uint8_t> sub_bytes = frame(draft, 3, {1,1,1,'n',1,'t',1,3,2,alias_type,0});
            SubscribeMessage sub;
            ok &= expect(decode_subscribe_message(sub_bytes,draft,sub) && sub.unknown_authorization_token_alias &&
                         !sub.malformed_authorization_token, "SUBSCRIBE detects unregistered valid token alias");
            for (auto type : {0x50,0x51}) {
                const std::vector<std::uint8_t> bytes = frame(draft, type, {1,1,1,'n',1,3,2,alias_type,0});
                if (type == 0x50) {
                    SubscribeNamespaceMessage msg;
                    ok &= expect(decode_subscribe_namespace_message(bytes,draft,msg) && msg.unknown_authorization_token_alias,
                                 "SUBSCRIBE_NAMESPACE detects unregistered alias");
                } else {
                    SubscribeTracksMessage msg;
                    ok &= expect(decode_subscribe_tracks_message(bytes,draft,msg) && msg.unknown_authorization_token_alias,
                                 "SUBSCRIBE_TRACKS detects unregistered alias");
                }
            }
            RequestUpdateMessage update;
            RequestUpdateDecodeError error;
            const std::vector<std::uint8_t> bytes = frame(draft, 2, {3,1,3,2,alias_type,0});
            ok &= expect(!decode_request_update_message(bytes,draft,update,&error) &&
                         error == RequestUpdateDecodeError::kUnknownAuthTokenAlias,
                         "REQUEST_UPDATE rejects unregistered token alias");
        }
    }
    return ok;
}

// SUBSCRIBE {request 1, namespace "n", track name, parameters}.
std::vector<std::uint8_t> build_subscribe(DraftVersion draft,
                                          std::string_view track_name,
                                          std::uint64_t parameter_count,
                                          const std::vector<std::uint8_t>& parameters) {
    std::vector<std::uint8_t> payload;
    append_moqint(payload, draft, 1);
    append_track_namespace(payload, draft, {"n"});
    append_string(payload, draft, track_name);
    append_moqint(payload, draft, parameter_count);
    payload.insert(payload.end(), parameters.begin(), parameters.end());
    return frame(draft, 0x03, payload);
}

// SUBSCRIBE_TRACKS {request 1, prefix "n", parameters}.
std::vector<std::uint8_t> build_subscribe_tracks(DraftVersion draft,
                                                 std::uint64_t parameter_count,
                                                 const std::vector<std::uint8_t>& parameters) {
    std::vector<std::uint8_t> payload;
    append_moqint(payload, draft, 1);
    append_track_namespace(payload, draft, {"n"});
    append_moqint(payload, draft, parameter_count);
    payload.insert(payload.end(), parameters.begin(), parameters.end());
    return frame(draft, 0x51, payload);
}

bool test_draft23_framing_and_setup() {
    using openmoq::publisher::transport::decode_control_message_header;
    bool ok = true;
    constexpr DraftVersion d23 = DraftVersion::kDraft23;
    ok &= expect(openmoq::publisher::default_alpn(d23) == "moqt-23", "draft-23 ALPN");
    ok &= expect(openmoq::publisher::is_draft22_or_later(d23) && openmoq::publisher::is_draft21_or_later(d23) &&
                     is_draft18_or_later(d23) && !openmoq::publisher::is_draft23_or_later(DraftVersion::kDraft22),
                 "draft-23 inherits the draft-18+ predicates");

    // Draft-23 §9: Length is a vi64, one byte up to 127 and two bytes above;
    // draft-22 always writes two bytes.
    for (const std::size_t reason_size : {std::size_t{40}, std::size_t{200}}) {
        const auto bytes = encode_request_error_message(d23, 4, 0x10, 0, std::string(reason_size, 'r'));
        std::uint64_t type = 0;
        std::size_t payload_offset = 0;
        std::size_t payload_length = 0;
        ok &= expect(decode_control_message_header(bytes, d23, type, payload_offset, payload_length) &&
                         type == 0x05 && payload_offset + payload_length == bytes.size() &&
                         payload_offset == (payload_length <= 127 ? 2u : 3u),
                     "draft-23 REQUEST_ERROR uses a vi64 Length");
        std::size_t size = 0;
        ok &= expect(next_control_message(bytes, d23, size) && size == bytes.size(),
                     "draft-23 framing consumes a vi64-length message");
        RequestError error;
        ok &= expect(decode_request_error(bytes, d23, error) && error.reason.size() == reason_size,
                     "draft-23 REQUEST_ERROR round-trips");
        ok &= expect(!decode_request_error(bytes, DraftVersion::kDraft22, error),
                     "draft-22 does not read a vi64 Length");
    }

    // A body over 65535 bytes fails instead of truncating: a 16-bit Length
    // cannot carry it, and draft-23 never sends past the default
    // MAX_CONTROL_MESSAGE_SIZE.
    TrackMessage big{.draft = DraftVersion::kDraft22, .track_name = "t", .track_namespace = "n",
                     .authorization_token = std::vector<std::uint8_t>(70000, 0x01)};
    ok &= expect(encode_track_message(big).empty(), "draft-22 refuses a PUBLISH over 65535 bytes");
    big.draft = d23;
    ok &= expect(encode_track_message(big).empty(), "draft-23 refuses a PUBLISH over 65535 bytes");
    big.authorization_token = std::vector<std::uint8_t>(1000, 0x01);
    const auto big_bytes = encode_track_message(big);
    std::size_t big_size = 0;
    ok &= expect(!big_bytes.empty() && next_control_message(big_bytes, d23, big_size) && big_size == big_bytes.size() &&
                     (big_bytes[1] & 0xc0) == 0x80,
                 "draft-23 frames a 1000+ byte PUBLISH with a two-byte vi64 Length");

    // Server SETUP: vi64 Length, and MAX_CONTROL_MESSAGE_SIZE (0x09) of at least 65535.
    ServerSetupMessage setup;
    ok &= expect(decode_setup_response_message(encode_server_setup_message({.draft = d23}), d23, setup) &&
                     setup.draft == d23 && setup.max_control_message_size == 65535,
                 "draft-23 SETUP round-trips with the default control message limit");
    const auto setup_with_limit = [&](std::uint64_t limit) {
        std::vector<std::uint8_t> options;
        append_moqint(options, d23, 0x02);  // MAX_REQUEST_ID
        append_moqint(options, d23, 64);
        append_moqint(options, d23, 0x09 - 0x02);  // MAX_CONTROL_MESSAGE_SIZE, odd so Length-prefixed
        std::vector<std::uint8_t> value;
        append_moqint(value, d23, limit);
        append_moqint(options, d23, value.size());
        options.insert(options.end(), value.begin(), value.end());
        return frame(d23, 0x2f00, options);
    };
    ok &= expect(decode_setup_response_message(setup_with_limit(1 << 20), d23, setup) &&
                     setup.max_control_message_size == (1 << 20),
                 "draft-23 SETUP records the peer MAX_CONTROL_MESSAGE_SIZE");
    ok &= expect(!decode_setup_response_message(setup_with_limit(1000), d23, setup),
                 "draft-23 SETUP rejects a MAX_CONTROL_MESSAGE_SIZE below 65535");
    return ok;
}

bool test_draft23_paused_parameter() {
    bool ok = true;
    constexpr DraftVersion d23 = DraftVersion::kDraft23;
    SubscribeMessage subscribe;
    // PAUSED (0x11) is a bare uint8 despite its odd type, and inverts FORWARD.
    ok &= expect(decode_subscribe_message(build_subscribe(d23, "t", 1, {0x11, 1}), d23, subscribe) &&
                     subscribe.forward == 0,
                 "draft-23 SUBSCRIBE PAUSED=1 stops forwarding");
    ok &= expect(decode_subscribe_message(build_subscribe(d23, "t", 1, {0x11, 0}), d23, subscribe) &&
                     subscribe.forward == 1,
                 "draft-23 SUBSCRIBE PAUSED=0 forwards");
    ok &= expect(decode_subscribe_message(build_subscribe(d23, "t", 0, {}), d23, subscribe) && subscribe.forward == 1,
                 "draft-23 SUBSCRIBE without PAUSED forwards");
    ok &= expect(!decode_subscribe_message(build_subscribe(d23, "t", 1, {0x11, 2}), d23, subscribe),
                 "draft-23 SUBSCRIBE rejects PAUSED outside 0..1");
    ok &= expect(!decode_subscribe_message(build_subscribe(d23, "t", 1, {0x10, 1}), d23, subscribe),
                 "draft-23 SUBSCRIBE rejects FORWARD as an unknown parameter");
    ok &= expect(decode_subscribe_message(build_subscribe(DraftVersion::kDraft22, "t", 1, {0x10, 0}),
                                          DraftVersion::kDraft22, subscribe) &&
                     subscribe.forward == 0,
                 "draft-22 SUBSCRIBE keeps FORWARD");
    ok &= expect(!decode_subscribe_message(build_subscribe(DraftVersion::kDraft22, "t", 1, {0x11, 1}),
                                           DraftVersion::kDraft22, subscribe),
                 "draft-22 SUBSCRIBE does not know PAUSED");
    // PAUSED (0x11) followed by SUBSCRIBER_PRIORITY (0x20): the uint8 must not be read as a Length.
    ok &= expect(decode_subscribe_message(build_subscribe(d23, "t", 2, {0x11, 1, 0x20 - 0x11, 7}), d23, subscribe) &&
                     subscribe.forward == 0 && subscribe.subscriber_priority == 7,
                 "draft-23 SUBSCRIBE reads the parameter after PAUSED");

    SubscribeTracksMessage tracks;
    ok &= expect(decode_subscribe_tracks_message(build_subscribe_tracks(d23, 1, {0x11, 1}), d23, tracks) &&
                     tracks.forward == 0,
                 "draft-23 SUBSCRIBE_TRACKS PAUSED=1 pauses future subscriptions");
    ok &= expect(!decode_subscribe_tracks_message(build_subscribe_tracks(d23, 1, {0x10, 1}), d23, tracks),
                 "draft-23 SUBSCRIBE_TRACKS rejects FORWARD");

    RequestUpdateMessage update;
    ok &= expect(decode_request_update_message(frame(d23, 0x02, {5, 1, 0x11, 1}), d23, update) &&
                     update.forward == std::optional<std::uint8_t>{0},
                 "draft-23 REQUEST_UPDATE PAUSED=1 pauses");
    ok &= expect(decode_request_update_message(frame(d23, 0x02, {5, 0}), d23, update) && !update.forward,
                 "draft-23 REQUEST_UPDATE without PAUSED leaves the state unchanged");
    ok &= expect(!decode_request_update_message(frame(d23, 0x02, {5, 1, 0x10, 1}), d23, update),
                 "draft-23 REQUEST_UPDATE rejects FORWARD");
    return ok;
}

bool test_draft23_fill_parameters() {
    bool ok = true;
    constexpr DraftVersion d23 = DraftVersion::kDraft23;
    SubscribeMessage subscribe;
    // FILL_PARAMETERS (0x23) is a Number of Parameters, then that many
    // parameters; INCLUDE_PROPERTIES (0x35) after it checks the walk ends there.
    ok &= expect(decode_subscribe_message(build_subscribe(d23, "t", 2, {0x23, 0, 0x35 - 0x23, 1}), d23, subscribe) &&
                     subscribe.fill_requested,
                 "draft-23 SUBSCRIBE accepts an empty FILL_PARAMETERS");
    ok &= expect(decode_subscribe_message(build_subscribe(d23, "t", 2,
                                                          {0x23, 3, 0x0a, 9, 0x20 - 0x0a, 200, 0x22 - 0x20, 2,
                                                           0x35 - 0x23, 1}),
                                          d23, subscribe) &&
                     subscribe.fill_requested,
                 "draft-23 SUBSCRIBE walks counted FILL_PARAMETERS with uint8 priority and group order");
    ok &= expect(!decode_subscribe_message(build_subscribe(d23, "t", 1, {0x23, 2, 0x0a, 9}), d23, subscribe),
                 "draft-23 SUBSCRIBE rejects FILL_PARAMETERS whose count runs past the message");
    ok &= expect(!decode_subscribe_message(build_subscribe(d23, "t", 2, {0x23, 0, 0, 0}), d23, subscribe),
                 "draft-23 SUBSCRIBE rejects a repeated FILL_PARAMETERS");
    ok &= expect(decode_subscribe_message(build_subscribe(d23, "t", 1, {0x23, 1, 0x21, 0x05}), d23, subscribe) &&
                     subscribe.fill_requested,
                 "draft-23 FILL_PARAMETERS carries a typed LOCATION_FILTER");

    SubscribeTracksMessage tracks;
    ok &= expect(decode_subscribe_tracks_message(build_subscribe_tracks(d23, 1, {0x23, 1, 0x0a, 9}), d23, tracks) &&
                     tracks.fill_requested,
                 "draft-23 SUBSCRIBE_TRACKS records FILL_PARAMETERS");
    ok &= expect(!decode_subscribe_tracks_message(build_subscribe_tracks(d23, 2, {0x23, 0, 0, 0}), d23, tracks),
                 "draft-23 SUBSCRIBE_TRACKS rejects a repeated FILL_PARAMETERS");

    RequestUpdateMessage update;
    ok &= expect(decode_request_update_message(frame(d23, 0x02, {5, 1, 0x23, 1, 0x20, 0x90}), d23, update) &&
                     update.fill_requested,
                 "draft-23 REQUEST_UPDATE records counted FILL_PARAMETERS");

    // Drafts 21 and 22 read SUBSCRIBER_PRIORITY inside FILL_PARAMETERS as a uint8 too.
    // Their value is a Length (3) around a Number of Parameters (1) and the parameter.
    ok &= expect(decode_subscribe_message(build_subscribe(DraftVersion::kDraft22, "t", 1, {0x23, 3, 1, 0x20, 0x90}),
                                          DraftVersion::kDraft22, subscribe) &&
                     subscribe.fill_requested,
                 "draft-22 FILL_PARAMETERS reads SUBSCRIBER_PRIORITY as a uint8");
    return ok;
}

bool test_draft23_messages() {
    using openmoq::publisher::transport::encode_namespace_notification;
    bool ok = true;
    constexpr DraftVersion d23 = DraftVersion::kDraft23;

    const std::vector<std::string> suffix{"a"};
    ok &= expect(encode_namespace_notification(d23, suffix) == frame(d23, 0x08, {1, 1, 'a', 0}),
                 "draft-23 NAMESPACE ends with an empty Parameters block");
    ok &= expect(encode_namespace_notification(DraftVersion::kDraft22, suffix) ==
                     frame(DraftVersion::kDraft22, 0x08, {1, 1, 'a'}),
                 "draft-22 NAMESPACE has no Parameters block");

    // REQUEST_ERROR {code, retry, reason "x", details}.
    const auto request_error = [&](std::uint64_t code, const std::vector<std::uint8_t>& details) {
        std::vector<std::uint8_t> payload;
        append_moqint(payload, d23, code);
        append_moqint(payload, d23, 0);
        append_string(payload, d23, "x");
        payload.insert(payload.end(), details.begin(), details.end());
        return frame(d23, 0x05, payload);
    };
    // REDIRECT detail: Connect URI "", namespace "n", empty Track Name.
    const std::vector<std::uint8_t> redirect{0x01, 5, 0, 1, 1, 'n', 0};
    RequestError error;
    ok &= expect(decode_request_error(request_error(0x10, {}), d23, error) && error.error_code == 0x10,
                 "draft-23 REQUEST_ERROR without details");
    ok &= expect(decode_request_error(request_error(0x10, {0x04, 9, 0, 9}), d23, error),
                 "draft-23 REQUEST_ERROR ignores unknown even details, repeated");
    ok &= expect(decode_request_error(request_error(0x10, {0x03, 2, 'a', 'b', 0, 1, 'c'}), d23, error),
                 "draft-23 REQUEST_ERROR ignores unknown odd details, repeated");
    ok &= expect(decode_request_error(request_error(0x34, redirect), d23, error) && error.error_code == 0x34,
                 "draft-23 REQUEST_ERROR REDIRECT carries a REDIRECT detail");
    ok &= expect(!decode_request_error(request_error(0x34, {}), d23, error),
                 "draft-23 REQUEST_ERROR REDIRECT without a REDIRECT detail is malformed");
    std::vector<std::uint8_t> two_redirects = redirect;
    two_redirects.insert(two_redirects.end(), {0, 5, 0, 1, 1, 'n', 0});
    ok &= expect(!decode_request_error(request_error(0x34, two_redirects), d23, error),
                 "draft-23 REQUEST_ERROR rejects a repeated REDIRECT detail");
    ok &= expect(decode_request_error(request_error(0x03, {0x02, 0x3c}), d23, error),
                 "draft-23 REQUEST_ERROR accepts UNSUPPORTED_PROPERTY");
    ok &= expect(!decode_request_error(request_error(0x10, {0x03, 9, 'a'}), d23, error),
                 "draft-23 REQUEST_ERROR rejects a detail that runs past the message");

    // REQUEST_OK answering PUBLISH may carry EXPIRES (0x08).
    PublishNamespaceOk request_ok;
    ok &= expect(decode_request_ok(frame(d23, 0x07, {1, 0x08, 30}), d23, request_ok),
                 "draft-23 REQUEST_OK accepts EXPIRES");
    ok &= expect(!decode_request_ok(frame(d23, 0x07, {0, 0x01}), d23, request_ok),
                 "draft-23 REQUEST_OK rejects Track Properties");

    // PUBLISH answering SUBSCRIBE_TRACKS carries SUBSCRIBE_TRACKS_ID (0x36).
    TrackMessage publish{.draft = d23, .track_name = "t", .track_namespace = "n", .request_id = 2,
                         .track_alias = 3, .subscribe_tracks_request_id = 9};
    ok &= expect(encode_track_message(publish) == frame(d23, 0x1d, {2, 1, 1, 'n', 1, 't', 3, 1, 0x36, 9}),
                 "draft-23 PUBLISH carries SUBSCRIBE_TRACKS_ID");
    publish.authorization_token = std::vector<std::uint8_t>{0xaa};
    ok &= expect(encode_track_message(publish) ==
                     frame(d23, 0x1d, {2, 1, 1, 'n', 1, 't', 3, 2, 0x03, 1, 0xaa, 0x36 - 0x03, 9}),
                 "draft-23 PUBLISH delta-types SUBSCRIBE_TRACKS_ID after AUTHORIZATION_TOKEN");
    publish.draft = DraftVersion::kDraft22;
    ok &= expect(encode_track_message(publish) ==
                     frame(DraftVersion::kDraft22, 0x1d, {2, 1, 1, 'n', 1, 't', 3, 1, 0x03, 1, 0xaa}),
                 "draft-22 PUBLISH has no SUBSCRIBE_TRACKS_ID");

    // Draft-23 §2.4.1: a Track Name is at least one byte.
    SubscribeMessage subscribe;
    ok &= expect(!decode_subscribe_message(build_subscribe(d23, "", 0, {}), d23, subscribe),
                 "draft-23 SUBSCRIBE rejects an empty Track Name");
    ok &= expect(decode_subscribe_message(build_subscribe(DraftVersion::kDraft22, "", 0, {}),
                                          DraftVersion::kDraft22, subscribe),
                 "draft-22 SUBSCRIBE accepts an empty Track Name");

    // Draft-23 §9.17: SUBSCRIBE_TRACKS lists its parameters; NEW_GROUP_REQUEST is not one.
    SubscribeTracksMessage tracks;
    ok &= expect(!decode_subscribe_tracks_message(build_subscribe_tracks(d23, 1, {0x32, 1}), d23, tracks),
                 "draft-23 SUBSCRIBE_TRACKS rejects NEW_GROUP_REQUEST");
    ok &= expect(decode_subscribe_tracks_message(build_subscribe_tracks(DraftVersion::kDraft22, 1, {0x32, 1}),
                                                 DraftVersion::kDraft22, tracks),
                 "draft-22 SUBSCRIBE_TRACKS still skips other even parameters");
    ok &= expect(decode_subscribe_tracks_message(build_subscribe_tracks(d23, 3, {0x02, 5, 0x20 - 0x02, 7, 0x22 - 0x20, 1}),
                                                 d23, tracks) &&
                     tracks.group_order == 1,
                 "draft-23 SUBSCRIBE_TRACKS accepts delivery timeout, priority and group order");
    return ok;
}

std::vector<std::uint8_t> from_hex(std::string_view hex) {
    std::vector<std::uint8_t> bytes;
    for (std::size_t i = 0; i + 1 < hex.size(); i += 2) {
        bytes.push_back(static_cast<std::uint8_t>(std::stoi(std::string(hex.substr(i, 2)), nullptr, 16)));
    }
    return bytes;
}

bool test_request_ok_largest_object_decodes() {
    bool ok = true;
    // LARGEST_OBJECT (0x09) is a bare Location on drafts 17+; the decoder
    // used to read its odd type as Length-prefixed and refuse the message.
    for (const DraftVersion draft : {DraftVersion::kDraft18, DraftVersion::kDraft21, DraftVersion::kDraft22,
                                     DraftVersion::kDraft23}) {
        PublishNamespaceOk message;
        ok &= expect(decode_request_ok(encode_request_ok_message(draft, 93, 6, 1), draft, message),
                     draft_label(draft) + " REQUEST_OK decodes LARGEST_OBJECT as a Location");
        ok &= expect(!decode_request_ok(frame(draft, 0x07, {1, 0x09, 6}), draft, message),
                     draft_label(draft) + " REQUEST_OK rejects a truncated LARGEST_OBJECT");
    }
    PublishNamespaceOk draft16;
    ok &= expect(decode_request_ok(encode_request_ok_message(DraftVersion::kDraft16, 93, 6, 1),
                                   DraftVersion::kDraft16, draft16),
                 "draft-16 REQUEST_OK keeps LARGEST_OBJECT as a length-prefixed Key-Value-Pair");
    return ok;
}

// Draft-23 wire vectors cross-checked with another draft-23 implementation:
// each is one framed control message (or stream header) in hex.
bool test_draft23_wire_vectors() {
    using openmoq::publisher::transport::GoawayMessage;
    using openmoq::publisher::transport::decode_goaway_message;
    using openmoq::publisher::transport::encode_fetch_header;
    using openmoq::publisher::transport::encode_namespace_notification;
    bool ok = true;
    constexpr DraftVersion d23 = DraftVersion::kDraft23;
    const auto hex_of = [](const std::vector<std::uint8_t>& bytes) {
        static constexpr char digits[] = "0123456789abcdef";
        std::string out;
        for (const std::uint8_t byte : bytes) {
            out += digits[byte >> 4];
            out += digits[byte & 0xf];
        }
        return out;
    };

    // Encoders reproduce the vector byte for byte.
    const std::vector<std::string> suffix{"a"};
    const std::vector<std::pair<std::string, std::vector<std::uint8_t>>> encoded{
        {"af001901042f6d6f71041172656c61792e6578616d706c652e636f6d",
         encode_setup_message({.draft = d23, .transport = TransportKind::kRawQuic,
                               .authority = "relay.example.com", .path = "/moq"})},
        {"080401016100", encode_namespace_notification(d23, suffix)},
        {"1d0f0201046c69766505766964656f0100",
         encode_track_message({.draft = d23, .track_name = "video", .track_namespace = "live", .request_id = 2,
                               .track_alias = 1})},
        {"06080001046c69766500", encode_namespace_message({.draft = d23, .track_namespace = "live"})},
        {"04050101090307", encode_subscribe_ok_message(d23, 9, 1, 3, 7, true)},
        {"070401090601", encode_request_ok_message(d23, 3, 6, 1)},
        {"0b0f02ffffffffffffffffff04646f6e65",
         encode_publish_done_message(d23, 2, std::numeric_limits<std::uint64_t>::max(), 0x2, "done")},
        {"055f", encode_fetch_header(d23, 95)},
        {"300103", encode_subgroup_header(d23, 1, 3, 0, false)},
    };
    for (const auto& [expected, bytes] : encoded) {
        ok &= expect(hex_of(bytes) == expected, "draft-23 vector " + expected + " encodes, got " + hex_of(bytes));
    }

    // Decoders accept the vector and read the expected fields.
    ServerSetupMessage setup;
    ok &= expect(decode_setup_response_message(from_hex("af00050903c11170"), d23, setup) &&
                     setup.max_control_message_size == 70000,
                 "draft-23 vector: MAX_CONTROL_MESSAGE_SIZE 70000");
    ok &= expect(decode_setup_response_message(from_hex("af000406100204"), d23, setup),
                 "draft-23 vector: SETUP with MAX_FILTER_RANGES and MAX_REQUEST_UPDATES");
    RequestError error;
    ok &= expect(decode_request_error(from_hex("05083400000103000000"), d23, error) && error.error_code == 0x34,
                 "draft-23 vector: REQUEST_ERROR REDIRECT with its detail");
    ok &= expect(decode_request_error(from_hex("0507330000023e0010"), d23, error) && error.error_code == 0x33,
                 "draft-23 vector: REQUEST_ERROR with two UNSUPPORTED_PROPERTY details");
    SubscribeMessage subscribe;
    ok &= expect(decode_subscribe_message(from_hex("03100901046c69766505766964656f012105"), d23, subscribe) &&
                     subscribe.request_id == 9 && subscribe.track_name == "video",
                 "draft-23 vector: SUBSCRIBE with a Next Object filter");
    ok &= expect(decode_subscribe_message(from_hex("03110901046c69766505766964656f01210103"), d23, subscribe),
                 "draft-23 vector: SUBSCRIBE with a Relative Start filter");
    ok &= expect(decode_subscribe_message(from_hex("03170901046c69766505766964656f03210502012101011200"), d23,
                                          subscribe) &&
                     subscribe.fill_requested,
                 "draft-23 vector: SUBSCRIBE with FILL_PARAMETERS and INCLUDE_PROPERTIES");
    SubscribeTracksMessage tracks;
    ok &= expect(decode_subscribe_tracks_message(from_hex("510c5d01046c6976650221050102"), d23, tracks) &&
                     tracks.request_id == 0x5d && tracks.group_order == 2,
                 "draft-23 vector: SUBSCRIBE_TRACKS with a Next Object filter and Descending order");
    RequestUpdateMessage update;
    ok &= expect(decode_request_update_message(from_hex("02045f012300"), d23, update) &&
                     update.request_id == 0x5f && update.fill_requested,
                 "draft-23 vector: REQUEST_UPDATE with an empty FILL_PARAMETERS");
    PublishNamespaceOk request_ok;
    ok &= expect(decode_request_ok(from_hex("070401090601"), d23, request_ok),
                 "draft-23 vector: REQUEST_OK with LARGEST_OBJECT {6, 1}");
    ok &= expect(decode_request_ok(from_hex("07050108c07530"), d23, request_ok),
                 "draft-23 vector: REQUEST_OK with EXPIRES 30000");
    GoawayMessage goaway;
    ok &= expect(decode_goaway_message(from_hex("1003009388"), d23, goaway) && goaway.new_session_uri.empty() &&
                     goaway.timeout_ms == 5000,
                 "draft-23 vector: GOAWAY with a 5000 ms timeout");
    return ok;
}

// take_decode_fault() reports why the latest decode failed, and protocol_violation()
// closes with it. Every decoder clears it on entry, so a fault one decoder left
// behind never names the failure of the next.
bool test_decoders_clear_a_stale_decode_fault() {
    using openmoq::publisher::transport::MaxRequestIdMessage;
    using openmoq::publisher::transport::PublishNamespaceError;
    using openmoq::publisher::transport::SubscribeUpdateMessage;
    using openmoq::publisher::transport::clear_decode_fault;
    using openmoq::publisher::transport::decode_control_message_header;
    using openmoq::publisher::transport::decode_max_request_id_message;
    using openmoq::publisher::transport::decode_publish_namespace_error;
    using openmoq::publisher::transport::decode_publish_namespace_ok;
    using openmoq::publisher::transport::decode_subscribe_update_message;
    using openmoq::publisher::transport::decode_track_status_message;
    using openmoq::publisher::transport::take_decode_fault;
    bool ok = true;
    constexpr DraftVersion d23 = DraftVersion::kDraft23;
    // A namespace with 33 fields fails with INVALID_TRACK_NAMESPACE (0x302).
    std::vector<std::uint8_t> too_many_fields;
    append_moqint(too_many_fields, d23, 1);
    append_moqint(too_many_fields, d23, 33);
    for (int i = 0; i < 33; ++i) append_string(too_many_fields, d23, "x");
    append_moqint(too_many_fields, d23, 0);
    const auto leave_fault = [&] {
        clear_decode_fault();
        SubscribeNamespaceMessage message;
        static_cast<void>(decode_subscribe_namespace_message(frame(d23, 0x50, too_many_fields), d23, message));
    };
    leave_fault();
    ok &= expect(take_decode_fault() == 0x302, "a 33-field namespace records INVALID_TRACK_NAMESPACE");

    // Each decoder below fails on an empty message without a cause of its own.
    const std::vector<std::uint8_t> empty;
    const std::vector<std::pair<std::string, std::function<void()>>> decoders{
        {"decode_publish_ok", [&] { PublishOk m; static_cast<void>(decode_publish_ok(empty, d23, m)); }},
        {"decode_publish_error", [&] { PublishError m; static_cast<void>(decode_publish_error(empty, d23, m)); }},
        {"decode_publish_namespace_ok", [&] { PublishNamespaceOk m; static_cast<void>(decode_publish_namespace_ok(empty, m)); }},
        {"decode_publish_namespace_error",
         [&] { PublishNamespaceError m; static_cast<void>(decode_publish_namespace_error(empty, m)); }},
        {"decode_track_status_message",
         [&] { SubscribeMessage m; static_cast<void>(decode_track_status_message(empty, d23, m)); }},
        {"decode_max_request_id_message",
         [&] { MaxRequestIdMessage m; static_cast<void>(decode_max_request_id_message(empty, m)); }},
        {"decode_subscribe_update_message",
         [&] { SubscribeUpdateMessage m; static_cast<void>(decode_subscribe_update_message(empty, m)); }},
        {"decode_control_message_header",
         [&] {
             std::uint64_t type = 0;
             std::size_t offset = 0, length = 0;
             static_cast<void>(decode_control_message_header(empty, d23, type, offset, length));
         }},
        {"decode_setup_response_message",
         [&] { ServerSetupMessage m; static_cast<void>(decode_setup_response_message(empty, d23, m)); }},
        {"decode_server_setup_message",
         [&] { ServerSetupMessage m; static_cast<void>(decode_server_setup_message(empty, m)); }},
    };
    for (const auto& [name, decode] : decoders) {
        leave_fault();
        decode();
        ok &= expect(take_decode_fault() == 0, name + " clears a stale decode fault");
    }
    return ok;
}

// A later Object on a fetch stream (draft 18 section 11.4.4.1): in another
// Group it carries a Group ID Delta of the distance minus 1 and its own Object
// ID; in the same Group only the Object ID Delta from the prior one.
bool test_fetch_object_after_a_prior_object() {
    using openmoq::publisher::transport::FetchObjectPrior;
    const std::vector<std::uint8_t> payload{'X'};
    const auto bytes = [&](std::uint64_t group, std::uint64_t object, FetchObjectPrior prior) {
        return openmoq::publisher::transport::encode_fetch_object(
            openmoq::publisher::DraftVersion::kDraft18, group, object, 128, payload, prior);
    };
    bool ok = true;
    ok &= expect(bytes(5, 3, {.group_id = 2, .object_id = 7}) == std::vector<std::uint8_t>{0x1c, 2, 3, 128, 1, 'X'},
                 "expected an ascending later Group to carry Group ID Delta 2 and Object ID 3");
    ok &= expect(bytes(2, 3, {.group_id = 5, .object_id = 7, .descending = true}) ==
                     std::vector<std::uint8_t>{0x1c, 2, 3, 128, 1, 'X'},
                 "expected a descending earlier Group to carry Group ID Delta 2 and Object ID 3");
    ok &= expect(bytes(5, 9, {.group_id = 5, .object_id = 7}) == std::vector<std::uint8_t>{0x14, 2, 128, 1, 'X'},
                 "expected the same Group to carry only Object ID Delta 2");
    return ok;
}

// A media Object on a fetch stream keeps its Subgroup ID and Properties
// (draft 18 section 11.4.4): flag 0x03 with the Subgroup ID after the Group ID
// Delta, and flag 0x20 with the Properties before the payload length.
bool test_fetch_object_subgroup_and_properties() {
    using openmoq::publisher::ObjectProperty;
    using openmoq::publisher::transport::FetchObjectPrior;
    const std::vector<std::uint8_t> payload{'X'};
    const std::vector<ObjectProperty> properties{ObjectProperty{.id = 2, .value = std::uint64_t{9}}};
    const auto property_block = openmoq::publisher::serialize_object_properties(properties);
    const auto encode = [&](std::optional<FetchObjectPrior> prior, std::uint64_t group, std::uint64_t object,
                            std::uint64_t subgroup, bool with_properties) {
        return openmoq::publisher::transport::encode_fetch_object(
            openmoq::publisher::DraftVersion::kDraft18, group, object, 128, payload, prior, subgroup,
            with_properties ? std::span<const ObjectProperty>(properties) : std::span<const ObjectProperty>());
    };
    std::vector<std::uint8_t> first{0x3f, 5, 7, 3, 128, static_cast<std::uint8_t>(property_block.size())};
    first.insert(first.end(), property_block.begin(), property_block.end());
    first.insert(first.end(), {1, 'X'});
    bool ok = true;
    ok &= expect(encode(std::nullopt, 5, 3, 7, true) == first,
                 "expected the first Object to carry Group 5, Subgroup 7, Object 3, and its Properties");
    ok &= expect(encode(FetchObjectPrior{.group_id = 5, .object_id = 3}, 5, 4, 7, false) ==
                     std::vector<std::uint8_t>{0x17, 7, 1, 128, 1, 'X'},
                 "expected a later Object of the Group to carry Subgroup 7 before its Object ID Delta");
    ok &= expect(encode(std::nullopt, 5, 3, 0, false) == std::vector<std::uint8_t>{0x1c, 5, 3, 128, 1, 'X'},
                 "expected Subgroup 0 without Properties to encode as before");
    return ok;
}

// An End of Range marker on a fetch stream (draft 18 section 11.4.4):
// Serialization Flags 0x10C or 0x8C as a two-byte vi64, then the absolute
// Group ID and Object ID, with no payload. The next Object takes the marker's
// Location as its prior: Group ID Delta 0 for the Group after it.
bool test_fetch_end_of_range_marker() {
    using openmoq::publisher::DraftVersion;
    using openmoq::publisher::transport::encode_fetch_end_of_range;
    using openmoq::publisher::transport::FetchObjectPrior;
    constexpr std::uint64_t kLast = std::numeric_limits<std::uint64_t>::max();
    bool ok = true;
    ok &= expect(encode_fetch_end_of_range(DraftVersion::kDraft18, 7, 2, true) ==
                     std::vector<std::uint8_t>{0x81, 0x0c, 7, 2},
                 "expected End of Unknown Range {7,2} as 0x81 0x0c, 7, 2");
    ok &= expect(encode_fetch_end_of_range(DraftVersion::kDraft18, 7, 2, false) ==
                     std::vector<std::uint8_t>{0x80, 0x8c, 7, 2},
                 "expected End of Non-Existent Range {7,2} as 0x80 0x8c, 7, 2");
    ok &= expect(encode_fetch_end_of_range(DraftVersion::kDraft18, 7, kLast, true) ==
                     std::vector<std::uint8_t>{0x81, 0x0c, 7, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff},
                 "expected an Object ID of 2^64 - 1 as the nine-byte vi64");
    bool threw = false;
    try {
        static_cast<void>(encode_fetch_end_of_range(DraftVersion::kDraft16, 7, 2, true));
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    ok &= expect(threw, "expected no End of Range marker before draft 17");
    const std::vector<std::uint8_t> payload{'X'};
    for (const std::uint64_t end : {std::uint64_t{2}, kLast}) {
        ok &= expect(openmoq::publisher::transport::encode_fetch_object(
                         DraftVersion::kDraft18, 8, 0, 128, payload, FetchObjectPrior{.group_id = 7, .object_id = end}) ==
                         std::vector<std::uint8_t>{0x1c, 0, 0, 128, 1, 'X'},
                     "expected the first Object after a marker on Group 7 to carry Group ID Delta 0 and Object ID 0");
    }
    return ok;
}

// A paused PUBLISH carries FORWARD 0 (0x10) up to draft 22 and PAUSED 1 (0x11)
// on draft 23; a forwarding PUBLISH carries neither.
bool test_paused_publish_parameter() {
    bool ok = true;
    for (const auto draft : {openmoq::publisher::DraftVersion::kDraft18, openmoq::publisher::DraftVersion::kDraft22,
                             openmoq::publisher::DraftVersion::kDraft23}) {
        openmoq::publisher::transport::TrackMessage message{.draft = draft, .track_name = "v", .track_namespace = "n",
                                                             .request_id = 2, .track_alias = 1};
        const auto forwarding = openmoq::publisher::transport::encode_track_message(message);
        message.forward = false;
        const auto paused = openmoq::publisher::transport::encode_track_message(message);
        const std::vector<std::uint8_t> expected = draft == openmoq::publisher::DraftVersion::kDraft23
                                                       ? std::vector<std::uint8_t>{1, 0x11, 1}
                                                       : std::vector<std::uint8_t>{1, 0x10, 0};
        const std::string label = std::string(openmoq::publisher::to_string(draft)) + " ";
        ok &= expect(forwarding.size() + 2 == paused.size() && forwarding.back() == 0,
                     label + "a forwarding PUBLISH has no parameters");
        ok &= expect(paused.size() >= 3 && std::equal(expected.begin(), expected.end(), paused.end() - 3),
                     label + "a paused PUBLISH ends with its one pause parameter");
    }
    return ok;
}

int main() {
    bool wire_ok = test_draft22_generic_framing_and_subscribe_range();
    wire_ok &= test_draft22_wire_api_boundaries();
    bool ok = true;
    ok &= test_publisher_datagrams();
    ok &= test_fetch_object_subgroup_and_properties();
    ok &= test_fetch_end_of_range_marker();
    ok &= test_largest_object_parameter_is_a_bare_location();
    ok &= test_default_publisher_priority_track_property();
    ok &= test_decoder_config_track_property();
    ok &= test_draft21_request_update_filter_errors();
    ok &= test_draft21_subscribe_tracks_rejects_range_filters();
    ok &= test_parameter_length_wrap_is_rejected();
    ok &= test_draft21_publish_done_and_framing();
    ok &= test_draft21_location_filter();
    ok &= test_draft22_location_filter();
    ok &= test_draft21_subscribe_tracks_parameters();
    ok &= test_draft21_include_properties();
    ok &= test_draft21_fill_parameters();
    ok &= test_draft22_fill_parameters_parameter_count();
    ok &= test_object_properties();
    ok &= test_setup_serdes_for_all_drafts();
    ok &= test_setup_implementation_option();
    ok &= test_draft23_decode_faults();
    ok &= test_track_status_and_fetch_messages();
    ok &= test_draft21_identity();
    ok &= test_draft18_and_21_unknown_setup_option_duplicates();
    ok &= test_draft18_and_21_track_namespace_constraints();
    ok &= test_draft18_and_21_server_setup_rejects_client_only_options();
    ok &= test_uint8_message_parameter_decoding();
    ok &= test_publisher_control_message_encoders_for_all_drafts();
    ok &= test_peer_control_message_decoders_for_all_drafts();
    ok &= test_request_update_decoding();
    ok &= test_request_update_response_wire_shapes();
    ok &= test_subgroup_header_and_object_serdes_for_all_drafts();
    ok &= test_control_message_framing_and_parameter_regressions();
    ok &= test_draft23_framing_and_setup();
    ok &= test_draft23_paused_parameter();
    ok &= test_draft23_fill_parameters();
    ok &= test_draft23_messages();
    ok &= test_request_ok_largest_object_decodes();
    ok &= test_draft23_wire_vectors();
    ok &= test_decoders_clear_a_stale_decode_fault();
    ok &= test_fetch_object_after_a_prior_object();
    ok &= test_paused_publish_parameter();
    return ok && wire_ok ? 0 : 1;
}
