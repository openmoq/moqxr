#include "openmoq/publisher/msf_catalog.h"
#include "openmoq/publisher/mp4_box.h"
#include "openmoq/publisher/moq_draft.h"

#include <cstdint>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {

bool expect(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        return false;
    }
    return true;
}

bool expect_contains(std::string_view haystack, std::string_view needle, const std::string& message) {
    return expect(haystack.find(needle) != std::string_view::npos, message);
}

bool expect_not_contains(std::string_view haystack, std::string_view needle, const std::string& message) {
    return expect(haystack.find(needle) == std::string_view::npos, message);
}

bool throws_runtime_error(const openmoq::publisher::MsfCatalog& catalog, const std::string& message) {
    try {
        openmoq::publisher::serialize_catalog(catalog);
        std::cerr << "FAIL: " << message << " (expected std::runtime_error but none was thrown)\n";
        return false;
    } catch (const std::runtime_error&) {
        return true;
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << message << " (expected std::runtime_error but got: " << e.what() << ")\n";
        return false;
    }
}

bool serializes_cleanly(const openmoq::publisher::MsfCatalog& catalog, const std::string& message) {
    try {
        openmoq::publisher::serialize_catalog(catalog);
        return true;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << message << " (threw: " << error.what() << ")\n";
        return false;
    }
}

}  // namespace

int main() {
    using namespace openmoq::publisher;

    bool ok = true;

    // MSF section 5.1.1: version is a String, not a Number.
    MsfCatalog minimal;
    MsfTrack video;
    video.name = "video";
    video.packaging = "cmaf";
    video.role = "video";
    video.is_live = true;
    video.codec = "avc1.640028";
    video.bitrate = 5000000;
    video.width = 1920;
    video.height = 1080;
    video.framerate = 30.0;
    minimal.tracks.push_back(video);

    {
        auto locmaf = minimal;
        locmaf.tracks[0].packaging = "locmaf";
        ok &= throws_runtime_error(locmaf, "LOCMAF requires locmafVersion");
        locmaf.tracks[0].locmaf_version = "0.3";
        ok &= expect_contains(serialize_catalog(locmaf), "\"locmafVersion\":\"0.3\"",
                              "LOCMAF version must be a string");
        locmaf.tracks[0].locmaf_version = "0.2";
        ok &= throws_runtime_error(locmaf, "unsupported LOCMAF version must be refused");
        locmaf.tracks[0].packaging = "cmaf";
        ok &= throws_runtime_error(locmaf, "CMAF must not carry locmafVersion");
        locmaf.tracks[0].locmaf_version.reset();
        locmaf.tracks[0].custom_fields["locmafVersion"] = "\"0.3\"";
        ok &= throws_runtime_error(locmaf, "custom fields must not bypass LOCMAF version validation");
        TrackDescription description;
        description.track_name = "locmaf-video";
        description.packaging = "locmaf";
        description.handler_type = "vide";
        ok &= expect(make_msf_track(description, true).locmaf_version == "0.3",
                     "shared track factory must signal LOCMAF version");
        description.locmaf_version = LocmafVersion::k04;
        const auto v04 = make_msf_track(description, true);
        ok &= expect(!v04.locmaf_version.has_value() && v04.packaging_metadata == "version=0.4",
                     "shared track factory must signal LOCMAF 0.4 in packagingMetadata");
    }
    {
        // LOCMAF-02 section 5: 0.4 is the packagingMetadata version key, an MSF-02
        // field, and every locmaf track needs initRef.
        MsfCatalog v04;
        v04.version = std::string(msf_version_string(MsfVersion::k02));
        MsfTrack track;
        track.name = "video";
        track.packaging = "locmaf";
        track.role = "video";
        track.is_live = true;
        track.codec = "avc1.640028";
        track.bitrate = 5000000;
        track.framerate = 30.0;
        track.packaging_metadata = "version=0.4";
        v04.tracks.push_back(track);
        ok &= throws_runtime_error(v04, "LOCMAF 0.4 must require initRef");
        attach_init_data(v04, v04.tracks[0], "video", "AAAA");
        ok &= expect_contains(serialize_catalog(v04), "\"packagingMetadata\":\"version=0.4\"",
                              "LOCMAF 0.4 must serialize its packagingMetadata version");
        ok &= expect_not_contains(serialize_catalog(v04), "locmafVersion", "LOCMAF 0.4 must not carry locmafVersion");
        v04.tracks[0].packaging_metadata = "future=1;version=0.4;version=0.5";
        ok &= serializes_cleanly(v04, "the first version key wins and other keys are ignored");
        for (const std::string metadata : {"version=0.5", "future=1", "version", "Version=0.4"}) {
            v04.tracks[0].packaging_metadata = metadata;
            ok &= throws_runtime_error(v04, "LOCMAF must refuse packagingMetadata \"" + metadata + "\"");
        }
        v04.tracks[0].packaging_metadata = "version=0.4";
        v04.tracks[0].locmaf_version = "0.3";
        ok &= throws_runtime_error(v04, "LOCMAF must refuse both version signals");
        v04.tracks[0].packaging_metadata.reset();
        ok &= serializes_cleanly(v04, "LOCMAF 0.3 still serializes under draft-02");
        auto under01 = v04;
        under01.version = std::string(msf_version_string(MsfVersion::k01));
        under01.tracks[0].locmaf_version.reset();
        under01.tracks[0].packaging_metadata = "version=0.4";
        ok &= throws_runtime_error(under01, "LOCMAF 0.4 must be refused under MSF-01");
        v04.tracks[0].locmaf_version.reset();
        v04.tracks[0].packaging = "cmaf";
        v04.tracks[0].packaging_metadata = "version=0.4";
        ok &= serializes_cleanly(v04, "other packagings define their own packagingMetadata keys");
    }

    const std::string json = serialize_catalog(minimal);
    ok &= expect_contains(json, "\"version\":\"1\"", "expected version as a JSON string");
    ok &= expect_not_contains(json, "\"version\":1", "expected no numeric version");
    ok &= expect_not_contains(json, "\"format\"", "expected no non-spec format field");
    ok &= expect_not_contains(json, "\"id\":", "expected no non-spec track id field");
    ok &= expect_contains(json, "\"packaging\":\"cmaf\"", "expected cmaf packaging");
    ok &= expect_contains(json, "\"bitrate\":5000000", "expected bitrate");
    ok &= expect_contains(json, "\"framerate\":30", "expected spec framerate spelling");
    ok &= expect_not_contains(json, "\"frameRate\"", "expected no legacy frameRate spelling");

    // Test: duplicate name within publishTracks
    MsfCatalog dup_pub;
    MsfTrack pub1;
    pub1.name = "pub";
    pub1.packaging = "cmaf";
    pub1.is_live = true;
    MsfTrack pub2;
    pub2.name = "pub";
    pub2.packaging = "cmaf";
    pub2.is_live = true;
    dup_pub.publish_tracks.push_back(pub1);
    dup_pub.publish_tracks.push_back(pub2);
    ok &= throws_runtime_error(dup_pub, "duplicate name in publishTracks should throw");

    // Test: dangling initRef in publishTracks
    MsfCatalog dangling_pub;
    MsfTrack pub_track;
    pub_track.name = "pub_with_ref";
    pub_track.packaging = "cmaf";
    pub_track.is_live = true;
    pub_track.init_ref = "nonexistent";
    dangling_pub.publish_tracks.push_back(pub_track);
    ok &= throws_runtime_error(dangling_pub, "dangling initRef in publishTracks should throw");

    // Test: cross-array name collision (same name+namespace in both tracks and publishTracks)
    MsfCatalog cross_collision;
    MsfTrack track1;
    track1.name = "shared";
    track1.packaging = "cmaf";
    track1.is_live = true;
    MsfTrack track2;
    track2.name = "shared";
    track2.packaging = "cmaf";
    track2.is_live = true;
    cross_collision.tracks.push_back(track1);
    cross_collision.publish_tracks.push_back(track2);
    ok &= throws_runtime_error(cross_collision, "cross-array name collision should throw");

    // Test: custom field named "connectionUri" should be rejected (spec-name collision)
    MsfCatalog uri_collision;
    MsfTrack uri_track;
    uri_track.name = "uri_test";
    uri_track.packaging = "cmaf";
    uri_track.is_live = true;
    uri_track.custom_fields["connectionUri"] = "\"moqt://example.com\"";
    uri_collision.tracks.push_back(uri_track);
    ok &= throws_runtime_error(uri_collision, "custom field \"connectionUri\" should collide with spec name");

    // CMSF section 5.1: simulcast video with a shared altGroup, plus audio,
    // with initialization data carried by initDataList and referenced by initRef.
    MsfCatalog simulcast;
    simulcast.generated_at_ms = 1746104606044ULL;

    for (const auto& quality : {std::string("hd"), std::string("md"), std::string("sd")}) {
        MsfTrack alt;
        alt.name = quality;
        alt.packaging = "cmaf";
        alt.role = "video";
        alt.is_live = true;
        alt.render_group = 1;
        alt.alt_group = 1;
        alt.target_latency_ms = 2000;
        alt.init_ref = "init-" + quality;
        alt.codec = "avc1.640028";
        alt.bitrate = 5000000;
        alt.framerate = 30.0;
        alt.width = 1920;
        alt.height = 1080;
        simulcast.tracks.push_back(alt);
        simulcast.init_data_list.push_back(MsfInitData{.id = "init-" + quality,
                                                       .type = "inline",
                                                       .data = "AAAAHGZ0eXBjbWYy"});
    }

    MsfTrack audio;
    audio.name = "audio";
    audio.packaging = "cmaf";
    audio.role = "audio";
    audio.is_live = true;
    audio.render_group = 1;
    audio.target_latency_ms = 2000;
    audio.init_ref = "init-audio";
    audio.codec = "mp4a.40.5";
    audio.bitrate = 67071;
    audio.samplerate = 48000;
    audio.channel_config = "2";
    simulcast.tracks.push_back(audio);
    simulcast.init_data_list.push_back(MsfInitData{.id = "init-audio",
                                                   .type = "inline",
                                                   .data = "AAAAHGZ0eXBjbWYy"});

    const std::string simulcast_json = serialize_catalog(simulcast);
    ok &= expect_contains(simulcast_json, "\"generatedAt\":1746104606044", "expected generatedAt");
    ok &= expect_contains(simulcast_json, "\"altGroup\":1", "expected shared altGroup");
    ok &= expect_contains(simulcast_json, "\"initRef\":\"init-hd\"", "expected initRef");
    ok &= expect_contains(simulcast_json, "\"channelConfig\":\"2\"", "expected channelConfig as a string");
    ok &= expect_not_contains(simulcast_json, "\"channelCount\"", "expected no legacy channelCount");
    ok &= expect_contains(simulcast_json, "\"samplerate\":48000", "expected spec samplerate spelling");
    ok &= expect_not_contains(simulcast_json, "\"sampleRate\"", "expected no legacy sampleRate spelling");
    ok &= expect_not_contains(simulcast_json, "\"initData\"", "expected no legacy inline initData");

    // MSF section 5.1.7: initDataList MUST be located after the tracks array.
    const std::size_t tracks_pos = simulcast_json.find("\"tracks\"");
    const std::size_t init_list_pos = simulcast_json.find("\"initDataList\"");
    ok &= expect(tracks_pos != std::string::npos && init_list_pos != std::string::npos,
                 "expected both tracks and initDataList present");
    ok &= expect(tracks_pos < init_list_pos, "expected initDataList to follow tracks");

    // MSF section 5.1.3: isComplete MUST NOT be included when false.
    MsfCatalog not_complete = simulcast;
    not_complete.is_complete = false;
    ok &= expect_not_contains(serialize_catalog(not_complete), "\"isComplete\"",
                              "expected isComplete omitted when false");

    // CMSF section 3.6: SAP event timeline track carries eventType and the
    // CMSF max SAP starting types (section 3.5.2).
    MsfCatalog with_sap;
    MsfTrack sap;
    sap.name = "video_sap";
    sap.packaging = "eventtimeline";
    sap.role = "eventtimeline";
    sap.is_live = true;
    sap.event_type = "org.ietf.moq.cmsf.sap";
    sap.mime_type = "application/json";
    sap.depends = {"video"};
    with_sap.tracks.push_back(sap);

    MsfTrack sapped_video;
    sapped_video.name = "video";
    sapped_video.packaging = "cmaf";
    sapped_video.role = "video";
    sapped_video.is_live = true;
    sapped_video.codec = "avc1.640028";
    sapped_video.bitrate = 5000000;
    sapped_video.max_grp_sap_starting_type = 2;
    sapped_video.max_obj_sap_starting_type = 3;
    with_sap.tracks.push_back(sapped_video);

    const std::string sap_json = serialize_catalog(with_sap);
    ok &= expect_contains(sap_json, "\"eventType\":\"org.ietf.moq.cmsf.sap\"", "expected SAP eventType");
    ok &= expect_contains(sap_json, "\"depends\":[\"video\"]", "expected depends array");
    ok &= expect_contains(sap_json, "\"maxGrpSapStartingType\":2", "expected maxGrpSapStartingType");
    ok &= expect_contains(sap_json, "\"maxObjSapStartingType\":3", "expected maxObjSapStartingType");

    // Validation: bitrate is a MUST for audio and video (section 5.2.22).
    MsfCatalog no_bitrate;
    MsfTrack bare_video;
    bare_video.name = "video";
    bare_video.packaging = "cmaf";
    bare_video.role = "video";
    bare_video.is_live = true;
    bare_video.codec = "avc1.640028";
    no_bitrate.tracks.push_back(bare_video);
    ok &= throws_runtime_error(no_bitrate, "expected throw when video track omits bitrate");

    // Validation: eventType outside eventtimeline packaging (section 5.2.5).
    MsfCatalog stray_event_type;
    MsfTrack stray = sapped_video;
    stray.event_type = "com.example.bogus";
    stray_event_type.tracks.push_back(stray);
    ok &= throws_runtime_error(stray_event_type, "expected throw for eventType on cmaf packaging");

    // Validation: trackDuration on a live track (section 5.2.35).
    MsfCatalog live_with_duration;
    MsfTrack durated = sapped_video;
    durated.track_duration_ms = 60000;
    live_with_duration.tracks.push_back(durated);
    ok &= throws_runtime_error(live_with_duration, "expected throw for trackDuration on a live track");

    // Validation: audio requires samplerate and channelConfig (5.2.28, 5.2.29).
    MsfCatalog bare_audio_catalog;
    MsfTrack bare_audio;
    bare_audio.name = "audio";
    bare_audio.packaging = "cmaf";
    bare_audio.role = "audio";
    bare_audio.is_live = true;
    bare_audio.codec = "mp4a.40.2";
    bare_audio.bitrate = 128000;
    bare_audio_catalog.tracks.push_back(bare_audio);
    ok &= throws_runtime_error(bare_audio_catalog, "expected throw when audio omits samplerate");

    // Same check, but with samplerate present and only channelConfig absent,
    // so a regression that dropped only the channelConfig half of the check
    // (5.2.29) could not pass by leaving samplerate absent too.
    MsfCatalog audio_missing_channel_config_catalog;
    MsfTrack audio_missing_channel_config = bare_audio;
    audio_missing_channel_config.samplerate = 48000;
    audio_missing_channel_config_catalog.tracks.push_back(audio_missing_channel_config);
    ok &= throws_runtime_error(audio_missing_channel_config_catalog,
                               "expected throw when audio has samplerate but omits channelConfig");

    // Validation: targetLatency and buffers are mutually exclusive (5.2.8, 5.2.9).
    MsfCatalog both_latency_forms;
    MsfTrack conflicted = sapped_video;
    conflicted.target_latency_ms = 2000;
    conflicted.buffers = MsfBuffers{.target_ms = 1500, .min_ms = std::nullopt, .max_ms = std::nullopt};
    both_latency_forms.tracks.push_back(conflicted);
    ok &= throws_runtime_error(both_latency_forms, "expected throw for targetLatency alongside buffers");

    // Validation: initRef must resolve to an initDataList entry (5.2.13).
    MsfCatalog dangling_ref;
    MsfTrack unresolved = sapped_video;
    unresolved.init_ref = "missing-init";
    dangling_ref.tracks.push_back(unresolved);
    ok &= throws_runtime_error(dangling_ref, "expected throw for initRef with no initDataList entry");

    // Validation: track names must be unique per namespace (5.2.3).
    MsfCatalog duplicated;
    duplicated.tracks.push_back(sapped_video);
    duplicated.tracks.push_back(sapped_video);
    ok &= throws_runtime_error(duplicated, "expected throw for duplicate track names in one namespace");

    // The same name in a different namespace is legal.
    MsfCatalog distinct_namespaces;
    MsfTrack ns_a = sapped_video;
    ns_a.name_space = "example.com/a";
    MsfTrack ns_b = sapped_video;
    ns_b.name_space = "example.com/b";
    distinct_namespaces.tracks.push_back(ns_a);
    distinct_namespaces.tracks.push_back(ns_b);
    ok &= expect_contains(serialize_catalog(distinct_namespaces), "\"namespace\":\"example.com/b\"",
                          "expected identical names in distinct namespaces to serialize");

    // Buffers serialize as an object with only the keys that are set.
    MsfCatalog buffered;
    MsfTrack with_buffers = sapped_video;
    with_buffers.buffers = MsfBuffers{.target_ms = 1500, .min_ms = 800, .max_ms = std::nullopt};
    buffered.tracks.push_back(with_buffers);
    const std::string buffered_json = serialize_catalog(buffered);
    ok &= expect_contains(buffered_json, "\"buffers\":{\"target\":1500,\"min\":800}",
                          "expected buffers object with only the set keys");

    // Section 5: custom fields are permitted and emitted as raw JSON.
    MsfCatalog with_custom;
    MsfTrack custom_track = sapped_video;
    custom_track.custom_fields["m2tsPacketSize"] = "188";
    custom_track.custom_fields["m2tsTimestampMode"] = "\"opaque\"";
    with_custom.tracks.push_back(custom_track);
    const std::string custom_json = serialize_catalog(with_custom);
    ok &= expect_contains(custom_json, "\"m2tsPacketSize\":188", "expected numeric custom field");
    ok &= expect_contains(custom_json, "\"m2tsTimestampMode\":\"opaque\"", "expected quoted custom field");

    // Section 5: custom field names MUST NOT collide with spec field names.
    MsfCatalog colliding;
    MsfTrack collider = sapped_video;
    collider.custom_fields["bitrate"] = "99";
    colliding.tracks.push_back(collider);
    ok &= throws_runtime_error(colliding, "expected throw for a custom field colliding with a spec name");

    // JSON escaping: control characters and quotes must not corrupt the document.
    MsfCatalog escaped;
    MsfTrack quoted = sapped_video;
    quoted.label = "cam \"A\"\n\x01";
    escaped.tracks.push_back(quoted);
    const std::string escaped_json = serialize_catalog(escaped);
    ok &= expect_contains(escaped_json, "\\\"A\\\"", "expected escaped quotes in label");
    ok &= expect_contains(escaped_json, "\\u0001", "expected escaped control character in label");

    // Bitrate precedence: btrt, then configured override, then computed,
    // then a codec-class default (design decision, Phase 1).
    TrackDescription btrt_track;
    btrt_track.handler_type = "vide";
    btrt_track.max_bitrate = 5000000;
    ok &= expect(resolve_bitrate(btrt_track, 900000, 700000) == 5000000,
                 "expected btrt to win over override and computed");

    TrackDescription no_btrt;
    no_btrt.handler_type = "vide";
    ok &= expect(resolve_bitrate(no_btrt, 900000, 700000) == 900000,
                 "expected configured override to win over computed");
    ok &= expect(resolve_bitrate(no_btrt, std::nullopt, 700000) == 700000,
                 "expected computed bitrate when no btrt or override");
    ok &= expect(resolve_bitrate(no_btrt, std::nullopt, 0) == 2000000,
                 "expected 2 Mbps video default as last resort");

    TrackDescription bare_sound;
    bare_sound.handler_type = "soun";
    ok &= expect(resolve_bitrate(bare_sound, std::nullopt, 0) == 128000,
                 "expected 128 kbps audio default as last resort");
    ok &= expect(bitrate_is_estimated(bare_sound, std::nullopt, 0),
                 "expected the codec-class default to report as estimated");
    ok &= expect(!bitrate_is_estimated(btrt_track, std::nullopt, 0),
                 "expected a btrt-derived bitrate not to report as estimated");

    // make_msf_track maps a parsed MP4 track onto the MSF track object.
    TrackDescription source_video;
    source_video.track_name = "video";
    source_video.handler_type = "vide";
    source_video.packaging = "cmaf";
    source_video.codec = "avc1.640028";
    source_video.width = 1920;
    source_video.height = 1080;
    source_video.frame_rate = 30.0;
    source_video.timescale = 90000;
    source_video.max_bitrate = 5000000;
    source_video.language = "eng";
    source_video.duration_ms = 60000;

    const MsfTrack built_live = make_msf_track(source_video, /*is_live=*/true);
    ok &= expect(built_live.role.value_or("") == "video", "expected vide handler to map to the video role");
    ok &= expect(built_live.bitrate.value_or(0) == 5000000, "expected btrt bitrate on the built track");
    ok &= expect(built_live.lang.value_or("") == "eng", "expected language mapped to lang");
    ok &= expect(built_live.render_group.value_or(0) == 1, "expected media tracks in render group 1");
    ok &= expect(!built_live.track_duration_ms.has_value(),
                 "expected no trackDuration on a live track");

    const MsfTrack built_vod = make_msf_track(source_video, /*is_live=*/false);
    ok &= expect(built_vod.track_duration_ms.value_or(0) == 60000,
                 "expected trackDuration on a non-live track");

    TrackDescription source_audio;
    source_audio.track_name = "audio";
    source_audio.handler_type = "soun";
    source_audio.packaging = "cmaf";
    source_audio.codec = "mp4a.40.2";
    source_audio.sample_rate = 48000;
    source_audio.channel_count = 2;

    const MsfTrack built_audio = make_msf_track(source_audio, /*is_live=*/true);
    ok &= expect(built_audio.role.value_or("") == "audio", "expected soun handler to map to the audio role");
    ok &= expect(built_audio.channel_config.value_or("") == "2",
                 "expected channelConfig rendered as a string");
    ok &= expect(built_audio.samplerate.value_or(0) == 48000, "expected samplerate mapped");
    ok &= expect(built_audio.bitrate.value_or(0) == 128000,
                 "expected the audio codec-class default when no rate is known");

    // Integration: a video track built by make_msf_track must satisfy
    // validate_track's invariants (bitrate is set for a/v roles).
    MsfCatalog built_video_catalog;
    built_video_catalog.tracks.push_back(built_live);
    const std::string built_video_json = serialize_catalog(built_video_catalog);
    ok &= expect_contains(built_video_json, "\"bitrate\":5000000",
                          "expected the builder's video track to serialize with its resolved bitrate");

    // Integration: a live track built from a source with a non-zero duration
    // must not carry trackDuration (5.2.35 forbids it on live tracks), and
    // the catalog must still serialize without throwing.
    MsfCatalog built_live_catalog;
    built_live_catalog.tracks.push_back(built_live);
    const std::string built_live_json = serialize_catalog(built_live_catalog);
    ok &= expect_not_contains(built_live_json, "\"trackDuration\"",
                              "expected no trackDuration in the serialized live track");

    // A meta-handler track (neither vide nor soun) gets no bitrate and no
    // renderGroup, and must still serialize -- timeline tracks take this
    // path in Task 5.
    TrackDescription source_meta;
    source_meta.track_name = "timeline";
    source_meta.handler_type = "meta";
    source_meta.packaging = "mediatimeline";

    const MsfTrack built_meta = make_msf_track(source_meta, /*is_live=*/true);
    ok &= expect(!built_meta.bitrate.has_value(), "expected no bitrate for a meta-handler track");
    ok &= expect(!built_meta.render_group.has_value(), "expected no renderGroup for a meta-handler track");
    ok &= expect(built_meta.role.value_or("") == "mediatimeline",
                 "expected mediatimeline packaging to map to the mediatimeline role");

    MsfCatalog built_meta_catalog;
    built_meta_catalog.tracks.push_back(built_meta);
    const std::string built_meta_json = serialize_catalog(built_meta_catalog);
    ok &= expect_not_contains(built_meta_json, "\"bitrate\"",
                              "expected no bitrate in the serialized meta-handler track");
    ok &= expect_not_contains(built_meta_json, "\"renderGroup\"",
                              "expected no renderGroup in the serialized meta-handler track");

    // Fix round 1: width/height are optional (5.2.26/5.2.27) and must be
    // omitted when unknown (0), not published as a literal 0x0. This matters
    // for codecs such as av01/vp09 that extract_tracks does not yet decode
    // dimensions for.
    TrackDescription source_video_no_dims;
    source_video_no_dims.track_name = "video_av1";
    source_video_no_dims.handler_type = "vide";
    source_video_no_dims.packaging = "cmaf";
    source_video_no_dims.codec = "av01.0.08M.10.0.110.09";
    source_video_no_dims.max_bitrate = 3000000;
    // width/height default to 0 (unknown).

    const MsfTrack built_no_dims = make_msf_track(source_video_no_dims, /*is_live=*/true);
    ok &= expect(!built_no_dims.width.has_value(), "expected no width when the source dimension is unknown");
    ok &= expect(!built_no_dims.height.has_value(), "expected no height when the source dimension is unknown");

    MsfCatalog no_dims_catalog;
    no_dims_catalog.tracks.push_back(built_no_dims);
    const std::string no_dims_json = serialize_catalog(no_dims_catalog);
    ok &= expect_not_contains(no_dims_json, "\"width\"", "expected no width key when the source dimension is unknown");
    ok &= expect_not_contains(no_dims_json, "\"height\"", "expected no height key when the source dimension is unknown");

    // A video track with known dimensions still emits both, with the actual values.
    ok &= expect(built_live.width.value_or(0) == 1920, "expected width mapped for a track with known dimensions");
    ok &= expect(built_live.height.value_or(0) == 1080, "expected height mapped for a track with known dimensions");
    ok &= expect_contains(built_video_json, "\"width\":1920", "expected width value in the serialized track");
    ok &= expect_contains(built_video_json, "\"height\":1080", "expected height value in the serialized track");

    // samplerate/channelConfig stay unconditional even when the sample rate is
    // unknown: validate_track makes both MUST-present for audio, so gating
    // them (unlike width/height) would turn a genuinely-unknown value into a
    // serialization throw instead of a graceful (if uninformative) 0.
    TrackDescription source_audio_no_rate;
    source_audio_no_rate.track_name = "audio_no_rate";
    source_audio_no_rate.handler_type = "soun";
    source_audio_no_rate.packaging = "cmaf";
    source_audio_no_rate.codec = "mp4a.40.2";
    source_audio_no_rate.channel_count = 2;
    // sample_rate defaults to 0 (unknown).

    const MsfTrack built_audio_no_rate = make_msf_track(source_audio_no_rate, /*is_live=*/true);
    MsfCatalog no_rate_catalog;
    no_rate_catalog.tracks.push_back(built_audio_no_rate);
    const std::string no_rate_json = serialize_catalog(no_rate_catalog);
    ok &= expect_contains(no_rate_json, "\"samplerate\":0",
                          "expected samplerate:0 to serialize rather than throw when the rate is unknown");
    ok &= expect_contains(no_rate_json, "\"channelConfig\":\"2\"",
                          "expected channelConfig to still serialize alongside an unknown samplerate");

    // MSF 11.3: ending a live broadcast.
    MsfCatalog live_now;
    live_now.generated_at_ms = 1751000000000ULL;
    MsfTrack live_v;
    live_v.name = "video";
    live_v.packaging = "cmaf";
    live_v.role = "video";
    live_v.is_live = true;
    live_v.codec = "avc1.640028";
    live_v.bitrate = 5000000;
    live_now.tracks.push_back(live_v);
    MsfTrack live_a;
    live_a.name = "audio";
    live_a.packaging = "cmaf";
    live_a.role = "audio";
    live_a.is_live = true;
    live_a.codec = "mp4a.40.2";
    live_a.bitrate = 128000;
    live_a.samplerate = 48000;
    live_a.channel_config = "2";
    live_now.tracks.push_back(live_a);

    // Converting to VOD: isLive flips to false AND trackDuration is added in
    // the same rebuild. Doing it in two steps would throw, because
    // validate_track rejects is_live together with track_duration_ms.
    const std::map<std::string, std::uint64_t> durations{{"video", 60000}, {"audio", 60000}};
    const MsfCatalog vod_cat =
        make_end_broadcast_catalog(live_now, EndBroadcastMode::kConvertToVod, durations);
    const std::string vod_json = serialize_catalog(vod_cat);
    ok &= expect_contains(vod_json, "\"isLive\":false", "expected VOD conversion to clear isLive");
    ok &= expect_contains(vod_json, "\"trackDuration\":60000", "expected trackDuration on VOD conversion");
    ok &= expect_not_contains(vod_json, "\"isLive\":true", "expected no track left live after conversion");
    ok &= expect_not_contains(vod_json, "\"generatedAt\":",
                              "expected generatedAt dropped on VOD conversion (MSF 5.1.2)");
    ok &= expect_not_contains(vod_json, "\"isComplete\"",
                              "expected no isComplete on a VOD conversion");

    // Terminating permanently: isComplete true and an EMPTY tracks array.
    const MsfCatalog term_cat =
        make_end_broadcast_catalog(live_now, EndBroadcastMode::kTerminate, {});
    const std::string term_json = serialize_catalog(term_cat);
    ok &= expect_contains(term_json, "\"isComplete\":true", "expected isComplete on termination");
    ok &= expect_contains(term_json, "\"tracks\":[]", "expected an empty tracks array on termination");
    ok &= expect_not_contains(term_json, "\"video\"", "expected no track entries after termination");

    // A track with no duration supplied still converts, just without the field.
    const MsfCatalog partial_cat = make_end_broadcast_catalog(
        live_now, EndBroadcastMode::kConvertToVod, {{"video", 60000}});
    const std::string partial_json = serialize_catalog(partial_cat);
    // Verify each track's properties specifically, not just that they exist somewhere.
    // Find the audio track object by locating its name field and extracting the
    // surrounding braces. The audio track is after the video track in the array.
    const size_t audio_name_pos = partial_json.find("\"name\":\"audio\"");
    ok &= expect(audio_name_pos != std::string::npos, "expected audio track in partial catalog");
    if (audio_name_pos != std::string::npos) {
        // Find the start of this track object by searching backward for an opening brace.
        size_t track_start = partial_json.rfind('{', audio_name_pos);
        // Find the end by searching forward for a closing brace.
        size_t track_end = partial_json.find('}', audio_name_pos);
        ok &= expect(track_start != std::string::npos && track_end != std::string::npos,
                     "expected to locate the audio track object braces");
        if (track_start != std::string::npos && track_end != std::string::npos) {
            std::string audio_track = partial_json.substr(track_start, track_end - track_start + 1);
            // Audio track must have isLive:false
            ok &= expect_contains(audio_track, "\"isLive\":false",
                                  "expected audio track marked isLive:false");
            // Audio track must NOT have trackDuration (it was not in the map)
            ok &= expect_not_contains(audio_track, "\"trackDuration\"",
                                      "expected audio track to have no trackDuration (not in map)");
        }
    }
    // Video track must have trackDuration:60000 (it was in the map)
    ok &= expect_contains(partial_json, "\"name\":\"video\"", "expected video track present");
    const size_t video_name_pos = partial_json.find("\"name\":\"video\"");
    if (video_name_pos != std::string::npos) {
        // Extract the video track similarly
        size_t track_start = partial_json.rfind('{', video_name_pos);
        size_t track_end = partial_json.find('}', video_name_pos);
        ok &= expect(track_start != std::string::npos && track_end != std::string::npos,
                     "expected to locate the video track object braces");
        if (track_start != std::string::npos && track_end != std::string::npos) {
            std::string video_track = partial_json.substr(track_start, track_end - track_start + 1);
            ok &= expect_contains(video_track, "\"trackDuration\":60000",
                                  "expected video track to have trackDuration:60000");
            ok &= expect_contains(video_track, "\"isLive\":false",
                                  "expected video track marked isLive:false");
        }
    }
    // Globally: no "isLive":true should remain anywhere
    ok &= expect_not_contains(partial_json, "\"isLive\":true",
                              "expected no live tracks in partial VOD conversion");

    // MSF section 5: object 0 of every group holds an independent catalog,
    // and all catalog objects map to sub-group 0.
    CatalogPublisher pub;
    const auto first = pub.publish(live_now);
    ok &= expect(first.size() == 1, "expected one object for the first catalog");
    ok &= expect(first[0].group_id == 0, "expected the first catalog in group 0");
    ok &= expect(first[0].object_id == 0, "expected the first catalog at object 0");
    ok &= expect(first[0].subgroup_id == 0, "expected all catalog objects in sub-group 0");
    ok &= expect_contains(first[0].payload, "\"version\":\"1\"", "expected a serialized catalog");

    // Republishing an unchanged catalog emits nothing.
    const auto unchanged = pub.publish(live_now);
    ok &= expect(unchanged.empty(), "expected no objects when the catalog is unchanged");

    // Ending the broadcast emits one independent catalog in a NEW group.
    const auto ended = pub.end_broadcast(EndBroadcastMode::kTerminate, {});
    ok &= expect(ended.size() == 1, "expected one object for the end-of-broadcast catalog");
    ok &= expect(ended[0].group_id == 1, "expected the final catalog in a new group");
    ok &= expect(ended[0].object_id == 0, "expected the final catalog at object 0");
    ok &= expect_contains(ended[0].payload, "\"isComplete\":true", "expected isComplete on termination");
    ok &= expect(pub.ended(), "expected the publisher to report the broadcast ended");

    // Section 5.1.3 and 5.2.7 are one-way transitions: nothing may follow.
    bool threw_after_end = false;
    try {
        (void)pub.publish(live_now);
    } catch (const std::runtime_error&) {
        threw_after_end = true;
    }
    ok &= expect(threw_after_end, "expected publishing after end_broadcast to throw");

    // end_broadcast is itself a one-way transition: a second call must also throw.
    bool threw_second_end = false;
    try {
        (void)pub.end_broadcast(EndBroadcastMode::kTerminate, {});
    } catch (const std::runtime_error&) {
        threw_second_end = true;
    }
    ok &= expect(threw_second_end, "expected a second end_broadcast call to throw");

    // Section 5: cache-expiry republication re-emits the SAME catalog as a
    // fresh independent copy in a new group, at object 0.
    CatalogPublisher rpub;
    const auto r1 = rpub.publish(live_now);
    ok &= expect(r1.size() == 1, "expected the initial catalog");
    ok &= expect(r1[0].group_id == 0 && r1[0].object_id == 0,
                 "expected the initial catalog at group 0 object 0");

    const auto r2 = rpub.force_independent();
    ok &= expect(r2.size() == 1, "expected a republished catalog");
    ok &= expect(r2[0].group_id == 1, "expected the republished catalog in the next group");
    ok &= expect(r2[0].object_id == 0, "expected the republished catalog at object 0");
    ok &= expect(r2[0].subgroup_id == 0, "expected all catalog objects in sub-group 0");
    ok &= expect(r2[0].payload == r1[0].payload,
                 "expected republication to re-send identical content");

    // MoqTransport section 2.5: a restarted publisher starts its catalog
    // groups at a chosen initial Group ID, and reset() returns there.
    {
        constexpr std::uint64_t kInitial = 1700000000000ULL;
        CatalogPublisher base_pub;
        base_pub.set_initial_group_id(kInitial);
        ok &= expect(base_pub.next_group_id() == kInitial, "expected the next catalog group at the initial ID");
        const auto b1 = base_pub.publish(live_now);
        ok &= expect(b1.size() == 1 && b1[0].group_id == kInitial && b1[0].object_id == 0,
                     "expected the first catalog at the initial Group ID, object 0");
        auto changed = live_now;
        changed.tracks.pop_back();
        const auto delta = base_pub.publish(changed);
        ok &= expect(delta.size() == 1 && delta[0].group_id == kInitial && delta[0].object_id == 1,
                     "expected a delta to stay in the initial group");
        const auto b2 = base_pub.force_independent();
        ok &= expect(b2.size() == 1 && b2[0].group_id == kInitial + 1,
                     "expected republication in the group after the initial one");
        base_pub.reset();
        const auto b3 = base_pub.publish(live_now);
        ok &= expect(b3.size() == 1 && b3[0].group_id == kInitial,
                     "expected reset() to keep the initial Group ID");

        // After a catalog is out, a late set_initial_group_id() must not move
        // the live group: deltas keep attaching to it and republication
        // continues from it. Only reset() applies the new value.
        CatalogPublisher late_pub;
        (void)late_pub.publish(live_now);
        late_pub.set_initial_group_id(kInitial);
        ok &= expect(late_pub.next_group_id() == 1, "expected a late initial Group ID not to move the live group");
        const auto late_republish = late_pub.force_independent();
        ok &= expect(late_republish.size() == 1 && late_republish[0].group_id == 1,
                     "expected republication to continue from the live group");
        late_pub.reset();
        ok &= expect(late_pub.next_group_id() == kInitial, "expected reset() to apply the late initial Group ID");

        CatalogPublisher exhausted_pub;
        exhausted_pub.set_initial_group_id(kMaxGroupId);
        ok &= expect(exhausted_pub.publish(live_now)[0].group_id == kMaxGroupId,
                     "expected a catalog at Group ID 2^62-1");
        bool threw_exhausted = false;
        try {
            (void)exhausted_pub.force_independent();
        } catch (const std::runtime_error&) {
            threw_exhausted = true;
        }
        ok &= expect(threw_exhausted, "expected a catalog group past 2^62-1 to throw");
    }

    // A republish before anything has been published emits nothing rather
    // than serializing an empty catalog.
    CatalogPublisher empty_pub;
    ok &= expect(empty_pub.force_independent().empty(),
                 "expected no republication before the first publish");

    // force_independent is refused after the broadcast ends, like publish().
    CatalogPublisher done_pub;
    (void)done_pub.publish(live_now);
    (void)done_pub.end_broadcast(EndBroadcastMode::kTerminate, {});
    bool threw_force = false;
    try {
        (void)done_pub.force_independent();
    } catch (const std::runtime_error&) {
        threw_force = true;
    }
    ok &= expect(threw_force, "expected force_independent to throw after end_broadcast");

    // Fix round 2: prove tracks_equal is sensitive to fields that a hand-rolled
    // comparison could easily omit. Each case publishes a catalog, then
    // publishes a copy differing in exactly one field, and expects a new
    // object -- a silent no-op here would mean a real change never reaches
    // subscribers, which is the worst failure mode this class has.
    {
        // buffers.target_ms changed, with the optional engaged on both sides:
        // this specifically catches a comparison that only checks has_value().
        CatalogPublisher buffers_pub;
        MsfCatalog buffers_a;
        MsfTrack buffers_track_a = sapped_video;
        buffers_track_a.buffers = MsfBuffers{.target_ms = 1500, .min_ms = 800, .max_ms = std::nullopt};
        buffers_a.tracks.push_back(buffers_track_a);
        const auto buffers_first = buffers_pub.publish(buffers_a);
        ok &= expect(buffers_first.size() == 1, "expected the first buffers catalog to publish");

        MsfCatalog buffers_b = buffers_a;
        buffers_b.tracks[0].buffers->target_ms = 2000;
        const auto buffers_second = buffers_pub.publish(buffers_b);
        ok &= expect(!buffers_second.empty(),
                     "expected a change to buffers.target_ms to trigger a republish");
    }

    {
        // A custom_fields entry's value changed.
        CatalogPublisher custom_pub;
        MsfCatalog custom_a;
        MsfTrack custom_track_a = sapped_video;
        custom_track_a.custom_fields["m2tsPacketSize"] = "188";
        custom_a.tracks.push_back(custom_track_a);
        const auto custom_first = custom_pub.publish(custom_a);
        ok &= expect(custom_first.size() == 1, "expected the first custom_fields catalog to publish");

        MsfCatalog custom_b = custom_a;
        custom_b.tracks[0].custom_fields["m2tsPacketSize"] = "204";
        const auto custom_second = custom_pub.publish(custom_b);
        ok &= expect(!custom_second.empty(),
                     "expected a change to a custom_fields value to trigger a republish");
    }

    {
        // A depends entry changed.
        CatalogPublisher depends_pub;
        MsfCatalog depends_a;
        depends_a.tracks.push_back(sap);  // sap.depends == {"video"}
        const auto depends_first = depends_pub.publish(depends_a);
        ok &= expect(depends_first.size() == 1, "expected the first depends catalog to publish");

        MsfCatalog depends_b = depends_a;
        depends_b.tracks[0].depends = {"audio"};
        const auto depends_second = depends_pub.publish(depends_b);
        ok &= expect(!depends_second.empty(),
                     "expected a change to a depends entry to trigger a republish");
    }

    {
        // max_grp_sap_starting_type changed.
        CatalogPublisher sap_pub;
        MsfCatalog sap_a;
        sap_a.tracks.push_back(sapped_video);  // max_grp_sap_starting_type == 2
        const auto sap_first = sap_pub.publish(sap_a);
        ok &= expect(sap_first.size() == 1, "expected the first SAP-type catalog to publish");

        MsfCatalog sap_b = sap_a;
        sap_b.tracks[0].max_grp_sap_starting_type = 3;
        const auto sap_second = sap_pub.publish(sap_b);
        ok &= expect(!sap_second.empty(),
                     "expected a change to max_grp_sap_starting_type to trigger a republish");
    }

    // Adding a track produces a delta at object ID 1 of the CURRENT group.
    CatalogPublisher dpub;
    (void)dpub.publish(live_now);
    MsfCatalog plus_one = live_now;
    MsfTrack extra;
    extra.name = "video-low";
    extra.packaging = "cmaf";
    extra.role = "video";
    extra.is_live = true;
    extra.codec = "avc1.64000d";
    extra.bitrate = 500000;
    plus_one.tracks.push_back(extra);

    const auto added = dpub.publish(plus_one);
    ok &= expect(added.size() == 1, "expected one object for an add delta");
    ok &= expect(added[0].group_id == 0, "expected the delta to stay in the current group");
    ok &= expect(added[0].object_id == 1, "expected the delta at object ID 1");
    ok &= expect_contains(added[0].payload, "\"deltaUpdate\"", "expected a deltaUpdate field");
    ok &= expect_contains(added[0].payload, "\"op\":\"add\"", "expected an add operation");
    ok &= expect_contains(added[0].payload, "\"video-low\"", "expected the added track name");
    // Section 5.3 forbids a ROOT-level tracks field (5.1.4) and a version
    // field (5.1.1). It does NOT forbid the per-operation "tracks" array,
    // which section 5.1.6 REQUIRES inside every delta operation. So assert
    // the root has no tracks, not that the string never appears.
    ok &= expect(added[0].payload.rfind("{\"deltaUpdate\":[", 0) == 0,
                 "expected a delta payload to open directly with deltaUpdate");
    const std::size_t delta_pos = added[0].payload.find("\"deltaUpdate\":");
    const std::size_t first_tracks_pos = added[0].payload.find("\"tracks\":");
    ok &= expect(delta_pos != std::string::npos && first_tracks_pos != std::string::npos &&
                     first_tracks_pos > delta_pos,
                 "expected every tracks field to sit inside deltaUpdate, never at the root");
    ok &= expect_not_contains(added[0].payload, "\"version\":", "expected no version field in a delta");

    // Removing a track produces a remove carrying only name (and namespace).
    const auto removed = dpub.publish(live_now);
    ok &= expect(removed.size() == 1, "expected one object for a remove delta");
    ok &= expect(removed[0].object_id == 2, "expected the second delta at object ID 2");
    ok &= expect_contains(removed[0].payload, "\"op\":\"remove\"", "expected a remove operation");
    ok &= expect_contains(removed[0].payload, "\"video-low\"", "expected the removed track name");
    ok &= expect_not_contains(removed[0].payload, "\"bitrate\"",
                              "expected a remove entry to carry no attributes (MSF 5.1.6)");

    // Section 5.1.6: a remove entry's track object MUST include name, MAY
    // include namespace, and MUST NOT hold any other field. The differ
    // builds remove ops from previously-published tracks, which are
    // complete, so it is the serializer's narrowing (not the input) that
    // enforces this. Slice the remove op's track object out of the payload
    // and check its exact contents.
    {
        const std::size_t name_pos = removed[0].payload.find("\"name\":\"video-low\"");
        ok &= expect(name_pos != std::string::npos, "expected the removed track's name in the payload");
        const std::size_t track_start = removed[0].payload.rfind('{', name_pos);
        const std::size_t track_end = removed[0].payload.find('}', name_pos);
        ok &= expect(track_start != std::string::npos && track_end != std::string::npos,
                     "expected to locate the remove entry's track object braces");
        if (track_start != std::string::npos && track_end != std::string::npos) {
            const std::string remove_track =
                removed[0].payload.substr(track_start, track_end - track_start + 1);
            ok &= expect_contains(remove_track, "\"name\":\"video-low\"",
                                  "expected the remove entry to carry its track name");
            ok &= expect_not_contains(remove_track, "\"bitrate\"",
                                      "expected the remove entry to carry no bitrate");
            ok &= expect_not_contains(remove_track, "\"codec\"",
                                      "expected the remove entry to carry no codec");
            ok &= expect_not_contains(remove_track, "\"packaging\"",
                                      "expected the remove entry to carry no packaging");
        }
    }

    // Section 5.3 freezes attributes once a tuple is declared, so an attribute
    // change CANNOT be a delta. It must fall back to a full independent
    // catalog in a new group; emitting nothing would strand subscribers.
    MsfCatalog changed = live_now;
    changed.tracks[0].bitrate = 9000000;
    const auto rebuilt = dpub.publish(changed);
    ok &= expect(rebuilt.size() == 1, "expected one object for an attribute change");
    ok &= expect(rebuilt[0].object_id == 0, "expected an independent catalog, not a delta");
    ok &= expect(rebuilt[0].group_id == 1, "expected the rebuild in a new group");
    ok &= expect_contains(rebuilt[0].payload, "\"tracks\":", "expected a full catalog");
    ok &= expect_contains(rebuilt[0].payload, "\"bitrate\":9000000", "expected the new attribute");

    // Coordinator review finding: the test above changes ONLY an existing
    // track's attribute, with no simultaneous add or remove. If the section
    // 5.3 fallback branch were deleted outright, that track would be counted
    // as neither added nor removed, so `added` and `removed` would both stay
    // empty, and control would reach the unrelated
    // "(added.empty() && removed.empty())" branch -- which emits the SAME
    // full independent catalog at the same object_id/group_id. The test
    // above cannot distinguish the fallback existing from it being deleted.
    // Combine an attribute change with a simultaneous add so the two code
    // paths diverge: without the fallback, `added` is non-empty, so this
    // would emit a delta carrying only the add -- silently dropping the
    // bitrate change and stranding subscribers on stale attributes.
    CatalogPublisher dpub2;
    (void)dpub2.publish(live_now);
    MsfCatalog changed_and_added = live_now;
    changed_and_added.tracks[0].bitrate = 9000000;
    changed_and_added.tracks.push_back(extra);
    const auto combined = dpub2.publish(changed_and_added);
    ok &= expect(combined.size() == 1, "expected one object");
    ok &= expect(combined[0].object_id == 0,
                 "expected a full independent catalog, not a delta carrying only the add");
    ok &= expect_contains(combined[0].payload, "\"tracks\":",
                          "expected a full catalog with a root tracks array");
    ok &= expect_contains(combined[0].payload, "\"bitrate\":9000000",
                          "expected the changed attribute to reach the wire");
    ok &= expect_not_contains(combined[0].payload, "\"deltaUpdate\"",
                              "expected no delta when an attribute changed");

    // Section 5.3: bound the deltas a joining subscriber must process.
    CatalogPublisher bounded;
    bounded.set_max_deltas_per_group(1);
    (void)bounded.publish(live_now);
    MsfCatalog b2 = live_now;
    b2.tracks.push_back(extra);
    const auto b_delta = bounded.publish(b2);
    ok &= expect(b_delta[0].object_id == 1, "expected the first delta at object 1");
    MsfCatalog b3 = b2;
    MsfTrack extra2 = extra;
    extra2.name = "video-mid";
    b3.tracks.push_back(extra2);
    const auto b_forced = bounded.publish(b3);
    ok &= expect(b_forced[0].object_id == 0, "expected the bound to force an independent catalog");
    ok &= expect(b_forced[0].group_id == 1, "expected the forced catalog in a new group");

    // Final review finding M2: neither counter reset in emit_independent was
    // covered for a SUBSEQUENT independent catalog (only the very first
    // independent catalog of a fresh CatalogPublisher was exercised
    // elsewhere, where both counters start at their already-correct default
    // values, so a missing reset there is invisible). Force a SECOND
    // independent catalog via force_independent() after a delta has already
    // advanced both next_object_id_ and deltas_in_group_ off their defaults,
    // then take one more delta and check where it lands. Using
    // set_max_deltas_per_group(1) makes a single assertion close both
    // mutations the reviewer found pass the suite unmodified: object_id == 2
    // would mean next_object_id_ was not reset to 1, and object_id == 0
    // (forced to another independent catalog instead of a delta) would mean
    // deltas_in_group_ was not reset to 0 -- either mutation is caught by
    // asserting object_id == 1 alone.
    {
        CatalogPublisher m2_pub;
        m2_pub.set_max_deltas_per_group(1);
        (void)m2_pub.publish(live_now);  // group 0, object 0
        MsfCatalog m2_plus_one = live_now;
        m2_plus_one.tracks.push_back(extra);
        const auto m2_delta1 = m2_pub.publish(m2_plus_one);  // delta: group 0, object 1
        ok &= expect(m2_delta1.size() == 1 && m2_delta1[0].group_id == 0 && m2_delta1[0].object_id == 1,
                     "expected the first delta at group 0, object 1");

        const auto m2_forced = m2_pub.force_independent();  // re-emit as independent in group 1
        ok &= expect(m2_forced.size() == 1 && m2_forced[0].group_id == 1 && m2_forced[0].object_id == 0,
                     "expected force_independent to start a new group at object 0");

        MsfCatalog m2_plus_two = m2_plus_one;
        MsfTrack extra2 = extra;
        extra2.name = "video-low2";
        m2_plus_two.tracks.push_back(extra2);
        const auto m2_delta2 = m2_pub.publish(m2_plus_two);
        ok &= expect(m2_delta2.size() == 1, "expected one object for the delta after the forced group");
        if (m2_delta2.size() == 1) {
            ok &= expect(m2_delta2[0].group_id == 1,
                         "expected the post-force delta to stay in the forced group");
            ok &= expect(m2_delta2[0].object_id == 1,
                         "expected the post-force delta at object ID 1, proving both "
                         "next_object_id_ and deltas_in_group_ were reset when force_independent "
                         "started the new group");
        }
    }

    // Self-review finding: the delta path diffs desired.tracks through a
    // std::map keyed by namespace+name, which never runs desired through
    // validate_catalog the way the full-independent path does via
    // serialize_catalog. A desired catalog with a duplicate namespace+name
    // tuple must still throw, not be silently coalesced by std::map::emplace
    // into a single entry. The duplicate is paired with a genuinely new
    // track so the diff's added list is non-empty and the "no diff at all"
    // fallback (which happens to validate too, masking this bug) is not
    // what catches it -- only an explicit validate_catalog(desired) call
    // does.
    {
        CatalogPublisher dup_pub;
        (void)dup_pub.publish(live_now);
        MsfCatalog dup_desired = live_now;
        MsfTrack dup_of_video = live_now.tracks[0];
        dup_desired.tracks.push_back(dup_of_video);  // duplicate "video" entry, no namespace
        dup_desired.tracks.push_back(extra);         // plus a genuinely new track ("video-low")
        bool threw_on_duplicate = false;
        try {
            (void)dup_pub.publish(dup_desired);
        } catch (const std::runtime_error&) {
            threw_on_duplicate = true;
        }
        ok &= expect(threw_on_duplicate,
                     "expected a duplicate namespace+name tuple to throw even on the delta path");
    }

    // Self-review finding: a same-size publishTracks change happening in the
    // SAME publish() call as a track add/remove must still force a full
    // catalog. A size-only or track-only check would silently drop the
    // publishTracks change while still advancing `last_`, so it would never
    // reach the wire.
    {
        CatalogPublisher pt_pub;
        MsfCatalog pt_a = live_now;
        MsfTrack pub_v1;
        pub_v1.name = "upload";
        pub_v1.packaging = "cmaf";
        pub_v1.is_live = true;
        pt_a.publish_tracks.push_back(pub_v1);
        (void)pt_pub.publish(pt_a);

        MsfCatalog pt_b = pt_a;
        pt_b.tracks.push_back(extra);          // a track add, which alone would be a valid delta
        pt_b.publish_tracks[0].label = "new";  // same-size publishTracks, different content
        const auto pt_result = pt_pub.publish(pt_b);
        ok &= expect(pt_result.size() == 1, "expected one object when tracks and publishTracks both change");
        ok &= expect(pt_result[0].object_id == 0,
                     "expected a publishTracks content change to force a full catalog, not a delta");
        ok &= expect_contains(pt_result[0].payload, "\"label\":\"new\"",
                              "expected the publishTracks change to actually reach the wire");
    }

    // Self-review finding: same as above, but for a same-size initDataList
    // whose content differs.
    {
        CatalogPublisher id_pub;
        MsfCatalog id_a = live_now;
        id_a.tracks[0].init_ref = "init-video";
        id_a.init_data_list.push_back(MsfInitData{.id = "init-video", .type = "inline", .data = "AAAA"});
        (void)id_pub.publish(id_a);

        MsfCatalog id_b = id_a;
        id_b.tracks.push_back(extra);           // a track add, which alone would be a valid delta
        id_b.init_data_list[0].data = "BBBB";   // same-size initDataList, different content
        const auto id_result = id_pub.publish(id_b);
        ok &= expect(id_result.size() == 1, "expected one object when tracks and initDataList both change");
        ok &= expect(id_result[0].object_id == 0,
                     "expected an initDataList content change to force a full catalog, not a delta");
        ok &= expect_contains(id_result[0].payload, "\"data\":\"BBBB\"",
                              "expected the initDataList change to actually reach the wire");
    }

    // Final review finding I4: emit_independent used to advance
    // next_group_id_ (and reset next_object_id_/deltars_in_group_) BEFORE
    // calling serialize_catalog, which can throw (write_track's per-track
    // checks run inside the serializer; validate_catalog does not call
    // validate_track). A throw there used to leave next_group_id_ advanced
    // past a group whose object 0 was never actually sent, so the next
    // successful delta would land in that phantom group -- violating MSF
    // section 5. Force the failing publish() call onto the emit_independent
    // path (not the delta path) by pairing the bad add with a simultaneous
    // initDataList change, since a pure track add/remove alone takes the
    // delta path instead, which has the same counter-ordering bug for
    // next_object_id_ (also fixed) but does not touch next_group_id_.
    {
        CatalogPublisher i4_pub;
        (void)i4_pub.publish(live_now);  // group 0, successfully sent

        MsfTrack bad_video;
        bad_video.name = "video-bad";
        bad_video.packaging = "cmaf";
        bad_video.role = "video";
        bad_video.is_live = true;
        bad_video.codec = "avc1.64000e";
        // Deliberately no bitrate: a media role without one is rejected by
        // validate_track (MSF 5.2.22), which only runs inside write_track --
        // validate_catalog (called earlier in publish()) does not catch it.

        MsfCatalog bad_catalog = live_now;
        bad_catalog.tracks.push_back(bad_video);
        bad_catalog.init_data_list.push_back(
            MsfInitData{.id = "unrelated-init", .type = "inline", .data = "AAAA"});

        bool threw_on_missing_bitrate = false;
        try {
            (void)i4_pub.publish(bad_catalog);
        } catch (const std::runtime_error&) {
            threw_on_missing_bitrate = true;
        }
        ok &= expect(threw_on_missing_bitrate,
                     "expected the missing-bitrate media track to throw");

        MsfCatalog good_add = live_now;
        good_add.tracks.push_back(extra);  // a genuinely valid new track: a pure delta add
        const auto after_throw = i4_pub.publish(good_add);
        ok &= expect(after_throw.size() == 1, "expected one object for the delta after the throw");
        if (after_throw.size() == 1) {
            ok &= expect(after_throw[0].group_id == 0,
                         "expected the post-throw delta to land in the last successfully-emitted "
                         "group (0), not a phantom group next_group_id_ would have skipped to had "
                         "the failed emit_independent call already advanced the counter");
            ok &= expect(after_throw[0].object_id == 1,
                         "expected the post-throw delta at object ID 1, proving "
                         "deltas_in_group_/next_object_id_ were not disturbed by the failed attempt");
        }
    }

    // Coordinator review finding: "clone" is a deliberate non-goal (this
    // implementation emits only "add" and "remove"), and validate_catalog
    // rejects any other operation name, but nothing exercised that path.
    MsfCatalog clone_catalog;
    clone_catalog.delta_update.push_back(MsfDeltaOp{.op = "clone", .tracks = {extra}});
    ok &= throws_runtime_error(clone_catalog, "expected a \"clone\" operation to throw (unimplemented)");

    // Coordinator review finding: validate_catalog also rejects a delta
    // operation with no tracks at all.
    MsfCatalog empty_op_catalog;
    empty_op_catalog.delta_update.push_back(MsfDeltaOp{.op = "add", .tracks = {}});
    ok &= throws_runtime_error(empty_op_catalog, "expected a delta operation with no tracks to throw");

    // CMSF 4.1: protection lives at the catalog root; tracks reference it by
    // refID and MUST NOT duplicate it.
    MsfCatalog prot;
    MsfContentProtection cp;
    cp.ref_id = "1";
    cp.default_kids = {"01234567-89ab-cdef-0123-456789abcdef"};
    cp.scheme = "cbcs";
    cp.system_id = "edef8ba9-79d6-4ace-a3c8-27dcd51d21ed";
    cp.la_url = MsfUrlEntry{.url = "https://widevine.example.com/proxy", .type = std::nullopt};
    cp.pssh_base64 = "AAAAP3Bzc2gAAAAA";
    prot.content_protections.push_back(cp);

    MsfTrack prot_video;
    prot_video.name = "video";
    prot_video.packaging = "cmaf";
    prot_video.role = "video";
    prot_video.is_live = true;
    prot_video.codec = "avc1.640028";
    prot_video.bitrate = 5000000;
    prot_video.content_protection_ref_ids = {"1"};
    prot.tracks.push_back(prot_video);

    const std::string prot_json = serialize_catalog(prot);
    ok &= expect_contains(prot_json, "\"contentProtections\"", "expected root contentProtections");
    ok &= expect_contains(prot_json, "\"refID\":\"1\"", "expected refID");
    ok &= expect_contains(prot_json, "\"scheme\":\"cbcs\"", "expected the scheme");
    ok &= expect_contains(prot_json, "\"systemID\":\"edef8ba9-79d6-4ace-a3c8-27dcd51d21ed\"",
                          "expected the system ID inside drmSystem");
    ok &= expect_contains(prot_json, "\"laURL\":{\"url\":\"https://widevine.example.com/proxy\"}",
                          "expected the licence URL object");
    ok &= expect_contains(prot_json, "\"contentProtectionRefIDs\":[\"1\"]",
                          "expected the track's reference array");
    // 4.1.1: protection data MUST NOT be duplicated at track level.
    const std::size_t cp_pos = prot_json.find("\"contentProtections\"");
    const std::size_t prot_tracks_pos = prot_json.find("\"tracks\"");
    ok &= expect(cp_pos != std::string::npos && prot_tracks_pos != std::string::npos &&
                     cp_pos < prot_tracks_pos,
                 "expected contentProtections before tracks, matching the CMSF examples");
    ok &= expect(prot_json.find("\"scheme\"", prot_tracks_pos) == std::string::npos,
                 "expected no scheme duplicated inside the tracks array");

    // A dangling reference throws, mirroring the initRef rule.
    MsfCatalog dangling = prot;
    dangling.tracks[0].content_protection_ref_ids = {"missing"};
    ok &= throws_runtime_error(dangling, "expected a dangling contentProtectionRefID to throw");

    // Duplicate refIDs throw.
    MsfCatalog dup_ref = prot;
    dup_ref.content_protections.push_back(cp);
    ok &= throws_runtime_error(dup_ref, "expected duplicate refIDs to throw");

    // CMSF 4.1.1.3 allows only cenc and cbcs.
    MsfCatalog bad_scheme = prot;
    bad_scheme.content_protections[0].scheme = "rot13";
    ok &= throws_runtime_error(bad_scheme, "expected an unsupported scheme to throw");

    // 4.1.1.2 requires at least one well-formed default KID.
    MsfCatalog no_kid = prot;
    no_kid.content_protections[0].default_kids.clear();
    ok &= throws_runtime_error(no_kid, "expected an empty defaultKID list to throw");

    MsfCatalog bad_kid = prot;
    bad_kid.content_protections[0].default_kids = {"not-a-uuid"};
    ok &= throws_runtime_error(bad_kid, "expected a malformed KID to throw");

    MsfCatalog bad_system = prot;
    bad_system.content_protections[0].system_id = "nope";
    ok &= throws_runtime_error(bad_system, "expected a malformed system ID to throw");

    // An unprotected catalog emits no contentProtections key at all.
    MsfCatalog unprot;
    unprot.tracks.push_back(sapped_video);
    ok &= expect_not_contains(serialize_catalog(unprot), "\"contentProtections\"",
                              "expected no contentProtections when nothing is protected");

    // Task 6 carried-forward fix: validate_catalog checked
    // contentProtectionRefIDs for dangling references on catalog.tracks but
    // not on catalog.publish_tracks, mirroring the earlier initRef gap fixed
    // for publishTracks above.
    MsfCatalog dangling_publish_track_ref = prot;
    dangling_publish_track_ref.tracks.clear();
    MsfTrack dangling_publish_track = prot_video;
    dangling_publish_track.content_protection_ref_ids = {"missing"};
    dangling_publish_track_ref.publish_tracks.push_back(dangling_publish_track);
    ok &= throws_runtime_error(dangling_publish_track_ref,
                               "expected a dangling contentProtectionRefID on publishTracks to throw");

    // MSF 5.4.1: '%' is permitted in a catalog field value only as part of a
    // well-formed %name% variable reference.
    {
        const auto make_labelled = [](const std::string& label) {
            MsfCatalog catalog;
            MsfTrack track;
            track.name = "video";
            track.packaging = "cmaf";
            track.role = "video";
            track.is_live = true;
            track.codec = "avc1.640028";
            track.bitrate = 5000000;
            track.width = 1920;
            track.height = 1080;
            track.framerate = 30.0;
            track.label = label;
            catalog.tracks.push_back(track);
            return catalog;
        };

        ok &= serializes_cleanly(make_labelled("watermark-%viewer_id%"),
                                 "expected a well-formed variable reference to be accepted");
        ok &= serializes_cleanly(make_labelled("plain label"),
                                 "expected a label with no percent to be accepted");
        ok &= throws_runtime_error(make_labelled("100% quality"),
                                   "expected a bare percent to be refused");
        ok &= throws_runtime_error(make_labelled("%bad name%"),
                                   "expected a variable name containing a space to be refused");
        ok &= throws_runtime_error(make_labelled("%unterminated"),
                                   "expected an unterminated variable reference to be refused");
        ok &= throws_runtime_error(make_labelled("%%"),
                                   "expected an empty variable name to be refused");

        // Test hygiene: a naive "reject any string containing '%'" validator
        // would also pass every assertion above except the very first. These
        // two isolate correct %name% parsing from blanket over-rejection.
        ok &= serializes_cleanly(make_labelled("%a%%b%"),
                                 "expected two adjacent valid variable references to be accepted");
        ok &= serializes_cleanly(make_labelled("prefix-%viewer_id%-suffix"),
                                 "expected literal text surrounding a valid variable reference to be accepted");
    }

    // Deliberate deviation: URL-typed fields are exempt from the 5.4 percent
    // rule, because a license acquisition URL is legitimately percent-encoded
    // under RFC 3986. Pinned so it cannot regress silently.
    {
        MsfCatalog catalog;
        MsfTrack track;
        track.name = "video";
        track.packaging = "cmaf";
        track.role = "video";
        track.is_live = true;
        track.codec = "avc1.640028";
        track.bitrate = 5000000;
        track.width = 1920;
        track.height = 1080;
        track.framerate = 30.0;
        catalog.tracks.push_back(track);

        MsfContentProtection protection;
        protection.ref_id = "cp0";
        protection.scheme = "cenc";
        protection.default_kids = {"9eb4050d-e44b-4802-932e-27d75083e266"};
        protection.system_id = "edef8ba9-79d6-4ace-a3c8-27dcd51d21ed";
        protection.la_url = MsfUrlEntry{"https://drm.example/lic?sid=%20a"};
        catalog.content_protections.push_back(protection);
        catalog.tracks.front().content_protection_ref_ids = {"cp0"};

        ok &= serializes_cleanly(catalog,
                                 "expected a percent-encoded license URL to be accepted");
    }

    // Coordinator review finding: the field list above never mentioned
    // MsfContentProtection, MsfInitData, or MsfUrlEntry::type, so nine
    // catalog-level string fields reached the serialized catalog with no
    // percent check at all. Coverage for each below.
    {
        const auto make_base_track = []() {
            MsfTrack track;
            track.name = "video";
            track.packaging = "cmaf";
            track.role = "video";
            track.is_live = true;
            track.codec = "avc1.640028";
            track.bitrate = 5000000;
            track.width = 1920;
            track.height = 1080;
            track.framerate = 30.0;
            return track;
        };
        const auto make_base_protection = []() {
            MsfContentProtection protection;
            protection.ref_id = "cp0";
            protection.scheme = "cenc";
            protection.default_kids = {"9eb4050d-e44b-4802-932e-27d75083e266"};
            protection.system_id = "edef8ba9-79d6-4ace-a3c8-27dcd51d21ed";
            return protection;
        };

        // MsfUrlEntry::type is not a URL -- it holds values like "widevine"
        // -- so it must not inherit the url field's percent exemption merely
        // by living in the same struct. Covered for both laURL and certURL.
        {
            MsfCatalog catalog;
            MsfTrack track = make_base_track();
            track.content_protection_ref_ids = {"cp0"};
            catalog.tracks.push_back(track);
            MsfContentProtection protection = make_base_protection();
            protection.la_url = MsfUrlEntry{"https://drm.example/lic", "wide%vine"};
            catalog.content_protections.push_back(protection);
            ok &= throws_runtime_error(catalog, "expected a malformed laURL.type to be refused");
        }
        {
            MsfCatalog catalog;
            MsfTrack track = make_base_track();
            track.content_protection_ref_ids = {"cp0"};
            catalog.tracks.push_back(track);
            MsfContentProtection protection = make_base_protection();
            protection.cert_url = MsfUrlEntry{"https://drm.example/cert", "wide%vine"};
            catalog.content_protections.push_back(protection);
            ok &= throws_runtime_error(catalog, "expected a malformed certURL.type to be refused");
        }

        // MsfContentProtection::ref_id
        {
            MsfCatalog catalog;
            MsfTrack track = make_base_track();
            track.content_protection_ref_ids = {"cp%1"};
            catalog.tracks.push_back(track);
            MsfContentProtection protection = make_base_protection();
            protection.ref_id = "cp%1";
            catalog.content_protections.push_back(protection);
            ok &= throws_runtime_error(catalog, "expected a malformed contentProtections refID to be refused");
        }

        // MsfTrack::content_protection_ref_ids -- exercised on the delta
        // path, where validate_catalog does not run the dangling-reference
        // check at all (section 5.3 forbids contentProtections on a delta
        // catalog), so validate_track's per-element check is the only thing
        // that can catch a malformed reference here.
        {
            MsfCatalog catalog;
            MsfTrack track = make_base_track();
            track.content_protection_ref_ids = {"cp%bad"};
            catalog.delta_update.push_back(MsfDeltaOp{.op = "add", .tracks = {track}});
            ok &= throws_runtime_error(catalog,
                                       "expected a malformed contentProtectionRefIDs element to be refused");
        }

        // MsfContentProtection::robustness
        {
            MsfCatalog catalog;
            MsfTrack track = make_base_track();
            track.content_protection_ref_ids = {"cp0"};
            catalog.tracks.push_back(track);
            MsfContentProtection protection = make_base_protection();
            protection.robustness = "SW_SECURE_%bad";
            catalog.content_protections.push_back(protection);
            ok &= throws_runtime_error(catalog, "expected a malformed robustness value to be refused");
        }

        // MsfInitData::id and MsfInitData::type
        {
            MsfCatalog catalog;
            catalog.tracks.push_back(make_base_track());
            catalog.init_data_list.push_back(
                MsfInitData{.id = "init%bad", .type = "inline", .data = "AAAA"});
            ok &= throws_runtime_error(catalog, "expected a malformed initDataList id to be refused");
        }
        {
            MsfCatalog catalog;
            catalog.tracks.push_back(make_base_track());
            catalog.init_data_list.push_back(
                MsfInitData{.id = "init0", .type = "inline%bad", .data = "AAAA"});
            ok &= throws_runtime_error(catalog, "expected a malformed initDataList type to be refused");
        }

        // MsfCatalog::version
        {
            MsfCatalog catalog;
            catalog.version = "1%bad";
            catalog.tracks.push_back(make_base_track());
            ok &= throws_runtime_error(catalog, "expected a malformed version value to be refused");
        }

        // A delta "remove" op writes only name/namespace (section 5.1.6), via
        // write_track's own json_escape rather than validate_track, and
        // validate_catalog returns early for deltas. Nothing enforced the
        // 5.4.1 percent rule on those two fields until now: an identical
        // track on an "add" op is refused (see the contentProtectionRefIDs
        // delta-add case above), so "remove" must be too.
        {
            MsfCatalog catalog;
            MsfTrack track;
            track.name = "bad%name";
            catalog.delta_update.push_back(MsfDeltaOp{.op = "remove", .tracks = {track}});
            ok &= throws_runtime_error(
                catalog, "expected a delta remove with a malformed '%' in name to be refused");
        }
        {
            MsfCatalog catalog;
            MsfTrack track;
            track.name = "video";
            track.name_space = "bad%ns";
            catalog.delta_update.push_back(MsfDeltaOp{.op = "remove", .tracks = {track}});
            ok &= throws_runtime_error(
                catalog, "expected a delta remove with a malformed '%' in namespace to be refused");
        }
    }

    // MsfVersion selects the catalog profile: "1" is MSF-01 and "draft-02" is MSF-02.
    {
        ok &= expect(msf_version_string(MsfVersion::k01) == "1" && msf_version_string(MsfVersion::k02) == "draft-02",
                     "expected the version strings of both profiles");
        ok &= expect(msf_version_from_string("1") == MsfVersion::k01 && msf_version_from_string("draft-02") == MsfVersion::k02,
                     "expected both version strings to map back to their profile");
        ok &= expect(!msf_version_from_string("2").has_value() && !msf_version_from_string("").has_value() &&
                         !msf_version_from_string("draft-03").has_value(),
                     "expected unknown version strings to have no profile");
        MsfCatalog unknown;
        unknown.version = "draft-03";
        MsfTrack track;
        track.name = "video";
        track.packaging = "cmaf";
        track.role = "video";
        track.is_live = true;
        track.codec = "avc1.640028";
        track.bitrate = 1000000;
        unknown.tracks.push_back(track);
        ok &= throws_runtime_error(unknown, "expected a catalog with an unknown version to be refused");
        MsfCatalog two = unknown;
        two.version = std::string(msf_version_string(MsfVersion::k02));
        ok &= serializes_cleanly(two, "expected a draft-02 catalog to serialize");
        ok &= expect_contains(serialize_catalog(two), "\"version\":\"draft-02\"", "expected the draft-02 version string on the wire");
    }

    // MSF-02 field model and validation (docs/draft-ietf-moq-msf-02.txt). Every MSF-02 rule is
    // gated on the catalog version so "1" catalogs keep their behaviour.
    {
        const auto catalog_for = [](MsfVersion version) {
            MsfCatalog catalog;
            catalog.version = std::string(msf_version_string(version));
            MsfTrack video;
            video.name = "video";
            video.packaging = "cmaf";
            video.role = "video";
            video.is_live = true;
            video.render_group = 1;
            video.codec = "avc1.640028";
            video.bitrate = 1000000;
            MsfTrack audio;
            audio.name = "audio";
            audio.packaging = "cmaf";
            audio.role = "audio";
            audio.is_live = true;
            audio.render_group = 1;
            audio.codec = "mp4a.40.2";
            audio.bitrate = 128000;
            audio.samplerate = 48000;
            audio.channel_config = "2";
            catalog.tracks = {video, audio};
            return catalog;
        };
        const auto with_namespace = [&](MsfVersion version, const std::string& name_space) {
            auto catalog = catalog_for(version);
            catalog.tracks.front().name_space = name_space;
            return catalog;
        };
        std::string many(32, 'a');
        std::string thirty_two = "a";
        for (int i = 1; i < 32; ++i) thirty_two += "/a";
        const std::string thirty_three = thirty_two + "/a";
        for (const std::string bad : {std::string(), std::string("/a"), std::string("a/"), std::string("a//b"), thirty_three}) {
            ok &= throws_runtime_error(with_namespace(MsfVersion::k02, bad), "expected namespace \"" + bad + "\" to be refused under 02");
        }
        for (const std::string good : {std::string("a"), std::string("a/b"), thirty_two}) {
            ok &= serializes_cleanly(with_namespace(MsfVersion::k02, good), "expected namespace \"" + good + "\" to be accepted under 02");
        }
        ok &= serializes_cleanly(with_namespace(MsfVersion::k01, "a//b"), "expected the 01 namespace rules to be unchanged");

        // Full Track Name uniqueness: same name in different namespaces is fine.
        {
            auto catalog = catalog_for(MsfVersion::k02);
            catalog.tracks[0].name = "same";
            catalog.tracks[1].name = "same";
            catalog.tracks[0].name_space = "a";
            catalog.tracks[1].name_space = "b";
            catalog.tracks[1].role = "video";
            catalog.tracks[1].samplerate.reset();
            catalog.tracks[1].channel_config.reset();
            ok &= serializes_cleanly(catalog, "expected one name in two namespaces to be accepted");
            catalog.tracks[1].name_space = "a";
            ok &= throws_runtime_error(catalog, "expected a duplicate Full Track Name to be refused");
        }

        // depends: names and renderGroups must resolve; both kinds serialize in one array.
        {
            auto catalog = catalog_for(MsfVersion::k02);
            MsfTrack timeline;
            timeline.name = "timeline";
            timeline.packaging = "mediatimeline";
            timeline.is_live = true;
            timeline.depends = {"video"};
            timeline.depends_render_groups = {1};
            catalog.tracks.push_back(timeline);
            ok &= expect_contains(serialize_catalog(catalog), "\"depends\":[\"video\",1]",
                                  "expected depends to carry track names and renderGroups together");
            catalog.tracks.back().depends = {"nope"};
            ok &= throws_runtime_error(catalog, "expected a depends name that resolves to no track to be refused");
            catalog.tracks.back().depends = {"video"};
            catalog.tracks.back().depends_render_groups = {9};
            ok &= throws_runtime_error(catalog, "expected a depends renderGroup that resolves to no track to be refused");
            auto old = catalog_for(MsfVersion::k01);
            old.tracks.push_back(timeline);
            ok &= throws_runtime_error(old, "expected a numeric depends entry to be refused under 01");
            old.tracks.back().depends_render_groups.clear();
            old.tracks.back().depends = {"unresolved"};
            ok &= serializes_cleanly(old, "expected an unresolved depends name to stay accepted under 01");
        }

        // New 02 track fields, in the order write_track emits them.
        {
            auto catalog = catalog_for(MsfVersion::k02);
            auto& track = catalog.tracks.front();
            track.packaging_metadata = "streamMapping=group";
            track.accessible_window_time_ms = 30000;
            track.keyframe_spacing = 30;
            track.connection_uri = "moqt://relay.example/x";
            const std::string json = serialize_catalog(catalog);
            ok &= expect_contains(json, "\"packagingMetadata\":\"streamMapping=group\"", "expected packagingMetadata");
            ok &= expect_contains(json, "\"accessibleWindowTime\":30000", "expected accessibleWindowTime");
            ok &= expect_contains(json, "\"keyframeSpacing\":30", "expected keyframeSpacing");
            ok &= expect_contains(json, "\"connectionURI\":\"moqt://relay.example/x\"", "expected connectionURI");
            ok &= expect(json.find("packagingMetadata") < json.find("accessibleWindowTime") &&
                             json.find("accessibleWindowTime") < json.find("keyframeSpacing"),
                         "expected packagingMetadata, accessibleWindowTime, keyframeSpacing in that order");
            for (const auto mutate : {+[](MsfTrack& t) { t.packaging_metadata = "a=b"; },
                                      +[](MsfTrack& t) { t.accessible_window_time_ms = 1; },
                                      +[](MsfTrack& t) { t.keyframe_spacing = 1; },
                                      +[](MsfTrack& t) { t.connection_uri = "x"; }}) {
                auto old = catalog_for(MsfVersion::k01);
                mutate(old.tracks.front());
                ok &= throws_runtime_error(old, "expected an MSF-02 track field to be refused under 01");
            }
        }

        // Custom field names may not collide with spec fields; the 02 additions are reserved only under 02.
        {
            for (const std::string name : {"keyframeSpacing", "packagingMetadata", "accessibleWindowTime", "connectionURI",
                                           "parentName", "parentNamespace", "token"}) {
                auto catalog = catalog_for(MsfVersion::k02);
                catalog.tracks.front().custom_fields[name] = "1";
                ok &= throws_runtime_error(catalog, "expected custom field " + name + " to collide under 02");
            }
            auto old = catalog_for(MsfVersion::k01);
            old.tracks.front().custom_fields["keyframeSpacing"] = "1";
            ok &= serializes_cleanly(old, "expected the 02-only names to stay available as custom fields under 01");
            auto legacy = catalog_for(MsfVersion::k02);
            legacy.tracks.front().custom_fields["connectionUri"] = "\"x\"";
            ok &= throws_runtime_error(legacy, "expected the old connectionUri spelling to stay reserved");
        }

        // initDataList types.
        {
            auto catalog = catalog_for(MsfVersion::k02);
            catalog.tracks.front().init_ref = "video-init";
            catalog.init_data_list = {MsfInitData{.id = "video-init", .type = "object-property", .data = "0x0D"}};
            ok &= expect_contains(serialize_catalog(catalog), "\"type\":\"object-property\"", "expected object-property init data");
            catalog.init_data_list[0].type = "track-property";
            ok &= serializes_cleanly(catalog, "expected track-property init data to be accepted under 02");
            for (const std::string bad_data : {std::string("0D"), std::string("0x"), std::string("0xZZ"), std::string("")}) {
                catalog.init_data_list[0].data = bad_data;
                ok &= throws_runtime_error(catalog, "expected property init data \"" + bad_data + "\" to be refused");
            }
            catalog.init_data_list[0] = MsfInitData{.id = "video-init", .type = "weird", .data = "AAAA"};
            ok &= throws_runtime_error(catalog, "expected an unknown init data type to be refused");
            auto old = catalog_for(MsfVersion::k01);
            old.tracks.front().init_ref = "video-init";
            old.init_data_list = {MsfInitData{.id = "video-init", .type = "object-property", .data = "0x0D"}};
            ok &= throws_runtime_error(old, "expected property init data types to be refused under 01");
        }
    }

    // MSF-02 Table 6: fields required per (packaging, role) pair, and LOC init data entries.
    {
        const auto loc_track = [](const std::string& role) {
            MsfTrack track;
            track.name = role;
            track.packaging = "loc";
            track.role = role;
            track.is_live = true;
            track.codec = role == "video" ? "avc1.640028" : "opus";
            track.bitrate = 1000000;
            if (role == "video" || role == "signlanguage") track.framerate = 30.0;
            if (role == "audio" || role == "audiodescription") {
                track.samplerate = 48000;
                track.channel_config = "2";
            }
            if (role == "audiodescription") track.lang = "en";
            return track;
        };
        const auto catalog_with = [](MsfVersion version, const MsfTrack& track) {
            MsfCatalog catalog;
            catalog.version = std::string(msf_version_string(version));
            catalog.tracks = {track};
            return catalog;
        };
        for (const std::string role : {"video", "audio", "audiodescription", "signlanguage"}) {
            ok &= serializes_cleanly(catalog_with(MsfVersion::k02, loc_track(role)), "expected a complete loc " + role + " track to serialize");
        }
        const auto without = [&](const std::string& role, auto reset, const std::string& field) {
            auto track = loc_track(role);
            reset(track);
            ok &= throws_runtime_error(catalog_with(MsfVersion::k02, track),
                                       "expected a loc " + role + " track without " + field + " to be refused under 02");
            ok &= serializes_cleanly(catalog_with(MsfVersion::k01, track),
                                     "expected a loc " + role + " track without " + field + " to stay accepted under 01 or fail only on 01 rules");
        };
        // Under 01 a loc video track without framerate is accepted; audio without codec is accepted too.
        without("video", [](MsfTrack& t) { t.codec.reset(); }, "codec");
        without("video", [](MsfTrack& t) { t.framerate.reset(); }, "framerate");
        without("audiodescription", [](MsfTrack& t) { t.lang.reset(); }, "lang");
        without("audiodescription", [](MsfTrack& t) { t.samplerate.reset(); }, "samplerate");
        without("signlanguage", [](MsfTrack& t) { t.framerate.reset(); }, "framerate");
        {
            auto track = loc_track("audio");
            track.channel_config.reset();
            ok &= throws_runtime_error(catalog_with(MsfVersion::k02, track), "expected loc audio without channelConfig to be refused");
        }
        {
            MsfTrack track;
            track.name = "events";
            track.packaging = "eventtimeline";
            track.is_live = true;
            ok &= throws_runtime_error(catalog_with(MsfVersion::k02, track), "expected eventtimeline without eventType to be refused");
            track.event_type = "com.example.sap";
            ok &= serializes_cleanly(catalog_with(MsfVersion::k02, track), "expected eventtimeline with eventType to serialize");
        }
        // CMAF carries no Table 6 row: a cmaf video track needs only what it needed before.
        {
            MsfTrack track = loc_track("video");
            track.packaging = "cmaf";
            track.framerate.reset();
            ok &= serializes_cleanly(catalog_with(MsfVersion::k02, track), "expected Table 6 to leave cmaf tracks alone");
        }

        // Frame rate resolution mirrors resolve_bitrate: measured, else a flagged estimate.
        {
            TrackDescription measured;
            measured.handler_type = "vide";
            measured.frame_rate = 25.0;
            TrackDescription unknown = measured;
            unknown.frame_rate = 0.0;
            ok &= expect(resolve_framerate(measured) == 25.0 && !framerate_is_estimated(measured),
                         "expected a measured frame rate to be used as is");
            ok &= expect(resolve_framerate(unknown) == 30.0 && framerate_is_estimated(unknown),
                         "expected an unknown frame rate to resolve to the flagged 30 fps estimate");
        }

        // attach_loc_init_data: track-property entries under 02, inline under 01, nothing without a config.
        {
            auto catalog = catalog_with(MsfVersion::k02, loc_track("video"));
            attach_loc_init_data(catalog, catalog.tracks[0], "video", "AAAA", true);
            ok &= expect(catalog.tracks[0].init_ref == "video-init" && catalog.init_data_list.size() == 1 &&
                             catalog.init_data_list[0].type == "track-property" && catalog.init_data_list[0].data == "0x0D",
                         "expected a video track-property entry naming VIDEO_CONFIG");
            auto audio = catalog_with(MsfVersion::k02, loc_track("audio"));
            attach_loc_init_data(audio, audio.tracks[0], "audio", "AAAA", false);
            ok &= expect(audio.init_data_list.size() == 1 && audio.init_data_list[0].type == "track-property" &&
                             audio.init_data_list[0].data == "0x0F",
                         "expected an audio track-property entry naming AUDIO_CONFIG");
            auto none = catalog_with(MsfVersion::k02, loc_track("video"));
            attach_loc_init_data(none, none.tracks[0], "video", "", true);
            ok &= expect(!none.tracks[0].init_ref.has_value() && none.init_data_list.empty(),
                         "expected no init data entry for a codec without a description");
            auto old = catalog_with(MsfVersion::k01, loc_track("video"));
            attach_loc_init_data(old, old.tracks[0], "video", "AAAA", true);
            ok &= expect(old.init_data_list.size() == 1 && old.init_data_list[0].type == "inline" &&
                             old.init_data_list[0].data == "AAAA",
                         "expected MSF-01 to keep inline LOC init data");
        }
    }

    // MSF-02 delta updates (sections 5.1.6 and 5.3): generatedAt and deltaUpdate only, plus the "update" operation.
    {
        const auto make_track = [](const std::string& name) {
            MsfTrack track;
            track.name = name;
            track.packaging = "cmaf";
            track.role = "video";
            track.is_live = true;
            track.codec = "avc1.640028";
            track.bitrate = 1000000;
            return track;
        };
        const auto catalog_for = [&](MsfVersion version, std::uint64_t generated_at) {
            MsfCatalog catalog;
            catalog.version = std::string(msf_version_string(version));
            if (generated_at != 0) catalog.generated_at_ms = generated_at;
            catalog.tracks = {make_track("video")};
            return catalog;
        };

        // Serialization.
        {
            MsfCatalog delta;
            delta.version = "draft-02";
            delta.delta_update.push_back(MsfDeltaOp{.op = "add", .tracks = {make_track("extra")}});
            ok &= throws_runtime_error(delta, "expected a draft-02 delta without generatedAt to be refused");
            delta.generated_at_ms = 1700000000000ULL;
            const std::string json = serialize_catalog(delta);
            ok &= expect(json.rfind("{\"generatedAt\":1700000000000,\"deltaUpdate\":[", 0) == 0,
                         "expected a draft-02 delta to start with generatedAt then deltaUpdate: " + json);
            ok &= expect_not_contains(json, "\"version\"", "expected no version on a delta");
            auto complete = delta;
            complete.is_complete = true;
            ok &= throws_runtime_error(complete, "expected isComplete on a draft-02 delta to be refused");
            auto with_protections = delta;
            with_protections.init_data_list = {MsfInitData{.id = "x", .type = "inline", .data = "AAAA"}};
            ok &= throws_runtime_error(with_protections, "expected initDataList on a draft-02 delta to be refused");

            MsfCatalog old;
            old.version = "1";
            old.delta_update.push_back(MsfDeltaOp{.op = "add", .tracks = {make_track("extra")}});
            ok &= serializes_cleanly(old, "expected a version 1 delta without generatedAt to stay valid");
            old.delta_update.push_back(MsfDeltaOp{.op = "update", .updates = {MsfTrackUpdate{.parent_name = "video", .overrides = {{"bitrate", "1"}}}}});
            ok &= throws_runtime_error(old, "expected the update operation to be refused under version 1");
        }

        // The update operation.
        {
            MsfCatalog delta;
            delta.version = "draft-02";
            delta.generated_at_ms = 1;
            delta.delta_update.push_back(MsfDeltaOp{
                .op = "update",
                .updates = {MsfTrackUpdate{.parent_name = "video", .parent_namespace = "a/b",
                                           .overrides = {{"bitrate", "2000000"}, {"label", "\"main\""}}}}});
            ok &= expect_contains(serialize_catalog(delta),
                                  "{\"op\":\"update\",\"tracks\":[{\"parentName\":\"video\",\"parentNamespace\":\"a/b\",\"bitrate\":2000000,\"label\":\"main\"}]}",
                                  "expected an update track to hold parentName, parentNamespace and only the overrides");
            auto no_parent = delta;
            no_parent.delta_update[0].updates[0].parent_name.clear();
            ok &= throws_runtime_error(no_parent, "expected an update without parentName to be refused");
            auto no_overrides = delta;
            no_overrides.delta_update[0].updates[0].overrides.clear();
            ok &= throws_runtime_error(no_overrides, "expected an update that overrides nothing to be refused");
            auto renames = delta;
            renames.delta_update[0].updates[0].overrides = {{"name", "\"other\""}};
            ok &= throws_runtime_error(renames, "expected an update that overrides the track identity to be refused");
            auto bad_namespace = delta;
            bad_namespace.delta_update[0].updates[0].parent_namespace = "a//b";
            ok &= throws_runtime_error(bad_namespace, "expected a malformed parentNamespace to be refused");
        }

        // CatalogPublisher chooses update when the change is expressible.
        {
            CatalogPublisher publisher;
            const auto first = publisher.publish(catalog_for(MsfVersion::k02, 1000));
            ok &= expect(first.size() == 1 && first[0].object_id == 0, "expected the first catalog as an independent object");
            auto changed = catalog_for(MsfVersion::k02, 2000);
            changed.tracks[0].bitrate = 2000000;
            changed.tracks[0].label = "main";
            const auto out = publisher.publish(changed);
            ok &= expect(out.size() == 1 && out[0].group_id == first[0].group_id && out[0].object_id == 1,
                         "expected one delta object in the current group");
            if (!out.empty()) {
                ok &= expect_contains(out[0].payload, "\"op\":\"update\"", "expected an update operation");
                ok &= expect_contains(out[0].payload, "\"parentName\":\"video\"", "expected the update to name its target");
                ok &= expect_contains(out[0].payload, "\"bitrate\":2000000", "expected the changed bitrate");
                ok &= expect_contains(out[0].payload, "\"label\":\"main\"", "expected the added label");
                ok &= expect_not_contains(out[0].payload, "\"codec\"", "expected unchanged fields to stay out of the update");
                ok &= expect_not_contains(out[0].payload, "\"op\":\"add\"", "expected no add for an attribute change");
                ok &= expect_contains(out[0].payload, "\"generatedAt\":2000", "expected the delta to carry generatedAt");
            }
            // An attribute change together with a new track becomes add plus update in one object.
            auto both = changed;
            both.generated_at_ms = 3000;
            both.tracks[0].bitrate = 3000000;
            both.tracks.push_back(make_track("second"));
            const auto combined = publisher.publish(both);
            ok &= expect(combined.size() == 1 && combined[0].object_id == 2, "expected add and update in one delta object");
            if (!combined.empty()) {
                ok &= expect_contains(combined[0].payload, "\"op\":\"add\"", "expected the add operation");
                ok &= expect_contains(combined[0].payload, "\"op\":\"update\"", "expected the update operation");
            }
        }

        // Removing a field cannot be expressed as an override: fall back to a full catalog.
        {
            CatalogPublisher publisher;
            auto base = catalog_for(MsfVersion::k02, 1000);
            base.tracks[0].label = "main";
            (void)publisher.publish(base);
            auto changed = catalog_for(MsfVersion::k02, 2000);  // label removed
            const auto out = publisher.publish(changed);
            ok &= expect(out.size() == 1 && out[0].group_id == 1 && out[0].object_id == 0,
                         "expected a removed attribute to produce a new independent catalog");
            if (!out.empty()) ok &= expect_contains(out[0].payload, "\"tracks\"", "expected a full catalog");
        }

        // Without generatedAt a draft-02 delta is impossible: fall back to a full catalog.
        {
            CatalogPublisher publisher;
            (void)publisher.publish(catalog_for(MsfVersion::k02, 1000));
            auto changed = catalog_for(MsfVersion::k02, 0);
            changed.tracks.push_back(make_track("second"));
            const auto out = publisher.publish(changed);
            ok &= expect(out.size() == 1 && out[0].object_id == 0 && out[0].payload.find("\"deltaUpdate\"") == std::string::npos,
                         "expected a full catalog when the desired catalog has no generatedAt");
        }

        // MSF-01 keeps the freeze rule: an attribute change is a full catalog.
        {
            CatalogPublisher publisher;
            (void)publisher.publish(catalog_for(MsfVersion::k01, 1000));
            auto changed = catalog_for(MsfVersion::k01, 2000);
            changed.tracks[0].bitrate = 2000000;
            const auto out = publisher.publish(changed);
            ok &= expect(out.size() == 1 && out[0].object_id == 0 && out[0].payload.find("\"deltaUpdate\"") == std::string::npos,
                         "expected version 1 to republish a full catalog for an attribute change");
        }
    }

    // collapse_depends_to_render_groups (MSF-02 section 7.2): a media timeline references a renderGroup when
    // all of its tracks are covered, and the individual names when only a subset is.
    {
        const auto media = [](const std::string& name, std::optional<std::uint32_t> group) {
            MsfTrack track;
            track.name = name;
            track.packaging = "cmaf";
            track.role = "video";
            track.is_live = true;
            track.bitrate = 1;
            track.render_group = group;
            return track;
        };
        MsfTrack timeline;
        timeline.name = "timeline";
        timeline.packaging = "mediatimeline";
        timeline.is_live = true;
        MsfCatalog catalog;
        catalog.version = "draft-02";
        catalog.tracks = {media("a", 1), media("b", 1), media("c", 2), media("d", std::nullopt), timeline};

        catalog.tracks.back().depends = {"a", "b", "c", "d"};
        collapse_depends_to_render_groups(catalog);
        ok &= expect(catalog.tracks.back().depends == std::vector<std::string>{"d"} &&
                         catalog.tracks.back().depends_render_groups == std::vector<std::uint32_t>({1, 2}),
                     "expected fully covered render groups to replace their track names and ungrouped tracks to stay named");

        catalog.tracks.back().depends = {"a", "c"};
        catalog.tracks.back().depends_render_groups.clear();
        collapse_depends_to_render_groups(catalog);
        ok &= expect(catalog.tracks.back().depends == std::vector<std::string>{"a"} &&
                         catalog.tracks.back().depends_render_groups == std::vector<std::uint32_t>({2}),
                     "expected a partially covered render group to keep naming its tracks");

        catalog.tracks.back().depends = {"a"};
        catalog.tracks.back().depends_render_groups.clear();
        collapse_depends_to_render_groups(catalog);
        ok &= expect(catalog.tracks.back().depends == std::vector<std::string>{"a"} &&
                         catalog.tracks.back().depends_render_groups.empty(),
                     "expected a subset of a render group to stay named");

        auto event = media("events", std::nullopt);
        event.packaging = "eventtimeline";
        event.event_type = "x";
        event.depends = {"a", "b"};
        catalog.tracks.push_back(event);
        collapse_depends_to_render_groups(catalog);
        ok &= expect(catalog.tracks.back().depends == std::vector<std::string>({"a", "b"}),
                     "expected only media timeline tracks to be collapsed");
    }

    // Review fix pass: depends must resolve to exactly one OTHER track in `tracks` (section 5.2.15), parentName is
    // only valid inside an update/clone operation (5.2.34), and the frame-rate estimate reaches make_msf_track.
    {
        const auto make = [](const std::string& name, const std::optional<std::string>& name_space) {
            MsfTrack track;
            track.name = name;
            track.name_space = name_space;
            track.packaging = "cmaf";
            track.role = "video";
            track.is_live = true;
            track.codec = "avc1.640028";
            track.bitrate = 1;
            track.render_group = 1;
            return track;
        };
        MsfCatalog catalog;
        catalog.version = "draft-02";
        MsfTrack self = make("video", std::nullopt);
        self.depends = {"video"};
        catalog.tracks = {self};
        ok &= throws_runtime_error(catalog, "expected a track that depends on itself to be refused");

        MsfTrack dependent = make("w", std::nullopt);
        dependent.depends = {"video"};
        catalog.tracks = {make("video", std::string("a")), make("video", std::string("b")), dependent};
        ok &= throws_runtime_error(catalog, "expected a depends name that matches two tracks to be refused");

        MsfCatalog publish_only;
        publish_only.version = "draft-02";
        publish_only.tracks = {dependent};
        publish_only.publish_tracks = {make("video", std::nullopt)};
        ok &= throws_runtime_error(publish_only, "expected a depends name that only a publishTracks entry carries to be refused");

        MsfTrack group_dependent = make("w", std::nullopt);
        group_dependent.render_group.reset();
        group_dependent.depends_render_groups = {1};
        MsfTrack lone_group_member = make("video", std::nullopt);
        catalog.tracks = {lone_group_member, group_dependent};
        ok &= serializes_cleanly(catalog, "expected a renderGroup carried by one other track to resolve");
        group_dependent.render_group = 1;
        catalog.tracks = {group_dependent};
        group_dependent.depends_render_groups = {1};
        catalog.tracks = {group_dependent};
        ok &= throws_runtime_error(catalog, "expected a renderGroup that only the track itself carries to be refused");

        // A track carrying parentName is refused in tracks (it exists only inside update/clone).
        MsfCatalog with_parent;
        with_parent.version = "draft-02";
        MsfTrack plain = make("video", std::nullopt);
        plain.custom_fields["parentName"] = "\"x\"";
        with_parent.tracks = {plain};
        ok &= throws_runtime_error(with_parent, "expected parentName to stay reserved against custom fields");
        with_parent.version = "1";
        ok &= throws_runtime_error(with_parent, "expected parentName to be reserved against custom fields under 01 too");

        // make_msf_track: 02 loc video without a measured frame rate gets the flagged estimate; 01 and cmaf do not.
        TrackDescription loc_video;
        loc_video.handler_type = "vide";
        loc_video.packaging = "loc";
        loc_video.track_name = "video";
        loc_video.codec = "avc1.640028";
        loc_video.timescale = 90000;
        loc_video.frame_rate = 0.0;
        ok &= expect(make_msf_track(loc_video, true, std::nullopt, 0, MsfVersion::k02).framerate == 30.0,
                     "expected an estimated 30 fps for loc video without a frame rate under 02");
        ok &= expect(!make_msf_track(loc_video, true, std::nullopt, 0, MsfVersion::k01).framerate.has_value(),
                     "expected no framerate invention under 01");
        TrackDescription cmaf_video = loc_video;
        cmaf_video.packaging = "cmaf";
        ok &= expect(!make_msf_track(cmaf_video, true, std::nullopt, 0, MsfVersion::k02).framerate.has_value(),
                     "expected no framerate invention for cmaf under 02");
        loc_video.frame_rate = 25.0;
        ok &= expect(make_msf_track(loc_video, true, std::nullopt, 0, MsfVersion::k02).framerate == 25.0 &&
                         make_msf_track(loc_video, true, std::nullopt, 0, MsfVersion::k01).framerate == 25.0,
                     "expected a measured frame rate to be used under both versions");
    }

    return ok ? 0 : 1;
}
