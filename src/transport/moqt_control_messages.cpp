#include "openmoq/publisher/transport/moqt_control_messages.h"

#include "openmoq/publisher/object_properties.h"

#include <algorithm>

#include <array>
#include <cstddef>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>

namespace openmoq::publisher::transport {

namespace {

constexpr std::uint64_t kClientSetupType = 0x20;
constexpr std::uint64_t kServerSetupType = 0x21;
constexpr std::uint64_t kSetupType = 0x2f00;
constexpr std::uint64_t kSubscribeUpdateType = 0x02;
constexpr std::uint64_t kSubscribeType = 0x03;
constexpr std::uint64_t kSubscribeOkType = 0x04;
constexpr std::uint64_t kSubscribeErrorType = 0x05;
constexpr std::uint64_t kRequestErrorType = 0x05;
constexpr std::uint64_t kPublishNamespaceType = 0x06;
constexpr std::uint64_t kPublishNamespaceOkType = 0x07;
constexpr std::uint64_t kRequestOkType = 0x07;
constexpr std::uint64_t kPublishNamespaceErrorType = 0x08;
constexpr std::uint64_t kPublishNamespaceDoneType = 0x09;
constexpr std::uint64_t kNamespaceDoneType = 0x0e;
constexpr std::uint64_t kPublishDoneType = 0x0b;
constexpr std::uint64_t kSubscribeNamespaceType = 0x11;
constexpr std::uint64_t kSubscribeNamespaceOkType = 0x12;
constexpr std::uint64_t kMaxRequestIdType = 0x15;
constexpr std::uint64_t kPublishType = 0x1d;
constexpr std::uint64_t kPublishOkType = 0x1e;
constexpr std::uint64_t kPublishErrorType = 0x1f;
constexpr std::uint64_t kSubscribeNamespaceTypeDraft18 = 0x50;
constexpr std::uint64_t kSubscribeTracksType = 0x51;
// SUBGROUP_HEADER type byte layout (draft-16 §10.4.2):
//   bit 0: EXTENSIONS         (0 = no per-object extensions on this stream)
//   bits 1-2: SUBGROUP_ID_MODE (00 = Subgroup ID absent, value is 0)
//   bit 3: END_OF_GROUP       (set when this subgroup owns the group's largest)
//   bit 4: always 1 (identifies a subgroup header)
//   bit 5: DEFAULT_PRIORITY   (1 = priority byte omitted, use subscription default)
// Base byte = 0x10 | 0x20 = 0x30. End-of-group variant = 0x38.
constexpr std::uint64_t kSubgroupHeaderType = 0x30;
constexpr std::uint64_t kSubgroupHeaderEndOfGroupBit = 0x08;
constexpr std::uint64_t kObjectDatagramTypeDraft14 = 0x10;
constexpr std::uint64_t kSetupParamPath = 0x1;
constexpr std::uint64_t kSetupParamMaxRequestId = 0x2;
constexpr std::uint64_t kParamAuthorizationToken = 0x3;
constexpr std::uint64_t kSetupParamAuthority = 0x5;

// Draft-23 session termination codes (section 12.2) a decoder can name.
constexpr std::uint64_t kFaultMalformedKeyValue = 0x6;
constexpr std::uint64_t kFaultInvalidStreamHeader = 0x200;
constexpr std::uint64_t kFaultMalformedObject = 0x201;
constexpr std::uint64_t kFaultInvalidObjectStatus = 0x202;
constexpr std::uint64_t kFaultMalformedMessage = 0x300;
constexpr std::uint64_t kFaultInvalidField = 0x301;
constexpr std::uint64_t kFaultInvalidTrackNamespace = 0x302;
constexpr std::uint64_t kFaultInvalidParameter = 0x305;
constexpr std::uint64_t kFaultDeltaEncodingOverflow = 0x400;
constexpr std::uint64_t kFaultFieldLengthExceeded = 0x401;

// Why the latest decode on this thread failed, in draft-23 terms; see
// take_decode_fault().
thread_local std::uint64_t g_decode_fault = 0;

// Records the cause of a decode failure. The first cause stands, except that
// DELTA_ENCODING_OVERFLOW and FIELD_LENGTH_EXCEEDED win when more than one code
// applies (section 12.2). Earlier drafts close with PROTOCOL_VIOLATION, so they
// record nothing.
void note_decode_fault(DraftVersion draft, std::uint64_t code) {
    if (!is_draft23_or_later(draft)) return;
    if (g_decode_fault == 0 || code == kFaultDeltaEncodingOverflow || code == kFaultFieldLengthExceeded) {
        g_decode_fault = code;
    }
}
// Draft 14 text assigns 0x05 to MOQT_IMPLEMENTATION as well, which collides with
// AUTHORITY; draft 15 moved it to 0x07 (#1191), and every later draft keeps 0x07.
constexpr std::uint64_t kSetupParamImplementation = 0x7;
constexpr std::uint64_t kSetupParamMaxControlMessageSize = 0x9;
constexpr std::uint64_t kDraft14Version = 0xff00000eULL;
constexpr std::uint64_t kDraft16Version = 0xff000010ULL;
constexpr std::uint64_t kDraft17Version = 0xff000011ULL;
constexpr std::uint64_t kDraft18Version = 0xff000012ULL;
constexpr std::uint64_t kDraft21Version = 0xff000015ULL;
constexpr std::uint64_t kMaxQuicVarintValue = 4611686018427387903ULL;
constexpr std::uint64_t kSubscribeErrorTrackDoesNotExist = 0x2;
constexpr std::uint8_t kGroupOrderAscending = 0x1;
constexpr std::uint8_t kForwardPreference = 0x1;
constexpr std::uint8_t kContentExistsTrue = 0x1;

bool decode_varint_impl(std::span<const std::uint8_t> bytes, std::size_t& offset, std::uint64_t& value);
bool decode_vi64_impl(std::span<const std::uint8_t> bytes, std::size_t& offset, std::uint64_t& value);
bool read_control_length(std::span<const std::uint8_t> bytes,
                         std::size_t& offset,
                         DraftVersion draft,
                         std::size_t& length);

bool uses_moq_vi64(DraftVersion draft) {
    return draft == DraftVersion::kDraft17 || is_draft18_or_later(draft);
}

// Peer lengths are vi64 values up to 2^64-1, so offset + length can wrap and
// rewind the parser; compare against the remaining span instead.
bool fits(std::size_t offset, std::uint64_t length, std::size_t end) {
    return offset <= end && length <= end - offset;
}

bool decode_moqint_impl(std::span<const std::uint8_t> bytes,
                        std::size_t& offset,
                        DraftVersion draft,
                        std::uint64_t& value) {
    return uses_moq_vi64(draft) ? decode_vi64_impl(bytes, offset, value) : decode_varint_impl(bytes, offset, value);
}

std::vector<std::uint8_t> to_bytes(std::string_view value) {
    return std::vector<std::uint8_t>(value.begin(), value.end());
}

std::vector<std::string> split_track_namespace(std::string_view track_namespace) {
    std::vector<std::string> parts;
    std::size_t start = 0;
    while (start <= track_namespace.size()) {
        const std::size_t slash = track_namespace.find('/', start);
        const std::size_t end = slash == std::string_view::npos ? track_namespace.size() : slash;
        if (end > start) {
            parts.emplace_back(track_namespace.substr(start, end - start));
        }
        if (slash == std::string_view::npos) {
            break;
        }
        start = slash + 1;
    }
    if (parts.empty()) {
        parts.emplace_back(track_namespace);
    }
    return parts;
}

void append_uint16(std::vector<std::uint8_t>& out, std::uint16_t value) {
    out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xff));
    out.push_back(static_cast<std::uint8_t>(value & 0xff));
}

bool parse_control_length_message(std::span<const std::uint8_t> bytes,
                                 DraftVersion draft,
                                 std::uint64_t expected_type,
                                 std::size_t& payload_offset,
                                 std::size_t& payload_length) {
    std::size_t offset = 0;
    std::uint64_t type = 0;
    if (!decode_moqint_impl(bytes, offset, draft, type) || type != expected_type ||
        !read_control_length(bytes, offset, draft, payload_length)) {
        return false;
    }
    if (!fits(offset, payload_length, bytes.size()) || offset + payload_length != bytes.size()) {
        return false;
    }
    payload_offset = offset;
    return true;
}

bool parse_varint_length_message(std::span<const std::uint8_t> bytes,
                                 DraftVersion draft,
                                 std::uint64_t expected_type,
                                 std::size_t& payload_offset,
                                 std::size_t& payload_length) {
    std::size_t offset = 0;
    std::uint64_t type = 0;
    std::uint64_t length = 0;
    if (!decode_moqint_impl(bytes, offset, draft, type) || type != expected_type ||
        !decode_moqint_impl(bytes, offset, draft, length)) {
        return false;
    }
    if (offset + length != bytes.size()) {
        return false;
    }
    payload_offset = offset;
    payload_length = static_cast<std::size_t>(length);
    return true;
}

bool parse_publish_family_message(std::span<const std::uint8_t> bytes,
                                  DraftVersion draft,
                                  std::uint64_t expected_type,
                                  std::size_t& payload_offset,
                                  std::size_t& payload_length) {
    if (draft == DraftVersion::kDraft14) {
        return parse_varint_length_message(bytes, draft, expected_type, payload_offset, payload_length);
    }
    return parse_control_length_message(bytes, draft, expected_type, payload_offset, payload_length);
}

bool decode_reason_phrase(std::span<const std::uint8_t> bytes,
                          std::size_t& offset,
                          DraftVersion draft,
                          std::string& reason) {
    std::uint64_t length = 0;
    if (!decode_moqint_impl(bytes, offset, draft, length)) {
        return false;
    }
    if (is_draft23_or_later(draft) && length > 1024) {  // section 8.5
        note_decode_fault(draft, kFaultFieldLengthExceeded);
        return false;
    }
    if (!fits(offset, length, bytes.size())) {
        return false;
    }
    reason.assign(reinterpret_cast<const char*>(bytes.data() + offset), static_cast<std::size_t>(length));
    offset += static_cast<std::size_t>(length);
    return true;
}

bool append_varint(std::vector<std::uint8_t>& out, std::uint64_t value) {
    if (value > kMaxQuicVarintValue) {
        return false;
    }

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

    return true;
}

bool append_vi64(std::vector<std::uint8_t>& out, std::uint64_t value) {
    if (value <= 127) {
        out.push_back(static_cast<std::uint8_t>(value));
    } else if (value <= 16383) {
        out.push_back(static_cast<std::uint8_t>(0x80 | ((value >> 8) & 0x3f)));
        out.push_back(static_cast<std::uint8_t>(value & 0xff));
    } else if (value <= 2097151ULL) {
        out.push_back(static_cast<std::uint8_t>(0xc0 | ((value >> 16) & 0x1f)));
        out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xff));
        out.push_back(static_cast<std::uint8_t>(value & 0xff));
    } else if (value <= 268435455ULL) {
        out.push_back(static_cast<std::uint8_t>(0xe0 | ((value >> 24) & 0x0f)));
        out.push_back(static_cast<std::uint8_t>((value >> 16) & 0xff));
        out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xff));
        out.push_back(static_cast<std::uint8_t>(value & 0xff));
    } else if (value <= 34359738367ULL) {
        out.push_back(static_cast<std::uint8_t>(0xf0 | ((value >> 32) & 0x07)));
        out.push_back(static_cast<std::uint8_t>((value >> 24) & 0xff));
        out.push_back(static_cast<std::uint8_t>((value >> 16) & 0xff));
        out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xff));
        out.push_back(static_cast<std::uint8_t>(value & 0xff));
    } else if (value <= 4398046511103ULL) {
        out.push_back(static_cast<std::uint8_t>(0xf8 | ((value >> 40) & 0x03)));
        out.push_back(static_cast<std::uint8_t>((value >> 32) & 0xff));
        out.push_back(static_cast<std::uint8_t>((value >> 24) & 0xff));
        out.push_back(static_cast<std::uint8_t>((value >> 16) & 0xff));
        out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xff));
        out.push_back(static_cast<std::uint8_t>(value & 0xff));
    } else if (value <= 562949953421311ULL) {
        out.push_back(static_cast<std::uint8_t>(0xfc | ((value >> 48) & 0x01)));
        out.push_back(static_cast<std::uint8_t>((value >> 40) & 0xff));
        out.push_back(static_cast<std::uint8_t>((value >> 32) & 0xff));
        out.push_back(static_cast<std::uint8_t>((value >> 24) & 0xff));
        out.push_back(static_cast<std::uint8_t>((value >> 16) & 0xff));
        out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xff));
        out.push_back(static_cast<std::uint8_t>(value & 0xff));
    } else if (value <= 72057594037927935ULL) {
        out.push_back(0xfe);
        for (int shift = 48; shift >= 0; shift -= 8) {
            out.push_back(static_cast<std::uint8_t>((value >> shift) & 0xff));
        }
    } else {
        out.push_back(0xff);
        for (int shift = 56; shift >= 0; shift -= 8) {
            out.push_back(static_cast<std::uint8_t>((value >> shift) & 0xff));
        }
    }
    return true;
}

bool append_moqint(std::vector<std::uint8_t>& out, DraftVersion draft, std::uint64_t value) {
    return uses_moq_vi64(draft) ? append_vi64(out, value) : append_varint(out, value);
}

// Control message Length is 16 bits before draft-23 and a vi64 from draft-23
// (draft-23 §9). Every draft caps the body at 65535 bytes: a 16-bit Length
// cannot carry more, and draft-23 forbids exceeding the peer's
// MAX_CONTROL_MESSAGE_SIZE, which is never below that default. An oversized
// body fails instead of being truncated.
bool append_control_length(std::vector<std::uint8_t>& out, DraftVersion draft, std::size_t length) {
    if (length > kDefaultMaxControlMessageSize) {
        return false;
    }
    if (is_draft23_or_later(draft)) {
        return append_moqint(out, draft, length);
    }
    append_uint16(out, static_cast<std::uint16_t>(length));
    return true;
}

bool read_control_length(std::span<const std::uint8_t> bytes,
                         std::size_t& offset,
                         DraftVersion draft,
                         std::size_t& length) {
    if (is_draft23_or_later(draft)) {
        std::uint64_t value = 0;
        if (!decode_moqint_impl(bytes, offset, draft, value) || value > std::numeric_limits<std::size_t>::max()) {
            return false;
        }
        length = static_cast<std::size_t>(value);
        return true;
    }
    if (!fits(offset, 2, bytes.size())) {
        return false;
    }
    length = (static_cast<std::size_t>(bytes[offset]) << 8) | static_cast<std::size_t>(bytes[offset + 1]);
    offset += 2;
    return true;
}

void append_string(std::vector<std::uint8_t>& out, DraftVersion draft, std::string_view value) {
    append_moqint(out, draft, value.size());
    out.insert(out.end(), value.begin(), value.end());
}

void append_track_namespace(std::vector<std::uint8_t>& out, DraftVersion draft, std::string_view track_namespace) {
    const auto parts = split_track_namespace(track_namespace);
    append_moqint(out, draft, parts.size());
    for (const auto& part : parts) {
        append_string(out, draft, part);
    }
}

void append_location(std::vector<std::uint8_t>& out, DraftVersion draft, std::size_t group_id, std::size_t object_id) {
    append_moqint(out, draft, group_id);
    append_moqint(out, draft, object_id);
}

bool decode_track_namespace(std::span<const std::uint8_t> bytes,
                            std::size_t& offset,
                            DraftVersion draft,
                            std::vector<std::string>& track_namespace) {
    std::uint64_t entry_count = 0;
    if (!decode_moqint_impl(bytes, offset, draft, entry_count)) {
        return false;
    }
    if (is_draft18_or_later(draft) && entry_count > 32) {
        note_decode_fault(draft, kFaultInvalidTrackNamespace);
        return false;
    }
    track_namespace.clear();
    track_namespace.reserve(static_cast<std::size_t>(entry_count));
    std::uint64_t namespace_length = 0;
    for (std::uint64_t index = 0; index < entry_count; ++index) {
        std::uint64_t length = 0;
        if (!decode_moqint_impl(bytes, offset, draft, length) || !fits(offset, length, bytes.size())) {
            return false;
        }
        if (is_draft18_or_later(draft) && length == 0) {
            note_decode_fault(draft, kFaultInvalidTrackNamespace);
            return false;
        }
        if (is_draft18_or_later(draft) && length > 4096 - namespace_length) {
            note_decode_fault(draft, kFaultFieldLengthExceeded);
            return false;
        }
        namespace_length += length;
        track_namespace.emplace_back(reinterpret_cast<const char*>(bytes.data() + offset), static_cast<std::size_t>(length));
        offset += static_cast<std::size_t>(length);
    }
    return true;
}

bool decode_varint_impl(std::span<const std::uint8_t> bytes, std::size_t& offset, std::uint64_t& value) {
    if (offset >= bytes.size()) {
        return false;
    }

    const std::uint8_t first = bytes[offset];
    const std::size_t length = 1ULL << (first >> 6);
    if (!fits(offset, length, bytes.size())) {
        return false;
    }

    value = first & 0x3f;
    for (std::size_t index = 1; index < length; ++index) {
        value = (value << 8) | bytes[offset + index];
    }
    offset += length;
    return true;
}

bool decode_vi64_impl(std::span<const std::uint8_t> bytes, std::size_t& offset, std::uint64_t& value) {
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
        prefix_mask = 0x00;
    } else {
        length = 9;
        prefix_mask = 0x00;
    }
    if (!fits(offset, length, bytes.size())) {
        return false;
    }
    value = first & prefix_mask;
    for (std::size_t index = 1; index < length; ++index) {
        value = (value << 8) | bytes[offset + index];
    }
    offset += length;
    return true;
}

void append_parameter(std::vector<std::uint8_t>& out,
                      DraftVersion draft,
                      std::uint64_t type,
                      std::span<const std::uint8_t> value) {
    append_moqint(out, draft, type);
    if ((type & 0x1ULL) == 0) {
        out.insert(out.end(), value.begin(), value.end());
    } else {
        append_moqint(out, draft, value.size());
        out.insert(out.end(), value.begin(), value.end());
    }
}

void append_setup_option_delta(std::vector<std::uint8_t>& out,
                               DraftVersion draft,
                               std::uint64_t& previous_type,
                               std::uint64_t type,
                               std::span<const std::uint8_t> value) {
    append_moqint(out, draft, type - previous_type);
    if ((type & 0x1ULL) != 0) {
        append_moqint(out, draft, value.size());
    }
    out.insert(out.end(), value.begin(), value.end());
    previous_type = type;
}

void append_parameter_delta(std::vector<std::uint8_t>& out,
                            DraftVersion draft,
                            std::uint64_t& previous_type,
                            std::uint64_t type,
                            std::span<const std::uint8_t> value) {
    const std::uint64_t delta = type - previous_type;
    append_moqint(out, draft, delta);
    if ((type & 0x1ULL) == 0) {
        out.insert(out.end(), value.begin(), value.end());
    } else {
        append_moqint(out, draft, value.size());
        out.insert(out.end(), value.begin(), value.end());
    }
    previous_type = type;
}

// LARGEST_OBJECT (0x09) is a Location. Drafts 17+ define per-parameter encodings, so it is
// two bare vi64s there; draft 16 frames it as an odd Key-Value-Pair with a length.
void append_largest_object_parameter(std::vector<std::uint8_t>& out,
                                     DraftVersion draft,
                                     std::uint64_t& previous_type,
                                     std::size_t group_id,
                                     std::size_t object_id) {
    constexpr std::uint64_t kParamLargestObject = 0x09;
    std::vector<std::uint8_t> location;
    append_location(location, draft, group_id, object_id);
    if (!uses_moq_vi64(draft)) {
        append_parameter_delta(out, draft, previous_type, kParamLargestObject, location);
        return;
    }
    append_moqint(out, draft, kParamLargestObject - previous_type);
    out.insert(out.end(), location.begin(), location.end());
    previous_type = kParamLargestObject;
}

enum class ParameterTypeDecodeError {
    kNone,
    kEncoding,
    kProtocolViolation,
};

bool decode_parameter_type(
    std::span<const std::uint8_t> bytes,
    std::size_t& offset,
    DraftVersion draft,
    std::uint64_t& previous_type,
    bool delta_encoded,
    std::uint64_t& parameter_type,
    std::optional<std::uint64_t> repeatable_type = std::nullopt,
    ParameterTypeDecodeError* error = nullptr) {
    const auto fail = [error](ParameterTypeDecodeError failure) {
        if (error != nullptr) {
            *error = failure;
        }
        return false;
    };
    if (error != nullptr) {
        *error = ParameterTypeDecodeError::kNone;
    }
    std::uint64_t encoded_type = 0;
    if (!decode_moqint_impl(bytes, offset, draft, encoded_type)) {
        return fail(ParameterTypeDecodeError::kEncoding);
    }
    if (!delta_encoded) {
        parameter_type = encoded_type;
        previous_type = parameter_type;
        return true;
    }
    if (previous_type != 0 && encoded_type == 0 &&
        repeatable_type != previous_type) {
        note_decode_fault(draft, kFaultInvalidParameter);  // a repeated parameter
        return fail(ParameterTypeDecodeError::kProtocolViolation);
    }
    if (encoded_type > std::numeric_limits<std::uint64_t>::max() - previous_type) {
        note_decode_fault(draft, kFaultDeltaEncodingOverflow);
        return fail(ParameterTypeDecodeError::kProtocolViolation);
    }
    parameter_type = previous_type + encoded_type;
    previous_type = parameter_type;
    return true;
}

bool valid_authorization_token(std::span<const std::uint8_t> bytes,
                               std::size_t offset,
                               std::size_t parameter_end,
                               DraftVersion draft,
                               bool* is_register = nullptr,
                               bool* uses_alias = nullptr) {
    if (is_register != nullptr) *is_register = false;
    if (uses_alias != nullptr) *uses_alias = false;
    const auto parameter_bytes = bytes.first(parameter_end);
    std::uint64_t alias_type = 0;
    if (!decode_moqint_impl(parameter_bytes, offset, draft, alias_type)) {
        return false;
    }
    if (is_register != nullptr) *is_register = alias_type == 0x01;
    if (uses_alias != nullptr) *uses_alias = alias_type == 0x00 || alias_type == 0x02;

    std::uint64_t ignored = 0;
    switch (alias_type) {
        case 0x00:  // DELETE: alias only.
        case 0x02:  // USE_ALIAS: alias only.
            return decode_moqint_impl(parameter_bytes, offset, draft, ignored) &&
                   offset == parameter_end;
        case 0x01:  // REGISTER: alias, token type, then token value.
            return decode_moqint_impl(parameter_bytes, offset, draft, ignored) &&
                   decode_moqint_impl(parameter_bytes, offset, draft, ignored);
        case 0x03:  // USE_VALUE: token type, then token value.
            return decode_moqint_impl(parameter_bytes, offset, draft, ignored);
        default:
            return false;
    }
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
            return kDraft21Version;
        case DraftVersion::kDraft22:
            return 0xff000016ULL;
        case DraftVersion::kDraft23:
            return 0xff000017ULL;
    }

    return kDraft18Version;
}

}  // namespace

namespace {

bool validate_datagram_properties(std::span<const std::uint8_t> bytes, DraftVersion draft) {
    std::size_t offset = 0;
    std::uint64_t previous_type = 0;
    while (offset < bytes.size()) {
        std::uint64_t type = 0, value = 0;
        if (!decode_moqint_impl(bytes, offset, draft, type)) {
            return false;
        }
        if (draft != DraftVersion::kDraft14) {
            if (type > std::numeric_limits<std::uint64_t>::max() - previous_type) {
                return false;
            }
            type += previous_type;
            previous_type = type;
        }
        if (!decode_moqint_impl(bytes, offset, draft, value)) {
            return false;
        }
        if ((type & 1) != 0) {
            if (value > 65535 || !fits(offset, value, bytes.size())) {
                return false;
            }
            offset += static_cast<std::size_t>(value);
        }
    }
    return true;
}

}  // namespace

std::uint64_t take_decode_fault() {
    const std::uint64_t fault = g_decode_fault;
    g_decode_fault = 0;
    return fault;
}

void clear_decode_fault() {
    g_decode_fault = 0;
}

std::uint64_t diagnose_malformed_request(std::span<const std::uint8_t> bytes, DraftVersion draft) {
    if (!is_draft23_or_later(draft)) return 0;
    clear_decode_fault();
    std::size_t offset = 0;
    std::uint64_t type = 0;
    std::size_t length = 0;
    if (!decode_moqint_impl(bytes, offset, draft, type) || !read_control_length(bytes, offset, draft, length) ||
        length != bytes.size() - offset) {
        return kFaultMalformedMessage;  // section 9: Length must match the Message Body
    }
    const auto body = bytes.subspan(0, offset + length);
    std::uint64_t request_id = 0;
    if (!decode_moqint_impl(body, offset, draft, request_id)) return kFaultMalformedMessage;
    switch (type) {
        case 0x03:  // SUBSCRIBE
        case 0x06:  // PUBLISH_NAMESPACE
        case 0x0d:  // TRACK_STATUS
        case 0x1d:  // PUBLISH
        case 0x50:  // SUBSCRIBE_NAMESPACE
        case 0x51: {  // SUBSCRIBE_TRACKS
            std::vector<std::string> track_namespace;
            if (!decode_track_namespace(body, offset, draft, track_namespace)) {
                const std::uint64_t fault = take_decode_fault();
                return fault != 0 ? fault : kFaultMalformedMessage;
            }
            break;
        }
        default:
            break;
    }
    return 0;
}

bool decode_publish_namespace_request(std::span<const std::uint8_t> bytes, DraftVersion draft,
                                      std::uint64_t& request_id) {
    clear_decode_fault();
    constexpr std::uint64_t kPublishNamespaceType = 0x06;
    std::size_t payload_offset = 0;
    std::size_t payload_length = 0;
    if (!is_draft18_or_later(draft) ||
        !parse_control_length_message(bytes, draft, kPublishNamespaceType, payload_offset, payload_length)) {
        return false;
    }
    std::size_t offset = payload_offset;
    const auto body = bytes.subspan(0, payload_offset + payload_length);
    std::vector<std::string> track_namespace;
    return decode_moqint_impl(body, offset, draft, request_id) &&
           decode_track_namespace(body, offset, draft, track_namespace);
}

bool validate_publisher_datagram(std::span<const std::uint8_t> bytes, DraftVersion draft) {
    clear_decode_fault();
    // Draft 23 sections 11.2 and 12.2: an unknown type or invalid Type Flags is
    // INVALID_STREAM_HEADER, an Object that cannot be decoded is MALFORMED_OBJECT and
    // a bad Object Status is INVALID_OBJECT_STATUS.
    const auto fail = [draft](std::uint64_t code) {
        note_decode_fault(draft, code);
        return false;
    };
    std::size_t offset = 0;
    std::uint64_t type = 0, ignored = 0;
    // Drafts 17/18 still encode Type as a QUIC varint; draft 21 uses vi64.
    if (!(openmoq::publisher::is_draft21_or_later(draft)
              ? decode_vi64_impl(bytes, offset, type)
              : decode_varint_impl(bytes, offset, type))) {
        return fail(kFaultMalformedObject);
    }
    if (is_draft18_or_later(draft) && type == 0x132B3E29) {
        return true;
    }
    const bool legacy = draft == DraftVersion::kDraft14;
    const bool valid_type = legacy ? (type <= 7 || type == 0x20 || type == 0x21)
                                   : ((type & ~std::uint64_t{0x2f}) == 0 && (type & 0x22) != 0x22);
    if (!valid_type) {
        return fail(kFaultInvalidStreamHeader);
    }
    if (!decode_moqint_impl(bytes, offset, draft, ignored) ||
        !decode_moqint_impl(bytes, offset, draft, ignored)) {
        return fail(kFaultMalformedObject);
    }
    if ((type & 4) == 0 && !decode_moqint_impl(bytes, offset, draft, ignored)) {
        return fail(kFaultMalformedObject);
    }
    if (legacy || (type & 8) == 0) {
        if (offset == bytes.size()) {
            return fail(kFaultMalformedObject);
        }
        ++offset;
    }
    if ((type & 1) != 0) {
        std::uint64_t length = 0;
        if (!decode_moqint_impl(bytes, offset, draft, length) || length == 0 ||
            !fits(offset, length, bytes.size()) ||
            !validate_datagram_properties(bytes.subspan(offset, static_cast<std::size_t>(length)), draft)) {
            return fail(kFaultMalformedObject);
        }
        offset += static_cast<std::size_t>(length);
    }
    if ((type & 0x20) != 0) {
        std::uint64_t status = 0;
        if (!decode_moqint_impl(bytes, offset, draft, status) || offset != bytes.size()) {
            return fail(kFaultMalformedObject);
        }
        if (status != 0 && status != 3 && status != 4 && !(legacy && status == 1)) {
            return fail(kFaultInvalidObjectStatus);
        }
        if ((type & 1) != 0 && status != 0 && (!legacy || status == 1)) {
            return fail(kFaultInvalidObjectStatus);  // only a Normal Object has Properties
        }
    }
    return true;
}

bool decode_numeric_message_parameter(std::span<const std::uint8_t> bytes,
                                      std::size_t& offset,
                                      DraftVersion draft,
                                      std::uint64_t parameter_type,
                                      std::uint64_t& value) {
    const bool is_uint8 =
        (draft == DraftVersion::kDraft17 || is_draft18_or_later(draft)) &&
        (parameter_type == kParamForward || parameter_type == kParamSubscriberPriority ||
         parameter_type == kParamGroupOrder);
    if (!is_uint8) {
        return decode_moqint_impl(bytes, offset, draft, value);
    }
    if (offset >= bytes.size()) {
        return false;
    }
    value = bytes[offset++];
    return true;
}

constexpr std::uint64_t kParamIncludeProperties = 0x35;
constexpr std::uint64_t kParamFillParameters = 0x23;
constexpr std::uint64_t kFetchHeaderType = 0x05;

// Draft-21 INCLUDE_PROPERTIES is an odd-typed uint8, an exception to the
// odd-means-length-prefixed rule.
bool decode_include_properties(std::span<const std::uint8_t> bytes, std::size_t& offset, std::size_t end,
                               bool* include = nullptr) {
    if (offset >= end || bytes[offset] > 1) {
        return false;
    }
    const std::uint8_t value = bytes[offset++];
    if (include != nullptr) *include = value != 0;
    return true;
}

// Draft-23 PAUSED is an odd-typed uint8 like INCLUDE_PROPERTIES. The decoders
// keep FORWARD's polarity, so a paused subscription decodes as forward = 0.
bool decode_paused_as_forward(std::span<const std::uint8_t> bytes,
                              std::size_t& offset,
                              std::size_t end,
                              std::uint8_t& forward) {
    if (offset >= end || bytes[offset] > 1) {
        return false;
    }
    forward = bytes[offset++] == 0 ? 1 : 0;
    return true;
}

std::vector<std::uint8_t> encode_fetch_header(DraftVersion draft, std::uint64_t request_id) {
    std::vector<std::uint8_t> bytes;
    append_moqint(bytes, draft, kFetchHeaderType);
    append_moqint(bytes, draft, request_id);
    return bytes;
}

std::vector<std::uint8_t> encode_fetch_object(DraftVersion draft,
                                              std::uint64_t group_id,
                                              std::uint64_t object_id,
                                              std::uint8_t publisher_priority,
                                              std::span<const std::uint8_t> payload,
                                              std::optional<FetchObjectPrior> prior,
                                              std::uint64_t subgroup_id,
                                              std::span<const ObjectProperty> properties) {
    // Serialization Flags: Subgroup ID zero (0x00) or present (0x03), Object
    // ID Delta (0x04), Group ID Delta (0x08) and Priority (0x10) present, and
    // Properties (0x20) when there are any.
    constexpr std::uint64_t kSubgroupIdPresent = 0x03;
    constexpr std::uint64_t kObjectIdDelta = 0x04;
    constexpr std::uint64_t kGroupIdDelta = 0x08;
    constexpr std::uint64_t kPriority = 0x10;
    constexpr std::uint64_t kProperties = 0x20;
    const bool new_group = !prior || prior->group_id != group_id;
    std::vector<std::uint8_t> bytes;
    append_moqint(bytes, draft,
                  kObjectIdDelta | kPriority | (new_group ? kGroupIdDelta : 0) |
                      (subgroup_id != 0 ? kSubgroupIdPresent : 0) | (properties.empty() ? 0 : kProperties));
    // Fields in order: Group ID Delta, Subgroup ID, Object ID Delta. The first
    // Object, and the first of a Group, carry the absolute Object ID.
    if (!prior) {
        append_moqint(bytes, draft, group_id);
    } else if (new_group) {
        append_moqint(bytes, draft,
                      (prior->descending ? prior->group_id - group_id : group_id - prior->group_id) - 1);
    }
    if (subgroup_id != 0) append_moqint(bytes, draft, subgroup_id);
    append_moqint(bytes, draft, new_group ? object_id : object_id - prior->object_id);
    bytes.push_back(publisher_priority);
    if (!properties.empty()) {
        const auto property_bytes = serialize_object_properties(properties);
        append_moqint(bytes, draft, property_bytes.size());
        bytes.insert(bytes.end(), property_bytes.begin(), property_bytes.end());
    }
    append_moqint(bytes, draft, payload.size());
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return bytes;
}

std::vector<std::uint8_t> encode_fetch_end_of_range(DraftVersion draft,
                                                    std::uint64_t group_id,
                                                    std::uint64_t object_id,
                                                    bool unknown) {
    if (!uses_moq_vi64(draft)) {
        throw std::invalid_argument("a FETCH End of Range marker needs draft 17 or later");
    }
    constexpr std::uint64_t kEndOfUnknownRange = 0x10C;
    constexpr std::uint64_t kEndOfNonExistentRange = 0x8C;
    std::vector<std::uint8_t> bytes;
    append_moqint(bytes, draft, unknown ? kEndOfUnknownRange : kEndOfNonExistentRange);
    append_moqint(bytes, draft, group_id);
    append_moqint(bytes, draft, object_id);
    return bytes;
}

std::vector<std::uint8_t> encode_varint(std::uint64_t value) {
    std::vector<std::uint8_t> bytes;
    if (!append_varint(bytes, value)) {
        return {};
    }
    return bytes;
}

bool decode_vi64(std::span<const std::uint8_t> bytes, std::size_t& offset, std::uint64_t& value) {
    return decode_vi64_impl(bytes, offset, value);
}

bool decode_varint(std::span<const std::uint8_t> bytes, std::size_t& offset, std::uint64_t& value) {
    return decode_varint_impl(bytes, offset, value);
}

bool decode_goaway_message(std::span<const std::uint8_t> bytes, DraftVersion draft, GoawayMessage& message) {
    clear_decode_fault();
    std::size_t offset = 0, length = 0;
    if (!is_draft22_or_later(draft) ||
        !parse_control_length_message(bytes, draft, 0x10, offset, length)) return false;
    std::uint64_t uri_length = 0;
    if (!decode_moqint_impl(bytes, offset, draft, uri_length)) return false;
    if (uri_length > 8192) {  // section 9.2
        note_decode_fault(draft, kFaultFieldLengthExceeded);
        return false;
    }
    if (!fits(offset, uri_length, bytes.size())) return false;
    GoawayMessage decoded;
    decoded.new_session_uri.assign(reinterpret_cast<const char*>(bytes.data() + offset),
                                   static_cast<std::size_t>(uri_length));
    offset += static_cast<std::size_t>(uri_length);
    if (!decode_moqint_impl(bytes, offset, draft, decoded.timeout_ms) || offset != bytes.size()) return false;
    message = std::move(decoded);
    return true;
}

std::vector<std::uint8_t> encode_namespace_notification(DraftVersion draft, std::span<const std::string> suffix) {
    if (!is_draft22_or_later(draft) || suffix.size() > 32) return {};
    std::vector<std::uint8_t> payload;
    append_moqint(payload, draft, suffix.size());
    std::size_t namespace_length = 0;
    for (const auto& field : suffix) {
        if (field.empty() || field.size() > 4096 - namespace_length) return {};
        namespace_length += field.size();
        append_string(payload, draft, field);
    }
    // Draft-23 §9.15 adds a Parameters block; none is defined for NAMESPACE yet.
    if (is_draft23_or_later(draft)) append_moqint(payload, draft, 0);
    std::vector<std::uint8_t> bytes;
    append_moqint(bytes, draft, 0x08);
    if (!append_control_length(bytes, draft, payload.size())) {
        return {};
    }
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return bytes;
}

bool control_message_exceeds_limit(std::span<const std::uint8_t> bytes, DraftVersion draft) {
    if (!is_draft23_or_later(draft)) {
        return false;  // a 16-bit Length cannot exceed the limit
    }
    std::size_t offset = 0;
    std::uint64_t type = 0;
    std::size_t length = 0;
    return decode_moqint_impl(bytes, offset, draft, type) && read_control_length(bytes, offset, draft, length) &&
           length > kDefaultMaxControlMessageSize;
}

bool decode_control_message_header(std::span<const std::uint8_t> bytes,
                                   DraftVersion draft,
                                   std::uint64_t& type,
                                   std::size_t& payload_offset,
                                   std::size_t& payload_length) {
    clear_decode_fault();
    std::size_t offset = 0;
    if (!decode_moqint_impl(bytes, offset, draft, type) ||
        !read_control_length(bytes, offset, draft, payload_length) ||
        !fits(offset, payload_length, bytes.size()) || offset + payload_length != bytes.size()) {
        return false;
    }
    payload_offset = offset;
    return true;
}

bool next_control_message(std::span<const std::uint8_t> bytes, DraftVersion draft, std::size_t& message_size) {
    std::size_t offset = 0;
    std::uint64_t type = 0;
    if (!decode_moqint_impl(bytes, offset, draft, type)) {
        return false;
    }

    if (is_draft18_or_later(draft)) {
        std::size_t length = 0;
        if (!read_control_length(bytes, offset, draft, length) || !fits(offset, length, bytes.size())) return false;
        message_size = offset + length;
        return true;
    }

    switch (type) {
        // uint16 payload length: type varint + uint16 length + payload
        case kClientSetupType:
        case kServerSetupType:
        case kSetupType:
        case kSubscribeUpdateType:
        case kSubscribeType:
        case kSubscribeOkType:
        case kSubscribeErrorType:
        case kPublishNamespaceType:
        case kPublishNamespaceOkType:
        case kPublishNamespaceErrorType:
        case kPublishNamespaceDoneType:
        case kNamespaceDoneType:
        case kPublishDoneType:
        case kMaxRequestIdType:
        case kSubscribeNamespaceTypeDraft18:
        case kSubscribeTracksType:
        case 0x0a:  // UNSUBSCRIBE
        case 0x0d:  // TRACK_STATUS (draft-16)
        case 0x10:  // GOAWAY
        case 0x14:  // SUBSCRIBE_DONE (draft-14)
        case 0x16:  // FETCH
        case 0x17:  // FETCH_CANCEL
        case 0x18:  // FETCH_OK
        case 0x19:  // FETCH_ERROR
        case 0x1a:  // REQUESTS_BLOCKED (draft-16)
        {
            if (offset + 2 > bytes.size()) {
                return false;
            }
            const std::size_t payload_length =
                (static_cast<std::size_t>(bytes[offset]) << 8) | static_cast<std::size_t>(bytes[offset + 1]);
            message_size = offset + 2 + payload_length;
            return bytes.size() >= message_size;
        }
        case kPublishType:
        case kPublishOkType:
        case kPublishErrorType:
        {
            if (draft == DraftVersion::kDraft14) {
                std::uint64_t payload_length = 0;
                if (!decode_moqint_impl(bytes, offset, draft, payload_length)) {
                    return false;
                }
                message_size = offset + static_cast<std::size_t>(payload_length);
                return bytes.size() >= message_size;
            }
            if (offset + 2 > bytes.size()) {
                return false;
            }
            const std::size_t payload_length =
                (static_cast<std::size_t>(bytes[offset]) << 8) | static_cast<std::size_t>(bytes[offset + 1]);
            message_size = offset + 2 + payload_length;
            return bytes.size() >= message_size;
        }
        // varint payload length: type varint + varint length + payload
        case kSubscribeNamespaceOkType:      // 0x12
        case 0x13:  // SUBSCRIBE_NAMESPACE_ERROR (draft-14)
        case 0x1b:  // UNSUBSCRIBE_NAMESPACE  (draft-14)
        {
            std::uint64_t payload_length = 0;
            if (!decode_moqint_impl(bytes, offset, draft, payload_length)) {
                return false;
            }
            message_size = offset + static_cast<std::size_t>(payload_length);
            return bytes.size() >= message_size;
        }
        case kSubscribeNamespaceType: {  // 0x11
            if (draft == DraftVersion::kDraft16) {
                if (offset + 2 > bytes.size()) {
                    return false;
                }
                const std::size_t payload_length =
                    (static_cast<std::size_t>(bytes[offset]) << 8) | static_cast<std::size_t>(bytes[offset + 1]);
                message_size = offset + 2 + payload_length;
                return bytes.size() >= message_size;
            }
            std::uint64_t payload_length = 0;
            if (!decode_moqint_impl(bytes, offset, draft, payload_length)) {
                return false;
            }
            message_size = offset + static_cast<std::size_t>(payload_length);
            return bytes.size() >= message_size;
        }
        default:
            return false;
    }
}

// A DPoP proof only means something next to the credential it is bound to.
template <typename Message>
bool carries_dpop_proof(const Message& message) {
    return message.authorization_token.has_value() && message.dpop_proof.has_value();
}

// Request parameters: the credential, then its proof as a repeated
// AUTHORIZATION TOKEN. Draft-16 onward types every Key-Value-Pair as a delta
// from the previous one, so the repeat is delta 0 (the first parameter's delta
// from 0 equals its absolute type, which is why a lone token never showed the
// difference); draft-14 keeps absolute types.
template <typename Message>
void append_authorization_parameters(std::vector<std::uint8_t>& payload, const Message& message) {
    append_parameter(payload, message.draft, kParamAuthorizationToken, *message.authorization_token);
    if (!carries_dpop_proof(message)) return;
    if (message.draft == DraftVersion::kDraft14) {
        append_parameter(payload, message.draft, kParamAuthorizationToken, *message.dpop_proof);
    } else {
        std::uint64_t previous_type = kParamAuthorizationToken;
        append_parameter_delta(payload, message.draft, previous_type, kParamAuthorizationToken, *message.dpop_proof);
    }
}

std::vector<std::uint8_t> encode_setup_message(const SetupMessage& message) {
    if (uses_moq_vi64(message.draft)) {
        std::vector<std::uint8_t> payload;
        if (message.transport == TransportKind::kRawQuic) {
            const std::vector<std::uint8_t> path = to_bytes(message.path);
            const std::vector<std::uint8_t> authority = to_bytes(message.authority);
            std::uint64_t previous_option_type = 0;
            append_setup_option_delta(payload, message.draft, previous_option_type, kSetupParamPath, path);
            if (message.authorization_token.has_value()) {
                append_setup_option_delta(payload, message.draft, previous_option_type, kParamAuthorizationToken, *message.authorization_token);
                if (carries_dpop_proof(message)) {
                    append_setup_option_delta(payload, message.draft, previous_option_type, kParamAuthorizationToken, *message.dpop_proof);
                }
            }
            append_setup_option_delta(payload, message.draft, previous_option_type, kSetupParamAuthority, authority);
            if (message.implementation.has_value()) {
                append_setup_option_delta(payload, message.draft, previous_option_type, kSetupParamImplementation,
                                          to_bytes(*message.implementation));
            }
        } else {
            std::uint64_t previous_option_type = 0;
            if (message.authorization_token.has_value()) {
                append_setup_option_delta(payload, message.draft, previous_option_type, kParamAuthorizationToken, *message.authorization_token);
                if (carries_dpop_proof(message)) {
                    append_setup_option_delta(payload, message.draft, previous_option_type, kParamAuthorizationToken, *message.dpop_proof);
                }
            }
            if (message.implementation.has_value()) {
                append_setup_option_delta(payload, message.draft, previous_option_type, kSetupParamImplementation,
                                          to_bytes(*message.implementation));
            }
        }

        std::vector<std::uint8_t> message_bytes;
        append_moqint(message_bytes, message.draft, kSetupType);
        if (!append_control_length(message_bytes, message.draft, payload.size())) {
            return {};
        }
        message_bytes.insert(message_bytes.end(), payload.begin(), payload.end());
        return message_bytes;
    }

    std::vector<std::uint8_t> payload;

    if (message.draft == DraftVersion::kDraft14) {
        append_moqint(payload, message.draft, 1);
        append_moqint(payload, message.draft, draft_version_number(message.draft));
    }

    const bool include_native_quic_location = message.transport == TransportKind::kRawQuic;
    std::uint64_t parameter_count = include_native_quic_location ? 3 : 1;
    if (message.authorization_token.has_value()) {
        ++parameter_count;
        if (carries_dpop_proof(message)) ++parameter_count;
    }
    if (message.implementation.has_value()) ++parameter_count;
    append_moqint(payload, message.draft, parameter_count);
    std::uint64_t previous_parameter_type = 0;
    if (include_native_quic_location) {
        const std::vector<std::uint8_t> path = to_bytes(message.path);
        const std::vector<std::uint8_t> authority = to_bytes(message.authority);
        if (message.draft == DraftVersion::kDraft16) {
            append_parameter_delta(payload, message.draft, previous_parameter_type, kSetupParamPath, path);
        } else {
            append_parameter(payload, message.draft, kSetupParamAuthority, authority);
            append_parameter(payload, message.draft, kSetupParamPath, path);
        }
    }
    std::vector<std::uint8_t> max_request_id;
    append_moqint(max_request_id, message.draft, message.max_request_id);
    if (message.draft == DraftVersion::kDraft16) {
        append_parameter_delta(payload, message.draft, previous_parameter_type, kSetupParamMaxRequestId, max_request_id);
        if (message.authorization_token.has_value()) {
            append_parameter_delta(payload, message.draft, previous_parameter_type, kParamAuthorizationToken, *message.authorization_token);
            if (carries_dpop_proof(message)) {
                append_parameter_delta(payload, message.draft, previous_parameter_type, kParamAuthorizationToken, *message.dpop_proof);
            }
        }
        if (include_native_quic_location) {
            const std::vector<std::uint8_t> authority = to_bytes(message.authority);
            append_parameter_delta(payload, message.draft, previous_parameter_type, kSetupParamAuthority, authority);
        }
        if (message.implementation.has_value()) {
            append_parameter_delta(payload, message.draft, previous_parameter_type, kSetupParamImplementation,
                                   to_bytes(*message.implementation));
        }
    } else {
        append_parameter(payload, message.draft, kSetupParamMaxRequestId, max_request_id);
        if (message.authorization_token.has_value()) {
            append_parameter(payload, message.draft, kParamAuthorizationToken, *message.authorization_token);
            if (carries_dpop_proof(message)) {
                append_parameter(payload, message.draft, kParamAuthorizationToken, *message.dpop_proof);
            }
        }
        if (message.implementation.has_value()) {
            append_parameter(payload, message.draft, kSetupParamImplementation, to_bytes(*message.implementation));
        }
    }

    std::vector<std::uint8_t> message_bytes;
    append_moqint(message_bytes, message.draft, kClientSetupType);
    if (!append_control_length(message_bytes, message.draft, payload.size())) {
        return {};
    }
    message_bytes.insert(message_bytes.end(), payload.begin(), payload.end());
    return message_bytes;
}

static bool decode_server_setup_message_for_draft(std::span<const std::uint8_t> bytes,
                                                  DraftVersion expected_draft,
                                                  ServerSetupMessage& message) {
    clear_decode_fault();
    std::size_t offset = 0;
    std::uint64_t message_type = 0;
    if (!decode_varint_impl(bytes, offset, message_type) ||
        (message_type != kServerSetupType && message_type != kSetupType)) {
        offset = 0;
        if (!decode_vi64_impl(bytes, offset, message_type) ||
            (message_type != kServerSetupType && message_type != kSetupType)) {
            return false;
        }
    }
    const DraftVersion message_draft =
        message_type == kSetupType
            ? (is_draft18_or_later(expected_draft) ? expected_draft : DraftVersion::kDraft18)
            : DraftVersion::kDraft16;
    if (message_type != kServerSetupType && message_type != kSetupType) {
        return false;
    }

    std::size_t payload_length = 0;
    if (!read_control_length(bytes, offset, message_draft, payload_length) ||
        !fits(offset, payload_length, bytes.size())) {
        return false;
    }

    const std::size_t payload_end = offset + payload_length;
    const auto payload_bytes = bytes.subspan(0, payload_end);
    if (payload_end == offset && message_type != kSetupType) {
        return false;
    }

    if (message_type == kSetupType) {
        message.draft = DraftVersion::kDraft18;
        std::uint64_t previous_option_type = 0;
        while (offset < payload_end) {
            std::uint64_t option_type_delta = 0;
            if (!decode_moqint_impl(payload_bytes, offset, message_draft, option_type_delta)) {
                return false;
            }
            if (option_type_delta > std::numeric_limits<std::uint64_t>::max() - previous_option_type) {
                note_decode_fault(message_draft, kFaultDeltaEncodingOverflow);
                return false;
            }
            const std::uint64_t option_type = previous_option_type + option_type_delta;
            const bool known_option =
                option_type == kSetupParamPath || option_type == kSetupParamMaxRequestId ||
                option_type == kParamAuthorizationToken || option_type == 0x04 ||
                option_type == kSetupParamAuthority || option_type == 0x07 ||
                (openmoq::publisher::is_draft21_or_later(message_draft) &&
                 (option_type == 0x06 || option_type == 0x08)) ||
                (is_draft23_or_later(message_draft) && option_type == kSetupParamMaxControlMessageSize);
            if (option_type_delta == 0 && known_option && option_type != kParamAuthorizationToken) {
                return false;
            }
            previous_option_type = option_type;
            if (is_draft18_or_later(expected_draft) && option_type == kSetupParamPath) {
                message.unsupported_server_option_error_code = 0x08;  // INVALID_PATH
            } else if (is_draft18_or_later(expected_draft) && option_type == kSetupParamAuthority) {
                message.unsupported_server_option_error_code = 0x19;  // INVALID_AUTHORITY
            }
            if ((option_type & 0x1ULL) == 0) {
                std::uint64_t option_value = 0;
                if (!decode_moqint_impl(payload_bytes, offset, message_draft, option_value)) {
                    return false;
                }
            } else {
                std::uint64_t option_length = 0;
                if (!decode_moqint_impl(payload_bytes, offset, message_draft, option_length) ||
                    option_length > payload_end - offset) {
                    return false;
                }
                const std::size_t option_end = offset + static_cast<std::size_t>(option_length);
                if (is_draft18_or_later(expected_draft) &&
                    option_type == kParamAuthorizationToken &&
                    !valid_authorization_token(payload_bytes, offset, option_end, message_draft)) {
                    message.malformed_authorization_token = true;
                }
                // Draft-23 §9.1.8: an odd-typed option whose value is a single
                // varint of at least the 65535 default.
                if (is_draft23_or_later(message_draft) && option_type == kSetupParamMaxControlMessageSize) {
                    std::size_t value_offset = offset;
                    std::uint64_t option_value = 0;
                    if (!decode_moqint_impl(payload_bytes.subspan(0, option_end), value_offset, message_draft,
                                            option_value) ||
                        value_offset != option_end || option_value < kDefaultMaxControlMessageSize) {
                        note_decode_fault(message_draft, kFaultMalformedKeyValue);
                        return false;
                    }
                    message.max_control_message_size = option_value;
                }
                offset += static_cast<std::size_t>(option_length);
            }
        }
        return offset == payload_end;
    }

    const std::uint8_t first_payload_byte = bytes[offset];
    if ((first_payload_byte & 0xc0) == 0xc0) {
        std::uint64_t selected_version = 0;
        if (!decode_varint_impl(payload_bytes, offset, selected_version)) {
            return false;
        }
        if (selected_version == kDraft14Version) {
            message.draft = DraftVersion::kDraft14;
        } else if (selected_version == kDraft16Version) {
            message.draft = DraftVersion::kDraft16;
        } else {
            return false;
        }
    } else {
        message.draft = DraftVersion::kDraft16;
    }

    std::uint64_t parameter_count = 0;
    if (!decode_moqint_impl(payload_bytes, offset, message.draft, parameter_count)) {
        return false;
    }

    std::uint64_t previous_parameter_type = 0;
    const bool delta_encoded = message.draft == DraftVersion::kDraft16;
    for (std::uint64_t parameter_index = 0; parameter_index < parameter_count; ++parameter_index) {
        std::uint64_t parameter_type = 0;
        if (!decode_parameter_type(payload_bytes, offset, message.draft, previous_parameter_type, delta_encoded, parameter_type)) {
            return false;
        }

        if ((parameter_type & 0x1ULL) == 0) {
            std::uint64_t value = 0;
            if (!decode_moqint_impl(payload_bytes, offset, message.draft, value)) {
                return false;
            }
            if (parameter_type == kSetupParamMaxRequestId) {
                message.max_request_id = value;
            }
            continue;
        }

        std::uint64_t parameter_length = 0;
        if (!decode_moqint_impl(payload_bytes, offset, message.draft, parameter_length) ||
            !fits(offset, parameter_length, payload_end)) {
            return false;
        }
        offset += parameter_length;
    }

    return offset == payload_end;
}

bool decode_server_setup_message(std::span<const std::uint8_t> bytes, ServerSetupMessage& message) {
    return decode_server_setup_message_for_draft(bytes, DraftVersion::kDraft18, message);
}

bool decode_setup_response_message(std::span<const std::uint8_t> bytes,
                                   DraftVersion expected_draft,
                                   ServerSetupMessage& message) {
    clear_decode_fault();
    std::size_t offset = 0;
    std::uint64_t message_type = 0;
    if (!decode_moqint_impl(bytes, offset, expected_draft, message_type)) {
        return false;
    }

    if (uses_moq_vi64(expected_draft)) {
        if (message_type != kSetupType) {
            return false;
        }
    } else if (message_type != kServerSetupType) {
        return false;
    }

    if (!decode_server_setup_message_for_draft(bytes, expected_draft, message)) {
        return false;
    }
    if (uses_moq_vi64(expected_draft) && is_draft18_or_later(message.draft)) {
        message.draft = expected_draft;
    }
    return message.draft == expected_draft;
}

std::vector<std::uint8_t> encode_server_setup_message(const ServerSetupMessage& message) {
    if (uses_moq_vi64(message.draft)) {
        std::vector<std::uint8_t> message_bytes;
        append_moqint(message_bytes, message.draft, kSetupType);
        append_control_length(message_bytes, message.draft, 0);
        return message_bytes;
    }

    std::vector<std::uint8_t> payload;
    if (message.draft == DraftVersion::kDraft14) {
        append_moqint(payload, message.draft, draft_version_number(message.draft));
    }

    append_moqint(payload, message.draft, 1);
    std::uint64_t previous_parameter_type = 0;
    std::vector<std::uint8_t> max_request_id;
    append_moqint(max_request_id, message.draft, message.max_request_id);
    if (message.draft == DraftVersion::kDraft16) {
        append_parameter_delta(payload, message.draft, previous_parameter_type, kSetupParamMaxRequestId, max_request_id);
    } else {
        append_parameter(payload, message.draft, kSetupParamMaxRequestId, max_request_id);
    }

    std::vector<std::uint8_t> message_bytes;
    append_moqint(message_bytes, message.draft, kServerSetupType);
    if (!append_control_length(message_bytes, message.draft, payload.size())) {
        return {};
    }
    message_bytes.insert(message_bytes.end(), payload.begin(), payload.end());
    return message_bytes;
}

bool decode_max_request_id_message(std::span<const std::uint8_t> bytes, MaxRequestIdMessage& message) {
    clear_decode_fault();
    std::size_t payload_offset = 0;
    std::size_t payload_length = 0;
    if (!parse_control_length_message(bytes, DraftVersion::kDraft16, kMaxRequestIdType, payload_offset, payload_length)) {
        return false;
    }
    std::size_t offset = payload_offset;
    return decode_moqint_impl(bytes, offset, DraftVersion::kDraft16, message.max_request_id) &&
           offset == payload_offset + payload_length;
}

std::vector<std::uint8_t> encode_namespace_message(const NamespaceMessage& message) {
    std::vector<std::uint8_t> payload;
    append_moqint(payload, message.draft, message.request_id);
    if (message.draft == DraftVersion::kDraft17) {
        append_moqint(payload, message.draft, 0);  // Required Request ID Delta: no dependency.
    }
    append_track_namespace(payload, message.draft, message.track_namespace);
    if (message.authorization_token.has_value()) {
        append_moqint(payload, message.draft, carries_dpop_proof(message) ? 2 : 1);
        append_authorization_parameters(payload, message);
    } else {
        append_moqint(payload, message.draft, 0);
    }

    std::vector<std::uint8_t> message_bytes;
    append_moqint(message_bytes, message.draft, kPublishNamespaceType);
    if (!append_control_length(message_bytes, message.draft, payload.size())) {
        return {};
    }
    message_bytes.insert(message_bytes.end(), payload.begin(), payload.end());
    return message_bytes;
}

// Track Properties are the final field of PUBLISH, SUBSCRIBE_OK and
// TRACK_STATUS_OK, their
// length the rest of the message. They are Key-Value-Pairs, delta-typed in
// ascending order like Object Properties. A track with none sends nothing, so
// its message is unchanged.
static void append_track_properties(std::vector<std::uint8_t>& payload,
                                    DraftVersion draft,
                                    std::span<const openmoq::publisher::ObjectProperty> track_properties) {
    if (track_properties.empty() || !is_draft18_or_later(draft)) return;
    const auto bytes = openmoq::publisher::serialize_object_properties(track_properties);
    payload.insert(payload.end(), bytes.begin(), bytes.end());
}

std::vector<std::uint8_t> encode_request_ok_message(DraftVersion draft,
                                                    std::uint64_t request_id,
                                                    std::span<const ObjectProperty> track_properties) {
    std::vector<std::uint8_t> payload;
    if (!uses_moq_vi64(draft)) {
        append_moqint(payload, draft, request_id);
    }
    append_moqint(payload, draft, 0);
    append_track_properties(payload, draft, track_properties);

    std::vector<std::uint8_t> message_bytes;
    append_moqint(message_bytes, draft, kRequestOkType);
    if (!append_control_length(message_bytes, draft, payload.size())) {
        return {};
    }
    message_bytes.insert(message_bytes.end(), payload.begin(), payload.end());
    return message_bytes;
}

std::vector<std::uint8_t> encode_request_ok_message(DraftVersion draft,
                                                    std::uint64_t request_id,
                                                    std::size_t largest_group_id,
                                                    std::size_t largest_object_id,
                                                    std::span<const ObjectProperty> track_properties) {
    std::vector<std::uint8_t> payload;
    if (!uses_moq_vi64(draft)) {
        append_moqint(payload, draft, request_id);
    }
    append_moqint(payload, draft, 1);
    std::uint64_t previous_parameter_type = 0;
    append_largest_object_parameter(payload, draft, previous_parameter_type, largest_group_id, largest_object_id);
    append_track_properties(payload, draft, track_properties);

    std::vector<std::uint8_t> message_bytes;
    append_moqint(message_bytes, draft, kRequestOkType);
    if (!append_control_length(message_bytes, draft, payload.size())) {
        return {};
    }
    message_bytes.insert(message_bytes.end(), payload.begin(), payload.end());
    return message_bytes;
}

bool decode_request_ok(std::span<const std::uint8_t> bytes, DraftVersion draft, PublishNamespaceOk& message) {
    clear_decode_fault();
    if (draft == DraftVersion::kDraft14) {
        return decode_publish_namespace_ok(bytes, message);
    }

    std::size_t payload_offset = 0;
    std::size_t payload_length = 0;
    if (!parse_control_length_message(bytes, draft, kRequestOkType, payload_offset, payload_length)) {
        return false;
    }
    std::size_t offset = payload_offset;
    const std::size_t payload_end = payload_offset + payload_length;
    std::uint64_t parameter_count = 0;
    message.request_id = 0;

    if (!uses_moq_vi64(draft) && !decode_moqint_impl(bytes, offset, draft, message.request_id)) {
        return false;
    }
    if (!decode_moqint_impl(bytes, offset, draft, parameter_count)) {
        return false;
    }
    std::uint64_t previous_parameter_type = 0;
    for (std::uint64_t parameter_index = 0; parameter_index < parameter_count; ++parameter_index) {
        std::uint64_t parameter_type = 0;
        if (!decode_parameter_type(bytes, offset, draft, previous_parameter_type, true, parameter_type)) {
            return false;
        }
        if ((parameter_type & 0x1ULL) == 0) {
            std::uint64_t ignored_value = 0;
            if (!decode_numeric_message_parameter(bytes, offset, draft, parameter_type, ignored_value)) {
                return false;
            }
        } else if (uses_moq_vi64(draft) && parameter_type == 0x09) {
            // LARGEST_OBJECT is a bare Location on drafts 17+ despite its odd
            // type, as append_largest_object_parameter writes it; draft 16
            // frames it as an odd Key-Value-Pair with a length.
            std::uint64_t group_id = 0;
            std::uint64_t object_id = 0;
            if (!decode_moqint_impl(bytes.subspan(0, payload_end), offset, draft, group_id) ||
                !decode_moqint_impl(bytes.subspan(0, payload_end), offset, draft, object_id)) {
                return false;
            }
        } else {
            std::uint64_t parameter_length = 0;
            if (!decode_moqint_impl(bytes, offset, draft, parameter_length) || !fits(offset, parameter_length, payload_end)) {
                return false;
            }
            offset += static_cast<std::size_t>(parameter_length);
        }
    }

    // Draft 21 forbids Track Properties in REQUEST_OK-family messages. Keep
    // the legacy parser's trailing-byte behavior for earlier drafts.
    if (is_draft23_or_later(draft) && offset != payload_end) {
        note_decode_fault(draft, kFaultInvalidField);  // section 9.3: Track Properties here
    }
    return openmoq::publisher::is_draft21_or_later(draft) ? offset == payload_end : offset <= payload_end;
}

// A Redirect: Connect URI, Track Namespace and Track Name. Drafts 18-22
// redirect only namespace-scoped requests here, so the Track Name is empty.
bool decode_redirect(std::span<const std::uint8_t> bytes,
                     std::size_t& offset,
                     std::size_t end,
                     DraftVersion draft,
                     bool require_empty_track_name,
                     bool* has_track_name = nullptr) {
    std::uint64_t connect_uri_length = 0;
    std::vector<std::string> redirect_namespace;
    std::uint64_t track_name_length = 0;
    if (!decode_moqint_impl(bytes.subspan(0, end), offset, draft, connect_uri_length) ||
        !fits(offset, connect_uri_length, end)) {
        return false;
    }
    offset += static_cast<std::size_t>(connect_uri_length);
    if (!decode_track_namespace(bytes.subspan(0, end), offset, draft, redirect_namespace) ||
        !decode_moqint_impl(bytes.subspan(0, end), offset, draft, track_name_length) ||
        !fits(offset, track_name_length, end)) {
        return false;
    }
    if (require_empty_track_name && track_name_length != 0) {
        return false;
    }
    if (has_track_name != nullptr) {
        *has_track_name = track_name_length != 0;
    }
    offset += static_cast<std::size_t>(track_name_length);
    return true;
}

// Draft-23 REQUEST_ERROR Error Details (§9.4.2): Key-Value-Pairs to the end of
// the message. Unknown types are ignored and may repeat; REDIRECT appears at
// most once and is required with Error Code REDIRECT. The redirect target is
// validated but unused, as on earlier drafts.
bool decode_request_error_details(std::span<const std::uint8_t> bytes,
                                  std::size_t& offset,
                                  std::size_t end,
                                  DraftVersion draft,
                                  std::uint64_t error_code,
                                  bool* redirect_has_track_name = nullptr) {
    constexpr std::uint64_t kErrorDetailRedirect = 0x01;
    constexpr std::uint64_t kRequestErrorRedirect = 0x34;
    bool has_redirect = false;
    std::uint64_t type = 0;
    while (offset < end) {
        std::uint64_t delta = 0;
        if (!decode_moqint_impl(bytes.subspan(0, end), offset, draft, delta) ||
            delta > std::numeric_limits<std::uint64_t>::max() - type) {
            return false;
        }
        type += delta;
        if ((type & 0x1ULL) == 0) {
            std::uint64_t value = 0;
            if (!decode_moqint_impl(bytes.subspan(0, end), offset, draft, value)) return false;
            continue;
        }
        std::uint64_t length = 0;
        if (!decode_moqint_impl(bytes.subspan(0, end), offset, draft, length) ||
            length > std::numeric_limits<std::uint16_t>::max() || !fits(offset, length, end)) {
            return false;
        }
        const std::size_t value_end = offset + static_cast<std::size_t>(length);
        if (type == kErrorDetailRedirect) {
            if (has_redirect ||
                !decode_redirect(bytes, offset, value_end, draft, false, redirect_has_track_name) ||
                offset != value_end) {
                return false;
            }
            has_redirect = true;
        }
        offset = value_end;
    }
    if (error_code == kRequestErrorRedirect && !has_redirect) {
        note_decode_fault(draft, kFaultMalformedMessage);  // section 9.4.2.1: REDIRECT needs its detail
        return false;
    }
    return true;
}

bool decode_request_error(std::span<const std::uint8_t> bytes, DraftVersion draft, RequestError& message) {
    clear_decode_fault();
    message.redirect_has_track_name = false;
    if (draft == DraftVersion::kDraft14) {
        PublishNamespaceError namespace_error;
        if (!decode_publish_namespace_error(bytes, namespace_error)) {
            return false;
        }
        message.request_id = namespace_error.request_id;
        message.error_code = namespace_error.error_code;
        message.retry_interval = 0;
        message.reason = std::move(namespace_error.reason);
        return true;
    }

    std::size_t payload_offset = 0;
    std::size_t payload_length = 0;
    if (!parse_control_length_message(bytes, draft, kRequestErrorType, payload_offset, payload_length)) {
        return false;
    }
    std::size_t offset = payload_offset;
    const std::size_t payload_end = payload_offset + payload_length;
    if (draft == DraftVersion::kDraft16) {
        return decode_moqint_impl(bytes, offset, draft, message.request_id) &&
               decode_moqint_impl(bytes, offset, draft, message.error_code) &&
               decode_moqint_impl(bytes, offset, draft, message.retry_interval) &&
               decode_reason_phrase(bytes.subspan(0, payload_end), offset, draft, message.reason) &&
               offset == payload_end;
    }

    if (!uses_moq_vi64(draft) && !decode_moqint_impl(bytes, offset, draft, message.request_id)) {
        return false;
    }
    if (uses_moq_vi64(draft)) {
        message.request_id = 0;
    }
    if (!decode_moqint_impl(bytes, offset, draft, message.error_code) ||
        !decode_moqint_impl(bytes, offset, draft, message.retry_interval) ||
        !decode_reason_phrase(bytes.subspan(0, payload_end), offset, draft, message.reason)) {
        return false;
    }
    if (openmoq::publisher::is_draft21_or_later(draft) && message.reason.size() > 1024) {
        return false;
    }

    if (is_draft23_or_later(draft)) {
        return decode_request_error_details(bytes, offset, payload_end, draft, message.error_code,
                                             &message.redirect_has_track_name);
    }

    if (offset == payload_end) {
        return true;
    }

    // Optional Redirect structure.
    return decode_redirect(bytes, offset, payload_end, draft, is_draft18_or_later(draft)) && offset == payload_end;
}

bool decode_subscribe_namespace_message(std::span<const std::uint8_t> bytes,
                                        DraftVersion draft,
                                        SubscribeNamespaceMessage& message) {
    clear_decode_fault();
    std::size_t payload_offset = 0;
    std::size_t payload_length = 0;
    const std::uint64_t message_type =
        is_draft18_or_later(draft) ? kSubscribeNamespaceTypeDraft18 : kSubscribeNamespaceType;
    const bool framed =
        draft == DraftVersion::kDraft14
            ? parse_varint_length_message(bytes, draft, message_type, payload_offset, payload_length)
            : parse_control_length_message(bytes, draft, message_type, payload_offset, payload_length);
    if (!framed) {
        return false;
    }
    std::size_t offset = payload_offset;
    const std::size_t payload_end = payload_offset + payload_length;
    std::uint64_t subscribe_options = 0;
    std::uint64_t parameters = 0;
    if (!decode_moqint_impl(bytes, offset, draft, message.request_id)) {
        return false;
    }
    if (draft == DraftVersion::kDraft17) {
        std::uint64_t required_request_id_delta = 0;
        if (!decode_moqint_impl(bytes, offset, draft, required_request_id_delta) ||
            required_request_id_delta * 2 > message.request_id) {
            return false;
        }
    }
    if (!decode_track_namespace(bytes.subspan(0, payload_end), offset, draft, message.track_namespace_prefix)) {
        return false;
    }
    if (draft == DraftVersion::kDraft16 &&
        (!decode_moqint_impl(bytes, offset, draft, subscribe_options) || subscribe_options > 2)) {
        return false;
    }
    if (!decode_moqint_impl(bytes, offset, draft, parameters)) {
        return false;
    }

    std::uint64_t previous_parameter_type = 0;
    for (std::uint64_t index = 0; index < parameters; ++index) {
        std::uint64_t parameter_type = 0;
        if (!decode_parameter_type(bytes, offset, draft, previous_parameter_type, true, parameter_type)) {
            return false;
        }
        if ((parameter_type & 0x1ULL) == 0) {
            std::uint64_t value = 0;
            if (!decode_numeric_message_parameter(bytes, offset, draft, parameter_type, value)) {
                return false;
            }
            if (draft == DraftVersion::kDraft16 && parameter_type == kParamForward && value > 1) {
                return false;
            }
            if (draft == DraftVersion::kDraft16 && parameter_type != kParamForward) {
                return false;
            }
            continue;
        }
        std::uint64_t parameter_length = 0;
        if (!decode_moqint_impl(bytes, offset, draft, parameter_length) || !fits(offset, parameter_length, payload_end)) {
            return false;
        }
        if (draft == DraftVersion::kDraft16 && parameter_type != 0x03) {
            return false;
        }
        if (parameter_type == kParamAuthorizationToken) {
            bool is_register = false;
            bool uses_alias = false;
            if (!valid_authorization_token(bytes, offset,
                                          offset + static_cast<std::size_t>(parameter_length),
                                          draft, &is_register, &uses_alias)) {
                message.malformed_authorization_token = true;
            } else {
                message.unknown_authorization_token_alias =
                    message.unknown_authorization_token_alias || (is_draft18_or_later(draft) && uses_alias);
                message.authorization_token_cache_overflow =
                    message.authorization_token_cache_overflow ||
                    (is_draft18_or_later(draft) && is_register);
            }
        }
        offset += static_cast<std::size_t>(parameter_length);
    }
    return offset == payload_end;
}

std::vector<std::uint8_t> encode_subscribe_namespace_ok_message(DraftVersion draft, std::uint64_t request_id) {
    if (draft == DraftVersion::kDraft16 || is_draft18_or_later(draft)) {
        return encode_request_ok_message(draft, request_id);
    }

    std::vector<std::uint8_t> payload;
    append_moqint(payload, draft, request_id);

    std::vector<std::uint8_t> message_bytes;
    append_moqint(message_bytes, draft, kSubscribeNamespaceOkType);
    append_moqint(message_bytes, draft, payload.size());
    message_bytes.insert(message_bytes.end(), payload.begin(), payload.end());
    return message_bytes;
}

// Draft-22 LOCATION_FILTER has no Length (section 9.20.9): the Location
// Filter Type selects how many fields follow. Returns the offset just past the
// value, or nullopt for an unknown type or a field that runs past limit.
std::optional<std::size_t> draft22_location_filter_end(std::span<const std::uint8_t> bytes,
                                                       std::size_t offset,
                                                       std::size_t limit,
                                                       bool* unknown_type = nullptr) {
    constexpr std::size_t counts[] = {0, 1, 2, 3, 4, 0};
    std::uint64_t type = 0;
    if (!decode_moqint_impl(bytes.subspan(0, limit), offset, DraftVersion::kDraft22, type)) {
        return std::nullopt;
    }
    if (type > 5) {
        if (unknown_type != nullptr) *unknown_type = true;
        return std::nullopt;
    }
    for (std::size_t i = 0; i < counts[type]; ++i) {
        std::uint64_t field = 0;
        if (!decode_moqint_impl(bytes.subspan(0, limit), offset, DraftVersion::kDraft22, field)) {
            return std::nullopt;
        }
    }
    return offset;
}

bool walk_fill_parameters(std::span<const std::uint8_t> bytes,
                          std::size_t& offset,
                          std::size_t end,
                          DraftVersion draft,
                          std::optional<LocationFilterForm>* location_filter = nullptr);

// Reads a message parameter's Length, bounded by limit. Draft-22
// LOCATION_FILTER and draft-23 FILL_PARAMETERS have none, so their length is
// derived by walking the value.
bool read_parameter_length(std::span<const std::uint8_t> bytes,
                           std::size_t& offset,
                           std::size_t limit,
                           DraftVersion draft,
                           std::uint64_t parameter_type,
                           std::uint64_t& length) {
    if (is_draft22_or_later(draft) && parameter_type == 0x21) {
        bool unknown_type = false;
        const auto typed_end = draft22_location_filter_end(bytes, offset, limit, &unknown_type);
        if (!typed_end) {
            if (unknown_type) note_decode_fault(draft, kFaultInvalidParameter);
            return false;
        }
        length = *typed_end - offset;
        return true;
    }
    if (is_draft23_or_later(draft) && parameter_type == 0x23) {
        std::size_t walk = offset;
        if (!walk_fill_parameters(bytes, walk, limit, draft)) return false;
        length = walk - offset;
        return true;
    }
    return decode_moqint_impl(bytes, offset, draft, length) && fits(offset, length, limit);
}

// Draft-21 selects the LOCATION_FILTER form by field count; draft-22
// prefixes an explicit type and requires the corresponding field count. Maps onto the draft-18 filter model; a relative start more
// than zero groups back starts at the next object because live delivery keeps
// no history to replay.
bool decode_location_filter(std::span<const std::uint8_t> bytes,
                            std::size_t& offset,
                            std::size_t end,
                            SubscribeMessage& message,
                            DraftVersion draft,
                            bool* overflowed = nullptr) {
    std::optional<std::uint64_t> explicit_type;
    if (is_draft22_or_later(draft)) {
        std::uint64_t type = 0;
        if (!decode_moqint_impl(bytes.subspan(0, end), offset, draft, type)) return false;
        if (type > 5) {
            note_decode_fault(draft, kFaultInvalidParameter);
            return false;
        }
        explicit_type = type;
    }
    std::uint64_t fields[4] = {};
    std::size_t count = 0;
    while (offset < end) {
        if (count == 4 || !decode_moqint_impl(bytes.subspan(0, end), offset, DraftVersion::kDraft21, fields[count])) {
            return false;
        }
        ++count;
    }
    if (explicit_type) {
        constexpr std::size_t counts[] = {0, 1, 2, 3, 4, 0};
        if (count != counts[*explicit_type]) return false;
    }
    message.filter_type = 0x00;
    message.start_group_id = 0;
    message.start_object_id = 0;
    message.end_group_id = 0;
    message.end_object_id.reset();
    switch (count) {
        case 0:
            break;
        case 1:
            message.filter_type = fields[0] == 0 ? 0x01 : 0x02;
            break;
        case 2:
            if (fields[0] == 0 && fields[1] == 0) {
                message.filter_type = 0x02;
                break;
            }
            message.filter_type = 0x03;
            message.start_group_id = static_cast<std::size_t>(fields[0]);
            message.start_object_id = static_cast<std::size_t>(fields[1]);
            break;
        default:
            if (fields[2] > std::numeric_limits<std::uint64_t>::max() - fields[0]) {
                if (overflowed != nullptr) {
                    *overflowed = true;
                }
                note_decode_fault(draft, kFaultDeltaEncodingOverflow);
                return false;
            }
            message.filter_type = 0x04;
            message.start_group_id = static_cast<std::size_t>(fields[0]);
            message.start_object_id = static_cast<std::size_t>(fields[1]);
            message.end_group_id = static_cast<std::size_t>(fields[0] + fields[2]);
            if (count == 4) {
                message.end_object_id = static_cast<std::size_t>(fields[3]);
            }
            break;
    }
    if (explicit_type == 5) message.filter_type = 0x02;
    if (explicit_type == 2) {
        message.filter_type = 0x03;
        message.start_group_id = static_cast<std::size_t>(fields[0]);
        message.start_object_id = static_cast<std::size_t>(fields[1]);
    }
    // Draft 21 has no Filter Type: the fields present give it (§9.20.10).
    // Each count maps to the draft-22 type with that many fields, and the
    // only two-field filter that is all zeros is Next Object.
    if (!explicit_type) {
        explicit_type = count == 2 && fields[0] == 0 && fields[1] == 0 ? 5 : count;
    }
    message.location_filter = LocationFilterForm{
        .type = *explicit_type,
        .start_group = fields[0],
        .start_object = fields[1],
        .end_group_delta = fields[2],
        .end_object = fields[3],
    };
    return offset == end;
}

bool decode_subscribe_filter(std::span<const std::uint8_t> bytes,
                             std::size_t& offset,
                             std::size_t end,
                             DraftVersion draft,
                             SubscribeMessage& message) {
    if (openmoq::publisher::is_draft21_or_later(draft)) {
        return decode_location_filter(bytes, offset, end, message, draft);
    }
    if (!decode_moqint_impl(bytes, offset, draft, message.filter_type)) {
        return false;
    }
    if (message.filter_type < 0x01 || message.filter_type > 0x04) {
        return false;
    }
    if (message.filter_type == 0x03 || message.filter_type == 0x04) {
        std::uint64_t group_id = 0;
        std::uint64_t object_id = 0;
        if (!decode_moqint_impl(bytes, offset, draft, group_id) ||
            !decode_moqint_impl(bytes, offset, draft, object_id)) {
            return false;
        }
        message.start_group_id = static_cast<std::size_t>(group_id);
        message.start_object_id = static_cast<std::size_t>(object_id);
        if (message.filter_type == 0x04) {
            std::uint64_t end_group_id = 0;
            if (!decode_moqint_impl(bytes, offset, draft, end_group_id)) {
                return false;
            }
            // Drafts 17/18 carry End Group Delta from the Start Group (§5.1.2);
            // draft 16 carries the absolute End Group.
            if (draft == DraftVersion::kDraft17 || draft == DraftVersion::kDraft18) {
                if (end_group_id > std::numeric_limits<std::uint64_t>::max() - group_id) {
                    return false;
                }
                end_group_id += group_id;
            }
            message.end_group_id = static_cast<std::size_t>(end_group_id);
        }
    } else {
        message.start_group_id = 0;
        message.start_object_id = 0;
        message.end_group_id = 0;
    }
    return offset == end;
}

// Walks the parameters inside FILL_PARAMETERS, which are encoded "as if they
// were Parameters for a separate message" (§9.20.15). A message's parameter
// block is bounded by a count rather than a length (§9.20): Number of
// Parameters, then that many Parameters. Drafts 21 and 22 keep a Length prefix
// around the whole value (moq-transport #1991), which the caller reads and
// passes as `end`. Draft 23 drops it (§9.19.15), so `end` is the end of the
// message and the walk is what finds the end of the value. On drafts 21 and
// later, also reports the nested LOCATION_FILTER, if any, through
// location_filter.
bool walk_fill_parameters(std::span<const std::uint8_t> bytes,
                          std::size_t& offset,
                          std::size_t end,
                          DraftVersion draft,
                          std::optional<LocationFilterForm>* location_filter) {
    if (!openmoq::publisher::is_draft21_or_later(draft)) return false;
    const auto scope = bytes.subspan(0, end);
    std::uint64_t count = 0;
    if (!decode_moqint_impl(scope, offset, draft, count)) return false;
    std::uint64_t previous_type = 0;
    for (std::uint64_t index = 0; index < count; ++index) {
        if (offset >= end) return false;
        std::uint64_t type = 0;
        if (!decode_parameter_type(scope, offset, draft, previous_type, true, type)) return false;
        switch (type) {
            case 0x0A:  // FILL_TIMEOUT
            case 0x20:  // SUBSCRIBER_PRIORITY (uint8)
            case 0x22: {  // GROUP_ORDER (uint8)
                std::uint64_t value = 0;
                if (!decode_numeric_message_parameter(scope, offset, draft, type, value)) return false;
                if ((type == 0x20 && value > 255) || (type == 0x22 && value != 1 && value != 2)) {
                    note_decode_fault(draft, kFaultInvalidParameter);
                    return false;
                }
                break;
            }
            case 0x21: {  // LOCATION_FILTER
                std::uint64_t length = 0;
                if (!read_parameter_length(scope, offset, end, draft, type, length)) return false;
                const std::size_t filter_end = offset + static_cast<std::size_t>(length);
                SubscribeMessage filter;
                std::size_t filter_offset = offset;
                if (!decode_location_filter(bytes, filter_offset, filter_end, filter, draft)) return false;
                if (location_filter != nullptr) *location_filter = filter.location_filter;
                offset = filter_end;
                break;
            }
            case 0x25:  // SUBGROUP_FILTER
            case 0x26:  // OBJECTID_FILTER
            case 0x27:  // PRIORITY_FILTER
            case 0x28: {  // OBJECT_PROPERTY_FILTER
                std::uint64_t length = 0;
                if (!decode_moqint_impl(scope, offset, draft, length) ||
                    length > end - offset) return false;
                offset += static_cast<std::size_t>(length);
                break;
            }
            default:
                note_decode_fault(draft, kFaultInvalidParameter);  // not allowed inside FILL_PARAMETERS
                return false;
        }
    }
    return true;
}

// A FILL_PARAMETERS value bounded by its Length (drafts 21 and 22): the walk
// must consume it exactly.
bool validate_fill_parameters(std::span<const std::uint8_t> bytes,
                              std::size_t begin,
                              std::size_t end,
                              DraftVersion draft,
                              std::optional<LocationFilterForm>* location_filter = nullptr) {
    std::size_t offset = begin;
    return walk_fill_parameters(bytes, offset, end, draft, location_filter) && offset == end;
}

bool decode_subscribe_message(std::span<const std::uint8_t> bytes, DraftVersion draft, SubscribeMessage& message) {
    clear_decode_fault();
    std::size_t payload_offset = 0;
    std::size_t payload_length = 0;
    if (!parse_control_length_message(bytes, draft, kSubscribeType, payload_offset, payload_length)) {
        return false;
    }

    std::size_t offset = payload_offset;
    const std::size_t payload_end = payload_offset + payload_length;
    std::uint64_t track_name_length = 0;
    if (!decode_moqint_impl(bytes, offset, draft, message.request_id)) {
        return false;
    }
    if (draft == DraftVersion::kDraft17) {
        std::uint64_t required_request_id_delta = 0;
        if (!decode_moqint_impl(bytes, offset, draft, required_request_id_delta) ||
            required_request_id_delta * 2 > message.request_id) {
            return false;
        }
    }
    if (!decode_track_namespace(bytes.subspan(0, payload_end), offset, draft, message.track_namespace) ||
        !decode_moqint_impl(bytes, offset, draft, track_name_length) || !fits(offset, track_name_length, payload_end)) {
        return false;
    }
    if (is_draft18_or_later(draft)) {
        std::uint64_t full_track_name_length = track_name_length;
        if (full_track_name_length > 4096) {
            return false;
        }
        for (const std::string& field : message.track_namespace) {
            if (field.size() > 4096 - full_track_name_length) {
                return false;
            }
            full_track_name_length += field.size();
        }
    }

    // Draft-23 §2.4.1: a Track Name is at least one byte.
    if (is_draft23_or_later(draft) && track_name_length == 0) {
        return false;
    }
    message.track_name.assign(reinterpret_cast<const char*>(bytes.data() + offset), static_cast<std::size_t>(track_name_length));
    offset += static_cast<std::size_t>(track_name_length);

    if (draft == DraftVersion::kDraft14) {
        if (offset + 3 > payload_end) {
            return false;
        }
        message.subscriber_priority = bytes[offset++];
        message.group_order = bytes[offset++];
        message.forward = bytes[offset++];
        if (message.group_order == 0 || message.group_order > 2 || message.forward > 1) {
            return false;
        }

        if (!decode_moqint_impl(bytes, offset, draft, message.filter_type)) {
            return false;
        }
        if (message.filter_type < 0x01 || message.filter_type > 0x04) {
            return false;
        }
        if (message.filter_type == 0x03 || message.filter_type == 0x04) {
            std::uint64_t group_id = 0;
            std::uint64_t object_id = 0;
            if (!decode_moqint_impl(bytes, offset, draft, group_id) ||
                !decode_moqint_impl(bytes, offset, draft, object_id)) {
                return false;
            }
            message.start_group_id = static_cast<std::size_t>(group_id);
            message.start_object_id = static_cast<std::size_t>(object_id);
            if (message.filter_type == 0x04) {
                std::uint64_t end_group_id = 0;
                if (!decode_moqint_impl(bytes, offset, draft, end_group_id)) {
                    return false;
                }
                message.end_group_id = static_cast<std::size_t>(end_group_id);
            }
        } else {
            message.start_group_id = 0;
            message.start_object_id = 0;
            message.end_group_id = 0;
        }

        std::uint64_t parameter_count = 0;
        return decode_moqint_impl(bytes, offset, draft, parameter_count) && parameter_count == 0 && offset == payload_end;
    }

    // Draft-16: fields moved to delta-encoded KVP parameters.
    // Defaults per spec: subscriber_priority=128, group_order=0, forward=1, no filter.
    message.subscriber_priority = 128;
    message.group_order = 0;
    message.include_properties = true;
    message.forward = 1;
    message.filter_type = 0;
    message.start_group_id = 0;
    message.start_object_id = 0;
    message.end_group_id = 0;
    message.end_object_id.reset();
    message.fill_requested = false;
    message.location_filter.reset();
    message.fill_location_filter.reset();

    std::uint64_t parameter_count = 0;
    if (!decode_moqint_impl(bytes, offset, draft, parameter_count)) {
        return false;
    }

    std::uint64_t previous_parameter_type = 0;
    for (std::uint64_t i = 0; i < parameter_count; ++i) {
        std::uint64_t parameter_type = 0;
        if (!decode_parameter_type(bytes, offset, draft, previous_parameter_type, true, parameter_type)) {
            return false;
        }
        if (openmoq::publisher::is_draft21_or_later(draft) && parameter_type >= 0x25 && parameter_type <= 0x29) {
            std::uint64_t length = 0;
            if (!decode_moqint_impl(bytes.first(payload_end), offset, draft, length) ||
                !fits(offset, length, payload_end)) return false;
            message.has_unnegotiated_range_filter |= length != 0;
            offset += static_cast<std::size_t>(length);
            continue;
        }
        if (openmoq::publisher::is_draft21_or_later(draft) && parameter_type == kParamIncludeProperties) {
            if (!decode_include_properties(bytes, offset, payload_end, &message.include_properties)) {
                note_decode_fault(draft, kFaultInvalidParameter);
                return false;
            }
            continue;
        }
        if (is_draft23_or_later(draft) && parameter_type == kParamPaused) {
            if (!decode_paused_as_forward(bytes, offset, payload_end, message.forward)) {
                note_decode_fault(draft, kFaultInvalidParameter);
                return false;
            }
            continue;
        }

        if ((parameter_type & 0x1ULL) == 0) {
            std::uint64_t value = 0;
            if (!decode_numeric_message_parameter(bytes, offset, draft, parameter_type, value)) {
                return false;
            }
            switch (parameter_type) {
                case 0x02:  // DELIVERY_TIMEOUT (draft-18: OBJECT_DELIVERY_TIMEOUT).
                    if (!is_draft18_or_later(draft) && value == 0) { return false; }
                    message.delivery_timeouts.object_ms = value;
                    break;
                case 0x06:  // draft-18 SUBGROUP_DELIVERY_TIMEOUT.
                    if (is_draft18_or_later(draft)) {
                        message.delivery_timeouts.subgroup_ms = value;
                    } else if (draft == DraftVersion::kDraft16) {
                        return false;
                    }
                    break;
                case kParamForward:  // FORWARD; an unknown parameter on draft-23.
                    if (is_draft23_or_later(draft) || value > 1) {
                        note_decode_fault(draft, kFaultInvalidParameter);
                        return false;
                    }
                    message.forward = static_cast<std::uint8_t>(value);
                    break;
                case kParamSubscriberPriority:  // SUBSCRIBER_PRIORITY
                    if (value > 255) {
                        note_decode_fault(draft, kFaultInvalidParameter);
                        return false;
                    }
                    message.subscriber_priority = static_cast<std::uint8_t>(value);
                    break;
                case kParamGroupOrder:  // GROUP_ORDER — only Ascending (0x1) and Descending (0x2) are legal on the wire.
                    if (value != 0x1 && value != 0x2) {
                        note_decode_fault(draft, kFaultInvalidParameter);
                        return false;
                    }
                    message.group_order = static_cast<std::uint8_t>(value);
                    break;
                case 0x32:  // NEW_GROUP_REQUEST — ignored by publishers that don't support dynamic groups.
                    break;
                default:
                    // An unknown Message Parameter closes the session (draft 23 section
                    // 9.19: INVALID_PARAMETER). The caller owns closing; the fault
                    // carries the code.
                    note_decode_fault(draft, kFaultInvalidParameter);
                    return false;
            }
            continue;
        }

        // Odd type: length-prefixed bytes (draft-22 LOCATION_FILTER is self-delimiting).
        std::uint64_t parameter_length = 0;
        if (!read_parameter_length(bytes, offset, payload_end, draft, parameter_type, parameter_length)) {
            return false;
        }
        switch (parameter_type) {
            case 0x03:  // AUTHORIZATION_TOKEN
                {
                    bool is_register = false;
                    bool uses_alias = false;
                    if (!valid_authorization_token(bytes, offset,
                                                   offset + static_cast<std::size_t>(parameter_length),
                                                   draft, &is_register, &uses_alias)) {
                        message.malformed_authorization_token = true;
                    } else {
                        message.unknown_authorization_token_alias =
                            message.unknown_authorization_token_alias || (is_draft18_or_later(draft) && uses_alias);
                        message.authorization_token_cache_overflow =
                            message.authorization_token_cache_overflow ||
                            (is_draft18_or_later(draft) && is_register);
                    }
                }
                break;
            case kParamFillParameters:
                if (message.fill_requested) note_decode_fault(draft, kFaultInvalidParameter);
                if (!openmoq::publisher::is_draft21_or_later(draft) || message.fill_requested ||
                    !validate_fill_parameters(bytes, offset,
                                              offset + static_cast<std::size_t>(parameter_length),
                                              draft, &message.fill_location_filter)) {
                    return false;
                }
                message.fill_requested = true;
                break;
            case 0x21: {  // SUBSCRIPTION_FILTER
                std::size_t filter_offset = offset;
                const std::size_t filter_end = offset + static_cast<std::size_t>(parameter_length);
                if (!decode_subscribe_filter(bytes, filter_offset, filter_end, draft, message)) {
                    return false;
                }
                break;
            }
            default:
                // An unknown or out-of-scope Message Parameter closes the session
                // (draft 23 section 9.19: INVALID_PARAMETER).
                note_decode_fault(draft, kFaultInvalidParameter);
                return false;
        }
        offset += static_cast<std::size_t>(parameter_length);
    }

    return offset == payload_end;
}

// Draft-23 §9.17 lists the parameters SUBSCRIBE_TRACKS may carry; unlike
// earlier drafts, anything else (RENDEZVOUS_TIMEOUT and NEW_GROUP_REQUEST
// included) is an invalid parameter. PAUSED is handled before this check.
bool allowed_in_draft23_subscribe_tracks(std::uint64_t parameter_type) {
    switch (parameter_type) {
        case 0x02:  // OBJECT_DELIVERY_TIMEOUT
        case kParamAuthorizationToken:
        case 0x06:  // SUBGROUP_DELIVERY_TIMEOUT
        case kParamSubscriberPriority:
        case 0x21:  // LOCATION_FILTER
        case kParamGroupOrder:
        case kParamFillParameters:
        case 0x25:  // SUBGROUP_FILTER
        case 0x26:  // OBJECTID_FILTER
        case 0x27:  // PRIORITY_FILTER
        case 0x28:  // OBJECT_PROPERTY_FILTER
        case 0x29:  // TRACK_PROPERTY_FILTER
        case kParamIncludeProperties:
            return true;
        default:
            return false;
    }
}

bool decode_subscribe_tracks_message(std::span<const std::uint8_t> bytes,
                                     DraftVersion draft,
                                     SubscribeTracksMessage& message) {
    clear_decode_fault();
    if (!is_draft18_or_later(draft)) {
        return false;
    }

    std::size_t payload_offset = 0;
    std::size_t payload_length = 0;
    if (!parse_control_length_message(bytes, draft, kSubscribeTracksType, payload_offset, payload_length)) {
        return false;
    }

    std::size_t offset = payload_offset;
    const std::size_t payload_end = payload_offset + payload_length;
    if (!decode_moqint_impl(bytes, offset, draft, message.request_id) ||
        !decode_track_namespace(bytes.subspan(0, payload_end), offset, draft, message.track_namespace_prefix) ||
        message.track_namespace_prefix.size() > 32) {
        return false;
    }

    message.forward = 1;
    std::uint64_t parameter_count = 0;
    if (!decode_moqint_impl(bytes, offset, draft, parameter_count)) {
        return false;
    }

    std::uint64_t previous_parameter_type = 0;
    for (std::uint64_t index = 0; index < parameter_count; ++index) {
        std::uint64_t parameter_type = 0;
        if (!decode_parameter_type(bytes,
                                   offset,
                                   draft,
                                   previous_parameter_type,
                                   true,
                                   parameter_type,
                                   kParamAuthorizationToken)) {
            return false;
        }
        // Range filters need MAX_FILTER_RANGES, which this publisher does not
        // advertise. Preserve a well-framed request so the session can return
        // INVALID_FILTER instead of treating it as malformed.
        if (openmoq::publisher::is_draft21_or_later(draft) && parameter_type >= 0x25 && parameter_type <= 0x29) {
            std::uint64_t parameter_length = 0;
            if (!decode_moqint_impl(bytes.first(payload_end), offset, draft, parameter_length) ||
                !fits(offset, parameter_length, payload_end)) {
                return false;
            }
            message.has_unnegotiated_range_filter |= parameter_length != 0;
            offset += static_cast<std::size_t>(parameter_length);
            continue;
        }
        if (openmoq::publisher::is_draft21_or_later(draft) && parameter_type == kParamIncludeProperties) {
            if (!decode_include_properties(bytes, offset, payload_end)) {
                note_decode_fault(draft, kFaultInvalidParameter);
                return false;
            }
            continue;
        }
        if (is_draft23_or_later(draft) && parameter_type == kParamPaused) {
            if (!decode_paused_as_forward(bytes, offset, payload_end, message.forward)) {
                note_decode_fault(draft, kFaultInvalidParameter);
                return false;
            }
            continue;
        }
        if (is_draft23_or_later(draft) && !allowed_in_draft23_subscribe_tracks(parameter_type)) {
            note_decode_fault(draft, kFaultInvalidParameter);
            return false;
        }
        if ((parameter_type & 0x1ULL) == 0) {
            std::uint64_t value = 0;
            if (!decode_numeric_message_parameter(bytes, offset, draft, parameter_type, value)) {
                return false;
            }
            if (parameter_type == kParamForward) {
                if (value > 1) {
                    note_decode_fault(draft, kFaultInvalidParameter);
                    return false;
                }
                message.forward = static_cast<std::uint8_t>(value);
            } else if (parameter_type == kParamGroupOrder && openmoq::publisher::is_draft21_or_later(draft)) {
                if (value != 0x1 && value != 0x2) {
                    note_decode_fault(draft, kFaultInvalidParameter);
                    return false;
                }
                message.group_order = static_cast<std::uint8_t>(value);
            }
            continue;
        }

        std::uint64_t parameter_length = 0;
        if (!read_parameter_length(bytes, offset, payload_end, draft, parameter_type, parameter_length)) {
            return false;
        }
        if (parameter_type == kParamAuthorizationToken) {
            bool is_register = false;
            bool uses_alias = false;
            if (!valid_authorization_token(bytes, offset,
                                          offset + static_cast<std::size_t>(parameter_length),
                                          draft, &is_register, &uses_alias)) {
                message.malformed_authorization_token = true;
            } else {
                message.unknown_authorization_token_alias =
                    message.unknown_authorization_token_alias || (is_draft18_or_later(draft) && uses_alias);
                message.authorization_token_cache_overflow =
                    message.authorization_token_cache_overflow ||
                    (is_draft18_or_later(draft) && is_register);
            }
        }
        if (parameter_type == kParamFillParameters) {
            if (openmoq::publisher::is_draft21_or_later(draft)) {
                if (message.fill_requested) note_decode_fault(draft, kFaultInvalidParameter);
                if (message.fill_requested ||
                    !validate_fill_parameters(bytes, offset,
                                              offset + static_cast<std::size_t>(parameter_length),
                                              draft)) {
                    return false;
                }
                message.fill_requested = true;
            }
        }
        if (parameter_type == 0x21 && openmoq::publisher::is_draft21_or_later(draft)) {  // LOCATION_FILTER
            SubscribeMessage decoded_filter;
            std::size_t filter_offset = offset;
            if (!decode_location_filter(bytes, filter_offset, offset + static_cast<std::size_t>(parameter_length),
                                        decoded_filter, draft)) {
                return false;
            }
            message.subscription_filter = SubscriptionFilter{
                .filter_type = decoded_filter.filter_type,
                .start_group_id = decoded_filter.start_group_id,
                .start_object_id = decoded_filter.start_object_id,
                .end_group_id = decoded_filter.end_group_id,
                .end_object_id = decoded_filter.end_object_id,
            };
        }
        offset += static_cast<std::size_t>(parameter_length);
    }

    return offset == payload_end;
}

bool decode_request_update_message(std::span<const std::uint8_t> bytes,
                                   DraftVersion draft,
                                   RequestUpdateMessage& message,
                                   RequestUpdateDecodeError* error,
                                   std::uint64_t discovery_request_type) {
    clear_decode_fault();
    const auto fail = [error](RequestUpdateDecodeError failure) {
        if (error != nullptr) {
            *error = failure;
        }
        return false;
    };
    if (error != nullptr) {
        *error = RequestUpdateDecodeError::kNone;
    }
    if (draft != DraftVersion::kDraft16 && !is_draft18_or_later(draft)) {
        return fail(RequestUpdateDecodeError::kSemantic);
    }

    std::size_t payload_offset = 0;
    std::size_t payload_length = 0;
    if (!parse_control_length_message(bytes, draft, kSubscribeUpdateType, payload_offset, payload_length)) {
        return fail(RequestUpdateDecodeError::kSemantic);
    }

    message = {};
    std::size_t offset = payload_offset;
    const std::size_t payload_end = payload_offset + payload_length;
    std::uint64_t parameter_count = 0;
    if (!decode_moqint_impl(bytes, offset, draft, message.request_id)) {
        return fail(RequestUpdateDecodeError::kSemantic);
    }
    if (draft == DraftVersion::kDraft16) {
        std::uint64_t existing_request_id = 0;
        if (!decode_moqint_impl(bytes, offset, draft, existing_request_id)) {
            return fail(RequestUpdateDecodeError::kSemantic);
        }
        message.existing_request_id = existing_request_id;
    }
    if (!decode_moqint_impl(bytes, offset, draft, parameter_count)) {
        return fail(RequestUpdateDecodeError::kKeyValueFormatting);
    }

    std::uint64_t previous_parameter_type = 0;
    for (std::uint64_t index = 0; index < parameter_count; ++index) {
        std::uint64_t parameter_type = 0;
        ParameterTypeDecodeError parameter_type_error =
            ParameterTypeDecodeError::kNone;
        if (!decode_parameter_type(bytes,
                                   offset,
                                   draft,
                                   previous_parameter_type,
                                   true,
                                   parameter_type,
                                   kParamAuthorizationToken,
                                   &parameter_type_error)) {
            return fail(
                parameter_type_error ==
                        ParameterTypeDecodeError::kProtocolViolation
                    ? RequestUpdateDecodeError::kSemantic
                    : RequestUpdateDecodeError::kKeyValueFormatting);
        }

        if (is_draft22_or_later(draft) && parameter_type == 0x34 &&
            (discovery_request_type == 0x50 || discovery_request_type == 0x51)) {
            std::vector<std::string> prefix;
            if (message.track_namespace_prefix ||
                !decode_track_namespace(bytes.subspan(0, payload_end), offset, draft, prefix))
                return fail(RequestUpdateDecodeError::kKeyValueFormatting);
            message.track_namespace_prefix = std::move(prefix);
            continue;
        }
        if (is_draft22_or_later(draft) && parameter_type == 0x29 && discovery_request_type == 0x51) {
            std::uint64_t length = 0;
            if (!read_parameter_length(bytes, offset, payload_end, draft, parameter_type, length))
                return fail(RequestUpdateDecodeError::kKeyValueFormatting);
            message.has_unnegotiated_range_filter |= length != 0;
            offset += static_cast<std::size_t>(length);
            continue;
        }
        if (is_draft23_or_later(draft) && parameter_type == kParamPaused) {
            std::uint8_t forward = 0;
            if (message.forward.has_value() || !decode_paused_as_forward(bytes, offset, payload_end, forward)) {
                note_decode_fault(draft, kFaultInvalidParameter);
                return fail(RequestUpdateDecodeError::kSemantic);
            }
            message.forward = forward;
            continue;
        }
        if ((parameter_type & 0x1ULL) == 0) {
            std::uint64_t value = 0;
            if (!decode_numeric_message_parameter(bytes, offset, draft, parameter_type, value)) {
                return fail(RequestUpdateDecodeError::kKeyValueFormatting);
            }
            switch (parameter_type) {
                case 0x02:
                    if (message.object_delivery_timeout_ms.has_value() ||
                        (draft == DraftVersion::kDraft16 && value == 0)) {
                        return fail(RequestUpdateDecodeError::kSemantic);
                    }
                    message.object_delivery_timeout_ms = value;
                    break;
                case 0x06:
                    if (!is_draft18_or_later(draft) ||
                        message.subgroup_delivery_timeout_ms.has_value()) {
                        return fail(RequestUpdateDecodeError::kSemantic);
                    }
                    message.subgroup_delivery_timeout_ms = value;
                    break;
                case 0x08:  // EXPIRES is known but outside REQUEST_UPDATE.
                    if (is_draft18_or_later(draft)) {
                        return fail(RequestUpdateDecodeError::kSemantic);
                    }
                    break;
                case kParamForward:  // an unknown parameter on draft-23
                    if (is_draft23_or_later(draft) || message.forward.has_value() || value > 1) {
                        return fail(RequestUpdateDecodeError::kSemantic);
                    }
                    message.forward = static_cast<std::uint8_t>(value);
                    break;
                case kParamSubscriberPriority:
                    if (message.subscriber_priority.has_value() || value > 255) {
                        return fail(RequestUpdateDecodeError::kSemantic);
                    }
                    message.subscriber_priority = static_cast<std::uint8_t>(value);
                    break;
                case kParamGroupOrder:
                    // Draft 16 requires known parameters outside their message
                    // scope to be ignored. Draft 18 makes the same condition a
                    // connection-level protocol violation.
                    if (is_draft18_or_later(draft)) {
                        return fail(RequestUpdateDecodeError::kSemantic);
                    }
                    break;
                case 0x32:
                    if (message.new_group_request.has_value()) {
                        return fail(RequestUpdateDecodeError::kSemantic);
                    }
                    message.new_group_request = value;
                    break;
                default:
                    note_decode_fault(draft, kFaultInvalidParameter);
                    return fail(RequestUpdateDecodeError::kSemantic);
            }
            continue;
        }

        std::uint64_t parameter_length = 0;
        if (!read_parameter_length(bytes, offset, payload_end, draft, parameter_type, parameter_length)) {
            return fail(RequestUpdateDecodeError::kKeyValueFormatting);
        }
        const std::size_t parameter_end = offset + static_cast<std::size_t>(parameter_length);
        switch (parameter_type) {
            case kParamAuthorizationToken:
                if (!valid_authorization_token(bytes,
                                               offset,
                                               parameter_end,
                                               draft)) {
                    return fail(RequestUpdateDecodeError::kKeyValueFormatting);
                }
                if (is_draft18_or_later(draft)) {
                    std::size_t token_offset = offset;
                    std::uint64_t alias_type = 0;
                    std::uint64_t alias = 0;
                    std::uint64_t token_type = 0;
                    if (!decode_moqint_impl(bytes, token_offset, draft, alias_type)) {
                        return fail(RequestUpdateDecodeError::kKeyValueFormatting);
                    }
                    if (alias_type == 0x00 || alias_type == 0x02) {
                        return fail(RequestUpdateDecodeError::kUnknownAuthTokenAlias);
                    }
                    if (alias_type == 0x01 &&
                        (!decode_moqint_impl(bytes, token_offset, draft, alias) ||
                         !decode_moqint_impl(bytes, token_offset, draft, token_type))) {
                        return fail(RequestUpdateDecodeError::kKeyValueFormatting);
                    }
                    static_cast<void>(alias);
                    static_cast<void>(token_type);
                    if (alias_type == 0x01 && token_offset < parameter_end) {
                        return fail(RequestUpdateDecodeError::kAuthTokenCacheOverflow);
                    }
                }
                message.has_authorization_token = true;
                break;
            case 0x09:  // LARGEST_OBJECT is known but outside REQUEST_UPDATE.
                if (is_draft18_or_later(draft)) {
                    return fail(RequestUpdateDecodeError::kSemantic);
                }
                break;
            case kParamFillParameters:
                if (!openmoq::publisher::is_draft21_or_later(draft) || message.fill_requested ||
                    !validate_fill_parameters(bytes, offset, parameter_end, draft)) {
                    return fail(RequestUpdateDecodeError::kSemantic);
                }
                message.fill_requested = true;
                break;
            case 0x21: {
                if (message.subscription_filter.has_value()) {
                    return fail(RequestUpdateDecodeError::kSemantic);
                }
                SubscribeMessage decoded_filter;
                std::size_t filter_offset = offset;
                bool overflowed = false;
                const bool decoded =
                    openmoq::publisher::is_draft21_or_later(draft)
                        ? decode_location_filter(bytes, filter_offset, parameter_end, decoded_filter, draft, &overflowed)
                        : decode_subscribe_filter(bytes, filter_offset, parameter_end, draft, decoded_filter);
                if (!decoded) {
                    return fail(overflowed ? RequestUpdateDecodeError::kSemantic
                                           : RequestUpdateDecodeError::kKeyValueFormatting);
                }
                message.subscription_filter = SubscriptionFilter{
                    .filter_type = decoded_filter.filter_type,
                    .start_group_id = decoded_filter.start_group_id,
                    .start_object_id = decoded_filter.start_object_id,
                    .end_group_id = decoded_filter.end_group_id,
                    .end_object_id = decoded_filter.end_object_id,
                };
                break;
            }
            default:
                note_decode_fault(draft, kFaultInvalidParameter);
                return fail(RequestUpdateDecodeError::kSemantic);
        }
        offset = parameter_end;
    }

    return offset == payload_end ||
           fail(RequestUpdateDecodeError::kKeyValueFormatting);
}

bool decode_subscribe_update_message(std::span<const std::uint8_t> bytes,
                                     SubscribeUpdateMessage& message) {
    clear_decode_fault();
    std::size_t payload_offset = 0;
    std::size_t payload_length = 0;
    if (!parse_control_length_message(
            bytes, DraftVersion::kDraft16, kSubscribeUpdateType, payload_offset, payload_length)) {
        return false;
    }

    std::size_t offset = payload_offset;
    const std::size_t payload_end = payload_offset + payload_length;
    std::uint64_t start_group_id = 0;
    std::uint64_t start_object_id = 0;
    std::uint64_t end_group_plus_one = 0;
    std::uint64_t parameter_count = 0;
    if (!decode_varint_impl(bytes, offset, message.request_id) ||
        !decode_varint_impl(bytes, offset, message.subscription_request_id) ||
        !decode_varint_impl(bytes, offset, start_group_id) ||
        !decode_varint_impl(bytes, offset, start_object_id) ||
        !decode_varint_impl(bytes, offset, end_group_plus_one) || offset + 2 > payload_end) {
        return false;
    }

    message.start_group_id = static_cast<std::size_t>(start_group_id);
    message.start_object_id = static_cast<std::size_t>(start_object_id);
    message.end_group_plus_one = static_cast<std::size_t>(end_group_plus_one);
    message.subscriber_priority = bytes[offset++];
    message.forward = bytes[offset++];
    if (message.forward > 1) {
        return false;
    }
    return decode_varint_impl(bytes, offset, parameter_count) && parameter_count == 0 &&
           offset == payload_end;
}

std::vector<std::uint8_t> encode_subscribe_ok_message(DraftVersion draft,
                                                      std::uint64_t request_id,
                                                      std::uint64_t track_alias,
                                                      std::size_t largest_group_id,
                                                      std::size_t largest_object_id,
                                                      bool content_exists,
                                                      std::span<const ObjectProperty> track_properties) {
    std::vector<std::uint8_t> payload;
    if (!uses_moq_vi64(draft)) {
        append_moqint(payload, draft, request_id);
    }
    if (draft == DraftVersion::kDraft14) {
        append_moqint(payload, draft, track_alias);
        append_moqint(payload, draft, 0);
        payload.push_back(kGroupOrderAscending);
        payload.push_back(content_exists ? kContentExistsTrue : 0);
        if (content_exists) {
            append_location(payload, draft, largest_group_id, largest_object_id);
        }
        append_moqint(payload, draft, 0);
    } else {
        append_moqint(payload, draft, track_alias);
        std::vector<std::uint8_t> parameters;
        std::uint64_t previous_parameter_type = 0;
        std::uint64_t parameter_count = 0;
        if (content_exists) {
            append_largest_object_parameter(
                parameters, draft, previous_parameter_type, largest_group_id, largest_object_id);
            ++parameter_count;
        }
        append_moqint(payload, draft, parameter_count);
        payload.insert(payload.end(), parameters.begin(), parameters.end());
        append_track_properties(payload, draft, track_properties);
    }

    std::vector<std::uint8_t> message_bytes;
    append_moqint(message_bytes, draft, kSubscribeOkType);
    if (!append_control_length(message_bytes, draft, payload.size())) {
        return {};
    }
    message_bytes.insert(message_bytes.end(), payload.begin(), payload.end());
    return message_bytes;
}

bool decode_track_status_message(std::span<const std::uint8_t> bytes, DraftVersion draft, SubscribeMessage& message) {
    clear_decode_fault();
    constexpr std::uint8_t kTrackStatusType = 0x0d;
    if (!is_draft18_or_later(draft) || bytes.empty() || bytes[0] != kTrackStatusType) {
        return false;
    }
    std::vector<std::uint8_t> as_subscribe(bytes.begin(), bytes.end());
    as_subscribe[0] = static_cast<std::uint8_t>(kSubscribeType);
    return decode_subscribe_message(as_subscribe, draft, message);
}

bool decode_fetch_message(std::span<const std::uint8_t> bytes, DraftVersion draft, FetchMessage& message) {
    clear_decode_fault();
    constexpr std::uint64_t kFetchType = 0x16;
    if (draft != DraftVersion::kDraft18) {
        return false;
    }
    std::size_t payload_offset = 0;
    std::size_t payload_length = 0;
    if (!parse_control_length_message(bytes, draft, kFetchType, payload_offset, payload_length)) {
        return false;
    }
    std::size_t offset = payload_offset;
    const std::size_t payload_end = payload_offset + payload_length;
    const auto bounded = bytes.subspan(0, payload_end);
    if (!decode_moqint_impl(bounded, offset, draft, message.request_id) ||
        !decode_moqint_impl(bounded, offset, draft, message.fetch_type)) {
        return false;
    }
    if (message.fetch_type == 0x1) {
        std::uint64_t track_name_length = 0;
        if (!decode_track_namespace(bounded, offset, draft, message.track_namespace) ||
            !decode_moqint_impl(bounded, offset, draft, track_name_length) ||
            !fits(offset, track_name_length, payload_end)) {
            return false;
        }
        message.track_name.assign(reinterpret_cast<const char*>(bytes.data() + offset),
                                  static_cast<std::size_t>(track_name_length));
        offset += static_cast<std::size_t>(track_name_length);
        if (!decode_moqint_impl(bounded, offset, draft, message.start_group) ||
            !decode_moqint_impl(bounded, offset, draft, message.start_object) ||
            !decode_moqint_impl(bounded, offset, draft, message.end_group) ||
            !decode_moqint_impl(bounded, offset, draft, message.end_object)) {
            return false;
        }
    } else if (message.fetch_type == 0x2 || message.fetch_type == 0x3) {
        if (!decode_moqint_impl(bounded, offset, draft, message.joining_request_id) ||
            !decode_moqint_impl(bounded, offset, draft, message.joining_start)) {
            return false;
        }
    } else {
        return false;
    }

    std::uint64_t parameters = 0;
    if (!decode_moqint_impl(bounded, offset, draft, parameters)) {
        return false;
    }
    std::uint64_t previous_parameter_type = 0;
    for (std::uint64_t index = 0; index < parameters; ++index) {
        std::uint64_t parameter_type = 0;
        if (!decode_parameter_type(bytes, offset, draft, previous_parameter_type, true, parameter_type)) {
            return false;
        }
        if ((parameter_type & 0x1ULL) == 0) {
            std::uint64_t value = 0;
            if (!decode_numeric_message_parameter(bounded, offset, draft, parameter_type, value)) {
                return false;
            }
            if (parameter_type == kParamGroupOrder) {
                message.group_order = static_cast<std::uint8_t>(value);
            }
            continue;
        }
        std::uint64_t parameter_length = 0;
        if (!decode_moqint_impl(bounded, offset, draft, parameter_length) ||
            !fits(offset, parameter_length, payload_end)) {
            return false;
        }
        if (parameter_type == kParamAuthorizationToken) {
            bool is_register = false;
            bool uses_alias = false;
            if (!valid_authorization_token(bytes, offset, offset + static_cast<std::size_t>(parameter_length),
                                           draft, &is_register, &uses_alias)) {
                message.malformed_authorization_token = true;
            } else {
                message.unknown_authorization_token_alias =
                    message.unknown_authorization_token_alias || uses_alias;
                message.authorization_token_cache_overflow =
                    message.authorization_token_cache_overflow || is_register;
            }
        }
        offset += static_cast<std::size_t>(parameter_length);
    }
    return offset == payload_end;
}

std::vector<std::uint8_t> encode_fetch_ok_message(DraftVersion draft,
                                                  bool end_of_track,
                                                  std::size_t end_group_id,
                                                  std::size_t end_object_id) {
    constexpr std::uint64_t kFetchOkType = 0x18;
    std::vector<std::uint8_t> payload;
    payload.push_back(end_of_track ? 1 : 0);
    append_location(payload, draft, end_group_id, end_object_id);
    append_moqint(payload, draft, 0);  // no parameters; Track Properties empty

    std::vector<std::uint8_t> message_bytes;
    append_moqint(message_bytes, draft, kFetchOkType);
    if (!append_control_length(message_bytes, draft, payload.size())) {
        return {};
    }
    message_bytes.insert(message_bytes.end(), payload.begin(), payload.end());
    return message_bytes;
}

std::vector<std::uint8_t> encode_subscribe_error_message(std::uint64_t request_id,
                                                         std::uint64_t error_code,
                                                         std::string_view reason) {
    std::vector<std::uint8_t> payload;
    append_varint(payload, request_id);
    append_varint(payload, error_code);
    append_string(payload, DraftVersion::kDraft16, reason);

    std::vector<std::uint8_t> message_bytes;
    append_varint(message_bytes, kSubscribeErrorType);
    if (!append_control_length(message_bytes, DraftVersion::kDraft16, payload.size())) {
        return {};
    }
    message_bytes.insert(message_bytes.end(), payload.begin(), payload.end());
    return message_bytes;
}

std::vector<std::uint8_t> encode_request_error_message(DraftVersion draft,
                                                       std::uint64_t request_id,
                                                       std::uint64_t error_code,
                                                       std::uint64_t retry_interval,
                                                       std::string_view reason) {
    if (draft == DraftVersion::kDraft14) {
        return encode_subscribe_error_message(request_id, error_code, reason);
    }

    std::vector<std::uint8_t> payload;
    if (!uses_moq_vi64(draft)) {
        append_moqint(payload, draft, request_id);
    }
    append_moqint(payload, draft, error_code);
    append_moqint(payload, draft, retry_interval);
    append_string(payload, draft, reason);

    std::vector<std::uint8_t> message_bytes;
    append_moqint(message_bytes, draft, kRequestErrorType);
    if (!append_control_length(message_bytes, draft, payload.size())) {
        return {};
    }
    message_bytes.insert(message_bytes.end(), payload.begin(), payload.end());
    return message_bytes;
}

std::vector<std::uint8_t> encode_track_message(const TrackMessage& message) {
    std::vector<std::uint8_t> payload;
    append_moqint(payload, message.draft, message.request_id);
    if (message.draft == DraftVersion::kDraft17) {
        append_moqint(payload, message.draft, 0);  // Required Request ID Delta: no dependency.
    }
    append_track_namespace(payload, message.draft, message.track_namespace);
    append_string(payload, message.draft, message.track_name);
    append_moqint(payload, message.draft, message.track_alias);

    if (message.draft == DraftVersion::kDraft14) {
        payload.push_back(kGroupOrderAscending);
        payload.push_back(message.content_exists ? kContentExistsTrue : 0);
        if (message.content_exists) {
            append_location(payload, message.draft, message.largest_group_id, message.largest_object_id);
        }
        payload.push_back(kForwardPreference);
    }

    const bool carries_subscribe_tracks_id =
        is_draft23_or_later(message.draft) && message.subscribe_tracks_request_id.has_value();
    const bool carries_pause = !message.forward && is_draft18_or_later(message.draft);
    const std::uint64_t parameter_count =
        (message.authorization_token.has_value() ? (carries_dpop_proof(message) ? 2 : 1) : 0) +
        (carries_pause ? 1 : 0) + (carries_subscribe_tracks_id ? 1 : 0);
    append_moqint(payload, message.draft, parameter_count);
    if (message.authorization_token.has_value()) {
        append_authorization_parameters(payload, message);
    }
    std::uint64_t previous_type = message.authorization_token.has_value() ? kParamAuthorizationToken : 0;
    if (carries_pause) {
        // Both are uint8: draft 23 PAUSED 1, earlier FORWARD 0.
        const bool paused_parameter = is_draft23_or_later(message.draft);
        const std::uint64_t type = paused_parameter ? kParamPaused : kParamForward;
        append_moqint(payload, message.draft, type - previous_type);
        payload.push_back(paused_parameter ? 1 : 0);
        previous_type = type;
    }
    if (carries_subscribe_tracks_id) {
        // SUBSCRIBE_TRACKS_ID (0x36) is a varint, delta-typed after the parameters above.
        constexpr std::uint64_t kParamSubscribeTracksId = 0x36;
        append_moqint(payload, message.draft, kParamSubscribeTracksId - previous_type);
        append_moqint(payload, message.draft, *message.subscribe_tracks_request_id);
    }
    if (message.draft == DraftVersion::kDraft16) {
        // No Track Extensions are needed for the current draft-16 publish path.
    }
    append_track_properties(payload, message.draft, message.track_properties);

    std::vector<std::uint8_t> message_bytes;
    append_moqint(message_bytes, message.draft, kPublishType);
    if (message.draft == DraftVersion::kDraft14) {
        append_moqint(message_bytes, message.draft, payload.size());
    } else {
        if (!append_control_length(message_bytes, message.draft, payload.size())) {
            return {};
        }
    }
    message_bytes.insert(message_bytes.end(), payload.begin(), payload.end());
    return message_bytes;
}

std::vector<std::uint8_t> encode_publish_done_message(DraftVersion draft,
                                                      std::uint64_t request_id,
                                                      std::uint64_t stream_count,
                                                      std::uint64_t status_code,
                                                      std::string_view reason) {
    std::vector<std::uint8_t> payload;
    if (!uses_moq_vi64(draft)) {
        append_moqint(payload, draft, request_id);
    }
    append_moqint(payload, draft, status_code);
    append_moqint(payload, draft, stream_count);
    append_string(payload, draft, reason);

    std::vector<std::uint8_t> message_bytes;
    append_moqint(message_bytes, draft, kPublishDoneType);
    if (!append_control_length(message_bytes, draft, payload.size())) {
        return {};
    }
    message_bytes.insert(message_bytes.end(), payload.begin(), payload.end());
    return message_bytes;
}

std::vector<std::uint8_t> encode_publish_namespace_done_message(const NamespaceMessage& message) {
    std::vector<std::uint8_t> payload;
    if (message.draft == DraftVersion::kDraft14) {
        append_track_namespace(payload, message.draft, message.track_namespace);
    } else if (!uses_moq_vi64(message.draft)) {
        append_moqint(payload, message.draft, message.request_id);
    } else {
        append_track_namespace(payload, message.draft, message.track_namespace);
    }

    std::vector<std::uint8_t> message_bytes;
    append_moqint(message_bytes,
                  message.draft,
                  uses_moq_vi64(message.draft) ? kNamespaceDoneType : kPublishNamespaceDoneType);
    if (!append_control_length(message_bytes, message.draft, payload.size())) {
        return {};
    }
    message_bytes.insert(message_bytes.end(), payload.begin(), payload.end());
    return message_bytes;
}

std::vector<std::uint8_t> encode_subgroup_header(DraftVersion draft,
                                                 std::uint64_t track_alias,
                                                 std::uint64_t group_id,
                                                 std::uint64_t subgroup_id,
                                                 bool end_of_group,
                                                 bool properties_present,
                                                 bool first_object) {
    if (properties_present && !is_draft18_or_later(draft)) {
        throw std::invalid_argument("object properties require draft 18");
    }
    // Current callers always serve subgroup_id = 0 and the publisher default
    // priority, which matches SubgroupIDMode=0 + DefaultPriority=1. That shape
    // is on the wire what most interop partners (mojito, the Akamai test
    // relay, etc.) expect. Packager work that assigns non-zero subgroup IDs
    // or per-subgroup priorities can switch to SubgroupIDExplicit here.
    static_cast<void>(subgroup_id);
    const std::uint64_t base_type =
        draft == DraftVersion::kDraft14 ? kObjectDatagramTypeDraft14 : kSubgroupHeaderType;
    const std::uint64_t stream_type = base_type | (end_of_group ? kSubgroupHeaderEndOfGroupBit : 0) |
        (properties_present ? 0x01 : 0) |
        (first_object && is_draft18_or_later(draft) ? 0x40 : 0);
    std::vector<std::uint8_t> bytes;
    append_moqint(bytes, draft, stream_type);
    append_moqint(bytes, draft, track_alias);
    append_moqint(bytes, draft, group_id);
    return bytes;
}

std::vector<std::uint8_t> encode_subgroup_object(DraftVersion draft,
                                                 std::optional<std::uint64_t> previous_object_id,
                                                 std::uint64_t object_id,
                                                 std::span<const std::uint8_t> payload,
                                                 std::span<const ObjectProperty> properties,
                                                 bool properties_present) {
    properties_present = properties_present || !properties.empty();
    if (properties_present && !is_draft18_or_later(draft)) {
        throw std::invalid_argument("object properties require draft 18");
    }
    if (previous_object_id && object_id <= *previous_object_id) {
        throw std::invalid_argument("subgroup object IDs must increase");
    }
    const auto property_bytes = serialize_object_properties(properties);
    // Spec §10.4.2: the first Object on a Subgroup stream carries its
    // absolute Object ID; subsequent Objects encode an Object ID Delta
    // such that next.object_id = previous.object_id + delta + 1.
    const std::uint64_t object_id_delta =
        previous_object_id.has_value() ? (object_id - *previous_object_id - 1) : object_id;
    std::vector<std::uint8_t> bytes;
    append_moqint(bytes, draft, object_id_delta);
    if (properties_present) {
        append_moqint(bytes, draft, property_bytes.size());
        bytes.insert(bytes.end(), property_bytes.begin(), property_bytes.end());
    }
    append_moqint(bytes, draft, payload.size());
    if (uses_moq_vi64(draft) && payload.empty()) {
        // draft-18 only carries Object Status after a zero payload length.
        append_moqint(bytes, draft, 0);
    }
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return bytes;
}

bool decode_publish_namespace_ok(std::span<const std::uint8_t> bytes, PublishNamespaceOk& message) {
    clear_decode_fault();
    std::size_t payload_offset = 0;
    std::size_t payload_length = 0;
    if (!parse_control_length_message(bytes, DraftVersion::kDraft16, kPublishNamespaceOkType, payload_offset, payload_length)) {
        return false;
    }
    std::size_t offset = payload_offset;
    return decode_varint_impl(bytes, offset, message.request_id) && offset == payload_offset + payload_length;
}

bool decode_publish_namespace_error(std::span<const std::uint8_t> bytes, PublishNamespaceError& message) {
    clear_decode_fault();
    std::size_t payload_offset = 0;
    std::size_t payload_length = 0;
    if (!parse_control_length_message(bytes, DraftVersion::kDraft16, kPublishNamespaceErrorType, payload_offset, payload_length)) {
        return false;
    }
    std::size_t offset = payload_offset;
    return decode_varint_impl(bytes, offset, message.request_id) && decode_varint_impl(bytes, offset, message.error_code) &&
           decode_reason_phrase(bytes.subspan(0, payload_offset + payload_length), offset, DraftVersion::kDraft16, message.reason) &&
           offset == payload_offset + payload_length;
}

bool decode_publish_ok(std::span<const std::uint8_t> bytes, DraftVersion draft, PublishOk& message) {
    clear_decode_fault();
    std::size_t payload_offset = 0;
    std::size_t payload_length = 0;
    const bool request_ok_alias = is_draft18_or_later(draft);
    const bool parsed = request_ok_alias
                            ? parse_control_length_message(bytes, draft, kRequestOkType, payload_offset, payload_length)
                            : parse_publish_family_message(bytes, draft, kPublishOkType, payload_offset, payload_length);
    if (!parsed) {
        return false;
    }
    if (!fits(payload_offset, payload_length, bytes.size())) {
        return false;
    }
    std::size_t offset = payload_offset;
    const std::size_t payload_end = payload_offset + payload_length;
    message.request_id = 0;
    if (!request_ok_alias && !decode_moqint_impl(bytes, offset, draft, message.request_id)) {
        return false;
    }

    if (draft == DraftVersion::kDraft14) {
        std::uint64_t parameter_count = 0;
        if (offset + 3 > payload_end) {
            return false;
        }
        message.forward = bytes[offset++];
        message.subscriber_priority = bytes[offset++];
        message.group_order = bytes[offset++];
        if (message.group_order == 0 || message.group_order > 2 || message.forward > 1) {
            return false;
        }
        if (!decode_moqint_impl(bytes, offset, draft, message.filter_type)) {
            return false;
        }

        if (message.filter_type == 0x03 || message.filter_type == 0x04) {
            std::uint64_t start_group_id = 0;
            std::uint64_t start_object_id = 0;
            if (!decode_moqint_impl(bytes, offset, draft, start_group_id) ||
                !decode_moqint_impl(bytes, offset, draft, start_object_id)) {
                return false;
            }
            message.start_group_id = static_cast<std::size_t>(start_group_id);
            message.start_object_id = static_cast<std::size_t>(start_object_id);
            if (message.filter_type == 0x04) {
                std::uint64_t end_group_id = 0;
                if (!decode_moqint_impl(bytes, offset, draft, end_group_id)) {
                    return false;
                }
                message.end_group_id = static_cast<std::size_t>(end_group_id);
            }
        }

        if (!decode_moqint_impl(bytes, offset, draft, parameter_count)) {
            return false;
        }
        for (std::uint64_t index = 0; index < parameter_count; ++index) {
            std::uint64_t parameter_type = 0;
            std::uint64_t parameter_length = 0;
            if (!decode_moqint_impl(bytes, offset, draft, parameter_type) ||
                !decode_moqint_impl(bytes, offset, draft, parameter_length) ||
                !fits(offset, parameter_length, payload_end)) {
                return false;
            }
            offset += static_cast<std::size_t>(parameter_length);
        }
        return offset == payload_end;
    }

    std::uint64_t parameter_count = 0;
    if (!decode_moqint_impl(bytes, offset, draft, parameter_count)) {
        return false;
    }
    message.forward = 1;
    message.subscriber_priority = 128;
    message.group_order = 0;
    message.filter_type = 0;
    message.start_group_id = 0;
    message.start_object_id = 0;
    message.end_group_id = 0;
    message.end_object_id.reset();

    std::uint64_t previous_parameter_type = 0;
    for (std::uint64_t index = 0; index < parameter_count; ++index) {
        std::uint64_t parameter_type = 0;
        if (!decode_parameter_type(bytes, offset, draft, previous_parameter_type, true, parameter_type)) {
            return false;
        }
        // Draft-21 PUBLISH_OK carries only EXPIRES: subscription parameters
        // moved to PUBLISH and REQUEST_UPDATE, and a parameter outside its
        // allowed messages is a PROTOCOL_VIOLATION (§9.20.1).
        if (openmoq::publisher::is_draft21_or_later(draft) && parameter_type != 0x08) {
            return false;
        }
        if ((parameter_type & 0x1ULL) == 0) {
            std::uint64_t value = 0;
            if (!decode_numeric_message_parameter(bytes, offset, draft, parameter_type, value)) {
                return false;
            }
            switch (parameter_type) {
                case 0x02:  // DELIVERY_TIMEOUT (draft-18: OBJECT_DELIVERY_TIMEOUT)
                    if (!is_draft18_or_later(draft) && value == 0) { return false; }
                    message.delivery_timeouts.object_ms = value;
                    break;
                case 0x06:  // draft-18 SUBGROUP_DELIVERY_TIMEOUT.
                    if (is_draft18_or_later(draft)) {
                        message.delivery_timeouts.subgroup_ms = value;
                    } else if (draft == DraftVersion::kDraft16) {
                        return false;
                    }
                    break;
                case 0x08:  // EXPIRES
                    break;
                case kParamForward:  // FORWARD
                    if (value > 1) { return false; }
                    message.forward = static_cast<std::uint8_t>(value);
                    break;
                case kParamSubscriberPriority:  // SUBSCRIBER_PRIORITY
                    if (value > 255) {
                        note_decode_fault(draft, kFaultInvalidParameter);
                        return false;
                    }
                    message.subscriber_priority = static_cast<std::uint8_t>(value);
                    break;
                case kParamGroupOrder:  // GROUP_ORDER
                    if (value != 0x1 && value != 0x2) {
                        note_decode_fault(draft, kFaultInvalidParameter);
                        return false;
                    }
                    message.group_order = static_cast<std::uint8_t>(value);
                    break;
                case 0x32:  // NEW_GROUP_REQUEST
                    break;
                default:
                    return false;
            }
            continue;
        }

        std::uint64_t parameter_length = 0;
        if (!read_parameter_length(bytes, offset, payload_end, draft, parameter_type, parameter_length)) {
            return false;
        }
        switch (parameter_type) {
            case 0x21: {  // SUBSCRIPTION_FILTER
                SubscribeMessage filter_message;
                std::size_t filter_offset = offset;
                const std::size_t filter_end = offset + static_cast<std::size_t>(parameter_length);
                if (!decode_subscribe_filter(bytes, filter_offset, filter_end, draft, filter_message)) {
                    return false;
                }
                message.filter_type = filter_message.filter_type;
                message.start_group_id = filter_message.start_group_id;
                message.start_object_id = filter_message.start_object_id;
                message.end_group_id = filter_message.end_group_id;
                message.end_object_id = filter_message.end_object_id;
                break;
            }
            default:
                return false;
        }
        offset += static_cast<std::size_t>(parameter_length);
    }
    return offset == payload_end;
}

void apply_publish_ok_settings(const PublishOk& publish_ok, SubscribeMessage& settings) {
    settings.subscriber_priority = publish_ok.subscriber_priority;
    settings.group_order = publish_ok.group_order;
    settings.forward = publish_ok.forward;
    settings.filter_type = publish_ok.filter_type;
    settings.start_group_id = publish_ok.start_group_id;
    settings.start_object_id = publish_ok.start_object_id;
    settings.end_group_id = publish_ok.end_group_id;
    settings.end_object_id = publish_ok.end_object_id;
    settings.delivery_timeouts = publish_ok.delivery_timeouts;
}

bool decode_publish_error(std::span<const std::uint8_t> bytes, DraftVersion draft, PublishError& message) {
    clear_decode_fault();
    std::size_t payload_offset = 0;
    std::size_t payload_length = 0;
    if (!parse_publish_family_message(bytes, draft, kPublishErrorType, payload_offset, payload_length)) {
        return false;
    }
    if (!fits(payload_offset, payload_length, bytes.size())) {
        return false;
    }
    std::size_t offset = payload_offset;
    const std::size_t payload_end = payload_offset + payload_length;
    return decode_varint_impl(bytes, offset, message.request_id) && decode_varint_impl(bytes, offset, message.error_code) &&
           decode_reason_phrase(bytes.subspan(0, payload_end), offset, draft, message.reason) && offset == payload_end;
}

}  // namespace openmoq::publisher::transport

namespace openmoq::publisher {

std::vector<std::uint8_t> serialize_object_properties(std::span<const ObjectProperty> properties) {
    if (properties.size() > 32768) {
        throw std::invalid_argument("object property block exceeds 64 KiB");
    }
    std::vector<const ObjectProperty*> sorted;
    sorted.reserve(properties.size());
    for (const auto& property : properties) {
        sorted.push_back(&property);
    }
    std::sort(sorted.begin(), sorted.end(), [](const auto* a, const auto* b) { return a->id < b->id; });
    std::vector<std::uint8_t> bytes;
    std::uint64_t previous = 0;
    bool first = true;
    for (const auto* property : sorted) {
        if (!first && property->id == previous) {
            throw std::invalid_argument("duplicate object property ID");
        }
        transport::append_vi64(bytes, property->id - previous);
        if (property->id % 2 == 0) {
            const auto* value = std::get_if<std::uint64_t>(&property->value);
            if (!value) {
                throw std::invalid_argument("even object property ID requires integer value");
            }
            transport::append_vi64(bytes, *value);
        } else {
            const auto* value = std::get_if<std::vector<std::uint8_t>>(&property->value);
            if (!value || value->size() > 65535) {
                throw std::invalid_argument("odd object property ID requires at most 65535 bytes");
            }
            transport::append_vi64(bytes, value->size());
            if (bytes.size() > 65536 || value->size() > 65536 - bytes.size()) {
                throw std::invalid_argument("object property block exceeds 64 KiB");
            }
            bytes.insert(bytes.end(), value->begin(), value->end());
        }
        if (bytes.size() > 65536) {
            throw std::invalid_argument("object property block exceeds 64 KiB");
        }
        previous = property->id;
        first = false;
    }
    return bytes;
}

}  // namespace openmoq::publisher
