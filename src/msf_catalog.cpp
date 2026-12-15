#include "openmoq/publisher/msf_catalog.h"
#include "openmoq/publisher/moq_draft.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <iomanip>
#include <ios>
#include <iostream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>

namespace openmoq::publisher {

namespace {

std::string json_escape(std::string_view value) {
    std::ostringstream out;
    for (const char ch : value) {
        switch (ch) {
            case '"': out << "\\\""; break;
            case '\\': out << "\\\\"; break;
            case '\b': out << "\\b"; break;
            case '\f': out << "\\f"; break;
            case '\n': out << "\\n"; break;
            case '\r': out << "\\r"; break;
            case '\t': out << "\\t"; break;
            default:
                if (static_cast<unsigned char>(ch) < 0x20) {
                    out << "\\u" << std::hex << std::setw(4) << std::setfill('0')
                        << static_cast<int>(static_cast<unsigned char>(ch)) << std::dec;
                } else {
                    out << ch;
                }
                break;
        }
    }
    return out.str();
}

// Emit a JSON number without a trailing ".0" for whole values, so framerate 30
// serializes as 30 rather than 30.000000.
std::string json_number(double value) {
    std::ostringstream out;
    const double rounded = std::round(value);
    if (std::fabs(value - rounded) < 0.0005) {
        out << static_cast<long long>(rounded);
    } else {
        out << std::fixed << std::setprecision(3) << value;
    }
    return out.str();
}

// Comma bookkeeping for a JSON object or array under construction.
class JsonSeq {
public:
    explicit JsonSeq(std::ostringstream& out) : out_(out) {}

    void separate() {
        if (!first_) {
            out_ << ',';
        }
        first_ = false;
    }

private:
    std::ostringstream& out_;
    bool first_ = true;
};

void write_string(std::ostringstream& out, JsonSeq& seq, std::string_view key, std::string_view value) {
    seq.separate();
    out << '"' << json_escape(key) << "\":\"" << json_escape(value) << '"';
}

void write_raw(std::ostringstream& out, JsonSeq& seq, std::string_view key, std::string_view raw) {
    seq.separate();
    out << '"' << json_escape(key) << "\":" << raw;
}

void write_uint(std::ostringstream& out, JsonSeq& seq, std::string_view key, std::uint64_t value) {
    write_raw(out, seq, key, std::to_string(value));
}

void write_bool(std::ostringstream& out, JsonSeq& seq, std::string_view key, bool value) {
    write_raw(out, seq, key, value ? "true" : "false");
}

void write_string_array(std::ostringstream& out,
                        JsonSeq& seq,
                        std::string_view key,
                        const std::vector<std::string>& values) {
    seq.separate();
    out << '"' << json_escape(key) << "\":[";
    JsonSeq inner(out);
    for (const auto& value : values) {
        inner.separate();
        out << '"' << json_escape(value) << '"';
    }
    out << ']';
}

bool is_media_role(const MsfTrack& track) {
    return track.role.has_value() && (*track.role == "video" || *track.role == "audio");
}

// xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx, the form CMSF 4.1.1.2 requires.
bool is_uuid_string(std::string_view value) {
    if (value.size() != 36) {
        return false;
    }
    for (std::size_t i = 0; i < value.size(); ++i) {
        const bool is_dash_position = (i == 8 || i == 13 || i == 18 || i == 23);
        if (is_dash_position) {
            if (value[i] != '-') {
                return false;
            }
            continue;
        }
        const char c = value[i];
        const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!hex) {
            return false;
        }
    }
    return true;
}

// MSF 5.4.1: a '%' in a catalog field value is permitted only as part of a
// well-formed %name% variable reference, where the name consists of
// alphanumerics, hyphens, and underscores. MsfUrlEntry::url is exempt (see
// docs/protocol-mapping.md); MsfUrlEntry::type is a plain string value (e.g.
// "widevine") and is NOT exempt merely by living in the same struct as url.
void validate_no_stray_percent(const std::string& value, std::string_view field,
                               const std::string& where) {
    for (std::size_t index = 0; index < value.size(); ++index) {
        if (value[index] != '%') {
            continue;
        }
        const std::size_t closing = value.find('%', index + 1);
        if (closing == std::string::npos) {
            throw std::runtime_error("MSF catalog field " + std::string(field) +
                                     " has an unterminated '%' variable reference" + where);
        }
        const std::string name = value.substr(index + 1, closing - index - 1);
        if (name.empty()) {
            throw std::runtime_error("MSF catalog field " + std::string(field) +
                                     " has an empty '%' variable name" + where);
        }
        for (const char character : name) {
            const auto byte = static_cast<unsigned char>(character);
            const bool allowed = (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
                                 (byte >= '0' && byte <= '9') || byte == '-' || byte == '_';
            if (!allowed) {
                throw std::runtime_error("MSF catalog field " + std::string(field) +
                                         " has a '%' variable name containing '" +
                                         std::string(1, character) + "'" + where);
            }
        }
        index = closing;
    }
}

void validate_optional_no_stray_percent(const std::optional<std::string>& value,
                                        std::string_view field, const std::string& where) {
    if (value.has_value()) {
        validate_no_stray_percent(*value, field, where);
    }
}

// MSF-02 section 5.2.2: a '/'-delimited string holding 1 to 32 non-empty Track Namespace Fields.
void validate_namespace_string(const std::string& value, std::string_view field, const std::string& where) {
    std::size_t fields = 1;
    std::size_t field_length = 0;
    for (const char character : value) {
        if (character == '/') {
            if (field_length == 0) {
                throw std::runtime_error("MSF catalog " + std::string(field) + " has an empty namespace field" + where);
            }
            ++fields;
            field_length = 0;
        } else {
            ++field_length;
        }
    }
    if (field_length == 0) {
        throw std::runtime_error("MSF catalog " + std::string(field) + " has an empty namespace field" + where);
    }
    if (fields > 32) {
        throw std::runtime_error("MSF catalog " + std::string(field) + " has more than 32 namespace fields" + where);
    }
}

// MSF-02 section 5.2.5: semicolon-separated key=value pairs; the first
// occurrence of a key wins.
std::optional<std::string> packaging_metadata_value(std::string_view metadata, std::string_view key) {
    while (!metadata.empty()) {
        const auto end = metadata.find(';');
        const auto pair = metadata.substr(0, end);
        const auto equals = pair.find('=');
        if (equals != std::string_view::npos && pair.substr(0, equals) == key) {
            return std::string(pair.substr(equals + 1));
        }
        if (end == std::string_view::npos) {
            break;
        }
        metadata.remove_prefix(end + 1);
    }
    return std::nullopt;
}

// Fields that exist only from MSF-02 on.
void reject_msf02_fields_under_01(const MsfTrack& track, const std::string& where) {
    const char* present = track.packaging_metadata ? "packagingMetadata"
        : track.accessible_window_time_ms ? "accessibleWindowTime"
        : track.keyframe_spacing ? "keyframeSpacing"
        : track.connection_uri ? "connectionURI"
        : !track.depends_render_groups.empty() ? "depends (renderGroup entry)"
        : nullptr;
    if (present != nullptr) {
        throw std::runtime_error(std::string("MSF catalog field ") + present +
                                 " requires catalog version draft-02" + where);
    }
}

// MSF and CMSF invariants that a malformed caller could otherwise publish.
void validate_track(const MsfTrack& track, MsfVersion version) {
    const std::string where = " (track \"" + track.name + "\")";

    if (track.name.empty()) {
        throw std::runtime_error("MSF catalog track requires a name");
    }
    if (version == MsfVersion::k01) {
        reject_msf02_fields_under_01(track, where);
    } else {
        if (track.name_space.has_value()) {
            validate_namespace_string(*track.name_space, "namespace", where);
        }
    }
    if (track.packaging.empty()) {
        throw std::runtime_error("MSF catalog requires a packaging value" + where);
    }
    if (track.packaging == "locmaf") {
        // LOCMAF-01 signals 0.3 in locmafVersion; LOCMAF-02 signals 0.4 as the
        // version key of packagingMetadata and also requires initRef.
        const auto version = track.packaging_metadata.has_value()
            ? packaging_metadata_value(*track.packaging_metadata, "version")
            : std::nullopt;
        if (track.locmaf_version.has_value()) {
            if (*track.locmaf_version != "0.3" || version.has_value()) {
                throw std::runtime_error(
                    "LOCMAF 0.3 requires locmafVersion 0.3 and no packagingMetadata version" + where);
            }
        } else if (version != "0.4") {
            throw std::runtime_error(
                "LOCMAF requires locmafVersion 0.3 or packagingMetadata version=0.4" + where);
        } else if (!track.init_ref.has_value()) {
            throw std::runtime_error("LOCMAF 0.4 requires initRef" + where);
        }
    } else if (track.locmaf_version.has_value()) {
        throw std::runtime_error("locmafVersion is forbidden outside locmaf packaging" + where);
    }
    // MSF-02 Table 6: fields required per (packaging, role) pair. eventtimeline's eventType
    // is checked below for both versions.
    if (version == MsfVersion::k02 && track.packaging == "loc" && track.role.has_value()) {
        const std::string& role = *track.role;
        const auto need = [&](bool present, const char* field) {
            if (!present) {
                throw std::runtime_error(std::string("MSF-02 catalog requires ") + field + " for loc " + role + " tracks" + where);
            }
        };
        if (role == "video" || role == "audio" || role == "audiodescription" || role == "signlanguage") {
            need(track.codec.has_value(), "codec");
        }
        if (role == "video" || role == "audio") {
            need(track.bitrate.has_value(), "bitrate");
        }
        if (role == "video" || role == "signlanguage") {
            need(track.framerate.has_value(), "framerate");
        }
        if (role == "audio" || role == "audiodescription") {
            need(track.samplerate.has_value(), "samplerate");
            need(track.channel_config.has_value(), "channelConfig");
        }
        if (role == "audiodescription") {
            need(track.lang.has_value(), "lang");
        }
    }
    // Section 5.2.22: bitrate MUST be specified for audio and video tracks.
    if (is_media_role(track) && !track.bitrate.has_value()) {
        throw std::runtime_error("MSF catalog requires bitrate for audio and video tracks" + where);
    }
    // Section 5.2.5: eventType is required for, and restricted to, eventtimeline.
    if (track.packaging == "eventtimeline" && !track.event_type.has_value()) {
        throw std::runtime_error("MSF catalog requires eventType for eventtimeline packaging" + where);
    }
    if (track.packaging != "eventtimeline" && track.event_type.has_value()) {
        throw std::runtime_error("MSF catalog forbids eventType outside eventtimeline packaging" + where);
    }
    // Section 5.2.35: trackDuration MUST NOT be included when isLive is true.
    if (track.is_live && track.track_duration_ms.has_value()) {
        throw std::runtime_error("MSF catalog forbids trackDuration on a live track" + where);
    }
    // Section 5.2.28 and 5.2.29: both MUST accompany an audio codec.
    if (track.role.has_value() && *track.role == "audio") {
        if (!track.samplerate.has_value() || !track.channel_config.has_value()) {
            throw std::runtime_error("MSF catalog requires samplerate and channelConfig for audio" + where);
        }
    }
    // Sections 5.2.8 and 5.2.9: targetLatency MUST NOT be present if buffers is.
    if (track.target_latency_ms.has_value() && track.buffers.has_value()) {
        throw std::runtime_error("MSF catalog forbids both targetLatency and buffers" + where);
    }
    // Section 5: custom field names MUST NOT collide with spec field names.
    static const std::set<std::string> kSpecFieldNames01 = {
        "name", "namespace", "packaging", "locmafVersion", "eventType", "role", "isLive",
        "targetLatency", "buffers", "label", "renderGroup", "altGroup",
        "initRef", "depends", "codec", "mimeType", "framerate", "timescale",
        "bitrate", "avgBitrate", "maxGopDuration", "maxGroupDuration", "width",
        "height", "samplerate", "channelConfig", "lang", "trackDuration",
        "maxGrpSapStartingType", "maxObjSapStartingType", "temporalId",
        "spatialId", "displayWidth", "displayHeight", "parentName",
        "parentNamespace", "template", "authInfo", "accessibility",
        "encryptionScheme", "cipherSuite", "keyId", "trackBaseKey",
        "connectionUri", "token", "contentProtectionRefIDs",
    };
    // Names MSF-02 adds or renames; reserved against custom fields only under draft-02, so a
    // "1" catalog keeps accepting them as producer-defined names.
    static const std::set<std::string> kSpecFieldNamesAdded02 = {
        "packagingMetadata", "accessibleWindowTime", "keyframeSpacing", "connectionURI",
    };
    const auto is_spec_field = [&](const std::string& key) {
        return kSpecFieldNames01.count(key) != 0 ||
               (version == MsfVersion::k02 && kSpecFieldNamesAdded02.count(key) != 0);
    };
    for (const auto& [key, value] : track.custom_fields) {
        if (is_spec_field(key)) {
            throw std::runtime_error("MSF catalog custom field \"" + key +
                                     "\" collides with a spec field name" + where);
        }
        if (value.empty()) {
            throw std::runtime_error("MSF catalog custom field \"" + key +
                                     "\" has an empty raw JSON value" + where);
        }
    }

    // Section 5.4.1: '%' MUST NOT appear in a catalog field value except as
    // part of a well-formed variable reference. Not applied to
    // MsfUrlEntry::url (la_url/cert_url) or custom_fields; see the function
    // comment above validate_no_stray_percent.
    validate_no_stray_percent(track.name, "name", where);
    validate_no_stray_percent(track.packaging, "packaging", where);
    validate_optional_no_stray_percent(track.name_space, "namespace", where);
    validate_optional_no_stray_percent(track.role, "role", where);
    validate_optional_no_stray_percent(track.label, "label", where);
    validate_optional_no_stray_percent(track.init_ref, "initRef", where);
    validate_optional_no_stray_percent(track.codec, "codec", where);
    validate_optional_no_stray_percent(track.mime_type, "mimeType", where);
    validate_optional_no_stray_percent(track.channel_config, "channelConfig", where);
    validate_optional_no_stray_percent(track.lang, "lang", where);
    validate_optional_no_stray_percent(track.event_type, "eventType", where);
    for (const auto& dependency : track.depends) {
        validate_no_stray_percent(dependency, "depends", where);
    }
    for (const auto& ref : track.content_protection_ref_ids) {
        validate_no_stray_percent(ref, "contentProtectionRefIDs", where);
    }
}

// Catalog-wide invariants that cannot be checked from a single track.
void validate_catalog(const MsfCatalog& catalog) {
    const auto parsed_version = msf_version_from_string(catalog.version);
    if (!parsed_version.has_value()) {
        throw std::runtime_error("MSF catalog has unknown version \"" + catalog.version + "\"");
    }
    const MsfVersion version = *parsed_version;
    // Section 5.3: a delta update MUST include at least one operation and
    // MUST NOT carry tracks. Only "add" and "remove" are emitted by this
    // implementation.
    if (!catalog.delta_update.empty()) {
        if (!catalog.tracks.empty()) {
            throw std::runtime_error("MSF delta catalog must not carry a tracks array");
        }
        if (version == MsfVersion::k02) {
            // Section 5.3: a delta carries deltaUpdate and generatedAt, and no other root field.
            if (!catalog.generated_at_ms.has_value()) {
                throw std::runtime_error("MSF-02 delta catalog requires generatedAt");
            }
            if (catalog.is_complete.has_value() || !catalog.content_protections.empty() ||
                !catalog.publish_tracks.empty() || !catalog.init_data_list.empty()) {
                throw std::runtime_error("MSF-02 delta catalog must not carry root fields other than generatedAt");
            }
        }
        for (const auto& op : catalog.delta_update) {
            const bool update_op = op.op == "update";
            if (op.op != "add" && op.op != "remove" && !(update_op && version == MsfVersion::k02)) {
                throw std::runtime_error("MSF delta catalog has unsupported operation \"" + op.op + "\"");
            }
            if (update_op) {
                if (op.updates.empty() || !op.tracks.empty()) {
                    throw std::runtime_error("MSF delta update operation must carry update entries only");
                }
                for (const auto& update : op.updates) {
                    const std::string where = " (update of track \"" + update.parent_name + "\")";
                    if (update.parent_name.empty()) {
                        throw std::runtime_error("MSF delta update entry requires parentName");
                    }
                    validate_no_stray_percent(update.parent_name, "parentName", where);
                    if (update.parent_namespace.has_value()) {
                        validate_namespace_string(*update.parent_namespace, "parentNamespace", where);
                        validate_no_stray_percent(*update.parent_namespace, "parentNamespace", where);
                    }
                    if (update.overrides.empty()) {
                        throw std::runtime_error("MSF delta update entry overrides nothing" + where);
                    }
                    for (const auto& [key, value] : update.overrides) {
                        if (key.empty() || value.empty() || key == "name" || key == "namespace") {
                            throw std::runtime_error("MSF delta update entry has an invalid override \"" + key + "\"" + where);
                        }
                    }
                }
                continue;
            }
            if (op.tracks.empty() || !op.updates.empty()) {
                throw std::runtime_error("MSF delta operation \"" + op.op + "\" has no tracks");
            }
            if (op.op == "remove") {
                // write_track (via validate_track) never runs for a "remove"
                // entry -- section 5.1.6 narrows it to just name/namespace --
                // so the 5.4.1 percent rule must be applied here explicitly,
                // the same way it is applied to every other emitted string.
                for (const auto& track : op.tracks) {
                    const std::string where = " (track \"" + track.name + "\")";
                    validate_no_stray_percent(track.name, "name", where);
                    validate_optional_no_stray_percent(track.name_space, "namespace", where);
                }
            }
        }
        return;
    }

    // Section 5.4.1: the percent rule also reaches catalog-root fields, which
    // validate_track never sees. These use a suffix that names the entry
    // (refID / initDataList id) rather than a track name, which does not
    // apply at catalog scope.
    validate_no_stray_percent(catalog.version, "version", "");

    std::set<std::string> init_ids;
    for (const auto& entry : catalog.init_data_list) {
        if (!init_ids.insert(entry.id).second) {
            throw std::runtime_error("MSF catalog has a duplicate initDataList id \"" + entry.id + "\"");
        }
        const std::string init_where = " (initDataList entry \"" + entry.id + "\")";
        validate_no_stray_percent(entry.id, "id", init_where);
        validate_no_stray_percent(entry.type, "type", init_where);
        // Section 5.1.7: "inline" in MSF-01; MSF-02 adds the two property types, whose data is the
        // property type in hex notation (the plain "0x" form is used here).
        const bool property_type = entry.type == "track-property" || entry.type == "object-property";
        if (entry.type != "inline" && !(property_type && version == MsfVersion::k02)) {
            throw std::runtime_error("MSF catalog initDataList type \"" + entry.type + "\" is not defined by this catalog version" +
                                     init_where);
        }
        if (property_type) {
            const bool hex_body = entry.data.size() > 2 && entry.data.rfind("0x", 0) == 0 &&
                std::all_of(entry.data.begin() + 2, entry.data.end(), [](unsigned char c) { return std::isxdigit(c) != 0; });
            if (!hex_body) {
                throw std::runtime_error("MSF catalog initDataList data \"" + entry.data +
                                         "\" is not a property type in hex notation" + init_where);
            }
        }
        // entry.data is Base64-encoded initialization data (see the doc
        // comment on MsfInitData::data and attach_init_data's parameter
        // name); Base64's alphabet excludes '%', so a percent check here
        // would be unreachable code.
    }

    std::set<std::string> protection_ids;
    for (const auto& cp : catalog.content_protections) {
        if (!protection_ids.insert(cp.ref_id).second) {
            throw std::runtime_error("CMSF catalog has a duplicate contentProtections refID \"" +
                                     cp.ref_id + "\"");
        }
        const std::string cp_where = " (contentProtections entry \"" + cp.ref_id + "\")";
        validate_no_stray_percent(cp.ref_id, "refID", cp_where);
        // Section 4.1.1.3 defines exactly two schemes.
        if (cp.scheme != "cenc" && cp.scheme != "cbcs") {
            throw std::runtime_error("CMSF contentProtections scheme must be cenc or cbcs, got \"" +
                                     cp.scheme + "\"");
        }
        // Section 4.1.1.2 makes defaultKID required.
        if (cp.default_kids.empty()) {
            throw std::runtime_error("CMSF contentProtections entry \"" + cp.ref_id +
                                     "\" has no defaultKID");
        }
        for (const auto& kid : cp.default_kids) {
            if (!is_uuid_string(kid)) {
                throw std::runtime_error("CMSF defaultKID \"" + kid + "\" is not a UUID string");
            }
        }
        if (!is_uuid_string(cp.system_id)) {
            throw std::runtime_error("CMSF systemID \"" + cp.system_id + "\" is not a UUID string");
        }
        validate_optional_no_stray_percent(cp.robustness, "robustness", cp_where);
        // MsfUrlEntry::url is exempt from the percent rule (see
        // validate_no_stray_percent's comment); ::type is not a URL -- it
        // holds values like "widevine" -- so it does not inherit that
        // exemption merely by sharing the struct.
        if (cp.la_url.has_value()) {
            validate_optional_no_stray_percent(cp.la_url->type, "laURL.type", cp_where);
        }
        if (cp.cert_url.has_value()) {
            validate_optional_no_stray_percent(cp.cert_url->type, "certURL.type", cp_where);
        }
        // cp.pssh_base64 is Base64 (see MsfContentProtection::pssh_base64's
        // doc comment); Base64's alphabet excludes '%', so a percent check
        // here would be unreachable code.
    }

    // Section 5.2.3: track names MUST be unique per namespace.
    // Both tracks and publishTracks must be checked together for uniqueness.
    std::set<std::pair<std::string, std::string>> seen;

    for (const auto& track : catalog.tracks) {
        const std::string ns = track.name_space.value_or(std::string{});
        if (!seen.insert({ns, track.name}).second) {
            throw std::runtime_error("MSF catalog has a duplicate track name \"" + track.name +
                                     "\" within one namespace");
        }
        // Section 5.2.13: initRef points at an id in the initDataList.
        if (track.init_ref.has_value() && init_ids.count(*track.init_ref) == 0) {
            throw std::runtime_error("MSF catalog initRef \"" + *track.init_ref +
                                     "\" has no matching initDataList entry (track \"" + track.name + "\")");
        }
        for (const auto& ref : track.content_protection_ref_ids) {
            if (protection_ids.count(ref) == 0) {
                throw std::runtime_error("CMSF contentProtectionRefID \"" + ref +
                                         "\" has no matching contentProtections entry (track \"" +
                                         track.name + "\")");
            }
        }
    }

    // MSF-02 section 5.2.15: a depends name resolves to exactly one OTHER track and a renderGroup to at least
    // one other track; an entry that does not resolve makes the catalog invalid. `tracks` entries resolve
    // against `tracks`; publishTracks entries against both lists.
    if (version == MsfVersion::k02) {
        const auto check_depends = [&](const MsfTrack& track,
                                       const std::vector<const std::vector<MsfTrack>*>& pools) {
            for (const auto& dependency : track.depends) {
                std::size_t matches = 0;
                for (const auto* pool : pools) {
                    for (const auto& other : *pool) {
                        if (&other != &track && other.name == dependency) {
                            ++matches;
                        }
                    }
                }
                if (matches != 1) {
                    throw std::runtime_error("MSF catalog depends entry \"" + dependency + "\" resolves to " +
                                             std::to_string(matches) + " tracks, not exactly one other track (track \"" +
                                             track.name + "\")");
                }
            }
            for (const auto group : track.depends_render_groups) {
                bool found = false;
                for (const auto* pool : pools) {
                    for (const auto& other : *pool) {
                        found = found || (&other != &track && other.render_group == group);
                    }
                }
                if (!found) {
                    throw std::runtime_error("MSF catalog depends renderGroup " + std::to_string(group) +
                                             " resolves to no other track (track \"" + track.name + "\")");
                }
            }
        };
        for (const auto& track : catalog.tracks) {
            check_depends(track, {&catalog.tracks});
        }
        for (const auto& track : catalog.publish_tracks) {
            check_depends(track, {&catalog.tracks, &catalog.publish_tracks});
        }
    }

    // Section 5.1.5: publishTracks follow the same structure as tracks.
    for (const auto& track : catalog.publish_tracks) {
        const std::string ns = track.name_space.value_or(std::string{});
        if (!seen.insert({ns, track.name}).second) {
            throw std::runtime_error("MSF catalog has a duplicate track name \"" + track.name +
                                     "\" within one namespace");
        }
        // Section 5.2.13: initRef points at an id in the initDataList.
        if (track.init_ref.has_value() && init_ids.count(*track.init_ref) == 0) {
            throw std::runtime_error("MSF catalog initRef \"" + *track.init_ref +
                                     "\" has no matching initDataList entry (track \"" + track.name + "\")");
        }
        for (const auto& ref : track.content_protection_ref_ids) {
            if (protection_ids.count(ref) == 0) {
                throw std::runtime_error("CMSF contentProtectionRefID \"" + ref +
                                         "\" has no matching contentProtections entry (track \"" +
                                         track.name + "\")");
            }
        }
    }
}

void write_track(std::ostringstream& out, const MsfTrack& track, MsfVersion version) {
    validate_track(track, version);

    out << '{';
    JsonSeq seq(out);

    write_string(out, seq, "name", track.name);
    if (track.name_space.has_value()) {
        write_string(out, seq, "namespace", *track.name_space);
    }
    write_string(out, seq, "packaging", track.packaging);
    if (track.packaging_metadata.has_value()) {
        write_string(out, seq, "packagingMetadata", *track.packaging_metadata);
    }
    if (track.locmaf_version.has_value()) {
        write_string(out, seq, "locmafVersion", *track.locmaf_version);
    }
    if (track.event_type.has_value()) {
        write_string(out, seq, "eventType", *track.event_type);
    }
    if (track.role.has_value()) {
        write_string(out, seq, "role", *track.role);
    }
    write_bool(out, seq, "isLive", track.is_live);
    if (track.target_latency_ms.has_value()) {
        write_uint(out, seq, "targetLatency", *track.target_latency_ms);
    }
    if (track.buffers.has_value()) {
        seq.separate();
        out << "\"buffers\":{";
        JsonSeq buf(out);
        if (track.buffers->target_ms.has_value()) {
            write_uint(out, buf, "target", *track.buffers->target_ms);
        }
        if (track.buffers->min_ms.has_value()) {
            write_uint(out, buf, "min", *track.buffers->min_ms);
        }
        if (track.buffers->max_ms.has_value()) {
            write_uint(out, buf, "max", *track.buffers->max_ms);
        }
        out << '}';
    }
    if (track.label.has_value()) {
        write_string(out, seq, "label", *track.label);
    }
    if (track.render_group.has_value()) {
        write_uint(out, seq, "renderGroup", *track.render_group);
    }
    if (track.alt_group.has_value()) {
        write_uint(out, seq, "altGroup", *track.alt_group);
    }
    if (track.init_ref.has_value()) {
        write_string(out, seq, "initRef", *track.init_ref);
    }
    if (!track.depends.empty() || !track.depends_render_groups.empty()) {
        // MSF-02 section 5.2.15: entries are track names (strings) or renderGroups (numbers).
        seq.separate();
        out << "\"depends\":[";
        JsonSeq entries(out);
        for (const auto& name : track.depends) {
            entries.separate();
            out << '"' << json_escape(name) << '"';
        }
        for (const auto group : track.depends_render_groups) {
            entries.separate();
            out << group;
        }
        out << ']';
    }
    if (track.codec.has_value()) {
        write_string(out, seq, "codec", *track.codec);
    }
    if (track.mime_type.has_value()) {
        write_string(out, seq, "mimeType", *track.mime_type);
    }
    if (track.framerate.has_value()) {
        write_raw(out, seq, "framerate", json_number(*track.framerate));
    }
    if (track.timescale.has_value()) {
        write_uint(out, seq, "timescale", *track.timescale);
    }
    if (track.bitrate.has_value()) {
        write_uint(out, seq, "bitrate", *track.bitrate);
    }
    if (track.avg_bitrate.has_value()) {
        write_uint(out, seq, "avgBitrate", *track.avg_bitrate);
    }
    if (track.max_gop_duration_ms.has_value()) {
        write_uint(out, seq, "maxGopDuration", *track.max_gop_duration_ms);
    }
    if (track.max_group_duration_ms.has_value()) {
        write_uint(out, seq, "maxGroupDuration", *track.max_group_duration_ms);
    }
    if (track.width.has_value()) {
        write_uint(out, seq, "width", *track.width);
    }
    if (track.height.has_value()) {
        write_uint(out, seq, "height", *track.height);
    }
    if (track.samplerate.has_value()) {
        write_uint(out, seq, "samplerate", *track.samplerate);
    }
    if (track.channel_config.has_value()) {
        write_string(out, seq, "channelConfig", *track.channel_config);
    }
    if (track.lang.has_value()) {
        write_string(out, seq, "lang", *track.lang);
    }
    if (track.track_duration_ms.has_value()) {
        write_uint(out, seq, "trackDuration", *track.track_duration_ms);
    }
    if (track.accessible_window_time_ms.has_value()) {
        write_uint(out, seq, "accessibleWindowTime", *track.accessible_window_time_ms);
    }
    if (track.keyframe_spacing.has_value()) {
        write_uint(out, seq, "keyframeSpacing", *track.keyframe_spacing);
    }
    if (track.connection_uri.has_value()) {
        write_string(out, seq, "connectionURI", *track.connection_uri);
    }
    if (track.max_grp_sap_starting_type.has_value()) {
        write_uint(out, seq, "maxGrpSapStartingType", *track.max_grp_sap_starting_type);
    }
    if (track.max_obj_sap_starting_type.has_value()) {
        write_uint(out, seq, "maxObjSapStartingType", *track.max_obj_sap_starting_type);
    }
    // Section 5: producer-defined fields, emitted last. Values are raw JSON.
    for (const auto& [key, value] : track.custom_fields) {
        write_raw(out, seq, key, value);
    }

    if (!track.content_protection_ref_ids.empty()) {
        write_string_array(out, seq, "contentProtectionRefIDs", track.content_protection_ref_ids);
    }

    out << '}';
}

void write_track_array(std::ostringstream& out,
                       JsonSeq& seq,
                       std::string_view key,
                       const std::vector<MsfTrack>& tracks,
                       MsfVersion version) {
    seq.separate();
    out << '"' << json_escape(key) << "\":[";
    JsonSeq inner(out);
    for (const auto& track : tracks) {
        inner.separate();
        write_track(out, track, version);
    }
    out << ']';
}

}  // namespace

std::string serialize_catalog(const MsfCatalog& catalog) {
    validate_catalog(catalog);
    const MsfVersion version = *msf_version_from_string(catalog.version);

    const bool is_delta = !catalog.delta_update.empty();

    std::ostringstream out;
    out << '{';
    JsonSeq seq(out);

    // Section 5.3: a delta update MUST NOT contain a Tracks field or an MSF
    // version field.
    if (!is_delta) {
        write_string(out, seq, "version", catalog.version);
    }
    if (catalog.generated_at_ms.has_value()) {
        write_uint(out, seq, "generatedAt", *catalog.generated_at_ms);
    }
    if (catalog.is_complete.has_value() && *catalog.is_complete) {
        write_bool(out, seq, "isComplete", true);
    }

    // CMSF 4.1: contentProtections lives at the catalog root, between
    // isComplete and tracks, matching the CMSF examples in sections 5.2/5.3.
    // Skipped for a delta catalog, alongside tracks (MSF section 5.3).
    if (!is_delta && !catalog.content_protections.empty()) {
        seq.separate();
        out << "\"contentProtections\":[";
        JsonSeq cps(out);
        for (const auto& cp : catalog.content_protections) {
            cps.separate();
            out << '{';
            JsonSeq cp_seq(out);
            write_string(out, cp_seq, "refID", cp.ref_id);
            write_string_array(out, cp_seq, "defaultKID", cp.default_kids);
            write_string(out, cp_seq, "scheme", cp.scheme);
            cp_seq.separate();
            out << "\"drmSystem\":{";
            JsonSeq ds(out);
            write_string(out, ds, "systemID", cp.system_id);
            const auto write_url = [&](std::string_view key, const std::optional<MsfUrlEntry>& entry) {
                if (!entry.has_value()) {
                    return;
                }
                ds.separate();
                out << '"' << json_escape(key) << "\":{\"url\":\"" << json_escape(entry->url) << '"';
                if (entry->type.has_value()) {
                    out << ",\"type\":\"" << json_escape(*entry->type) << '"';
                }
                out << '}';
            };
            write_url("laURL", cp.la_url);
            write_url("certURL", cp.cert_url);
            if (cp.pssh_base64.has_value()) {
                write_string(out, ds, "pssh", *cp.pssh_base64);
            }
            if (cp.robustness.has_value()) {
                write_string(out, ds, "robustness", *cp.robustness);
            }
            out << '}';
            out << '}';
        }
        out << ']';
    }

    if (is_delta) {
        seq.separate();
        out << "\"deltaUpdate\":[";
        JsonSeq ops(out);
        for (const auto& op : catalog.delta_update) {
            ops.separate();
            out << "{\"op\":\"" << json_escape(op.op) << "\",\"tracks\":[";
            JsonSeq op_tracks(out);
            for (const auto& update : op.updates) {
                op_tracks.separate();
                out << "{\"parentName\":\"" << json_escape(update.parent_name) << '"';
                if (update.parent_namespace.has_value()) {
                    out << ",\"parentNamespace\":\"" << json_escape(*update.parent_namespace) << '"';
                }
                for (const auto& [key, value] : update.overrides) {
                    out << ",\"" << json_escape(key) << "\":" << value;
                }
                out << '}';
            }
            for (const auto& track : op.tracks) {
                op_tracks.separate();
                if (op.op == "remove") {
                    // Section 5.1.6: a remove entry MUST include the track
                    // name, MAY include the namespace, and MUST NOT hold any
                    // other field. The differ builds remove operations from
                    // the previously published tracks, which are complete, so
                    // narrowing to name and namespace HERE is deliberate and
                    // required -- it is not a lossy accident. Validating the
                    // input instead would reject the differ's own output.
                    out << "{\"name\":\"" << json_escape(track.name) << '"';
                    if (track.name_space.has_value()) {
                        out << ",\"namespace\":\"" << json_escape(*track.name_space) << '"';
                    }
                    out << '}';
                } else {
                    write_track(out, track, version);
                }
            }
            out << "]}";
        }
        out << ']';
    } else {
        write_track_array(out, seq, "tracks", catalog.tracks, version);
    }

    if (!is_delta && !catalog.publish_tracks.empty()) {
        write_track_array(out, seq, "publishTracks", catalog.publish_tracks, version);
    }

    // Section 5.1.7: initDataList MUST be located after the tracks array.
    if (!is_delta && !catalog.init_data_list.empty()) {
        seq.separate();
        out << "\"initDataList\":[";
        JsonSeq inner(out);
        for (const auto& entry : catalog.init_data_list) {
            inner.separate();
            out << '{';
            JsonSeq entry_seq(out);
            write_string(out, entry_seq, "id", entry.id);
            write_string(out, entry_seq, "type", entry.type);
            write_string(out, entry_seq, "data", entry.data);
            out << '}';
        }
        out << ']';
    }

    out << '}';
    return out.str();
}

namespace {

constexpr std::uint64_t kDefaultVideoBitrate = 2000000;
constexpr std::uint64_t kDefaultAudioBitrate = 128000;

std::uint64_t codec_class_default(const TrackDescription& track) {
    return track.handler_type == "soun" ? kDefaultAudioBitrate : kDefaultVideoBitrate;
}

}  // namespace

namespace {

// resolve_bitrate's codec-class-default rung keeps the catalog conformant
// (MSF 5.2.22 requires bitrate) when no btrt box and no measurement is
// available, but the resulting figure is fabricated. Warn the operator so
// the estimate is visible rather than silently published as fact.
void warn_if_bitrate_estimated(const TrackDescription& track,
                               std::optional<std::uint64_t> configured,
                               std::uint64_t computed,
                               std::uint64_t resolved) {
    if (bitrate_is_estimated(track, configured, computed)) {
        std::cerr << "[msf-catalog] warning: track \"" << track.track_name
                  << "\" has no btrt and no configured bitrate; advertising estimated "
                  << resolved << " bps" << std::endl;
    }
}

}  // namespace

std::uint64_t resolve_bitrate(const TrackDescription& track,
                              std::optional<std::uint64_t> configured,
                              std::uint64_t computed) {
    if (track.max_bitrate != 0) {
        return track.max_bitrate;
    }
    if (configured.has_value() && *configured != 0) {
        return *configured;
    }
    if (computed != 0) {
        return computed;
    }
    return codec_class_default(track);
}

bool bitrate_is_estimated(const TrackDescription& track,
                          std::optional<std::uint64_t> configured,
                          std::uint64_t computed) {
    return track.max_bitrate == 0 && !(configured.has_value() && *configured != 0) && computed == 0;
}

void collapse_depends_to_render_groups(MsfCatalog& catalog) {
    for (auto& timeline : catalog.tracks) {
        if (timeline.packaging != "mediatimeline" || timeline.depends.empty()) {
            continue;
        }
        std::map<std::uint32_t, std::vector<std::string>> members_by_group;
        for (const auto& track : catalog.tracks) {
            if (&track != &timeline && track.render_group.has_value()) {
                members_by_group[*track.render_group].push_back(track.name);
            }
        }
        for (const auto& [group, members] : members_by_group) {
            const bool covered = std::all_of(members.begin(), members.end(), [&](const std::string& name) {
                return std::find(timeline.depends.begin(), timeline.depends.end(), name) != timeline.depends.end();
            });
            if (!covered) {
                continue;
            }
            std::erase_if(timeline.depends, [&](const std::string& name) {
                return std::find(members.begin(), members.end(), name) != members.end();
            });
            if (std::find(timeline.depends_render_groups.begin(), timeline.depends_render_groups.end(), group) ==
                timeline.depends_render_groups.end()) {
                timeline.depends_render_groups.push_back(group);
            }
        }
    }
}

double resolve_framerate(const TrackDescription& track) {
    return track.frame_rate > 0.0 ? track.frame_rate : 30.0;
}

bool framerate_is_estimated(const TrackDescription& track) {
    return track.handler_type == "vide" && !(track.frame_rate > 0.0);
}

MsfTrack make_msf_track(const TrackDescription& track,
                        bool is_live,
                        std::optional<std::uint64_t> configured_bitrate,
                        std::uint64_t computed_bitrate,
                        MsfVersion msf_version) {
    MsfTrack out;
    out.name = track.track_name;
    out.packaging = track.packaging;
    if (track.packaging == "locmaf") {
        if (track.locmaf_version == LocmafVersion::k04) {
            out.packaging_metadata = "version=0.4";
        } else {
            out.locmaf_version = "0.3";
        }
    }
    out.is_live = is_live;

    if (track.handler_type == "vide") {
        out.role = "video";
    } else if (track.handler_type == "soun") {
        out.role = "audio";
    } else if (track.packaging == "mediatimeline") {
        out.role = "mediatimeline";
    } else if (track.packaging == "eventtimeline") {
        out.role = "eventtimeline";
    }

    if (!track.codec.empty()) {
        out.codec = track.codec;
    }
    if (!track.mime_type.empty()) {
        out.mime_type = track.mime_type;
    }
    if (!track.event_type.empty()) {
        out.event_type = track.event_type;
    }
    if (!track.depends.empty()) {
        out.depends = track.depends;
    }
    if (!track.language.empty()) {
        out.lang = track.language;
    }
    if (track.timescale != 0) {
        out.timescale = track.timescale;
    }
    // Section 5.2.35 forbids trackDuration on a live track.
    if (!is_live && track.duration_ms != 0) {
        out.track_duration_ms = track.duration_ms;
    }

    if (track.handler_type == "vide") {
        out.render_group = 1;
        // Sections 5.2.26/5.2.27: width/height are optional ("SHOULD accompany
        // tracks which have a visual representation"), so 0 (unknown, e.g. an
        // av01/vp09 sample entry extract_tracks does not yet decode dimensions
        // for) must be omitted rather than published as a literal 0x0. This is
        // deliberately asymmetric with samplerate/channelConfig below, which
        // validate_track makes MUST-present for audio and so must stay
        // unconditional even when the value is unknown.
        if (track.width != 0) {
            out.width = track.width;
        }
        if (track.height != 0) {
            out.height = track.height;
        }
        if (track.frame_rate > 0.0) {
            out.framerate = track.frame_rate;
        } else if (msf_version == MsfVersion::k02 && track.packaging == "loc") {
            // MSF-02 Table 6 requires framerate for loc video.
            out.framerate = resolve_framerate(track);
            std::cerr << "[msf-catalog] warning: track \"" << track.track_name
                      << "\" has no measured frame rate; advertising estimated "
                      << *out.framerate << " fps" << std::endl;
        }
        const std::uint64_t bitrate = resolve_bitrate(track, configured_bitrate, computed_bitrate);
        out.bitrate = bitrate;
        warn_if_bitrate_estimated(track, configured_bitrate, computed_bitrate, bitrate);
    } else if (track.handler_type == "soun") {
        out.render_group = 1;
        out.samplerate = track.sample_rate;
        out.channel_config = std::to_string(track.channel_count);
        const std::uint64_t bitrate = resolve_bitrate(track, configured_bitrate, computed_bitrate);
        out.bitrate = bitrate;
        warn_if_bitrate_estimated(track, configured_bitrate, computed_bitrate, bitrate);
    }

    if (track.avg_bitrate != 0) {
        out.avg_bitrate = track.avg_bitrate;
    }

    return out;
}

void attach_init_data(MsfCatalog& catalog, MsfTrack& track, std::string_view track_name, std::string base64_data) {
    std::string init_id(track_name);
    init_id += "-init";
    track.init_ref = init_id;
    catalog.init_data_list.push_back(MsfInitData{
        .id = std::move(init_id),
        .type = "inline",
        .data = std::move(base64_data),
    });
}

void attach_loc_init_data(MsfCatalog& catalog, MsfTrack& track, std::string_view track_name,
                          std::string base64_config, bool video) {
    if (base64_config.empty()) {
        return;
    }
    if (msf_version_from_string(catalog.version) != MsfVersion::k02) {
        attach_init_data(catalog, track, track_name, std::move(base64_config));
        return;
    }
    std::string init_id(track_name);
    init_id += "-init";
    track.init_ref = init_id;
    catalog.init_data_list.push_back(MsfInitData{
        .id = std::move(init_id),
        .type = "track-property",
        .data = video ? "0x0D" : "0x0F",
    });
}

void attach_content_protection(MsfCatalog& catalog,
                               MsfTrack& track,
                               const CencTrackProtection& protection,
                               const std::vector<CencSystem>& systems) {
    for (const auto& system : systems) {
        // Reuse an existing entry for the same system and scheme so two tracks
        // sharing a KID share entries, per CMSF 4.1.1's no-duplication rule.
        auto existing = std::find_if(
            catalog.content_protections.begin(), catalog.content_protections.end(),
            [&](const MsfContentProtection& cp) {
                return cp.system_id == system.system_id && cp.scheme == protection.scheme;
            });

        if (existing == catalog.content_protections.end()) {
            MsfContentProtection cp;
            cp.ref_id = std::to_string(catalog.content_protections.size() + 1);
            cp.default_kids = {protection.default_kid};
            cp.scheme = protection.scheme;
            cp.system_id = system.system_id;
            if (!system.pssh_base64.empty()) {
                cp.pssh_base64 = system.pssh_base64;
            }
            catalog.content_protections.push_back(std::move(cp));
            existing = std::prev(catalog.content_protections.end());
        } else if (std::find(existing->default_kids.begin(), existing->default_kids.end(),
                             protection.default_kid) == existing->default_kids.end()) {
            existing->default_kids.push_back(protection.default_kid);
        }

        if (std::find(track.content_protection_ref_ids.begin(),
                      track.content_protection_ref_ids.end(),
                      existing->ref_id) == track.content_protection_ref_ids.end()) {
            track.content_protection_ref_ids.push_back(existing->ref_id);
        }
    }
}

std::optional<std::string> attach_protection_for_track(MsfCatalog& catalog,
                                                       MsfTrack& track,
                                                       const TrackDescription& description,
                                                       const std::vector<CencSystem>& pssh_systems) {
    if (!description.protection.has_value()) {
        return std::nullopt;
    }
    if (pssh_systems.empty()) {
        throw std::runtime_error(
            "track '" + description.track_name +
            "' is protected (CENC) but no pssh system was found in the "
            "initialization segment; refusing to publish a catalog with no "
            "contentProtections entry for encrypted content");
    }
    attach_content_protection(catalog, track, *description.protection, pssh_systems);
    return description.protection->scheme;
}

MsfCatalog make_end_broadcast_catalog(const MsfCatalog& current,
                                      EndBroadcastMode mode,
                                      const std::map<std::string, std::uint64_t>& track_durations_ms) {
    MsfCatalog out;
    out.version = current.version;

    if (mode == EndBroadcastMode::kTerminate) {
        // Section 11.3: signal isComplete TRUE with an empty Tracks field.
        // Section 5.1.3: isComplete MUST NOT be removed once added.
        out.is_complete = true;
        return out;
    }

    // kConvertToVod. Section 5.1.2: generatedAt SHOULD NOT be included when
    // isLive is false, so it is deliberately not copied.
    out.init_data_list = current.init_data_list;
    out.tracks.reserve(current.tracks.size());
    for (MsfTrack track : current.tracks) {
        track.is_live = false;
        const auto duration_it = track_durations_ms.find(track.name);
        if (duration_it != track_durations_ms.end()) {
            track.track_duration_ms = duration_it->second;
        }
        out.tracks.push_back(std::move(track));
    }
    // publishTracks carry subscriber-uploaded logs and metrics (MSF sections 9–10),
    // not media. They get is_live cleared but never receive trackDuration, because
    // Section 11.3 mandates duration only for the media Tracks field.
    for (MsfTrack track : current.publish_tracks) {
        track.is_live = false;
        out.publish_tracks.push_back(std::move(track));
    }
    return out;
}

namespace {

// Splits the top level of a JSON object produced by write_track into (key, raw value) pairs.
// Only handles this writer's output: strings with backslash escapes, nested arrays and objects.
std::vector<std::pair<std::string, std::string>> top_level_json_fields(const std::string& json) {
    std::vector<std::pair<std::string, std::string>> fields;
    std::size_t at = 1;  // after '{'
    const auto read_string = [&](std::size_t& cursor) {
        std::string text;
        ++cursor;  // opening quote
        while (cursor < json.size() && json[cursor] != '"') {
            if (json[cursor] == '\\' && cursor + 1 < json.size()) {
                text.push_back(json[cursor++]);
            }
            text.push_back(json[cursor++]);
        }
        ++cursor;  // closing quote
        return text;
    };
    while (at < json.size() && json[at] != '}') {
        if (json[at] == ',') {
            ++at;
            continue;
        }
        const std::string key = read_string(at);
        ++at;  // ':'
        const std::size_t start = at;
        int depth = 0;
        while (at < json.size()) {
            const char c = json[at];
            if (c == '"') {
                static_cast<void>(read_string(at));
                continue;
            }
            if (c == '[' || c == '{') {
                ++depth;
            } else if (c == ']' || c == '}') {
                if (depth == 0) {
                    break;
                }
                --depth;
            } else if (c == ',' && depth == 0) {
                break;
            }
            ++at;
        }
        fields.emplace_back(key, json.substr(start, at - start));
    }
    return fields;
}

// The attributes of `after` that differ from `before`, as update overrides. nullopt when
// a field present in `before` is absent from `after`, because an update can only override.
std::optional<std::vector<std::pair<std::string, std::string>>> update_overrides(
    const MsfTrack& before, const MsfTrack& after, MsfVersion version) {
    const auto serialize_track = [&](const MsfTrack& track) {
        std::ostringstream out;
        write_track(out, track, version);
        return top_level_json_fields(out.str());
    };
    const auto old_fields = serialize_track(before);
    const auto new_fields = serialize_track(after);
    std::map<std::string, std::string> old_by_key(old_fields.begin(), old_fields.end());
    std::map<std::string, std::string> new_by_key(new_fields.begin(), new_fields.end());
    for (const auto& [key, value] : old_by_key) {
        if (new_by_key.find(key) == new_by_key.end()) {
            return std::nullopt;
        }
    }
    std::vector<std::pair<std::string, std::string>> overrides;
    for (const auto& [key, value] : new_fields) {
        const auto previous = old_by_key.find(key);
        if (previous == old_by_key.end() || previous->second != value) {
            overrides.emplace_back(key, value);
        }
    }
    return overrides;
}

bool tracks_equal(const MsfTrack& a, const MsfTrack& b) {
    // Compare every field that serialize_catalog can emit. A field added to
    // MsfTrack without being added here would make a real change look like a
    // no-op, so keep this in step with write_track.
    return a.name == b.name && a.name_space == b.name_space && a.packaging == b.packaging &&
           a.locmaf_version == b.locmaf_version &&
           a.role == b.role && a.is_live == b.is_live && a.target_latency_ms == b.target_latency_ms &&
           a.label == b.label && a.render_group == b.render_group && a.alt_group == b.alt_group &&
           a.init_ref == b.init_ref && a.depends == b.depends && a.codec == b.codec &&
           a.mime_type == b.mime_type && a.framerate == b.framerate && a.timescale == b.timescale &&
           a.bitrate == b.bitrate && a.avg_bitrate == b.avg_bitrate &&
           a.max_gop_duration_ms == b.max_gop_duration_ms &&
           a.max_group_duration_ms == b.max_group_duration_ms && a.width == b.width &&
           a.height == b.height && a.samplerate == b.samplerate &&
           a.channel_config == b.channel_config && a.lang == b.lang &&
           a.track_duration_ms == b.track_duration_ms && a.event_type == b.event_type &&
           a.packaging_metadata == b.packaging_metadata && a.accessible_window_time_ms == b.accessible_window_time_ms &&
           a.keyframe_spacing == b.keyframe_spacing && a.connection_uri == b.connection_uri &&
           a.depends_render_groups == b.depends_render_groups &&
           a.max_grp_sap_starting_type == b.max_grp_sap_starting_type &&
           a.max_obj_sap_starting_type == b.max_obj_sap_starting_type &&
           a.custom_fields == b.custom_fields &&
           a.content_protection_ref_ids == b.content_protection_ref_ids &&
           ((!a.buffers.has_value() && !b.buffers.has_value()) ||
            (a.buffers.has_value() && b.buffers.has_value() &&
             a.buffers->target_ms == b.buffers->target_ms && a.buffers->min_ms == b.buffers->min_ms &&
             a.buffers->max_ms == b.buffers->max_ms));
}

// Compares every field serialize_catalog can emit for one contentProtections
// entry, mirroring tracks_equal's invariant so a change here cannot be
// silently mistaken for a no-op by CatalogPublisher::publish.
bool content_protections_equal(const MsfContentProtection& a, const MsfContentProtection& b) {
    const auto url_equal = [](const std::optional<MsfUrlEntry>& x, const std::optional<MsfUrlEntry>& y) {
        if (x.has_value() != y.has_value()) {
            return false;
        }
        if (!x.has_value()) {
            return true;
        }
        return x->url == y->url && x->type == y->type;
    };
    return a.ref_id == b.ref_id && a.default_kids == b.default_kids && a.scheme == b.scheme &&
           a.system_id == b.system_id && a.pssh_base64 == b.pssh_base64 &&
           a.robustness == b.robustness && url_equal(a.la_url, b.la_url) &&
           url_equal(a.cert_url, b.cert_url);
}

bool catalogs_equal(const MsfCatalog& a, const MsfCatalog& b) {
    if (a.version != b.version || a.is_complete != b.is_complete ||
        a.tracks.size() != b.tracks.size() || a.publish_tracks.size() != b.publish_tracks.size() ||
        a.init_data_list.size() != b.init_data_list.size() ||
        a.content_protections.size() != b.content_protections.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.tracks.size(); ++i) {
        if (!tracks_equal(a.tracks[i], b.tracks[i])) {
            return false;
        }
    }
    for (std::size_t i = 0; i < a.publish_tracks.size(); ++i) {
        if (!tracks_equal(a.publish_tracks[i], b.publish_tracks[i])) {
            return false;
        }
    }
    for (std::size_t i = 0; i < a.init_data_list.size(); ++i) {
        if (a.init_data_list[i].id != b.init_data_list[i].id ||
            a.init_data_list[i].type != b.init_data_list[i].type ||
            a.init_data_list[i].data != b.init_data_list[i].data) {
            return false;
        }
    }
    for (std::size_t i = 0; i < a.content_protections.size(); ++i) {
        if (!content_protections_equal(a.content_protections[i], b.content_protections[i])) {
            return false;
        }
    }
    // generated_at_ms is deliberately excluded: a fresh timestamp on an
    // otherwise identical catalog is not a change worth republishing.
    return true;
}

}  // namespace

CatalogObject CatalogPublisher::emit_independent(const MsfCatalog& catalog) {
    // serialize_catalog can throw (validate_catalog, and per-track checks
    // inside write_track -- validate_catalog does not call validate_track).
    // Serialize into a local first and only touch the counters once it has
    // succeeded: assigning next_group_id_++ before serializing would leave
    // the counter advanced past a group whose object 0 was never actually
    // sent on a throw, and a later delta would land in that phantom group,
    // violating MSF section 5.
    std::string payload = serialize_catalog(catalog);
    if (next_group_id_ > kMaxGroupId) {
        throw std::runtime_error("MSF catalog exhausted group IDs");
    }

    CatalogObject object;
    object.group_id = next_group_id_++;
    object.object_id = 0;
    object.subgroup_id = 0;
    object.payload = std::move(payload);
    next_object_id_ = 1;
    deltas_in_group_ = 0;
    return object;
}

bool CatalogPublisher::ended() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ended_;
}

void CatalogPublisher::set_initial_group_id(std::uint64_t group_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    initial_group_id_ = group_id;
    // Once a catalog is out, next_group_id_ is the group deltas attach to and
    // the next independent catalog's group; only reset() may move it back.
    if (!last_.has_value()) next_group_id_ = group_id;
}

std::uint64_t CatalogPublisher::next_group_id() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return next_group_id_;
}

void CatalogPublisher::reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    last_.reset();
    next_group_id_ = initial_group_id_;
    next_object_id_ = 0;
    ended_ = false;
    deltas_in_group_ = 0;
}

std::vector<CatalogObject> CatalogPublisher::publish(const MsfCatalog& desired) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (ended_) {
        throw std::runtime_error("MSF catalog publish after end_broadcast");
    }
    if (!last_.has_value()) {
        std::vector<CatalogObject> out;
        out.push_back(emit_independent(desired));
        last_ = desired;
        return out;
    }
    if (catalogs_equal(*last_, desired)) {
        return {};
    }

    // Section 5.3's freeze rule and the differ below only reason about
    // `desired.tracks`; they never run `desired` through the catalog-wide
    // checks (duplicate names, dangling initRef, ...) the way the
    // full-independent path does via serialize_catalog. Validate explicitly
    // so a malformed `desired` still throws instead of silently producing a
    // delta from an invalid catalog.
    validate_catalog(desired);

    // Key tracks by the namespace and name tuple, which section 5.3 treats as
    // the identity of a track.
    const auto key_of = [](const MsfTrack& track) {
        return std::pair<std::string, std::string>(track.name_space.value_or(std::string{}), track.name);
    };
    std::map<std::pair<std::string, std::string>, const MsfTrack*> before;
    for (const auto& track : last_->tracks) {
        before.emplace(key_of(track), &track);
    }
    std::map<std::pair<std::string, std::string>, const MsfTrack*> after;
    for (const auto& track : desired.tracks) {
        after.emplace(key_of(track), &track);
    }

    const MsfVersion version = *msf_version_from_string(desired.version);
    std::vector<MsfTrack> added;
    std::vector<MsfTrack> removed;
    std::vector<MsfTrackUpdate> updated;
    for (const auto& [key, track] : after) {
        const auto it = before.find(key);
        if (it == before.end()) {
            added.push_back(*track);
        } else if (!tracks_equal(*it->second, *track)) {
            // MSF-01 section 5.3 freezes a track's attributes once its tuple is declared. MSF-02
            // adds the update operation, which can only override attributes and needs a
            // generatedAt on the delta. Anything else (a removed attribute, MSF-01, no
            // generatedAt) falls back to a full independent catalog: emitting nothing would
            // leave subscribers on stale attributes.
            std::optional<std::vector<std::pair<std::string, std::string>>> overrides;
            if (version == MsfVersion::k02 && desired.generated_at_ms.has_value()) {
                overrides = update_overrides(*it->second, *track, version);
            }
            if (!overrides.has_value() || overrides->empty()) {
                std::vector<CatalogObject> out;
                out.push_back(emit_independent(desired));
                last_ = desired;
                return out;
            }
            MsfTrackUpdate update;
            update.parent_name = track->name;
            update.parent_namespace = track->name_space;
            update.overrides = std::move(*overrides);
            updated.push_back(std::move(update));
        }
    }
    for (const auto& [key, track] : before) {
        if (after.find(key) == after.end()) {
            removed.push_back(*track);
        }
    }

    // Anything other than a pure add/remove of whole tracks, including a
    // change to initDataList or publishTracks, needs a full catalog. This
    // must be a full equality check, not just a size comparison: a same-size
    // initDataList or publishTracks whose *content* differs is exactly as
    // inexpressible as a delta, and if it coincides with a track add/remove
    // in the same publish() call, the "added/removed both empty" branch
    // below would not catch it -- the content change would be silently
    // dropped even though `last_` gets updated to reflect it.
    bool init_data_changed = last_->init_data_list.size() != desired.init_data_list.size();
    for (std::size_t i = 0; !init_data_changed && i < last_->init_data_list.size(); ++i) {
        const auto& a = last_->init_data_list[i];
        const auto& b = desired.init_data_list[i];
        init_data_changed = a.id != b.id || a.type != b.type || a.data != b.data;
    }
    bool publish_tracks_changed = last_->publish_tracks.size() != desired.publish_tracks.size();
    for (std::size_t i = 0; !publish_tracks_changed && i < last_->publish_tracks.size(); ++i) {
        publish_tracks_changed = !tracks_equal(last_->publish_tracks[i], desired.publish_tracks[i]);
    }
    // Same reasoning as init_data_changed/publish_tracks_changed above: a
    // same-size contentProtections whose content differs (e.g. a KID added to
    // an existing entry) is exactly as inexpressible as a delta, since
    // contentProtections is root-level and every delta operation carries only
    // tracks (MSF 5.1.6).
    bool content_protections_changed =
        last_->content_protections.size() != desired.content_protections.size();
    for (std::size_t i = 0; !content_protections_changed && i < last_->content_protections.size(); ++i) {
        content_protections_changed =
            !content_protections_equal(last_->content_protections[i], desired.content_protections[i]);
    }
    if ((added.empty() && removed.empty() && updated.empty()) || init_data_changed || publish_tracks_changed ||
        content_protections_changed || deltas_in_group_ >= max_deltas_per_group_) {
        std::vector<CatalogObject> out;
        out.push_back(emit_independent(desired));
        last_ = desired;
        return out;
    }

    MsfCatalog delta;
    // The version is not serialized for a delta (section 5.3) but selects its profile.
    delta.version = last_->version;
    if (version == MsfVersion::k02) {
        if (!desired.generated_at_ms.has_value()) {
            // Section 5.3 requires generatedAt on every delta, so a catalog without one needs a full catalog.
            std::vector<CatalogObject> out;
            out.push_back(emit_independent(desired));
            last_ = desired;
            return out;
        }
        delta.generated_at_ms = desired.generated_at_ms;
    }
    if (!added.empty()) {
        delta.delta_update.push_back(MsfDeltaOp{.op = "add", .tracks = std::move(added)});
    }
    if (!removed.empty()) {
        delta.delta_update.push_back(MsfDeltaOp{.op = "remove", .tracks = std::move(removed)});
    }
    if (!updated.empty()) {
        delta.delta_update.push_back(MsfDeltaOp{.op = "update", .tracks = {}, .updates = std::move(updated)});
    }

    // serialize_catalog can throw (write_track's per-track checks run for
    // "add" ops). Serialize into a local first: assigning next_object_id_++
    // before serializing would leave the counter advanced past an object
    // that was never actually sent on a throw, and the next successful delta
    // would then skip an object_id, violating MSF section 5's sequencing.
    std::string payload = serialize_catalog(delta);

    CatalogObject object;
    // Stay in the current group. next_group_id_ is at least 1 (and above
    // initial_group_id_) here: this branch is only reachable when last_ has
    // a value, which means emit_independent already ran and incremented it.
    // Do not hoist this expression above that guard.
    object.group_id = next_group_id_ - 1;
    object.object_id = next_object_id_++;
    object.subgroup_id = 0;
    object.payload = std::move(payload);

    last_ = desired;
    ++deltas_in_group_;
    return {object};
}

std::vector<CatalogObject> CatalogPublisher::force_independent() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (ended_) {
        throw std::runtime_error("MSF catalog force_independent after end_broadcast");
    }
    if (!last_.has_value()) {
        return {};
    }
    std::vector<CatalogObject> out;
    out.push_back(emit_independent(*last_));
    return out;
}

std::vector<CatalogObject> CatalogPublisher::end_broadcast(
    EndBroadcastMode mode,
    const std::map<std::string, std::uint64_t>& track_durations_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (ended_) {
        throw std::runtime_error("MSF catalog end_broadcast called twice");
    }
    const MsfCatalog base = last_.value_or(MsfCatalog{});
    const MsfCatalog final_catalog = make_end_broadcast_catalog(base, mode, track_durations_ms);
    std::vector<CatalogObject> out;
    out.push_back(emit_independent(final_catalog));
    last_ = final_catalog;
    ended_ = true;
    return out;
}

}  // namespace openmoq::publisher
