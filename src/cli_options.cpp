#include "openmoq/publisher/cli_options.h"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>

#include "openmoq/publisher/msf_url.h"
#include "openmoq/publisher/publisher_api.h"
#include "openmoq/publisher/version.h"

namespace openmoq::publisher {

namespace {

cat4moq::Profile parse_auth_profile(std::string_view value) {
    if (value == "c4m-01") return cat4moq::Profile::kC4m01;
    if (value == "c4m-02") return cat4moq::Profile::kC4m02;
    if (value == "moqx-compat") return cat4moq::Profile::kMoqxCompat;
    if (value == "red5-cose-compat") return cat4moq::Profile::kRed5CoseCompat;
    throw std::runtime_error("--auth-profile must be c4m-01, c4m-02, moqx-compat, or red5-cose-compat");
}

std::uint64_t parse_auth_token_type(std::string_view value) {
    std::uint64_t type = 0;
    const auto result = std::from_chars(value.data(), value.data() + value.size(), type);
    if (value.empty() || result.ec != std::errc{} || result.ptr != value.data() + value.size()) {
        throw std::runtime_error("--auth-token-type must be an unsigned 64-bit integer");
    }
    return type;
}

std::vector<std::uint8_t> read_credential_file(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        throw std::runtime_error("cannot open credential file");
    }
    // Read at most the limit plus one byte even for a special file or a file
    // changed after opening. A size check followed by an unbounded read races.
    std::vector<std::uint8_t> bytes(cat4moq::kMaxEncodedCredentialBytes + 1);
    input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    const auto size = static_cast<std::size_t>(input.gcount());
    if (input.bad() || size > cat4moq::kMaxEncodedCredentialBytes) {
        throw std::runtime_error("credential file cannot be read or exceeds 65536 bytes");
    }
    bytes.resize(size);
    try {
        bytes = cat4moq::decode_credential_bytes(bytes);
    } catch (const std::exception&) {
        throw std::runtime_error("credential file contains empty, malformed, or oversized data");
    }
    if (bytes.empty() || bytes.size() > cat4moq::kMaxCredentialBytes) {
        throw std::runtime_error("credential must contain 1 to 16384 bytes");
    }
    return bytes;
}

InputSource parse_input_source(std::string_view value) {
    if (value == "-") {
        return InputSource{.kind = InputSourceKind::kStdin, .path = {}};
    }
    return InputSource{.kind = InputSourceKind::kFile, .path = std::filesystem::path(value)};
}

DraftVersion parse_draft(std::string_view value) {
    if (value == "16") {
        return DraftVersion::kDraft16;
    }
    if (value == "18") {
        return DraftVersion::kDraft18;
    }
    if (value == "21") {
        return DraftVersion::kDraft21;
    }
    if (value == "22") return DraftVersion::kDraft22;
    if (value == "23") return DraftVersion::kDraft23;
    // Draft-14 and draft-17 are no longer user-selectable.
    if (value == "14" || value == "17") {
        throw std::runtime_error(
            "draft " + std::string(value) +
            " is no longer supported; only draft 16, 18, 21, 22, and 23 are available");
    }

    throw std::runtime_error("unsupported draft value: expected 16, 18, 21, 22, or 23");
}

transport::TransportKind parse_transport_kind(std::string_view value) {
    if (value == "raw") {
        return transport::TransportKind::kRawQuic;
    }
    if (value == "webtransport") {
        return transport::TransportKind::kWebTransport;
    }

    throw std::runtime_error("unsupported --transport value: expected raw or webtransport");
}

transport::LibmoqBackend parse_libmoq_backend(std::string_view value) {
    if (value == "auto") {
        return transport::LibmoqBackend::kAuto;
    }
    if (value == "picoquic") {
        return transport::LibmoqBackend::kPicoquic;
    }
    if (value == "mvfst") {
        return transport::LibmoqBackend::kMvfst;
    }
    if (value == "msquic") {
        return transport::LibmoqBackend::kMsquic;
    }
    if (value == "quicst") {
        return transport::LibmoqBackend::kQuicst;
    }

    throw std::runtime_error("unsupported --libmoq-backend value: expected auto, picoquic, mvfst, msquic or quicst");
}

transport::QuicStack parse_quic_stack(std::string_view value) {
    if (value == "picoquic") {
        return transport::QuicStack::kPicoquic;
    }
    if (value == "quicst") {
        return transport::QuicStack::kQuicst;
    }
    throw std::runtime_error("unsupported --quic-stack value: expected picoquic or quicst");
}

transport::EndpointConfig parse_endpoint(std::string_view value) {
    transport::EndpointConfig endpoint;
    std::string_view authority = value;

    constexpr std::string_view kScheme = "moqt://";
    constexpr std::string_view kHttpsScheme = "https://";
    if (authority.starts_with(kScheme)) {
        authority.remove_prefix(kScheme.size());
        const std::size_t slash = authority.find('/');
        if (slash == std::string_view::npos) {
            endpoint.path = "/";
        } else {
            endpoint.path = std::string(authority.substr(slash));
            endpoint.path_explicit = true;
            authority = authority.substr(0, slash);
        }
    } else if (authority.starts_with(kHttpsScheme)) {
        authority.remove_prefix(kHttpsScheme.size());
        const std::size_t slash = authority.find('/');
        if (slash == std::string_view::npos) {
            endpoint.path = "/";
        } else {
            endpoint.path = std::string(authority.substr(slash));
            endpoint.path_explicit = true;
            authority = authority.substr(0, slash);
        }
    }

    const std::size_t colon = authority.rfind(':');
    if (colon == std::string_view::npos || colon == 0 || colon + 1 >= authority.size()) {
        throw std::runtime_error("endpoint must be in host:port, moqt://host:port/path, or https://host:port/path form");
    }

    endpoint.host = std::string(authority.substr(0, colon));
    const std::string port_text(authority.substr(colon + 1));
    const int port = std::stoi(port_text);
    if (port <= 0 || port > 65535) {
        throw std::runtime_error("endpoint port must be between 1 and 65535");
    }
    endpoint.port = static_cast<std::uint16_t>(port);
    return endpoint;
}

bool parse_forward_flag(std::string_view value) {
    if (value == "0") {
        return false;
    }
    if (value == "1") {
        return true;
    }
    throw std::runtime_error("unsupported --forward value: expected 0 or 1");
}

std::chrono::seconds parse_timeout(std::string_view value) {
    const int timeout = std::stoi(std::string(value));
    if (timeout < 0) {
        throw std::runtime_error("subscriber timeout must be zero or greater");
    }
    return std::chrono::seconds(timeout);
}

LiveSourceKind parse_live_source(std::string_view value) {
    if (value == "auto") {
        return LiveSourceKind::kAuto;
    }
    if (value == "stdin") {
        return LiveSourceKind::kStdin;
    }
    if (value == "srt") {
        return LiveSourceKind::kSrt;
    }
    if (value == "dash") {
        return LiveSourceKind::kDash;
    }
    if (value == "both") {
        throw std::runtime_error("--live-source 'both' is not supported; use either 'stdin' or 'srt'");
    }
    throw std::runtime_error("unsupported --live-source value: expected auto, stdin, srt, or dash");
}

int parse_strict_int(std::string_view value, std::string_view option_name) {
    // Reject empty, non-numeric, or trailing-garbage input with a clear,
    // option-specific message rather than a bare std::stoi("stoi") exception,
    // and so "80abc" is not silently accepted as 80.
    if (value.empty()) {
        throw std::runtime_error(std::string(option_name) + " requires a numeric value");
    }
    std::size_t consumed = 0;
    int parsed = 0;
    try {
        parsed = std::stoi(std::string(value), &consumed);
    } catch (const std::exception&) {
        throw std::runtime_error(std::string(option_name) + " must be a valid integer");
    }
    if (consumed != value.size()) {
        throw std::runtime_error(std::string(option_name) + " must be a valid integer");
    }
    return parsed;
}

std::pair<std::string, std::uint16_t> parse_host_port(std::string_view value, std::string_view option_name) {
    const std::size_t colon = value.rfind(':');
    if (colon == std::string_view::npos || colon == 0 || colon + 1 >= value.size()) {
        throw std::runtime_error(std::string(option_name) + " must be in host:port form");
    }
    const std::string host(value.substr(0, colon));
    const int port = parse_strict_int(value.substr(colon + 1), std::string(option_name) + " port");
    if (port <= 0 || port > 65535) {
        throw std::runtime_error(std::string(option_name) + " port must be between 1 and 65535");
    }
    return {host, static_cast<std::uint16_t>(port)};
}

std::size_t parse_queue_depth(std::string_view value) {
    const int depth = parse_strict_int(value, "--dash-queue-depth");
    if (depth <= 0) {
        throw std::runtime_error("--dash-queue-depth must be greater than zero");
    }
    return static_cast<std::size_t>(depth);
}

std::chrono::seconds parse_catalog_republish_interval(std::string_view value) {
    const int seconds = parse_strict_int(value, "--catalog-republish-interval");
    if (seconds < 0) {
        throw std::runtime_error("--catalog-republish-interval must be zero or greater");
    }
    return std::chrono::seconds(seconds);
}

// A positive count of Groups for --fetch-retention-groups.
int parse_fetch_retention(std::string_view value, std::string_view option_name) {
    const int parsed = parse_strict_int(value, option_name);
    if (parsed <= 0) {
        throw std::runtime_error(std::string(option_name) + " must be greater than zero");
    }
    return parsed;
}

std::uint64_t parse_initial_group_id(std::string_view value) {
    if (value == "time") {
        return time_based_initial_group_id();
    }
    // from_chars takes digits only for an unsigned type: no sign, no
    // whitespace. Requiring it to consume the whole value rejects "5x".
    std::uint64_t group_id = 0;
    const auto result = std::from_chars(value.data(), value.data() + value.size(), group_id);
    if (value.empty() || result.ec == std::errc::invalid_argument ||
        result.ptr != value.data() + value.size()) {
        throw std::runtime_error("--initial-group-id must be an unsigned integer or 'time'");
    }
    if (result.ec == std::errc::result_out_of_range || group_id > kMaxGroupId) {
        throw std::runtime_error("--initial-group-id must not exceed 4611686018427387903 (2^62-1)");
    }
    return group_id;
}

std::uint32_t parse_video_alt_group(std::string_view value) {
    std::uint32_t alt_group = 0;
    const auto result = std::from_chars(value.data(), value.data() + value.size(), alt_group);
    if (value.empty() || result.ec != std::errc{} || result.ptr != value.data() + value.size()) {
        throw std::runtime_error("--video-alt-group must be an unsigned 32-bit integer");
    }
    return alt_group;
}

std::uint32_t parse_audio_group_frames(std::string_view value) {
    std::uint32_t frames = 0;
    const auto result = std::from_chars(value.data(), value.data() + value.size(), frames);
    if (value.empty() || result.ec != std::errc{} || result.ptr != value.data() + value.size() || frames == 0 ||
        frames > kMaxAudioGroupFrames) {
        throw std::runtime_error("--audio-group-frames must be an integer from 1 to " +
                                 std::to_string(kMaxAudioGroupFrames));
    }
    return frames;
}

std::size_t parse_retry_count(std::string_view value) {
    const int retries = parse_strict_int(value, "--retry");
    if (retries < 0) {
        throw std::runtime_error("--retry must be zero or greater");
    }
    return static_cast<std::size_t>(retries);
}

// picoquic uses the idle timeout as the handshake timeout and derives the
// keepalive from it, so a very small value fails every handshake.
std::uint32_t parse_quic_idle_timeout(std::string_view value) {
    constexpr int kMinMs = 1000;
    constexpr int kMaxMs = 600000;
    const int timeout = parse_strict_int(value, "--quic-idle-timeout");
    if (timeout < kMinMs || timeout > kMaxMs) {
        throw std::runtime_error("--quic-idle-timeout must be between " + std::to_string(kMinMs) + " and " +
                                 std::to_string(kMaxMs) + " milliseconds");
    }
    return static_cast<std::uint32_t>(timeout);
}

std::string parse_congestion_control(std::string_view value) {
    constexpr std::string_view kNames[] = {"newreno", "cubic", "dcubic", "fast", "bbr", "bbr1", "prague", "c4"};
    if (std::find(std::begin(kNames), std::end(kNames), value) == std::end(kNames)) {
        throw std::runtime_error("--cc-algo must be newreno, cubic, dcubic, fast, bbr, bbr1, prague or c4");
    }
    return std::string(value);
}

}  // namespace

CliOptions parse_cli_options(int argc, char** argv) {
    CliOptions options;
    bool dash_path_set = false;
    bool dash_queue_depth_set = false;
    bool transport_set = false;
    bool retry_set = false;
    bool initial_group_id_set = false;
    bool locmaf_version_given = false;
    std::optional<cat4moq::Profile> auth_profile;
    std::optional<std::uint64_t> auth_token_type;
    std::optional<std::filesystem::path> auth_token_file;
    std::optional<std::filesystem::path> auth_setup_token_file;
    std::optional<std::filesystem::path> auth_action_token_file;
    std::optional<std::filesystem::path> auth_dpop_key_file;
    std::optional<std::uint64_t> auth_dpop_token_type;
    // Tracks whether --endpoint / --url were themselves given on the command
    // line, as opposed to options.endpoint simply having a value (--alpn and
    // --sni also construct an EndpointConfig when none exists yet). Guarding
    // mutual exclusion on has_value() would misfire on a plain
    // "--alpn moq-99 --endpoint h:443" that never mentions --url.
    bool endpoint_set = false;
    bool url_set = false;
    // Tracks whether --namespace was itself given, mirroring endpoint_set /
    // url_set above, so --url and --namespace can be refused as mutually
    // exclusive in either order rather than one silently overwriting the
    // other's track_namespace.
    bool namespace_set = false;
    // Recorded, not applied, inside the loop: --transport can come either
    // before or after --url, so the conflict/agreement check must happen
    // once after the loop rather than only when --transport is seen first.
    std::optional<transport::TransportKind> url_required_transport;

    for (int index = 1; index < argc; ++index) {
        const std::string_view argument = argv[index];

        auto require_value = [&](const char* flag) -> std::string_view {
            if (index + 1 >= argc) {
                throw std::runtime_error(std::string("missing value for ") + flag);
            }
            ++index;
            return argv[index];
        };

        if (argument == "--auth-profile") {
            if (auth_profile) throw std::runtime_error("--auth-profile was already given");
            auth_profile = parse_auth_profile(require_value("--auth-profile"));
        } else if (argument == "--auth-token-type") {
            if (auth_token_type) throw std::runtime_error("--auth-token-type was already given");
            auth_token_type = parse_auth_token_type(require_value("--auth-token-type"));
        } else if (argument == "--auth-token-file" || argument == "--auth-setup-token-file" ||
                   argument == "--auth-action-token-file") {
            auto& file = argument == "--auth-token-file" ? auth_token_file
                       : argument == "--auth-setup-token-file" ? auth_setup_token_file
                       : auth_action_token_file;
            const std::string flag(argument);
            if (file) throw std::runtime_error(flag + " was already given");
            file = std::filesystem::path(require_value(flag.c_str()));
        } else if (argument == "--auth-dpop-key-file") {
            if (auth_dpop_key_file) throw std::runtime_error("--auth-dpop-key-file was already given");
            auth_dpop_key_file = std::filesystem::path(require_value("--auth-dpop-key-file"));
        } else if (argument == "--auth-dpop-token-type") {
            if (auth_dpop_token_type) throw std::runtime_error("--auth-dpop-token-type was already given");
            auth_dpop_token_type = parse_auth_token_type(require_value("--auth-dpop-token-type"));
        } else if (argument == "--input") {
            options.input_source = parse_input_source(require_value("--input"));
        } else if (argument == "--live-source") {
            options.live_source = parse_live_source(require_value("--live-source"));
        } else if (argument == "--srt-config") {
            options.srt_config_path = std::filesystem::path(require_value("--srt-config"));
        } else if (argument == "--dash-listen") {
            const std::string_view value = require_value("--dash-listen");
            const auto [host, port] = parse_host_port(value, "--dash-listen");
            options.dash_listen = std::string(value);
            options.dash_listen_host = host;
            options.dash_listen_port = port;
        } else if (argument == "--dash-path") {
            options.dash_path_prefix = std::string(require_value("--dash-path"));
            dash_path_set = true;
        } else if (argument == "--dash-queue-depth") {
            options.dash_queue_depth = parse_queue_depth(require_value("--dash-queue-depth"));
            dash_queue_depth_set = true;
        } else if (argument == "--transport") {
            options.transport = parse_transport_kind(require_value("--transport"));
            transport_set = true;
            options.transport_explicit = true;
        } else if (argument == "--quic-stack") {
            options.quic_stack = parse_quic_stack(require_value("--quic-stack"));
        } else if (argument == "--libmoq-backend") {
            options.libmoq_backend = parse_libmoq_backend(require_value("--libmoq-backend"));
        } else if (argument == "--endpoint") {
            if (url_set) {
                throw std::runtime_error("--url and --endpoint are mutually exclusive");
            }
            // If --alpn/--sni already constructed an EndpointConfig, update the
            // four fields parse_endpoint owns in place rather than replacing
            // the whole struct. Replacing it discarded an earlier --alpn while
            // leaving endpoint_alpn_overridden true, so resolve_endpoint also
            // skipped its own draft-appropriate selection: the connection went
            // out with a struct default nobody chose. Mirrors what --url does.
            const transport::EndpointConfig parsed = parse_endpoint(require_value("--endpoint"));
            transport::EndpointConfig configured = parsed;
            if (options.endpoint.has_value()) {
                configured.alpn = options.endpoint->alpn;
                configured.sni = options.endpoint->sni;
            }
            options.endpoints.push_back(configured);
            options.endpoint = options.endpoints.front();
            endpoint_set = true;
        } else if (argument == "--url") {
            if (url_set) {
                throw std::runtime_error("--url was already given; only one --url is supported");
            }
            if (endpoint_set) {
                throw std::runtime_error("--url and --endpoint are mutually exclusive");
            }
            if (namespace_set) {
                throw std::runtime_error("--url and --namespace are mutually exclusive");
            }
            const auto url_value = require_value("--url");
            MsfUrl url;
            try {
                url = parse_msf_url(url_value);
            } catch (const std::exception&) {
                // The generic parser includes invalid parameter values in
                // some errors; a malformed URL may contain a bearer secret.
                throw std::runtime_error("invalid --url MSF URL or credential parameter");
            }

            // track_namespace is a flat string the transport layer splits on
            // '/', so a namespace tuple element containing a literal slash
            // cannot survive the round-trip.
            std::string flattened;
            for (std::size_t element_index = 0; element_index < url.track.namespace_tuple.size();
                 ++element_index) {
                const std::string& element = url.track.namespace_tuple[element_index];
                if (element.find('/') != std::string::npos) {
                    throw std::runtime_error(
                        "--url namespace tuple element \"" + element +
                        "\" contains a slash, which this publisher's flat namespace cannot represent");
                }
                if (element_index != 0) {
                    flattened.push_back('/');
                }
                flattened += element;
            }
            options.track_namespace = flattened;

            // The fragment is explicitly never sent (draft line ~3320), but the
            // query carries key-value parameters intended for the server at
            // connection init, so it must survive into the endpoint just like
            // --endpoint's own query handling (parse_endpoint keeps a query
            // inside `path` because it never splits on '?' at all). Fold it in
            // the same way here rather than dropping it.
            std::string endpoint_path = url.path;
            bool endpoint_path_explicit = url.path_explicit;
            if (!url.query.empty()) {
                endpoint_path += "?" + url.query;
                endpoint_path_explicit = true;
            }

            // If --alpn/--sni already constructed an EndpointConfig, update
            // the fields --url owns in place rather than replacing the whole
            // struct, so an earlier --alpn/--sni value survives.
            if (options.endpoint.has_value()) {
                options.endpoint->host = url.host;
                options.endpoint->port = url.port;
                options.endpoint->path = endpoint_path;
                options.endpoint->path_explicit = endpoint_path_explicit;
            } else {
                transport::EndpointConfig endpoint;
                endpoint.host = url.host;
                endpoint.port = url.port;
                endpoint.path = endpoint_path;
                endpoint.path_explicit = endpoint_path_explicit;
                options.endpoint = endpoint;
            }
            options.endpoints = {*options.endpoint};
            endpoint_set = true;
            url_set = true;

            if (url.connection != ConnectionRequirement::kAny) {
                // Recorded here and resolved once after the loop (see
                // url_required_transport below), so the outcome does not
                // depend on whether --transport appears before or after --url.
                url_required_transport = url.connection == ConnectionRequirement::kRawQuic
                                             ? transport::TransportKind::kRawQuic
                                             : transport::TransportKind::kWebTransport;
            }

            if (url.c4m_token.has_value()) {
                options.msf_c4m_token = *url.c4m_token;
            }
            if (url.track.track_name != "catalog") {
                std::cerr << "--url track name \"" << url.track.track_name
                          << "\" ignored; publisher track names come from the media" << std::endl;
            }
        } else if (argument == "--alpn") {
            if (!options.endpoint.has_value()) {
                options.endpoint = transport::EndpointConfig{};
            }
            options.endpoint->alpn = std::string(require_value("--alpn"));
            for (auto& endpoint : options.endpoints) {
                endpoint.alpn = options.endpoint->alpn;
            }
            options.endpoint_alpn_overridden = true;
        } else if (argument == "--sni") {
            if (!options.endpoint.has_value()) {
                options.endpoint = transport::EndpointConfig{};
            }
            options.endpoint->sni = std::string(require_value("--sni"));
            for (auto& endpoint : options.endpoints) {
                endpoint.sni = options.endpoint->sni;
            }
        } else if (argument == "--cert") {
            options.tls.certificate_path = std::string(require_value("--cert"));
        } else if (argument == "--key") {
            options.tls.private_key_path = std::string(require_value("--key"));
        } else if (argument == "--ca") {
            options.tls.ca_path = std::string(require_value("--ca"));
        } else if (argument == "--insecure") {
            options.tls.insecure_skip_verify = true;
        } else if (argument == "--webtransport-allow-missing-reset-stream-at") {
            options.webtransport_allow_missing_reset_stream_at = true;
        } else if (argument == "--quic-idle-timeout") {
            options.quic_idle_timeout_ms = parse_quic_idle_timeout(require_value("--quic-idle-timeout"));
        } else if (argument == "--cc-algo") {
            options.congestion_control = parse_congestion_control(require_value("--cc-algo"));
        } else if (argument == "--draft") {
            options.draft_version = parse_draft(require_value("--draft"));
        } else if (argument == "--namespace") {
            if (url_set) {
                throw std::runtime_error("--url and --namespace are mutually exclusive");
            }
            options.track_namespace = std::string(require_value("--namespace"));
            namespace_set = true;
        } else if (argument == "--forward") {
            options.forward = parse_forward_flag(require_value("--forward"));
        } else if (argument == "--publish-catalog") {
            options.publish_catalog = true;
        } else if (argument == "--sap") {
            options.include_sap = true;
        } else if (argument == "--msf-timeline") {
            options.include_msf_timeline = true;
        } else if (argument == "--msf-timeline-per-track") {
            options.include_msf_timeline = true;
            options.msf_timeline_per_track = true;
        } else if (argument == "--packaging") {
            const auto value = require_value("--packaging");
            if (value == "cmaf") {
                options.media_packaging = MediaPackaging::kCmaf;
            } else if (value == "loc") {
                options.media_packaging = MediaPackaging::kLoc;
            } else if (value == "locmaf") {
                options.media_packaging = MediaPackaging::kLocmaf;
            } else {
                throw std::runtime_error("--packaging must be cmaf, locmaf, or loc");
            }
        } else if (argument == "--locmaf-version") {
            const auto value = require_value("--locmaf-version");
            const auto version = locmaf_version_from_string(value);
            if (!version.has_value()) {
                throw std::runtime_error("--locmaf-version must be 0.3 or 0.4");
            }
            options.locmaf_version = *version;
            locmaf_version_given = true;
        } else if (argument == "--msf-version") {
            const auto value = require_value("--msf-version");
            if (value == "01") {
                options.msf_version = MsfVersion::k01;
            } else if (value == "02") {
                options.msf_version = MsfVersion::k02;
            } else {
                throw std::runtime_error("--msf-version must be 01 or 02");
            }
        } else if (argument == "--coalesce-cmaf-chunks") {
            options.split_cmaf_chunks = false;
        } else if (argument == "--stream-per-object") {
            options.stream_per_object = true;
        } else if (argument == "--timeout") {
            options.subscriber_timeout = parse_timeout(require_value("--timeout"));
        } else if (argument == "--retry") {
            options.retry_count = parse_retry_count(require_value("--retry"));
            retry_set = true;
        } else if (argument == "--preannounce-tracks") {
            options.preannounce_tracks = true;
        } else if (argument == "--moq-impl-id") {
            options.moq_impl_id = true;
        } else if (argument == "--paced") {
            options.paced = true;
        } else if (argument == "--loop") {
            options.loop = true;
        } else if (argument == "--vod") {
            options.vod = true;
        } else if (argument == "--catalog-republish-interval") {
            options.catalog_republish_interval =
                parse_catalog_republish_interval(require_value("--catalog-republish-interval"));
        } else if (argument == "--initial-group-id") {
            options.initial_group_id = parse_initial_group_id(require_value("--initial-group-id"));
            initial_group_id_set = true;
        } else if (argument == "--video-alt-group") {
            options.video_alt_group = parse_video_alt_group(require_value("--video-alt-group"));
        } else if (argument == "--fetch-retention-groups") {
            options.fetch_retention.groups = static_cast<std::size_t>(
                parse_fetch_retention(require_value("--fetch-retention-groups"), "--fetch-retention-groups"));
        } else if (argument == "--audio-group-frames") {
            options.audio_group_frames = parse_audio_group_frames(require_value("--audio-group-frames"));
        } else if (argument == "--publisher-priority") {
            try {
                options.publisher_priorities = parse_publisher_priorities(require_value("--publisher-priority"));
            } catch (const std::invalid_argument& error) {
                throw std::runtime_error(error.what());
            }
        } else if (argument == "--drm-config") {
            // Parsed eagerly, not stored as a path: a malformed DRM config
            // must fail before publishing starts rather than publish with
            // partial configuration.
            options.drm_systems = parse_drm_config_file(std::string(require_value("--drm-config")));
        } else if (argument == "--emit-dir") {
            options.emit_dir = std::filesystem::path(require_value("--emit-dir"));
        } else if (argument == "--dump-plan") {
            options.dump_plan = true;
        } else if (argument == "--print-msf-urls") {
            options.print_msf_urls = true;
        } else if (argument == "--version" || argument == "-V") {
            options.show_version = true;
            return options;
        } else if (argument == "--help" || argument == "-h") {
            throw std::runtime_error("");
        } else {
            throw std::runtime_error(std::string("unknown argument: ") + std::string(argument));
        }
    }

    const auto profile = auth_profile.value_or(cat4moq::Profile::kC4m01);
    if (auth_token_type && (profile == cat4moq::Profile::kC4m01 || profile == cat4moq::Profile::kC4m02)) {
        throw std::runtime_error("--auth-token-type requires an explicit compatibility --auth-profile");
    }
    if (auth_token_type && options.draft_version == DraftVersion::kDraft16 &&
        *auth_token_type > ((std::uint64_t{1} << 62) - 1)) {
        throw std::runtime_error("--auth-token-type exceeds the selected draft's integer range");
    }
    if ((auth_profile || auth_token_type) && !options.msf_c4m_token &&
        !auth_token_file && !auth_setup_token_file && !auth_action_token_file) {
        throw std::runtime_error("explicit authorization configuration requires a credential file or MSF c4m token");
    }
    if (auth_token_file && (auth_setup_token_file || auth_action_token_file)) {
        throw std::runtime_error("--auth-token-file conflicts with separate setup/action credential files");
    }
    if (options.msf_c4m_token && (auth_token_file || auth_setup_token_file || auth_action_token_file)) {
        throw std::runtime_error("MSF c4m credential conflicts with credential files");
    }
    auto make_credential = [&](std::vector<std::uint8_t> bytes) {
        return cat4moq::Credential{.cwt = std::move(bytes), .profile = profile, .token_type = auth_token_type};
    };
    if (options.msf_c4m_token) {
        std::vector<std::uint8_t> bytes;
        try {
            // MSF specifies base64. Also accept the base64url extension, but
            // choose one alphabet before decoding so mixed input still fails.
            const bool url_safe = options.msf_c4m_token->find_first_of("+/") == std::string::npos;
            bytes = cat4moq::decode_base64_token(*options.msf_c4m_token, url_safe);
        } catch (const std::exception&) {
            throw std::runtime_error("MSF c4m credential is empty, malformed, or oversized");
        }
        if (bytes.empty() || bytes.size() > cat4moq::kMaxCredentialBytes) {
            throw std::runtime_error("MSF c4m credential must contain 1 to 16384 bytes");
        }
        options.authorization.setup_credential = make_credential(std::move(bytes));
        options.authorization.action_credential = options.authorization.setup_credential;
    } else if (auth_token_file) {
        options.authorization.setup_credential = make_credential(read_credential_file(*auth_token_file));
        options.authorization.action_credential = options.authorization.setup_credential;
    } else {
        if (auth_setup_token_file) {
            options.authorization.setup_credential = make_credential(read_credential_file(*auth_setup_token_file));
        }
        if (auth_action_token_file) {
            options.authorization.action_credential = make_credential(read_credential_file(*auth_action_token_file));
        }
    }

    if (auth_dpop_token_type && !auth_dpop_key_file) {
        throw std::runtime_error("--auth-dpop-token-type requires --auth-dpop-key-file");
    }
    if (auth_dpop_key_file) {
        if (!options.authorization.configured()) {
            throw std::runtime_error("--auth-dpop-key-file requires a credential file or MSF c4m token to bind the proof to");
        }
        if (auth_dpop_key_file->empty()) throw std::runtime_error("--auth-dpop-key-file path must not be empty");
        std::ifstream input(*auth_dpop_key_file, std::ios::binary);
        if (!input) throw std::runtime_error("cannot open DPoP key file");
        std::string pem(cat4moq::kMaxCredentialBytes + 1, '\0');
        input.read(pem.data(), static_cast<std::streamsize>(pem.size()));
        pem.resize(static_cast<std::size_t>(input.gcount()));
        if (input.bad() || pem.size() > cat4moq::kMaxCredentialBytes) {
            throw std::runtime_error("DPoP key file cannot be read or exceeds 16384 bytes");
        }
        try {
            options.authorization.dpop_signer = cat4moq::DpopSigner::from_pem(pem);
        } catch (const cat4moq::AuthorizationError& error) {
            throw std::runtime_error(std::string("--auth-dpop-key-file: ") + error.what());
        }
        if (auth_dpop_token_type) options.authorization.dpop_signer->token_type = *auth_dpop_token_type;
    }

    if (options.media_packaging == MediaPackaging::kLocmaf &&
        (options.stream_per_object || !options.split_cmaf_chunks)) {
        throw std::runtime_error("LOCMAF requires one chunk per object and one subgroup per group; "
                                 "--stream-per-object and --coalesce-cmaf-chunks are incompatible");
    }

    if (locmaf_version_given && options.media_packaging != MediaPackaging::kLocmaf) {
        throw std::runtime_error("--locmaf-version requires --packaging locmaf");
    }
    if (options.locmaf_version != LocmafVersion::k03) {
        if (options.msf_version != MsfVersion::k02) {
            throw std::runtime_error("--locmaf-version 0.4 signals its version in packagingMetadata, which "
                                     "requires --msf-version 02");
        }
    }

    if (options.audio_group_frames != 1 && options.media_packaging != MediaPackaging::kLoc) {
        throw std::runtime_error("--audio-group-frames requires --packaging loc; CMAF and LOCMAF audio "
                                 "follows the video groups");
    }

    if (options.audio_group_frames != 1 && options.live_source == LiveSourceKind::kDash) {
        std::cerr << "warning: --audio-group-frames with --live-source dash ends each group's stream when the next "
                     "group starts, not on its last frame\n";
    }

    if (options.publisher_priorities) {
        if (!is_draft18_or_later(options.draft_version)) {
            throw std::runtime_error("--publisher-priority requires --draft 18 or later");
        }
        if (!options.endpoint.has_value()) {
            throw std::runtime_error("--publisher-priority requires --endpoint");
        }
    }

    if (options.media_packaging == MediaPackaging::kLoc) {
        if (!is_draft18_or_later(options.draft_version)) {
            throw std::runtime_error("LOC-05 requires --draft 18 or later");
        }
        if (options.stream_per_object || !options.split_cmaf_chunks) {
            throw std::runtime_error("LOC requires one sample per object and a stream per GOP");
        }
    }

    const bool live_source_uses_stdin =
        options.live_source == LiveSourceKind::kAuto ||
        options.live_source == LiveSourceKind::kStdin;
    if (live_source_uses_stdin &&
        options.input_source.kind == InputSourceKind::kFile &&
        options.input_source.path.empty()) {
        throw std::runtime_error("missing required --input argument");
    }

    const bool live_source_uses_srt =
        options.live_source == LiveSourceKind::kSrt;
    const bool live_source_uses_dash =
        options.live_source == LiveSourceKind::kDash;
    if (live_source_uses_srt && !options.srt_config_path.has_value()) {
        throw std::runtime_error("--live-source srt requires --srt-config");
    }
    if (live_source_uses_srt && !options.endpoint.has_value()) {
        throw std::runtime_error("--live-source srt requires --endpoint");
    }
    if (!live_source_uses_srt && options.srt_config_path.has_value()) {
        throw std::runtime_error("--srt-config requires --live-source srt");
    }
    if (live_source_uses_dash && !options.dash_listen.has_value()) {
        throw std::runtime_error("--live-source dash requires --dash-listen");
    }
    if (live_source_uses_dash && !options.endpoint.has_value() && !options.dump_plan) {
        throw std::runtime_error("--live-source dash requires --endpoint or --dump-plan");
    }
    if (!live_source_uses_dash && options.dash_listen.has_value()) {
        throw std::runtime_error("--dash-listen requires --live-source dash");
    }
    if (!live_source_uses_dash && dash_path_set) {
        throw std::runtime_error("--dash-path requires --live-source dash");
    }
    if (!live_source_uses_dash && dash_queue_depth_set) {
        throw std::runtime_error("--dash-queue-depth requires --live-source dash");
    }
    if (!options.dash_path_prefix.empty() && options.dash_path_prefix.front() != '/') {
        throw std::runtime_error("--dash-path must start with /");
    }
    // A file is published from its own plan, not as a live track that a
    // restarted publisher resumes, so the option has nothing to apply to.
    if (initial_group_id_set && !live_source_uses_srt && !live_source_uses_dash &&
        options.input_source.kind != InputSourceKind::kStdin) {
        throw std::runtime_error(
            "--initial-group-id requires live input (--input -, --live-source srt, or --live-source dash)");
    }
    // SRT callers are independent sources rather than alternates, and the
    // LL-DASH ingest already groups its video representations. Without an
    // endpoint, stdin is read whole and rendered as a batch plan, which does
    // not take the option either.
    if (options.video_alt_group &&
        (!live_source_uses_stdin || options.input_source.kind != InputSourceKind::kStdin ||
         !options.endpoint.has_value())) {
        throw std::runtime_error("--video-alt-group requires live stdin publishing (--input - with --endpoint)");
    }

    // Only the LL-DASH ingest publishes through publish_live_objects, the one
    // path that keeps media Objects for FETCH, and only on draft 18.
    if (options.fetch_retention.enabled()) {
        if (!live_source_uses_dash) {
            throw std::runtime_error("--fetch-retention-groups requires --live-source dash");
        }
        if (options.draft_version != DraftVersion::kDraft18) {
            throw std::runtime_error("--fetch-retention-groups requires --draft 18");
        }
    }

    if (options.endpoint.has_value() && options.endpoint->host.empty()) {
        throw std::runtime_error("--alpn and --sni require --endpoint to be provided first");
    }
    if (retry_set && options.endpoints.empty()) {
        throw std::runtime_error("--retry requires --endpoint or --url");
    }

    // Resolve any --url connection requirement against --transport exactly
    // once, regardless of which flag appeared first on the command line.
    if (url_required_transport.has_value()) {
        if (transport_set && options.transport != *url_required_transport) {
            throw std::runtime_error(
                "--url specifies a connection type that conflicts with --transport");
        }
        options.transport = *url_required_transport;
        options.transport_explicit = true;
    }

    if (options.webtransport_allow_missing_reset_stream_at &&
        options.transport != transport::TransportKind::kWebTransport) {
        throw std::runtime_error(
            "--webtransport-allow-missing-reset-stream-at requires --transport webtransport");
    }

    if (options.endpoint.has_value()) {
        options.endpoint->transport = options.transport;
        options.endpoint->webtransport_allow_missing_reset_stream_at =
            options.webtransport_allow_missing_reset_stream_at;
        options.endpoint->idle_timeout_ms = options.quic_idle_timeout_ms;
        options.endpoint->congestion_control = options.congestion_control;
        for (auto& endpoint : options.endpoints) {
            endpoint.transport = options.transport;
            endpoint.webtransport_allow_missing_reset_stream_at =
                options.webtransport_allow_missing_reset_stream_at;
            endpoint.idle_timeout_ms = options.quic_idle_timeout_ms;
            endpoint.congestion_control = options.congestion_control;
        }
    }
    if (options.transport == transport::TransportKind::kWebTransport) {
        if (!options.endpoint.has_value()) {
            throw std::runtime_error("--transport webtransport requires --endpoint");
        }
        const bool all_paths_explicit =
            std::all_of(options.endpoints.begin(), options.endpoints.end(),
                        [](const transport::EndpointConfig& endpoint) {
                            return endpoint.path_explicit;
                        });
        if (!all_paths_explicit) {
            if (options.endpoints.size() == 1) {
                throw std::runtime_error("--transport webtransport requires an endpoint path such as https://host:port/moq");
            }
            throw std::runtime_error(
                "all WebTransport endpoints require an explicit path such as https://host:port/moq");
        }
    }
    if (options.track_namespace.empty()) {
        throw std::runtime_error("--namespace must not be empty");
    }

    // Content protection is detected from the CMAF initialization segment's
    // sinf/schm/schi/tenc boxes and the moov-level pssh siblings, so it works
    // on any live path that receives a real init segment: the DASH CTE ingest
    // and the live stdin path both do. SRT does not -- it carries MPEG-TS and
    // the publisher synthesises a CMAF init segment from parsed elementary
    // streams, so there are no CENC boxes to detect and nothing --drm-config
    // could describe.
    if (!options.drm_systems.empty() && live_source_uses_srt) {
        throw std::runtime_error(
            "--drm-config is not supported with --live-source srt: SRT carries MPEG-TS, "
            "which has no CMAF CENC metadata (no sinf, tenc, or pssh boxes) for the "
            "publisher to detect, so there is no content protection to describe");
    }

    return options;
}

std::string build_version_banner() {
    return "openmoq-publisher " + std::string(version_full()) + " (commit " +
           std::string(git_commit()) + ")";
}

std::string build_usage(const char* argv0) {
    return build_version_banner() + "\nUsage: " + argv0 +
           " --input <mp4|-> [--live-source auto|stdin|srt|dash] [--srt-config <path>]"
           " [--dash-listen host:port] [--dash-path <prefix>] [--dash-queue-depth <count>]"
           " [--transport raw|webtransport] [--quic-stack picoquic|quicst] [--libmoq-backend auto|picoquic|mvfst|msquic|quicst] [--draft 16|18|21|22|23] [--namespace <value>] [--forward 0|1] [--timeout <seconds>]"
           " [--publish-catalog] [--sap] [--msf-timeline] [--msf-timeline-per-track] [--coalesce-cmaf-chunks] [--stream-per-object] [--paced] [--loop] [--preannounce-tracks] [--moq-impl-id] [--dump-plan] [--print-msf-urls] [--emit-dir <dir>]"
           " [--packaging cmaf|locmaf|loc] [--locmaf-version 0.3|0.4] [--msf-version 01|02] [--vod] [--catalog-republish-interval <seconds>] [--initial-group-id <N|time>] [--video-alt-group <N>] [--audio-group-frames <N>] [--drm-config <path>]"
           " [--fetch-retention-groups <N>]"
           " [--publisher-priority audio=N,video=N,catalog=N,other=N]"
           " [--endpoint host:port|moqt://host:port/path|https://host:port/path]... [--url moqt://host/path#msf:ns--track] [--alpn value] [--sni value]"
           " [--webtransport-allow-missing-reset-stream-at] [--quic-idle-timeout <ms>]"
           " [--cc-algo newreno|cubic|dcubic|fast|bbr|bbr1|prague|c4]"
           " [--retry <count>]"
           " [--auth-profile c4m-01|c4m-02|moqx-compat|red5-cose-compat] [--auth-token-file <path>]"
           " [--auth-setup-token-file <path>] [--auth-action-token-file <path>] [--auth-token-type <uint>]"
           " [--auth-dpop-key-file <pem>] [--auth-dpop-token-type <uint>]"
           " [--cert file] [--key file] [--ca file] [--insecure]"
           " [--version] [--help]";
}

}  // namespace openmoq::publisher
