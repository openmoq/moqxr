// Loopback tests of QuicstClient against a quicst server in this process, over
// raw QUIC and over WebTransport.
//
// The server echoes bidirectional streams and records what every stream
// receives. A stream whose data begins with a command word makes it act:
//   "push!"  open a unidirectional stream to the client, send "pushed", FIN
//   "stop!"  send STOP_SENDING with code 5 on that stream
//   "reset!" reset the server's side of that stream with code 7
//   "hold!"  stop reading that stream, so that its flow control window fills
//   "close!" close the session with code 0x18 and the reason "token expired"

#include "openmoq/publisher/transport/quicst_client.h"

#include <quicst.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <map>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace openmoq::publisher::transport;
using namespace std::chrono_literals;

int failures = 0;

#define CHECK(condition, what)                                                            \
    do {                                                                                  \
        if (!(condition)) {                                                               \
            std::cerr << "FAIL " << __LINE__ << ": " << (what) << "\n";                   \
            ++failures;                                                                   \
        }                                                                                 \
    } while (false)

const std::string kCertDir = std::string(OPENMOQ_TEST_CERT_DIR);

struct ServerStream {
    std::string bytes;
    bool fin = false;
    bool acted = false;
};

class EchoServer {
public:
    explicit EchoServer(bool webtransport, std::uint64_t max_streams_uni = 0) : webtransport_(webtransport) {
        qs_config config;
        qs_config_default(&config);
        config.alpn = webtransport ? "h3" : "moqt-18";
        const std::string cert = kCertDir + "/rsa/cert.pem";
        const std::string key = kCertDir + "/rsa/key.pem";
        config.cert_path = cert.c_str();
        config.key_path = key.c_str();
        config.enable_webtransport = webtransport ? 1 : 0;
        config.initial_max_stream_data = 256 * 1024;
        if (max_streams_uni != 0) {
            config.max_streams_uni = max_streams_uni;
        }
        char error[256] = "";
        endpoint_ = qs_endpoint_new(&config, 1, error, sizeof error);
        if (endpoint_ == nullptr || qs_bind(endpoint_, "127.0.0.1:0") != 0) {
            std::cerr << "server setup failed: " << error << "\n";
            std::exit(1);
        }
        char address[64] = "";
        qs_local_addr(endpoint_, address, sizeof address);
        const std::string text = address;
        port_ = static_cast<std::uint16_t>(std::stoi(text.substr(text.rfind(':') + 1)));
        thread_ = std::thread([this] { run(); });
    }

    ~EchoServer() {
        stop_ = true;
        thread_.join();
        qs_endpoint_free(endpoint_);
    }

    std::uint16_t port() const { return port_; }

    ServerStream stream(std::uint64_t id) {
        std::lock_guard<std::mutex> lock(mutex_);
        return streams_[id];
    }

    std::uint64_t reset_code(std::uint64_t id) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = resets_.find(id);
        return it == resets_.end() ? ~0ULL : it->second;
    }

    std::uint64_t close_code() const { return close_code_; }

    // A paused server neither reads nor acknowledges.
    void pause(bool paused) { paused_ = paused; }

    std::size_t total_bytes() {
        std::lock_guard<std::mutex> lock(mutex_);
        std::size_t total = 0;
        for (const auto& [id, stream] : streams_) {
            total += stream.bytes.size();
        }
        return total;
    }

    std::string path() {
        std::lock_guard<std::mutex> lock(mutex_);
        return path_;
    }

    std::string offered() {
        std::lock_guard<std::mutex> lock(mutex_);
        return offered_;
    }

private:
    void write(std::uint64_t conn, std::uint64_t stream, const std::string& text) {
        static_cast<void>(qs_stream_write(endpoint_, conn, stream,
                                          reinterpret_cast<const std::uint8_t*>(text.data()), text.size()));
    }

    void read(std::uint64_t conn, std::uint64_t id) {
        std::uint8_t buffer[16384];
        for (;;) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (streams_[id].bytes.starts_with("hold!")) {
                    return;
                }
            }
            int fin = 0;
            const std::int64_t count = qs_stream_read(endpoint_, conn, id, buffer, sizeof buffer, &fin);
            if (count < 0 || (count == 0 && fin == 0)) {
                return;
            }
            const std::string chunk(reinterpret_cast<const char*>(buffer), static_cast<std::size_t>(count));
            const bool bidi = (id & 0x2) == 0;
            std::lock_guard<std::mutex> lock(mutex_);
            ServerStream& stream = streams_[id];
            stream.bytes += chunk;
            stream.fin = stream.fin || fin != 0;
            if (!stream.acted && stream.bytes.starts_with("push!")) {
                stream.acted = true;
                std::uint64_t pushed = 0;
                if (qs_stream_open(endpoint_, conn, 0, &pushed) == 0) {
                    write(conn, pushed, "pushed");
                    qs_stream_finish(endpoint_, conn, pushed);
                }
            } else if (!stream.acted && stream.bytes.starts_with("stop!")) {
                stream.acted = true;
                qs_stream_stop_sending(endpoint_, conn, id, 5);
            } else if (!stream.acted && stream.bytes.starts_with("reset!")) {
                stream.acted = true;
                qs_stream_reset(endpoint_, conn, id, 7);
            } else if (!stream.acted && stream.bytes.starts_with("close!")) {
                stream.acted = true;
                qs_conn_close(endpoint_, conn, 0x18, "token expired");
            } else if (bidi && !stream.acted) {
                write(conn, id, chunk);
                if (fin != 0) {
                    qs_stream_finish(endpoint_, conn, id);
                }
            }
            if (fin != 0) {
                return;
            }
        }
    }

    void run() {
        while (!stop_) {
            if (paused_) {
                std::this_thread::sleep_for(2ms);
                continue;
            }
            qs_poll(endpoint_, 5);
            qs_event event;
            while (qs_next_event(endpoint_, &event) == 1) {
                if (event.kind == QS_EV_WT_REQUEST) {
                    char text[256] = "";
                    qs_wt_get(endpoint_, event.conn, QS_WT_PATH, text, sizeof text);
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        path_ = text;
                    }
                    qs_wt_get(endpoint_, event.conn, QS_WT_OFFERED, text, sizeof text);
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        offered_ = text;
                    }
                    qs_wt_accept(endpoint_, event.conn, nullptr);
                } else if (event.kind == QS_EV_STREAM_READABLE) {
                    read(event.conn, event.stream);
                } else if (event.kind == QS_EV_STREAM_RESET) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    resets_[event.stream] = event.code;
                } else if (event.kind == QS_EV_CLOSED) {
                    close_code_ = event.code;
                }
            }
        }
    }

    bool webtransport_;
    qs_endpoint* endpoint_ = nullptr;
    std::uint16_t port_ = 0;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> paused_{false};
    std::atomic<std::uint64_t> close_code_{~0ULL};
    std::mutex mutex_;
    std::map<std::uint64_t, ServerStream> streams_;
    std::map<std::uint64_t, std::uint64_t> resets_;
    std::string path_;
    std::string offered_;
};

EndpointConfig endpoint_for(bool webtransport, std::uint16_t port) {
    EndpointConfig endpoint;
    endpoint.transport = webtransport ? TransportKind::kWebTransport : TransportKind::kRawQuic;
    endpoint.host = "127.0.0.1";
    endpoint.sni = "test.example.com";  // the name in tests/certs/rsa
    endpoint.port = port;
    endpoint.alpn = webtransport ? "h3" : "moqt-18";
    // As Publisher sets it: quoted, the structured-field form, for WebTransport.
    endpoint.application_protocol = webtransport ? "\"moqt-18\"" : "moqt-18";
    endpoint.path = "/moq";
    return endpoint;
}

TlsConfig trusting_test_ca() {
    TlsConfig tls;
    tls.ca_path = kCertDir + "/test-ca.crt";
    return tls;
}

std::span<const std::uint8_t> view(const std::string& text) {
    return {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()};
}

template <typename Predicate>
bool eventually(Predicate predicate) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(2ms);
    }
    return predicate();
}

// Reads `stream` until `size` bytes arrived, or until FIN when size is 0.
std::string read_all(QuicstClient& client, std::uint64_t stream, std::size_t size, bool& fin) {
    std::string all;
    fin = false;
    while (!fin && (size == 0 || all.size() < size)) {
        std::vector<std::uint8_t> bytes;
        if (!client.read_stream(stream, bytes, fin, 3000ms).ok) {
            break;
        }
        all.append(bytes.begin(), bytes.end());
    }
    return all;
}

void test_streams(bool webtransport) {
    EchoServer server(webtransport);
    QuicstClient client;
    CHECK(client.configure(endpoint_for(webtransport, server.port()), trusting_test_ca()).ok, "configure");
    const TransportStatus connected = client.connect();
    CHECK(connected.ok, "connect: " + connected.message);
    if (!connected.ok) {
        return;
    }
    CHECK(client.state() == ConnectionState::kConnected, "state after connect");
    CHECK(!client.connection_id().empty(), "connection id");
    CHECK(!webtransport || server.path() == "/moq", "CONNECT path: " + server.path());

    CHECK(!webtransport || server.offered() == "moqt-18", "offered protocol: " + server.offered());

    // A bidirectional stream, echoed, with FIN both ways.
    std::uint64_t control = 0;
    CHECK(client.open_stream(StreamDirection::kBidirectional, control).ok, "open bidi");
    CHECK(client.set_reliable_stream_priority(control, 0).ok, "priority");
    CHECK(client.write_stream(control, view("setup"), false).ok, "write");
    bool fin = false;
    CHECK(read_all(client, control, 5, fin) == "setup", "echo");
    CHECK(client.write_stream(control, view(" done"), true).ok, "write fin");
    CHECK(read_all(client, control, 0, fin) == " done" && fin, "echo with fin");

    // A stream the server opens.
    std::uint64_t trigger = 0;
    CHECK(client.open_stream(StreamDirection::kUnidirectional, trigger).ok, "open uni");
    CHECK(client.write_stream(trigger, view("push!"), true).ok, "write push");
    std::uint64_t pushed = 0;
    CHECK(client.accept_stream(StreamDirection::kUnidirectional, pushed, 3000ms).ok, "accept uni");
    CHECK(read_all(client, pushed, 0, fin) == "pushed" && fin, "pushed data");

    // Media objects arrive whole and in order, larger than any one write step.
    std::uint64_t media = 0;
    CHECK(client.open_stream(StreamDirection::kUnidirectional, media).ok, "open media");
    std::string expected;
    for (int object = 0; object < 8; ++object) {
        const std::string payload(200'000, static_cast<char>('a' + object));
        ObjectWriteOptions options;
        options.transport_priority = 128;
        const bool last = object == 7;
        const bool accepted = eventually([&] {
            return client.try_write_object(media, view(payload), last, options).disposition ==
                   ObjectWriteDisposition::kAccepted;
        });
        CHECK(accepted, "admit object");
        expected += payload;
    }
    CHECK(eventually([&] { return server.stream(media).fin; }), "media fin");
    CHECK(server.stream(media).bytes == expected, "media bytes");

    // A plain write queued behind objects on their stream stays behind them.
    std::uint64_t ordered = 0;
    CHECK(client.open_stream(StreamDirection::kUnidirectional, ordered).ok, "open ordered");
    const std::string object(1'000'000, 'm');
    CHECK(client.try_write_object(ordered, view(object), false, {}).disposition == ObjectWriteDisposition::kAccepted,
          "admit ordered");
    CHECK(client.write_stream(ordered, view("end"), true).ok, "write after object");
    CHECK(eventually([&] { return server.stream(ordered).fin; }), "ordered fin");
    CHECK(server.stream(ordered).bytes == object + "end",
          "object then write: " + std::to_string(server.stream(ordered).bytes.size()));

    // Our reset carries our code.
    std::uint64_t cancelled = 0;
    CHECK(client.open_stream(StreamDirection::kUnidirectional, cancelled).ok, "open for reset");
    CHECK(client.write_stream(cancelled, view("partial"), false).ok, "write before reset");
    CHECK(eventually([&] { return server.stream(cancelled).bytes == "partial"; }), "bytes before reset");
    CHECK(client.reset_stream(cancelled, 1).ok, "reset");
    CHECK(eventually([&] { return server.reset_code(cancelled) == 1; }), "reset code");

    // STOP_SENDING retires the media stream and reports the peer's code.
    std::uint64_t stopped = 0;
    CHECK(client.open_stream(StreamDirection::kUnidirectional, stopped).ok, "open for stop");
    CHECK(client.try_write_object(stopped, view("stop!"), false, {}).disposition ==
              ObjectWriteDisposition::kAccepted,
          "admit stop");
    CHECK(eventually([&] { return client.media_stream_peer_stopped(stopped); }), "peer stop seen");
    CHECK(client.media_stream_peer_stop_error(stopped) == std::optional<std::uint64_t>{5}, "stop code");
    CHECK(client.media_stream_peer_stop_events() == std::vector<std::uint64_t>{stopped}, "stop events");
    CHECK(client.try_write_object(stopped, view("more"), false, {}).disposition ==
              ObjectWriteDisposition::kFailed,
          "no admission after stop");
    client.acknowledge_media_stream_peer_stopped(stopped);
    CHECK(client.media_stream_peer_stop_events().empty(), "stop acknowledged");

    // The peer's reset code is reported.
    std::uint64_t reset_by_peer = 0;
    CHECK(client.open_stream(StreamDirection::kBidirectional, reset_by_peer).ok, "open for peer reset");
    CHECK(client.write_stream(reset_by_peer, view("reset!"), false).ok, "write reset");
    CHECK(eventually([&] {
              return client.stream_peer_reset_error(reset_by_peer) == std::optional<std::uint64_t>{7};
          }),
          "peer reset code");

    // An object whose deadline has passed is never sent: the stream is reset
    // with DELIVERY_TIMEOUT and reported once.
    std::uint64_t late = 0;
    CHECK(client.open_stream(StreamDirection::kUnidirectional, late).ok, "open late");
    ObjectWriteOptions expired;
    expired.object_deadline = std::chrono::steady_clock::now() - 1ms;
    CHECK(client.try_write_object(late, view("too late"), false, expired).disposition ==
              ObjectWriteDisposition::kAccepted,
          "admit late");
    CHECK(eventually([&] { return client.media_stream_expired(late); }), "expired");
    CHECK(eventually([&] { return server.reset_code(late) == 2; }), "delivery timeout code");
    CHECK(server.stream(late).bytes.empty(), "nothing of the late object sent");
    client.acknowledge_media_stream_expired(late);
    CHECK(client.media_stream_expiry_events().empty(), "expiry acknowledged");

    const std::optional<PathQuality> quality = client.path_quality();
    CHECK(quality.has_value() && quality->rtt_us > 0 && quality->cwin_bytes > 0, "path quality");

    // close() lets everything already written arrive first.
    std::uint64_t tail = 0;
    CHECK(client.open_stream(StreamDirection::kUnidirectional, tail).ok, "open tail");
    const std::string large(2'000'000, 't');
    CHECK(client.try_write_object(tail, view(large), true, {}).disposition == ObjectWriteDisposition::kAccepted,
          "admit tail");
    CHECK(client.close(0).ok, "close");
    CHECK(client.state() == ConnectionState::kClosed, "state after close");
    CHECK(eventually([&] { return server.stream(tail).bytes.size() == large.size(); }), "drained before close");
    CHECK(eventually([&] { return server.close_code() == 0; }), "server saw the close");
}

// A relay that stops reading must push back on the session however many
// streams it spreads the objects over, or delivery timeouts have nothing left
// to drop and memory grows without bound.
void test_backpressure(bool webtransport) {
    EchoServer server(webtransport);
    QuicstClient client;
    client.configure(endpoint_for(webtransport, server.port()), trusting_test_ca());
    CHECK(client.connect().ok, "connect");
    constexpr std::size_t kObject = 100'000;
    std::vector<std::uint64_t> streams(120);
    for (std::uint64_t& stream : streams) {
        CHECK(client.open_stream(StreamDirection::kUnidirectional, stream).ok, "open");
    }
    // The queue state that a session reads to keep FETCH responses from
    // filling the queue: empty at first, with the 4 MiB admission budget.
    const auto idle = client.media_queue_state();
    CHECK(idle.has_value() && idle->queued_bytes == 0 && idle->capacity == 4u * 1024 * 1024, "empty media queue");
    server.pause(true);
    const std::string payload(kObject, 'p');
    std::size_t accepted = 0;
    for (const std::uint64_t stream : streams) {
        const auto result = client.try_write_object(stream, view(payload), true, {});
        if (result.disposition != ObjectWriteDisposition::kAccepted) {
            CHECK(result.disposition == ObjectWriteDisposition::kWouldBlock, "would block: " + result.message);
            break;
        }
        ++accepted;
        std::this_thread::sleep_for(3ms);
    }
    // The 4 MiB admission budget, plus what may be on its way.
    CHECK(accepted * kObject < 7'000'000, "admitted while the relay is stalled: " + std::to_string(accepted));
    const auto stalled = client.media_queue_state();
    CHECK(stalled.has_value() && stalled->queued_bytes > 0 && stalled->queued_bytes <= stalled->capacity,
          "media queue filled while the relay is stalled");
    server.pause(false);
    CHECK(eventually([&] { return server.total_bytes() == accepted * kObject; }), "all admitted data arrives");
    CHECK(eventually([&] { return client.media_queue_state()->queued_bytes == 0; }), "media queue drained");
    CHECK(client.close(0).ok, "close");
}

// A stream the relay stops reading must not hold up the other streams.
void test_stalled_stream(bool webtransport) {
    EchoServer server(webtransport);
    QuicstClient client;
    client.configure(endpoint_for(webtransport, server.port()), trusting_test_ca());
    CHECK(client.connect().ok, "connect");
    std::uint64_t held = 0;
    std::uint64_t other = 0;
    CHECK(client.open_stream(StreamDirection::kUnidirectional, held).ok, "open held");
    CHECK(client.open_stream(StreamDirection::kUnidirectional, other).ok, "open other");
    ObjectWriteOptions urgent;
    urgent.transport_priority = 100;
    ObjectWriteOptions later;
    later.transport_priority = 200;
    const std::string stuck = "hold!" + std::string(2'000'000, 'h');
    CHECK(client.try_write_object(held, view(stuck), false, urgent).disposition == ObjectWriteDisposition::kAccepted,
          "admit held");
    std::this_thread::sleep_for(200ms);
    CHECK(client.try_write_object(other, view(std::string(1000, 'o')), true, later).disposition ==
              ObjectWriteDisposition::kAccepted,
          "admit other");
    CHECK(eventually([&] { return server.stream(other).fin; }), "a less urgent stream still gets through");
    client.note_delivery_timeout(200ms);
    CHECK(client.close(0).ok, "close");
}

// At the relay's stream limit, opening does not block or fail: the stream's
// data goes out once the relay allows it, as with picoquic.
void test_stream_limit(bool webtransport) {
    // HTTP/3 takes three unidirectional streams of its own.
    EchoServer server(webtransport, webtransport ? 7 : 4);
    QuicstClient client;
    client.configure(endpoint_for(webtransport, server.port()), trusting_test_ca());
    CHECK(client.connect().ok, "connect");
    std::vector<std::uint64_t> streams(10);
    for (std::size_t index = 0; index < streams.size(); ++index) {
        const auto started = std::chrono::steady_clock::now();
        const TransportStatus opened = client.open_stream(StreamDirection::kUnidirectional, streams[index]);
        CHECK(opened.ok, "open past the limit: " + opened.message);
        CHECK(std::chrono::steady_clock::now() - started < 1s, "open must not block");
        if (!opened.ok) {
            return;
        }
        const std::string data = "stream " + std::to_string(index);
        if (index % 2 == 0) {
            CHECK(client.write_stream(streams[index], view(data), false).ok, "write");
        } else {
            CHECK(client.try_write_object(streams[index], view(data), false, {}).disposition ==
                      ObjectWriteDisposition::kAccepted,
                  "admit");
        }
    }
    // A bidirectional stream is not held up behind the waiting ones.
    std::uint64_t control = 0;
    CHECK(client.open_stream(StreamDirection::kBidirectional, control).ok, "open bidi at the uni limit");
    CHECK(client.write_stream(control, view("still here"), false).ok, "write bidi");
    bool fin = false;
    CHECK(read_all(client, control, 10, fin) == "still here", "bidi echo");
    for (const std::uint64_t stream : streams) {
        CHECK(client.write_stream(stream, {}, true).ok, "finish");
    }
    for (std::size_t index = 0; index < streams.size(); ++index) {
        CHECK(eventually([&] { return server.stream(streams[index]).fin; }),
              "stream " + std::to_string(index) + " arrives");
        CHECK(server.stream(streams[index]).bytes == "stream " + std::to_string(index), "under its own id");
    }
    CHECK(client.close(0).ok, "close");
}

// close() releases a waiting read at once, not when the drain ends.
void test_close_wakes_readers(bool webtransport) {
    EchoServer server(webtransport);
    QuicstClient client;
    client.configure(endpoint_for(webtransport, server.port()), trusting_test_ca());
    CHECK(client.connect().ok, "connect");
    std::uint64_t control = 0;
    CHECK(client.open_stream(StreamDirection::kBidirectional, control).ok, "open");
    server.pause(true);
    std::this_thread::sleep_for(50ms);  // past any poll the server was in
    CHECK(client.write_stream(control, view("unacknowledged"), false).ok, "write");
    client.note_delivery_timeout(3000ms);
    std::chrono::steady_clock::time_point returned{};
    std::thread reader([&] {
        std::vector<std::uint8_t> bytes;
        bool fin = false;
        static_cast<void>(client.read_stream(control, bytes, fin, 20000ms));
        returned = std::chrono::steady_clock::now();
    });
    std::this_thread::sleep_for(100ms);
    const auto closing = std::chrono::steady_clock::now();
    CHECK(client.close(0).ok, "close");
    reader.join();
    CHECK(returned - closing < 1s, "read released by close");
}

void test_peer_close(bool webtransport) {
    EchoServer server(webtransport);
    QuicstClient client;
    client.configure(endpoint_for(webtransport, server.port()), trusting_test_ca());
    CHECK(client.connect().ok, "connect");
    std::uint64_t control = 0;
    CHECK(client.open_stream(StreamDirection::kBidirectional, control).ok, "open");
    CHECK(client.write_stream(control, view("close!"), false).ok, "write close");
    std::vector<std::uint8_t> bytes;
    bool fin = false;
    const TransportStatus status = client.read_stream(control, bytes, fin, 3000ms);
    CHECK(!status.ok, "read fails once the relay closes");
    CHECK(status.message.find("EXPIRED_AUTH_TOKEN") != std::string::npos, "names the code: " + status.message);
    CHECK(status.message.find("token expired") != std::string::npos, "keeps the reason: " + status.message);
    CHECK(client.state() == ConnectionState::kFailed, "state after peer close");
}

void test_certificate_failure(bool webtransport) {
    EchoServer server(webtransport);
    QuicstClient client;
    EndpointConfig endpoint = endpoint_for(webtransport, server.port());
    endpoint.sni = "wrong.example";
    client.configure(endpoint, trusting_test_ca());
    const TransportStatus status = client.connect();
    CHECK(!status.ok, "connect must fail on a host name mismatch");
    CHECK(status.failure_kind == FailureKind::kEndpointPermanent, "permanent: " + status.message);
    CHECK(client.state() == ConnectionState::kFailed, "state");

    TlsConfig insecure;
    insecure.insecure_skip_verify = true;
    client.configure(endpoint, insecure);
    const TransportStatus skipped = client.connect();
    CHECK(skipped.ok, "insecure connect: " + skipped.message);
}

void test_configuration_errors() {
    QuicstClient client;
    CHECK(!client.connect().ok, "connect before configure");
    EndpointConfig endpoint = endpoint_for(false, 9);
    endpoint.congestion_control = "prague";
    client.configure(endpoint, trusting_test_ca());
    const TransportStatus status = client.connect();
    CHECK(!status.ok && status.message.find("prague") != std::string::npos,
          "names the unsupported controller: " + status.message);
}

}  // namespace

int main() {
    for (const bool webtransport : {false, true}) {
        std::cerr << (webtransport ? "== webtransport\n" : "== raw\n");
        test_streams(webtransport);
        test_backpressure(webtransport);
        test_stalled_stream(webtransport);
        test_stream_limit(webtransport);
        test_close_wakes_readers(webtransport);
        test_peer_close(webtransport);
        test_certificate_failure(webtransport);
    }
    test_configuration_errors();
    if (failures != 0) {
        std::cerr << failures << " check(s) failed\n";
        return 1;
    }
    std::cerr << "all quicst client checks passed\n";
    return 0;
}
