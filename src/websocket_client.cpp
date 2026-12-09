#include <discusy/websocket_client.hpp>

#include <boost/asio/cancel_after.hpp>
#include <boost/asio/ssl/stream.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <boost/url.hpp>

namespace discusy::ws {

namespace websocket = beast::websocket;

// Owns the stream and I/O buffers for a single connection attempt so in-flight
// async operations can never alias across reconnects or outlive their buffers.
struct websocket_client::connection_state {
    using stream_t = websocket::stream<net::ssl::stream<ctx::io_context::strand_tcp_stream_t>>;

    stream_t ws;
    beast::flat_buffer read_buffer{};
    message_t current_msg{};
    bool writing{false};

    connection_state(ctx::io_context::strand_t strand, net::ssl::context& ctx)
        : ws(std::move(strand), ctx) {}
};

void websocket_client::push_queue(boost::circular_buffer<message_t>& q, message_t&& msg, const std::size_t initial_cap) {
    if (q.full()) {
        const std::size_t cur = q.capacity();
        const std::size_t max_cap = q.max_size();
        if (cur == 0) {
            q.set_capacity(initial_cap);
        } else {
            const std::size_t next = (cur > max_cap / 2) ? max_cap : (cur * 2);
            if (next == cur) throw std::bad_alloc{};
            q.set_capacity(next);
        }
    }
    q.push_back(std::move(msg));
}

bool websocket_client::set_url(const std::string_view url_str) {
    const auto result = boost::urls::parse_uri(url_str);
    if (!result) return false;

    const auto& url = *result;

    if (url.scheme() != "wss") {
        return false;
    }

    const auto host_addr = url.host_address();
    if (host_addr.empty()) {
        return false;
    }

    std::string new_host{host_addr};
    std::string new_port = (url.has_port() && !url.port().empty()) ? std::string{url.port()} : std::string{"443"};

    std::string new_host_header{url.encoded_host()};
    if (new_port != "443") {
        new_host_header += ':';
        new_host_header += new_port;
    }

    std::string new_target{url.encoded_resource()};
    if (new_target.empty() || new_target.front() != '/') {
        new_target.insert(new_target.begin(), '/');
    }

    host_ = std::move(new_host);
    port_ = std::move(new_port);
    host_header_ = std::move(new_host_header);
    target_ = std::move(new_target);
    host_is_name_ = (url.host_type() == boost::urls::host_type::name);

    return true;
}

websocket_client::websocket_client(ctx::io_context::strand_t strand, net::ssl::context& ctx)
    : strand_{std::move(strand)},
      ctx_{ctx},
      resolver_{strand_},
      timer_{strand_} {}

websocket_client::~websocket_client() noexcept {
    try {
        stopped_ = true;
        hard_reset();
    } catch (...) {
        // destructors must not throw
        stopped_ = true;
    }
}

std::vector<std::string> websocket_client::extract_pending_payloads() {
    std::vector<std::string> evacuated;
    evacuated.reserve(ratelimited_pending_.size());
    for (auto& msg : ratelimited_pending_) {
        evacuated.emplace_back(std::move(msg.payload));
    }
    ratelimited_pending_.clear();
    priority_pending_.clear();
    return evacuated;
}

void websocket_client::stop() {
    stopped_ = true;
    hard_reset();
}

void websocket_client::disconnect() {
    if (stopped_) return;
    hard_reset();
    paused_ = true;
}

bool websocket_client::connect(const std::string_view url) {
    if (stopped_) return false;

    hard_reset();
    priority_pending_.clear();

    if (!set_url(url)) return false;

    closed_ = false;
    conn_ = std::make_shared<connection_state>(strand_, ctx_);

    do_resolve();
    return true;
}

void websocket_client::send_ratelimited(std::string&& payload, const bool binary) {
    if (stopped_) return;

    try {
        push_queue(ratelimited_pending_, message_t{std::move(payload), true, binary}, INITIAL_RATELIMITED_QUEUE_CAPACITY);
        drain();
    } catch ([[maybe_unused]] const std::bad_alloc& e) {
        DISCUSY_LOG(log::level::error, log::category::websocket, "send_ratelimited bad_alloc: {}", e.what());
    }
}

void websocket_client::send(std::string&& payload, const bool binary) {
    if (stopped_) return;

    try {
        push_queue(priority_pending_, message_t{std::move(payload), false, binary}, INITIAL_PRIORITY_QUEUE_CAPACITY);
        drain();
    } catch ([[maybe_unused]] const std::bad_alloc& e) {
        DISCUSY_LOG(log::level::error, log::category::websocket, "send bad_alloc: {}", e.what());
    }
}

void websocket_client::pause() {
    paused_ = true;
}

void websocket_client::resume() {
    if (stopped_) return;

    paused_ = false;
    drain();
}

void websocket_client::clear() {
    priority_pending_.clear();
    ratelimited_pending_.clear();
}

void websocket_client::close() {
    if (stopped_) return;

    close_requested_ = true;

    if (closed_) {
        notify_ready();
        return;
    }

    const bool was_open = open_;
    teardown_transport();
    notify_closed(was_open ? CLOSE_LOCAL : CLOSE_TRANSPORT);
}

void websocket_client::teardown_transport() {
    open_ = false;
    paused_ = true;
    ++timer_gen_;
    timer_active_ = false;

    timer_.cancel();
    resolver_.cancel();

    if (conn_) {
        beast::get_lowest_layer(conn_->ws).close();
        conn_.reset();
    }
}

void websocket_client::hard_reset() {
    ++connection_id_;

    open_ = false;
    closed_ = true;
    close_requested_ = false;
    ready_posted_ = false;
    ++timer_gen_;
    timer_active_ = false;

    timer_.cancel();
    resolver_.cancel();

    if (conn_) {
        beast::get_lowest_layer(conn_->ws).close();
        conn_.reset();
    }
}

void websocket_client::notify_closed(const std::uint16_t code) {
    if (stopped_ || closed_) return;

    closed_ = true;
    open_ = false;

    net::post(strand_, [weak_self = this->weak_from_this(), id = connection_id_, code] {
        const auto s = weak_self.lock();
        if (!s) return;

        auto& self = *s;
        if (self.stopped_ || (self.connection_id_ != id)) return;

        self.on_close_cb_(code);

        if (self.stopped_ || (self.connection_id_ != id)) return;

        if (self.close_requested_) self.notify_ready();
    });
}

void websocket_client::notify_ready() {
    if (stopped_ || !closed_ || !close_requested_ || ready_posted_) return;

    ready_posted_ = true;

    net::post(strand_, [weak_self = this->weak_from_this(), id = connection_id_] {
        const auto s = weak_self.lock();
        if (!s) return;

        auto& self = *s;
        if (self.stopped_ || (self.connection_id_ != id)) return;

        self.ready_posted_ = false;
        if (!self.closed_ || !self.close_requested_) return;

        self.close_requested_ = false;
        self.on_connect_ready_();
    });
}

void websocket_client::fail(const std::uint16_t code) {
    if (stopped_ || closed_) return;

    teardown_transport();
    notify_closed(code);
}

void websocket_client::start_rate_limit_timer() {
    const auto gen = ++timer_gen_;
    timer_active_ = true;
    timer_.expires_after(std::chrono::milliseconds{600});
    timer_.async_wait([weak_self = this->weak_from_this(), id = connection_id_, gen](const beast::error_code ec) {
        if (ec) return;
        const auto s = weak_self.lock();
        if (!s) return;

        auto& self = *s;
        if (self.stopped_ || self.closed_ || (self.connection_id_ != id) || (self.timer_gen_ != gen)) return;

        self.timer_active_ = false;
        self.drain();
    });
}

void websocket_client::do_resolve() {
    if (stopped_ || closed_ || !conn_) return;

    DISCUSY_LOG(log::level::debug, log::category::websocket, "Resolving {}:{}{}", host_, port_, target_);

    if (host_is_name_ && !SSL_set_tlsext_host_name(conn_->ws.next_layer().native_handle(), host_.c_str())) {
        const beast::error_code ec{static_cast<int>(::ERR_get_error()), net::error::get_ssl_category()};
        handle_error("SSL SNI Setup", ec);
        return;
    }

    boost::system::error_code verify_ec;
    conn_->ws.next_layer().set_verify_callback(net::ssl::host_name_verification(host_), verify_ec);
    if (verify_ec) {
        handle_error("SSL Verify Setup", verify_ec);
        return;
    }

    resolver_.async_resolve(host_, port_,
        boost::asio::cancel_after(std::chrono::seconds{31}, [weak_self = this->weak_from_this(), id = connection_id_](const beast::error_code ec, const tcp::resolver::results_type& results) {
            const auto s = weak_self.lock();
            if (!s) return;

            auto& self = *s;
            if (self.stopped_ || self.closed_ || (self.connection_id_ != id) || !self.conn_) return;

            if (ec) {
                self.handle_error("Resolve", ec);
                return;
            }
            self.do_connect(self.conn_, results);
        }));
}

void websocket_client::do_connect(std::shared_ptr<connection_state> conn, const tcp::resolver::results_type& results) {
    beast::get_lowest_layer(conn->ws).expires_after(std::chrono::seconds{30});

    beast::get_lowest_layer(conn->ws).async_connect(results,
        [weak_self = this->weak_from_this(), id = connection_id_, conn](const beast::error_code ec, const tcp::resolver::results_type::endpoint_type&) mutable {
            const auto s = weak_self.lock();
            if (!s) return;

            auto& self = *s;
            if (self.stopped_ || self.closed_ || (self.connection_id_ != id) || (self.conn_.get() != conn.get())) return;

            if (ec) {
                self.handle_error("Connect", ec);
                return;
            }

            boost::system::error_code opt_ec;
            auto& sock = beast::get_lowest_layer(conn->ws).socket();
            sock.set_option(tcp::no_delay(true), opt_ec);
            sock.set_option(boost::asio::socket_base::keep_alive(true), opt_ec);
            self.do_ssl_handshake(std::move(conn));
        });
}

void websocket_client::do_ssl_handshake(std::shared_ptr<connection_state> conn) {
    beast::get_lowest_layer(conn->ws).expires_after(std::chrono::seconds{30});

    conn->ws.next_layer().async_handshake(net::ssl::stream_base::client,
        [weak_self = this->weak_from_this(), id = connection_id_, conn](const beast::error_code ec) mutable {
            const auto s = weak_self.lock();
            if (!s) return;

            auto& self = *s;
            if (self.stopped_ || self.closed_ || (self.connection_id_ != id) || (self.conn_.get() != conn.get())) return;

            if (ec) {
                self.handle_error("SSL Handshake", ec);
                return;
            }
            self.do_ws_handshake(std::move(conn));
        });
}

void websocket_client::do_ws_handshake(std::shared_ptr<connection_state> conn) {
    beast::get_lowest_layer(conn->ws).expires_never();

    static constexpr websocket::stream_base::timeout options{
        .handshake_timeout = std::chrono::seconds{30},
        .idle_timeout = std::chrono::minutes{5},
        .keep_alive_pings = false,
    };

    conn->ws.set_option(options);
    conn->ws.auto_fragment(false);

    conn->ws.async_handshake(host_header_, target_,
        [weak_self = this->weak_from_this(), id = connection_id_, conn](const beast::error_code ec) mutable {
            const auto s = weak_self.lock();
            if (!s) return;

            auto& self = *s;
            if (self.stopped_ || self.closed_ || (self.connection_id_ != id) || (self.conn_.get() != conn.get())) return;

            if (ec) {
                self.handle_error("WebSocket Handshake", ec);
                return;
            }

            self.open_ = true;

            self.on_open_cb_();

            if (self.stopped_ || self.closed_ || !self.open_ || (self.connection_id_ != id) || (self.conn_.get() != conn.get())) return;

            self.do_read(std::move(conn));
            self.drain();
        });
}

void websocket_client::do_read(std::shared_ptr<connection_state> conn) {
    if (stopped_ || closed_ || !open_ || !conn || (conn_.get() != conn.get())) return;

    auto& ws = conn->ws;
    auto& read_buf = conn->read_buffer;
    ws.async_read(read_buf, [weak_self = this->weak_from_this(), id = connection_id_, conn = std::move(conn)](const beast::error_code ec, std::size_t) mutable {
        const auto s = weak_self.lock();
        if (!s) return;

        auto& self = *s;
        if (self.stopped_ || self.closed_ || (self.connection_id_ != id) || (self.conn_.get() != conn.get())) return;

        if (ec) {
            if (ec == websocket::error::closed) {
                const auto code = static_cast<std::uint16_t>(conn->ws.reason().code);
                self.fail(code != 0U ? code : CLOSE_TRANSPORT);
            } else {
                self.handle_error("Read Loop", ec);
            }
            return;
        }

        const auto data = conn->read_buffer.data();
        self.on_message_cb_(std::string_view{
            static_cast<char const*>(data.data()),
            data.size(),
        }, conn->ws.got_binary());

        if (self.stopped_ || self.closed_ || !self.open_ || (self.connection_id_ != id) || (self.conn_.get() != conn.get())) return;

        conn->read_buffer.clear();
        if (conn->read_buffer.capacity() > READ_BUFFER_SHRINK_THRESHOLD) {
            conn->read_buffer.shrink_to_fit();
        }
        self.do_read(std::move(conn));
    });
}

void websocket_client::drain() {
    if (stopped_ || closed_ || !open_ || !conn_ || conn_->writing) return;

    message_t next_msg;
    if (!priority_pending_.empty()) {
        next_msg = std::move(priority_pending_.front());
        priority_pending_.pop_front();
    } else if (!paused_ && !timer_active_ && !ratelimited_pending_.empty()) {
        next_msg = std::move(ratelimited_pending_.front());
        ratelimited_pending_.pop_front();
    } else {
        return;
    }

    auto conn = conn_;
    conn->writing = true;
    conn->current_msg = std::move(next_msg);

    conn->ws.binary(conn->current_msg.binary);
    auto& ws = conn->ws;
    const auto buf = net::buffer(conn->current_msg.payload);
    ws.async_write(buf,
        [weak_self = this->weak_from_this(), id = connection_id_, conn = std::move(conn)](const beast::error_code ec, std::size_t) {
            const auto s = weak_self.lock();
            if (!s) return;

            auto& self = *s;
            if (self.stopped_ || self.closed_ || (self.connection_id_ != id) || (self.conn_.get() != conn.get())) return;

            conn->writing = false;
            const bool was_rate_limited = conn->current_msg.rate_limited;
            conn->current_msg.payload.clear();
            if (conn->current_msg.payload.capacity() > WRITE_BUFFER_SHRINK_THRESHOLD) {
                conn->current_msg.payload.shrink_to_fit();
            }

            if (ec) {
                self.handle_error("Write", ec);
                return;
            }

            if (was_rate_limited) {
                self.start_rate_limit_timer();
            }
            self.drain();
        });
}

void websocket_client::handle_error([[maybe_unused]] const std::string_view context, [[maybe_unused]] const beast::error_code ec) {
    DISCUSY_LOG(log::level::warn, log::category::websocket, "Error ({}): {}", context, ec.message());
    fail(CLOSE_TRANSPORT);
}

} // namespace discusy::ws
