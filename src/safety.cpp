#include "chaoslab/safety.h"

#include "chaoslab/text.h"

#include <algorithm>
#include <cwctype>
#include <filesystem>

namespace chaoslab {

namespace {
// A path component as compared for containment (Windows paths are not case
// sensitive).
std::filesystem::path::string_type component_key(const std::filesystem::path& p) {
  std::filesystem::path::string_type s = p.native();
#ifdef _WIN32
  for (auto& ch : s) ch = static_cast<wchar_t>(std::towlower(ch));
#endif
  return s;
}
} // namespace

Status SafetyEnvelope::allow_executable(const std::string& path) const {
  if (env_.allowed_executables.empty()) return Status::ok();
  std::string lower = to_lower(path);
  for (auto& a : env_.allowed_executables) {
    if (to_lower(a) == lower) return Status::ok();
  }
  return Status::error(StatusCode::permission_denied,
                       "executable not in allowed list: " + path);
}

Status SafetyEnvelope::allow_target(TargetId id) const {
  if (is_owned_target(id)) return Status::ok();
  return Status::error(StatusCode::permission_denied,
                       "target not owned by campaign: " + id.str());
}

Status SafetyEnvelope::allow_path(const std::string& path) const {
  if (env_.allowed_temp_root.empty()) return Status::ok();
  // Compare the normalized absolute paths component by component: a string
  // prefix also admitted sibling directories ("<root>-x") and paths leaving
  // the root through "..".
  namespace fs = std::filesystem;
  std::error_code root_ec, path_ec;
  const fs::path root = fs::absolute(fs::path(env_.allowed_temp_root), root_ec).lexically_normal();
  const fs::path cand = fs::absolute(fs::path(path), path_ec).lexically_normal();
  bool inside = !root_ec && !path_ec;
  auto c = cand.begin();
  for (auto r = root.begin(); inside && r != root.end(); ++r) {
    if (r->empty()) continue;  // trailing separator of the root
    if (c == cand.end() || component_key(*r) != component_key(*c)) inside = false;
    else ++c;
  }
  if (inside) return Status::ok();
  return Status::error(StatusCode::permission_denied,
                       "path outside allowed temp root: " + path);
}

Status SafetyEnvelope::allow_pid(std::uint64_t pid) const {
  if (env_.allowed_pids.empty()) return Status::ok();
  if (std::find(env_.allowed_pids.begin(), env_.allowed_pids.end(), pid) != env_.allowed_pids.end())
    return Status::ok();
  return Status::error(StatusCode::permission_denied,
                       "pid not in allowed set: " + std::to_string(pid));
}

Status SafetyEnvelope::acquire_child() {
  if (child_count_ >= env_.max_child_processes) {
    return Status::error(StatusCode::resource_limit,
                         "child process cap reached (" + std::to_string(env_.max_child_processes) + ")");
  }
  ++child_count_;
  if (child_count_ > peak_child_count_) peak_child_count_ = child_count_;
  return Status::ok();
}

void SafetyEnvelope::release_child() noexcept {
  if (child_count_ > 0) --child_count_;
}

bool SafetyEnvelope::can_spawn_more() const noexcept {
  return child_count_ < env_.max_child_processes;
}

void SafetyEnvelope::add_owned_target(TargetId id) { owned_.insert(id); }
bool SafetyEnvelope::is_owned_target(TargetId id) const noexcept { return owned_.count(id) != 0; }

Status SafetyEnvelope::acquire_socket() {
  if (socket_count_ >= env_.max_open_sockets) {
    return Status::error(StatusCode::resource_limit,
                         "open socket cap reached (" + std::to_string(env_.max_open_sockets) + ")");
  }
  ++socket_count_;
  if (socket_count_ > peak_socket_count_) peak_socket_count_ = socket_count_;
  return Status::ok();
}

void SafetyEnvelope::release_socket() noexcept {
  if (socket_count_ > 0) --socket_count_;
}

Status SafetyEnvelope::acquire_restart() {
  if (restart_count_ >= env_.max_restarts) {
    return Status::error(StatusCode::resource_limit,
                         "restart cap reached (" + std::to_string(env_.max_restarts) + ")");
  }
  ++restart_count_;
  return Status::ok();
}

int SafetyEnvelope::restart_budget_remaining() const noexcept {
  return env_.max_restarts > restart_count_ ? env_.max_restarts - restart_count_ : 0;
}

Status SafetyEnvelope::validate() const {
  if (!env_.validate()) {
    return Status::error(StatusCode::invalid_argument, "resource envelope invalid");
  }
  return Status::ok();
}

} // namespace chaoslab
