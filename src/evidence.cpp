#include "chaoslab/evidence.h"

#include "chaoslab/text.h"

#include <array>
#include <chrono>

namespace chaoslab {

namespace {
constexpr std::array<const char*, static_cast<std::size_t>(EvidenceKind::Last)> kKindNames = {
  "campaign_definition","process_launch","process_exit","stdout_stderr","protocol_event",
  "injection","assertion","state_snapshot","authority_envelope","persistence_digest",
  "recovery_event","cleanup","final_result","machine_info","target_version","seed","misc"
};

std::string json_escape(std::string_view v) {
  static const char* hexd = "0123456789abcdef";
  std::string out;
  out.reserve(v.size() + 2);
  for (char c : v) {
    unsigned char u = static_cast<unsigned char>(c);
    if (c == '"')       { out.push_back('\\'); out.push_back('"'); }
    else if (c == '\\') { out.push_back('\\'); out.push_back('\\'); }
    else if (u < 0x20)  {
      out.push_back('\\'); out.push_back('u'); out.push_back('0'); out.push_back('0');
      out.push_back(hexd[(u >> 4) & 15]); out.push_back(hexd[u & 15]);
    } else out.push_back(c);
  }
  return out;
}
} // namespace

// Escapes every character the text encoding uses as structure: the backslash
// itself, line breaks, and the '|', ',' and '=' separators. Without that, a
// value containing a separator changed the record's structure (and digest).
std::string esc(std::string_view v) {
  std::string o; o.reserve(v.size());
  for (char c : v) {
    switch (c) {
      case '\\': o += "\\\\"; break;
      case '\n': o += "\\n"; break;
      case '\r': o += "\\r"; break;
      case '|': o += "\\|"; break;
      case ',': o += "\\,"; break;
      case '=': o += "\\="; break;
      default: o += c; break;
    }
  }
  return o;
}

std::string unesc(std::string_view v) {
  std::string o; o.reserve(v.size());
  for (std::size_t i = 0; i < v.size(); ++i) {
    if (v[i] == '\\' && i + 1 < v.size()) {
      const char n = v[++i];
      if (n == 'n') o += '\n';
      else if (n == 'r') o += '\r';
      else o += n;  // '\\', '|', ',' or '='
    } else o += v[i];
  }
  return o;
}

namespace {
// Splits at every `delim` that is not escaped by a backslash (escape
// sequences are left in place for unesc).
std::vector<std::string_view> split_unescaped(std::string_view s, char delim) {
  std::vector<std::string_view> out;
  std::size_t start = 0;
  for (std::size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '\\') { ++i; continue; }
    if (s[i] == delim) { out.push_back(s.substr(start, i - start)); start = i + 1; }
  }
  out.push_back(s.substr(start));
  return out;
}

std::size_t find_unescaped(std::string_view s, char c) {
  for (std::size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '\\') { ++i; continue; }
    if (s[i] == c) return i;
  }
  return std::string_view::npos;
}
} // namespace

const char* evidence_kind_name(EvidenceKind k) noexcept {
  auto i = static_cast<std::size_t>(k);
  return i < kKindNames.size() ? kKindNames[i] : "unknown";
}

void EvidenceRecord::set(std::string key, std::string value) { fields[std::move(key)] = std::move(value); }

std::string EvidenceRecord::field_or(std::string_view key, std::string fallback) const {
  auto it = fields.find(std::string(key));
  return it == fields.end() ? std::move(fallback) : it->second;
}

std::string EvidenceRecord::to_text() const {
  std::string out;
  out += to_hex(static_cast<std::uint64_t>(seq));
  out.push_back('|');
  out += evidence_kind_name(kind);
  out.push_back('|');
  out += esc(phase);
  out.push_back('|');
  bool first = true;
  for (auto& [k, v] : fields) {
    if (!first) out.push_back(',');
    first = false;
    out += esc(k); out.push_back('='); out += esc(v);
  }
  out.push_back('|');
  out += esc(payload);
  return out;
}

std::vector<EvidenceRecord> EvidenceRecorder::snapshot() const {
  std::lock_guard<std::mutex> lk(mtx_);
  return records_;
}
bool EvidenceRecorder::empty() const noexcept { std::lock_guard<std::mutex> lk(mtx_); return records_.empty(); }
std::size_t EvidenceRecorder::size() const noexcept { std::lock_guard<std::mutex> lk(mtx_); return records_.size(); }
std::int64_t EvidenceRecorder::next_seq() const noexcept { std::lock_guard<std::mutex> lk(mtx_); return next_seq_; }

EvidenceId EvidenceRecorder::record(EvidenceKind kind, std::string phase,
                                    std::map<std::string, std::string> fields,
                                    std::string payload) {
  std::lock_guard<std::mutex> lk(mtx_);
  EvidenceRecord ev;
  ev.id = EvidenceId(static_cast<std::uint64_t>(next_seq_ + 1));
  ev.kind = kind;
  ev.seq = next_seq_++;
  // Observed host time. It is part of the JSON form only: the text form and the
  // digest stay reproducible.
  ev.timestamp_ns = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count());
  ev.phase = std::move(phase);
  ev.fields = std::move(fields);
  ev.payload = std::move(payload);
  records_.push_back(std::move(ev));
  return records_.back().id;
}

void EvidenceRecorder::record_raw(EvidenceRecord ev) {
  std::lock_guard<std::mutex> lk(mtx_);
  if (ev.seq >= next_seq_) next_seq_ = ev.seq + 1;
  records_.push_back(std::move(ev));
}

std::string EvidenceRecorder::serialize_text() const {
  std::lock_guard<std::mutex> lk(mtx_);
  std::string out;
  for (auto& ev : records_) {
    out += to_hex(ev.id.value());
    out.push_back(':');
    out += ev.to_text();
    out.push_back('\n');
  }
  return out;
}

namespace {
void json_field(std::string& out, std::string_view name, std::string_view value) {
  out.push_back('"'); out += name; out.push_back('"');
  out.push_back(':');
  out.push_back('"'); out += json_escape(value); out.push_back('"');
}
void json_number(std::string& out, std::string_view name, std::uint64_t v) {
  out.push_back('"'); out += name; out.push_back('"');
  out.push_back(':');
  out += std::to_string(v);
}
} // namespace

std::string EvidenceRecorder::serialize_json() const {
  std::lock_guard<std::mutex> lk(mtx_);
  std::string out = "[";
  bool first = true;
  for (auto& ev : records_) {
    if (!first) out.push_back(',');
    first = false;
    out.push_back('{');
    json_number(out, "id", ev.id.value());
    out.push_back(',');
    json_number(out, "seq", static_cast<std::uint64_t>(ev.seq));
    out.push_back(',');
    json_field(out, "kind", evidence_kind_name(ev.kind));
    out.push_back(',');
    json_field(out, "phase", ev.phase);
    out.push_back(',');
    json_number(out, "timestamp_ns", ev.timestamp_ns);
    out.push_back(',');
    out.push_back('"'); out += "fields"; out.push_back('"'); out.push_back(':');
    out.push_back('{');
    bool f2 = true;
    for (auto& [k, v] : ev.fields) {
      if (!f2) out.push_back(',');
      f2 = false;
      json_field(out, k, v);
    }
    out.push_back('}');
    out.push_back(',');
    json_field(out, "payload", ev.payload);
    out.push_back('}');
  }
  out.push_back(']');
  return out;
}

Digest256 EvidenceRecorder::digest() const {
  std::lock_guard<std::mutex> lk(mtx_);
  Sha256 h;
  for (auto& ev : records_) {
    h.update(ev.to_text());
    h.update("\n");
  }
  return h.finish();
}

bool EvidenceRecorder::parse_text(std::string_view text, std::vector<EvidenceRecord>& out) {
  out.clear();
  std::size_t pos = 0;
  while (pos < text.size()) {
    std::size_t nl = text.find('\n', pos);
    // Only a CR of a CRLF line ending is removed: values keep their own
    // leading and trailing blanks (any CR inside a value is escaped).
    std::string_view line = text.substr(pos, nl == std::string_view::npos ? text.size() - pos : nl - pos);
    pos = (nl == std::string_view::npos) ? text.size() : nl + 1;
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    if (line.empty()) continue;
    std::size_t colon = line.find(':');
    if (colon == std::string_view::npos) return false;
    std::uint64_t idv = 0;
    if (!from_hex(line.substr(0, colon), idv)) return false;
    std::string_view rest = line.substr(colon + 1);
    std::vector<std::string_view> parts = split_unescaped(rest, '|');
    if (parts.size() != 5) return false;
    EvidenceRecord ev;
    ev.id = EvidenceId(idv);
    std::uint64_t seq = 0;
    if (!from_hex(parts[0], seq)) return false;
    ev.seq = static_cast<std::int64_t>(seq);
    bool known_kind = false;
    for (std::size_t i = 0; i < kKindNames.size() && !known_kind; ++i) {
      if (parts[1] == kKindNames[i]) { ev.kind = static_cast<EvidenceKind>(i); known_kind = true; }
    }
    if (!known_kind) return false;
    ev.phase = unesc(parts[2]);
    if (!parts[3].empty()) {
      for (std::string_view item : split_unescaped(parts[3], ',')) {
        std::size_t eq = find_unescaped(item, '=');
        if (eq == std::string_view::npos) return false;
        ev.fields[unesc(item.substr(0, eq))] = unesc(item.substr(eq + 1));
      }
    }
    ev.payload = unesc(parts[4]);
    out.push_back(std::move(ev));
  }
  return true;
}

} // namespace chaoslab
