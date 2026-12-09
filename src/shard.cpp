#include <discusy/shard.hpp>

#include <algorithm>
#include <mutex>
#include <new>

namespace discusy {

shard::shard(ctx::io_context& ctx, const std::uint32_t shard_id, const std::uint32_t total_shards, const config& cfg, state& state) :
    state_{state},
    io_ctx_{ctx},
    strand_{io_ctx_.make_strand()},
    ws_shared_{std::make_shared<ws_client_t>(strand_, state_.ssl_ctx)},
    ws_{*ws_shared_},
    shard_id_{shard_id},
    total_shards_{total_shards},
    cfg_{cfg},
    hb_timer_{strand_},
    reconnect_timeout_timer_{strand_}
{
    setup_gateway_callbacks();
    ws_.pause();
}

void shard::start() {
    boost::asio::post(strand_, [weak = this->weak_from_this()] {
        if (const auto self = weak.lock()) {
            if (!self->destructed_) self->reconnect(false); // gives us the logic in case of failure to open
        }
    });
}

void shard::send_text_ratelimited(std::string text) {
    DISCUSY_LOG_CTX(log::level::trace, log::category::shard, log_ctx_, "Queueing websocket send: {}", text);
    boost::asio::dispatch(strand_, [weak = this->weak_from_this(), text = std::move(text)] mutable {
        if (const auto self = weak.lock()) {
            if (!self->destructed_) self->ws_.send_ratelimited(std::move(text), is_binary_payload);
        }
    });
}

template <typename P, typename T>
bool shard::send_request(const T& req) {
    P payload{req};
    std::string encoded;
    if (gateway_protocol::write(payload, encoded, json_logger)) return false;

    send_text_ratelimited(std::move(encoded));
    return true;
}

bool shard::send_request_guild_members(const send_event::request_guild_members& req) {
    return send_request<send_event::request_guild_members_payload>(req);
}

bool shard::send_request_soundboard_sounds(const send_event::request_soundboard_sounds& req) {
    return send_request<send_event::request_soundboard_sounds_payload>(req);
}

bool shard::send_request_channel_info(const send_event::request_channel_info& req) {
    return send_request<send_event::request_channel_info_payload>(req);
}

bool shard::send_update_voice_state(const send_event::update_voice_state& req) {
    return send_request<send_event::update_voice_state_payload>(req);
}

bool shard::send_update_presence(const send_event::update_presence& req) {
    return send_request<send_event::update_presence_payload>(req);
}

std::vector<std::string> shard::extract_pending_payloads() {
    return ws_.extract_pending_payloads();
}

void shard::shutdown() {
    if (destructed_) return;
    destructed_ = true;

    stop_heartbeat();
    ++reconnect_timer_gen_;
    reconnect_timeout_timer_.cancel();
    awaiting_connect_ready_ = false;
    reconnect_scheduled_ = false;

    ws_.stop();
    ws_.pause();

    ws_.on_connect_ready({});
    ws_.on_close({});
    ws_.on_message({});
    ws_.on_open({});

    ws_.clear();
}

shard::~shard() noexcept {
    try {
        shutdown();
    } catch (...) {
        destructed_ = true;
    }
}

void shard::stop() {
    reconnecting_ = true;
    awaiting_connect_ready_ = false;
    stop_heartbeat();
    ++reconnect_timer_gen_;
    reconnect_timeout_timer_.cancel();
    reconnect_scheduled_ = false;
    ws_.disconnect();
}

void shard::handle_ws_open() {
    if (destructed_) return;
    DISCUSY_LOG_CTX(log::level::info, log::category::shard, log_ctx_, "Websocket open");
    reconnecting_ = false;
}

void shard::handle_ws_connect_ready() {
    if (destructed_ || !awaiting_connect_ready_) return;
    awaiting_connect_ready_ = false;

    reconnecting_ = true;
    stop_heartbeat();
    ws_.pause();

    if (!try_resume_) {
        session_id_.clear();
        resume_gateway_url_.clear();
        seq_ = -1;
    }

    inflater_.reset();
    decompressed_buffer_.clear();

    std::string_view connect_url = state_.gateway_url;
    if (try_resume_ && !resume_gateway_url_.empty()) {
        connect_url = resume_gateway_url_;
    }

    DISCUSY_LOG_CTX(log::level::info, log::category::shard, log_ctx_, "Re/connecting to: {}", connect_url);

    if (!ws_.connect(connect_url)) {
        DISCUSY_LOG_CTX(log::level::warn, log::category::shard, log_ctx_, "Failed to start a connection to {}, backing off", connect_url);
        if (try_resume_) {
            ++consecutive_resume_failures_;
            if (consecutive_resume_failures_ >= 3) {
                try_resume_ = false;
                consecutive_resume_failures_ = 0;
                session_id_.clear();
                resume_gateway_url_.clear();
                seq_ = -1;
            }
        }
        reconnect(try_resume_, true);
    }
}

void shard::handle_ws_close(const std::uint16_t code) {
    if (destructed_) return;
    DISCUSY_LOG_CTX(log::level::info, log::category::shard, log_ctx_, "Websocket close: {}", code);

    stop_heartbeat();

    if (awaiting_connect_ready_) {
        DISCUSY_LOG_CTX(log::level::debug, log::category::shard, log_ctx_, "Close was ours, waiting for connect ready");
        return;
    }

    bool fatal = false;
    bool should_resume = true;

    switch (static_cast<CloseCode>(code)) {
        case CloseCode::InvalidIntents:
        case CloseCode::DisallowedIntents:
        case CloseCode::AuthenticationFailed:
        case CloseCode::InvalidShard:
        case CloseCode::ShardingRequired:
        case CloseCode::InvalidApiVersion:
            if (static_cast<CloseCode>(code) == CloseCode::InvalidIntents) {
                DISCUSY_LOG_CTX(log::level::error, log::category::shard, log_ctx_, "Invalid intents sent!");
            } else if (static_cast<CloseCode>(code) == CloseCode::DisallowedIntents) {
                DISCUSY_LOG_CTX(log::level::error, log::category::shard, log_ctx_, "Disallowed intents sent!");
            }
            fatal = true;
            break;
        case CloseCode::NotAuthenticated:
        case CloseCode::AlreadyAuthenticated:
        case CloseCode::InvalidSeq:
        case CloseCode::SessionTimedOut:
            should_resume = false;
            break;
        default:
            should_resume = true;
            break;
    }

    if (fatal) {
        DISCUSY_LOG_CTX(log::level::error, log::category::shard, log_ctx_, "Fatal close code {}, shutting down shard.", +code);
        stop();
        if (static_cast<CloseCode>(code) == CloseCode::ShardingRequired) {
            if (state_.sharding_required) state_.sharding_required->request_stop();
        } else {
            if (state_.fatal_error) state_.fatal_error->request_stop();
        }
        return;
    }

    if (session_id_.empty()) {
        should_resume = false;
    }

    if (should_resume) {
        ++consecutive_resume_failures_;
        if (consecutive_resume_failures_ >= 3) {
            DISCUSY_LOG_CTX(log::level::warn, log::category::shard, log_ctx_, "Multiple resume attempts failed ({}), forcing a new session", consecutive_resume_failures_);
            should_resume = false;
            consecutive_resume_failures_ = 0;
            session_id_.clear();
            resume_gateway_url_.clear();
            seq_ = -1;
        }
    } else {
        consecutive_resume_failures_ = 0;
        session_id_.clear();
        resume_gateway_url_.clear();
        seq_ = -1;
    }

    stop();

    reconnect(should_resume);
}

void shard::handle_ws_message(const std::string_view msg, bool) {
    if (destructed_) return;
    try {
        if (!inflater_.push(msg, decompressed_buffer_)) {
            DISCUSY_LOG_CTX(log::level::warn, log::category::shard, log_ctx_, "Zstd decompression failed, reconnecting");
            stop();
            reconnect(true, true);
            return;
        }
        handle_gateway_payload(decompressed_buffer_);
        // if (decompressed_buffer_.capacity() > 1UZ * 1024 * 1024) {
        //     decompressed_buffer_.shrink_to_fit();
        // }
    }
    catch ([[maybe_unused]] std::bad_alloc& e) {
        inflater_.reset();
        decompressed_buffer_.clear();
        decompressed_buffer_.shrink_to_fit();
        DISCUSY_LOG_CTX(log::level::error, log::category::shard, log_ctx_, "on_message bad_alloc: {}", e.what());
        stop();
        reconnect(true, true);
    }
    #ifdef DISCUSY_LOGGING
    catch (const std::exception& e) {
        DISCUSY_LOG_CTX(log::level::error, log::category::shard, log_ctx_, "on_message exception: {}", e.what());
    }
    #endif
    catch (...) {
        DISCUSY_LOG_CTX(log::level::error, log::category::shard, log_ctx_, "on_message unknown exception");
    }
}

void shard::setup_gateway_callbacks() {
    ws_.on_open(ws_client_t::open_callback::bind<&shard::handle_ws_open>(this));
    ws_.on_connect_ready(ws_client_t::connect_ready_callback::bind<&shard::handle_ws_connect_ready>(this));
    ws_.on_close(ws_client_t::close_callback::bind<&shard::handle_ws_close>(this));
    ws_.on_message(ws_client_t::message_callback::bind<&shard::handle_ws_message>(this));
}

void shard::reconnect_internal() {
    if (destructed_) return;
    reconnect_scheduled_ = false;

    const auto gen = ++reconnect_timer_gen_;
    reconnect_timeout_timer_.cancel();
    reconnect_timeout_timer_.expires_after(std::chrono::seconds{25});
    reconnect_timeout_timer_.async_wait([weak = this->weak_from_this(), gen](const asio::ec_t ec) {
        if (ec) return;
        const auto self = weak.lock();
        if (!self || self->destructed_ || (self->reconnect_timer_gen_ != gen)) return;

        DISCUSY_LOG_CTX(log::level::warn, log::category::shard, self->log_ctx_, "Reconnect timeout expired, attempting to reconnect...");

        self->stop();

        // maybe this should eventually fail and stop the bot? add compile time option for it?
        self->reconnect(self->try_resume_, true);
    });

    awaiting_connect_ready_ = true;
    ws_.close();
}

void shard::reconnect(const bool try_resume, const bool force) {
    if (destructed_) return;
    if (reconnect_scheduled_ && !force) {
        DISCUSY_LOG_CTX(log::level::debug, log::category::shard, log_ctx_, "Reconnect already scheduled, not stacking another");
        return;
    }

    reconnecting_ = true;
    ++reconnect_timer_gen_;
    reconnect_timeout_timer_.cancel();

    const auto delay = reconnect_backoff_time_;

    if (reconnect_backoff_time_.count() == 0) {
        reconnect_backoff_time_ = std::chrono::milliseconds{1000};
    } else {
        reconnect_backoff_time_ *= 2;
        reconnect_backoff_time_ = std::chrono::milliseconds{std::min<decltype(reconnect_backoff_time_.count())>(20000, reconnect_backoff_time_.count())};
    }

    try_resume_ = try_resume;
    reconnect_scheduled_ = true;

    if (delay.count() == 0) {
        DISCUSY_LOG_CTX(log::level::debug, log::category::shard, log_ctx_, "Re/connecting immediately");
        reconnect_internal();
    } else {
        DISCUSY_LOG_CTX(log::level::debug, log::category::shard, log_ctx_, "Re/connecting after: {}", delay);
        const auto gen = ++reconnect_timer_gen_;
        reconnect_timeout_timer_.expires_after(delay);
        reconnect_timeout_timer_.async_wait([weak = this->weak_from_this(), gen](const asio::ec_t ec) {
            if (ec) return;
            const auto self = weak.lock();
            if (!self || self->destructed_ || (self->reconnect_timer_gen_ != gen)) return;
            self->reconnect_internal();
        });
    }
}

// NOLINTNEXTLINE(readability-function-size)
void shard::handle_gateway_payload(std::string& json_payload) {
    DISCUSY_LOG_CTX(log::level::trace, log::category::shard, log_ctx_, "Handle gateway payload: {}", json_payload);
    if (json_payload.empty()) return;

    recieve_event::payload_base e{};
    // try use quick parser first, then move onto glaze if it fails
    if (gateway_protocol::parse_payload_base(e, json_payload, json_logger)) {
        if (gateway_protocol::parse<gateway_protocol::glz_opts_partial_read>(e, json_payload, shared_json_ctx_, json_logger)) return;
    }

    if (e.s) seq_ = *e.s;

    switch (e.op) {
        case Opcode::Hello: {
            recieve_event::payload<recieve_event::hello> hello{};
            if (gateway_protocol::parse(hello, json_payload, shared_json_ctx_, json_logger) || hello.d.heartbeat_interval <= 0) {
                stop();
                reconnect(true, true);
                return;
            }

            DISCUSY_LOG_CTX(log::level::debug, log::category::shard, log_ctx_, "HELLO interval={}", hello.d.heartbeat_interval);
            start_heartbeat(std::chrono::milliseconds{hello.d.heartbeat_interval});

            if (session_id_.empty()) { send_identify(); }
            else { send_resume(); }

            ++reconnect_timer_gen_;
            reconnect_timeout_timer_.cancel();
            reconnect_scheduled_ = false;
            break;
        }

        case Opcode::Reconnect: {
            DISCUSY_LOG_CTX(log::level::info, log::category::shard, log_ctx_, "Received RECONNECT opcode from Discord, reconnecting");
            stop();
            reconnect(true, true);
            break;
        }

        case Opcode::HeartbeatAck: {
            DISCUSY_LOG_CTX(log::level::trace, log::category::shard, log_ctx_, "Received heartbeat ACK");
            recieved_heartbeat_ack_ = true;
            break;
        }

        case Opcode::Heartbeat: {
            DISCUSY_LOG_CTX(log::level::trace, log::category::shard, log_ctx_, "Received heartbeat from discord");
            (void)send_heartbeat(false);
            break;
        }

        case Opcode::InvalidSession: {
            recieve_event::payload<recieve_event::invalid_session> invalid_session{};
            if (gateway_protocol::parse(invalid_session, json_payload, shared_json_ctx_, json_logger)) {
                invalid_session.d = false;
            }

            DISCUSY_LOG_CTX(log::level::warn, log::category::shard, log_ctx_, "Received INVALID_SESSION (resumable={})", invalid_session.d);

            stop();

            if (invalid_session.d) { // can resume
                reconnect(true, true);
            } else {
                session_id_.clear();
                resume_gateway_url_.clear();
                seq_ = -1;
                try_resume_ = false;
                consecutive_resume_failures_ = 0;

                if (reconnect_backoff_time_ < std::chrono::seconds{2}) {
                    reconnect_backoff_time_ = std::chrono::seconds{2};
                }
                reconnect(false, true);
            }
            break;
        }

        case Opcode::Dispatch: {
            if (!e.t) break;
            switch (*e.t) {
            #define DISCUSY_X(UPPER, LOWER) \
                case recieve_event::event::UPPER: { \
                    ([](auto* self, auto&& payload) { \
                        if constexpr (requires (typename recieve_event::payload<recieve_event::LOWER> p) { \
                            self->handle_##LOWER(p.d); \
                        }) { \
                            typename recieve_event::payload<recieve_event::LOWER> p{}; \
                            if (gateway_protocol::parse(p, payload, self->shared_json_ctx_, self->json_logger)) return; \
                            self->handle_##LOWER(p.d); \
                            self->state_.gateway_callbacks.on_##LOWER.fire(std::move(p.d)); \
                        } else { \
                            self->state_.gateway_callbacks.on_##LOWER.fire_registered_payload(payload); \
                        } \
                        if constexpr (requires { self->post_handle_##LOWER(); }) { \
                            self->post_handle_##LOWER(); \
                        } \
                    })(this, json_payload); \
                    break; \
                }

            DISCORD_GATEWAY_EVENTS
            #undef DISCUSY_X
                default: {
                    DISCUSY_LOG_CTX(log::level::warn, log::category::shard, log_ctx_, "Unknown dispatch received: {} -> How??? This shouldnt be possible", +*e.t);
                    break;
                }
            }
            break;
        }

        default: {
            DISCUSY_LOG_CTX(log::level::warn, log::category::shard, log_ctx_, "Unknown opcode received: {}", +e.op);
            break;
        }
    }
}

void shard::send_identify() {
    send_event::identify identify{};
    const send_event::identify_payload payload{identify};
    identify.token = cfg_.token;
    identify.intents = cfg_.intents;
    identify.shard = {shard_id_, total_shards_}; // maybe need to consider how new shards and stuff works?
    if (const auto p = state_.presence.load(std::memory_order_acquire)) {
        identify.presence.emplace(*p);
    }

    std::string out;
    if (gateway_protocol::write(payload, out, json_logger)) {
        if (state_.fatal_error) state_.fatal_error->request_stop(); // maybe too extreme?
        return;
    }

    DISCUSY_LOG_CTX(log::level::trace, log::category::shard, log_ctx_, "Sent IDENTIFY: {}", out);
    ws_.send(std::move(out), is_binary_payload);
}

void shard::send_resume() {
    send_event::resume resume{};
    const send_event::resume_payload payload{resume};
    resume.token = cfg_.token;
    resume.session_id = session_id_;
    resume.seq = seq_;

    std::string out;
    if (gateway_protocol::write(payload, out, json_logger)) {
        if (state_.fatal_error) state_.fatal_error->request_stop(); // maybe too extreme?
        return;
    }

    DISCUSY_LOG_CTX(log::level::trace, log::category::shard, log_ctx_, "Sent RESUME: {}", out);
    ws_.send(std::move(out), is_binary_payload);
}

bool shard::send_heartbeat(const bool check_ack) {
    if (check_ack && !recieved_heartbeat_ack_) {
        DISCUSY_LOG_CTX(log::level::warn, log::category::shard, log_ctx_, "Missed heartbeat ACK (zombie connection), reconnecting");
        stop();
        reconnect(true, true);
        return false;
    }

    send_event::heartbeat hb{};
    const send_event::heartbeat_payload payload{hb};
    const auto s = seq_;
    if (s >= 0) hb.emplace(s);

    std::string out;
    static constexpr auto hb_opts = [] {
        auto o = gateway_protocol::glz_opts;
        o.skip_null_members = false;
        return o;
    }();
    if (gateway_protocol::write<hb_opts>(payload, out, json_logger)) {
        if (state_.fatal_error) state_.fatal_error->request_stop(); // maybe too extreme? but this will literally never happen
        return false;
    }

    DISCUSY_LOG_CTX(log::level::trace, log::category::shard, log_ctx_, "Sent heartbeat: {}", out);
    if (check_ack) recieved_heartbeat_ack_ = false;
    ws_.send(std::move(out), is_binary_payload);
    return true;
}

void shard::start_heartbeat(const std::chrono::milliseconds interval) {
    stop_heartbeat();
    recieved_heartbeat_ack_ = true; // initial state

    const auto gen = ++hb_timer_gen_;
    hb_timer_.expires_after(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::duration<double, std::milli>(interval) * rnd::jitter()));
    hb_timer_.async_wait([weak = this->weak_from_this(), interval, gen](this auto&& self, const asio::ec_t ec) -> void {
        if (ec) return;
        const auto s = weak.lock();
        if (!s || s->destructed_ || (s->hb_timer_gen_ != gen)) return;

        if (s->send_heartbeat()) {
            const auto now = std::chrono::steady_clock::now();
            auto next = s->hb_timer_.expiry() + interval;
            if (next <= now) next = now + interval;
            s->hb_timer_.expires_at(next);
            s->hb_timer_.async_wait(std::forward<decltype(self)>(self));
        }
    });
}

void shard::stop_heartbeat() {
    ++hb_timer_gen_;
    hb_timer_.cancel();
}

void shard::handle_ready(const recieve_event::ready& d) {
    {
    const std::scoped_lock lock{state_.details_mtx};
    state_.me = d.user;
    }

    if (state_.ready_flag) {
        std::call_once(*state_.ready_flag, [this, &d] {
            const std::scoped_lock lock{this->state_.details_mtx};
            this->state_.application_id = d.application.id.str();
        });
    }

    const bool replaced_session = fired_shard_ready_;

    session_id_ = d.session_id;
    if (!d.resume_gateway_url.empty()) {
        const std::string_view base = d.resume_gateway_url.ends_with('/')
            ? std::string_view{d.resume_gateway_url}.substr(0, d.resume_gateway_url.size() - 1)
            : std::string_view{d.resume_gateway_url};
        resume_gateway_url_ = ulp::str::concat_strings(base, "/", urls::GATEWAY_QUERY_PARAMS);
    } else {
        resume_gateway_url_.clear();
    }

    reconnect_backoff_time_ = std::chrono::milliseconds{0};
    consecutive_resume_failures_ = 0;
    try_resume_ = true;

    DISCUSY_LOG_CTX(log::level::info, log::category::shard, log_ctx_, "READY app_id={}", state_.application_id);

    ws_.resume();

    if (replaced_session) {
        state_.shard_session_invalidated.fire(std::uint32_t{shard_id_});
    }
}

void shard::post_handle_ready() {
    if (!fired_shard_ready_) {
        fired_shard_ready_ = true;
        if (state_.shards_ready_counter) state_.shards_ready_counter->arrive();
    }
}

void shard::handle_resumed(const recieve_event::resumed&) {
    reconnect_backoff_time_ = std::chrono::milliseconds{0};
    consecutive_resume_failures_ = 0;
    try_resume_ = true;
    DISCUSY_LOG_CTX(log::level::info, log::category::shard, log_ctx_, "RESUMED");
    ws_.resume();
}

} // namespace discusy
