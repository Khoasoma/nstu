#pragma once

#include "nstu/named_pipe.hpp"

#include <array>
#include <string>

namespace nstu::client {

[[nodiscard]] bool launch_agent_in_active_session(
    const std::wstring& agent_path, std::string* error = nullptr,
    PipeProcessIncarnation* launched_incarnation = nullptr);

[[nodiscard]] bool allow_limited_process_query_on_current_process(
    std::string* error = nullptr);

// Callers serialize recording and admission with the agent launch lock.
class AgentIncarnationRegistry {
public:
    explicit AgentIncarnationRegistry(std::uint64_t service_start_time_100ns) noexcept;
    void record_launched(PipeProcessIncarnation incarnation) noexcept;
    [[nodiscard]] bool is_authorized(PipeProcessIncarnation candidate) const noexcept;

private:
    std::uint64_t service_start_time_100ns_;
    std::array<PipeProcessIncarnation, 8> launched_{};
    std::size_t next_ = 0;
    mutable PipeProcessIncarnation survivor_{};
    // Includes the accepted restart survivor so session switches can reconnect it.
    mutable std::array<PipeProcessIncarnation, 8> admitted_{};
    mutable std::size_t next_admitted_ = 0;
    mutable bool launched_admitted_ = false;
};

[[nodiscard]] bool harden_service_dacl(const std::wstring& service_name,
                                       std::string* error = nullptr);

} // namespace nstu::client
