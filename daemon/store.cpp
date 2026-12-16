#include "daemon/log.hpp"
#include "daemon/store.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <sys/stat.h>
#include <utility>

namespace side2 {
namespace fs = std::filesystem;
namespace {
constexpr size_t text_limit = 8 * 1024 * 1024;
std::string checked_path(const std::string &p) {
  if (p.empty() || p.size() > 4096 || p.find('\0') != p.npos || !valid_utf8(p))
    throw Problem(ErrorCode::Invalid, "invalid path");
  return fs::weakly_canonical(fs::absolute(p)).string();
}
std::array<uint8_t, 32> sha256_bytes(std::string_view bytes) {
  static constexpr uint32_t k[] = {
      0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
      0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
      0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
      0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
      0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
      0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
      0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
      0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
      0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
      0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
      0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
  std::array<uint32_t, 8> hash{0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                               0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  auto process_block = [&](const uint8_t *blk) {
    uint32_t w[64]{};
    for (size_t i = 0; i < 16; ++i)
      for (size_t j = 0; j < 4; ++j)
        w[i] = (w[i] << 8) | blk[i * 4 + j];
    for (size_t i = 16; i < 64; ++i) {
      auto x = w[i - 15], y = w[i - 2];
      w[i] = w[i - 16] + (std::rotr(x, 7) ^ std::rotr(x, 18) ^ (x >> 3)) +
             w[i - 7] + (std::rotr(y, 17) ^ std::rotr(y, 19) ^ (y >> 10));
    }
    auto [a, b, c, d, e, f, g, h] = hash;
    for (size_t i = 0; i < 64; ++i) {
      auto t1 = h + (std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25)) +
                ((e & f) ^ (~e & g)) + k[i] + w[i];
      auto t2 = (std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22)) +
                ((a & b) ^ (a & c) ^ (b & c));
      h = g;
      g = f;
      f = e;
      e = d + t1;
      d = c;
      c = b;
      b = a;
      a = t1 + t2;
    }
    std::array state{a, b, c, d, e, f, g, h};
    for (size_t i = 0; i < hash.size(); ++i)
      hash[i] += state[i];
  };
  size_t full = (bytes.size() / 64) * 64;
  for (size_t pos = 0; pos < full; pos += 64)
    process_block(reinterpret_cast<const uint8_t *>(bytes.data() + pos));
  uint8_t tail[128]{};
  size_t rem = bytes.size() - full;
  if (rem)
    std::memcpy(tail, bytes.data() + full, rem);
  tail[rem] = 0x80;
  size_t tail_len = (rem + 1 + 8 <= 64) ? 64 : 128;
  uint64_t bits = uint64_t(bytes.size()) * 8;
  for (size_t i = 0; i < 8; ++i)
    tail[tail_len - 1 - i] = uint8_t(bits >> (8 * i));
  process_block(tail);
  if (tail_len == 128)
    process_block(tail + 64);
  std::array<uint8_t, 32> out{};
  for (size_t i = 0; i < 8; ++i)
    for (size_t j = 0; j < 4; ++j)
      out[i * 4 + j] = uint8_t((hash[i] >> (24 - 8 * j)) & 0xff);
  return out;
}
DiskFingerprint fingerprint_of(bool exists, std::string_view text) {
  if (!exists)
    return {false, 0, {}};
  return {true, uint64_t(text.size()), sha256_bytes(text)};
}
DiskState read_disk_state(const std::string &path) {
  Fd f(open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
  if (f.fd < 0 && errno == ENOENT)
    return {false, {}};
  sys_check(f.fd >= 0, "open text");
  struct stat s{};
  sys_check(fstat(f.fd, &s) == 0, "stat text");
  if (!S_ISREG(s.st_mode) || s.st_size > off_t(text_limit))
    throw Problem(ErrorCode::Limit, "expected regular file up to 8 MiB");
  std::string result;
  char buf[16384];
  for (;;) {
    auto n = read(f.fd, buf, sizeof buf);
    if (n == 0)
      break;
    if (n < 0 && errno == EINTR)
      continue;
    sys_check(n > 0, "read text");
    if (result.size() + n > text_limit)
      throw Problem(ErrorCode::Limit, "file grew past limit");
    result.append(buf, n);
  }
  if (!valid_utf8(result))
    throw Problem(ErrorCode::Invalid, "file is not UTF-8");
  return {true, std::move(result)};
}
std::string read_text(const std::string &path) {
  return read_disk_state(path).text;
}
void put_u32(Bytes &out, uint32_t v) {
  for (int i = 0; i < 4; ++i)
    out.push_back(uint8_t((v >> (8 * i)) & 0xff));
}
void put_u64(Bytes &out, uint64_t v) {
  for (int i = 0; i < 8; ++i)
    out.push_back(uint8_t((v >> (8 * i)) & 0xff));
}
bool get_u32(std::span<const uint8_t> in, size_t &pos, uint32_t &v) {
  if (in.size() - pos < 4)
    return false;
  v = 0;
  for (int i = 0; i < 4; ++i)
    v |= uint32_t(in[pos++]) << (8 * i);
  return true;
}
bool get_u64(std::span<const uint8_t> in, size_t &pos, uint64_t &v) {
  if (in.size() - pos < 8)
    return false;
  v = 0;
  for (int i = 0; i < 8; ++i)
    v |= uint64_t(in[pos++]) << (8 * i);
  return true;
}
bool boundary(std::string_view s, uint64_t i) {
  return i <= s.size() && (i == s.size() || (uint8_t(s[i]) & 0xc0) != 0x80);
}
BufferSnapshot edited(const BufferSnapshot &old, const BufferEdit &edit) {
  if (edit.start_byte > edit.end_byte || !boundary(old.text, edit.start_byte) ||
      !boundary(old.text, edit.end_byte) || !valid_utf8(edit.replacement_utf8))
    throw Problem(ErrorCode::Invalid, "invalid UTF-8 edit range");
  if (old.text.size() - (edit.end_byte - edit.start_byte) +
          edit.replacement_utf8.size() >
      text_limit)
    throw Problem(ErrorCode::Limit, "buffer exceeds 8 MiB");
  auto out = old;
  out.text.replace(edit.start_byte, edit.end_byte - edit.start_byte,
                   edit.replacement_utf8);
  if (!boundary(out.text, edit.new_cursor_byte_offset))
    throw Problem(ErrorCode::Invalid, "invalid cursor offset");
  out.cursor_byte_offset = edit.new_cursor_byte_offset;
  out.buffer_rev.value++;
  out.dirty = old.dirty || out.text != old.text;
  return out;
}
} // namespace
void Store::write_all(int fd, std::span<const uint8_t> b) {
  while (!b.empty()) {
    auto n = write(fd, b.data(), b.size());
    if (n < 0 && errno == EINTR)
      continue;
    sys_check(n > 0, "write");
    b = b.subspan(n);
  }
}
void Store::sync_directory(const fs::path &p) {
  Fd d(::open(p.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC));
  sys_check(d.fd >= 0, "open directory");
  sys_check(fsync(d.fd) == 0, "fsync directory");
}
void Store::atomic_file(const fs::path &target,
                        const std::function<void(int)> &writer) {
  auto temp = (target.parent_path() / ".side2-write-XXXXXX").string();
  Fd f(mkostemp(temp.data(), O_CLOEXEC));
  sys_check(f.fd >= 0, "mkstemp");
  try {
    struct stat s{};
    if (stat(target.c_str(), &s) == 0) {
      if (!S_ISREG(s.st_mode))
        throw Problem(ErrorCode::Invalid, "expected regular file");
      sys_check(fchmod(f.fd, s.st_mode & 0777) == 0, "preserve mode");
    }
    writer(f.fd);
    sys_check(fsync(f.fd) == 0, "fsync temp");
    sys_check(rename(temp.c_str(), target.c_str()) == 0, "rename");
    sync_directory(target.parent_path());
  } catch (...) {
    unlink(temp.c_str());
    throw;
  }
}
void Store::History::remember(HistoryDelta delta) {
  auto &stack = delta.redo ? redo : undo;
  stack.push_back(std::move(delta));
  // Bound the retained replacement bytes and operation count in each direction.
  size_t bytes = 0;
  for (const auto &entry : stack)
    bytes += entry.replacement.size();
  while (stack.size() > 256 || bytes > text_limit) {
    bytes -= stack.front().replacement.size();
    stack.pop_front();
  }
}
void Store::History::index(std::string_view text) {
  lines = {0};
  for (size_t i = 0; i < text.size(); ++i)
    if (text[i] == '\n')
      lines.push_back(i + 1);
}
void Store::History::splice(const BufferEdit &e) {
  auto first = std::upper_bound(lines.begin(), lines.end(), e.start_byte);
  auto after = std::upper_bound(first, lines.end(), e.end_byte);
  auto suffix = lines.erase(first, after);
  for (auto it = suffix; it != lines.end(); ++it)
    *it = *it - (e.end_byte - e.start_byte) + e.replacement_utf8.size();
  std::vector<size_t> inserted;
  for (size_t i = 0; i < e.replacement_utf8.size(); ++i)
    if (e.replacement_utf8[i] == '\n')
      inserted.push_back(e.start_byte + i + 1);
  lines.insert(suffix, inserted.begin(), inserted.end());
}
void Store::snapshot(BufferSnapshot b) {
  auto [it, fresh] = histories.try_emplace(b.buffer_id);
  auto &h = it->second;
  if (fresh) {
    h.content = b.buffer_rev;
    h.index(b.text);
  }
  if (!b.dirty)
    h.saved = h.content;
  trees[b.buffer_id].open(b);
  buffers.insert_or_assign(b.buffer_id, std::move(b));
}
namespace {
HistoryDelta inverse(const BufferSnapshot &old, const BufferEdit &e,
                     BufferRev content, bool redo) {
  return {old.buffer_id,
          redo,
          content,
          e.start_byte,
          e.start_byte + e.replacement_utf8.size(),
          old.cursor_byte_offset,
          old.text.substr(e.start_byte, e.end_byte - e.start_byte)};
}
} // namespace
DiskFingerprint DiskState::fingerprint() const {
  return fingerprint_of(exists, text);
}
DiskState Store::disk_state(const std::string &p) { return read_disk_state(p); }
std::string Store::disk_text(const std::string &p) { return read_text(p); }
std::optional<DiskFingerprint> Store::disk_baseline(BufferId id) const {
  auto it = disk_baselines.find(id);
  if (it == disk_baselines.end())
    return std::nullopt;
  return it->second;
}
void Store::set_disk_baseline(BufferId id, DiskFingerprint fp) {
  if (!buffers.contains(id))
    return;
  disk_baselines[id] = fp;
  pending_disk_states.erase(id);
  save_disk_baselines();
}
void Store::note_disk_state(BufferId id, DiskFingerprint fp) {
  if (!buffers.contains(id))
    return;
  pending_disk_states[id] = fp;
}
bool Store::has_disk_proposals(BufferId id) const {
  auto it = pending.find(id);
  if (it == pending.end())
    return false;
  return std::any_of(it->second.begin(), it->second.end(),
                     [](const auto &p) { return p.label == "disk-change"; });
}
void Store::save_disk_baselines() {
  Bytes out;
  out.insert(out.end(), {'S', '2', 'D', 'F'});
  put_u32(out, 2);
  put_u32(out, uint32_t(disk_baselines.size()));
  for (const auto &[bid, fp] : disk_baselines) {
    put_u64(out, bid.value);
    out.push_back(fp.exists ? 1 : 0);
    put_u64(out, fp.size);
    out.insert(out.end(), fp.sha256.begin(), fp.sha256.end());
  }
  atomic_file(dir + "/buffers.disk", [&](int fd) { write_all(fd, out); });
}
void Store::load_disk_baselines() {
  std::ifstream in(dir + "/buffers.disk", std::ios::binary);
  if (!in)
    return;
  Bytes raw((std::istreambuf_iterator<char>(in)), {});
  if (in.bad())
    throw Problem(ErrorCode::Io, "read buffers.disk");
  if (raw.size() < 12 || std::memcmp(raw.data(), "S2DF", 4) != 0)
    throw Problem(ErrorCode::Io, "invalid buffers.disk header");
  size_t pos = 4;
  uint32_t version = 0, count = 0;
  if (!get_u32(raw, pos, version) || version != 2 ||
      !get_u32(raw, pos, count))
    throw Problem(ErrorCode::Io, "invalid buffers.disk metadata");
  std::map<BufferId, DiskFingerprint> loaded;
  for (uint32_t i = 0; i < count; ++i) {
    uint64_t bid = 0, size = 0;
    if (!get_u64(raw, pos, bid) || pos >= raw.size())
      throw Problem(ErrorCode::Io, "truncated buffers.disk entry");
    bool exists = raw[pos++] != 0;
    if (!get_u64(raw, pos, size) || raw.size() - pos < 32)
      throw Problem(ErrorCode::Io, "truncated buffers.disk fingerprint");
    DiskFingerprint fp{exists, size, {}};
    std::memcpy(fp.sha256.data(), raw.data() + pos, 32);
    pos += 32;
    if (buffers.contains(BufferId{bid}))
      loaded[BufferId{bid}] = fp;
  }
  if (pos != raw.size())
    throw Problem(ErrorCode::Io, "trailing bytes in buffers.disk");
  disk_baselines = std::move(loaded);
}
void Store::shift(const BufferEdit &e) {
  auto it = pending.find(e.buffer_id);
  if (it == pending.end())
    return;
  for (auto &proposal : it->second) {
    std::erase_if(proposal.hunks, [&](DiffHunk &h) {
      if (h.start_byte == e.start_byte &&
          (h.start_byte == h.end_byte || e.start_byte == e.end_byte))
        return true;
      if (h.end_byte <= e.start_byte)
        return false;
      if (h.start_byte < e.end_byte)
        return true;
      h.start_byte = h.start_byte - (e.end_byte - e.start_byte) +
                     e.replacement_utf8.size();
      h.end_byte =
          h.end_byte - (e.end_byte - e.start_byte) + e.replacement_utf8.size();
      return false;
    });
  }
  std::erase_if(it->second, [](const auto &p) { return p.hunks.empty(); });
}
ProposalCreated Store::propose(BufferProposeDiff req) {
  const auto &b = get(req.buffer_id);
  if (b.buffer_rev != req.base_rev)
    throw Problem(ErrorCode::RevisionConflict,
                  "proposal requires current buffer revision");
  if (req.hunks.empty() || req.hunks.size() > 256 || req.label.size() > 256 ||
      !valid_utf8(req.label))
    throw Problem(ErrorCode::Invalid, "invalid proposal");
  auto &list = pending[req.buffer_id];
  size_t bytes = 0;
  for (auto &p : list)
    for (auto &h : p.hunks)
      bytes += h.replacement_utf8.size();
  uint64_t previous = 0, start = 0;
  uint32_t index = 0;
  for (auto &h : req.hunks) {
    if (h.start_byte > h.end_byte ||
        (index && (h.start_byte < previous || h.start_byte == start)) ||
        !boundary(b.text, h.start_byte) || !boundary(b.text, h.end_byte) ||
        !valid_utf8(h.replacement_utf8))
      throw Problem(ErrorCode::Invalid, "invalid or overlapping hunk");
    start = h.start_byte;
    previous = h.end_byte;
    h.index = index++;
    bytes += h.replacement_utf8.size();
  }
  if (list.size() >= 32 || bytes > text_limit)
    throw Problem(ErrorCode::Limit, "proposal budget exceeded");
  list.push_back({next_proposal++, std::move(req.label), std::move(req.hunks)});
  return list.back();
}
ProposalListing Store::listing(BufferId id) const {
  get(id);
  auto i = pending.find(id);
  return {id, i == pending.end() ? std::vector<ProposalCreated>{} : i->second};
}
void Store::clear_disk_proposals(BufferId id) {
  std::erase_if(pending[id], [](auto &p) { return p.label == "disk-change"; });
}
std::optional<BufferUpdated> Store::resolve(const BufferResolveHunk &r) {
  auto &b = get(r.buffer_id);
  bool had_disk = has_disk_proposals(r.buffer_id);
  auto &list = pending[r.buffer_id];
  for (auto &p : list)
    if (p.proposal_id == r.proposal_id)
      for (auto &h : p.hunks)
        if (h.index == r.hunk_index) {
          std::optional<BufferUpdated> update;
          if (r.accept) {
            BufferEdit e{
                b.buffer_id,        b.buffer_rev,
                h.start_byte,       h.end_byte,
                h.replacement_utf8, h.start_byte + h.replacement_utf8.size()};
            edit(e);
            update = BufferUpdated{b.buffer_id,
                                   b.buffer_rev,
                                   b.dirty,
                                   b.cursor_byte_offset,
                                   e.start_byte,
                                   e.end_byte,
                                   std::move(e.replacement_utf8)};
          }
          // The edit normally removed this hunk through shift. A no-op still
          // resolves.
          for (auto &other : list)
            if (other.proposal_id == r.proposal_id)
              std::erase_if(other.hunks,
                            [&](auto &v) { return v.index == r.hunk_index; });
          std::erase_if(list, [](auto &p) { return p.hunks.empty(); });
          if (had_disk && !has_disk_proposals(r.buffer_id)) {
            if (auto pit = pending_disk_states.find(r.buffer_id);
                pit != pending_disk_states.end()) {
              disk_baselines[r.buffer_id] = std::move(pit->second);
              pending_disk_states.erase(pit);
              save_disk_baselines();
            }
          }
          return update;
        }
  throw Problem(ErrorCode::Missing, "hunk already resolved or invalidated");
}
void Store::reload_disk(const DiskReload &r, bool persist) {
  auto &b = get(r.buffer_id);
  auto pos = std::min<size_t>(r.text.size(), b.cursor_byte_offset);
  while (!boundary(r.text, pos))
    --pos;
  BufferEdit e{r.buffer_id, b.buffer_rev, 0, b.text.size(), r.text, pos};
  auto next = edited(b, e);
  next.dirty = false;
  if (persist)
    append(r);
  apply_edit(e, std::move(next));
  auto &h = histories.at(r.buffer_id);
  h.saved = h.content;
  if (persist) {
    if (!b.path.empty()) {
      disk_baselines[r.buffer_id] = fingerprint_of(true, r.text);
      pending_disk_states.erase(r.buffer_id);
      save_disk_baselines();
    }
    maybe_compact();
  }
}
void Store::apply_edit(const BufferEdit &e, BufferSnapshot next) {
  auto &old = buffers.at(e.buffer_id);
  if (old.text != next.text) {
    auto &h = histories.at(e.buffer_id);
    h.remember(inverse(old, e, h.content, false));
    h.redo.clear();
    h.content = next.buffer_rev;
    shift(e);
    h.splice(e);
    trees.at(e.buffer_id).edit(old, e, next);
  }
  old = std::move(next);
}
const BufferSnapshot &Store::step(BufferId id, BufferRev rev, bool redo,
                                  bool persist) {
  const auto &old = get(id);
  if (old.buffer_rev != rev)
    throw Problem(ErrorCode::RevisionConflict, "buffer revision changed");
  auto &h = histories.at(id);
  auto &stack = redo ? h.redo : h.undo;
  if (stack.empty())
    throw Problem(ErrorCode::Missing,
                  redo ? "Nothing to redo" : "Nothing to undo");
  const auto &d = stack.back();
  BufferEdit edit{id, rev, d.start, d.end, d.replacement, d.cursor};
  auto next = edited(old, edit);
  next.dirty = d.content != h.saved;
  auto back = inverse(old, edit, h.content, !redo);
  if (persist)
    append(redo ? Message(BufferRedo{id, rev}) : Message(BufferUndo{id, rev}));
  h.content = d.content;
  stack.pop_back();
  h.remember(std::move(back));
  shift(edit);
  h.splice(edit);
  trees.at(id).edit(old, edit, next);
  const auto &res = (buffers.at(id) = std::move(next));
  if (persist)
    maybe_compact();
  return res;
}
BufferOffset Store::position(const BufferPosition &req) const {
  const auto &b = get(req.buffer_id);
  const auto &lines = histories.at(req.buffer_id).lines;
  size_t row = std::max<uint64_t>(1, req.line) - 1;
  size_t pos = row < lines.size() ? lines[row] : b.text.size();
  for (uint64_t col = 1;
       col < req.column && pos < b.text.size() && b.text[pos] != '\n'; ++col) {
    ++pos;
    while (pos < b.text.size() && (uint8_t(b.text[pos]) & 192) == 128)
      ++pos;
  }
  return {b.buffer_rev, pos};
}
Store::Store(std::string directory) : dir(std::move(directory)) {
  private_directory(dir);
  lock = lock_file(dir + "/state.lock");
  auto quarantine = [&](const std::string &path, const char *what,
                        const std::string &err) {
    auto ts = std::chrono::duration_cast<std::chrono::seconds>(
                  std::chrono::system_clock::now().time_since_epoch())
                  .count();
    std::string dest = path + ".corrupt-" + std::to_string(ts);
    std::error_code ec;
    std::filesystem::rename(path, dest, ec);
    SIDE2_LOG_WARN("store", "side2d: quarantined corrupt "
                                << what << " (" << err << ") -> " << dest);
  };
  open_journal_fd();
  sync_directory(dir);
  try {
    recover(journal_fd.fd);
  } catch (const std::exception &e) {
    journal_fd = Fd{};
    buffers.clear();
    disk_baselines.clear();
    histories.clear();
    trees.clear();
    next_id = 1;
    quarantine(dir + "/buffers.journal", "journal", e.what());
    open_journal_fd();
    sync_directory(dir);
  }
  try {
    load_disk_baselines();
  } catch (const std::exception &e) {
    disk_baselines.clear();
    quarantine(dir + "/buffers.disk", "disk baselines", e.what());
  }
  try {
    std::ifstream file(dir + "/layout", std::ios::binary);
    if (file) {
      uint8_t prefix[4];
      if (!file.read((char *)prefix, 4))
        throw Problem(ErrorCode::Io, "invalid stored layout");
      Bytes data(payload_size(prefix));
      if (!file.read((char *)data.data(), data.size()) || file.peek() != EOF)
        throw Problem(ErrorCode::Io, "truncated stored layout");
      layout_ = std::get<LayoutSnapshot>(decode(data).message);
    }
  } catch (const std::exception &e) {
    layout_ = {};
    quarantine(dir + "/layout", "layout", e.what());
  }
  load_workspace(quarantine);
  try {
    load_session_seq();
  } catch (const std::exception &e) {
    quarantine(dir + "/session_seq", "session sequence", e.what());
  }
  start_journal_worker();
}
Store::~Store() {
  {
    std::lock_guard g(journal_mu);
    journal_stop = true;
  }
  journal_cv.notify_all();
  if (journal_worker.joinable())
    journal_worker.join();
  if (journal_fd.fd >= 0) {
    if (fdatasync(journal_fd.fd) != 0)
      SIDE2_LOG_ERROR("store", "side2d: final journal fdatasync failed: "
                                   << strerror(errno));
  }
}
void Store::open_journal_fd() {
  journal_fd =
      Fd(::open((dir + "/buffers.journal").c_str(),
                O_CREAT | O_RDWR | O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0600));
  sys_check(journal_fd.fd >= 0, "open journal");
}
void Store::start_journal_worker() {
  journal_worker = std::thread([this] {
    std::unique_lock g(journal_mu);
    while (!journal_stop) {
      journal_cv.wait(g, [&] { return journal_stop || journal_dirty; });
      if (journal_stop)
        break;
      g.unlock();
      std::this_thread::sleep_for(std::chrono::milliseconds(40));
      g.lock();
      if (journal_dirty && journal_fd.fd >= 0) {
        int dup_fd = fcntl(journal_fd.fd, F_DUPFD_CLOEXEC, 0);
        int dup_err = dup_fd < 0 ? errno : 0;
        journal_dirty = false;
        g.unlock();
        if (dup_fd >= 0) {
          if (fdatasync(dup_fd) != 0) {
            int err = errno;
            SIDE2_LOG_ERROR("store", "side2d: journal fdatasync failed: "
                                         << strerror(err));
            g.lock();
            if (!journal_sync_errno)
              journal_sync_errno = err;
            g.unlock();
          }
          close(dup_fd);
        } else {
          SIDE2_LOG_ERROR("store",
                          "side2d: journal dup failed: " << strerror(dup_err));
          g.lock();
          if (!journal_sync_errno)
            journal_sync_errno = dup_err;
          g.unlock();
        }
        g.lock();
      }
    }
  });
}
void Store::flush_journal() {
  int dup_fd = -1;
  int prev_err = 0;
  {
    std::lock_guard g(journal_mu);
    prev_err = std::exchange(journal_sync_errno, 0);
    if (journal_fd.fd >= 0) {
      dup_fd = fcntl(journal_fd.fd, F_DUPFD_CLOEXEC, 0);
      if (dup_fd < 0)
        throw Problem(ErrorCode::Io,
                      std::string("journal dup: ") + strerror(errno));
      journal_dirty = false;
    }
  }
  if (dup_fd >= 0) {
    int rc = fdatasync(dup_fd);
    int err = rc != 0 ? errno : 0;
    close(dup_fd);
    if (rc != 0)
      throw Problem(ErrorCode::Io,
                    std::string("journal fdatasync: ") + strerror(err));
  }
  if (prev_err)
    throw Problem(ErrorCode::Io,
                  std::string("journal fdatasync: ") + strerror(prev_err));
}
void Store::recover(int journal_fd) {
  std::ifstream in(dir + "/buffers.journal", std::ios::binary);
  if (!in)
    throw Problem(ErrorCode::Io, "read journal");
  off_t valid = 0;
  for (;;) {
    uint8_t prefix[4];
    if (!in.read((char *)prefix, 4))
      break;
    uint32_t size = 0;
    try {
      size = payload_size(prefix);
    } catch (const Problem &) {
      bool all_zero = (prefix[0] | prefix[1] | prefix[2] | prefix[3]) == 0;
      int ch = in.peek();
      if (ch == EOF)
        break;
      if (all_zero) {
        while ((ch = in.get()) != EOF) {
          if (ch != 0) {
            all_zero = false;
            break;
          }
        }
        if (all_zero)
          break;
      }
      throw;
    }
    Bytes body(size);
    if (!in.read((char *)body.data(), body.size()))
      break;
    auto msg = decode(body).message;
    if (auto *s = std::get_if<BufferSnapshot>(&msg)) {
      next_id = std::max(next_id, s->buffer_id.value + 1);
      snapshot(std::move(*s));
    } else if (auto *e = std::get_if<BufferEdit>(&msg)) {
      auto &b = buffers.at(e->buffer_id);
      if (b.buffer_rev != e->base_rev)
        throw Problem(ErrorCode::Io, "journal revision mismatch");
      apply_edit(*e, edited(b, *e));
    } else if (auto *u = std::get_if<BufferUndo>(&msg)) {
      step(u->buffer_id, u->base_rev, false, false);
    } else if (auto *r = std::get_if<BufferRedo>(&msg)) {
      step(r->buffer_id, r->base_rev, true, false);
    } else if (auto *meta = std::get_if<HistoryCheckpoint>(&msg)) {
      auto &h = histories.at(meta->buffer_id);
      h.content = meta->content;
      h.saved = meta->saved;
    } else if (auto *delta = std::get_if<HistoryDelta>(&msg)) {
      histories.at(delta->buffer_id).remember(std::move(*delta));
    } else if (auto *r = std::get_if<DiskReload>(&msg)) {
      reload_disk(*r, false);
    } else if (auto *c = std::get_if<BufferClose>(&msg)) {
      buffers.erase(c->buffer_id);
      histories.erase(c->buffer_id);
      trees.erase(c->buffer_id);
    } else
      throw Problem(ErrorCode::Io, "unexpected journal record");
    valid += 4 + body.size();
  }
  if (in.bad())
    throw Problem(ErrorCode::Io, "journal read failure");
  sys_check(ftruncate(journal_fd, valid) == 0, "trim incomplete journal tail");
}
void Store::append(const Message &msg) {
  auto bytes = encode({{}, msg});
  {
    std::lock_guard g(journal_mu);
    if (journal_sync_errno) {
      int err = std::exchange(journal_sync_errno, 0);
      throw Problem(ErrorCode::Io,
                    std::string("journal fdatasync: ") + strerror(err));
    }
    off_t start = lseek(journal_fd.fd, 0, SEEK_END);
    sys_check(start >= 0, "seek journal");
    try {
      write_all(journal_fd.fd, bytes);
    } catch (...) {
      if (ftruncate(journal_fd.fd, start))
        std::terminate();
      throw;
    }
    journal_dirty = true;
    journal_bytes_since_compact += bytes.size();
  }
  journal_cv.notify_one();
}
void Store::maybe_compact() {
  bool need = false;
  {
    std::lock_guard g(journal_mu);
    need = journal_bytes_since_compact >= 2 * 1024 * 1024;
  }
  if (need)
    compact();
}
void Store::compact() {
  std::lock_guard g(journal_mu);
  atomic_file(dir + "/buffers.journal", [&](int fd) {
    for (auto &[id, b] : buffers) {
      write_all(fd, encode({{}, b}));
      const auto &h = histories.at(id);
      write_all(fd, encode({{}, HistoryCheckpoint{id, h.content, h.saved}}));
      for (auto *stack : {&h.undo, &h.redo})
        for (auto &d : *stack)
          write_all(fd, encode({{}, d}));
    }
  });
  open_journal_fd();
  journal_dirty = false;
  journal_sync_errno = 0;
  journal_bytes_since_compact = 0;
}
const BufferSnapshot &Store::open_buffer(const std::string &path) {
  auto canonical = path.empty() ? std::string{} : checked_path(path);
  if (!canonical.empty())
    for (auto &[id, b] : buffers)
      if (b.path == canonical)
        return b;
  if (buffers.size() >= 256)
    throw Problem(ErrorCode::Limit, "too many buffers");
  DiskState ds = canonical.empty() ? DiskState{} : read_disk_state(canonical);
  BufferSnapshot b{{next_id}, canonical, ds.text, {1}, false, 0};
  append(b);
  ++next_id;
  auto id = b.buffer_id;
  if (!canonical.empty()) {
    disk_baselines[id] = ds.fingerprint();
    save_disk_baselines();
  }
  snapshot(std::move(b));
  maybe_compact();
  return get(id);
}
const BufferSnapshot &Store::get(BufferId id) const {
  auto it = buffers.find(id);
  if (it == buffers.end())
    throw Problem(ErrorCode::Missing, "unknown buffer");
  return it->second;
}
std::vector<BufferSummary> Store::list() const {
  std::vector<BufferSummary> out;
  for (auto &[id, b] : buffers)
    out.push_back({id, b.path, b.buffer_rev, b.dirty});
  return out;
}
BufferEditResult Store::edit(const BufferEdit &e) {
  auto &old = get(e.buffer_id);
  if (old.buffer_rev != e.base_rev)
    return {false, old.buffer_rev, ErrorCode::RevisionConflict};
  auto b = edited(old, e);
  append(e);
  auto rev = b.buffer_rev;
  apply_edit(e, std::move(b));
  maybe_compact();
  return {true, rev};
}
BufferOffset Store::set_cursor(const BufferSetCursor &req) {
  auto it = buffers.find(req.buffer_id);
  if (it == buffers.end())
    throw Problem(ErrorCode::Missing, "unknown buffer");
  auto &b = it->second;
  uint64_t pos = std::min<uint64_t>(req.cursor_byte_offset, b.text.size());
  while (pos > 0 && !boundary(b.text, pos))
    --pos;
  b.cursor_byte_offset = pos;
  return {b.buffer_rev, pos};
}
const BufferSnapshot &Store::save(const BufferSave &req) {
  auto b = get(req.buffer_id);
  auto path = checked_path(req.path.empty() ? b.path : req.path);
  for (auto &[id, other] : buffers)
    if (id != b.buffer_id && other.path == path)
      throw Problem(ErrorCode::Invalid, "path open in another buffer");
  bool same_path = !b.path.empty() && path == b.path;
  if (same_path) {
    if (has_disk_proposals(b.buffer_id))
      throw Problem(ErrorCode::RevisionConflict,
                    "unresolved external disk change");
    if (auto it = disk_baselines.find(b.buffer_id);
        it != disk_baselines.end()) {
      auto cur = read_disk_state(path).fingerprint();
      if (cur != it->second)
        throw Problem(ErrorCode::RevisionConflict,
                      "file changed on disk since last sync");
    }
  }
  atomic_file(path, [&](int fd) {
    write_all(fd, {(const uint8_t *)b.text.data(), b.text.size()});
  });
  b.path = path;
  b.dirty = false;
  ++b.buffer_rev.value;
  append(b);
  disk_baselines[b.buffer_id] = fingerprint_of(true, b.text);
  pending_disk_states.erase(b.buffer_id);
  save_disk_baselines();
  snapshot(std::move(b));
  compact();
  return get(req.buffer_id);
}
void Store::close_buffer(BufferId id) {
  get(id);
  append(BufferClose{id});
  buffers.erase(id);
  pending.erase(id);
  pending_disk_states.erase(id);
  if (disk_baselines.erase(id))
    save_disk_baselines();
  histories.erase(id);
  trees.erase(id);
  maybe_compact();
}
} // namespace side2
