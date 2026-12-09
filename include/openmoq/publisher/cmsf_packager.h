#pragma once

#include "openmoq/publisher/object_properties.h"

#include <cstdint>
#include <filesystem>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "openmoq/publisher/cmaf_segmenter.h"
#include "openmoq/publisher/moq_draft.h"
#include "openmoq/publisher/mp4_box.h"
#include "openmoq/publisher/msf_catalog.h"

namespace openmoq::publisher {

// Declared in publisher_api.h. Only forward-declared here: publisher_api.h
// includes this header, so including publisher_api.h (or drm_config.h) back
// from here would cycle. A forward declaration is enough for a const
// reference function parameter with a default-constructed default argument.
struct DrmSystemConfig;

enum class CmsfObjectKind {
    kInitialization,
    kMetadata,
    kMedia,
};

struct CmsfObject {
    CmsfObjectKind kind = CmsfObjectKind::kInitialization;
    std::string track_name;
    std::size_t group_id = 0;
    std::uint64_t subgroup_id = 0;
    std::size_t object_id = 0;
    std::uint64_t media_time_us = 0;
    std::uint64_t media_duration_us = 0;
    std::uint8_t sap_type = 0;   // concrete CMSF SAP type 0..3 when has_sap_type
    bool has_sap_type = false;   // true: sap_type was computed (carried from MediaFragment)
    // A growing timeline object: a metadata object paced by media_time_us like
    // media, and not sent before every plan object at after_object_indices (the
    // newest media object it lists on each track) has been admitted for sending.
    bool pace_with_media = false;
    std::vector<std::size_t> after_object_indices;
    ByteSpan payload;
    std::vector<std::uint8_t> owned_payload;
    std::vector<ObjectProperty> properties{};
};

struct TrackInitialization {
    std::string track_name;
    std::vector<std::uint8_t> codec_payload;
    std::vector<std::uint8_t> init_segment;
};

struct PublishPlan {
    DraftProfile draft;
    std::vector<TrackDescription> tracks;
    std::vector<TrackInitialization> track_initializations;
    std::vector<CmsfObject> objects;
};

// vod: when true the plan describes a Video-On-Demand asset (isLive false,
// trackDuration present, generatedAt omitted per MSF 5.1.2). Defaults to
// false because this publisher is live, or simulating live, unless
// explicitly configured otherwise.
//
// msf_timeline_per_track: when true and the asset has more than one media track,
// publish one media timeline track per media track (timeline_<track>), each
// depending on that track only and listing only its Locations. Otherwise one
// timeline track covers every media track. No effect unless include_msf_timeline.
//
// msf_timeline_growing: with include_msf_timeline, publish each timeline track
// as a series of timeline groups (MSF-02 7.3) that grow with the media and are
// paced with it, instead of one whole-clip object. The caller sets it for paced
// publishes that are not VOD and not looped.
//
// drm_systems: deployment configuration (licence/cert URLs, robustness) for
// DRM systems found in the media by system_id. A configured system the media
// carries no pssh for is ignored. Defaults to empty so every existing call
// site compiles unchanged.
PublishPlan build_publish_plan(const SegmentedMp4& segmented_mp4,
                               DraftVersion version,
                               bool include_sap = false,
                               bool include_msf_timeline = false,
                               bool vod = false,
                               MsfVersion msf_version = MsfVersion::k02);
PublishPlan build_publish_plan(const SegmentedMp4& segmented_mp4,
                               DraftVersion version,
                               bool include_sap,
                               bool include_msf_timeline,
                               bool vod,
                               const std::vector<DrmSystemConfig>& drm_systems,
                               MsfVersion msf_version = MsfVersion::k02,
                               bool msf_timeline_per_track = false,
                               bool msf_timeline_growing = false);
std::string render_publish_plan(const PublishPlan& plan);
PublishPlan materialize_publish_plan(const PublishPlan& plan, std::span<const std::uint8_t> bytes);
void emit_plan_objects(const PublishPlan& plan,
                       std::span<const std::uint8_t> bytes,
                       const std::filesystem::path& output_dir);

// Build catalog JSON and track-specific init segments for live streaming
struct LiveCatalog {
    std::vector<std::uint8_t> catalog_payload;
    std::vector<TrackInitialization> track_initializations;
    // The MsfCatalog struct catalog_payload was serialized from, exposed so
    // callers that need to re-publish (e.g. CatalogPublisher-driven
    // republication or end-of-broadcast signalling) do not have to re-parse
    // catalog_payload or reconstruct the catalog from TrackDescription by hand.
    MsfCatalog msf_catalog;
};
LiveCatalog build_live_catalog(const std::vector<TrackDescription>& tracks,
                               std::span<const std::uint8_t> init_segment,
                               bool is_live = true,
                               MsfVersion msf_version = MsfVersion::k02);
// video_alt_group: MSF section 5.2.12 altGroup for every video track when
// there are two or more of them. Alternate tracks represent the same content
// and must be time-aligned, which the init segment cannot show, so the caller
// asserts it; unset, the default, writes no altGroup. Audio tracks never get
// one.
LiveCatalog build_live_catalog(const std::vector<TrackDescription>& tracks,
                               std::span<const std::uint8_t> init_segment,
                               bool is_live,
                               const std::vector<DrmSystemConfig>& drm_systems,
                               std::optional<std::uint32_t> video_alt_group = std::nullopt,
                               MsfVersion msf_version = MsfVersion::k02,
                               const std::vector<TrackDescription>& timeline_tracks = {});

// Base64-encoded, track-specific CMAF init segment (ftyp + single-track moov)
// for the track at track_index within init_segment. This is exactly the value
// build_live_catalog embeds in each track's "initData" field, exposed so live
// sources that assemble catalogs from per-path init segments can reuse it.
std::string track_init_data_base64(std::span<const std::uint8_t> init_segment,
                                   const TrackDescription& track,
                                   std::size_t track_index);

// Collects every DRM system described by the pssh boxes directly under moov.
// pssh boxes are siblings of trak, not children of one, so protection applies
// to the initialization segment as a whole and is shared by every track that
// references it (CMSF 4.1.1). Returns empty when there is no moov or no pssh.
std::vector<CencSystem> collect_pssh_systems(std::span<const std::uint8_t> init_bytes);

}  // namespace openmoq::publisher
