#include "capnp_peer.hpp"

#include <bit>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include <capnp/message.h>
#include <capnp/serialize.h>
#include <kj/io.h>

#include "peer.capnp.h"

namespace omnibuf_bench_capnp {

struct LocationData {
  std::string region;
  std::string datacenter;
  std::string city;
  uint32_t rack = 0;
  float latitude = 0.0f;
  float longitude = 0.0f;
};

struct NeighborData {
  uint32_t peer_asn = 0;
  std::string router;
  uint32_t latency_us = 0;
  bool established = false;
};

struct PeerInput {
  uint32_t asn = 0;
  std::string router_id;
  bool active = false;
  uint64_t uptime_sec = 0;
  int32_t rssi_dbm = 0;
  double cpu_load = 0.0;
  std::vector<std::string> tags;
  std::vector<uint32_t> prefixes;
  LocationData location;
  std::vector<NeighborData> neighbors;
  uint64_t sequence = 0;
};

struct EncodeScratch {
  explicit EncodeScratch(size_t scratch_words) : words(scratch_words), stream(65536) {}
  std::vector<capnp::word> words;
  kj::VectorOutputStream stream;
};

namespace {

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

inline std::string_view text_view(capnp::Text::Reader r) noexcept {
  return std::string_view(r.cStr(), r.size());
}

PeerInput make_sample_data() {
  PeerInput p;
  p.asn = 64512;
  p.router_id = "edge-rtr-fra01.core.backbone.net";
  p.active = true;
  p.uptime_sec = 1849203;
  p.rssi_dbm = -62;
  p.cpu_load = 0.42875;
  p.tags = {"tier1", "ebgp", "eu-central", "ixp-de-cix"};
  p.prefixes = {167772160u, 172032000u, 3232235520u, 2886729728u, 134744072u, 134743040u};
  p.location = LocationData{
      .region = "eu-central-1",
      .datacenter = "FRA-Equinix-FR5",
      .city = "Frankfurt",
      .rack = 42,
      .latitude = 50.1109f,
      .longitude = 8.6821f,
  };
  p.neighbors = {
      NeighborData{3356, "ae0.fra1.level3.net", 850, true},
      NeighborData{1299, "ffm-b5-link.telia.net", 920, true},
      NeighborData{174, "be2040.ccr41.fra03.atlas.cogentco.com", 1120, true},
      NeighborData{2914, "ae-12.r24.frnkge08.de.bb.gin.ntt.net", 980, false},
  };
  p.sequence = 9876543210ULL;
  return p;
}

std::span<const uint8_t> encode_peer_impl(EncodeScratch& scratch, const PeerInput& p) {
  capnp::MallocMessageBuilder message(
      kj::arrayPtr(scratch.words.data(), scratch.words.size()));
  auto root = message.initRoot<PeerUpdate>();
  root.setAsn(p.asn);
  root.setRouterId(capnp::Text::Reader(p.router_id.data(), p.router_id.size()));
  root.setActive(p.active);
  root.setUptimeSec(p.uptime_sec);
  root.setRssiDbm(p.rssi_dbm);
  root.setCpuLoad(p.cpu_load);

  auto tags = root.initTags(static_cast<unsigned int>(p.tags.size()));
  for (unsigned int i = 0; i < p.tags.size(); ++i) {
    tags.set(i, capnp::Text::Reader(p.tags[i].data(), p.tags[i].size()));
  }

  auto prefixes = root.initPrefixes(static_cast<unsigned int>(p.prefixes.size()));
  for (unsigned int i = 0; i < p.prefixes.size(); ++i) {
    prefixes.set(i, p.prefixes[i]);
  }

  auto loc = root.initLocation();
  loc.setRegion(capnp::Text::Reader(p.location.region.data(), p.location.region.size()));
  loc.setDatacenter(capnp::Text::Reader(p.location.datacenter.data(), p.location.datacenter.size()));
  loc.setCity(capnp::Text::Reader(p.location.city.data(), p.location.city.size()));
  loc.setRack(p.location.rack);
  loc.setLatitude(p.location.latitude);
  loc.setLongitude(p.location.longitude);

  auto neighbors = root.initNeighbors(static_cast<unsigned int>(p.neighbors.size()));
  for (unsigned int i = 0; i < p.neighbors.size(); ++i) {
    const auto& src = p.neighbors[i];
    auto dst = neighbors[i];
    dst.setPeerAsn(src.peer_asn);
    dst.setRouter(capnp::Text::Reader(src.router.data(), src.router.size()));
    dst.setLatencyUs(src.latency_us);
    dst.setEstablished(src.established);
  }

  root.setSequence(p.sequence);

  scratch.stream.clear();
  capnp::writeMessage(scratch.stream, message);
  const auto out = scratch.stream.getArray();
  return std::span<const uint8_t>(out.begin(), out.size());
}

inline kj::ArrayPtr<const capnp::word> wire_as_words(std::span<const uint8_t> wire) noexcept {
  return kj::arrayPtr(reinterpret_cast<const capnp::word*>(wire.data()),
                      wire.size() / sizeof(capnp::word));
}

}  // namespace

void PeerInputDeleter::operator()(PeerInput* p) const noexcept { delete p; }
void EncodeScratchDeleter::operator()(EncodeScratch* p) const noexcept { delete p; }

PeerInputPtr make_sample_input() { return PeerInputPtr(new PeerInput(make_sample_data())); }

PeerInputPtr make_shifted_input() {
  PeerInput p = make_sample_data();
  p.location.datacenter = std::string(20480, 'd');
  p.neighbors[0].router = std::string(18432, 'n');
  return PeerInputPtr(new PeerInput(std::move(p)));
}

PeerInputPtr make_routing_32_input() {
  PeerInput p = make_sample_data();
  const auto base = p.neighbors;
  p.neighbors.clear();
  p.neighbors.reserve(base.size() * 8);
  for (int rep = 0; rep < 8; ++rep) {
    for (const auto& nb : base) {
      p.neighbors.push_back(nb);
    }
  }
  return PeerInputPtr(new PeerInput(std::move(p)));
}

EncodeScratchPtr make_encode_scratch(size_t scratch_words) {
  return EncodeScratchPtr(new EncodeScratch(scratch_words));
}

std::vector<uint8_t> encode_copy(const PeerInput& input) {
  EncodeScratch scratch(8192);
  const auto sp = encode_peer_impl(scratch, input);
  return std::vector<uint8_t>(sp.begin(), sp.end());
}

std::span<const uint8_t> encode_into(EncodeScratch& scratch, const PeerInput& input) {
  return encode_peer_impl(scratch, input);
}

bool decode_and_checksum(std::span<const uint8_t> wire, uint64_t& checksum_out) {
  if (wire.size() % sizeof(capnp::word) != 0 ||
      reinterpret_cast<uintptr_t>(wire.data()) % alignof(capnp::word) != 0) {
    return false;
  }
  capnp::FlatArrayMessageReader reader(wire_as_words(wire));
  const auto p = reader.getRoot<PeerUpdate>();

  uint64_t h = 0xcbf29ce484222325ULL;
  h = mix_u64(h, p.getAsn());
  h = mix_str(h, text_view(p.getRouterId()));
  h = mix_u64(h, p.getActive() ? 1ULL : 0ULL);
  h = mix_u64(h, p.getUptimeSec());
  h = mix_u64(h, static_cast<uint64_t>(static_cast<int64_t>(p.getRssiDbm())));
  h = mix_u64(h, std::bit_cast<uint64_t>(p.getCpuLoad()));

  const auto tags = p.getTags();
  h = mix_u64(h, tags.size());
  for (const auto t : tags) {
    h = mix_str(h, text_view(t));
  }

  const auto prefixes = p.getPrefixes();
  h = mix_u64(h, prefixes.size());
  for (const uint32_t pref : prefixes) {
    h = mix_u64(h, pref);
  }

  const bool has_loc = p.hasLocation();
  h = mix_u64(h, has_loc ? 1ULL : 0ULL);
  if (has_loc) {
    const auto loc = p.getLocation();
    h = mix_str(h, text_view(loc.getRegion()));
    h = mix_str(h, text_view(loc.getDatacenter()));
    h = mix_str(h, text_view(loc.getCity()));
    h = mix_u64(h, loc.getRack());
    h = mix_u64(h, std::bit_cast<uint32_t>(loc.getLatitude()));
    h = mix_u64(h, std::bit_cast<uint32_t>(loc.getLongitude()));
  }

  const auto neighbors = p.getNeighbors();
  h = mix_u64(h, neighbors.size());
  for (const auto nb : neighbors) {
    h = mix_u64(h, nb.getPeerAsn());
    h = mix_str(h, text_view(nb.getRouter()));
    h = mix_u64(h, nb.getLatencyUs());
    h = mix_u64(h, nb.getEstablished() ? 1ULL : 0ULL);
  }

  h = mix_u64(h, p.getSequence());
  checksum_out = h;
  return true;
}

bool decode_and_digest(std::span<const uint8_t> wire, uint64_t& digest_out) {
  capnp::FlatArrayMessageReader reader(wire_as_words(wire));
  const auto p = reader.getRoot<PeerUpdate>();

  const auto rtr_id = text_view(p.getRouterId());
  uint64_t d = static_cast<uint64_t>(p.getAsn()) ^ rtr_id.size() ^
               (rtr_id.empty() ? 0ULL : static_cast<uint8_t>(rtr_id[0])) ^
               (p.getActive() ? 1ULL : 0ULL) ^ p.getUptimeSec() ^
               static_cast<uint64_t>(static_cast<int64_t>(p.getRssiDbm())) ^
               std::bit_cast<uint64_t>(p.getCpuLoad()) ^ p.getSequence();

  const auto tags = p.getTags();
  d ^= tags.size();
  for (const auto t : tags) {
    const auto sv = text_view(t);
    d ^= sv.size();
    if (!sv.empty()) d ^= static_cast<uint8_t>(sv[0]);
  }

  const auto prefixes = p.getPrefixes();
  d ^= prefixes.size();
  for (const uint32_t pref : prefixes) {
    d ^= pref;
  }

  if (p.hasLocation()) {
    const auto loc = p.getLocation();
    const auto reg = text_view(loc.getRegion());
    const auto dc = text_view(loc.getDatacenter());
    const auto city = text_view(loc.getCity());
    d ^= reg.size() ^ dc.size() ^ city.size() ^ static_cast<uint64_t>(loc.getRack()) ^
         std::bit_cast<uint32_t>(loc.getLatitude()) ^ std::bit_cast<uint32_t>(loc.getLongitude());
    if (!reg.empty()) d ^= static_cast<uint8_t>(reg[0]);
    if (!dc.empty()) d ^= static_cast<uint8_t>(dc[0]);
    if (!city.empty()) d ^= static_cast<uint8_t>(city[0]);
  }

  const auto neighbors = p.getNeighbors();
  d ^= neighbors.size();
  for (const auto nb : neighbors) {
    const auto rtr = text_view(nb.getRouter());
    d ^= static_cast<uint64_t>(nb.getPeerAsn()) ^ rtr.size() ^
         static_cast<uint64_t>(nb.getLatencyUs()) ^ (nb.getEstablished() ? 1ULL : 0ULL);
    if (!rtr.empty()) d ^= static_cast<uint8_t>(rtr[0]);
  }

  digest_out = d;
  return true;
}

bool lookup_city(std::span<const uint8_t> wire, std::string_view& city_out) {
  capnp::FlatArrayMessageReader reader(wire_as_words(wire));
  const auto root = reader.getRoot<PeerUpdate>();
  if (!root.hasLocation()) {
    return false;
  }
  const auto city = root.getLocation().getCity();
  city_out = std::string_view(city.cStr(), city.size());
  return true;
}

std::span<const uint8_t> mutate_sequence(EncodeScratch& scratch, std::span<const uint8_t> wire) {
  capnp::FlatArrayMessageReader reader(wire_as_words(wire));
  const auto src = reader.getRoot<PeerUpdate>();
  if (!src.hasLocation() || text_view(src.getLocation().getCity()) != "Frankfurt") {
    return {};
  }

  capnp::MallocMessageBuilder message(
      kj::arrayPtr(scratch.words.data(), scratch.words.size()));
  message.setRoot(src);
  auto dst = message.getRoot<PeerUpdate>();
  dst.setSequence(src.getSequence() + 1ULL);

  scratch.stream.clear();
  capnp::writeMessage(scratch.stream, message);
  const auto out = scratch.stream.getArray();
  return std::span<const uint8_t>(out.begin(), out.size());
}

std::span<const uint8_t> mutate_embedded_grow(EncodeScratch& scratch,
                                              std::span<const uint8_t> wire,
                                              std::string_view grown_dc) {
  capnp::FlatArrayMessageReader reader(wire_as_words(wire));
  const auto src = reader.getRoot<PeerUpdate>();
  if (!src.hasLocation()) {
    return {};
  }

  capnp::MallocMessageBuilder message(
      kj::arrayPtr(scratch.words.data(), scratch.words.size()));
  message.setRoot(src);
  auto dst = message.getRoot<PeerUpdate>();
  dst.getLocation().setDatacenter(capnp::Text::Reader(grown_dc.data(), grown_dc.size()));

  scratch.stream.clear();
  capnp::writeMessage(scratch.stream, message);
  const auto out = scratch.stream.getArray();
  return std::span<const uint8_t>(out.begin(), out.size());
}

}  // namespace omnibuf_bench_capnp
