#include "openmoq/publisher/cli_options.h"
#include "openmoq/publisher/msf_url.h"
#include "openmoq/publisher/version.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using openmoq::publisher::CliOptions;
using openmoq::publisher::LocmafVersion;
using openmoq::publisher::ConnectionRequirement;
using openmoq::publisher::build_track_msf_url;
using openmoq::publisher::build_usage;
using openmoq::publisher::build_version_banner;
using openmoq::publisher::parse_cli_options;
using openmoq::publisher::cat4moq::Profile;

bool expect(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        return false;
    }
    return true;
}

CliOptions parse(std::vector<std::string> args) {
    std::vector<char*> argv;
    argv.reserve(args.size());
    for (auto& arg : args) {
        argv.push_back(arg.data());
    }
    return parse_cli_options(static_cast<int>(argv.size()), argv.data());
}

bool parse_throws(std::vector<std::string> args, const std::string& fragment,
                  const std::string& message) {
    try {
        parse(std::move(args));
    } catch (const std::runtime_error& error) {
        const std::string what = error.what();
        if (what.find(fragment) != std::string::npos) {
            return true;
        }
        std::cerr << "FAIL: " << message << " (threw, but message was \"" << what
                  << "\" and did not contain \"" << fragment << "\")\n";
        return false;
    }
    std::cerr << "FAIL: " << message << " (did not throw)\n";
    return false;
}

// A minimal, valid single-system --drm-config file, written to a fresh path
// each call so parallel test blocks never race on the same file.
std::filesystem::path write_drm_config_file(std::string_view name) {
    const std::filesystem::path config_path = std::filesystem::temp_directory_path() / name;
    std::ofstream out(config_path);
    out << R"({
  "systems": [
    {
      "systemID": "edef8ba9-79d6-4ace-a3c8-27dcd51d21ed",
      "laURL": "https://widevine.example.com/proxy"
    }
  ]
})";
    return config_path;
}

}  // namespace

int main() {
    bool ok = true;

    const auto auth_file = std::filesystem::temp_directory_path() /
        ("moqxr-cli-cat-token-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const std::vector<std::uint8_t> expected_cwt{0xd0, 0x83, 0x40, 0xa0, 0x40};
    {
        std::ofstream output(auth_file, std::ios::binary);
        output << "hex:d08340a040";
    }
    try {
        const auto options = parse({"prog", "--input", "sample.mp4", "--auth-token-file", auth_file.string()});
        ok &= expect(options.authorization.setup_credential && options.authorization.action_credential,
                     "common file must configure setup and action authorization");
        if (options.authorization.setup_credential && options.authorization.action_credential) {
            ok &= expect(options.authorization.setup_credential->cwt == expected_cwt &&
                         options.authorization.action_credential->cwt == expected_cwt,
                         "hex credential must reach setup and action unchanged");
            ok &= expect(options.authorization.setup_credential->profile == Profile::kC4m01 &&
                         !options.authorization.setup_credential->token_type,
                         "new file credentials must use strict profile without override");
        }
    } catch (const std::runtime_error& error) {
        ok &= expect(false, std::string("credential file must be accepted: ") + error.what());
    }
    ok &= parse_throws({"prog", "--input", "sample.mp4", "--url",
                       "moqt://h/p#msf:ns--catalog&c4m=not@base64"},
                      "credential", "malformed MSF credentials must be rejected");
    for (const auto* profile : {"c4m-01", "c4m-02", "moqx-compat", "red5-cose-compat"}) {
        try {
            const auto options = parse({"prog", "--input", "sample.mp4", "--auth-token-file", auth_file.string(),
                                        "--auth-profile", profile});
            const auto expected_profile = std::string_view(profile) == "c4m-01" ? Profile::kC4m01
                                        : std::string_view(profile) == "c4m-02" ? Profile::kC4m02
                                        : std::string_view(profile) == "moqx-compat" ? Profile::kMoqxCompat
                                        : Profile::kRed5CoseCompat;
            ok &= expect(options.authorization.setup_credential &&
                         options.authorization.setup_credential->profile == expected_profile,
                         "profile must survive flag ordering without a downgrade");
        } catch (const std::runtime_error& error) {
            ok &= expect(false, std::string("explicit credential profile must parse: ") + error.what());
        }
    }
    {
        const auto key_file = std::filesystem::temp_directory_path() /
            ("moqxr-cli-dpop-key-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        {
            std::ofstream output(key_file, std::ios::binary);
            output << "-----BEGIN PRIVATE KEY-----\n"
                   "MIGHAgEAMBMGByqGSM49AgEGCCqGSM49AwEHBG0wawIBAQQgU3h+w6OcQb7NjtQ7\n"
                   "6aieEEHRnxoVYpDlWpCL05Z90DqhRANCAASPODFHeV2mkUnOM2ZV8dKYrtDudx2H\n"
                   "3j9HRjWk4R/IkLcCEfFyvYPuTzwqIhB6kV8vu8VnscyTUEw/WNV6tvXV\n"
                   "-----END PRIVATE KEY-----\n";
        }
        try {
            const auto options = parse({"prog", "--input", "sample.mp4", "--auth-token-file", auth_file.string(),
                                        "--auth-dpop-key-file", key_file.string()});
            ok &= expect(options.authorization.dpop_signer.has_value(), "DPoP key file configures a signer");
            ok &= expect(options.authorization.dpop_signer && options.authorization.dpop_signer->token_type == 17,
                         "proof token type defaults to 17");
            ok &= expect(options.authorization.dpop_signer && options.authorization.dpop_signer->thumbprint_hex().size() == 64,
                         "signer exposes its thumbprint");
            const auto typed = parse({"prog", "--input", "sample.mp4", "--auth-token-file", auth_file.string(),
                                      "--auth-dpop-key-file", key_file.string(), "--auth-dpop-token-type", "33"});
            ok &= expect(typed.authorization.dpop_signer && typed.authorization.dpop_signer->token_type == 33,
                         "proof token type override");
        } catch (const std::runtime_error& error) {
            ok &= expect(false, std::string("DPoP key file must be accepted: ") + error.what());
        }
        ok &= parse_throws({"prog", "--input", "sample.mp4", "--auth-dpop-key-file", key_file.string()},
                          "credential", "a DPoP key without a credential is refused");
        ok &= parse_throws({"prog", "--input", "sample.mp4", "--auth-token-file", auth_file.string(),
                           "--auth-dpop-token-type", "33"},
                          "dpop", "a proof token type without a key is refused");
        ok &= parse_throws({"prog", "--input", "sample.mp4", "--auth-token-file", auth_file.string(),
                           "--auth-dpop-key-file", key_file.string(), "--auth-dpop-key-file", key_file.string()},
                          "already", "duplicate DPoP key flags are rejected");
        ok &= parse_throws({"prog", "--input", "sample.mp4", "--auth-token-file", auth_file.string(),
                           "--auth-dpop-key-file", auth_file.string()},
                          "PEM private key", "a non-key file is refused");
        std::filesystem::remove(key_file);
    }
    for (const auto* flag : {"--auth-setup-token-file", "--auth-action-token-file"}) {
        ok &= parse_throws({"prog", "--input", "sample.mp4", flag, auth_file.string(),
                           "--auth-token-file", auth_file.string()},
                          "conflict", "common and separate credential files must conflict");
        ok &= parse_throws({"prog", "--input", "sample.mp4", "--auth-token-file", auth_file.string(),
                           flag, auth_file.string()},
                          "conflict", "credential conflicts must be order independent");
    }
    for (const auto* flag : {"--auth-token-file", "--auth-setup-token-file", "--auth-action-token-file"}) {
        ok &= parse_throws({"prog", "--input", "sample.mp4", flag, auth_file.string(), flag, auth_file.string()},
                          "already", "duplicate credential file flags must be rejected");
        for (const bool url_first : {false, true}) {
            std::vector<std::string> args{"prog", "--input", "sample.mp4"};
            const std::vector<std::string> url{"--url", "moqt://h/p#msf:ns--catalog&c4m=0INAoEA"};
            const std::vector<std::string> file{flag, auth_file.string()};
            const auto& first = url_first ? url : file;
            const auto& second = url_first ? file : url;
            args.insert(args.end(), first.begin(), first.end());
            args.insert(args.end(), second.begin(), second.end());
            ok &= parse_throws(args, "conflict", "MSF and file credentials must conflict in either order");
        }
    }
    ok &= parse_throws({"prog", "--input", "sample.mp4", "--auth-profile", "c4m-01", "--auth-profile", "moqx-compat"},
                      "already", "duplicate profiles must be rejected");
    ok &= parse_throws({"prog", "--input", "sample.mp4", "--auth-token-type", "16", "--auth-token-type", "1"},
                      "already", "duplicate token types must be rejected");
    ok &= parse_throws({"prog", "--input", "sample.mp4", "--auth-token-type", "1"},
                      "compat", "strict profile must reject token-type overrides");
    ok &= parse_throws({"prog", "--input", "sample.mp4", "--auth-profile", "moqx-compat"},
                      "requires a credential", "explicit profile without credentials must not publish anonymously");
    ok &= parse_throws({"prog", "--input", "sample.mp4", "--auth-profile", "red5-cose-compat",
                       "--auth-token-type", "16"},
                      "requires a credential", "explicit token type without credentials must not publish anonymously");
    ok &= parse_throws({"prog", "--input", "sample.mp4", "--auth-profile", "unknown"},
                      "--auth-profile", "unknown profile must be rejected");
    for (const auto* type : {"", "-1", "+1", "1x", "4611686018427387904", "18446744073709551616"}) {
        ok &= parse_throws({"prog", "--input", "sample.mp4", "--auth-profile", "moqx-compat", "--auth-token-type", type, "--draft", "16"},
                          "--auth-token-type", "malformed or out-of-range token type must be rejected");
    }
    for (const auto* token : {"", "A", "AB", "AA=", "AA===", "AA+_", "AA AA", "+_8="}) {
        ok &= parse_throws({"prog", "--input", "sample.mp4", "--url",
                           std::string("moqt://h/p#msf:ns--catalog&c4m=") + token},
                          "credential", "MSF must reject malformed base64url");
    }
    for (const auto* token : {"+/8=", "-_8"}) {
        try {
            const auto options = parse({"prog", "--input", "sample.mp4", "--url",
                                         std::string("moqt://h/p#msf:ns--catalog&c4m=") + token});
            ok &= expect(options.authorization.setup_credential &&
                         options.authorization.setup_credential->cwt == std::vector<std::uint8_t>({0xfb, 0xff}),
                         "MSF must decode standard base64 and the base64url extension without changing bytes");
        } catch (const std::runtime_error& error) {
            ok &= expect(false, std::string("MSF credential alphabet must parse: ") + error.what());
        }
    }
    for (const std::string& malformed : {std::string(), std::string("hex:0"), std::string("hex:xx"),
                                        std::string("base64:AB"), std::string(16385, '\x80'),
                                        std::string(65537, 'A')}) {
        {
            std::ofstream output(auth_file, std::ios::binary);
            output << malformed;
        }
        ok &= parse_throws({"prog", "--input", "sample.mp4", "--auth-token-file", auth_file.string()},
                          "credential", "empty, malformed, or oversized credentials must be rejected");
    }
    try {
        parse({"prog", "--input", "sample.mp4", "--url",
               "moqt://h/p#msf:ns--catalog&c4m=0INAoEA&TOP_SECRET"});
        ok &= expect(false, "malformed MSF URL must throw");
    } catch (const std::runtime_error& error) {
        ok &= expect(std::string(error.what()).find("TOP_SECRET") == std::string::npos,
                     "MSF parse diagnostics must not echo fragment contents");
    }
    for (const std::string& encoded : {std::string("base64:0INAoEA=\n"), std::string("hex:d08340a040\n"),
                                      std::string("\xd0\x83\x40\xa0\x40", 5)}) {
        {
            std::ofstream output(auth_file, std::ios::binary);
            output << encoded;
        }
        const auto options = parse({"prog", "--input", "sample.mp4", "--auth-token-file", auth_file.string()});
        ok &= expect(options.authorization.setup_credential &&
                     options.authorization.setup_credential->cwt == expected_cwt,
                     "raw, hex, and base64 files must produce the exact same credential bytes");
    }
    const auto action_file = auth_file.string() + "-action";
    {
        std::ofstream output(action_file, std::ios::binary);
        output << "hex:010002";
    }
    const auto separate = parse({"prog", "--input", "sample.mp4", "--auth-setup-token-file", auth_file.string(),
                                 "--auth-token-type", "1", "--auth-profile", "red5-cose-compat",
                                 "--auth-action-token-file", action_file});
    ok &= expect(separate.authorization.setup_credential && separate.authorization.action_credential,
                 "separate credentials must configure both independent roles");
    if (separate.authorization.setup_credential && separate.authorization.action_credential) {
        ok &= expect(separate.authorization.setup_credential->cwt == expected_cwt &&
                     separate.authorization.action_credential->cwt == std::vector<std::uint8_t>({1, 0, 2}),
                     "separate credentials must retain their distinct binary contents");
        ok &= expect(separate.authorization.setup_credential->token_type == 1 &&
                     separate.authorization.action_credential->token_type == 1,
                     "compatibility override before profile must apply to both roles");
    }
    const auto action_only = parse({"prog", "--input", "sample.mp4", "--auth-action-token-file", action_file});
    ok &= expect(!action_only.authorization.setup_credential && action_only.authorization.action_credential,
                 "action-only credential must not be sent during setup");
    const auto setup_only = parse({"prog", "--input", "sample.mp4", "--auth-setup-token-file", auth_file.string()});
    ok &= expect(setup_only.authorization.setup_credential && !setup_only.authorization.action_credential,
                 "setup-only credential must not become an action credential");
    std::filesystem::remove(action_file);
    {
        std::ofstream output(auth_file, std::ios::binary);
        output << std::string(16384, '\0');
    }
    const auto maximum = parse({"prog", "--input", "sample.mp4", "--auth-token-file", auth_file.string(),
                                "--endpoint", "first.example:443", "--endpoint", "second.example:443",
                                "--auth-profile", "moqx-compat", "--auth-token-type", "4611686018427387903"});
    ok &= expect(maximum.authorization.setup_credential &&
                 maximum.authorization.setup_credential->cwt == std::vector<std::uint8_t>(16384, 0) &&
                 maximum.authorization.setup_credential->token_type == ((std::uint64_t{1} << 62) - 1) &&
                 maximum.endpoints.size() == 2,
                 "maximum-sized binary credential and type must support explicitly configured failover endpoints");
    try {
        const auto draft18_maximum = parse({"prog", "--input", "sample.mp4", "--auth-token-file", auth_file.string(),
                                             "--auth-token-type", "18446744073709551615", "--draft", "18",
                                             "--auth-profile", "moqx-compat"});
        ok &= expect(draft18_maximum.authorization.setup_credential &&
                     draft18_maximum.authorization.setup_credential->token_type == UINT64_MAX,
                     "draft18 must retain the full 64-bit token type");
    } catch (const std::runtime_error& error) {
        ok &= expect(false, std::string("draft18 maximum token type must parse: ") + error.what());
    }
    std::filesystem::remove(auth_file);
    ok &= parse_throws({"prog", "--input", "sample.mp4", "--auth-token-file", auth_file.string()},
                      "credential", "missing credential files must be rejected");

    try {
        const auto options = parse({"prog", "--input", "sample.mp4", "--packaging", "locmaf"});
        ok &= expect(options.media_packaging == openmoq::publisher::MediaPackaging::kLocmaf,
                     "explicit LOCMAF packaging must be retained");
    } catch (const std::runtime_error& error) {
        ok &= expect(false, std::string("LOCMAF opt-in must parse: ") + error.what());
    }
    ok &= parse_throws({"prog", "--input", "sample.mp4", "--packaging", "unknown"},
                       "--packaging must be", "invalid packaging must be rejected");
    for (const auto* incompatible : {"--stream-per-object", "--coalesce-cmaf-chunks"}) {
        ok &= parse_throws({"prog", "--input", "sample.mp4", "--packaging", "locmaf", incompatible},
                           "LOCMAF requires", "LOCMAF must reject incompatible delivery modes");
    }
    ok &= expect(parse({"prog", "--input", "sample.mp4", "--packaging", "cmaf"}).media_packaging ==
                     openmoq::publisher::MediaPackaging::kCmaf, "explicit CMAF must remain available");

    {
        const CliOptions options = parse({"openmoq-publisher", "--input", "sample.mp4"});
        ok &= expect(options.subscriber_timeout == std::chrono::seconds(30),
                     "expected default subscriber timeout to be 30 seconds");
        ok &= expect(options.split_cmaf_chunks, "expected chunk splitting to be enabled by default");
        ok &= expect(options.media_packaging == openmoq::publisher::MediaPackaging::kCmaf,
                     "CMAF must remain the default packaging");
        ok &= expect(options.input_source.kind == openmoq::publisher::InputSourceKind::kFile,
                     "expected file input to remain the default input source kind");
        ok &= expect(options.input_source.path == "sample.mp4",
                     "expected file input path to be preserved");
        ok &= expect(options.transport == openmoq::publisher::transport::TransportKind::kRawQuic,
                     "expected raw transport to remain the default");
        ok &= expect(!options.include_sap, "expected SAP track creation to be disabled by default");
        ok &= expect(!options.include_msf_timeline, "expected MSF timeline track creation to be disabled by default");
    }

    {
        const CliOptions options =
            parse({"openmoq-publisher", "--input", "sample.mp4", "--transport", "webtransport",
                   "--endpoint", "https://relay.example.com:443/moq"});
        ok &= expect(options.transport == openmoq::publisher::transport::TransportKind::kWebTransport,
                     "expected --transport webtransport to select WebTransport mode");
        ok &= expect(options.endpoint.has_value(), "expected WebTransport endpoint to be parsed");
        ok &= expect(options.endpoint->transport == openmoq::publisher::transport::TransportKind::kWebTransport,
                     "expected endpoint transport kind to follow the CLI transport selection");
        ok &= expect(options.endpoint->path == "/moq", "expected WebTransport endpoint path to be preserved");
        ok &= expect(!options.endpoint->webtransport_allow_missing_reset_stream_at,
                     "expected reset_stream_at to be required by default");
    }

    {
        const CliOptions options =
            parse({"openmoq-publisher", "--input", "sample.mp4", "--transport", "webtransport",
                   "--webtransport-allow-missing-reset-stream-at",
                   "--endpoint", "https://primary.example.com:443/moq",
                   "--endpoint", "https://backup.example.com:443/moq"});
        ok &= expect(options.webtransport_allow_missing_reset_stream_at,
                     "expected --webtransport-allow-missing-reset-stream-at to be parsed");
        ok &= expect(options.endpoint->webtransport_allow_missing_reset_stream_at &&
                         options.endpoints.size() == 2 &&
                         options.endpoints[0].webtransport_allow_missing_reset_stream_at &&
                         options.endpoints[1].webtransport_allow_missing_reset_stream_at,
                     "expected the reset_stream_at opt-out to reach every endpoint");
    }

    {
        const CliOptions options =
            parse({"openmoq-publisher", "--input", "sample.mp4", "--quic-idle-timeout", "4000",
                   "--endpoint", "primary.example.com:4433", "--endpoint", "backup.example.com:4433"});
        ok &= expect(options.quic_idle_timeout_ms == 4000 && options.endpoint->idle_timeout_ms == 4000 &&
                         options.endpoints.size() == 2 && options.endpoints[0].idle_timeout_ms == 4000 &&
                         options.endpoints[1].idle_timeout_ms == 4000,
                     "expected --quic-idle-timeout to reach every endpoint");
        const CliOptions defaults =
            parse({"openmoq-publisher", "--input", "sample.mp4", "--endpoint", "primary.example.com:4433"});
        ok &= expect(defaults.endpoint->idle_timeout_ms == 0, "expected the picoquic default without the option");
    }

    for (const char* bad : {"999", "600001", "0", "-5", "abc"}) {
        ok &= expect(parse_throws({"openmoq-publisher", "--input", "sample.mp4", "--quic-idle-timeout", bad,
                                   "--endpoint", "relay.example.com:4433"},
                                  "--quic-idle-timeout",
                                  "expected an out-of-range --quic-idle-timeout to be rejected"),
                     std::string("quic idle timeout bound ") + bad);
    }

    for (const char* name : {"newreno", "cubic", "dcubic", "fast", "bbr", "bbr1", "prague", "c4"}) {
        const CliOptions options =
            parse({"openmoq-publisher", "--input", "sample.mp4", "--cc-algo", name,
                   "--endpoint", "primary.example.com:4433", "--endpoint", "backup.example.com:4433"});
        ok &= expect(options.endpoint->congestion_control == name && options.endpoints.size() == 2 &&
                         options.endpoints[0].congestion_control == name &&
                         options.endpoints[1].congestion_control == name,
                     std::string("expected --cc-algo to reach every endpoint: ") + name);
    }
    ok &= expect(parse({"openmoq-publisher", "--input", "sample.mp4", "--endpoint", "primary.example.com:4433"})
                     .endpoint->congestion_control.empty(),
                 "expected the picoquic default without --cc-algo");
    for (const char* bad : {"", "BBR", "bbr2", "reno"}) {
        ok &= expect(parse_throws({"openmoq-publisher", "--input", "sample.mp4", "--cc-algo", bad,
                                   "--endpoint", "relay.example.com:4433"},
                                  "--cc-algo", "expected an unknown --cc-algo to be rejected"),
                     std::string("congestion controller ") + bad);
    }

    ok &= expect(parse_throws({"openmoq-publisher", "--input", "sample.mp4",
                               "--webtransport-allow-missing-reset-stream-at",
                               "--endpoint", "relay.example.com:4433"},
                              "requires --transport webtransport",
                              "expected the reset_stream_at opt-out to be rejected on raw QUIC"),
                 "reset_stream_at opt-out transport gate");

    {
        const CliOptions options =
            parse({"openmoq-publisher", "--input", "sample.mp4",
                   "--endpoint", "primary.example.com:4433",
                   "--endpoint", "backup.example.com:4443", "--retry", "3"});
        ok &= expect(options.endpoints.size() == 2,
                     "expected repeated --endpoint values to form a failover list");
        ok &= expect(options.endpoints[0].host == "primary.example.com" &&
                         options.endpoints[0].port == 4433,
                     "expected the first --endpoint to remain the primary");
        ok &= expect(options.endpoints[1].host == "backup.example.com" &&
                         options.endpoints[1].port == 4443,
                     "expected failover endpoints to preserve command-line order");
        ok &= expect(options.retry_count == 3,
                     "expected --retry to configure retries per endpoint");
    }

    {
        const CliOptions options =
            parse({"openmoq-publisher", "--input", "sample.mp4",
                   "--endpoint", "relay.example.com:4433"});
        ok &= expect(options.retry_count == 0,
                     "expected omitted --retry to disable same-endpoint retries");
    }

    ok &= expect(parse_throws(
                         {"openmoq-publisher", "--input", "sample.mp4", "--retry", "-1"},
                         "--retry must be zero or greater",
                         "expected a negative retry count to be rejected"),
                 "expected --retry negative-value validation");
    ok &= expect(parse_throws(
                         {"openmoq-publisher", "--input", "sample.mp4", "--retry", "three"},
                         "--retry must be a valid integer",
                         "expected a nonnumeric retry count to be rejected"),
                 "expected --retry numeric validation");
    ok &= expect(parse_throws(
                         {"openmoq-publisher", "--input", "sample.mp4", "--retry", "1"},
                         "--retry requires --endpoint or --url",
                         "expected retry policy without a connection target to be rejected"),
                 "expected --retry endpoint validation");
    ok &= expect(parse_throws(
                         {"openmoq-publisher", "--input", "sample.mp4",
                          "--transport", "webtransport",
                          "--endpoint", "https://primary.example.com:443/moq",
                          "--endpoint", "backup.example.com:443"},
                         "all WebTransport endpoints require an explicit path",
                         "expected every failover endpoint to satisfy WebTransport path validation"),
                 "expected failover WebTransport path validation");

    {
        const CliOptions options =
            parse({"openmoq-publisher", "--input", "sample.mp4", "--timeout", "9", "--forward", "0"});
        ok &= expect(options.subscriber_timeout == std::chrono::seconds(9),
                     "expected --timeout to override subscriber timeout");
    }

    {
        const CliOptions options =
            parse({"openmoq-publisher", "--input", "sample.mp4", "--draft", "18"});
        ok &= expect(options.draft_version == openmoq::publisher::DraftVersion::kDraft18,
                     "expected --draft 18 to select draft-18 mode");
    }

    try {
        const CliOptions options =
            parse({"openmoq-publisher", "--input", "sample.mp4", "--draft", "21"});
        ok &= expect(options.draft_version == openmoq::publisher::DraftVersion::kDraft21,
                     "expected --draft 21 to select draft-21 mode");
    } catch (const std::exception& error) {
        ok &= expect(false, std::string("--draft 21 must parse: ") + error.what());
    }

    {
        const CliOptions options = parse(
            {"openmoq-publisher", "--input", "sample.mp4", "--endpoint", "203.0.113.10:443", "--sni", "moq-relay.red5.net"});
        ok &= expect(options.endpoint.has_value(), "expected endpoint to be present when parsing --sni");
        ok &= expect(options.endpoint->sni == "moq-relay.red5.net", "expected --sni to populate endpoint SNI");
    }

    try {
        const auto options = parse({"openmoq-publisher", "--input", "sample.mp4", "--draft", "22"});
        ok &= expect(options.draft_version == openmoq::publisher::DraftVersion::kDraft22,
                     "expected --draft 22 to select draft-22 mode");
    } catch (const std::exception& error) {
        ok &= expect(false, std::string("--draft 22 must parse: ") + error.what());
    }

    try {
        const auto options = parse({"openmoq-publisher", "--input", "sample.mp4", "--draft", "23"});
        ok &= expect(options.draft_version == openmoq::publisher::DraftVersion::kDraft23,
                     "expected --draft 23 to select draft-23 mode");
    } catch (const std::exception& error) {
        ok &= expect(false, std::string("--draft 23 must parse: ") + error.what());
    }

    {
        bool threw = false;
        try {
            static_cast<void>(parse({"openmoq-publisher", "--input", "sample.mp4", "--sni", "moq-relay.red5.net"}));
        } catch (const std::runtime_error& error) {
            threw = std::string(error.what()) == "--alpn and --sni require --endpoint to be provided first";
        }
        ok &= expect(threw, "expected --sni without --endpoint to be rejected");
    }

    {
        bool threw = false;
        try {
            static_cast<void>(parse({"openmoq-publisher", "--input", "sample.mp4", "--transport", "webtransport",
                                     "--endpoint", "relay.example.com:443"}));
        } catch (const std::runtime_error& error) {
            threw = std::string(error.what()) ==
                    "--transport webtransport requires an endpoint path such as https://host:port/moq";
        }
        ok &= expect(threw, "expected WebTransport transport mode to reject endpoints without a path");
    }

    {
        const CliOptions options =
            parse({"openmoq-publisher", "--input", "sample.mp4", "--publish-catalog"});
        ok &= expect(options.publish_catalog, "expected --publish-catalog to enable proactive catalog publish");
    }

    {
        const CliOptions options =
            parse({"openmoq-publisher", "--input", "sample.mp4", "--sap"});
        ok &= expect(options.include_sap, "expected --sap to enable SAP track creation");
    }

    {
        const CliOptions options =
            parse({"openmoq-publisher", "--input", "sample.mp4", "--msf-timeline"});
        ok &= expect(options.include_msf_timeline, "expected --msf-timeline to enable MSF timeline track creation");
        ok &= expect(!options.msf_timeline_per_track, "expected --msf-timeline alone to keep the shared timeline track");
        const auto per_track =
            parse({"openmoq-publisher", "--input", "sample.mp4", "--msf-timeline-per-track"});
        ok &= expect(per_track.include_msf_timeline && per_track.msf_timeline_per_track,
                     "expected --msf-timeline-per-track to enable per-track MSF timeline tracks");
    }

    {
        const CliOptions options =
            parse({"openmoq-publisher", "--input", "sample.mp4", "--coalesce-cmaf-chunks"});
        ok &= expect(!options.split_cmaf_chunks, "expected --coalesce-cmaf-chunks to disable default chunk splitting");
    }

    {
        const CliOptions options =
            parse({"openmoq-publisher", "--input", "sample.mp4", "--loop"});
        ok &= expect(options.loop, "expected --loop to keep publishing after the file reaches EOF");
    }

    {
        // MOQT_IMPLEMENTATION is a SHOULD in every draft, but is opt-in because the
        // value can fingerprint the endpoint.
        const CliOptions off = parse({"openmoq-publisher", "--input", "sample.mp4"});
        ok &= expect(!off.moq_impl_id, "expected MOQT_IMPLEMENTATION to be off by default");
        const CliOptions on = parse({"openmoq-publisher", "--input", "sample.mp4", "--moq-impl-id"});
        ok &= expect(on.moq_impl_id, "expected --moq-impl-id to send MOQT_IMPLEMENTATION in SETUP");
    }

    {
        // Timeline tracks are not rebased under --loop; the session warns
        // rather than refusing, so existing invocations keep working.
        const CliOptions options =
            parse({"openmoq-publisher", "--input", "sample.mp4", "--loop", "--msf-timeline", "--sap"});
        ok &= expect(options.loop && options.include_msf_timeline && options.include_sap,
                     "expected --loop to remain combinable with the timeline tracks");
    }

    {
        bool threw = false;
        try {
            static_cast<void>(parse({"openmoq-publisher", "--input", "sample.mp4", "--timeout", "-1"}));
        } catch (const std::runtime_error& error) {
            threw = std::string(error.what()) == "subscriber timeout must be zero or greater";
        }
        ok &= expect(threw, "expected negative --timeout to be rejected");
    }

    {
        const CliOptions options = parse({"openmoq-publisher", "--input", "sample.mp4"});
        ok &= expect(!options.vod, "expected live to remain the default (no --vod)");
        ok &= expect(options.catalog_republish_interval == std::chrono::seconds(0),
                     "expected catalog republication to be disabled by default");
    }

    {
        const CliOptions options =
            parse({"openmoq-publisher", "--input", "sample.mp4", "--vod"});
        ok &= expect(options.vod, "expected --vod to opt into VOD semantics");
    }

    {
        const CliOptions options = parse(
            {"openmoq-publisher", "--input", "sample.mp4", "--catalog-republish-interval", "45"});
        ok &= expect(options.catalog_republish_interval == std::chrono::seconds(45),
                     "expected --catalog-republish-interval to override the republish interval");
    }

    {
        bool threw = false;
        try {
            static_cast<void>(parse(
                {"openmoq-publisher", "--input", "sample.mp4", "--catalog-republish-interval", "-1"}));
        } catch (const std::runtime_error& error) {
            threw = std::string(error.what()) == "--catalog-republish-interval must be zero or greater";
        }
        ok &= expect(threw, "expected negative --catalog-republish-interval to be rejected");
    }

    {
        bool threw = false;
        try {
            static_cast<void>(parse(
                {"openmoq-publisher", "--input", "sample.mp4", "--catalog-republish-interval", "abc"}));
        } catch (const std::runtime_error& error) {
            threw = std::string(error.what()) == "--catalog-republish-interval must be a valid integer";
        }
        ok &= expect(threw, "expected a non-numeric --catalog-republish-interval to be rejected");
    }

    // --initial-group-id (MoqTransport section 2.5).
    {
        const CliOptions options = parse({"openmoq-publisher", "--input", "-"});
        ok &= expect(options.initial_group_id == 0, "expected Group IDs to start at 0 by default");
    }
    {
        const CliOptions options =
            parse({"openmoq-publisher", "--input", "-", "--initial-group-id", "1234"});
        ok &= expect(options.initial_group_id == 1234, "expected a numeric --initial-group-id");
    }
    {
        const CliOptions options = parse(
            {"openmoq-publisher", "--input", "-", "--initial-group-id", "4611686018427387903"});
        ok &= expect(options.initial_group_id == 4611686018427387903ULL,
                     "expected --initial-group-id to accept 2^62-1");
    }
    {
        const auto now_ms = [] {
            return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count());
        };
        const auto before = now_ms();
        const CliOptions options =
            parse({"openmoq-publisher", "--input", "-", "--initial-group-id", "time"});
        const auto after = now_ms();
        ok &= expect(options.initial_group_id >= before && options.initial_group_id <= after,
                     "expected --initial-group-id time to resolve to milliseconds since the epoch");
    }
    {
        const CliOptions srt = parse({"openmoq-publisher", "--live-source", "srt", "--srt-config", "/tmp/foo.json",
                                      "--endpoint", "localhost:4443", "--initial-group-id", "7"});
        ok &= expect(srt.initial_group_id == 7, "expected --initial-group-id with --live-source srt");
        const CliOptions dash = parse({"openmoq-publisher", "--live-source", "dash",
                                       "--dash-listen", "127.0.0.1:8080", "--dump-plan",
                                       "--initial-group-id", "8"});
        ok &= expect(dash.initial_group_id == 8, "expected --initial-group-id with --live-source dash");
    }
    ok &= parse_throws({"openmoq-publisher", "--input", "-", "--initial-group-id", "4611686018427387904"},
                       "must not exceed 4611686018427387903",
                       "expected --initial-group-id above 2^62-1 to be rejected");
    ok &= parse_throws({"openmoq-publisher", "--input", "-", "--initial-group-id", "99999999999999999999999"},
                       "must not exceed 4611686018427387903",
                       "expected --initial-group-id above 2^64-1 to be rejected");
    for (const std::string value : {"", "-1", "+5", " 5", "5x", "0x10", "1.5", "now", "TIME"}) {
        ok &= parse_throws({"openmoq-publisher", "--input", "-", "--initial-group-id", value},
                           "--initial-group-id must be an unsigned integer or 'time'",
                           "expected --initial-group-id \"" + value + "\" to be rejected");
    }
    ok &= parse_throws({"openmoq-publisher", "--input", "sample.mp4", "--initial-group-id", "5"},
                       "--initial-group-id requires live input",
                       "expected --initial-group-id to be rejected for file input");
    ok &= parse_throws({"openmoq-publisher", "--input", "sample.mp4", "--vod", "--initial-group-id", "time"},
                       "--initial-group-id requires live input",
                       "expected --initial-group-id to be rejected for VOD file input");
    ok &= expect(build_usage("prog").find("[--initial-group-id <N|time>]") != std::string::npos,
                 "expected usage to list --initial-group-id");

    // --publisher-priority: opt-in DEFAULT_PUBLISHER_PRIORITY per kind of track.
    {
        using openmoq::publisher::PublisherPriorities;
        const CliOptions unset = parse({"openmoq-publisher", "--input", "-", "--endpoint", "localhost:4443",
                                        "--draft", "22"});
        ok &= expect(!unset.publisher_priorities.has_value(), "expected no publisher priorities by default");
        const CliOptions set = parse({"openmoq-publisher", "--input", "-", "--endpoint", "localhost:4443",
                                      "--draft", "22", "--publisher-priority", "audio=64,video=128,catalog=0"});
        ok &= expect(set.publisher_priorities ==
                         PublisherPriorities{.audio = 64, .video = 128, .catalog = 0, .other = 128},
                     "expected --publisher-priority to set the named kinds and leave other at 128");
        const CliOptions one = parse({"openmoq-publisher", "--input", "sample.mp4", "--endpoint", "localhost:4443",
                                      "--draft", "18", "--publisher-priority", "other=255"});
        ok &= expect(one.publisher_priorities == PublisherPriorities{.other = 255},
                     "expected --publisher-priority with one kind on draft 18 and file input");
        for (const char* draft : {"21", "23"}) {
            ok &= expect(parse({"openmoq-publisher", "--input", "-", "--endpoint", "localhost:4443", "--draft", draft,
                                "--publisher-priority", "audio=1"})
                             .publisher_priorities.has_value(),
                         std::string("expected --publisher-priority on draft ") + draft);
        }
    }
    for (const std::string value : {"", "audio", "audio=", "audio=256", "audio=-1", "audio=1x", "audio= 1",
                                    "speech=1", "audio=1,audio=2", "audio=1,", ",audio=1", "audio=1;video=2"}) {
        ok &= parse_throws({"openmoq-publisher", "--input", "-", "--endpoint", "localhost:4443", "--draft", "22",
                            "--publisher-priority", value},
                           "--publisher-priority",
                           "expected --publisher-priority \"" + value + "\" to be rejected");
    }
    ok &= parse_throws({"openmoq-publisher", "--input", "-", "--endpoint", "localhost:4443", "--draft", "16",
                        "--publisher-priority", "audio=64"},
                       "--publisher-priority requires --draft 18 or later",
                       "expected --publisher-priority to be rejected on draft 16");
    ok &= parse_throws({"openmoq-publisher", "--input", "sample.mp4", "--draft", "22", "--publisher-priority",
                        "audio=64"},
                       "--publisher-priority requires --endpoint",
                       "expected --publisher-priority to be rejected without an endpoint");
    ok &= expect(build_usage("prog").find("[--publisher-priority audio=N,video=N,catalog=N,other=N]") !=
                     std::string::npos,
                 "expected usage to list --publisher-priority");
    {
        using openmoq::publisher::TrackKind;
        using openmoq::publisher::TrackPublisherPriorities;
        const TrackPublisherPriorities off;
        ok &= expect(!off.signalled("video").has_value() && off.effective("video") == 128,
                     "expected unconfigured track priorities to signal nothing and schedule at 128");
        TrackPublisherPriorities on(openmoq::publisher::PublisherPriorities{.audio = 64, .video = 128, .catalog = 32,
                                                                            .other = 200});
        on.assign("v", TrackKind::kVideo);
        on.assign("a", openmoq::publisher::track_kind("a", "soun"));
        on.assign("v", TrackKind::kAudio);
        ok &= expect(on.signalled("v") == 128 && on.signalled("a") == 64,
                     "expected a track's first assignment to stick for the session");
        ok &= expect(on.signalled("catalog") == 32 && on.signalled("timeline") == 200,
                     "expected unassigned tracks to resolve by name: the catalog, or other");
        ok &= expect(openmoq::publisher::track_kind("catalog", "vide") == TrackKind::kCatalog &&
                         openmoq::publisher::track_kind("x", "vide") == TrackKind::kVideo &&
                         openmoq::publisher::track_kind("x", "meta") == TrackKind::kOther,
                     "expected track kinds from the catalog name and handler type");
    }

    // --video-alt-group (MSF section 5.2.12).
    {
        const CliOptions options = parse({"openmoq-publisher", "--input", "-", "--endpoint", "localhost:4443"});
        ok &= expect(!options.video_alt_group.has_value(), "expected no video altGroup by default");
    }
    {
        const CliOptions options = parse(
            {"openmoq-publisher", "--input", "-", "--endpoint", "localhost:4443", "--video-alt-group", "1"});
        ok &= expect(options.video_alt_group == 1u, "expected a numeric --video-alt-group");
    }
    {
        const CliOptions options = parse({"openmoq-publisher", "--input", "-", "--live-source", "stdin",
                                          "--endpoint", "localhost:4443", "--video-alt-group", "4294967295"});
        ok &= expect(options.video_alt_group == 4294967295u, "expected --video-alt-group to accept 2^32-1");
    }
    for (const std::string value : {"", "-1", "+1", " 1", "1x", "0x1", "1.5", "4294967296"}) {
        ok &= parse_throws({"openmoq-publisher", "--input", "-", "--endpoint", "localhost:4443",
                            "--video-alt-group", value},
                           "--video-alt-group must be an unsigned 32-bit integer",
                           "expected --video-alt-group \"" + value + "\" to be rejected");
    }
    ok &= parse_throws({"openmoq-publisher", "--input", "-", "--endpoint", "localhost:4443", "--video-alt-group"},
                       "--video-alt-group", "expected --video-alt-group without a value to be rejected");
    ok &= parse_throws({"openmoq-publisher", "--input", "-", "--video-alt-group", "1"},
                       "--video-alt-group requires live stdin publishing",
                       "expected --video-alt-group to be rejected without an endpoint");
    ok &= parse_throws({"openmoq-publisher", "--input", "sample.mp4", "--endpoint", "localhost:4443",
                        "--video-alt-group", "1"},
                       "--video-alt-group requires live stdin publishing",
                       "expected --video-alt-group to be rejected for file input");
    ok &= parse_throws({"openmoq-publisher", "--live-source", "srt", "--srt-config", "/tmp/foo.json",
                        "--endpoint", "localhost:4443", "--video-alt-group", "1"},
                       "--video-alt-group requires live stdin publishing",
                       "expected --video-alt-group to be rejected for SRT input");
    ok &= parse_throws({"openmoq-publisher", "--live-source", "dash", "--dash-listen", "127.0.0.1:8080",
                        "--endpoint", "localhost:4443", "--video-alt-group", "1"},
                       "--video-alt-group requires live stdin publishing",
                       "expected --video-alt-group to be rejected for LL-DASH input");
    ok &= expect(build_usage("prog").find("[--video-alt-group <N>]") != std::string::npos,
                 "expected usage to list --video-alt-group");

    // --fetch-retention-groups: off by default, a positive count of Groups,
    // LL-DASH ingest on draft 18 only. Retention has no duration mode.
    {
        const CliOptions options = parse({"openmoq-publisher", "--input", "sample.mp4"});
        ok &= expect(!options.fetch_retention.enabled(), "expected fetch retention to be off by default");
        ok &= expect(options.fetch_retention.max_bytes == openmoq::publisher::kDefaultFetchRetentionMaxBytes,
                     "expected the default fetch retention byte bound");
    }
    {
        const CliOptions options =
            parse({"openmoq-publisher", "--live-source", "dash", "--dash-listen", "127.0.0.1:8080",
                   "--endpoint", "localhost:4443", "--draft", "18", "--fetch-retention-groups", "2"});
        ok &= expect(options.fetch_retention.groups == 2 && options.fetch_retention.enabled(),
                     "expected --fetch-retention-groups 2 to keep two Groups");
    }
    ok &= parse_throws({"openmoq-publisher", "--live-source", "dash", "--dash-listen", "127.0.0.1:8080",
                        "--endpoint", "localhost:4443", "--draft", "18", "--fetch-retention-groups", "0"},
                       "--fetch-retention-groups must be greater than zero",
                       "expected --fetch-retention-groups 0 to be rejected");
    ok &= parse_throws({"openmoq-publisher", "--live-source", "dash", "--dash-listen", "127.0.0.1:8080",
                        "--endpoint", "localhost:4443", "--draft", "18", "--fetch-retention-groups", "-5"},
                       "--fetch-retention-groups must be greater than zero",
                       "expected a negative --fetch-retention-groups to be rejected");
    ok &= parse_throws({"openmoq-publisher", "--live-source", "dash", "--dash-listen", "127.0.0.1:8080",
                        "--endpoint", "localhost:4443", "--draft", "18", "--fetch-retention-groups", "2g"},
                       "--fetch-retention-groups must be a valid integer",
                       "expected a non-numeric --fetch-retention-groups to be rejected");
    ok &= parse_throws({"openmoq-publisher", "--live-source", "dash", "--dash-listen", "127.0.0.1:8080",
                        "--endpoint", "localhost:4443", "--draft", "18", "--fetch-retention-ms", "2000"},
                       "unknown argument: --fetch-retention-ms",
                       "expected no duration option for fetch retention");
    ok &= parse_throws({"openmoq-publisher", "--input", "-", "--endpoint", "localhost:4443", "--draft", "18",
                        "--fetch-retention-groups", "2"},
                       "requires --live-source dash", "expected fetch retention to be rejected for stdin input");
    ok &= parse_throws({"openmoq-publisher", "--live-source", "dash", "--dash-listen", "127.0.0.1:8080",
                        "--endpoint", "localhost:4443", "--fetch-retention-groups", "2"},
                       "requires --draft 18", "expected fetch retention to be rejected on the default draft");
    ok &= expect(build_usage("prog").find("[--fetch-retention-groups <N>]") != std::string::npos,
                 "expected usage to list the fetch retention option");

    // --audio-group-frames (LOC only).
    {
        const CliOptions options = parse({"openmoq-publisher", "--input", "sample.mp4", "--packaging", "loc"});
        ok &= expect(options.audio_group_frames == 1u, "expected one audio frame per group by default");
    }
    for (const auto& [value, expected] : {std::pair{"1", 1u}, std::pair{"5", 5u}, std::pair{"1000", 1000u}}) {
        const CliOptions options = parse({"openmoq-publisher", "--input", "-", "--endpoint", "localhost:4443",
                                          "--packaging", "loc", "--audio-group-frames", value});
        ok &= expect(options.audio_group_frames == expected, std::string("expected --audio-group-frames ") + value);
    }
    for (const std::string value : {"", "0", "-1", "+5", " 5", "5x", "1.5", "1001", "4294967296"}) {
        ok &= parse_throws({"openmoq-publisher", "--input", "-", "--endpoint", "localhost:4443", "--packaging", "loc",
                            "--audio-group-frames", value},
                           "--audio-group-frames must be an integer from 1 to 1000",
                           "expected --audio-group-frames \"" + value + "\" to be rejected");
    }
    for (const std::string packaging : {"cmaf", "locmaf"}) {
        ok &= parse_throws({"openmoq-publisher", "--input", "-", "--endpoint", "localhost:4443", "--packaging", packaging,
                            "--audio-group-frames", "5"},
                           "--audio-group-frames requires --packaging loc",
                           "expected --audio-group-frames to be rejected with " + packaging);
    }
    ok &= expect(parse({"openmoq-publisher", "--input", "-", "--endpoint", "localhost:4443",
                        "--audio-group-frames", "1"}).audio_group_frames == 1u,
                 "expected --audio-group-frames 1 to be accepted with CMAF, since it is the default");
    ok &= expect(build_usage("prog").find("[--audio-group-frames <N>]") != std::string::npos,
                 "expected usage to list --audio-group-frames");

    // --locmaf-version (LOCMAF only; 0.4 needs the MSF-02 catalog).
    ok &= expect(parse({"openmoq-publisher", "--input", "sample.mp4", "--packaging", "locmaf"}).locmaf_version ==
                     LocmafVersion::k03,
                 "expected LOCMAF 0.3 by default");
    for (const auto& [value, expected] : {std::pair{"0.3", LocmafVersion::k03}, std::pair{"0.4", LocmafVersion::k04}}) {
        ok &= expect(parse({"openmoq-publisher", "--input", "sample.mp4", "--packaging", "locmaf",
                            "--locmaf-version", value}).locmaf_version == expected,
                     std::string("expected --locmaf-version ") + value);
    }
    for (const std::string value : {"", "0.2", "0.5", "04", "0.4 "}) {
        ok &= parse_throws({"openmoq-publisher", "--input", "sample.mp4", "--packaging", "locmaf",
                            "--locmaf-version", value},
                           "--locmaf-version must be 0.3 or 0.4",
                           "expected --locmaf-version \"" + value + "\" to be rejected");
    }
    for (const std::string packaging : {"cmaf", "loc"}) {
        for (const std::string value : {"0.3", "0.4"}) {
            ok &= parse_throws({"openmoq-publisher", "--input", "sample.mp4", "--packaging", packaging,
                                "--locmaf-version", value},
                               "--locmaf-version requires --packaging locmaf",
                               "expected --locmaf-version " + value + " to be rejected with " + packaging);
        }
    }
    ok &= parse_throws({"openmoq-publisher", "--input", "sample.mp4", "--locmaf-version", "0.3"},
                       "--locmaf-version requires --packaging locmaf",
                       "expected --locmaf-version 0.3 to be rejected with the default CMAF packaging");
    ok &= parse_throws({"openmoq-publisher", "--input", "sample.mp4", "--packaging", "locmaf",
                        "--locmaf-version", "0.4", "--msf-version", "01"},
                       "requires --msf-version 02",
                       "expected --locmaf-version 0.4 to be rejected with --msf-version 01");
    ok &= expect(build_usage("prog").find("[--locmaf-version 0.3|0.4]") != std::string::npos,
                 "expected usage to list --locmaf-version");

    {
        const CliOptions options = parse({"openmoq-publisher", "--input", "-"});
        ok &= expect(options.input_source.kind == openmoq::publisher::InputSourceKind::kStdin,
                     "expected --input - to select stdin");
        ok &= expect(options.input_source.path.empty(),
                     "expected stdin input source to avoid storing a file path");
    }

    // --live-source srt --srt-config /tmp/foo.json
    {
        const CliOptions options = parse({"openmoq-publisher", "--live-source", "srt", "--srt-config", "/tmp/foo.json",
                                          "--endpoint", "localhost:4443", "--namespace", "ns"});
        ok &= expect(options.live_source == openmoq::publisher::LiveSourceKind::kSrt,
                     "expected --live-source srt");
        ok &= expect(options.srt_config_path == "/tmp/foo.json",
                     "expected --srt-config path");
    }

    // --live-source srt without --srt-config should fail
    {
        bool threw = false;
        try {
            parse({"openmoq-publisher", "--live-source", "srt", "--namespace", "ns"});
        } catch (...) {
            threw = true;
        }
        ok &= expect(threw, "expected --live-source srt without --srt-config to fail");
    }

    {
        const CliOptions options =
            parse({"openmoq-publisher", "--live-source", "dash",
                   "--dash-listen", "127.0.0.1:8080",
                   "--dash-path", "/ingest",
                   "--dash-queue-depth", "32",
                   "--endpoint", "https://relay.example.com:443/moq"});
        ok &= expect(options.live_source == openmoq::publisher::LiveSourceKind::kDash,
                     "expected --live-source dash");
        ok &= expect(options.dash_listen_host == "127.0.0.1",
                     "expected --dash-listen host");
        ok &= expect(options.dash_listen_port == 8080,
                     "expected --dash-listen port");
        ok &= expect(options.dash_path_prefix == "/ingest",
                     "expected --dash-path prefix");
        ok &= expect(options.dash_queue_depth == 32,
                     "expected --dash-queue-depth value");
    }

    {
        bool threw = false;
        try {
            parse({"openmoq-publisher", "--live-source", "dash",
                   "--endpoint", "https://relay.example.com:443/moq"});
        } catch (const std::runtime_error& error) {
            threw = std::string(error.what()) == "--live-source dash requires --dash-listen";
        }
        ok &= expect(threw, "expected --live-source dash without --dash-listen to fail");
    }

    {
        bool threw = false;
        try {
            parse({"openmoq-publisher", "--live-source", "dash",
                   "--dash-listen", "127.0.0.1:8080"});
        } catch (const std::runtime_error& error) {
            threw = std::string(error.what()) == "--live-source dash requires --endpoint or --dump-plan";
        }
        ok &= expect(threw, "expected --live-source dash without --endpoint to fail");
    }

    {
        const CliOptions options =
            parse({"openmoq-publisher", "--live-source", "dash",
                   "--dash-listen", "127.0.0.1:8080",
                   "--dump-plan"});
        ok &= expect(options.live_source == openmoq::publisher::LiveSourceKind::kDash,
                     "expected --live-source dash with --dump-plan to parse");
        ok &= expect(options.dump_plan,
                     "expected --dump-plan to be set for dash dry run");
        ok &= expect(!options.endpoint.has_value(),
                     "expected dash dry run to omit --endpoint");
    }

    {
        bool threw = false;
        try {
            parse({"openmoq-publisher", "--input", "sample.mp4", "--dash-path", "/ingest"});
        } catch (const std::runtime_error& error) {
            threw = std::string(error.what()) == "--dash-path requires --live-source dash";
        }
        ok &= expect(threw, "expected --dash-path without --live-source dash to fail");
    }

    {
        bool threw = false;
        try {
            parse({"openmoq-publisher", "--input", "sample.mp4", "--dash-queue-depth", "32"});
        } catch (const std::runtime_error& error) {
            threw = std::string(error.what()) == "--dash-queue-depth requires --live-source dash";
        }
        ok &= expect(threw, "expected --dash-queue-depth without --live-source dash to fail");
    }

    {
        bool threw = false;
        try {
            parse({"openmoq-publisher", "--live-source", "dash",
                   "--dash-listen", "127.0.0.1:80abc",
                   "--endpoint", "relay.example.com:443"});
        } catch (const std::runtime_error& error) {
            threw = std::string(error.what()) == "--dash-listen port must be a valid integer";
        }
        ok &= expect(threw, "expected trailing garbage in --dash-listen port to be rejected");
    }

    {
        bool threw = false;
        try {
            parse({"openmoq-publisher", "--live-source", "dash",
                   "--dash-listen", "127.0.0.1:8080",
                   "--dash-queue-depth", "32junk",
                   "--endpoint", "relay.example.com:443"});
        } catch (const std::runtime_error& error) {
            threw = std::string(error.what()) == "--dash-queue-depth must be a valid integer";
        }
        ok &= expect(threw, "expected trailing garbage in --dash-queue-depth to be rejected");
    }

    // --drm-config <path> populates drm_systems, parsed eagerly.
    {
        const std::filesystem::path config_path =
            std::filesystem::temp_directory_path() / "openmoq-drm-config-cli-test.json";
        {
            std::ofstream out(config_path);
            out << R"({
  "systems": [
    {
      "systemID": "edef8ba9-79d6-4ace-a3c8-27dcd51d21ed",
      "laURL": "https://widevine.example.com/proxy",
      "laURLType": "widevine",
      "certURL": "https://widevine.example.com/cert",
      "robustness": "SW_SECURE_CRYPTO"
    }
  ]
})";
        }

        const CliOptions options = parse({"openmoq-publisher", "--input", "sample.mp4",
                                          "--drm-config", config_path.string()});
        ok &= expect(options.drm_systems.size() == 1, "expected one configured DRM system");
        if (options.drm_systems.size() == 1) {
            const auto& system = options.drm_systems.front();
            ok &= expect(system.system_id == "edef8ba9-79d6-4ace-a3c8-27dcd51d21ed",
                         "expected the configured system ID");
            ok &= expect(system.la_url.value_or("") == "https://widevine.example.com/proxy",
                         "expected the configured laURL");
            ok &= expect(system.la_url_type.value_or("") == "widevine",
                         "expected the configured laURLType");
            ok &= expect(system.cert_url.value_or("") == "https://widevine.example.com/cert",
                         "expected the configured certURL");
            ok &= expect(system.robustness.value_or("") == "SW_SECURE_CRYPTO",
                         "expected the configured robustness");
        }

        std::error_code ec;
        std::filesystem::remove(config_path, ec);
    }

    // A missing --drm-config file must fail parsing with a clear error, not
    // publish with partial DRM configuration.
    {
        bool threw = false;
        std::string message;
        try {
            parse({"openmoq-publisher", "--input", "sample.mp4",
                   "--drm-config", "/nonexistent/openmoq-drm-config.json"});
        } catch (const std::runtime_error& error) {
            threw = true;
            message = error.what();
        }
        ok &= expect(threw, "expected a missing --drm-config file to fail rather than crash");
        ok &= expect(message.find("/nonexistent/openmoq-drm-config.json") != std::string::npos,
                     "expected the error to name the offending path");
    }

    // --drm-config combined with --live-source srt must be refused: SRT
    // carries MPEG-TS, from which the publisher synthesises a CMAF init
    // segment with no sinf/tenc/pssh boxes, so there is nothing for
    // --drm-config to describe. See docs/status.md.
    {
        const std::filesystem::path config_path =
            write_drm_config_file("openmoq-drm-config-cli-live-srt-test.json");

        bool threw = false;
        std::string message;
        try {
            parse({"openmoq-publisher", "--live-source", "srt", "--srt-config", "/tmp/foo.json",
                   "--endpoint", "localhost:4443", "--namespace", "ns",
                   "--drm-config", config_path.string()});
        } catch (const std::runtime_error& error) {
            threw = true;
            message = error.what();
        }
        ok &= expect(threw, "expected --drm-config with --live-source srt to be refused");
        ok &= expect(message.find("--live-source srt") != std::string::npos,
                     "expected the refusal to name --live-source srt");
        ok &= expect(message.find("MPEG-TS") != std::string::npos,
                     "expected the refusal to explain that MPEG-TS carries no CENC metadata");

        std::error_code ec;
        std::filesystem::remove(config_path, ec);
    }

    // Phase 5: detection now works on the dash and stdin live paths, so
    // --drm-config is accepted there.
    {
        const std::filesystem::path config_path =
            write_drm_config_file("openmoq-drm-config-cli-live-dash-test.json");

        const CliOptions options = parse({"openmoq-publisher", "--live-source", "dash",
                                          "--dash-listen", "127.0.0.1:8080",
                                          "--endpoint", "https://relay.example.com:443/moq",
                                          "--drm-config", config_path.string()});
        ok &= expect(options.drm_systems.size() == 1,
                     "expected --drm-config to be accepted with --live-source dash");

        std::error_code ec;
        std::filesystem::remove(config_path, ec);
    }

    {
        const std::filesystem::path config_path =
            write_drm_config_file("openmoq-drm-config-cli-live-stdin-test.json");

        const CliOptions options = parse({"openmoq-publisher", "--input", "-", "--endpoint", "localhost:4443",
                                          "--drm-config", config_path.string()});
        ok &= expect(options.drm_systems.size() == 1,
                     "expected --drm-config to be accepted with the default live stdin path");

        std::error_code ec;
        std::filesystem::remove(config_path, ec);
    }

    // --drm-config with a file input (batch/VOD mode) must remain unaffected:
    // only the live publish paths lack content-protection signalling, and the
    // batch plan path already attaches it via attach_content_protection.
    {
        const std::filesystem::path config_path =
            write_drm_config_file("openmoq-drm-config-cli-batch-test.json");

        const CliOptions options = parse({"openmoq-publisher", "--input", "sample.mp4",
                                          "--endpoint", "localhost:4443",
                                          "--drm-config", config_path.string()});
        ok &= expect(options.drm_systems.size() == 1,
                     "expected --drm-config with file input (batch mode) to remain unaffected");

        std::error_code ec;
        std::filesystem::remove(config_path, ec);
    }

    // Dash dry run (--dump-plan, no --endpoint) never actually publishes a
    // live catalog. --drm-config is accepted here too, same as the live dash
    // path above -- there is no dash-specific refusal left to guard against.
    {
        const std::filesystem::path config_path =
            write_drm_config_file("openmoq-drm-config-cli-dash-dry-run-test.json");

        const CliOptions options = parse({"openmoq-publisher", "--live-source", "dash",
                                          "--dash-listen", "127.0.0.1:8080",
                                          "--dump-plan",
                                          "--drm-config", config_path.string()});
        ok &= expect(options.drm_systems.size() == 1,
                     "expected --drm-config with a dash dry run (no --endpoint) to remain unaffected");

        std::error_code ec;
        std::filesystem::remove(config_path, ec);
    }

    // --url configures the endpoint and namespace from one argument.
    // (--input is required whenever --live-source defaults to "auto",
    // regardless of --url; unrelated to what this block tests.)
    {
        const auto options = parse(
            {"prog", "--input", "sample.mp4", "--url",
             "moqt://relay.example:4433/moq#msf:customerID-broadcastID--catalog"});
        ok &= expect(options.endpoint.has_value(), "expected --url to produce an endpoint");
        ok &= expect(options.endpoint->host == "relay.example", "expected host from --url");
        ok &= expect(options.endpoint->port == 4433, "expected port from --url");
        ok &= expect(options.endpoint->path == "/moq", "expected path from --url");
        ok &= expect(options.endpoint->path_explicit, "expected an explicit path from --url");
        ok &= expect(options.track_namespace == "customerID/broadcastID",
                     "expected the tuple joined with '/' into the flat namespace");
    }

    // connection=wt selects the transport.
    {
        const auto options = parse(
            {"prog", "--input", "sample.mp4", "--url",
             "moqt://relay.example/moq#msf:ns--catalog&connection=wt"});
        ok &= expect(options.transport == openmoq::publisher::transport::TransportKind::kWebTransport,
                     "expected connection=wt to select WebTransport");
    }

    // A c4m token is decoded and applied to both setup and publication.
    {
        const auto options = parse(
            {"prog", "--input", "sample.mp4", "--url",
             "moqt://relay.example/moq#msf:ns--catalog&c4m=0INAoEA"});
        ok &= expect(options.msf_c4m_token.value_or("") == "0INAoEA", "expected the c4m token captured");
        ok &= expect(options.authorization.setup_credential && options.authorization.action_credential,
                     "MSF credential must reach setup and publication");
        if (options.authorization.setup_credential && options.authorization.action_credential) {
            ok &= expect(options.authorization.setup_credential->cwt == expected_cwt &&
                         options.authorization.action_credential->cwt == expected_cwt &&
                         options.authorization.setup_credential->profile == Profile::kC4m01,
                         "MSF base64url must decode to exact bytes using the strict default profile");
        }
        const auto printed = build_track_msf_url(options.endpoint->host, options.endpoint->port,
                                                 options.endpoint->path, options.endpoint->path_explicit,
                                                 options.track_namespace, "catalog", ConnectionRequirement::kAny);
        ok &= expect(printed.find("0INAoEA") == std::string::npos && printed.find("c4m=") == std::string::npos,
                     "printed MSF URL must not expose the credential");
    }

    // An agreeing --transport is accepted.
    {
        const auto options = parse(
            {"prog", "--input", "sample.mp4", "--transport", "webtransport", "--url",
             "moqt://relay.example/moq#msf:ns--catalog&connection=wt"});
        ok &= expect(options.transport == openmoq::publisher::transport::TransportKind::kWebTransport,
                     "expected an agreeing --transport to be accepted");
    }

    ok &= parse_throws({"prog", "--url", "moqt://h/p#msf:ns--t", "--endpoint", "h:443"},
                            "--endpoint",
                            "expected --url with --endpoint to be refused");
    // The conflict is now resolved after the loop (see url_required_transport
    // below), which runs after the --input requirement check, so this needs
    // --input just like the success-path --url blocks above.
    ok &= parse_throws({"prog", "--input", "sample.mp4", "--transport", "raw", "--url",
                             "moqt://h/p#msf:ns--t&connection=wt"},
                            "connection",
                            "expected a disagreeing --transport and connection to be refused");
    ok &= parse_throws({"prog", "--url", "moqt://h/p#msf:a.2fb--t"},
                            "slash",
                            "expected a tuple element containing a slash to be refused");

    // The reverse order (--endpoint before --url) must also be refused.
    ok &= parse_throws({"prog", "--endpoint", "h:443", "--url", "moqt://h/p#msf:ns--t"},
                            "--endpoint",
                            "expected --endpoint followed by --url to be refused");

    // --alpn (or --sni) constructs an EndpointConfig eagerly, before any
    // --endpoint or --url flag is seen. A guard written as
    // options.endpoint.has_value() would misfire here and reject this
    // perfectly legal command line, which never mentions --url at all.
    {
        const CliOptions options =
            parse({"openmoq-publisher", "--input", "sample.mp4", "--alpn", "moq-99",
                   "--endpoint", "relay.example.com:443"});
        ok &= expect(options.endpoint.has_value(),
                     "expected --alpn then --endpoint (no --url) to still produce an endpoint");
        ok &= expect(options.endpoint->host == "relay.example.com",
                     "expected --endpoint to still set the host after a prior --alpn");
        // --endpoint used to replace the whole EndpointConfig, discarding an
        // earlier --alpn while leaving endpoint_alpn_overridden true. That is
        // doubly wrong: the operator's value is lost AND the stale flag makes
        // resolve_endpoint skip its own draft-appropriate selection, so the
        // connection goes out with a struct default nobody chose. Only this
        // ordering was affected; --endpoint then --alpn always worked, which
        // is why the earlier version of this test did not catch it.
        ok &= expect(options.endpoint->alpn == "moq-99",
                     "expected --alpn before --endpoint to survive the endpoint assignment");
        ok &= expect(options.endpoint_alpn_overridden,
                     "expected the override flag to stay set alongside the value it describes");
    }

    // The same ordering hazard for --sni, which shares the construct-if-absent
    // path with --alpn.
    {
        const CliOptions options =
            parse({"openmoq-publisher", "--input", "sample.mp4", "--sni", "sni.example.com",
                   "--endpoint", "relay.example.com:443"});
        ok &= expect(options.endpoint->sni == "sni.example.com",
                     "expected --sni before --endpoint to survive the endpoint assignment");
        ok &= expect(options.endpoint->host == "relay.example.com",
                     "expected --endpoint to still set the host after a prior --sni");
    }

    // The --transport/connection agreement and conflict checks must be
    // order-independent: resolved once after the loop, not only when
    // --transport happens to come before --url.

    // Disagreeing pair, --url first (the --transport-first case is covered
    // above, under "expected a disagreeing --transport and connection to be refused").
    ok &= parse_throws({"prog", "--input", "sample.mp4", "--url",
                             "moqt://h/p#msf:ns--t&connection=wt", "--transport", "raw"},
                            "connection",
                            "expected a connection requirement followed by a disagreeing --transport to be refused");

    // Agreeing pair, --url first (the --transport-first case is covered
    // above, under "An agreeing --transport is accepted").
    {
        const auto options = parse(
            {"prog", "--input", "sample.mp4", "--url",
             "moqt://relay.example/moq#msf:ns--catalog&connection=wt", "--transport", "webtransport"});
        ok &= expect(options.transport == openmoq::publisher::transport::TransportKind::kWebTransport,
                     "expected an agreeing connection requirement followed by --transport to be accepted");
    }

    // A --url with no connection parameter must not disturb an explicit
    // --transport, in either order.
    {
        const auto options = parse(
            {"prog", "--input", "sample.mp4", "--transport", "webtransport", "--url",
             "moqt://relay.example/moq#msf:ns--catalog"});
        ok &= expect(options.transport == openmoq::publisher::transport::TransportKind::kWebTransport,
                     "expected --transport before a connection-less --url to remain intact");
    }
    {
        const auto options = parse(
            {"prog", "--input", "sample.mp4", "--url", "moqt://relay.example/moq#msf:ns--catalog",
             "--transport", "webtransport"});
        ok &= expect(options.transport == openmoq::publisher::transport::TransportKind::kWebTransport,
                     "expected --transport after a connection-less --url to remain intact");
    }

    // --url must update host/port/path in place rather than replacing the
    // whole EndpointConfig, so an alpn/sni set by an earlier flag survives.
    {
        const auto options = parse(
            {"prog", "--input", "sample.mp4", "--alpn", "moq-99", "--url",
             "moqt://relay.example/moq#msf:ns--catalog"});
        ok &= expect(options.endpoint.has_value(), "expected --alpn then --url to produce an endpoint");
        ok &= expect(options.endpoint->alpn == "moq-99",
                     "expected --alpn set before --url to survive the --url endpoint update");
        ok &= expect(options.endpoint->host == "relay.example",
                     "expected --url to still set the host after a prior --alpn");
    }
    {
        const auto options = parse(
            {"prog", "--input", "sample.mp4", "--url", "moqt://relay.example/moq#msf:ns--catalog",
             "--alpn", "moq-99"});
        ok &= expect(options.endpoint.has_value(), "expected --url then --alpn to produce an endpoint");
        ok &= expect(options.endpoint->alpn == "moq-99",
                     "expected --alpn set after --url to take effect");
    }

    {
        const auto options = parse({"prog", "--input", "sample.mp4", "--endpoint", "h:443", "--print-msf-urls"});
        ok &= expect(options.print_msf_urls, "expected --print-msf-urls to set the flag");
        ok &= expect(!options.transport_explicit,
                     "expected transport_explicit to default to false without --transport or --url");
        const auto defaulted = parse({"prog", "--input", "sample.mp4", "--endpoint", "h:443"});
        ok &= expect(!defaulted.print_msf_urls, "expected --print-msf-urls to default off");
    }

    // transport_explicit distinguishes an operator-chosen transport from the
    // unstated kRawQuic default, so --print-msf-urls never asserts a
    // connection requirement the operator never expressed.
    {
        const auto options =
            parse({"prog", "--input", "sample.mp4", "--endpoint", "h:443", "--transport", "raw"});
        ok &= expect(options.transport_explicit, "expected --transport to mark transport_explicit");
    }
    {
        const auto options = parse({"prog", "--input", "sample.mp4", "--url",
                                    "moqt://h/p#msf:ns--catalog&connection=wt"});
        ok &= expect(options.transport_explicit,
                     "expected a --url connection requirement to mark transport_explicit");
    }
    {
        const auto options =
            parse({"prog", "--input", "sample.mp4", "--url", "moqt://h/p#msf:ns--catalog"});
        ok &= expect(!options.transport_explicit,
                     "expected a --url with no connection requirement to leave transport_explicit false");
    }

    // Item 1: --url's query must not be silently discarded. The fragment is
    // explicitly not sent (draft line ~3320), but the query carries
    // connection-init parameters, so it is folded into endpoint.path exactly
    // as --endpoint's own parser already does (parse_endpoint never splits on
    // '?' at all, so a query there just rides along inside path). Assert both
    // that the query survives into endpoint.path and that it reappears when
    // printed the same way main.cpp's --print-msf-urls does.
    {
        const auto options = parse(
            {"prog", "--input", "sample.mp4", "--url",
             "moqt://h.example:4433/moq?token=abc&x=1#msf:a-b--catalog"});
        ok &= expect(options.endpoint.has_value(), "expected --url to produce an endpoint");
        ok &= expect(options.endpoint->path == "/moq?token=abc&x=1",
                     "expected the query folded into endpoint.path, matching --endpoint");
        ok &= expect(options.endpoint->path_explicit,
                     "expected a query-bearing path to be marked explicit");

        const std::string printed = build_track_msf_url(
            options.endpoint->host, options.endpoint->port, options.endpoint->path,
            options.endpoint->path_explicit, options.track_namespace, "catalog",
            ConnectionRequirement::kAny);
        ok &= expect(printed == "moqt://h.example:4433/moq?token=abc&x=1#msf:a-b--catalog",
                     "expected --print-msf-urls output to reproduce the query");
    }

    // A query with no path at all must still fold in, with the endpoint
    // defaulting to path "/" the same way --endpoint would if a path were
    // given explicitly.
    {
        const auto options =
            parse({"prog", "--input", "sample.mp4", "--url", "moqt://h.example?a=1#msf:ns--catalog"});
        ok &= expect(options.endpoint.has_value(), "expected --url to produce an endpoint");
        ok &= expect(options.endpoint->path == "/?a=1",
                     "expected the query folded onto the default '/' path");
        ok &= expect(options.endpoint->path_explicit,
                     "expected a query with no path to still mark the path explicit");
    }

    // Item 2: passing both --url and --namespace is a self-contradiction (the
    // printed/derived namespace would silently disagree with one of the two
    // inputs), so it must be refused in both orders, matching --endpoint's
    // existing treatment.
    ok &= parse_throws(
        {"prog", "--input", "sample.mp4", "--url", "moqt://h/p#msf:ns--t", "--namespace", "zzz"},
        "--namespace", "expected --url followed by --namespace to be refused");
    ok &= parse_throws(
        {"prog", "--input", "sample.mp4", "--namespace", "zzz", "--url", "moqt://h/p#msf:ns--t"},
        "--namespace", "expected --namespace followed by --url to be refused");

    // Item 3: a repeated --url must report its own message rather than
    // blaming --endpoint, which the user never passed.
    ok &= parse_throws(
        {"prog", "--input", "sample.mp4", "--url", "moqt://h/p#msf:ns--t", "--url",
         "moqt://h2/p2#msf:ns2--t2"},
        "already given", "expected a repeated --url to report its own dedicated message");

    // --version must short-circuit parsing: no --input, no endpoint, and any
    // later arguments are ignored rather than validated.
    {
        const auto options = parse({"prog", "--version"});
        ok &= expect(options.show_version, "expected --version to set show_version");
    }
    {
        const auto options = parse({"prog", "-V", "--bogus-flag"});
        ok &= expect(options.show_version,
                     "expected -V to short-circuit before validating later arguments");
    }
    {
        const auto options = parse({"prog", "--input", "sample.mp4"});
        ok &= expect(!options.show_version, "expected show_version to default to false");
    }
    {
        const std::string banner = build_version_banner();
        const std::string version(openmoq::publisher::version());
        const std::string full(openmoq::publisher::version_full());
        const std::string commit(openmoq::publisher::git_commit());
        ok &= expect(!version.empty() && version.find('.') != std::string::npos,
                     "expected version() to be a dotted release number");
        ok &= expect(full.rfind(version, 0) == 0,
                     "expected version_full() to start with version()");
        ok &= expect(!commit.empty(), "expected git_commit() to be non-empty");
        ok &= expect(banner == "openmoq-publisher " + full + " (commit " + commit + ")",
                     "expected the version banner to carry version_full and the commit");
        ok &= expect(build_usage("prog").rfind(banner, 0) == 0,
                     "expected --help output to begin with the version banner");
        ok &= expect(build_usage("prog").find("--version") != std::string::npos,
                     "expected usage to list --version");
    }

    ok &= expect(parse({"publisher", "--input", "sample.mp4"}).draft_version ==
                     openmoq::publisher::DraftVersion::kDraft22,
                 "CLI defaults to draft-22");
    try {
        parse({"publisher", "--input", "sample.mp4", "--packaging", "loc"});
    } catch (const std::exception& error) {
        ok &= expect(false, std::string("default draft must support LOC: ") + error.what());
    }

    try {
        const auto loc = parse({"publisher", "--input", "sample.mp4", "--packaging", "loc", "--draft", "18"});
        ok &= expect(loc.media_packaging != openmoq::publisher::MediaPackaging::kCmaf &&
                     loc.media_packaging != openmoq::publisher::MediaPackaging::kLocmaf,
                     "LOC must select its own packaging profile");
    } catch (const std::exception& error) {
        ok &= expect(false, std::string("LOC-05 CLI should be accepted: ") + error.what());
    }
    try {
        parse({"publisher", "--input", "sample.mp4", "--packaging", "loc", "--draft", "21"});
    } catch (const std::exception& error) {
        ok &= expect(false, std::string("LOC-05 CLI should accept draft 21: ") + error.what());
    }
    ok &= expect(parse_throws({"publisher", "--input", "sample.mp4", "--packaging", "loc", "--draft", "16"},
                              "draft 18", "LOC must reject explicit draft16"), "LOC draft gate");
    for (const auto flag : {"--coalesce-cmaf-chunks", "--stream-per-object"}) {
        ok &= expect(parse_throws({"publisher", "--input", "sample.mp4", "--packaging", "loc", "--draft", "18", flag},
                                  "LOC", "LOC must reject incompatible chunk delivery"), "LOC delivery gate");
    }

    {
        using openmoq::publisher::MsfVersion;
        ok &= expect(parse({"prog", "--input", "sample.mp4"}).msf_version == MsfVersion::k02,
                     "expected the MSF version to default to 02");
        ok &= expect(parse({"prog", "--input", "sample.mp4", "--msf-version", "02"}).msf_version == MsfVersion::k02,
                     "expected --msf-version 02");
        ok &= expect(parse({"prog", "--input", "sample.mp4", "--msf-version", "01"}).msf_version == MsfVersion::k01,
                     "expected --msf-version 01");
        ok &= expect(parse_throws({"prog", "--input", "sample.mp4", "--msf-version", "03"}, "msf-version",
                                  "an unknown MSF version must be refused"),
                     "unknown --msf-version");
        ok &= expect(build_usage("prog").find("--msf-version") != std::string::npos, "expected usage to list --msf-version");
    }

    {
        using openmoq::publisher::transport::QuicStack;
        ok &= expect(parse({"prog", "--input", "sample.mp4"}).quic_stack == QuicStack::kAuto,
                     "expected the QUIC stack to default to auto");
        ok &= expect(parse({"prog", "--input", "sample.mp4", "--quic-stack", "quicst"}).quic_stack ==
                         QuicStack::kQuicst,
                     "expected --quic-stack quicst");
        ok &= expect(parse({"prog", "--input", "sample.mp4", "--quic-stack", "picoquic"}).quic_stack ==
                         QuicStack::kPicoquic,
                     "expected --quic-stack picoquic");
        ok &= expect(parse_throws({"prog", "--input", "sample.mp4", "--quic-stack", "msquic"}, "quic-stack",
                                  "an unknown QUIC stack must be refused"),
                     "unknown --quic-stack");
        ok &= expect(build_usage("prog").find("--quic-stack") != std::string::npos,
                     "expected usage to list --quic-stack");
    }

    return ok ? 0 : 1;
}
