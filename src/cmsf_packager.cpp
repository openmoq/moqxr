#include "openmoq/publisher/cmsf_packager.h"
#include "openmoq/publisher/msf_timeline_builder.h"
#include "openmoq/publisher/cenc.h"
#include "openmoq/publisher/drm_config.h"
#include "openmoq/publisher/encoded_sample.h"
#include "openmoq/publisher/mp4_box.h"
#include "openmoq/publisher/msf_catalog.h"

#include <filesystem>
#include <fstream>
#include <algorithm>
#include <chrono>
#include <map>
#include <numeric>
#include <set>
#include <sstream>
#include <stdexcept>
#include <tuple>

namespace openmoq::publisher {

namespace {

constexpr char kBase64Alphabet[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string object_filename(const CmsfObject& object) {
    if (object.kind == CmsfObjectKind::kInitialization && object.track_name == "catalog") {
        return "catalog.json";
    }
    if (object.kind == CmsfObjectKind::kMetadata) {
        return object.track_name + "_g" + std::to_string(object.group_id) + "_o" + std::to_string(object.object_id) +
               ".json";
    }

    return object.track_name + "_g" + std::to_string(object.group_id) + "_o" + std::to_string(object.object_id) +
           "_media.mp4";
}

std::string init_filename(std::string_view track_name) {
    return std::string(track_name) + "_init.mp4";
}

std::string probe_filename(const CmsfObject& object) {
    return object.track_name + "_g" + std::to_string(object.group_id) + "_o" + std::to_string(object.object_id) +
           "_probe.mp4";
}

void write_bytes(const std::filesystem::path& path, std::span<const std::uint8_t> payload) {
    std::ofstream output(path, std::ios::binary);
    if (!output) {
        throw std::runtime_error("failed to create " + path.string());
    }
    output.write(reinterpret_cast<const char*>(payload.data()), static_cast<std::streamsize>(payload.size()));
}

std::uint32_t read_be32(std::span<const std::uint8_t> bytes, std::size_t offset) {
    return (static_cast<std::uint32_t>(bytes[offset]) << 24U) |
           (static_cast<std::uint32_t>(bytes[offset + 1]) << 16U) |
           (static_cast<std::uint32_t>(bytes[offset + 2]) << 8U) |
           static_cast<std::uint32_t>(bytes[offset + 3]);
}

void append_be32(std::vector<std::uint8_t>& out, std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>((value >> 24U) & 0xFFU));
    out.push_back(static_cast<std::uint8_t>((value >> 16U) & 0xFFU));
    out.push_back(static_cast<std::uint8_t>((value >> 8U) & 0xFFU));
    out.push_back(static_cast<std::uint8_t>(value & 0xFFU));
}

void append_ascii(std::vector<std::uint8_t>& out, std::string_view value) {
    out.insert(out.end(), value.begin(), value.end());
}

std::vector<std::uint8_t> make_box(std::string_view type, std::span<const std::uint8_t> payload) {
    std::vector<std::uint8_t> out;
    append_be32(out, static_cast<std::uint32_t>(8 + payload.size()));
    append_ascii(out, type);
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

std::string base64_encode(std::span<const std::uint8_t> bytes) {
    std::string encoded;
    encoded.reserve(((bytes.size() + 2) / 3) * 4);
    for (std::size_t offset = 0; offset < bytes.size(); offset += 3) {
        const std::uint32_t b0 = bytes[offset];
        const std::uint32_t b1 = offset + 1 < bytes.size() ? bytes[offset + 1] : 0;
        const std::uint32_t b2 = offset + 2 < bytes.size() ? bytes[offset + 2] : 0;
        const std::uint32_t word = (b0 << 16U) | (b1 << 8U) | b2;
        encoded.push_back(kBase64Alphabet[(word >> 18U) & 0x3FU]);
        encoded.push_back(kBase64Alphabet[(word >> 12U) & 0x3FU]);
        encoded.push_back(offset + 1 < bytes.size() ? kBase64Alphabet[(word >> 6U) & 0x3FU] : '=');
        encoded.push_back(offset + 2 < bytes.size() ? kBase64Alphabet[word & 0x3FU] : '=');
    }
    return encoded;
}

std::string object_kind_name(CmsfObjectKind kind, std::string_view track_name) {
    switch (kind) {
        case CmsfObjectKind::kInitialization:
            return track_name == "catalog" ? "catalog" : "init";
        case CmsfObjectKind::kMetadata:
            return "metadata";
        case CmsfObjectKind::kMedia:
            return "media";
    }
    return "unknown";
}

std::string sap_track_name(std::string_view media_track_name) {
    return std::string(media_track_name) + "_sap";
}


std::uint32_t next_synthetic_track_id(const std::vector<TrackDescription>& tracks) {
    std::uint32_t next_id = 1;
    for (const auto& track : tracks) {
        next_id = std::max(next_id, track.track_id + 1);
    }
    return next_id;
}

const TrackDescription* find_track_by_name(const std::vector<TrackDescription>& tracks, std::string_view track_name) {
    const auto it = std::find_if(tracks.begin(), tracks.end(), [&](const TrackDescription& track) {
        return track.track_name == track_name;
    });
    return it == tracks.end() ? nullptr : &*it;
}

std::uint64_t round_us_to_ms(std::uint64_t value_us) {
    return (value_us + 500ULL) / 1000ULL;
}

std::uint64_t floor_us_to_ms(std::uint64_t value_us) {
    return value_us / 1000ULL;
}

// MSF-02 section 8.2 spells the index keys in uppercase ('L' for Location); MSF-01 used lowercase.
std::vector<std::uint8_t> build_sap_timeline_payload(const SegmentedMp4& segmented_mp4,
                                                     const TrackDescription& media_track,
                                                     MsfVersion msf_version) {
    std::ostringstream payload;
    payload << '[';
    bool first = true;
    for (const auto& fragment : segmented_mp4.fragments) {
        if (fragment.track_name != media_track.track_name) {
            continue;
        }
        if (!first) {
            payload << ',';
        }
        first = false;
        payload << '{'
                << (msf_version == MsfVersion::k02 ? "\"L\":[" : "\"l\":[") << fragment.group_id << "," << fragment.object_id << "],"
                << "\"data\":[" << static_cast<unsigned int>(fragment.sap_type) << ','
                << round_us_to_ms(fragment.earliest_presentation_time_us) << ']'
                << '}';
    }
    payload << ']';
    const std::string text = payload.str();
    return std::vector<std::uint8_t>(text.begin(), text.end());
}

// MSF-02 section 7.1.1: the first item is the media presentation timestamp, the floor in integral
// milliseconds, of the first sample of the Object. MSF-01 text says the same, but its output rounds
// the decode time; that behaviour is kept for version 1 so its bytes do not change.
// track_name empty: entries of every media track. Otherwise only that track's
// Locations, so a player can apply an entry to the track it depends on.
std::vector<std::uint8_t> build_msf_timeline_payload(const SegmentedMp4& segmented_mp4,
                                                     MsfVersion msf_version,
                                                     std::string_view track_name = {}) {
    struct TimelineKey {
        std::uint64_t media_time_ms = 0;
        std::size_t group_id = 0;
        std::size_t object_id = 0;

        bool operator<(const TimelineKey& other) const {
            return std::tie(media_time_ms, group_id, object_id) <
                   std::tie(other.media_time_ms, other.group_id, other.object_id);
        }
    };

    std::set<TimelineKey> emitted;
    for (const auto& fragment : segmented_mp4.fragments) {
        if (!track_name.empty() && fragment.track_name != track_name) {
            continue;
        }
        emitted.insert(TimelineKey{
            .media_time_ms = msf_version == MsfVersion::k02 ? floor_us_to_ms(fragment.earliest_presentation_time_us)
                                                           : round_us_to_ms(fragment.start_time_us),
            .group_id = fragment.group_id,
            .object_id = fragment.object_id,
        });
    }

    std::ostringstream payload;
    payload << '[';
    bool first = true;
    for (const auto& key : emitted) {
        if (!first) {
            payload << ',';
        }
        first = false;
        payload << '[' << key.media_time_ms << ",[" << key.group_id << ',' << key.object_id << "],0]";
    }
    payload << ']';
    const std::string text = payload.str();
    return std::vector<std::uint8_t>(text.begin(), text.end());
}

std::uint32_t track_id_from_trak(const Mp4Box& trak, std::span<const std::uint8_t> bytes) {
    const Mp4Box* tkhd = find_child_box(trak, "tkhd");
    if (tkhd == nullptr || tkhd->payload.size < 20) {
        return 0;
    }
    const std::uint8_t version = bytes[tkhd->payload.offset];
    const std::size_t track_id_offset = tkhd->payload.offset + (version == 1 ? 20 : 12);
    if (track_id_offset + 4 > bytes.size()) {
        return 0;
    }
    return read_be32(bytes, track_id_offset);
}

std::uint32_t track_id_from_trex(const Mp4Box& trex, std::span<const std::uint8_t> bytes) {
    if (trex.payload.offset + 8 > bytes.size()) {
        return 0;
    }
    return read_be32(bytes, trex.payload.offset + 4);
}

std::vector<std::uint8_t> build_track_specific_init_segment(std::span<const std::uint8_t> init_bytes,
                                                            const TrackDescription& track,
                                                            std::size_t track_index) {
    const std::vector<Mp4Box> top_level_boxes = parse_mp4_boxes(init_bytes);
    const Mp4Box* ftyp = find_first_box(top_level_boxes, "ftyp");
    const Mp4Box* moov = find_first_box(top_level_boxes, "moov");
    if (ftyp == nullptr || moov == nullptr) {
        throw std::runtime_error("catalog generation requires ftyp and moov boxes");
    }

    std::vector<std::uint8_t> moov_payload;
    bool found_track = false;
    std::uint32_t selected_track_id = track.track_id;
    std::size_t trak_index = 0;

    for (const auto& child : moov->children) {
        if (child.type == "trak") {
            const std::uint32_t child_track_id = track_id_from_trak(child, init_bytes);
            const bool matches = track.track_id != 0 ? child_track_id == track.track_id : trak_index == track_index;
            if (matches) {
                const auto child_bytes = slice_bytes(init_bytes, child.span);
                moov_payload.insert(moov_payload.end(), child_bytes.begin(), child_bytes.end());
                found_track = true;
                selected_track_id = child_track_id;
            }
            ++trak_index;
            continue;
        }

        if (child.type == "mvex") {
            std::vector<std::uint8_t> mvex_payload;
            std::size_t trex_index = 0;
            for (const auto& mvex_child : child.children) {
                if (mvex_child.type == "trex") {
                    const std::uint32_t trex_track_id = track_id_from_trex(mvex_child, init_bytes);
                    const bool matches =
                        selected_track_id != 0 ? trex_track_id == selected_track_id : trex_index == track_index;
                    ++trex_index;
                    if (!matches) {
                        continue;
                    }
                }
                const auto mvex_child_bytes = slice_bytes(init_bytes, mvex_child.span);
                mvex_payload.insert(mvex_payload.end(), mvex_child_bytes.begin(), mvex_child_bytes.end());
            }
            if (!mvex_payload.empty()) {
                const auto mvex_box = make_box("mvex", mvex_payload);
                moov_payload.insert(moov_payload.end(), mvex_box.begin(), mvex_box.end());
            }
            continue;
        }

        const auto child_bytes = slice_bytes(init_bytes, child.span);
        moov_payload.insert(moov_payload.end(), child_bytes.begin(), child_bytes.end());
    }

    if (!found_track) {
        throw std::runtime_error("catalog generation could not locate track-specific initialization data");
    }

    const auto moov_box = make_box("moov", moov_payload);
    const auto ftyp_bytes = slice_bytes(init_bytes, ftyp->span);

    std::vector<std::uint8_t> track_init;
    track_init.insert(track_init.end(), ftyp_bytes.begin(), ftyp_bytes.end());
    track_init.insert(track_init.end(), moov_box.begin(), moov_box.end());
    return track_init;
}

std::vector<std::uint8_t> extract_codec_init_data(const Mp4Box& sample_entry,
                                                  std::span<const std::uint8_t> bytes,
                                                  std::size_t child_offset) {
    // Previously a sliding byte scan bounded by the RAW, unvalidated
    // sample_entry.span.size -- a memory-safety bug and a false-positive
    // hazard. find_child_box_span walks by declared length and clamps to the
    // real buffer.
    for (const std::string_view type : {"avcC", "hvcC", "av1C", "esds", "dOps"}) {
        const auto span = find_child_box_span(bytes,
                                              sample_entry.span.offset,
                                              sample_entry.span.size,
                                              child_offset,
                                              type);
        if (span.has_value()) {
            return std::vector<std::uint8_t>(
                bytes.begin() + static_cast<std::ptrdiff_t>(span->offset),
                bytes.begin() + static_cast<std::ptrdiff_t>(span->offset + span->size));
        }
    }

    throw std::runtime_error("catalog generation could not locate codec initData box in sample entry");
}

std::vector<std::uint8_t> build_track_codec_init_data(std::span<const std::uint8_t> init_bytes,
                                                      const TrackDescription& track,
                                                      std::size_t track_index) {
    const std::vector<Mp4Box> top_level_boxes = parse_mp4_boxes(init_bytes);
    const Mp4Box* moov = find_first_box(top_level_boxes, "moov");
    if (moov == nullptr) {
        throw std::runtime_error("catalog generation requires moov box");
    }

    std::size_t trak_index = 0;
    for (const auto& child : moov->children) {
        if (child.type != "trak") {
            continue;
        }

        const std::uint32_t child_track_id = track_id_from_trak(child, init_bytes);
        const bool matches = track.track_id != 0 ? child_track_id == track.track_id : trak_index == track_index;
        ++trak_index;
        if (!matches) {
            continue;
        }

        const Mp4Box* mdia = find_child_box(child, "mdia");
        const Mp4Box* minf = mdia == nullptr ? nullptr : find_child_box(*mdia, "minf");
        const Mp4Box* stbl = minf == nullptr ? nullptr : find_child_box(*minf, "stbl");
        const Mp4Box* stsd = stbl == nullptr ? nullptr : find_child_box(*stbl, "stsd");
        if (stsd == nullptr || stsd->payload.size < 16) {
            throw std::runtime_error("catalog generation requires stsd for codec initData");
        }

        const std::size_t sample_entry_offset = stsd->payload.offset + 8;
        const std::uint32_t sample_entry_size = read_be32(init_bytes, sample_entry_offset);
        if (sample_entry_size < 8 || sample_entry_offset + sample_entry_size > init_bytes.size()) {
            throw std::runtime_error("catalog generation found invalid stsd sample entry");
        }

        const Mp4Box sample_entry{
            .type = std::string(reinterpret_cast<const char*>(init_bytes.data() + sample_entry_offset + 4), 4),
            .span = {.offset = sample_entry_offset, .size = sample_entry_size},
            .payload = {.offset = sample_entry_offset + 8, .size = sample_entry_size - 8},
            .children = {},
        };

        if (track.handler_type == "vide") {
            return extract_codec_init_data(sample_entry, init_bytes, kVisualSampleEntryChildOffset);
        }
        if (track.handler_type == "soun") {
            return extract_codec_init_data(sample_entry, init_bytes, kAudioSampleEntryChildOffset);
        }

        throw std::runtime_error("catalog generation does not support codec initData for handler " + track.handler_type);
    }

    throw std::runtime_error("catalog generation could not locate matching trak for codec initData");
}

// pssh boxes live directly under moov (ISO/IEC 23001-7), as siblings of the
// trak boxes -- not inside any single track's sinf. Collecting them once for
// Apply deployment-configured DRM fields (licence/cert URLs, robustness) onto
// the contentProtections entries attach_content_protection just created or
// reused for `systems`. A configured system whose system_id does not match
// any system found in the media is silently skipped -- it describes
// protection that does not exist in this asset.
void apply_drm_system_configs(MsfCatalog& catalog,
                              const std::string& scheme,
                              const std::vector<CencSystem>& systems,
                              const std::vector<DrmSystemConfig>& drm_systems) {
    for (const auto& system : systems) {
        const auto config_it = std::find_if(
            drm_systems.begin(), drm_systems.end(),
            [&](const DrmSystemConfig& config) { return config.system_id == system.system_id; });
        if (config_it == drm_systems.end()) {
            continue;
        }

        const auto entry_it = std::find_if(
            catalog.content_protections.begin(), catalog.content_protections.end(),
            [&](const MsfContentProtection& cp) {
                return cp.system_id == system.system_id && cp.scheme == scheme;
            });
        if (entry_it == catalog.content_protections.end()) {
            continue;
        }

        if (config_it->la_url.has_value()) {
            entry_it->la_url = MsfUrlEntry{.url = *config_it->la_url, .type = config_it->la_url_type};
        }
        if (config_it->cert_url.has_value()) {
            entry_it->cert_url = MsfUrlEntry{.url = *config_it->cert_url, .type = config_it->cert_url_type};
        }
        if (config_it->robustness.has_value()) {
            entry_it->robustness = config_it->robustness;
        }
    }
}

}  // namespace

// pssh boxes live directly under moov (ISO/IEC 23001-7), as siblings of the
// trak boxes -- not inside any single track's sinf. Collecting them once for
// the whole init segment mirrors how CMSF 4.1.1 protection lives at the
// catalog root and is shared by every track that references it.
std::vector<CencSystem> collect_pssh_systems(std::span<const std::uint8_t> init_bytes) {
    const std::vector<Mp4Box> top_level_boxes = parse_mp4_boxes(init_bytes);
    const Mp4Box* moov = find_first_box(top_level_boxes, "moov");
    if (moov == nullptr) {
        return {};
    }

    std::vector<Mp4Box> pssh_boxes;
    for (const Mp4Box* box : find_boxes(moov->children, "pssh")) {
        pssh_boxes.push_back(*box);
    }
    return parse_pssh_boxes(init_bytes, pssh_boxes);
}

PublishPlan build_publish_plan(const SegmentedMp4& segmented_mp4,
                               DraftVersion version,
                               bool include_sap,
                               bool include_msf_timeline,
                               bool vod,
                               MsfVersion msf_version) {
    return build_publish_plan(segmented_mp4, version, include_sap, include_msf_timeline, vod, {}, msf_version);
}

PublishPlan build_publish_plan(const SegmentedMp4& segmented_mp4,
                               DraftVersion version,
                               bool include_sap,
                               bool include_msf_timeline,
                               bool vod,
                               const std::vector<DrmSystemConfig>& drm_systems,
                               MsfVersion msf_version,
                               bool msf_timeline_per_track,
                               bool msf_timeline_growing) {
    const bool per_track_timeline = include_msf_timeline && msf_timeline_per_track && segmented_mp4.tracks.size() > 1;
    std::vector<TrackDescription> tracks = segmented_mp4.tracks;
    std::uint32_t synthetic_track_id = next_synthetic_track_id(tracks);
    if (per_track_timeline) {
        for (const auto& media_track : segmented_mp4.tracks) {
            tracks.push_back(TrackDescription{
                .track_id = synthetic_track_id++,
                .handler_type = "meta",
                .codec = {},
                .sample_entry_type = "mediatimeline",
                .track_name = msf_timeline_track_name(media_track.track_name),
                .packaging = "mediatimeline",
                .event_type = {},
                .mime_type = "application/json",
                .depends = {media_track.track_name},
                .protection = std::nullopt,
            });
        }
    } else if (include_msf_timeline) {
        std::vector<std::string> media_track_names;
        media_track_names.reserve(segmented_mp4.tracks.size());
        for (const auto& media_track : segmented_mp4.tracks) {
            media_track_names.push_back(media_track.track_name);
        }
        tracks.push_back(TrackDescription{
            .track_id = synthetic_track_id++,
            .handler_type = "meta",
            .codec = {},
            .sample_entry_type = "mediatimeline",
            .track_name = msf_timeline_track_name(),
            .packaging = "mediatimeline",
            .event_type = {},
            .mime_type = "application/json",
            .depends = std::move(media_track_names),
            .protection = std::nullopt,
        });
    }
    if (include_sap) {
        for (const auto& media_track : segmented_mp4.tracks) {
            tracks.push_back(TrackDescription{
                .track_id = synthetic_track_id++,
                .handler_type = "meta",
                .codec = {},
                .sample_entry_type = "eventtimeline",
                .track_name = sap_track_name(media_track.track_name),
                .packaging = "eventtimeline",
                .event_type = "org.ietf.moq.cmsf.sap",
                .mime_type = "application/json",
                .depends = {media_track.track_name},
                .protection = std::nullopt,
            });
        }
    }
    tracks.insert(tracks.begin(), TrackDescription{
                                    .track_id = 0,
                                    .handler_type = "meta",
                                    .codec = "catalog",
                                    .sample_entry_type = "catalog",
                                    .track_name = "catalog",
                                    .packaging = "catalog",
                                    .event_type = {},
                                    .mime_type = {},
                                    .depends = {},
                                    .protection = std::nullopt,
                                });

    PublishPlan plan{
        .draft = draft_profile(version),
        .tracks = std::move(tracks),
        .track_initializations = {},
        .objects = {},
    };

    std::map<std::string, std::string> init_data_by_track;
    for (std::size_t index = 0; index < segmented_mp4.tracks.size(); ++index) {
        const auto& track = segmented_mp4.tracks[index];
        const std::vector<std::uint8_t> codec_init_data =
            track.packaging == "loc" ? loc_codec_config(track) :
            build_track_codec_init_data(segmented_mp4.initialization_segment.owned_bytes, track, index);
        const std::vector<std::uint8_t> init_segment =
            track.packaging == "loc" ? codec_init_data :
            build_track_specific_init_segment(segmented_mp4.initialization_segment.owned_bytes, track, index);
        plan.track_initializations.push_back({
            .track_name = track.track_name,
            .codec_payload = codec_init_data,
            .init_segment = init_segment,
        });
        init_data_by_track.emplace(track.track_name, base64_encode(init_segment));
    }

    MsfCatalog msf_catalog;
    msf_catalog.version = std::string(msf_version_string(msf_version));
    // Section 5.1.2: generatedAt SHOULD NOT be included when isLive is false.
    if (!vod) {
        msf_catalog.generated_at_ms = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count());
    }

    // pssh boxes are collected once for the whole init segment (not
    // per-track -- see collect_pssh_systems) and only when some track is
    // actually protected, since parsing the init segment again is otherwise
    // wasted work for the common unencrypted case.
    const bool any_track_protected = std::any_of(
        plan.tracks.begin(), plan.tracks.end(),
        [](const TrackDescription& track) { return track.protection.has_value(); });
    const std::vector<CencSystem> pssh_systems =
        any_track_protected ? collect_pssh_systems(segmented_mp4.initialization_segment.owned_bytes)
                            : std::vector<CencSystem>{};
    std::vector<std::string> protected_schemes;

    for (const auto& track : plan.tracks) {
        if (track.track_name == "catalog") {
            continue;
        }
        MsfTrack msf_track = make_msf_track(track, /*is_live=*/!vod, std::nullopt, 0, msf_version);

        // CMSF section 3.5.2: maxObjSapStartingType is the maximum SAP type
        // across every fragment of the track; maxGrpSapStartingType is the
        // maximum across only the first Object of each Group (object_id ==
        // 0), so it is always <= maxObjSapStartingType. Both are Optional --
        // leave them unset when the track has no SAP information at all.
        bool has_sap_info = false;
        std::uint32_t max_obj_sap_starting_type = 0;
        std::uint32_t max_grp_sap_starting_type = 0;
        for (const auto& fragment : segmented_mp4.fragments) {
            if (fragment.track_name != track.track_name || !fragment.has_sap_type) {
                continue;
            }
            has_sap_info = true;
            max_obj_sap_starting_type = std::max(max_obj_sap_starting_type, static_cast<std::uint32_t>(fragment.sap_type));
            if (fragment.object_id == 0) {
                max_grp_sap_starting_type = std::max(max_grp_sap_starting_type, static_cast<std::uint32_t>(fragment.sap_type));
            }
        }
        if (has_sap_info && track.packaging != "loc") {
            msf_track.max_grp_sap_starting_type = max_grp_sap_starting_type;
            msf_track.max_obj_sap_starting_type = max_obj_sap_starting_type;
        }

        const auto init_it = init_data_by_track.find(track.track_name);
        // LOC codecs with no description (VP9) have no init data to attach.
        if (init_it != init_data_by_track.end() && !init_it->second.empty()) {
            if (track.packaging == "loc") {
                attach_loc_init_data(msf_catalog, msf_track, track.track_name, init_it->second, track.handler_type == "vide");
            } else {
                attach_init_data(msf_catalog, msf_track, track.track_name, init_it->second);
            }
        }

        // The CMSF 4.1.2 refusal and attachment live in one place
        // (attach_protection_for_track, msf_catalog.cpp) so the batch, live,
        // and DASH paths cannot drift apart on a spec obligation.
        if (const auto scheme = attach_protection_for_track(msf_catalog, msf_track, track, pssh_systems)) {
            if (std::find(protected_schemes.begin(), protected_schemes.end(), *scheme) ==
                protected_schemes.end()) {
                protected_schemes.push_back(*scheme);
            }
        }

        msf_catalog.tracks.push_back(std::move(msf_track));
    }

    // Hoisted out of the per-track loop above: apply_drm_system_configs
    // operates on the catalog-root contentProtections entries and the
    // whole-init-segment pssh_systems list, neither of which is per-track, so
    // calling it once per distinct protected scheme is equivalent to (and
    // cheaper than) the previous once-per-protected-track calls, which were
    // merely idempotent re-applications of the same result.
    for (const auto& scheme : protected_schemes) {
        apply_drm_system_configs(msf_catalog, scheme, pssh_systems, drm_systems);
    }

    if (msf_version == MsfVersion::k02) {
        collapse_depends_to_render_groups(msf_catalog);
    }
    const std::string catalog_text = serialize_catalog(msf_catalog);
    const std::vector<std::uint8_t> catalog_payload(catalog_text.begin(), catalog_text.end());
    plan.objects.push_back({
        .kind = CmsfObjectKind::kInitialization,
        .track_name = "catalog",
        .group_id = 0,
        .object_id = 0,
        .payload = {},
        .owned_payload = catalog_payload,
    });

    const bool growing_timeline = include_msf_timeline && msf_timeline_growing;
    std::vector<std::size_t> fragment_plan_indices;
    fragment_plan_indices.reserve(segmented_mp4.fragments.size());
    for (const auto& fragment : segmented_mp4.fragments) {
        fragment_plan_indices.push_back(plan.objects.size());
        plan.objects.push_back({
            .kind = CmsfObjectKind::kMedia,
            .track_name = fragment.track_name,
            .group_id = fragment.group_id,
            .object_id = fragment.object_id,
            .media_time_us = fragment.start_time_us,
            .media_duration_us = fragment.duration_us,
            .sap_type = fragment.sap_type,         // carry CMSF SAP type into the object
            .has_sap_type = fragment.has_sap_type,
            .payload = fragment.payload.span,
            .owned_payload = fragment.payload.owned_bytes,
            .properties = fragment.properties,
        });
    }

    if (growing_timeline) {
        // Feed the builders in media-time order: progressive input lists one track
        // after the other, and a builder's clock is the newest record it has seen.
        const auto record_time_ms = [&](const MediaFragment& fragment) {
            return msf_version == MsfVersion::k02 ? floor_us_to_ms(fragment.earliest_presentation_time_us)
                                                  : round_us_to_ms(fragment.start_time_us);
        };
        std::vector<std::size_t> feed_order(segmented_mp4.fragments.size());
        std::iota(feed_order.begin(), feed_order.end(), std::size_t{0});
        std::stable_sort(feed_order.begin(), feed_order.end(), [&](std::size_t first, std::size_t second) {
            return record_time_ms(segmented_mp4.fragments[first]) < record_time_ms(segmented_mp4.fragments[second]);
        });

        std::map<std::string, TimelineBuilder> timeline_builders;
        const auto push_timeline_objects = [&](const std::string& timeline_track,
                                               std::vector<TimelineObject> objects) {
            for (auto& timeline_object : objects) {
                // Never due before the media it lists, whatever the floor-ms rounding of its records.
                std::uint64_t due_us = timeline_object.media_time_us;
                for (const std::size_t ref : timeline_object.refs) {
                    due_us = std::max(due_us, plan.objects[ref].media_time_us);
                }
                plan.objects.push_back({
                    .kind = CmsfObjectKind::kMetadata,
                    .track_name = timeline_track,
                    .group_id = timeline_object.group_id,
                    .object_id = timeline_object.object_id,
                    .media_time_us = due_us,
                    .pace_with_media = true,
                    .after_object_indices = std::move(timeline_object.refs),
                    .payload = {},
                    .owned_payload = std::vector<std::uint8_t>(timeline_object.payload.begin(),
                                                               timeline_object.payload.end()),
                });
            }
        };
        for (const std::size_t index : feed_order) {
            const auto& fragment = segmented_mp4.fragments[index];
            const std::string timeline_track =
                per_track_timeline ? msf_timeline_track_name(fragment.track_name) : msf_timeline_track_name();
            std::size_t source = 0;
            if (!per_track_timeline) {
                const auto track_it = std::find_if(segmented_mp4.tracks.begin(), segmented_mp4.tracks.end(),
                                                   [&](const TrackDescription& track) {
                                                       return track.track_name == fragment.track_name;
                                                   });
                source = static_cast<std::size_t>(track_it - segmented_mp4.tracks.begin());
            }
            auto builder_it = timeline_builders.try_emplace(timeline_track, TimelineOptions{}).first;
            builder_it->second.add_record(record_time_ms(fragment), fragment.group_id, fragment.object_id, 0,
                                          fragment_plan_indices[index], source);
            push_timeline_objects(timeline_track, builder_it->second.take_ready());
        }
        for (auto& [timeline_track, builder] : timeline_builders) {
            push_timeline_objects(timeline_track, builder.finish());
        }
    }

    if (growing_timeline) {
        // The growing timeline objects above replace the whole-clip objects.
    } else if (per_track_timeline) {
        for (const auto& media_track : segmented_mp4.tracks) {
            plan.objects.push_back({
                .kind = CmsfObjectKind::kMetadata,
                .track_name = msf_timeline_track_name(media_track.track_name),
                .group_id = 0,
                .object_id = 0,
                .payload = {},
                .owned_payload = build_msf_timeline_payload(segmented_mp4, msf_version, media_track.track_name),
            });
        }
    } else if (include_msf_timeline) {
        plan.objects.push_back({
            .kind = CmsfObjectKind::kMetadata,
            .track_name = msf_timeline_track_name(),
            .group_id = 0,
            .object_id = 0,
            .payload = {},
            .owned_payload = build_msf_timeline_payload(segmented_mp4, msf_version),
        });
    }

    if (include_sap) {
        for (const auto& media_track : segmented_mp4.tracks) {
            if (find_track_by_name(plan.tracks, sap_track_name(media_track.track_name)) == nullptr) {
                continue;
            }
            plan.objects.push_back({
                .kind = CmsfObjectKind::kMetadata,
                .track_name = sap_track_name(media_track.track_name),
                .group_id = 0,
                .object_id = 0,
                .payload = {},
                .owned_payload = build_sap_timeline_payload(segmented_mp4, media_track, msf_version),
            });
        }
    }

    return plan;
}

std::string render_publish_plan(const PublishPlan& plan) {
    std::ostringstream stream;
    stream << "draft=" << to_string(plan.draft.version) << '\n';
    stream << "notes=" << plan.draft.notes << '\n';
    stream << "tracks=" << summarize_tracks(plan.tracks) << '\n';
    stream << "objects=" << plan.objects.size() << '\n';

    for (const auto& object : plan.objects) {
        stream << object.track_name << " group=" << object.group_id << " object=" << object.object_id
               << " bytes=" << (object.owned_payload.empty() ? object.payload.size : object.owned_payload.size())
               << " time_us=" << object.media_time_us
               << " kind="
               << object_kind_name(object.kind, object.track_name) << '\n';
    }

    return stream.str();
}

PublishPlan materialize_publish_plan(const PublishPlan& plan, std::span<const std::uint8_t> bytes) {
    PublishPlan materialized = plan;

    for (auto& object : materialized.objects) {
        if (!object.owned_payload.empty() || object.payload.size == 0) {
            continue;
        }

        const auto payload = slice_bytes(bytes, object.payload);
        object.owned_payload.assign(payload.begin(), payload.end());
        object.payload = {};
    }

    return materialized;
}

void emit_plan_objects(const PublishPlan& plan,
                       std::span<const std::uint8_t> bytes,
                       const std::filesystem::path& output_dir) {
    std::filesystem::create_directories(output_dir);

    for (const auto& track_init : plan.track_initializations) {
        const bool loc = std::any_of(plan.tracks.begin(), plan.tracks.end(), [&](const auto& track) {
            return track.track_name == track_init.track_name && track.packaging == "loc";
        });
        write_bytes(output_dir / (loc ? track_init.track_name + "_config.bin" : init_filename(track_init.track_name)), track_init.init_segment);
    }

    for (const auto& object : plan.objects) {
        const bool locmaf = object.kind == CmsfObjectKind::kMedia &&
            std::any_of(plan.tracks.begin(), plan.tracks.end(), [&](const auto& track) {
                return track.track_name == object.track_name && track.packaging == "locmaf";
            });
        const bool loc = object.kind == CmsfObjectKind::kMedia &&
            std::any_of(plan.tracks.begin(), plan.tracks.end(), [&](const auto& track) {
                return track.track_name == object.track_name && track.packaging == "loc";
            });
        auto filename = object_filename(object);
        if (locmaf) {
            filename = object.track_name + "_g" + std::to_string(object.group_id) + "_o" +
                       std::to_string(object.object_id) + "_media.locmafobj";
        }
        if (loc) {
            const auto stem = object.track_name + "_g" + std::to_string(object.group_id) +
                              "_o" + std::to_string(object.object_id);
            filename = stem + "_media.loc";
            const auto hex = [](std::span<const std::uint8_t> bytes) {
                constexpr char digits[] = "0123456789abcdef";
                std::string text;
                text.reserve(bytes.size() * 2);
                for (const auto byte : bytes) { text += digits[byte >> 4]; text += digits[byte & 15]; }
                return text;
            };
            std::ofstream metadata(output_dir / (stem + "_properties.json"));
            if (!metadata) throw std::runtime_error("failed to create LOC properties file");
            metadata << "{\"decodeTimeUs\":\"" << object.media_time_us
                     << "\",\"durationUs\":\"" << object.media_duration_us
                     << "\",\"encoded\":\"" << hex(serialize_object_properties(object.properties))
                     << "\",\"properties\":[";
            auto properties = object.properties;
            std::sort(properties.begin(), properties.end(), [](const auto& a, const auto& b) { return a.id < b.id; });
            bool first = true;
            for (const auto& property : properties) {
                if (!first) metadata << ',';
                first = false;
                metadata << "{\"id\":\"" << property.id << "\",";
                if (const auto* value = std::get_if<std::uint64_t>(&property.value)) {
                    metadata << "\"value\":\"" << *value << "\"}";
                } else {
                    metadata << "\"hex\":\"" << hex(std::get<std::vector<std::uint8_t>>(property.value)) << "\"}";
                }
            }
            metadata << "]}\n";
            if (!metadata) throw std::runtime_error("failed to write LOC properties file");
        }
        if (object.owned_payload.empty()) {
            write_bytes(output_dir / filename, slice_bytes(bytes, object.payload));
        } else {
            write_bytes(output_dir / filename, object.owned_payload);
        }

        if (object.kind != CmsfObjectKind::kMedia || locmaf || loc) {
            continue;
        }

        const auto track_init_it = std::find_if(plan.track_initializations.begin(),
                                                plan.track_initializations.end(),
                                                [&](const TrackInitialization& init) {
                                                    return init.track_name == object.track_name;
                                                });
        if (track_init_it == plan.track_initializations.end()) {
            continue;
        }

        std::vector<std::uint8_t> probe_payload = track_init_it->init_segment;
        const auto media_payload =
            object.owned_payload.empty() ? slice_bytes(bytes, object.payload) : std::span<const std::uint8_t>(object.owned_payload);
        probe_payload.insert(probe_payload.end(), media_payload.begin(), media_payload.end());
        write_bytes(output_dir / probe_filename(object), probe_payload);
    }

    std::ofstream manifest(output_dir / "publish-plan.txt");
    if (!manifest) {
        throw std::runtime_error("failed to create publish-plan.txt");
    }
    manifest << render_publish_plan(plan);
}

LiveCatalog build_live_catalog(const std::vector<TrackDescription>& tracks,
                               std::span<const std::uint8_t> init_segment,
                               bool is_live,
                               MsfVersion msf_version) {
    return build_live_catalog(tracks, init_segment, is_live, {}, std::nullopt, msf_version);
}

LiveCatalog build_live_catalog(const std::vector<TrackDescription>& tracks,
                               std::span<const std::uint8_t> init_segment,
                               bool is_live,
                               const std::vector<DrmSystemConfig>& drm_systems,
                               std::optional<std::uint32_t> video_alt_group,
                               MsfVersion msf_version,
                               const std::vector<TrackDescription>& timeline_tracks) {
    LiveCatalog result;

    // Build per-track init segments (single-track moov), matching the static file publish path.
    // Each track's initData must be a CMAF init segment containing only that track's trak/trex.
    std::map<std::string, std::string> init_data_by_track;
    for (std::size_t index = 0; index < tracks.size(); ++index) {
        const auto& track = tracks[index];
        std::vector<std::uint8_t> codec_init_data =
            track.packaging == "loc" ? loc_codec_config(track) : build_track_codec_init_data(init_segment, track, index);
        std::vector<std::uint8_t> track_init = track.packaging == "loc" ? codec_init_data : build_track_specific_init_segment(init_segment, track, index);
        init_data_by_track.emplace(track.track_name, base64_encode(track_init));
        result.track_initializations.push_back({
            .track_name = track.track_name,
            .codec_payload = std::move(codec_init_data),
            .init_segment = std::move(track_init),
        });
    }

    MsfCatalog msf_catalog;
    msf_catalog.version = std::string(msf_version_string(msf_version));
    if (is_live) {
        // Section 5.1.2: SHOULD NOT be included when isLive is false.
        msf_catalog.generated_at_ms = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count());
    }

    // pssh boxes are collected once for the whole init segment (not
    // per-track -- see collect_pssh_systems) and only when some track is
    // actually protected, since parsing the init segment again is otherwise
    // wasted work for the common unencrypted case.
    const bool any_track_protected = std::any_of(
        tracks.begin(), tracks.end(),
        [](const TrackDescription& track) { return track.protection.has_value(); });
    const std::vector<CencSystem> pssh_systems =
        any_track_protected ? collect_pssh_systems(init_segment) : std::vector<CencSystem>{};
    std::vector<std::string> protected_schemes;

    // One video track has no alternates, so it gets no altGroup, as in the
    // LL-DASH ingest's catalog.
    const auto video_track_count = std::count_if(
        tracks.begin(), tracks.end(), [](const TrackDescription& track) { return track.handler_type == "vide"; });

    for (const auto& track : tracks) {
        MsfTrack msf_track = make_msf_track(track, is_live, std::nullopt, 0, msf_version);
        if (video_alt_group && video_track_count > 1 && track.handler_type == "vide") {
            msf_track.alt_group = *video_alt_group;
        }

        const auto init_it = init_data_by_track.find(track.track_name);
        // LOC codecs with no description (VP9) have no init data to attach.
        if (init_it != init_data_by_track.end() && !init_it->second.empty()) {
            if (track.packaging == "loc") {
                attach_loc_init_data(msf_catalog, msf_track, track.track_name, init_it->second, track.handler_type == "vide");
            } else {
                attach_init_data(msf_catalog, msf_track, track.track_name, init_it->second);
            }
        }

        // Same shared enforcement the batch path uses; see
        // attach_protection_for_track in msf_catalog.cpp. `init_segment` is the
        // full initialization segment, not the per-track one built above.
        if (const auto scheme = attach_protection_for_track(msf_catalog, msf_track, track, pssh_systems)) {
            if (std::find(protected_schemes.begin(), protected_schemes.end(), *scheme) ==
                protected_schemes.end()) {
                protected_schemes.push_back(*scheme);
            }
        }

        msf_catalog.tracks.push_back(std::move(msf_track));
    }

    // Media timeline tracks (MSF section 7) carry no init data or protection.
    for (const auto& timeline : timeline_tracks) {
        msf_catalog.tracks.push_back(make_msf_track(timeline, is_live, std::nullopt, 0, msf_version));
    }

    // Hoisted out of the per-track loop above: apply_drm_system_configs
    // operates on the catalog-root contentProtections entries and the
    // whole-init-segment pssh_systems list, neither of which is per-track, so
    // calling it once per distinct protected scheme is equivalent to (and
    // cheaper than) the previous once-per-protected-track calls, which were
    // merely idempotent re-applications of the same result.
    for (const auto& scheme : protected_schemes) {
        apply_drm_system_configs(msf_catalog, scheme, pssh_systems, drm_systems);
    }

    const std::string catalog_text = serialize_catalog(msf_catalog);
    result.catalog_payload = std::vector<std::uint8_t>(catalog_text.begin(), catalog_text.end());
    result.msf_catalog = std::move(msf_catalog);
    return result;
}

std::string track_init_data_base64(std::span<const std::uint8_t> init_segment,
                                   const TrackDescription& track,
                                   std::size_t track_index) {
    return base64_encode(track.packaging == "loc" ? loc_codec_config(track) :
                         build_track_specific_init_segment(init_segment, track, track_index));
}

}  // namespace openmoq::publisher
