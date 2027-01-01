#include "avro_peer.hpp"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>

#include "avro/Decoder.hh"
#include "avro/Encoder.hh"
#include "avro/Specific.hh"
#include "avro/Stream.hh"
#include "peer_avro.hh"

namespace omnibuf_bench_avro {

namespace {

class VectorOutputStream final : public avro::OutputStream {
 public:
  explicit VectorOutputStream(size_t initial_cap = 65536) : buf_(initial_cap) {}

  void reset() noexcept { pos_ = 0; }

  bool next(uint8_t** data, size_t* len) override {
    if (pos_ >= buf_.size()) {
      buf_.resize(std::max<size_t>(4096, buf_.size() * 2));
    }
    *data = buf_.data() + pos_;
    *len = buf_.size() - pos_;
    pos_ = buf_.size();
    return true;
  }

  void backup(size_t len) override { pos_ = (len <= pos_) ? (pos_ - len) : 0; }

  uint64_t byteCount() const override { return pos_; }

  void flush() override {}

  std::span<const uint8_t> view() const noexcept {
    return std::span<const uint8_t>(buf_.data(), pos_);
  }

 private:
  std::vector<uint8_t> buf_;
  size_t pos_ = 0;
};

class SpanInputStream final : public avro::InputStream {
 public:
  void reset(std::span<const uint8_t> sp) noexcept {
    data_ = sp.data();
    size_ = sp.size();
    pos_ = 0;
  }

  bool next(const uint8_t** data, size_t* len) override {
    if (pos_ >= size_) {
      return false;
    }
    *data = data_ + pos_;
    *len = size_ - pos_;
    pos_ = size_;
    return true;
  }

  void backup(size_t len) override { pos_ = (len <= pos_) ? (pos_ - len) : 0; }

  void skip(size_t len) override { pos_ = std::min(size_, pos_ + len); }

  size_t byteCount() const override { return pos_; }

 private:
  const uint8_t* data_ = nullptr;
  size_t size_ = 0;
  size_t pos_ = 0;
};

inline uint64_t mix_u64(uint64_t h, uint64_t v) noexcept {
  h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
  return h;
}

inline uint64_t mix_str(uint64_t h, std::string_view s) noexcept {
  h = mix_u64(h, s.size());
  uint64_t fnv = 14695981039346656037ULL;
  for (unsigned char c : s) {
    fnv ^= static_cast<uint64_t>(c);
    fnv *= 1099511628211ULL;
  }
  return mix_u64(h, fnv);
}

uint64_t compute_checksum(const avro_bench::PeerUpdate& p) noexcept {
  uint64_t h = 0xcbf29ce484222325ULL;
  h = mix_u64(h, static_cast<uint32_t>(p.asn));
  h = mix_str(h, p.router_id);
  h = mix_u64(h, p.active ? 1ULL : 0ULL);
  h = mix_u64(h, static_cast<uint64_t>(p.uptime_sec));
  h = mix_u64(h, static_cast<uint64_t>(static_cast<int64_t>(p.rssi_dbm)));
  h = mix_u64(h, std::bit_cast<uint64_t>(p.cpu_load));

  h = mix_u64(h, p.tags.size());
  for (const auto& t : p.tags) {
    h = mix_str(h, t);
  }

  h = mix_u64(h, p.prefixes.size());
  for (int32_t pref : p.prefixes) {
    h = mix_u64(h, static_cast<uint32_t>(pref));
  }

  h = mix_u64(h, 1ULL);
  h = mix_str(h, p.location.region);
  h = mix_str(h, p.location.datacenter);
  h = mix_str(h, p.location.city);
  h = mix_u64(h, static_cast<uint32_t>(p.location.rack));
  h = mix_u64(h, std::bit_cast<uint32_t>(p.location.latitude));
  h = mix_u64(h, std::bit_cast<uint32_t>(p.location.longitude));

  h = mix_u64(h, p.neighbors.size());
  for (const auto& nb : p.neighbors) {
    h = mix_u64(h, static_cast<uint32_t>(nb.peer_asn));
    h = mix_str(h, nb.router);
    h = mix_u64(h, static_cast<uint32_t>(nb.latency_us));
    h = mix_u64(h, nb.established ? 1ULL : 0ULL);
  }

  h = mix_u64(h, static_cast<uint64_t>(p.sequence));
  return h;
}

uint64_t compute_digest(const avro_bench::PeerUpdate& p) noexcept {
  uint64_t d = static_cast<uint64_t>(static_cast<uint32_t>(p.asn)) ^ p.router_id.size() ^
               (p.active ? 1ULL : 0ULL) ^ static_cast<uint64_t>(p.uptime_sec) ^
               static_cast<uint64_t>(static_cast<int64_t>(p.rssi_dbm)) ^
               std::bit_cast<uint64_t>(p.cpu_load) ^ p.tags.size() ^ p.prefixes.size() ^
               p.neighbors.size() ^ static_cast<uint64_t>(p.sequence);
  d ^= p.location.region.size() ^ p.location.datacenter.size() ^ p.location.city.size() ^
       static_cast<uint64_t>(static_cast<uint32_t>(p.location.rack)) ^
       std::bit_cast<uint32_t>(p.location.latitude) ^
       std::bit_cast<uint32_t>(p.location.longitude);
  for (const auto& t : p.tags) {
    d ^= t.size();
  }
  for (int32_t pref : p.prefixes) {
    d ^= static_cast<uint32_t>(pref);
  }
  for (const auto& nb : p.neighbors) {
    d ^= static_cast<uint64_t>(static_cast<uint32_t>(nb.peer_asn)) ^ nb.router.size() ^
         static_cast<uint64_t>(static_cast<uint32_t>(nb.latency_us)) ^
         (nb.established ? 1ULL : 0ULL);
  }
  return d;
}

avro_bench::PeerUpdate make_sample_data() {
  avro_bench::PeerUpdate p;
  p.asn = static_cast<int32_t>(64512u);
  p.router_id = "edge-rtr-fra01.core.backbone.net";
  p.active = true;
  p.uptime_sec = 1849203LL;
  p.rssi_dbm = -62;
  p.cpu_load = 0.42875;
  p.tags = {"tier1", "ebgp", "eu-central", "ixp-de-cix"};
  p.prefixes = {
      static_cast<int32_t>(167772160u),
      static_cast<int32_t>(172032000u),
      static_cast<int32_t>(3232235520u),
      static_cast<int32_t>(2886729728u),
      static_cast<int32_t>(134744072u),
      static_cast<int32_t>(134743040u),
  };
  p.location.region = "eu-central-1";
  p.location.datacenter = "FRA-Equinix-FR5";
  p.location.city = "Frankfurt";
  p.location.rack = 42;
  p.location.latitude = 50.1109f;
  p.location.longitude = 8.6821f;

  auto add_nb = [&](uint32_t asn, const char* router, uint32_t lat, bool est) {
    avro_bench::Neighbor nb;
    nb.peer_asn = static_cast<int32_t>(asn);
    nb.router = router;
    nb.latency_us = static_cast<int32_t>(lat);
    nb.established = est;
    p.neighbors.push_back(std::move(nb));
  };
  add_nb(3356, "ae0.fra1.level3.net", 850, true);
  add_nb(1299, "ffm-b5-link.telia.net", 920, true);
  add_nb(174, "be2040.ccr41.fra03.atlas.cogentco.com", 1120, true);
  add_nb(2914, "ae-12.r24.frnkge08.de.bb.gin.ntt.net", 980, false);

  p.sequence = 9876543210LL;
  return p;
}

}  // namespace

struct PeerHandle {
  avro_bench::PeerUpdate msg;
};

struct CodecScratch {
  CodecScratch()
      : enc(avro::binaryEncoder()), dec(avro::binaryDecoder()), out(65536) {}
  avro::EncoderPtr enc;
  avro::DecoderPtr dec;
  VectorOutputStream out;
  SpanInputStream in;
  avro_bench::PeerUpdate msg;
};

void PeerHandleDeleter::operator()(PeerHandle* p) const noexcept { delete p; }
void CodecScratchDeleter::operator()(CodecScratch* p) const noexcept { delete p; }

PeerHandlePtr make_sample_handle() { return PeerHandlePtr(new PeerHandle{make_sample_data()}); }

PeerHandlePtr make_shifted_handle() {
  avro_bench::PeerUpdate p = make_sample_data();
  p.location.datacenter = std::string(20480, 'd');
  p.neighbors[0].router = std::string(18432, 'n');
  return PeerHandlePtr(new PeerHandle{std::move(p)});
}

PeerHandlePtr make_routing_32_handle() {
  avro_bench::PeerUpdate p = make_sample_data();
  const auto base = p.neighbors;
  p.neighbors.clear();
  p.neighbors.reserve(base.size() * 8);
  for (int rep = 0; rep < 8; ++rep) {
    for (const auto& nb : base) {
      p.neighbors.push_back(nb);
    }
  }
  return PeerHandlePtr(new PeerHandle{std::move(p)});
}

CodecScratchPtr make_scratch() { return CodecScratchPtr(new CodecScratch()); }

std::vector<uint8_t> encode_copy(const PeerHandle& handle) {
  CodecScratch scratch;
  const auto sp = encode_into(scratch, handle);
  return std::vector<uint8_t>(sp.begin(), sp.end());
}

std::span<const uint8_t> encode_into(CodecScratch& scratch, const PeerHandle& handle) {
  scratch.out.reset();
  scratch.enc->init(scratch.out);
  avro::encode(*scratch.enc, handle.msg);
  scratch.enc->flush();
  return scratch.out.view();
}

bool decode_and_checksum(std::span<const uint8_t> wire, uint64_t& checksum_out) {
  try {
    SpanInputStream in;
    in.reset(wire);
    auto dec = avro::binaryDecoder();
    dec->init(in);
    avro_bench::PeerUpdate msg;
    avro::decode(*dec, msg);
    checksum_out = compute_checksum(msg);
    return true;
  } catch (...) {
    return false;
  }
}

bool decode_and_digest(CodecScratch& scratch, std::span<const uint8_t> wire, uint64_t& digest_out) {
  try {
    scratch.dec->init(scratch.in);
    scratch.in.reset(wire);
    avro::decode(*scratch.dec, scratch.msg);
    digest_out = compute_digest(scratch.msg);
    return true;
  } catch (...) {
    return false;
  }
}

bool lookup_city(CodecScratch& scratch, std::span<const uint8_t> wire, std::string& city_out) {
  try {
    scratch.dec->init(scratch.in);
    scratch.in.reset(wire);
    (void)scratch.dec->decodeInt();     // asn
    scratch.dec->skipString();          // router_id
    (void)scratch.dec->decodeBool();    // active
    (void)scratch.dec->decodeLong();    // uptime_sec
    (void)scratch.dec->decodeInt();     // rssi_dbm
    (void)scratch.dec->decodeDouble();  // cpu_load
    for (size_t n = scratch.dec->arrayStart(); n != 0; n = scratch.dec->arrayNext()) {
      for (size_t i = 0; i < n; ++i) {
        scratch.dec->skipString();
      }
    }
    for (size_t n = scratch.dec->arrayStart(); n != 0; n = scratch.dec->arrayNext()) {
      for (size_t i = 0; i < n; ++i) {
        (void)scratch.dec->decodeInt();
      }
    }
    scratch.dec->skipString();  // location.region
    scratch.dec->skipString();  // location.datacenter
    scratch.dec->decodeString(city_out);
    return true;
  } catch (...) {
    return false;
  }
}

std::span<const uint8_t> mutate_sequence(CodecScratch& scratch, std::span<const uint8_t> wire) {
  try {
    scratch.dec->init(scratch.in);
    scratch.in.reset(wire);
    avro::decode(*scratch.dec, scratch.msg);
    if (scratch.msg.location.city != "Frankfurt") {
      return {};
    }
    scratch.msg.sequence += 1LL;
    scratch.enc->init(scratch.out);
    scratch.out.reset();
    avro::encode(*scratch.enc, scratch.msg);
    scratch.enc->flush();
    return scratch.out.view();
  } catch (...) {
    return {};
  }
}

std::span<const uint8_t> mutate_embedded_grow(CodecScratch& scratch,
                                              std::span<const uint8_t> wire,
                                              std::string_view grown_dc) {
  try {
    scratch.dec->init(scratch.in);
    scratch.in.reset(wire);
    avro::decode(*scratch.dec, scratch.msg);
    scratch.msg.location.datacenter.assign(grown_dc.data(), grown_dc.size());
    scratch.enc->init(scratch.out);
    scratch.out.reset();
    avro::encode(*scratch.enc, scratch.msg);
    scratch.enc->flush();
    return scratch.out.view();
  } catch (...) {
    return {};
  }
}

}  // namespace omnibuf_bench_avro
