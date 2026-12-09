#pragma once

#include <algorithm>
#include <cstring>
#include <memory>
#include <string>

#include <dave/dave_interfaces.h>
#include <dave/logger.h>

#include "../log.hpp"

namespace discusy {

inline void init_dave_logging() noexcept {
    static const bool initialized = [] noexcept {
#ifdef DISCUSY_LOGGING
        discord::dave::SetLogSink([](discord::dave::LoggingSeverity severity,
                                     const char* file,
                                     int line,
                                     const std::string& message) {
            log::level lvl = log::level::debug;
            switch (severity) {
                case discord::dave::LS_VERBOSE: lvl = log::level::trace; break;
                case discord::dave::LS_INFO:    lvl = log::level::debug; break;
                case discord::dave::LS_WARNING: lvl = log::level::warn;  break;
                case discord::dave::LS_ERROR:   lvl = log::level::error; break;
                case discord::dave::LS_NONE:    return;
                default:                        lvl = log::level::debug; break;
            }
            if (!log::should_log(lvl, log::category::dave)) return;

            const char* file_name = file;
            if (!file_name) {
                file_name = "unknown";
            } else {
                const char* sep_fwd = std::strrchr(file_name, '/');
                const char* sep_win = std::strrchr(file_name, '\\');
                const char* sep = std::max(sep_fwd, sep_win);
                if (sep != nullptr) {
                    file_name = sep + 1;
                }
            }
            log::emit(lvl, log::category::dave, "libdave", "({}:{}) {}", file_name, line, message);
        });
#else
        discord::dave::SetLogSink([](discord::dave::LoggingSeverity, const char*, int, const std::string&) {});
#endif
        return true;
    }();
    (void)initialized;
}

struct dave {
    std::unique_ptr<discord::dave::mls::ISession> session_;
    std::unique_ptr<discord::dave::IEncryptor> encryptor_;

    dave(const dave& other) = delete;
    dave& operator=(const dave& other) = delete;
    dave(dave&& other) = delete;
    dave& operator=(dave&& other) = delete;

    dave() {
        init_dave_logging();
        create_session();

        encryptor_ = discord::dave::CreateEncryptor();
    }

    void create_session() {
        session_ = discord::dave::mls::CreateSession(
            nullptr, 
            "",
            []([[maybe_unused]] const std::string& source, [[maybe_unused]] const std::string& reason) {
                DISCUSY_LOG_CTX(log::level::error, log::category::dave, "dave session", "MLS error callback: source {}, reason {}", source, reason);
            }
        );
    }

    // group_id is the DAVE/MLS group ID, which Discord derives from the *voice channel* ID.
    // NOLINTNEXTLINE(readability-make-member-function-const)
    void init_session(discord::dave::ProtocolVersion protocol_version, std::uint64_t group_id, const std::string& user_id_str) noexcept {
        std::shared_ptr<mlspp::SignaturePrivateKey> transient_key{};
        session_->Init(
            protocol_version,
            group_id,
            user_id_str,
            transient_key
        );
    }

    constexpr ~dave() noexcept = default;
};

}