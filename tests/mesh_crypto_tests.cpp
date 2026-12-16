#include "daemon/crypto.hpp"
#include "shared/io.hpp"
#include <arpa/inet.h>
#include <cassert>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <netinet/in.h>
#include <poll.h>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {
namespace fs = std::filesystem;
using namespace side2;

int g_failures = 0;

void check(bool cond, const std::string &msg, int line) {
  if (!cond) {
    std::cerr << "FAIL [line " << line << "]: " << msg << "\n";
    ++g_failures;
  }
}

#define CHECK(cond, msg) check((cond), (msg), __LINE__)

void require(bool cond, const char *what, int line) {
  if (!cond) {
    std::cerr << "FATAL [line " << line << "]: " << what << "\n";
    std::exit(2);
  }
}

#define REQUIRE(cond, what) require((cond), (what), __LINE__)

struct TempDir {
  fs::path dir;
  TempDir() {
    std::string tmpl = "/tmp/side2_mesh_crypto_test_XXXXXX";
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    char *created = mkdtemp(buf.data());
    REQUIRE(created != nullptr, "mkdtemp");
    dir = fs::canonical(created);
  }
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(dir, ec);
  }
};

std::string slurp_file(const fs::path &p) {
  std::ifstream in(p, std::ios::binary);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

void set_nonblocking(int fd) {
  int flags = fcntl(fd, F_GETFL, 0);
  REQUIRE(flags >= 0, "fcntl F_GETFL");
  REQUIRE(fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0, "fcntl F_SETFL");
}

struct SocketPair {
  Fd server;
  Fd client;
};

SocketPair make_nonblocking_socketpair() {
  int fds[2]{-1, -1};
  int rc = socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, fds);
  REQUIRE(rc == 0, "socketpair");
  return {Fd(fds[0]), Fd(fds[1])};
}

SocketPair make_nonblocking_tcp_loopback() {
  Fd listen_fd(socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
  REQUIRE(listen_fd.fd >= 0, "listen socket");
  int one = 1;
  setsockopt(listen_fd.fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  REQUIRE(bind(listen_fd.fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0,
          "bind loopback");
  REQUIRE(listen(listen_fd.fd, 4) == 0, "listen loopback");

  socklen_t len = sizeof(addr);
  REQUIRE(getsockname(listen_fd.fd, reinterpret_cast<sockaddr *>(&addr), &len) == 0,
          "getsockname");

  Fd client_fd(socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
  REQUIRE(client_fd.fd >= 0, "client socket");
  int crc = connect(client_fd.fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
  REQUIRE(crc == 0 || errno == EINPROGRESS, "connect loopback");

  Fd server_fd;
  for (int i = 0; i < 100 && server_fd.fd < 0; ++i) {
    pollfd pfd{listen_fd.fd, POLLIN, 0};
    poll(&pfd, 1, 50);
    int afd = accept4(listen_fd.fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (afd >= 0)
      server_fd = Fd(afd);
  }
  REQUIRE(server_fd.fd >= 0, "accept4 loopback");

  // Wait until client socket finishes TCP connect.
  pollfd cpfd{client_fd.fd, POLLOUT, 0};
  poll(&cpfd, 1, 1000);
  int so_err = 0;
  socklen_t slen = sizeof(so_err);
  REQUIRE(getsockopt(client_fd.fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) == 0,
          "getsockopt SO_ERROR");
  REQUIRE(so_err == 0, "TCP loopback connect error");

  set_nonblocking(server_fd.fd);
  set_nonblocking(client_fd.fd);
  return {std::move(server_fd), std::move(client_fd)};
}

struct HandshakeOutcome {
  TlsStepResult server{TlsStepResult::WantRead};
  TlsStepResult client{TlsStepResult::WantRead};
};

HandshakeOutcome drive_handshake(TlsChannel &server, TlsChannel &client,
                                 int max_iters = 200) {
  HandshakeOutcome out;
  for (int i = 0; i < max_iters; ++i) {
    if (out.server != TlsStepResult::Ok && out.server != TlsStepResult::Error &&
        out.server != TlsStepResult::Closed) {
      out.server = server.handshake_step();
    }
    if (out.client != TlsStepResult::Ok && out.client != TlsStepResult::Error &&
        out.client != TlsStepResult::Closed) {
      out.client = client.handshake_step();
    }

    bool s_done = (out.server == TlsStepResult::Ok ||
                   out.server == TlsStepResult::Error ||
                   out.server == TlsStepResult::Closed);
    bool c_done = (out.client == TlsStepResult::Ok ||
                   out.client == TlsStepResult::Error ||
                   out.client == TlsStepResult::Closed);
    if (s_done && c_done)
      break;

    pollfd pfds[2]{};
    pfds[0].fd = server.fd();
    pfds[0].events = static_cast<short>((server.want_read() ? POLLIN : 0) |
                                        (server.want_write() ? POLLOUT : 0));
    pfds[1].fd = client.fd();
    pfds[1].events = static_cast<short>((client.want_read() ? POLLIN : 0) |
                                        (client.want_write() ? POLLOUT : 0));
    poll(pfds, 2, 20);
  }
  return out;
}

bool exchange_payload(TlsChannel &sender, TlsChannel &receiver,
                      const std::string &payload, std::string &received) {
  received.clear();
  size_t sent = 0;
  std::vector<uint8_t> buf(4096);

  for (int iter = 0; iter < 500 && received.size() < payload.size(); ++iter) {
    if (sent < payload.size()) {
      auto wr = sender.write(std::span<const uint8_t>(
          reinterpret_cast<const uint8_t *>(payload.data() + sent),
          payload.size() - sent));
      if (wr.status == TlsStepResult::Ok) {
        sent += wr.bytes;
      } else if (wr.status != TlsStepResult::WantRead &&
                 wr.status != TlsStepResult::WantWrite) {
        return false;
      }
    }

    auto rd = receiver.read(std::span<uint8_t>(buf));
    if (rd.status == TlsStepResult::Ok) {
      received.append(reinterpret_cast<const char *>(buf.data()), rd.bytes);
      continue;
    } else if (rd.status != TlsStepResult::WantRead &&
               rd.status != TlsStepResult::WantWrite) {
      return false;
    }

    pollfd pfds[2]{};
    pfds[0].fd = sender.fd();
    pfds[0].events = static_cast<short>(
        (sent < payload.size() ? POLLOUT : 0) |
        (sender.want_read() ? POLLIN : 0) |
        (sender.want_write() ? POLLOUT : 0));
    pfds[1].fd = receiver.fd();
    pfds[1].events = static_cast<short>(POLLIN |
                                        (receiver.want_write() ? POLLOUT : 0));
    poll(pfds, 2, 20);
  }
  return received == payload;
}

// ---------------------------------------------------------------------------
// Test 1: Persistent HostIdentity generation, reload stability, 0600 perms
// ---------------------------------------------------------------------------
void test_host_identity() {
  TempDir tmp;
  fs::path state_dir = tmp.dir / "state";

  auto id1 = HostIdentity::load_or_create(state_dir.string(), "steam-machine1");
  CHECK(id1.fingerprint_hex.size() == 64, "fingerprint is 64 lowercase hex chars");
  CHECK(id1.short_id().size() == 16, "short_id is 16 chars");
  CHECK(id1.short_id() == id1.fingerprint_hex.substr(0, 16),
        "short_id matches fingerprint prefix");
  CHECK(spki_fingerprint_from_pubkey_pem(id1.public_key_pem) ==
            id1.fingerprint_hex,
        "SPKI fingerprint matches public key PEM");
  CHECK(fs::exists(state_dir / "host.key"), "host.key exists");
  CHECK(fs::exists(state_dir / "host.pub"), "host.pub exists");
  CHECK(fs::exists(state_dir / "host.crt"), "host.crt exists");

  struct stat st {};
  CHECK(stat((state_dir / "host.key").c_str(), &st) == 0, "stat host.key");
  CHECK((st.st_mode & 0777) == 0600, "host.key has strict mode 0600");

  // Reload stability: same fingerprint, key, pub, cert.
  auto id2 = HostIdentity::load_or_create(state_dir.string(), "steam-machine1");
  CHECK(id2.fingerprint_hex == id1.fingerprint_hex,
        "reload produces identical fingerprint");
  CHECK(id2.public_key_pem == id1.public_key_pem,
        "reload produces identical public_key_pem");
  CHECK(id2.private_key_pem == id1.private_key_pem,
        "reload produces identical private_key_pem");
  CHECK(id2.cert_pem == id1.cert_pem, "reload produces identical cert_pem");

  // Deleting host.pub and host.crt regenerates them cleanly from host.key.
  fs::remove(state_dir / "host.pub");
  fs::remove(state_dir / "host.crt");
  auto id3 = HostIdentity::load_or_create(state_dir.string(), "steam-machine1");
  CHECK(id3.fingerprint_hex == id1.fingerprint_hex,
        "regenerated pub/crt preserve fingerprint");
  CHECK(fs::exists(state_dir / "host.pub"), "host.pub regenerated");
  CHECK(fs::exists(state_dir / "host.crt"), "host.crt regenerated");

  // Loose permissions on host.key must be rejected.
  CHECK(chmod((state_dir / "host.key").c_str(), 0644) == 0,
        "chmod host.key to 0644 for negative test");
  bool threw_perms = false;
  try {
    (void)HostIdentity::load_or_create(state_dir.string(), "steam-machine1");
  } catch (const Problem &p) {
    threw_perms = (p.code == ErrorCode::Invalid);
  }
  CHECK(threw_perms, "host.key with 0644 permissions is rejected");
  chmod((state_dir / "host.key").c_str(), 0600);
}

// ---------------------------------------------------------------------------
// Test 2: Domain-separated Ed25519 sign & verify
// ---------------------------------------------------------------------------
void test_ed25519_signatures() {
  TempDir tmp;
  auto id_a = HostIdentity::load_or_create((tmp.dir / "a").string(), "host-a");
  auto id_b = HostIdentity::load_or_create((tmp.dir / "b").string(), "host-b");

  std::string payload = R"({"release_seq":42,"sha256":"deadbeef"})";
  auto sig = id_a.ed25519_sign("release-manifest", payload);
  CHECK(sig.size() == 64, "Ed25519 signature is 64 bytes");

  CHECK(HostIdentity::ed25519_verify(id_a.public_key_pem, "release-manifest",
                                     payload, sig),
        "valid signature verifies");

  // Wrong domain rejected.
  CHECK(!HostIdentity::ed25519_verify(id_a.public_key_pem, "mesh-config",
                                      payload, sig),
        "wrong domain rejected");

  // Tampered payload rejected.
  std::string tampered = payload;
  tampered[0] ^= 0x01;
  CHECK(!HostIdentity::ed25519_verify(id_a.public_key_pem, "release-manifest",
                                      tampered, sig),
        "tampered payload byte rejected");

  // Tampered signature byte rejected.
  auto bad_sig = sig;
  bad_sig[31] ^= 0x80;
  CHECK(!HostIdentity::ed25519_verify(id_a.public_key_pem, "release-manifest",
                                      payload, bad_sig),
        "tampered signature byte rejected");

  // Wrong key rejected.
  CHECK(!HostIdentity::ed25519_verify(id_b.public_key_pem, "release-manifest",
                                      payload, sig),
        "wrong public key rejected");

  // Domain separator NUL prevents prefix-concatenation ambiguity.
  auto sig_sep = id_a.ed25519_sign("a", std::string_view("b"));
  CHECK(!HostIdentity::ed25519_verify(id_a.public_key_pem, "ab",
                                      std::string_view(""), sig_sep),
        "NUL domain separator prevents ambiguity");

  // Invalid domain rejected.
  bool bad_domain_threw = false;
  try {
    (void)id_a.ed25519_sign("", payload);
  } catch (const Problem &) {
    bad_domain_threw = true;
  }
  CHECK(bad_domain_threw, "empty domain throws on sign");
  CHECK(!HostIdentity::ed25519_verify(id_a.public_key_pem, "", payload, sig),
        "empty domain returns false on verify");
}

// ---------------------------------------------------------------------------
// Test 3: KnownPeersStore invites, atomic single-use, expiry, revocation
// ---------------------------------------------------------------------------
void test_known_peers_store() {
  TempDir tmp;
  auto inviter =
      HostIdentity::load_or_create((tmp.dir / "inviter").string(), "steam");
  auto joiner =
      HostIdentity::load_or_create((tmp.dir / "joiner").string(), "chungus2");
  auto joiner2 =
      HostIdentity::load_or_create((tmp.dir / "joiner2").string(), "pop-os");

  auto store = KnownPeersStore::open((tmp.dir / "inviter").string(),
                                     inviter.fingerprint_hex);

  const uint64_t t0 = 1700000000000ULL;
  const uint64_t scopes = 0x1A5ULL;
  auto created = store.create_invite("chungus2", scopes, 60'000, t0);
  CHECK(!created.invite_id.empty(), "invite_id non-empty");
  CHECK(created.one_time_secret_hex.size() == 64, "secret is 256-bit hex");
  CHECK(created.inviter_fingerprint == inviter.fingerprint_hex,
        "inviter_fingerprint matches");
  CHECK(created.short_code.size() == 9 && created.short_code[4] == '-',
        "short_code formatted XXXX-XXXX");

  // File permissions must be 0600 and plaintext secret MUST NOT appear on disk.
  struct stat st {};
  CHECK(stat(store.path().c_str(), &st) == 0, "known_peers.json exists");
  CHECK((st.st_mode & 0777) == 0600, "known_peers.json has mode 0600");
  std::string on_disk = slurp_file(store.path());
  CHECK(on_disk.find(created.one_time_secret_hex) == std::string::npos,
        "plaintext invite secret is never persisted on disk");

  // Wrong secret rejected without consuming the invite.
  bool wrong_secret_rejected = false;
  try {
    (void)store.consume_invite(created.invite_id, "0000deadbeef",
                               joiner.public_key_pem, "chungus2",
                               {"100.64.0.2:7443"}, t0 + 1000);
  } catch (const Problem &p) {
    wrong_secret_rejected = (p.code == ErrorCode::Invalid);
  }
  CHECK(wrong_secret_rejected, "wrong invite secret rejected");

  // Valid consume succeeds and atomically pins peer.
  auto pinned = store.consume_invite(created.invite_id,
                                     created.one_time_secret_hex,
                                     joiner.public_key_pem, "chungus2",
                                     {"100.64.0.2:7443", "chungus2.lan:7443"},
                                     t0 + 2000);
  CHECK(pinned.fingerprint == joiner.fingerprint_hex,
        "pinned peer fingerprint matches joiner");
  CHECK(pinned.allowed_scopes == scopes, "pinned peer scopes match invite");
  CHECK(pinned.endpoints.size() == 2, "pinned peer endpoints preserved");
  CHECK(pinned.is_active(), "pinned peer is active");

  // Second consume of the same invite MUST fail (strict single-use).
  bool second_consume_failed = false;
  try {
    (void)store.consume_invite(created.invite_id, created.one_time_secret_hex,
                               joiner.public_key_pem, "chungus2",
                               {"100.64.0.2:7443"}, t0 + 2500);
  } catch (const Problem &p) {
    second_consume_failed = (p.code == ErrorCode::Invalid);
  }
  CHECK(second_consume_failed, "second consume_invite fails (single-use)");

  // Expired invite rejected.
  auto exp_invite = store.create_invite("pop-os", scopes, 5'000, t0);
  bool expired_rejected = false;
  try {
    (void)store.consume_invite(exp_invite.invite_id,
                               exp_invite.one_time_secret_hex,
                               joiner2.public_key_pem, "pop-os",
                               {"100.64.0.3:7443"}, t0 + 5'000);
  } catch (const Problem &p) {
    expired_rejected = (p.code == ErrorCode::Invalid);
  }
  CHECK(expired_rejected, "expired invite rejected at expires_at_ms");

  // Reload from disk preserves pinned peer and consumed invite state.
  auto reloaded = KnownPeersStore::open((tmp.dir / "inviter").string(),
                                        inviter.fingerprint_hex);
  auto active = reloaded.find_active_peer_by_fingerprint(joiner.fingerprint_hex);
  CHECK(active.has_value(), "reloaded store finds active pinned peer");
  CHECK(active && active->peer_id == pinned.peer_id,
        "reloaded peer_id matches");

  bool replay_after_reload_failed = false;
  try {
    (void)reloaded.consume_invite(created.invite_id,
                                  created.one_time_secret_hex,
                                  joiner2.public_key_pem, "pop-os",
                                  {"100.64.0.3:7443"}, t0 + 3000);
  } catch (const Problem &) {
    replay_after_reload_failed = true;
  }
  CHECK(replay_after_reload_failed,
        "consumed invite stays rejected after store reload");

  // Revoke peer and verify persistence across reload.
  CHECK(reloaded.revoke_peer(pinned.peer_id, t0 + 10'000),
        "revoke_peer returns true");
  CHECK(!reloaded.find_active_peer_by_fingerprint(joiner.fingerprint_hex)
             .has_value(),
        "revoked peer not returned by find_active_peer_by_fingerprint");

  auto reloaded2 = KnownPeersStore::open((tmp.dir / "inviter").string(),
                                         inviter.fingerprint_hex);
  CHECK(!reloaded2.find_active_peer_by_fingerprint(joiner.fingerprint_hex)
             .has_value(),
        "revocation persists across reload");
  auto found_revoked = reloaded2.find_peer(pinned.peer_id);
  CHECK(found_revoked.has_value() && found_revoked->is_revoked() &&
            found_revoked->revoked_at_ms == t0 + 10'000,
        "revoked_at_ms persisted accurately");
}

// ---------------------------------------------------------------------------
// Test 4: Real loopback mTLS 1.3 handshake, data exchange, rejection, revoke
// ---------------------------------------------------------------------------
void test_mtls_loopback() {
  TempDir tmp;
  auto server_id =
      HostIdentity::load_or_create((tmp.dir / "srv").string(), "server-host");
  auto client_id =
      HostIdentity::load_or_create((tmp.dir / "cli").string(), "client-host");
  auto rogue_id =
      HostIdentity::load_or_create((tmp.dir / "rogue").string(), "rogue-host");

  auto server_peers = KnownPeersStore::open((tmp.dir / "srv").string(),
                                            server_id.fingerprint_hex);
  server_peers.pin_peer("client-host", client_id.public_key_pem,
                        {"127.0.0.1:7443"}, 0xFF, 1700000000000ULL);

  auto server_ctx = MeshTlsContext::make_server(
      server_id, [&](std::string_view fp, std::string_view /*pub*/) {
        return server_peers.find_active_peer_by_fingerprint(fp).has_value();
      });

  auto client_ctx = MeshTlsContext::make_client(
      client_id, [&](std::string_view fp, std::string_view /*pub*/) {
        return fp == server_id.fingerprint_hex;
      });

  // 4a. Pinned Client <-> Pinned Server over non-blocking socketpair.
  {
    auto sp = make_nonblocking_socketpair();
    auto s_ch = server_ctx.accept(sp.server.fd);
    auto c_ch = client_ctx.connect(sp.client.fd);

    // Pre-handshake read/write must fail cleanly (no cleartext fallback).
    uint8_t dummy[8]{};
    CHECK(s_ch.read(dummy).status == TlsStepResult::Error,
          "read before handshake fails");
    CHECK(c_ch.write(dummy).status == TlsStepResult::Error,
          "write before handshake fails");

    auto hs = drive_handshake(s_ch, c_ch);
    CHECK(hs.server == TlsStepResult::Ok, "pinned server handshake succeeds");
    CHECK(hs.client == TlsStepResult::Ok, "pinned client handshake succeeds");
    CHECK(s_ch.handshake_done() && c_ch.handshake_done(),
          "both channels report handshake_done");
    CHECK(s_ch.protocol_version() == "TLSv1.3", "server negotiated TLSv1.3");
    CHECK(c_ch.protocol_version() == "TLSv1.3", "client negotiated TLSv1.3");
    CHECK(s_ch.peer_fingerprint() == client_id.fingerprint_hex,
          "server sees client SPKI fingerprint");
    CHECK(s_ch.peer_pubkey_pem() == client_id.public_key_pem,
          "server sees client pubkey PEM");
    CHECK(c_ch.peer_fingerprint() == server_id.fingerprint_hex,
          "client sees server SPKI fingerprint");
    CHECK(c_ch.peer_pubkey_pem() == server_id.public_key_pem,
          "client sees server pubkey PEM");

    // Bidirectional encrypted payload (including multi-KiB payload).
    std::string msg_c2s = "hello-encrypted-mesh-from-client";
    std::string got_s;
    CHECK(exchange_payload(c_ch, s_ch, msg_c2s, got_s),
          "client -> server encrypted payload matches");

    std::string msg_s2c(40 * 1024, '\0');
    for (size_t i = 0; i < msg_s2c.size(); ++i)
      msg_s2c[i] = static_cast<char>('A' + (i % 26));
    std::string got_c;
    CHECK(exchange_payload(s_ch, c_ch, msg_s2c, got_c),
          "server -> client 40 KiB encrypted payload matches");

    (void)c_ch.shutdown();
    (void)s_ch.shutdown();
  }

  // 4b. Pinned Client <-> Pinned Server over real non-blocking TCP loopback.
  {
    auto sp = make_nonblocking_tcp_loopback();
    auto s_ch = server_ctx.accept(sp.server.fd);
    auto c_ch = client_ctx.connect(sp.client.fd);

    auto hs = drive_handshake(s_ch, c_ch);
    CHECK(hs.server == TlsStepResult::Ok, "TCP loopback server handshake OK");
    CHECK(hs.client == TlsStepResult::Ok, "TCP loopback client handshake OK");
    CHECK(s_ch.peer_fingerprint() == client_id.fingerprint_hex,
          "TCP loopback server peer_fingerprint matches");
    CHECK(c_ch.peer_fingerprint() == server_id.fingerprint_hex,
          "TCP loopback client peer_fingerprint matches");

    std::string ping = "tcp-loopback-mtls-1.3-ping";
    std::string got;
    CHECK(exchange_payload(c_ch, s_ch, ping, got),
          "TCP loopback encrypted payload matches");
  }

  // 4c. Unpinned client rejected by server.
  {
    auto rogue_client_ctx = MeshTlsContext::make_client(
        rogue_id, [&](std::string_view fp, std::string_view /*pub*/) {
          return fp == server_id.fingerprint_hex;
        });

    auto sp = make_nonblocking_socketpair();
    auto s_ch = server_ctx.accept(sp.server.fd);
    auto c_ch = rogue_client_ctx.connect(sp.client.fd);

    auto hs = drive_handshake(s_ch, c_ch);
    CHECK(hs.server == TlsStepResult::Error,
          "unpinned client rejected by server during handshake");
    CHECK(!s_ch.handshake_done(),
          "server does not mark handshake_done for unpinned client");

    // In TLS 1.3, client may finish SSL_connect right after sending its cert
    // before receiving the server's bad_certificate alert; reading on client
    // must surface the server's rejection alert/error.
    if (hs.client == TlsStepResult::Ok) {
      std::array<uint8_t, 64> buf{};
      TlsStepResult client_io = TlsStepResult::WantRead;
      for (int i = 0; i < 50 && client_io == TlsStepResult::WantRead; ++i) {
        auto r = c_ch.read(buf);
        client_io = r.status;
        if (client_io == TlsStepResult::WantRead) {
          pollfd pfd{c_ch.fd(), POLLIN, 0};
          poll(&pfd, 1, 20);
        }
      }
      CHECK(client_io == TlsStepResult::Error ||
                client_io == TlsStepResult::Closed,
            "unpinned client receives alert/error from server");
    }
  }

  // 4d. Wrong-pin server rejected by client.
  {
    auto rogue_server_ctx = MeshTlsContext::make_server(
        rogue_id, [&](std::string_view /*fp*/, std::string_view /*pub*/) {
          return true;
        });

    auto sp = make_nonblocking_socketpair();
    auto s_ch = rogue_server_ctx.accept(sp.server.fd);
    auto c_ch = client_ctx.connect(sp.client.fd);

    auto hs = drive_handshake(s_ch, c_ch);
    CHECK(hs.client == TlsStepResult::Error,
          "client rejects wrong-pin server immediately");
    CHECK(!c_ch.handshake_done(),
          "client does not mark handshake_done for wrong-pin server");
    CHECK(hs.server == TlsStepResult::Error,
          "wrong-pin server handshake fails on client alert");
  }

  // 4e. Revoked peer immediately rejected on new handshake (same server_ctx).
  {
    CHECK(server_peers.revoke_peer(client_id.fingerprint_hex, 1700000099999ULL),
          "revoke pinned client");

    auto sp = make_nonblocking_socketpair();
    auto s_ch = server_ctx.accept(sp.server.fd);
    auto c_ch = client_ctx.connect(sp.client.fd);

    auto hs = drive_handshake(s_ch, c_ch);
    CHECK(hs.server == TlsStepResult::Error,
          "revoked client immediately rejected on new handshake");
    CHECK(!s_ch.handshake_done(),
          "server refuses revoked client");
  }

  // 4f. Cleartext bytes sent to mTLS server fail handshake (no cleartext fallback).
  {
    auto sp = make_nonblocking_socketpair();
    auto s_ch = server_ctx.accept(sp.server.fd);
    const char *plain = "GET / HTTP/1.1\r\nHost: evil\r\n\r\n";
    ssize_t wn = write(sp.client.fd, plain, strlen(plain));
    CHECK(wn > 0, "wrote cleartext bytes to socket");

    TlsStepResult st = TlsStepResult::WantRead;
    for (int i = 0; i < 20 && (st == TlsStepResult::WantRead ||
                               st == TlsStepResult::WantWrite);
         ++i) {
      st = s_ch.handshake_step();
      if (st == TlsStepResult::WantRead) {
        pollfd pfd{s_ch.fd(), POLLIN, 0};
        poll(&pfd, 1, 20);
      }
    }
    CHECK(st == TlsStepResult::Error,
          "mTLS server rejects cleartext HTTP input");
    CHECK(!s_ch.handshake_done(), "cleartext never completes handshake");
  }
}

} // namespace

int main() {
  test_host_identity();
  test_ed25519_signatures();
  test_known_peers_store();
  test_mtls_loopback();

  if (g_failures > 0) {
    std::cerr << "\nmesh_crypto_tests FAILED (" << g_failures
              << " failure(s))\n";
    return 1;
  }
  std::cout << "mesh_crypto_tests PASSED (all checks green)\n";
  return 0;
}
