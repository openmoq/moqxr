#pragma once

#include <optional>
#include <string_view>

namespace openmoq::publisher {

// The LOCMAF packaging version a locmaf track is encoded and signaled with.
enum class LocmafVersion {
    // draft-einarsson-moq-locmaf-01: catalog locmafVersion "0.3"; the mfhd
    // sequence number is not carried.
    k03,
    // draft-einarsson-moq-locmaf-02: catalog "packagingMetadata": "version=0.4"
    // (an MSF-02 field); the mfhd sequence number travels in field IDs 18 and 20.
    k04,
};

constexpr std::string_view locmaf_version_string(LocmafVersion version) {
    return version == LocmafVersion::k03 ? "0.3" : "0.4";
}

constexpr std::optional<LocmafVersion> locmaf_version_from_string(std::string_view text) {
    if (text == "0.3") {
        return LocmafVersion::k03;
    }
    if (text == "0.4") {
        return LocmafVersion::k04;
    }
    return std::nullopt;
}

}  // namespace openmoq::publisher
