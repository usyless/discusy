#include <discusy/http_client.hpp>

namespace discusy {

namespace http {

std::string generate_route_key(const http::method m, std::string_view path) {
    static constexpr std::string_view rest_base{urls::REST_BASE};
    if (!path.starts_with(rest_base)) {
        return {};
    }

    path.remove_prefix(rest_base.size());
    if (!path.empty() && path.front() != '/' && path.front() != '?' && path.front() != '#') {
        return {};
    }

    if (const auto q_or_f = path.find_first_of("?#"); q_or_f != std::string_view::npos) {
        path = path.substr(0, q_or_f);
    }

    if (!path.empty() && path.front() == '/') {
        path.remove_prefix(1);
    }

    boost::container::small_vector<std::string_view, 16> segments;
    ulp::str::split_by_for_each(path, '/', [&](const std::string_view part) {
        if (!part.empty()) {
            segments.emplace_back(part);
        }
    });

    const auto method_name = boost::beast::http::to_string(m);
    std::string route_key;
    route_key.reserve(method_name.size() + 1 + path.size());
    route_key.append(method_name.data(), method_name.size());

    for (std::size_t i = 0; i < segments.size(); ++i) {
        route_key += '/';

        // If the segment is a numeric ID, keep major resource parameters
        if (is_snowflake(segments[i])) {
            bool keep_id = false;
            if (i > 0) {
                const auto prev = segments[i - 1];
                if (prev == "guilds" || prev == "channels" || prev == "webhooks") {
                    keep_id = true;
                }
            }
            // Path structure: /webhooks/{webhook_id}/{webhook_token}
            if (!keep_id && i > 1 && segments[i - 2] == "webhooks") {
                keep_id = true;
            }

            if (keep_id) {
                route_key += segments[i];
            } else {
                route_key += ":id";
            }
        } else {
            route_key += segments[i];
        }
    }

    DISCUSY_LOG(log::level::trace, log::category::http, "Route key {} for path {}", route_key, path);

    return route_key;
}

std::optional<parsed_url> parse_http_url(const boost::urls::url_view_base& uv) {
    const auto scheme_id = uv.scheme_id();
    if (scheme_id != boost::urls::scheme::http && scheme_id != boost::urls::scheme::https) {
        return std::nullopt;
    }

    const bool is_ssl = (scheme_id == boost::urls::scheme::https);
    const auto host_addr = uv.host_address();
    if (host_addr.empty()) {
        return std::nullopt;
    }

    const bool host_is_name = (uv.host_type() == boost::urls::host_type::name);

    std::string port;
    if (uv.has_port() && !uv.port().empty()) {
        if (uv.port_number() == 0) {
            return std::nullopt;
        }
        port.assign(uv.port());
    } else {
        port = is_ssl ? "443" : "80";
    }

    std::string host{host_addr};
    if (host_is_name) {
        ulp::str::to_lowercase_inplace(host);
    }

    std::string host_header{uv.encoded_host()};
    if (host_is_name) {
        ulp::str::to_lowercase_inplace(host_header);
    }
    const std::string_view default_port = is_ssl ? "443" : "80";
    if (port != default_port) {
        host_header += ':';
        host_header += port;
    }

    // RFC 9110 / 9112: request-target is path + optional query (never fragment) and starts with '/'.
    std::string target{uv.encoded_target()};
    if (target.empty() || target.front() != '/') {
        target.insert(target.begin(), '/');
    }

    return parsed_url{
        .is_ssl = is_ssl,
        .host_is_name = host_is_name,
        .host = std::move(host),
        .host_header = std::move(host_header),
        .port = std::move(port),
        .target = std::move(target),
    };
}

std::optional<parsed_url> parse_http_url(const std::string_view url_str) {
    const auto parsed = boost::urls::parse_uri(url_str);
    if (!parsed) {
        return std::nullopt;
    }
    return parse_http_url(*parsed);
}

} // namespace http

http_client_base::http_client_base(boost::asio::ssl::context& ssl_ctx, ctx::io_context& ctx)
    : ssl_ctx_{ssl_ctx}, io_ctx_{ctx} {}

http_client_base::~http_client_base() noexcept {
    try {
        stop();
    } catch (...) { // NOLINT(bugprone-empty-catch)
    }
}

void http_client_base::evict_idle_connections() {
    const auto now = std::chrono::steady_clock::now();

    pooled_conn_list connections_to_close;
    connection_pool_.erase_if([&](auto& item) {
        auto& connections = item.second;
        for (auto it = connections.begin(); it != connections.end();) {
            if (!it->stream || (now - it->last_used) > max_idle_time_) {
                if (it->stream) connections_to_close.emplace_back(std::move(*it));
                it = connections.erase(it);
            } else {
                ++it;
            }
        }
        return connections.empty();
    });

    for (const auto& conn : connections_to_close) {
        http::get_lowest_layer(*conn.stream).close();
    }
}

void http_client_base::cancel_eviction_timer() {
    std::shared_ptr<eviction_state> old_state;
    {
        const std::scoped_lock lock{eviction_mtx_};
        old_state = std::move(eviction_state_);
    }
    if (old_state) {
        old_state->active.store(false, std::memory_order_release);
        const auto strand = old_state->strand;
        boost::asio::dispatch(strand, [st = std::move(old_state)] mutable {
            st->timer.cancel();
        });
    }
}

std::optional<http::pooled_connection> http_client_base::checkout_connection(const std::string_view host, const std::string_view port, const bool is_ssl) {
    const auto now = std::chrono::steady_clock::now();
    std::optional<http::pooled_connection> conn;
    pooled_conn_list expired;

    connection_pool_.visit(std::tuple{host, port, is_ssl}, [&](auto& entry) {
        auto& connections = entry.second;
        while (!connections.empty()) {
            auto candidate = std::move(connections.back());
            connections.pop_back();
            if (!candidate.stream) continue;
            if ((now - candidate.last_used) > max_idle_time_ ||
                !http::get_lowest_layer(*candidate.stream).socket().is_open()) {
                expired.emplace_back(std::move(candidate));
                continue;
            }
            conn.emplace(std::move(candidate));
            break;
        }
    });

    for (const auto& dead : expired) {
        http::get_lowest_layer(*dead.stream).close();
    }
    return conn;
}

bool http_client_base::checkin_connection(const std::string_view host, const std::string_view port, const bool is_ssl, http::pooled_connection& conn) {
    const auto limit = max_pool_size_.load(std::memory_order_relaxed);
    if (limit == 0 || !conn.stream || conn.buffer.size() != 0) return false;

    auto& lowest = http::get_lowest_layer(*conn.stream);
    if (!lowest.socket().is_open()) return false;

    if (conn.buffer.capacity() > POOL_BUFFER_SHRINK_THRESHOLD) {
        conn.buffer = boost::beast::flat_buffer{};
    }

    lowest.expires_never();
    conn.last_used = std::chrono::steady_clock::now();

    bool inserted = false;
    const auto try_push = [&](auto& entry) {
        if (entry.second.size() < limit) {
            entry.second.emplace_back(std::move(conn));
            inserted = true;
        }
    };

    if (connection_pool_.visit(std::tuple{host, port, is_ssl}, try_push) == 0UZ) {
        connection_pool_.try_emplace_and_visit(
            http::pool_endpoint_key{.host = std::string{host}, .port = std::string{port}, .is_ssl = is_ssl},
            try_push,
            try_push
        );
    }

    return inserted;
}

bool http_client_base::checkin_connection(const std::string_view host, const std::string_view port, const bool is_ssl, http::pooled_connection&& conn) {
    auto local_conn = std::move(conn);
    return checkin_connection(host, port, is_ssl, local_conn);
}

void http_client_base::start() {
    cancel_eviction_timer();
    connection_pool_.clear();

    auto st = std::make_shared<eviction_state>(io_ctx_.make_strand());
    st->active.store(true, std::memory_order_release);
    {
        const std::scoped_lock lock{eviction_mtx_};
        eviction_state_ = st;
    }

    const auto strand = st->strand;
    boost::asio::dispatch(strand, [this, st = std::move(st)] mutable {
        if (!st->active.load(std::memory_order_acquire)) return;

        auto& timer = st->timer;
        timer.expires_after(eviction_timeout_);
        timer.async_wait([this, st = std::move(st)](this auto&& self, const boost::system::error_code& ec) -> void {
            if (ec || !st->active.load(std::memory_order_acquire)) return;

            this->evict_idle_connections();
            if (!st->active.load(std::memory_order_acquire)) return;

            st->timer.expires_after(eviction_timeout_);
            st->timer.async_wait(std::forward<decltype(self)>(self));
        });
    });
}

void http_client_base::stop() {
    cancel_eviction_timer();
    connection_pool_.clear();
}

struct http_client_callback::request_state {
    using io_alloc_t = boost::asio::recycling_allocator<void>;

    completion_base* completion_{nullptr};
    http_client_callback* self;
    std::weak_ptr<active_requests_map> active_requests_;
    http::method current_method;
    bool is_api{false};
    std::string url;

    std::string body;
    headers req_headers;
    http::options opts;
    std::atomic<bool> completed{false};

    boost::asio::cancellation_type cancelled_type{boost::asio::cancellation_type::none};
    boost::asio::cancellation_signal child_signal;

    ctx::io_context::strand_t strand_;
    std::mutex strand_mtx_;

    std::string route_key;
    std::string host;
    std::string host_header;
    std::string port;
    std::string target;
    bool is_ssl{true};
    bool host_is_name{true};

    std::unique_ptr<http::stream_t> stream;
    boost::beast::flat_buffer buffer;
    bool is_reused{false};
    bool skip_pool{false};

    ctx::io_context::strand_tcp_resolver_t resolver;
    ctx::io_context::strand_timer_t timer;

    std::optional<boost::beast::http::request<boost::beast::http::string_body>> req;
    std::optional<boost::beast::http::response_parser<boost::beast::http::string_body>> parser;

    std::size_t redirect_count{0};
    http::cookies accumulated_cookies;

    io_alloc_t allocator{};

    request_state(
        completion_base* comp,
        http_client_callback* s,
        const bool api,
        const http::method m,
        std::string u,
        http::parsed_url parsed,
        std::string b,
        headers hdrs,
        http::options o
    )
        : completion_{comp},
          self{s},
          active_requests_{s->active_requests_},
          current_method{m},
          is_api{api},
          url{std::move(u)},
          body{std::move(b)},
          req_headers{std::move(hdrs)},
          opts{std::move(o)},
          strand_{s->io_ctx_.make_strand()},
          host{std::move(parsed.host)},
          host_header{std::move(parsed.host_header)},
          port{std::move(parsed.port)},
          target{std::move(parsed.target)},
          is_ssl{parsed.is_ssl},
          host_is_name{parsed.host_is_name},
          resolver{strand_},
          timer{strand_} {}

    void untrack() noexcept {
        if (const auto m = active_requests_.lock()) {
            m->erase(this);
        }
    }

    ~request_state() noexcept {
        untrack();
        if (completion_ != nullptr) {
            completion_->destroy();
            completion_ = nullptr;
        }
    }

    request_state(const request_state&) = delete;
    request_state& operator=(const request_state&) = delete;
    request_state(request_state&&) = delete;
    request_state& operator=(request_state&&) = delete;

    [[nodiscard]] bool is_cancelled() const noexcept {
        return cancelled_type != boost::asio::cancellation_type::none;
    }

    void handle_cancel(std::shared_ptr<request_state> self_ptr, const boost::asio::cancellation_type type) {
        if (type == boost::asio::cancellation_type::none) return;
        if (completed.load(std::memory_order_acquire)) return;

        // Hold strand_mtx_ across post() so cancel ordering against strand handoff
        // in step_acquire_connection() is strictly FIFO and race-free.
        const std::scoped_lock lock{strand_mtx_};
        boost::asio::post(strand_, [self_ptr = std::move(self_ptr), type] {
            if (self_ptr->completed.load(std::memory_order_acquire)) return;
            self_ptr->cancelled_type = self_ptr->cancelled_type | type;
            self_ptr->child_signal.emit(type);
        });
    }

    void close_stream_immediately() noexcept {
        if (stream) {
            http::get_lowest_layer(*stream).close();
            stream.reset();
        }
    }

    void finish(std::shared_ptr<request_state> self_ptr, const boost::system::error_code ec, http::response res = {}) {
        if (completed.exchange(true, std::memory_order_acq_rel)) return;

        untrack();

        // Ensure stream is closed/destroyed on its own strand before completing on handler's executor.
        close_stream_immediately();

        auto* comp = std::exchange(completion_, nullptr);
        self_ptr.reset();
        if (comp != nullptr) {
            comp->complete_and_destroy(ec, std::move(res));
        }
    }

    void operation_cancelled(std::shared_ptr<request_state> self_ptr) {
        close_stream_immediately();
        finish(std::move(self_ptr), boost::asio::error::operation_aborted);
    }

    void init(std::shared_ptr<request_state> self_ptr) const {
        const auto alloc = allocator;
        const auto strand = strand_;
        boost::asio::post(strand, boost::asio::bind_allocator(alloc, [self_ptr = std::move(self_ptr)] mutable {
            auto* ptr = self_ptr.get();
            ptr->start(std::move(self_ptr));
        }));
    }

    void start(std::shared_ptr<request_state> self_ptr) {
        DISCUSY_LOG(log::level::trace, log::category::http, "Making request to {} with body {} and headers {}", url, body, req_headers);

        if (is_cancelled()) { operation_cancelled(std::move(self_ptr)); return; }

        if (is_api) {
            route_key = http::generate_route_key(current_method, url);

            if (!route_key.empty()) {
                const auto delay = self->rate_limiter_.get_delay(route_key);
                if (delay.count() > 0) {
                    timer.expires_after(delay);
                    timer.async_wait(
                        boost::asio::bind_cancellation_slot(
                            child_signal.slot(),
                            boost::asio::bind_allocator(
                                allocator,
                                [self_ptr = std::move(self_ptr)](const boost::system::error_code& ec) mutable {
                                    auto* ptr = self_ptr.get();
                                    if (ec) {
                                        if (ptr->is_cancelled() || ec == boost::asio::error::operation_aborted) {
                                            ptr->operation_cancelled(std::move(self_ptr));
                                            return;
                                        }
                                        ptr->finish(std::move(self_ptr), ec);
                                        return;
                                    }
                                    ptr->step_loop_start(std::move(self_ptr));
                                }
                            )
                        )
                    );
                    return;
                }
            }
        }

        step_loop_start(std::move(self_ptr));
    }

    template <typename F>
    requires (std::invocable<F&&, std::shared_ptr<request_state>&&>)
    void close_connection_then(std::shared_ptr<request_state> self_ptr, F&& then) {
        if (stream) {
            if (auto* ssl_str_ptr = std::get_if<http::ssl_stream_t>(stream.get())) {
                const auto shutdown_timeout = std::min(opts.request_timeout, ssl_shutdown_timeout_);
                boost::beast::get_lowest_layer(*ssl_str_ptr).expires_after(shutdown_timeout);
                ssl_str_ptr->async_shutdown(
                    boost::asio::bind_cancellation_slot(
                        child_signal.slot(),
                        boost::asio::bind_allocator(
                            allocator,
                            [self_ptr = std::move(self_ptr), then = std::forward<F>(then)](const boost::system::error_code&) mutable {
                                auto* ptr = self_ptr.get();
                                ptr->close_stream_immediately();
                                std::invoke(std::move(then), std::move(self_ptr));
                            }
                        )
                    )
                );
                return;
            }

            close_stream_immediately();
        }

        std::invoke(std::forward<F>(then), std::move(self_ptr));
    }

    void step_loop_start(std::shared_ptr<request_state> self_ptr) {
        if (is_cancelled()) { operation_cancelled(std::move(self_ptr)); return; }

        close_stream_immediately();
        step_acquire_connection(std::move(self_ptr));
    }

    void step_acquire_connection(std::shared_ptr<request_state> self_ptr) {
        if (is_cancelled()) { operation_cancelled(std::move(self_ptr)); return; }

        if (!skip_pool) {
            if (auto conn = self->checkout_connection(host, port, is_ssl)) {
                DISCUSY_LOG(log::level::trace, log::category::http, "Re-using connection for request: {}", url);

                buffer = std::move(conn->buffer);
                is_reused = true;
                stream = std::move(conn->stream);

                auto new_strand = http::get_stream_executor(*stream);
                if (new_strand == strand_) {
                    step_write_request(std::move(self_ptr));
                    return;
                }

                // Rebind resolver and timer onto the pooled stream's strand so all I/O
                // and cancellation operations on this request remain serialized on one strand.
                resolver = ctx::io_context::strand_tcp_resolver_t{new_strand};
                timer = ctx::io_context::strand_timer_t{new_strand};

                const auto alloc = allocator;
                {
                    const std::scoped_lock lock{strand_mtx_};
                    const auto old_strand = std::exchange(strand_, new_strand);

                    // Posted inside strand_mtx_ so any cancel posted before the swap runs
                    // on old_strand prior to this handoff, and any cancel after runs on new_strand.
                    boost::asio::post(old_strand, boost::asio::bind_allocator(alloc, [self_ptr = std::move(self_ptr), alloc, new_strand] mutable {
                        boost::asio::post(new_strand, boost::asio::bind_allocator(alloc, [self_ptr = std::move(self_ptr)] mutable {
                            auto* ptr = self_ptr.get();
                            ptr->step_write_request(std::move(self_ptr));
                        }));
                    }));
                }
                return;
            }
        }

        DISCUSY_LOG(log::level::debug, log::category::http, "Making new connection for request: {}", url);
        is_reused = false;
        skip_pool = false;
        buffer.clear();

        if (is_ssl) {
            stream = std::make_unique<http::stream_t>(std::in_place_type<http::ssl_stream_t>, strand_, self->ssl_ctx_);
            auto& ssl_str = std::get<http::ssl_stream_t>(*stream);

            // RFC 6066 §3: SNI HostName must only be set for DNS hostnames, not IP literals.
            if (host_is_name && !SSL_set_tlsext_host_name(ssl_str.native_handle(), host.c_str())) {
                const boost::system::error_code ec{static_cast<int>(::ERR_get_error()), boost::asio::error::get_ssl_category()};
                finish(std::move(self_ptr), ec ? ec : boost::asio::ssl::error::unspecified_system_error);
                return;
            }

            ssl_str.set_verify_callback(boost::asio::ssl::host_name_verification(host));
        } else {
            stream = std::make_unique<http::stream_t>(std::in_place_type<http::plain_stream_t>, strand_);
        }

        step_resolve(std::move(self_ptr));
    }

    void step_resolve(std::shared_ptr<request_state> self_ptr) {
        if (is_cancelled()) { operation_cancelled(std::move(self_ptr)); return; }

        resolver.async_resolve(
            host,
            port,
            boost::asio::cancel_after(
                opts.request_timeout,
                boost::asio::bind_cancellation_slot(
                    child_signal.slot(),
                    boost::asio::bind_allocator(
                        allocator,
                        [self_ptr = std::move(self_ptr)](const boost::system::error_code& res_ec, const boost::asio::ip::tcp::resolver::results_type& results) mutable {
                            auto* ptr = self_ptr.get();
                            if (res_ec) {
                                if (ptr->is_cancelled()) {
                                    ptr->operation_cancelled(std::move(self_ptr));
                                    return;
                                }
                                if (res_ec == boost::asio::error::operation_aborted) {
                                    ptr->finish(std::move(self_ptr), boost::asio::error::timed_out);
                                    return;
                                }
                                DISCUSY_LOG(log::level::warn, log::category::http, "Resolve error for {}: {} ({})", ptr->host, res_ec.message(), res_ec.value());
                                ptr->finish(std::move(self_ptr), res_ec);
                                return;
                            }
                            ptr->step_connect(std::move(self_ptr), results);
                        }
                    )
                )
            )
        );
    }

    void step_connect(std::shared_ptr<request_state> self_ptr, const boost::asio::ip::tcp::resolver::results_type& results) {
        if (is_cancelled()) { operation_cancelled(std::move(self_ptr)); return; }

        auto& lowest = http::get_lowest_layer(*stream);
        lowest.expires_after(opts.request_timeout);

        lowest.async_connect(
            results,
            boost::asio::bind_cancellation_slot(
                child_signal.slot(),
                boost::asio::bind_allocator(
                    allocator,
                    [self_ptr = std::move(self_ptr)](const boost::system::error_code& conn_ec, const boost::asio::ip::tcp::resolver::results_type::endpoint_type&) mutable {
                        auto* ptr = self_ptr.get();
                        if (conn_ec) {
                            if (ptr->is_cancelled() || conn_ec == boost::asio::error::operation_aborted) {
                                ptr->operation_cancelled(std::move(self_ptr));
                                return;
                            }
                            if (conn_ec == boost::beast::error::timeout) {
                                ptr->finish(std::move(self_ptr), boost::asio::error::timed_out);
                                return;
                            }
                            DISCUSY_LOG(log::level::warn, log::category::http, "Connect error to {}:{}: {} ({})", ptr->host, ptr->port, conn_ec.message(), conn_ec.value());
                            ptr->finish(std::move(self_ptr), conn_ec);
                            return;
                        }
                        boost::system::error_code opt_ec;
                        auto& sock = http::get_lowest_layer(*ptr->stream).socket();
                        sock.set_option(boost::asio::ip::tcp::no_delay(true), opt_ec);
                        sock.set_option(boost::asio::socket_base::keep_alive(true), opt_ec);
                        if (ptr->is_ssl) {
                            ptr->step_handshake(std::move(self_ptr));
                        } else {
                            ptr->step_write_request(std::move(self_ptr));
                        }
                    }
                )
            )
        );
    }

    void step_handshake(std::shared_ptr<request_state> self_ptr) {
        if (is_cancelled()) { operation_cancelled(std::move(self_ptr)); return; }

        auto& lowest = http::get_lowest_layer(*stream);
        lowest.expires_after(opts.request_timeout);

        auto& ssl_str = std::get<http::ssl_stream_t>(*stream);
        ssl_str.async_handshake(
            boost::asio::ssl::stream_base::client,
            boost::asio::bind_cancellation_slot(
                child_signal.slot(),
                boost::asio::bind_allocator(
                    allocator,
                    [self_ptr = std::move(self_ptr)](const boost::system::error_code& hs_ec) mutable {
                        auto* ptr = self_ptr.get();
                        if (hs_ec) {
                            if (ptr->is_cancelled() || hs_ec == boost::asio::error::operation_aborted) {
                                ptr->operation_cancelled(std::move(self_ptr));
                                return;
                            }
                            if (hs_ec == boost::beast::error::timeout) {
                                ptr->finish(std::move(self_ptr), boost::asio::error::timed_out);
                                return;
                            }
                            DISCUSY_LOG(log::level::warn, log::category::http, "Handshake error with {}: {} ({})", ptr->host, hs_ec.message(), hs_ec.value());
                            ptr->finish(std::move(self_ptr), hs_ec);
                            return;
                        }
                        ptr->step_write_request(std::move(self_ptr));
                    }
                )
            )
        );
    }

    [[nodiscard]] static bool is_stale_write_error(const boost::system::error_code& ec) noexcept {
        return ec == boost::beast::http::error::end_of_stream ||
               ec == boost::asio::error::eof ||
               ec == boost::asio::error::connection_reset ||
               ec == boost::asio::error::connection_aborted ||
               ec == boost::asio::error::broken_pipe ||
               ec == boost::asio::ssl::error::stream_truncated;
    }

    [[nodiscard]] static bool is_stale_read_error(const boost::system::error_code& ec) noexcept {
        return ec == boost::beast::http::error::end_of_stream ||
               ec == boost::asio::error::eof ||
               ec == boost::asio::error::connection_reset ||
               ec == boost::asio::error::connection_aborted ||
               ec == boost::asio::ssl::error::stream_truncated;
    }

    void step_write_request(std::shared_ptr<request_state> self_ptr) {
        if (is_cancelled()) { operation_cancelled(std::move(self_ptr)); return; }

        if (!req) {
            req.emplace(current_method, target, 11);
            req->set(boost::beast::http::field::host, host_header);
            req->set(boost::beast::http::field::user_agent, "discusy/1.0");
            req->keep_alive(true);

            for (const auto& [k, v] : req_headers) {
                req->set(k, v);
            }

            if (!accumulated_cookies.empty()) {
                std::string cookie_header;
                for (const auto& [k, v] : accumulated_cookies) {
                    if (!cookie_header.empty()) cookie_header += "; ";
                    cookie_header += k;
                    cookie_header += '=';
                    cookie_header += v;
                }
                if (const auto existing = req->find(boost::beast::http::field::cookie); existing != req->end()) {
                    req->set(boost::beast::http::field::cookie, ulp::str::concat_strings(existing->value(), "; ", cookie_header));
                } else {
                    req->set(boost::beast::http::field::cookie, cookie_header);
                }
            }

            const bool method_expects_payload =
                current_method != boost::beast::http::verb::get &&
                current_method != boost::beast::http::verb::delete_ &&
                current_method != boost::beast::http::verb::head;
            if (method_expects_payload || (!body.empty() && current_method != boost::beast::http::verb::head)) {
                req->body() = body;
                req->prepare_payload();
            }
        }

        auto& lowest = http::get_lowest_layer(*stream);
        lowest.expires_after(opts.request_timeout);

        auto write_handler = [self_ptr = std::move(self_ptr)](const boost::system::error_code& write_ec, std::size_t) mutable {
            auto* ptr = self_ptr.get();
            if (write_ec) {
                if (ptr->is_cancelled() || write_ec == boost::asio::error::operation_aborted) {
                    ptr->operation_cancelled(std::move(self_ptr));
                    return;
                }
                if (write_ec == boost::beast::error::timeout) {
                    ptr->finish(std::move(self_ptr), boost::asio::error::timed_out);
                    return;
                }
                if (ptr->is_reused && is_stale_write_error(write_ec)) {
                    ptr->close_stream_immediately();
                    ptr->skip_pool = true;
                    ptr->step_acquire_connection(std::move(self_ptr));
                    return;
                }
                ptr->finish(std::move(self_ptr), write_ec);
                return;
            }
            ptr->step_read_response(std::move(self_ptr));
        };

        std::visit([&](auto& s) {
            boost::beast::http::async_write(
                s,
                *req,
                boost::asio::bind_cancellation_slot(
                    child_signal.slot(),
                    boost::asio::bind_allocator(allocator, std::move(write_handler))
                )
            );
        }, *stream);
    }

    void step_read_response(std::shared_ptr<request_state> self_ptr) {
        if (is_cancelled()) { operation_cancelled(std::move(self_ptr)); return; }

        auto& lowest = http::get_lowest_layer(*stream);
        lowest.expires_after(opts.request_timeout);

        parser.emplace();
        parser->body_limit(opts.body_limit);
        if (current_method == boost::beast::http::verb::head) {
            parser->skip(true);
        }

        auto read_handler = [self_ptr = std::move(self_ptr)](const boost::system::error_code& read_ec, std::size_t) mutable {
            auto* ptr = self_ptr.get();
            if (read_ec) {
                if (ptr->is_cancelled() || read_ec == boost::asio::error::operation_aborted) {
                    ptr->operation_cancelled(std::move(self_ptr));
                    return;
                }
                if (read_ec == boost::beast::error::timeout) {
                    DISCUSY_LOG(log::level::warn, log::category::http, "Read timeout for {}", ptr->url);
                    ptr->finish(std::move(self_ptr), boost::asio::error::timed_out);
                    return;
                }
                if (ptr->is_reused && !ptr->parser->got_some() && is_stale_read_error(read_ec)) {
                    DISCUSY_LOG(log::level::debug, log::category::http, "Stale pooled connection for {}, retrying on new connection", ptr->url);
                    ptr->close_stream_immediately();
                    ptr->skip_pool = true;
                    ptr->step_acquire_connection(std::move(self_ptr));
                    return;
                }
                DISCUSY_LOG(log::level::warn, log::category::http, "Read error for {}: {} ({})", ptr->url, read_ec.message(), read_ec.value());
                ptr->finish(std::move(self_ptr), read_ec);
                return;
            }
            ptr->step_handle_response(std::move(self_ptr));
        };

        std::visit([&](auto& s) {
            boost::beast::http::async_read(
                s,
                buffer,
                *parser,
                boost::asio::bind_cancellation_slot(
                    child_signal.slot(),
                    boost::asio::bind_allocator(allocator, std::move(read_handler))
                )
            );
        }, *stream);
    }

    bool try_repool_connection(const bool res_keep_alive) {
        if (!res_keep_alive || !req || !req->keep_alive() || !stream || buffer.size() != 0) {
            return false;
        }
        http::pooled_connection candidate{.stream = std::move(stream), .buffer = std::move(buffer)};
        if (self->checkin_connection(host, port, is_ssl, candidate)) {
            buffer = boost::beast::flat_buffer{};
            return true;
        }
        stream = std::move(candidate.stream);
        buffer = std::move(candidate.buffer);
        return false;
    }

    static void parse_set_cookie_headers(const boost::beast::http::response<boost::beast::http::string_body>& res, http::cookies& out) {
        static constexpr auto trim = [](std::string_view s) noexcept -> std::string_view {
            while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
            while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
            return s;
        };

        for (const auto& field : res.base()) {
            if (field.name() == boost::beast::http::field::set_cookie) {
                const std::string_view val{field.value().data(), field.value().size()};
                const auto semi = val.find(';');
                const std::string_view pair = (semi != std::string_view::npos) ? val.substr(0, semi) : val;
                const auto eq = pair.find('=');
                if (eq != std::string_view::npos) {
                    const std::string_view name = trim(pair.substr(0, eq));
                    const std::string_view value = trim(pair.substr(eq + 1));
                    if (!name.empty()) {
                        out.insert_or_assign(std::string{name}, std::string{value});
                    }
                }
            }
        }
    }

    void step_handle_response(std::shared_ptr<request_state> self_ptr) {
        if (is_cancelled()) { operation_cancelled(std::move(self_ptr)); return; }
        if (!parser) { finish(std::move(self_ptr), boost::asio::error::fault); return; }

        auto res = parser->release();
        const auto status = res.result_int();
        const bool is_redirect = (status == 301 || status == 302 || status == 303 || status == 307 || status == 308);

        if (opts.follow_redirects && is_redirect && (redirect_count < opts.max_redirects)) {
            const auto loc_it = res.find(boost::beast::http::field::location);
            if (loc_it != res.end()) {
                const auto loc_ref = boost::urls::parse_uri_reference(loc_it->value());
                const auto cur_parsed = boost::urls::parse_uri(url);
                if (loc_ref && cur_parsed) {
                    boost::urls::url resolved_url{*cur_parsed};
                    if (resolved_url.resolve(*loc_ref)) {
                        auto next_url = http::parse_http_url(resolved_url);
                        if (!next_url) {
                            finish(std::move(self_ptr), boost::asio::error::invalid_argument);
                            return;
                        }

                        if (is_ssl && !next_url->is_ssl && !opts.allow_http_downgrade) {
                            DISCUSY_LOG(log::level::warn, log::category::http, "Prevented HTTPS to HTTP downgrade redirect from {} to {}", url, resolved_url.buffer());
                            finish(std::move(self_ptr), boost::asio::error::no_permission);
                            return;
                        }

                        const bool origin_changed =
                            (is_ssl != next_url->is_ssl) ||
                            (host != next_url->host) ||
                            (port != next_url->port);

                        if (opts.include_cookies && !origin_changed) {
                            parse_set_cookie_headers(res, accumulated_cookies);
                        }

                        static constexpr auto is_hop_by_hop_header = [](const std::string_view name) noexcept -> bool {
                            return boost::beast::iequals(name, "connection") ||
                                   boost::beast::iequals(name, "keep-alive") ||
                                   boost::beast::iequals(name, "proxy-authenticate") ||
                                   boost::beast::iequals(name, "proxy-authorization") ||
                                   boost::beast::iequals(name, "te") ||
                                   boost::beast::iequals(name, "trailer") ||
                                   boost::beast::iequals(name, "transfer-encoding") ||
                                   boost::beast::iequals(name, "upgrade") ||
                                   boost::beast::iequals(name, "host");
                        };
                        std::erase_if(req_headers, [](const auto& item) {
                            return is_hop_by_hop_header(item.first);
                        });

                        if (origin_changed) {
                            static constexpr auto is_sensitive_header = [](const std::string_view name) noexcept -> bool {
                                return boost::beast::iequals(name, "authorization") ||
                                       boost::beast::iequals(name, "cookie") ||
                                       boost::beast::iequals(name, "cookie2") ||
                                       boost::beast::iequals(name, "proxy-authorization") ||
                                       boost::beast::iequals(name, "www-authenticate") ||
                                       boost::beast::iequals(name, "x-api-key") ||
                                       boost::beast::iequals(name, "api-key") ||
                                       boost::beast::iequals(name, "x-auth-token") ||
                                       boost::beast::iequals(name, "auth-token") ||
                                       boost::beast::iequals(name, "token") ||
                                       boost::beast::iequals(name, "x-user-id") ||
                                       boost::beast::iequals(name, "x-csrf-token") ||
                                       boost::beast::iequals(name, "x-xsrf-token");
                            };

                            std::erase_if(req_headers, [](const auto& item) {
                                return is_sensitive_header(item.first);
                            });
                            accumulated_cookies.clear();
                        }

                        if (!try_repool_connection(res.keep_alive())) {
                            close_stream_immediately();
                            buffer.clear();
                        }

                        ++redirect_count;
                        DISCUSY_LOG(log::level::debug, log::category::http, "Redirect ({}) from {} to {}", status, url, resolved_url.buffer());
                        url.assign(resolved_url.buffer());

                        const bool method_changed_to_get =
                            (status == 301 || status == 302 || status == 303) &&
                            current_method != boost::beast::http::verb::get &&
                            current_method != boost::beast::http::verb::head;
                        if (method_changed_to_get) {
                            current_method = boost::beast::http::verb::get;
                            body.clear();

                            static constexpr auto is_payload_header = [](const std::string_view name) noexcept -> bool {
                                return boost::beast::iequals(name, "content-length") ||
                                       boost::beast::iequals(name, "content-type") ||
                                       boost::beast::iequals(name, "content-encoding") ||
                                       boost::beast::iequals(name, "content-language") ||
                                       boost::beast::iequals(name, "transfer-encoding");
                            };
                            std::erase_if(req_headers, [](const auto& item) {
                                return is_payload_header(item.first);
                            });
                        }

                        is_ssl = next_url->is_ssl;
                        host_is_name = next_url->host_is_name;
                        host = std::move(next_url->host);
                        host_header = std::move(next_url->host_header);
                        port = std::move(next_url->port);
                        target = std::move(next_url->target);
                        req.reset();
                        skip_pool = false;

                        step_acquire_connection(std::move(self_ptr));
                        return;
                    }
                }
            }
        }

        const bool repooled = try_repool_connection(res.keep_alive());

        if (is_api) {
            if (!route_key.empty()) {
                self->rate_limiter_.update(route_key, res);

                if (status == 429) {
                    DISCUSY_LOG(log::level::warn, log::category::http, "429 Rate limit hit for request: {}", url);

                    const auto delay = self->rate_limiter_.handle_429(res.body());

                    if (!repooled && stream) {
                        close_connection_then(std::move(self_ptr), [delay](std::shared_ptr<request_state> self_ptr) {
                            auto* ptr = self_ptr.get();
                            ptr->step_wait_429(std::move(self_ptr), delay);
                        });
                        return;
                    }

                    step_wait_429(std::move(self_ptr), delay);
                    return;
                }
            }
            DISCUSY_LOG(log::level::trace, log::category::http, "Request to {} with body:\n{}", url, res.body());
        }

        if (status >= 400) {
            DISCUSY_LOG(log::level::warn, log::category::http, "HTTP {} response for {}", status, url);
        } else {
            DISCUSY_LOG(log::level::debug, log::category::http, "Successful request to {} with code: {}", url, status);
        }

        http::response final_resp{
            .status_code = static_cast<int>(status),
            .body = std::move(res.body()),
            .method = current_method,
        };

        if (opts.include_headers) {
            auto& hdrs = final_resp.headers.emplace();
            for (const auto& field : res.base()) {
                hdrs.emplace(std::string{field.name_string()}, std::string{field.value()});
            }
        }

        if (opts.include_cookies) {
            auto& cks = final_resp.cookies.emplace(std::move(accumulated_cookies));
            parse_set_cookie_headers(res, cks);
        }

        if (opts.include_redirect_info || opts.follow_redirects) {
            final_resp.redirect_count = redirect_count;
            final_resp.final_url = url;
        }

        if (!repooled && stream) {
            close_connection_then(
                std::move(self_ptr),
                [final_resp = std::move(final_resp)](std::shared_ptr<request_state> self_ptr) mutable {
                    auto* ptr = self_ptr.get();
                    ptr->finish(std::move(self_ptr), boost::system::error_code{}, std::move(final_resp));
                }
            );
            return;
        }

        finish(std::move(self_ptr), boost::system::error_code{}, std::move(final_resp));
    }

    void step_wait_429(std::shared_ptr<request_state> self_ptr, const std::chrono::steady_clock::duration delay) {
        if (is_cancelled()) { operation_cancelled(std::move(self_ptr)); return; }

        timer.expires_after(delay);
        timer.async_wait(
            boost::asio::bind_cancellation_slot(
                child_signal.slot(),
                boost::asio::bind_allocator(
                    allocator,
                    [self_ptr = std::move(self_ptr)](const boost::system::error_code& ec) mutable {
                        auto* ptr = self_ptr.get();
                        if (ec) {
                            if (ptr->is_cancelled() || ec == boost::asio::error::operation_aborted) {
                                ptr->operation_cancelled(std::move(self_ptr));
                                return;
                            }
                            ptr->finish(std::move(self_ptr), ec);
                            return;
                        }
                        ptr->skip_pool = false;
                        ptr->step_loop_start(std::move(self_ptr));
                    }
                )
            )
        );
    }
};

void http_client_callback::start_request_state(
    completion_base* comp,
    boost::asio::cancellation_slot slot,
    http_client_callback* self,
    const bool is_api,
    const http::method m,
    std::string url,
    http::parsed_url parsed,
    std::string body,
    headers req_headers,
    http::options opts
) {
    std::shared_ptr<request_state> state;
    try {
        state = std::allocate_shared<request_state>(
            boost::asio::recycling_allocator<void>{},
            comp,
            self, is_api, m, std::move(url), std::move(parsed),
            std::move(body), std::move(req_headers), std::move(opts)
        );
    } catch (...) {
        if (comp != nullptr) comp->destroy();
        throw;
    }

    request_state* raw = state.get();
    if (self->active_requests_) {
        self->active_requests_->emplace(raw, state);
    }

    if (self->stopped_.load(std::memory_order_acquire)) {
        raw->operation_cancelled(std::move(state));
        return;
    }

    if (slot.is_connected()) {
        slot.assign([weak_state = std::weak_ptr<request_state>{state}](const boost::asio::cancellation_type type) {
            if (std::shared_ptr<request_state> st = weak_state.lock()) {
                auto* st_raw = st.get();
                st_raw->handle_cancel(std::move(st), type);
            }
        });
    }

    raw->init(std::move(state));
}

http_client_callback::~http_client_callback() noexcept {
    cancel_active_requests();
}

void http_client_callback::cancel_active_requests() noexcept {
    if (!active_requests_) return;

    try {
        std::vector<std::shared_ptr<request_state>> to_cancel;
        active_requests_->erase_if([&](auto& item) {
            if (auto st = item.second.lock()) {
                to_cancel.emplace_back(std::move(st));
            }
            return true;
        });

        for (auto& st : to_cancel) {
            auto* raw = st.get();
            raw->handle_cancel(std::move(st), boost::asio::cancellation_type::terminal);
        }
    } catch (...) { // NOLINT(bugprone-empty-catch)
    }
}

void http_client_callback::start() {
    stopped_.store(false, std::memory_order_release);
    http_client_base::start();
}

void http_client_callback::stop() {
    stopped_.store(true, std::memory_order_release);
    cancel_active_requests();
    http_client_base::stop();
}

} // namespace discusy
