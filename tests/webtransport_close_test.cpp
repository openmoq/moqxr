// Regression test: WebTransportClient::close() must return even when the
// peer never tears down the underlying QUIC connection.
//
// The publisher's batch path finishes by calling Publisher::disconnect(),
// which joins the WebTransport packet-loop thread. That loop only exits once
// the picoquic connection reaches the disconnected state. A relay that keeps
// the QUIC connection open after the CLOSE_WEBTRANSPORT_SESSION capsule
// therefore left the process hanging forever. This test stands up a local
// h3zero WebTransport server that accepts CONNECT and then does nothing, and
// asserts close() completes in bounded time.

#include "openmoq/publisher/publisher_api.h"
#include "openmoq/publisher/transport/webtransport_client.h"
#include "webtransport_error_codes.h"

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <future>
#include <iostream>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <picoquic.h>
#include <picoquic_packet_loop.h>
#include <picoquic_internal.h>
#include <h3zero_common.h>
#include <pico_webtransport.h>
#include <picoquic_set_textlog.h>

#include <cstdlib>

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {

using openmoq::publisher::DraftVersion;
using openmoq::publisher::LiveObject;
using openmoq::publisher::LiveObjectSource;
using openmoq::publisher::LiveTrack;
using openmoq::publisher::Publisher;
using openmoq::publisher::PublisherConfig;
using openmoq::publisher::transport::ConnectionState;
using openmoq::publisher::transport::PublisherTransport;
using openmoq::publisher::transport::EndpointConfig;
using openmoq::publisher::transport::ObjectWriteDisposition;
using openmoq::publisher::transport::ObjectWriteOptions;
using openmoq::publisher::transport::StreamDirection;
using openmoq::publisher::transport::TlsConfig;
using openmoq::publisher::transport::TransportKind;
using openmoq::publisher::transport::WebTransportClient;
using openmoq::publisher::transport::webtransport_code_to_http_code;

constexpr const char* kPicoquicSourceDir = OPENMOQ_PICOQUIC_SOURCE_DIR;

bool expect(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        return false;
    }
    return true;
}

struct SilentServer {
    picoquic_quic_t* quic = nullptr;
    std::thread thread;
    std::mutex mutex;
    std::condition_variable condition;
    uint16_t port = 0;
    bool loop_ready = false;
    bool stop_requested = false;
    bool loop_exited = false;
    bool connect_accepted = false;
    std::string connect_authority;
    // Cleared to stand in for relays (moqx, moxygen) that omit reset_stream_at.
    bool advertise_reset_stream_at = true;
    std::size_t stream_bytes_received = 0;
    std::size_t request_stream_bytes_received = 0;
    bool stream_fin_received = false;
    std::set<std::uint64_t> stream_fins;
    std::map<std::uint64_t, std::uint64_t> stream_reset_errors;
    std::set<std::uint64_t> streams_with_data;
    std::set<std::uint64_t> stop_sending_stream_ids;
    std::set<std::uint64_t> stop_sending_sent_streams;
    // Streams the server resets (with the mapped code) once data arrives on them.
    std::map<std::uint64_t, std::uint64_t> reset_on_data_streams;
    picohttp_server_path_item_t path_item{};
    picohttp_server_parameters_t params{};
    // When set, answer the client's first application-stream bytes with a
    // CLOSE_WEBTRANSPORT_SESSION capsule carrying this code and reason, as a
    // relay ending a MoQT session over WebTransport does.
    std::optional<std::uint32_t> close_session_code;
    std::string close_session_reason;
    h3zero_stream_ctx_t* control_stream_ctx = nullptr;
    bool close_session_sent = false;
    std::optional<std::vector<std::uint8_t>> datagram;
    // When set, answer the client's first application-stream bytes by opening
    // a request stream and stopping it before its first bytes are sent, as a
    // relay does when it gives up a SUBSCRIBE right after sending it.
    bool early_stop_request = false;
    std::optional<std::uint64_t> early_stop_stream_id;
    bool datagram_sent = false;
    bool datagram_acked = false;
    picowt_capsule_t received_capsule{};
    std::optional<std::uint32_t> received_close_code;
    std::optional<std::uint64_t> received_connection_close_code;
};

int observing_h3_callback(picoquic_cnx_t* cnx, uint64_t stream_id, uint8_t* bytes,
                          size_t length, picoquic_call_back_event_t event,
                          void* callback_ctx, void* stream_ctx) {
    auto* h3_ctx = static_cast<h3zero_callback_ctx_t*>(callback_ctx);
    if (event == picoquic_callback_datagram_acked && h3_ctx != nullptr && h3_ctx->path_table_nb != 0) {
        auto* server = static_cast<SilentServer*>(h3_ctx->path_table[0].path_app_ctx);
        std::lock_guard<std::mutex> lock(server->mutex);
        server->datagram_acked = true;
        server->condition.notify_all();
    }
    if ((event == picoquic_callback_application_close || event == picoquic_callback_close) &&
        h3_ctx != nullptr && h3_ctx->path_table_nb != 0) {
        auto* server = static_cast<SilentServer*>(h3_ctx->path_table[0].path_app_ctx);
        std::lock_guard<std::mutex> lock(server->mutex);
        std::uint64_t local = 0, remote = 0, local_application = 0, remote_application = 0;
        picoquic_get_close_reasons(cnx, &local, &remote, &local_application, &remote_application);
        server->received_connection_close_code = remote_application;
        server->condition.notify_all();
    }
    return h3zero_callback(cnx, stream_id, bytes, length, event, callback_ctx, stream_ctx);
}

// WebTransport path callback for the server. Accepts the CONNECT and then
// ignores everything: no session close, no QUIC close.
int silent_path_callback(picoquic_cnx_t* cnx,
                         uint8_t* bytes,
                         size_t length,
                         picohttp_call_back_event_t event,
                         h3zero_stream_ctx_t* stream_ctx,
                         void* path_app_ctx) {
    static_cast<void>(bytes);
    static_cast<void>(length);
    auto* server = static_cast<SilentServer*>(path_app_ctx);
    if (server == nullptr) {
        return -1;
    }
    if (event == picohttp_callback_connect) {
        auto* h3_ctx = static_cast<h3zero_callback_ctx_t*>(picoquic_get_callback_context(cnx));
        if (h3_ctx == nullptr || stream_ctx == nullptr) {
            return -1;
        }
        stream_ctx->ps.stream_state.control_stream_id = stream_ctx->stream_id;
        if (h3zero_declare_stream_prefix(h3_ctx, stream_ctx->stream_id, silent_path_callback, server) != 0) {
            return -1;
        }
        stream_ctx->path_callback = silent_path_callback;
        stream_ctx->path_callback_ctx = server;
        picoquic_set_callback(cnx, observing_h3_callback, h3_ctx);
        std::lock_guard<std::mutex> lock(server->mutex);
        server->control_stream_ctx = stream_ctx;
        server->connect_accepted = true;
        if (const char* authority = picowt_get_authority(stream_ctx); authority != nullptr) {
            server->connect_authority = authority;
        }
        server->condition.notify_all();
    } else if (event == picohttp_callback_post_data || event == picohttp_callback_post_fin) {
        // Count application stream bytes so the drain scenario can verify
        // everything written before close() actually arrived.
        std::lock_guard<std::mutex> lock(server->mutex);
        if (stream_ctx == server->control_stream_ctx && bytes != nullptr && length != 0) {
            if (picowt_receive_capsule(cnx, bytes, bytes + length, &server->received_capsule) != 0) {
                return -1;
            }
            if (server->received_capsule.h3_capsule.is_stored &&
                server->received_capsule.h3_capsule.capsule_type == picowt_capsule_close_webtransport_session) {
                server->received_close_code = server->received_capsule.error_code;
            }
        }
        if (server->datagram.has_value() && !server->datagram_sent &&
            stream_ctx != nullptr && stream_ctx != server->control_stream_ctx && length != 0) {
            // h3zero strips this HTTP Datagram quarter-stream ID before
            // delivering the MoQT payload to the client's path callback.
            std::vector<std::uint8_t> wire(8);
            const auto prefix_length = picoquic_varint_encode(wire.data(), wire.size(),
                                                              server->control_stream_ctx->stream_id / 4);
            if (prefix_length == 0) {
                return -1;
            }
            wire.resize(prefix_length);
            wire.insert(wire.end(), server->datagram->begin(), server->datagram->end());
            server->datagram_sent = true;
            if (picoquic_queue_datagram_frame(cnx, wire.size(), wire.data()) != 0) {
                return -1;
            }
        }
        if (server->early_stop_request && !server->early_stop_stream_id.has_value() &&
            stream_ctx != nullptr && stream_ctx != server->control_stream_ctx && length != 0 &&
            server->control_stream_ctx != nullptr) {
            const std::uint64_t request_stream_id = picoquic_get_next_local_stream_id(cnx, 0);
            if (picoquic_mark_active_stream(cnx, request_stream_id, 0, nullptr) != 0 ||
                picoquic_stop_sending(cnx, request_stream_id, webtransport_code_to_http_code(0x01)) != 0) {
                return -1;
            }
            // WebTransport bidirectional stream header, then a stand-in request and FIN.
            std::vector<std::uint8_t> wire(16);
            std::size_t used = picoquic_varint_encode(wire.data(), wire.size(), 0x41);
            used += picoquic_varint_encode(wire.data() + used, wire.size() - used,
                                           server->control_stream_ctx->stream_id);
            wire.resize(used);
            wire.insert(wire.end(), {0x03, 0x00, 0x00});
            if (picoquic_add_to_stream(cnx, request_stream_id, wire.data(), wire.size(), 1) != 0) {
                return -1;
            }
            server->early_stop_stream_id = request_stream_id;
        }
        if (server->close_session_code.has_value() && !server->close_session_sent &&
            stream_ctx != nullptr && stream_ctx != server->control_stream_ctx && length != 0 &&
            server->control_stream_ctx != nullptr) {
            server->close_session_sent = true;
            if (picowt_send_close_session_message(cnx, server->control_stream_ctx, *server->close_session_code,
                                                  server->close_session_reason.c_str()) != 0) {
                return -1;
            }
        }
        // Capsules on the CONNECT stream are session control, not stream data.
        if (stream_ctx != server->control_stream_ctx) {
            server->stream_bytes_received += length;
        }
        if (stream_ctx != nullptr && length != 0) {
            server->streams_with_data.insert(stream_ctx->stream_id);
        }
        if (stream_ctx != nullptr && length != 0 &&
            server->stop_sending_stream_ids.contains(stream_ctx->stream_id) &&
            !server->stop_sending_sent_streams.contains(stream_ctx->stream_id)) {
            server->stop_sending_sent_streams.insert(stream_ctx->stream_id);
            if (picoquic_stop_sending(cnx, stream_ctx->stream_id, webtransport_code_to_http_code(0x01)) != 0) {
                return -1;
            }
        }
        if (stream_ctx != nullptr && length != 0) {
            const auto reset_it = server->reset_on_data_streams.find(stream_ctx->stream_id);
            if (reset_it != server->reset_on_data_streams.end()) {
                const std::uint64_t reset_code = reset_it->second;
                server->reset_on_data_streams.erase(reset_it);
                if (picoquic_reset_stream(cnx, stream_ctx->stream_id, reset_code) != 0) {
                    return -1;
                }
            }
        }
        if (stream_ctx != nullptr && stream_ctx->stream_id != 0 &&
            (stream_ctx->stream_id & 0x2) == 0) {
            server->request_stream_bytes_received += length;
        }
        if (event == picohttp_callback_post_fin) {
            server->stream_fin_received = true;
            if (stream_ctx != nullptr) {
                server->stream_fins.insert(stream_ctx->stream_id);
            }
        }
        server->condition.notify_all();
    } else if (event == picohttp_callback_reset && stream_ctx != nullptr) {
        std::lock_guard<std::mutex> lock(server->mutex);
        server->stream_reset_errors.insert_or_assign(
            stream_ctx->stream_id,
            picoquic_get_remote_stream_error(cnx, stream_ctx->stream_id));
        server->condition.notify_all();
    }
    return 0;
}

int silent_server_loop_callback(picoquic_quic_t* quic,
                                picoquic_packet_loop_cb_enum cb_mode,
                                void* callback_ctx,
                                void* callback_arg) {
    static_cast<void>(quic);
    auto* server = static_cast<SilentServer*>(callback_ctx);
    if (server == nullptr) {
        return PICOQUIC_ERROR_UNEXPECTED_ERROR;
    }
    switch (cb_mode) {
        case picoquic_packet_loop_ready: {
            auto* options = static_cast<picoquic_packet_loop_options_t*>(callback_arg);
            if (options != nullptr) {
                options->do_time_check = 1;
            }
            std::lock_guard<std::mutex> lock(server->mutex);
            server->loop_ready = true;
            server->condition.notify_all();
            return 0;
        }
        case picoquic_packet_loop_port_update: {
            auto* addr = static_cast<sockaddr*>(callback_arg);
            std::lock_guard<std::mutex> lock(server->mutex);
            // picoquic_store_loopback_addr writes the port in host order.
            if (addr->sa_family == AF_INET) {
                server->port = reinterpret_cast<sockaddr_in*>(addr)->sin_port;
            } else {
                server->port = reinterpret_cast<sockaddr_in6*>(addr)->sin6_port;
            }
            server->condition.notify_all();
            return 0;
        }
        case picoquic_packet_loop_after_receive:
        case picoquic_packet_loop_after_send:
        case picoquic_packet_loop_time_check: {
            if (cb_mode == picoquic_packet_loop_time_check) {
                auto* time_check = static_cast<packet_loop_time_check_arg_t*>(callback_arg);
                if (time_check != nullptr && time_check->delta_t > 10000) {
                    time_check->delta_t = 10000;
                }
            }
            std::lock_guard<std::mutex> lock(server->mutex);
            return server->stop_requested ? PICOQUIC_NO_ERROR_TERMINATE_PACKET_LOOP : 0;
        }
        default:
            return 0;
    }
}

bool start_server(SilentServer& server,
                  bool hold_unidirectional_data = false,
                  std::uint64_t max_idle_timeout_ms = 0) {
    const std::string cert_path = std::string(kPicoquicSourceDir) + "/certs/cert.pem";
    const std::string key_path = std::string(kPicoquicSourceDir) + "/certs/key.pem";

    server.path_item.path = "/moq";
    server.path_item.path_length = 4;
    server.path_item.path_callback = silent_path_callback;
    server.path_item.path_app_ctx = &server;
    // picoquic serves extended CONNECT only on routes that name the protocol.
    server.path_item.connect_protocol = H3ZERO_WEBTRANSPORT_H3_PROTOCOL;
    server.path_item.connect_protocol_length = std::strlen(H3ZERO_WEBTRANSPORT_H3_PROTOCOL);
    server.params.path_table = &server.path_item;
    server.params.path_table_nb = 1;

    server.quic = picoquic_create(8, cert_path.c_str(), key_path.c_str(), nullptr, "h3",
                                  h3zero_callback, &server.params, nullptr, nullptr, nullptr,
                                  picoquic_current_time(), nullptr, nullptr, nullptr, 0);
    if (server.quic == nullptr) {
        return false;
    }
    picoquic_set_cookie_mode(server.quic, 2);
    // WebTransport clients (picowt) require the peer to advertise datagram
    // support and reset_stream_at before they will send the CONNECT.
    picoquic_tp_t tp = *picoquic_get_default_tp(server.quic);
    tp.max_datagram_frame_size = PICOQUIC_MAX_PACKET_SIZE;
    tp.is_reset_stream_at_enabled = server.advertise_reset_stream_at ? 1 : 0;
    if (max_idle_timeout_ms != 0) {
        tp.max_idle_timeout = max_idle_timeout_ms;
    }
    if (hold_unidirectional_data) {
        tp.initial_max_stream_data_uni = 0;
    }
    picoquic_set_default_tp(server.quic, &tp);
    if (std::getenv("OPENMOQ_PICOQUIC_TRACE") != nullptr) {
        picoquic_set_textlog(server.quic, "-");
    }

    server.thread = std::thread([&server] {
        const int ret =
            picoquic_packet_loop(server.quic, 0, AF_INET, 0, 0, 1, silent_server_loop_callback, &server);
        static_cast<void>(ret);
        std::lock_guard<std::mutex> lock(server.mutex);
        server.loop_exited = true;
        server.condition.notify_all();
    });

    std::unique_lock<std::mutex> lock(server.mutex);
    const bool started = server.condition.wait_for(lock, std::chrono::seconds(5), [&] {
        return (server.loop_ready && server.port != 0) || server.loop_exited;
    });
    return started && server.loop_ready && server.port != 0 && !server.loop_exited;
}

void stop_server(SilentServer& server) {
    {
        std::lock_guard<std::mutex> lock(server.mutex);
        server.stop_requested = true;
    }
    if (server.port != 0) {
        const int fd = socket(AF_INET, SOCK_DGRAM, 0);
        if (fd >= 0) {
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_port = htons(server.port);
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            const std::uint8_t nudge = 0;
            for (int attempt = 0; attempt < 20; ++attempt) {
                (void)sendto(fd, &nudge, sizeof(nudge), 0, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
                std::unique_lock<std::mutex> lock(server.mutex);
                if (server.condition.wait_for(lock, std::chrono::milliseconds(100),
                                              [&] { return server.loop_exited; })) {
                    break;
                }
            }
            close(fd);
        }
    }
    if (server.thread.joinable()) {
        server.thread.join();
    }
    if (server.quic != nullptr) {
        // The loop thread is gone; disarm the cross-thread check (no-op
        // unless built with PICOQUIC_WITH_THREAD_CHECK) before freeing.
        PICOQUIC_THREAD_DISABLE_CHECK(server.quic);
        picoquic_free(server.quic);
        server.quic = nullptr;
    }
    picowt_release_capsule(&server.received_capsule);
}

bool datagram_scenario(std::vector<std::uint8_t> payload, bool valid,
                       const std::string& protocol = "moqt-22", bool close_immediately = false) {
    SilentServer server;
    server.datagram = std::move(payload);
    if (!expect(start_server(server), "expected datagram WebTransport server to start")) {
        stop_server(server);
        return false;
    }
    WebTransportClient client;
    bool ok = expect(client.configure(EndpointConfig{.transport = TransportKind::kWebTransport,
                                                     .host = "127.0.0.1", .port = server.port,
                                                     .alpn = "h3", .application_protocol = protocol,
                                                     .path = "/moq"},
                                     TlsConfig{.insecure_skip_verify = true}).ok,
                     "expected datagram WebTransport configure to succeed");
    const auto connected = client.connect();
    ok &= expect(connected.ok, "expected datagram WebTransport CONNECT: " + connected.message);
    if (connected.ok) {
        std::uint64_t stream = 0;
        ok &= expect(client.open_stream(StreamDirection::kBidirectional, stream).ok,
                     "expected datagram trigger stream to open");
        ok &= expect(client.write_stream(stream, std::vector<std::uint8_t>{0}, false).ok,
                     "expected datagram trigger write to succeed");
        if (close_immediately) {
            // Publisher closes immediately when its blocked request read
            // reports a transport error; it cannot wait for peer observation.
            std::vector<std::uint8_t> response;
            bool fin = false;
            const auto read = client.read_stream(stream, response, fin, std::chrono::seconds(3));
            ok &= expect(!read.ok && read.message.find("invalid MOQT datagram") != std::string::npos,
                         "expected invalid datagram to release the pending publisher read");
            ok &= expect(client.close(0).ok, "expected immediate publisher cleanup to finish");
        }
        std::unique_lock<std::mutex> lock(server.mutex);
        server.condition.wait_for(lock, std::chrono::seconds(3), [&] {
            return server.received_close_code.has_value() || (valid && server.datagram_acked);
        });
        if (close_immediately) {
            server.condition.wait_for(lock, std::chrono::seconds(3), [&] {
                return server.received_connection_close_code.has_value();
            });
            ok &= expect(server.received_connection_close_code == 0x3,
                         "expected immediate cleanup to preserve the protocol error and deliver QUIC closure");
        }
        if (valid) {
            ok &= expect(server.datagram_acked && !server.received_close_code.has_value(),
                         "expected valid unknown-alias object or padding to be received without session close");
            lock.unlock();
            ok &= expect(client.write_stream(stream, std::vector<std::uint8_t>{1}, false).ok,
                         "expected valid datagram to leave the WebTransport session writable");
        } else {
            ok &= expect(server.received_close_code == 0x3,
                         "expected invalid datagram to send CLOSE_WEBTRANSPORT_SESSION with PROTOCOL_VIOLATION");
            lock.unlock();
            std::vector<std::uint8_t> response;
            bool fin = false;
            if (!close_immediately) {
                const auto read = client.read_stream(stream, response, fin, std::chrono::milliseconds(100));
                ok &= expect(!read.ok && read.message.find("invalid MOQT datagram") != std::string::npos,
                             "expected invalid datagram to fail pending reads: " + read.message);
            }
        }
    }
    ok &= expect(client.close(0).ok, "expected datagram WebTransport close to finish");
    stop_server(server);
    return ok;
}

// The relay stops a request stream before its first bytes arrive. h3zero has
// no stream context for it yet and drops that STOP_SENDING, so the client
// must record it itself; and the priority it later sets on that stopped
// stream must not fail the session.
bool early_stop_scenario() {
    SilentServer server;
    server.early_stop_request = true;
    if (!expect(start_server(server), "expected early-stop WebTransport server to start")) {
        stop_server(server);
        return false;
    }
    WebTransportClient client;
    bool ok = expect(client.configure(EndpointConfig{.transport = TransportKind::kWebTransport,
                                                     .host = "127.0.0.1", .port = server.port,
                                                     .alpn = "h3", .application_protocol = "moqt-18",
                                                     .path = "/moq"},
                                     TlsConfig{.insecure_skip_verify = true}).ok,
                     "expected early-stop WebTransport configure to succeed");
    const auto connected = client.connect();
    ok &= expect(connected.ok, "expected early-stop WebTransport CONNECT: " + connected.message);
    if (connected.ok) {
        std::uint64_t stream = 0;
        ok &= expect(client.open_stream(StreamDirection::kBidirectional, stream).ok,
                     "expected early-stop trigger stream to open");
        ok &= expect(client.write_stream(stream, std::vector<std::uint8_t>{0}, false).ok,
                     "expected early-stop trigger write to succeed");
        std::optional<std::uint64_t> stopped;
        {
            std::unique_lock<std::mutex> lock(server.mutex);
            server.condition.wait_for(lock, std::chrono::seconds(3),
                                      [&] { return server.early_stop_stream_id.has_value(); });
            stopped = server.early_stop_stream_id;
        }
        ok &= expect(stopped.has_value(), "expected the server to open and stop a request stream");
        if (stopped.has_value()) {
            bool seen = false;
            for (int attempt = 0; attempt < 300 && !seen; ++attempt) {
                seen = client.media_stream_peer_stopped(*stopped);
                if (!seen) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
            }
            ok &= expect(seen, "expected a STOP_SENDING that precedes a request stream's data to be recorded");
            // The session resets a cancelled request's stream; a priority queued
            // for it when it was accepted then lands on a stream picoquic closed.
            ok &= expect(client.reset_stream(*stopped, 0x0).ok,
                         "expected the stopped request stream to be reset");
            // Let the reset be acknowledged, so picoquic frees the stream.
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            ok &= expect(client.set_reliable_stream_priority(*stopped, 1).ok,
                         "expected the request stream priority to be queued");
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            ok &= expect(client.write_stream(stream, std::vector<std::uint8_t>{1}, false).ok,
                         "expected a priority on a stopped request stream to leave the session writable");
        }
    }
    ok &= expect(client.close(0).ok, "expected early-stop WebTransport close to finish");
    stop_server(server);
    return ok;
}

// Publisher::disconnect() from another thread, as the CLI does on
// SIGTERM/SIGINT, while the publish is blocked waiting for the peer. The
// peer must see the WebTransport session closed and then an application
// CONNECTION_CLOSE, both with code 0.
bool disconnect_scenario() {
    SilentServer server;
    if (!expect(start_server(server), "expected disconnect WebTransport server to start")) {
        stop_server(server);
        return false;
    }
    PublisherConfig config;
    config.draft_version = DraftVersion::kDraft18;
    config.track_namespace = "media";
    Publisher publisher(config, [](TransportKind) -> std::unique_ptr<PublisherTransport> {
        return std::make_unique<WebTransportClient>();
    });
    const LiveObjectSource source{
        .tracks = {LiveTrack{.track_name = "catalog"}, LiveTrack{.track_name = "video"}},
        .next_object = []() -> std::optional<LiveObject> { return std::nullopt; },
        .is_finished = []() { return false; },
    };
    EndpointConfig endpoint;
    endpoint.transport = TransportKind::kWebTransport;
    endpoint.host = "127.0.0.1";
    endpoint.port = server.port;
    endpoint.path = "/moq";
    endpoint.path_explicit = true;
    auto status = openmoq::publisher::transport::TransportStatus::failure("not run");
    std::thread publishing([&] {
        status = publisher.publish_live_objects(source, endpoint, TlsConfig{.insecure_skip_verify = true});
    });
    bool ok = true;
    {
        std::unique_lock<std::mutex> lock(server.mutex);
        ok &= expect(server.condition.wait_for(lock, std::chrono::seconds(5), [&] { return server.connect_accepted; }),
                     "expected the server to accept the publisher's CONNECT");
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const auto stop_started = std::chrono::steady_clock::now();
    static_cast<void>(publisher.disconnect(0));
    publishing.join();
    const auto stop_elapsed = std::chrono::steady_clock::now() - stop_started;
    ok &= expect(status.ok, "expected a disconnect()-stopped publish to report success: " + status.message);
    ok &= expect(stop_elapsed < std::chrono::seconds(2),
                 "expected the publish to return within 2 s of disconnect()");
    {
        std::unique_lock<std::mutex> lock(server.mutex);
        server.condition.wait_for(lock, std::chrono::seconds(5), [&] {
            return server.received_close_code.has_value() && server.received_connection_close_code.has_value();
        });
        ok &= expect(server.received_close_code == 0,
                     "expected CLOSE_WEBTRANSPORT_SESSION with code 0 after disconnect()");
        ok &= expect(server.received_connection_close_code == 0,
                     "expected an application CONNECTION_CLOSE with code 0 after disconnect()");
    }
    stop_server(server);
    return ok;
}

}  // namespace

int main() {
    bool ok = true;

    ok &= disconnect_scenario();
    ok &= early_stop_scenario();

    ok &= datagram_scenario({0xf0, 0x13, 0x2b, 0x3e, 0x2a}, false);
    ok &= datagram_scenario({0xf0, 0x13, 0x2b, 0x3e, 0x2a}, false, "moqt-22", true);
    ok &= datagram_scenario({0x0c, 1, 2, 0x42}, true);
    ok &= datagram_scenario({0xf0, 0x13, 0x2b, 0x3e, 0x29, 0, 0}, true);
    std::vector<std::uint8_t> padded_datagram = {0xf0, 0x13, 0x2b, 0x3e, 0x29};
    padded_datagram.resize(64, 0);
    ok &= datagram_scenario(std::move(padded_datagram), true, "\"moqt-22\"");
    ok &= datagram_scenario({0x0c, 0x80}, false);
    ok &= datagram_scenario({}, false);
    ok &= datagram_scenario({0x0c, 1, 2, 0x42}, true, "moqt-16");
    ok &= datagram_scenario({0x0c, 1, 2, 0x42}, true, "\"moqt-16\"");

    SilentServer server;
    ok &= expect(start_server(server), "expected local webtransport server to start");
    if (!ok) {
        stop_server(server);
        return 1;
    }

    const EndpointConfig endpoint{
        .transport = TransportKind::kWebTransport,
        .host = "127.0.0.1",
        .port = server.port,
        .alpn = "h3",
        .application_protocol = "moq-00",
        .sni = {},
        .path = "/moq",
        .path_explicit = true,
    };
    const TlsConfig tls{
        .certificate_path = {},
        .private_key_path = {},
        .ca_path = {},
        .insecure_skip_verify = true,
    };

    auto* client = new WebTransportClient();
    ok &= expect(client->configure(endpoint, tls).ok, "expected configure to succeed");
    const auto connect_status = client->connect();
    if (!connect_status.ok) {
        std::cerr << "connect error: " << connect_status.message << '\n';
    }
    ok &= expect(connect_status.ok, "expected webtransport CONNECT to a silent local server to succeed");
    ok &= expect(client->state() == ConnectionState::kConnected, "expected connected state after connect");

    std::uint64_t priority_control_stream_id = 0;
    std::uint64_t priority_request_stream_id = 0;
    ok &= expect(client->open_stream(StreamDirection::kUnidirectional,
                                     priority_control_stream_id).ok,
                 "expected WebTransport priority control stream open to succeed");
    ok &= expect(client->open_stream(StreamDirection::kBidirectional,
                                     priority_request_stream_id).ok,
                 "expected WebTransport priority request stream open to succeed");
    ok &= expect(client->set_reliable_stream_priority(priority_control_stream_id, 0).ok &&
                     client->set_reliable_stream_priority(priority_request_stream_id, 1).ok,
                 "expected WebTransport backend to accept explicit reliable priorities");
    const auto priority_deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (std::chrono::steady_clock::now() < priority_deadline &&
           (client->applied_reliable_stream_priority_for_testing(priority_control_stream_id) !=
                std::optional<std::uint8_t>{0} ||
            client->applied_reliable_stream_priority_for_testing(priority_request_stream_id) !=
                std::optional<std::uint8_t>{1})) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ok &= expect(
        client->applied_reliable_stream_priority_for_testing(priority_control_stream_id) ==
                std::optional<std::uint8_t>{0} &&
            client->applied_reliable_stream_priority_for_testing(priority_request_stream_id) ==
                std::optional<std::uint8_t>{1},
        "expected WebTransport packet loop to apply explicit classes 0 and 1");
    constexpr std::size_t kReliablePriorityHistoryCapacity = 256;
    constexpr std::size_t kReliablePriorityChurnCount = 272;
    const auto reliable_priority_churn_deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    for (std::size_t index = 0; index < kReliablePriorityChurnCount; ++index) {
        const std::uint8_t priority =
            static_cast<std::uint8_t>(index + 2);
        ok &= expect(client->set_reliable_stream_priority(
                         priority_request_stream_id, priority).ok,
                     "expected WebTransport reliable-priority churn update to queue");
        while (std::chrono::steady_clock::now() <
                   reliable_priority_churn_deadline &&
               client->applied_reliable_stream_priority_for_testing(
                   priority_request_stream_id) !=
                   std::optional<std::uint8_t>{priority}) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    const auto reliable_priority_history =
        client->applied_reliable_stream_priorities_for_testing(
            priority_request_stream_id);
    ok &= expect(
        reliable_priority_history.size() ==
                kReliablePriorityHistoryCapacity &&
            reliable_priority_history.front() ==
                static_cast<std::uint8_t>(
                    kReliablePriorityChurnCount -
                    kReliablePriorityHistoryCapacity + 2) &&
            reliable_priority_history.back() ==
                static_cast<std::uint8_t>(
                    kReliablePriorityChurnCount - 1 + 2),
        "expected WebTransport reliable-priority history to retain only the latest 256 FIFO values");

    {
        std::unique_lock<std::mutex> lock(server.mutex);
        ok &= expect(server.condition.wait_for(lock, std::chrono::seconds(5), [&] { return server.connect_accepted; }),
                     "expected server to observe the CONNECT");
        ok &= expect(server.connect_authority == "127.0.0.1:" + std::to_string(server.port),
                     "expected the CONNECT authority to name host and port, got " + server.connect_authority);
    }

    // The peer never closes QUIC. close() must still complete in bounded time.
    const auto started = std::chrono::steady_clock::now();
    auto close_future = std::async(std::launch::async, [client] { return client->close(0); });
    const bool completed = close_future.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
    ok &= expect(completed, "expected close() to return within 10s when the peer keeps the QUIC connection open");
    if (completed) {
        const auto close_status = close_future.get();
        const auto elapsed_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
        std::cerr << "close completed in " << elapsed_ms << " ms\n";
        ok &= expect(close_status.ok, "expected close() to succeed");
        ok &= expect(client->state() == ConnectionState::kClosed, "expected closed state after close");
        delete client;
    } else {
        // Leak the client on purpose: its destructor would block forever too.
        std::cerr << "close() is hung; leaking client and exiting\n";
        stop_server(server);
        std::_Exit(1);
    }

    // Drain scenario: data written with FIN right before close() must reach
    // the peer before the QUIC connection is closed (MoQT wind-down: stream
    // FIN -> PUBLISH_DONE -> let delivery complete, -16 9.15 / -18 10.11).
    {
        constexpr std::size_t kPayloadBytes = 512 * 1024;
        auto* drain_client = new WebTransportClient();
        ok &= expect(drain_client->configure(endpoint, tls).ok, "expected drain client configure to succeed");
        const auto drain_connect = drain_client->connect();
        if (!drain_connect.ok) {
            std::cerr << "drain connect error: " << drain_connect.message << '\n';
        }
        ok &= expect(drain_connect.ok, "expected drain client CONNECT to succeed");
        if (!ok) {
            stop_server(server);
            return 1;
        }

        std::uint64_t ack_stream_id = 0;
        ok &= expect(drain_client->open_stream(StreamDirection::kUnidirectional,
                                               ack_stream_id).ok,
                     "expected ACK-wins webtransport stream open to succeed");
        ObjectWriteOptions first_priority_options;
        first_priority_options.transport_priority = 220;
        const std::vector<std::uint8_t> first_priority_payload = {0x79};
        const auto first_priority_result = drain_client->try_write_object(
            ack_stream_id, first_priority_payload, false,
            first_priority_options);
        ObjectWriteOptions ack_wins_options;
        ack_wins_options.transport_priority = 7;
        ack_wins_options.subgroup_deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        const std::vector<std::uint8_t> ack_payload = {0x7A};
        const auto ack_result = drain_client->try_write_object(
            ack_stream_id, ack_payload, true, ack_wins_options);
        ok &= expect(first_priority_result.disposition ==
                             ObjectWriteDisposition::kAccepted &&
                         ack_result.disposition ==
                             ObjectWriteDisposition::kAccepted,
                     "expected both same-stream webtransport priority objects to be admitted");
        {
            std::unique_lock<std::mutex> lock(server.mutex);
            ok &= expect(server.condition.wait_for(lock, std::chrono::seconds(3), [&] {
                             return server.stream_fins.contains(ack_stream_id);
                         }),
                         "expected the webtransport peer to receive the ACK-wins FIN");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(700));
        const auto media_priorities =
            drain_client->applied_media_stream_priorities_for_testing(
                ack_stream_id);
        ok &= expect(media_priorities.size() >= 2 &&
                         media_priorities.front() == 220 &&
                         media_priorities.back() == 7,
                     "expected the WebTransport callback to apply the next queued object's current priority");
        ok &= expect(!drain_client->media_stream_expired(ack_stream_id),
                     "expected h3zero stream free after ACK to cancel the subgroup timer");
        std::size_t bytes_before_drain = 0;
        {
            std::lock_guard<std::mutex> lock(server.mutex);
            ok &= expect(!server.stream_reset_errors.contains(ack_stream_id),
                         "expected no webtransport timeout reset after the acknowledged deadline-bearing FIN");
            bytes_before_drain = server.stream_bytes_received;
        }

        std::uint64_t peer_stopped_stream_id = 0;
        ok &= expect(drain_client->open_stream(StreamDirection::kUnidirectional,
                                               peer_stopped_stream_id).ok,
                     "expected peer-stop WebTransport stream open to succeed");
        std::size_t bytes_before_stop = 0;
        {
            std::lock_guard<std::mutex> lock(server.mutex);
            bytes_before_stop = server.stream_bytes_received;
            server.stream_reset_errors.erase(peer_stopped_stream_id);
            server.stop_sending_stream_ids.insert(peer_stopped_stream_id);
            server.stop_sending_sent_streams.erase(peer_stopped_stream_id);
        }
        const std::vector<std::uint8_t> peer_stopped_first(
            2 * 1024 * 1024, 0x61);
        const std::vector<std::uint8_t> peer_stopped_second(
            2 * 1024 * 1024, 0x62);
        ok &= expect(drain_client->try_write_object(peer_stopped_stream_id,
                                                    peer_stopped_first,
                                                    false,
                                                    {}).disposition ==
                         ObjectWriteDisposition::kAccepted &&
                         drain_client->try_write_object(peer_stopped_stream_id,
                                                       peer_stopped_second,
                                                       true,
                                                       {}).disposition ==
                             ObjectWriteDisposition::kAccepted,
                     "expected FIN-retired WebTransport media before peer STOP_SENDING");
        {
            std::unique_lock<std::mutex> lock(server.mutex);
            ok &= expect(server.condition.wait_for(lock, std::chrono::seconds(5), [&] {
                             return server.stream_reset_errors.contains(
                                 peer_stopped_stream_id);
                         }),
                         "expected WebTransport publisher to answer STOP_SENDING with a reset");
            const auto reset =
                server.stream_reset_errors.find(peer_stopped_stream_id);
            if (reset != server.stream_reset_errors.end()) {
                ok &= expect(reset->second == webtransport_code_to_http_code(0x01),
                             "expected WebTransport peer-stop reset error CANCELLED 0x01");
            }
            ok &= expect(server.stream_bytes_received - bytes_before_stop <
                             peer_stopped_first.size() +
                                 peer_stopped_second.size(),
                         "expected WebTransport STOP_SENDING to discard queued media");
        }
        ok &= expect(drain_client->media_stream_peer_stopped(
                         peer_stopped_stream_id),
                     "expected WebTransport peer-stop state to remain queryable");
        ok &= expect(drain_client->media_stream_peer_stop_error(peer_stopped_stream_id) == std::optional<std::uint64_t>(0x01),
                     "expected the WebTransport STOP_SENDING code to be mapped back to CANCELLED 0x01");
        const auto peer_stop_snapshot =
            drain_client->media_stream_peer_stop_events();
        ok &= expect(std::find(peer_stop_snapshot.begin(),
                              peer_stop_snapshot.end(),
                              peer_stopped_stream_id) !=
                         peer_stop_snapshot.end(),
                     "expected WebTransport snapshot to retain STOP_SENDING received after FIN admission");
        const std::vector<std::uint8_t> after_stop_payload = {0x63};
        const auto after_peer_stop = drain_client->try_write_object(
            peer_stopped_stream_id, after_stop_payload, true, {});
        ok &= expect(after_peer_stop.disposition ==
                             ObjectWriteDisposition::kFailed &&
                         after_peer_stop.message.find("stopped by peer") !=
                             std::string::npos,
                     "expected WebTransport to reject later admission on a peer-stopped stream");
        drain_client->acknowledge_media_stream_peer_stopped(
            peer_stopped_stream_id);
        ok &= expect(!drain_client->media_stream_peer_stopped(
                             peer_stopped_stream_id) &&
                         drain_client->peer_stopped_media_stream_count_for_testing() == 0,
                     "expected WebTransport acknowledgement to release retained peer-stop state");
        ok &= expect(!drain_client->media_stream_peer_stop_error(peer_stopped_stream_id).has_value(),
                     "expected WebTransport acknowledgement to release the retained STOP_SENDING code");

        {
            // A RESET_STREAM from the peer arrives with its code mapped back
            // from the WT_APPLICATION_ERROR range.
            std::uint64_t reset_stream_id = 0;
            ok &= expect(drain_client->open_stream(StreamDirection::kBidirectional, reset_stream_id).ok,
                         "expected peer-reset WebTransport stream open to succeed");
            {
                std::lock_guard<std::mutex> lock(server.mutex);
                server.reset_on_data_streams[reset_stream_id] = webtransport_code_to_http_code(0x03);
            }
            ok &= expect(drain_client->write_stream(reset_stream_id, std::vector<std::uint8_t>{0x01}, false).ok,
                         "expected peer-reset WebTransport stream write to succeed");
            std::optional<std::uint64_t> peer_reset;
            const auto reset_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (!(peer_reset = drain_client->stream_peer_reset_error(reset_stream_id)).has_value() &&
                   std::chrono::steady_clock::now() < reset_deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            ok &= expect(peer_reset == std::optional<std::uint64_t>(0x03),
                         "expected the WebTransport RESET_STREAM code to be mapped back to SESSION_CLOSED 0x03");
        }

        {
            // A response the session writes to a request stream the peer has
            // already stopped must not hold back responses on other streams.
            std::uint64_t stopped_request_stream_id = 0;
            ok &= expect(drain_client->open_stream(StreamDirection::kBidirectional, stopped_request_stream_id).ok,
                         "expected peer-stopped WebTransport request stream open to succeed");
            {
                std::lock_guard<std::mutex> lock(server.mutex);
                server.stop_sending_stream_ids.insert(stopped_request_stream_id);
            }
            ok &= expect(drain_client->write_stream(stopped_request_stream_id, std::vector<std::uint8_t>{0x03}, false).ok,
                         "expected the first write on the peer-stopped request stream to succeed");
            const auto stop_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (!drain_client->media_stream_peer_stopped(stopped_request_stream_id) &&
                   std::chrono::steady_clock::now() < stop_deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            ok &= expect(drain_client->media_stream_peer_stopped(stopped_request_stream_id),
                         "expected STOP_SENDING on the WebTransport request stream");
            drain_client->acknowledge_media_stream_peer_stopped(stopped_request_stream_id);
            ok &= expect(drain_client->write_stream(stopped_request_stream_id, std::vector<std::uint8_t>{0x07}, false).ok,
                         "expected a write on the peer-stopped request stream to be accepted and dropped");

            std::uint64_t next_request_stream_id = 0;
            ok &= expect(drain_client->open_stream(StreamDirection::kBidirectional, next_request_stream_id).ok,
                         "expected the next WebTransport request stream open to succeed");
            ok &= expect(drain_client->write_stream(next_request_stream_id, std::vector<std::uint8_t>{0x04}, false).ok,
                         "expected the next WebTransport request stream write to succeed");
            std::unique_lock<std::mutex> lock(server.mutex);
            ok &= expect(server.condition.wait_for(lock, std::chrono::seconds(3), [&] {
                             return server.streams_with_data.contains(next_request_stream_id);
                         }),
                         "expected a write behind one to a peer-stopped request stream to reach the peer");
        }

        {
            // Likewise for a write that reaches picoquic after this side reset
            // the stream.
            std::uint64_t reset_request_stream_id = 0;
            ok &= expect(drain_client->open_stream(StreamDirection::kBidirectional, reset_request_stream_id).ok,
                         "expected locally reset WebTransport request stream open to succeed");
            ok &= expect(drain_client->write_stream(reset_request_stream_id, std::vector<std::uint8_t>{0x05}, false).ok,
                         "expected the first write on the locally reset request stream to succeed");
            {
                std::unique_lock<std::mutex> lock(server.mutex);
                ok &= expect(server.condition.wait_for(lock, std::chrono::seconds(3), [&] {
                                 return server.streams_with_data.contains(reset_request_stream_id);
                             }),
                             "expected the first write on the locally reset request stream to arrive");
            }
            ok &= expect(drain_client->reset_stream(reset_request_stream_id, 0x00).ok,
                         "expected the WebTransport request stream reset to succeed");
            {
                std::unique_lock<std::mutex> lock(server.mutex);
                ok &= expect(server.condition.wait_for(lock, std::chrono::seconds(3), [&] {
                                 return server.stream_reset_errors.contains(reset_request_stream_id);
                             }),
                             "expected the peer to see the WebTransport request stream reset");
            }
            ok &= expect(drain_client->write_stream(reset_request_stream_id, std::vector<std::uint8_t>{0x07}, false).ok,
                         "expected a write on the locally reset request stream to be accepted and dropped");

            std::uint64_t next_request_stream_id = 0;
            ok &= expect(drain_client->open_stream(StreamDirection::kBidirectional, next_request_stream_id).ok,
                         "expected the WebTransport request stream after the reset one to open");
            ok &= expect(drain_client->write_stream(next_request_stream_id, std::vector<std::uint8_t>{0x04}, false).ok,
                         "expected the WebTransport request stream write after the reset one to succeed");
            std::unique_lock<std::mutex> lock(server.mutex);
            ok &= expect(server.condition.wait_for(lock, std::chrono::seconds(3), [&] {
                             return server.streams_with_data.contains(next_request_stream_id);
                         }),
                         "expected a write behind one to a locally reset request stream to reach the peer");
        }

        constexpr std::size_t kPeerStopStressCount = 24;
        std::vector<std::uint64_t> peer_stop_stress_streams;
        peer_stop_stress_streams.reserve(kPeerStopStressCount);
        for (std::size_t index = 0; index < kPeerStopStressCount; ++index) {
            std::uint64_t stress_stream_id = 0;
            ok &= expect(drain_client->open_stream(
                             StreamDirection::kUnidirectional,
                             stress_stream_id).ok,
                         "expected WebTransport stress peer-stop stream open to succeed");
            peer_stop_stress_streams.push_back(stress_stream_id);
        }
        {
            std::lock_guard<std::mutex> lock(server.mutex);
            server.stop_sending_stream_ids.insert(
                peer_stop_stress_streams.begin(),
                peer_stop_stress_streams.end());
        }
        std::size_t acknowledged_peer_stops = 0;
        std::thread peer_stop_consumer([&] {
            std::vector<bool> consumed(peer_stop_stress_streams.size(), false);
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (acknowledged_peer_stops < peer_stop_stress_streams.size() &&
                   std::chrono::steady_clock::now() < deadline) {
                for (const std::uint64_t stopped_stream_id :
                     drain_client->media_stream_peer_stop_events()) {
                    const auto stopped_it = std::find(
                        peer_stop_stress_streams.begin(),
                        peer_stop_stress_streams.end(),
                        stopped_stream_id);
                    if (stopped_it != peer_stop_stress_streams.end()) {
                        const std::size_t index = static_cast<std::size_t>(
                            std::distance(peer_stop_stress_streams.begin(),
                                          stopped_it));
                        if (!consumed[index]) {
                            drain_client
                                ->acknowledge_media_stream_peer_stopped(
                                    stopped_stream_id);
                            consumed[index] = true;
                            ++acknowledged_peer_stops;
                        }
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
        for (std::size_t index = 0;
             index < peer_stop_stress_streams.size(); ++index) {
            const std::array<std::uint8_t, 1> payload = {
                static_cast<std::uint8_t>(index)};
            ok &= expect(drain_client->try_write_object(
                             peer_stop_stress_streams[index], payload, false, {})
                             .disposition == ObjectWriteDisposition::kAccepted,
                         "expected WebTransport stress peer-stop object admission");
        }
        peer_stop_consumer.join();
        ok &= expect(acknowledged_peer_stops == peer_stop_stress_streams.size() &&
                         drain_client->peer_stopped_media_stream_count_for_testing() == 0,
                     "expected concurrent WebTransport consumption to bound retained peer-stop state");
        constexpr std::size_t kExpiryStressCount = 24;
        for (std::size_t index = 0; index < kExpiryStressCount; ++index) {
            std::uint64_t stress_stream_id = 0;
            ok &= expect(drain_client->open_stream(
                             StreamDirection::kUnidirectional,
                             stress_stream_id).ok,
                         "expected WebTransport stress-expiry stream open to succeed");
            ObjectWriteOptions stress_options;
            stress_options.object_deadline =
                std::chrono::steady_clock::now() -
                std::chrono::milliseconds(1);
            const std::array<std::uint8_t, 1> payload = {
                static_cast<std::uint8_t>(index)};
            ok &= expect(drain_client->try_write_object(
                             stress_stream_id, payload, false,
                             stress_options).disposition ==
                             ObjectWriteDisposition::kAccepted,
                         "expected WebTransport stress-expiry object admission");
            const auto expiry_deadline =
                std::chrono::steady_clock::now() +
                std::chrono::seconds(1);
            while (std::chrono::steady_clock::now() < expiry_deadline &&
                   !drain_client->media_stream_expired(stress_stream_id)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            const auto expiry_events =
                drain_client->media_stream_expiry_events();
            ok &= expect(std::find(expiry_events.begin(),
                                   expiry_events.end(),
                                   stress_stream_id) != expiry_events.end(),
                         "expected WebTransport stress expiry to remain losslessly observable");
            drain_client->acknowledge_media_stream_expired(
                stress_stream_id);
        }
        ok &= expect(
            drain_client->timed_out_media_stream_count_for_testing() == 0,
            "expected repeated WebTransport expiry acknowledgement to keep retained state bounded");
        {
            std::lock_guard<std::mutex> lock(server.mutex);
            bytes_before_drain = server.stream_bytes_received;
        }

        std::uint64_t stream_id = 0;
        ok &= expect(drain_client->open_stream(StreamDirection::kUnidirectional, stream_id).ok,
                     "expected open_stream to succeed");
        const std::vector<std::uint8_t> payload(kPayloadBytes, 0xAB);
        const auto media_result = drain_client->try_write_object(stream_id, payload, true, {});
        ok &= expect(media_result.disposition == ObjectWriteDisposition::kAccepted,
                     "expected try_write_object with FIN to succeed");

        const auto drain_started = std::chrono::steady_clock::now();
        auto drain_close = std::async(std::launch::async, [drain_client] { return drain_client->close(0); });
        const bool drain_completed = drain_close.wait_for(std::chrono::seconds(15)) == std::future_status::ready;
        ok &= expect(drain_completed, "expected close() after a large FIN write to return within 15s");
        if (!drain_completed) {
            std::cerr << "close() is hung; leaking client and exiting\n";
            stop_server(server);
            std::_Exit(1);
        }
        const auto drain_elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now() - drain_started)
                                          .count();
        std::cerr << "drain close completed in " << drain_elapsed_ms << " ms\n";
        ok &= expect(drain_close.get().ok, "expected drain close() to succeed");
        delete drain_client;

        std::unique_lock<std::mutex> lock(server.mutex);
        server.condition.wait_for(lock, std::chrono::seconds(5), [&] {
            return server.stream_fins.contains(stream_id) &&
                   server.stream_bytes_received >= bytes_before_drain + kPayloadBytes;
        });
        std::cerr << "server received " << server.stream_bytes_received - bytes_before_drain
                  << " of " << kPayloadBytes
                  << " bytes, fin=" << (server.stream_fin_received ? "yes" : "no") << '\n';
        ok &= expect(server.stream_bytes_received == bytes_before_drain + kPayloadBytes,
                     "expected the server to receive every byte written before close()");
        ok &= expect(server.stream_fins.contains(stream_id),
                     "expected the server to receive the stream FIN before close()");
    }

    // Timer-wins uses a separate 10-byte client on the normally flowing
    // loopback connection. A one-byte probe lets h3zero establish the stream
    // context; the already-due final admission is then reset before provide
    // data, and a full-size replacement proves the queue was cleared.
    {
        WebTransportClient deadline_client(10);
        ok &= expect(deadline_client.configure(endpoint, tls).ok,
                     "expected timer-wins webtransport client configure to succeed");
        ok &= expect(deadline_client.connect().ok,
                     "expected timer-wins webtransport client connect to succeed");
        std::uint64_t timeout_stream_id = 0;
        ok &= expect(deadline_client.open_stream(StreamDirection::kUnidirectional,
                                                 timeout_stream_id).ok,
                     "expected timer-wins webtransport stream open to succeed");
        std::size_t bytes_before_timer_stream = 0;
        {
            std::lock_guard<std::mutex> lock(server.mutex);
            bytes_before_timer_stream = server.stream_bytes_received;
        }
        const std::vector<std::uint8_t> prefix_probe = {0xE1};
        ok &= expect(deadline_client.try_write_object(timeout_stream_id,
                                                      prefix_probe,
                                                      false,
                                                      {}).disposition == ObjectWriteDisposition::kAccepted,
                     "expected webtransport timer stream probe to be admitted");
        {
            std::unique_lock<std::mutex> lock(server.mutex);
            ok &= expect(server.condition.wait_for(lock, std::chrono::seconds(3), [&] {
                             return server.stream_bytes_received >=
                                    bytes_before_timer_stream + prefix_probe.size();
                         }),
                         "expected the server to establish the timer stream context");
        }
        ObjectWriteOptions timer_wins_options;
        timer_wins_options.subgroup_deadline =
            std::chrono::steady_clock::now() - std::chrono::milliseconds(1);
        const std::vector<std::uint8_t> timed_media(10, 0xE2);
        ok &= expect(deadline_client.try_write_object(timeout_stream_id,
                                                      timed_media,
                                                      true,
                                                      timer_wins_options).disposition ==
                         ObjectWriteDisposition::kAccepted,
                     "expected already-due webtransport subgroup to enter bounded admission");
        {
            std::unique_lock<std::mutex> lock(server.mutex);
            ok &= expect(server.condition.wait_for(lock, std::chrono::seconds(3), [&] {
                             return server.stream_reset_errors.contains(timeout_stream_id);
                         }),
                         "expected the webtransport subgroup timer to reset its stream");
            const auto reset = server.stream_reset_errors.find(timeout_stream_id);
            if (reset != server.stream_reset_errors.end()) {
                ok &= expect(reset->second == webtransport_code_to_http_code(0x02),
                             "expected webtransport timer-wins reset error 0x02");
            }
        }
        ok &= expect(deadline_client.media_stream_expired(timeout_stream_id),
                     "expected webtransport timer expiry to remain queryable by stream ID");
        const auto timeout_snapshot =
            deadline_client.media_stream_expiry_events();
        ok &= expect(std::find(timeout_snapshot.begin(),
                               timeout_snapshot.end(),
                               timeout_stream_id) != timeout_snapshot.end(),
                     "expected WebTransport timer expiry in the stable event snapshot");
        deadline_client.acknowledge_media_stream_expired(timeout_stream_id);
        ok &= expect(!deadline_client.media_stream_expired(timeout_stream_id) &&
                         deadline_client.timed_out_media_stream_count_for_testing() == 0,
                     "expected WebTransport expiry acknowledgement to release retained stream state");
        std::uint64_t replacement_stream_id = 0;
        ok &= expect(deadline_client.open_stream(StreamDirection::kUnidirectional,
                                                 replacement_stream_id).ok,
                     "expected replacement webtransport timer stream open to succeed");
        const std::vector<std::uint8_t> exact_budget(10, 0xE3);
        std::size_t bytes_before_replacement = 0;
        {
            std::lock_guard<std::mutex> lock(server.mutex);
            bytes_before_replacement = server.stream_bytes_received;
        }
        ok &= expect(deadline_client.try_write_object(replacement_stream_id,
                                                      exact_budget,
                                                      true,
                                                      {}).disposition == ObjectWriteDisposition::kAccepted,
                     "expected webtransport timeout reset to release the full admission budget");
        {
            std::unique_lock<std::mutex> lock(server.mutex);
            ok &= expect(server.condition.wait_for(lock, std::chrono::seconds(3), [&] {
                             return server.stream_bytes_received >=
                                    bytes_before_replacement + exact_budget.size();
                         }),
                         "expected replacement WebTransport object to drain before close-order test");
        }

        std::uint64_t close_expired_stream_id = 0;
        ok &= expect(deadline_client.open_stream(StreamDirection::kUnidirectional,
                                                 close_expired_stream_id).ok,
                     "expected activation-expiry WebTransport stream open to succeed");
        std::size_t bytes_before_close_expiry = 0;
        {
            std::lock_guard<std::mutex> lock(server.mutex);
            bytes_before_close_expiry = server.stream_bytes_received;
            server.stream_reset_errors.erase(close_expired_stream_id);
        }
        const std::vector<std::uint8_t> close_prefix = {0xE4};
        ok &= expect(deadline_client.try_write_object(close_expired_stream_id,
                                                      close_prefix,
                                                      false,
                                                      {}).disposition ==
                         ObjectWriteDisposition::kAccepted,
                     "expected WebTransport prefix before activation expiry");
        {
            std::unique_lock<std::mutex> lock(server.mutex);
            ok &= expect(server.condition.wait_for(lock, std::chrono::seconds(3), [&] {
                             return server.stream_bytes_received >=
                                    bytes_before_close_expiry + close_prefix.size();
                         }),
                         "expected WebTransport activation-expiry stream context");
        }
        ObjectWriteOptions close_expired_options;
        close_expired_options.object_deadline =
            std::chrono::steady_clock::now() - std::chrono::milliseconds(1);
        const std::vector<std::uint8_t> close_expired_payload(9, 0xE5);
        ok &= expect(deadline_client.try_write_object(close_expired_stream_id,
                                                      close_expired_payload,
                                                      false,
                                                      close_expired_options).disposition ==
                         ObjectWriteDisposition::kAccepted,
                     "expected already-expired WebTransport object to enter activation");
        deadline_client.note_delivery_timeout(std::chrono::milliseconds(1));
        ok &= expect(deadline_client.close(0).ok,
                     "expected timer-wins webtransport client close to succeed");
        {
            std::lock_guard<std::mutex> lock(server.mutex);
            const auto reset =
                server.stream_reset_errors.find(close_expired_stream_id);
            ok &= expect(reset != server.stream_reset_errors.end() &&
                             reset->second == webtransport_code_to_http_code(0x02),
                         "expected activation-time WebTransport expiry reset before connection close");
        }
    }

    {
        auto* reset_failure_client = new WebTransportClient();
        ok &= expect(reset_failure_client->configure(endpoint, tls).ok,
                     "expected reset-failure WebTransport client configure to succeed");
        ok &= expect(reset_failure_client->connect().ok,
                     "expected reset-failure WebTransport client connect to succeed");
        constexpr std::uint64_t kInvalidResetStreamId =
            std::numeric_limits<std::uint64_t>::max();
        ok &= expect(reset_failure_client->reset_stream(
                         kInvalidResetStreamId, 0x02).ok,
                     "expected invalid WebTransport reset to enter packet-loop processing");
        auto close_future = std::async(std::launch::async, [reset_failure_client] {
            return reset_failure_client->close(0);
        });
        const bool close_completed =
            close_future.wait_for(std::chrono::seconds(5)) ==
            std::future_status::ready;
        ok &= expect(close_completed,
                     "expected failed WebTransport reset processing to terminate without hanging close");
        if (!close_completed) {
            std::cerr << "reset-failure close is hung; leaking client and exiting\n";
            stop_server(server);
            std::_Exit(1);
        }
        static_cast<void>(close_future.get());
        ok &= expect(!reset_failure_client->connection_close_sent_for_testing(),
                     "expected WebTransport reset failure to prevent connection close overtaking the reset");
        delete reset_failure_client;
    }

    stop_server(server);

    // An idle publisher can wait indefinitely for media or subscriber demand.
    // The WebTransport transport must keep QUIC alive underneath that wait so
    // a later MOQT control/request write still succeeds.
    SilentServer idle_server;
    constexpr std::uint64_t kIdleTimeoutMs = 1000;
    ok &= expect(start_server(idle_server, false, kIdleTimeoutMs),
                 "expected idle-liveness webtransport server to start");
    if (!ok) {
        stop_server(idle_server);
        return 1;
    }
    EndpointConfig idle_endpoint = endpoint;
    idle_endpoint.port = idle_server.port;
    WebTransportClient idle_client;
    ok &= expect(idle_client.configure(idle_endpoint, tls).ok,
                 "expected idle-liveness client configure to succeed");
    ok &= expect(idle_client.connect().ok,
                 "expected idle-liveness client CONNECT to succeed");
    std::this_thread::sleep_for(
        std::chrono::milliseconds(2 * kIdleTimeoutMs + 500));
    std::uint64_t post_idle_request_stream_id = 0;
    ok &= expect(idle_client.open_stream(StreamDirection::kBidirectional,
                                         post_idle_request_stream_id).ok,
                 "expected WebTransport request stream after more than two idle timeouts");
    ok &= expect(idle_client.close(0).ok,
                 "expected idle-liveness client close to succeed");
    stop_server(idle_server);

    // Deterministic admission contract: zero peer credit keeps media queued,
    // while bidirectional request traffic remains independently writable.
    SilentServer capacity_server;
    ok &= expect(start_server(capacity_server, true),
                 "expected capacity-test webtransport server to start");
    if (!ok) {
        stop_server(capacity_server);
        return 1;
    }
    EndpointConfig capacity_endpoint = endpoint;
    capacity_endpoint.port = capacity_server.port;
    WebTransportClient capacity_client(10);
    ok &= expect(capacity_client.configure(capacity_endpoint, tls).ok,
                 "expected capacity client configure to succeed");
    ok &= expect(capacity_client.connect().ok,
                 "expected capacity client CONNECT to succeed");

    std::uint64_t media_stream_id = 0;
    ok &= expect(capacity_client.open_stream(StreamDirection::kUnidirectional,
                                             media_stream_id).ok,
                 "expected capacity media stream open to succeed");
    const std::vector<std::uint8_t> oversized_media(11, 0xC1);
    const std::vector<std::uint8_t> first_media(8, 0xC2);
    const std::vector<std::uint8_t> second_media(3, 0xC3);
    const auto admission_started = std::chrono::steady_clock::now();
    const auto oversized_result =
        capacity_client.try_write_object(media_stream_id, oversized_media, false, {});
    const auto first_result =
        capacity_client.try_write_object(media_stream_id, first_media, false, {});
    const auto second_result =
        capacity_client.try_write_object(media_stream_id, second_media, true, {});
    const auto admission_elapsed = std::chrono::steady_clock::now() - admission_started;
    ok &= expect(oversized_result.disposition == ObjectWriteDisposition::kFailed,
                 "expected oversized webtransport media to report a resource-limit failure");
    ok &= expect(!oversized_result.message.empty() &&
                     oversized_result.message.find("budget") != std::string::npos,
                 "expected oversized webtransport failure to explain the admission budget");
    ok &= expect(first_result.disposition == ObjectWriteDisposition::kAccepted,
                 "expected webtransport media within the 10-byte budget to be accepted");
    ok &= expect(second_result.disposition == ObjectWriteDisposition::kWouldBlock,
                 "expected combined webtransport media over the 10-byte budget to would-block");
    ok &= expect(admission_elapsed < std::chrono::seconds(1),
                 "expected full webtransport admission to return synchronously");

    std::uint64_t request_stream_id = 0;
    ok &= expect(capacity_client.open_stream(StreamDirection::kBidirectional,
                                             request_stream_id).ok,
                 "expected request stream open while webtransport media is full");
    const std::vector<std::uint8_t> request_bytes = {0x5A};
    ok &= expect(capacity_client.write_stream(request_stream_id, request_bytes, true).ok,
                 "expected reliable request write while webtransport media is full");
    {
        std::unique_lock<std::mutex> lock(capacity_server.mutex);
        ok &= expect(capacity_server.condition.wait_for(lock, std::chrono::seconds(5), [&] {
                         return capacity_server.request_stream_bytes_received >= request_bytes.size();
                     }),
                     "expected reliable request bytes while webtransport media is full");
    }

    ok &= expect(capacity_client.reset_stream(media_stream_id, 0).ok,
                 "expected webtransport media reset to succeed");
    std::uint64_t replacement_stream_id = 0;
    ok &= expect(capacity_client.open_stream(StreamDirection::kUnidirectional,
                                             replacement_stream_id).ok,
                 "expected replacement webtransport media stream open to succeed");
    const std::vector<std::uint8_t> exact_budget(10, 0xC4);
    ok &= expect(capacity_client.try_write_object(replacement_stream_id,
                                                  exact_budget,
                                                  true,
                                                  {}).disposition == ObjectWriteDisposition::kAccepted,
                 "expected webtransport reset to release the full admission budget");
    capacity_client.note_delivery_timeout(std::chrono::milliseconds(1));
    ok &= expect(capacity_client.close(0).ok,
                 "expected capacity client close to succeed");

    ok &= expect(capacity_client.configure(capacity_endpoint, tls).ok,
                 "expected webtransport reconfigure after close to succeed");
    ok &= expect(capacity_client.connect().ok,
                 "expected webtransport reconnect after close to succeed");
    std::uint64_t post_close_stream_id = 0;
    ok &= expect(capacity_client.open_stream(StreamDirection::kUnidirectional,
                                             post_close_stream_id).ok,
                 "expected post-close webtransport media stream open to succeed");
    ok &= expect(capacity_client.try_write_object(post_close_stream_id,
                                                  exact_budget,
                                                  true,
                                                  {}).disposition == ObjectWriteDisposition::kAccepted,
                 "expected webtransport close to clear the media admission budget");
    capacity_client.note_delivery_timeout(std::chrono::milliseconds(1));
    ok &= expect(capacity_client.close(0).ok,
                 "expected reconnected capacity client close to succeed");
    stop_server(capacity_server);

    {
        // A relay ending the MoQT session over WebTransport sends a
        // CLOSE_WEBTRANSPORT_SESSION capsule; a read must report its code and
        // reason instead of a generic close or timeout.
        SilentServer closing_server;
        closing_server.close_session_code = 0x18;
        closing_server.close_session_reason = "expired authorization token";
        ok &= expect(start_server(closing_server), "expected session-closing webtransport server to start");
        EndpointConfig closing_endpoint = endpoint;
        closing_endpoint.port = closing_server.port;
        WebTransportClient closing_client;
        ok &= expect(closing_client.configure(closing_endpoint, tls).ok,
                     "expected session-closing client configure to succeed");
        ok &= expect(closing_client.connect().ok, "expected session-closing client CONNECT to succeed");
        std::uint64_t request_stream_id = 0;
        ok &= expect(closing_client.open_stream(StreamDirection::kBidirectional, request_stream_id).ok,
                     "expected session-closing client request stream to open");
        const std::vector<std::uint8_t> setup_bytes(16, 0x20);
        ok &= expect(closing_client.write_stream(request_stream_id, setup_bytes, false).ok,
                     "expected session-closing client write to succeed");
        std::vector<std::uint8_t> response;
        bool response_fin = false;
        const auto read_status =
            closing_client.read_stream(request_stream_id, response, response_fin, std::chrono::seconds(5));
        ok &= expect(!read_status.ok, "expected the read to fail once the relay closed the session");
        ok &= expect(read_status.message.find("EXPIRED_AUTH_TOKEN (0x18)") != std::string::npos,
                     "expected the capsule's termination code in the read error, got: " + read_status.message);
        ok &= expect(read_status.message.find("\"expired authorization token\"") != std::string::npos,
                     "expected the capsule's reason in the read error, got: " + read_status.message);
        ok &= expect(closing_client.close(0).ok, "expected session-closing client close to succeed");
        stop_server(closing_server);
    }

    {
        // A relay that omits reset_stream_at gets no CONNECT unless the
        // operator opts out; with the opt-out, resets fall back to RESET_STREAM.
        SilentServer no_reset_at_server;
        no_reset_at_server.advertise_reset_stream_at = false;
        ok &= expect(start_server(no_reset_at_server),
                     "expected reset_stream_at-less webtransport server to start");
        EndpointConfig no_reset_at_endpoint = endpoint;
        no_reset_at_endpoint.port = no_reset_at_server.port;

        WebTransportClient strict_client;
        ok &= expect(strict_client.configure(no_reset_at_endpoint, tls).ok,
                     "expected strict client configure to succeed");
        const auto strict_connect = strict_client.connect();
        ok &= expect(!strict_connect.ok, "expected CONNECT to be withheld without reset_stream_at");
        ok &= expect(strict_connect.message.find("reset_stream_at") != std::string::npos,
                     "expected the failure to name reset_stream_at, got: " + strict_connect.message);
        static_cast<void>(strict_client.close(0));

        no_reset_at_endpoint.webtransport_allow_missing_reset_stream_at = true;
        WebTransportClient lenient_client;
        ok &= expect(lenient_client.configure(no_reset_at_endpoint, tls).ok,
                     "expected opted-out client configure to succeed");
        const auto lenient_connect = lenient_client.connect();
        ok &= expect(lenient_connect.ok,
                     "expected CONNECT with the reset_stream_at opt-out, got: " + lenient_connect.message);
        if (lenient_connect.ok) {
            std::uint64_t media_stream_id = 0;
            ok &= expect(lenient_client.open_stream(StreamDirection::kUnidirectional, media_stream_id).ok,
                         "expected opted-out client media stream to open");
            ok &= expect(lenient_client.write_stream(media_stream_id, std::vector<std::uint8_t>{0x04}, false).ok,
                         "expected opted-out client media write to succeed");
            // RESET_STREAM discards unsent data, so let the stream's header
            // arrive first; otherwise the server cannot tie the reset to the session.
            {
                std::unique_lock<std::mutex> lock(no_reset_at_server.mutex);
                ok &= expect(no_reset_at_server.condition.wait_for(lock, std::chrono::seconds(5), [&] {
                                 return no_reset_at_server.streams_with_data.contains(media_stream_id);
                             }),
                             "expected the opted-out client's media bytes to reach the server");
            }
            ok &= expect(lenient_client.reset_stream(media_stream_id, 0x02).ok,
                         "expected opted-out client reset to fall back to RESET_STREAM");
            {
                std::unique_lock<std::mutex> lock(no_reset_at_server.mutex);
                ok &= expect(no_reset_at_server.condition.wait_for(lock, std::chrono::seconds(5), [&] {
                                 return no_reset_at_server.stream_reset_errors.contains(media_stream_id);
                             }),
                             "expected the server to receive the opted-out client's RESET_STREAM");
                const auto reset = no_reset_at_server.stream_reset_errors.find(media_stream_id);
                ok &= expect(reset != no_reset_at_server.stream_reset_errors.end() && reset->second == webtransport_code_to_http_code(0x02),
                             "expected the RESET_STREAM to carry the WebTransport error code 0x02, remapped");
            }
        }
        ok &= expect(lenient_client.close(0).ok, "expected opted-out client close to succeed");
        stop_server(no_reset_at_server);
    }
    return ok ? 0 : 1;
}
