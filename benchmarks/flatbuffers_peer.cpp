#include "flatbuffers_peer.hpp"

#include <bit>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "peer_generated.h"

namespace omnibuf_bench_fb {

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

struct BuilderScratch {
  explicit BuilderScratch(size_t cap) : builder(cap) {
    neighbor_offs.reserve(64);
    tag_offs.reserve(16);
  }
  flatbuffers::FlatBufferBuilder builder;
  std::vector<flatbuffers::Offset<omnibuf::bench::Neighbor>> neighbor_offs;
  std::vector<flatbuffers::Offset<flatbuffers::String>> tag_offs;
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

inline std::string_view fb_str_view(const flatbuffers::String* s) noexcept {
  if (s == nullptr) {
    return {};
  }
  return std::string_view(s->c_str(), s->size());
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

std::span<const uint8_t> encode_peer_impl(BuilderScratch& scratch, const PeerInput& p) {
  auto& b = scratch.builder;
  b.Clear();

  // 1. Location
  const auto reg_off = b.CreateString(p.location.region);
  const auto dc_off = b.CreateString(p.location.datacenter);
  const auto city_off = b.CreateString(p.location.city);
  const auto loc_off = omnibuf::bench::CreateLocation(
      b, reg_off, dc_off, city_off, p.location.rack, p.location.latitude, p.location.longitude);

  // 2. Neighbors (match bottom-up order)
  scratch.neighbor_offs.resize(p.neighbors.size());
  for (size_t i = p.neighbors.size(); i-- > 0;) {
    const auto& nb = p.neighbors[i];
    const auto rtr_off = b.CreateString(nb.router);
    scratch.neighbor_offs[i] =
        omnibuf::bench::CreateNeighbor(b, nb.peer_asn, rtr_off, nb.latency_us, nb.established);
  }
  const auto neigh_vec_off = b.CreateVector(scratch.neighbor_offs);

  // 3. Tags
  scratch.tag_offs.resize(p.tags.size());
  for (size_t i = p.tags.size(); i-- > 0;) {
    scratch.tag_offs[i] = b.CreateString(p.tags[i]);
  }
  const auto tags_vec_off = b.CreateVector(scratch.tag_offs);

  // 4. Prefixes
  const auto pref_vec_off = b.CreateVector(p.prefixes);

  // 5. RouterID and root PeerUpdate
  const auto rtr_id_off = b.CreateString(p.router_id);
  const auto root = omnibuf::bench::CreatePeerUpdate(
      b, p.asn, rtr_id_off, p.active, p.uptime_sec, p.rssi_dbm, p.cpu_load, tags_vec_off,
      pref_vec_off, loc_off, neigh_vec_off, p.sequence);
  b.Finish(root);
  return std::span<const uint8_t>(b.GetBufferPointer(), b.GetSize());
}

}  // namespace

void PeerInputDeleter::operator()(PeerInput* p) const noexcept { delete p; }
void BuilderScratchDeleter::operator()(BuilderScratch* p) const noexcept { delete p; }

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

BuilderScratchPtr make_builder_scratch(size_t initial_capacity) {
  return BuilderScratchPtr(new BuilderScratch(initial_capacity));
}

std::vector<uint8_t> encode_copy(const PeerInput& input) {
  BuilderScratch scratch(1024);
  const auto sp = encode_peer_impl(scratch, input);
  return std::vector<uint8_t>(sp.begin(), sp.end());
}

std::span<const uint8_t> encode_into(BuilderScratch& scratch, const PeerInput& input) {
  return encode_peer_impl(scratch, input);
}

bool decode_and_checksum(std::span<const uint8_t> wire, uint64_t& checksum_out) {
  flatbuffers::Verifier verifier(wire.data(), wire.size());
  if (!omnibuf::bench::VerifyPeerUpdateBuffer(verifier)) {
    return false;
  }
  const auto* p = omnibuf::bench::GetPeerUpdate(wire.data());
  if (p == nullptr) {
    return false;
  }

  uint64_t h = 0xcbf29ce484222325ULL;
  h = mix_u64(h, p->asn());
  h = mix_str(h, fb_str_view(p->router_id()));
  h = mix_u64(h, p->active() ? 1ULL : 0ULL);
  h = mix_u64(h, p->uptime_sec());
  h = mix_u64(h, static_cast<uint64_t>(static_cast<int64_t>(p->rssi_dbm())));
  h = mix_u64(h, std::bit_cast<uint64_t>(p->cpu_load()));

  const auto* tags = p->tags();
  const size_t tlen = tags ? tags->size() : 0;
  h = mix_u64(h, tlen);
  for (size_t i = 0; i < tlen; ++i) {
    h = mix_str(h, fb_str_view(tags->Get(static_cast<flatbuffers::uoffset_t>(i))));
  }

  const auto* prefixes = p->prefixes();
  const size_t plen = prefixes ? prefixes->size() : 0;
  h = mix_u64(h, plen);
  for (size_t i = 0; i < plen; ++i) {
    h = mix_u64(h, prefixes->Get(static_cast<flatbuffers::uoffset_t>(i)));
  }

  const auto* loc = p->location();
  h = mix_u64(h, loc != nullptr ? 1ULL : 0ULL);
  if (loc != nullptr) {
    h = mix_str(h, fb_str_view(loc->region()));
    h = mix_str(h, fb_str_view(loc->datacenter()));
    h = mix_str(h, fb_str_view(loc->city()));
    h = mix_u64(h, loc->rack());
    h = mix_u64(h, std::bit_cast<uint32_t>(loc->latitude()));
    h = mix_u64(h, std::bit_cast<uint32_t>(loc->longitude()));
  }

  const auto* neighbors = p->neighbors();
  const size_t nlen = neighbors ? neighbors->size() : 0;
  h = mix_u64(h, nlen);
  for (size_t i = 0; i < nlen; ++i) {
    const auto* nb = neighbors->Get(static_cast<flatbuffers::uoffset_t>(i));
    h = mix_u64(h, nb->peer_asn());
    h = mix_str(h, fb_str_view(nb->router()));
    h = mix_u64(h, nb->latency_us());
    h = mix_u64(h, nb->established() ? 1ULL : 0ULL);
  }

  h = mix_u64(h, p->sequence());
  checksum_out = h;
  return true;
}

bool decode_and_digest(std::span<const uint8_t> wire, uint64_t& digest_out) {
  flatbuffers::Verifier verifier(wire.data(), wire.size());
  if (!omnibuf::bench::VerifyPeerUpdateBuffer(verifier)) {
    return false;
  }
  const auto* p = omnibuf::bench::GetPeerUpdate(wire.data());
  if (p == nullptr) {
    return false;
  }

  const auto rtr_id = fb_str_view(p->router_id());
  uint64_t d = static_cast<uint64_t>(p->asn()) ^ rtr_id.size() ^
               (rtr_id.empty() ? 0ULL : static_cast<uint8_t>(rtr_id[0])) ^
               (p->active() ? 1ULL : 0ULL) ^ p->uptime_sec() ^
               static_cast<uint64_t>(static_cast<int64_t>(p->rssi_dbm())) ^
               std::bit_cast<uint64_t>(p->cpu_load()) ^ p->sequence();

  if (const auto* tags = p->tags()) {
    d ^= tags->size();
    for (const auto* t : *tags) {
      const auto sv = fb_str_view(t);
      d ^= sv.size();
      if (!sv.empty()) {
        d ^= static_cast<uint8_t>(sv[0]);
      }
    }
  }
  if (const auto* prefixes = p->prefixes()) {
    d ^= prefixes->size();
    for (uint32_t pref : *prefixes) {
      d ^= pref;
    }
  }
  if (const auto* loc = p->location()) {
    const auto reg = fb_str_view(loc->region());
    const auto dc = fb_str_view(loc->datacenter());
    const auto city = fb_str_view(loc->city());
    d ^= reg.size() ^ dc.size() ^ city.size() ^ static_cast<uint64_t>(loc->rack()) ^
         std::bit_cast<uint32_t>(loc->latitude()) ^ std::bit_cast<uint32_t>(loc->longitude());
    if (!reg.empty()) d ^= static_cast<uint8_t>(reg[0]);
    if (!dc.empty()) d ^= static_cast<uint8_t>(dc[0]);
    if (!city.empty()) d ^= static_cast<uint8_t>(city[0]);
  }
  if (const auto* neighbors = p->neighbors()) {
    d ^= neighbors->size();
    for (const auto* nb : *neighbors) {
      const auto rtr = fb_str_view(nb->router());
      d ^= static_cast<uint64_t>(nb->peer_asn()) ^ rtr.size() ^
           static_cast<uint64_t>(nb->latency_us()) ^ (nb->established() ? 1ULL : 0ULL);
      if (!rtr.empty()) d ^= static_cast<uint8_t>(rtr[0]);
    }
  }
  digest_out = d;
  return true;
}

bool lookup_city(std::span<const uint8_t> wire, std::string_view& city_out) {
  const auto* p = omnibuf::bench::GetPeerUpdate(wire.data());
  if (p == nullptr) {
    return false;
  }
  const auto* loc = p->location();
  if (loc == nullptr) {
    return false;
  }
  const auto* city = loc->city();
  if (city == nullptr) {
    return false;
  }
  city_out = std::string_view(city->c_str(), city->size());
  return true;
}

std::span<const uint8_t> mutate_sequence(BuilderScratch& scratch, std::span<const uint8_t> wire) {
  const auto* p = omnibuf::bench::GetPeerUpdate(wire.data());
  if (p == nullptr || p->location() == nullptr || fb_str_view(p->location()->city()) != "Frankfurt") {
    return {};
  }

  auto& b = scratch.builder;
  b.Clear();

  const auto* loc = p->location();
  const auto reg_off = b.CreateString(fb_str_view(loc->region()));
  const auto dc_off = b.CreateString(fb_str_view(loc->datacenter()));
  const auto city_off = b.CreateString(fb_str_view(loc->city()));
  const auto loc_off = omnibuf::bench::CreateLocation(
      b, reg_off, dc_off, city_off, loc->rack(), loc->latitude(), loc->longitude());

  const auto* neighbors = p->neighbors();
  const size_t nlen = neighbors ? neighbors->size() : 0;
  scratch.neighbor_offs.resize(nlen);
  for (size_t i = nlen; i-- > 0;) {
    const auto* nb = neighbors->Get(static_cast<flatbuffers::uoffset_t>(i));
    const auto rtr_off = b.CreateString(fb_str_view(nb->router()));
    scratch.neighbor_offs[i] = omnibuf::bench::CreateNeighbor(
        b, nb->peer_asn(), rtr_off, nb->latency_us(), nb->established());
  }
  const auto neigh_vec_off = b.CreateVector(scratch.neighbor_offs);

  const auto* tags = p->tags();
  const size_t tlen = tags ? tags->size() : 0;
  scratch.tag_offs.resize(tlen);
  for (size_t i = tlen; i-- > 0;) {
    scratch.tag_offs[i] = b.CreateString(fb_str_view(tags->Get(static_cast<flatbuffers::uoffset_t>(i))));
  }
  const auto tags_vec_off = b.CreateVector(scratch.tag_offs);

  const auto* prefixes = p->prefixes();
  const auto pref_vec_off =
      prefixes ? b.CreateVector(prefixes->data(), prefixes->size()) : b.CreateVector<uint32_t>({});

  const auto rtr_id_off = b.CreateString(fb_str_view(p->router_id()));
  const auto root = omnibuf::bench::CreatePeerUpdate(
      b, p->asn(), rtr_id_off, p->active(), p->uptime_sec(), p->rssi_dbm(), p->cpu_load(),
      tags_vec_off, pref_vec_off, loc_off, neigh_vec_off, p->sequence() + 1ULL);
  b.Finish(root);
  return std::span<const uint8_t>(b.GetBufferPointer(), b.GetSize());
}

std::span<const uint8_t> mutate_embedded_grow(BuilderScratch& scratch,
                                              std::span<const uint8_t> wire,
                                              std::string_view grown_dc) {
  const auto* p = omnibuf::bench::GetPeerUpdate(wire.data());
  if (p == nullptr || p->location() == nullptr) {
    return {};
  }

  auto& b = scratch.builder;
  b.Clear();

  const auto* loc = p->location();
  const auto reg_off = b.CreateString(fb_str_view(loc->region()));
  const auto dc_off = b.CreateString(grown_dc.data(), grown_dc.size());
  const auto city_off = b.CreateString(fb_str_view(loc->city()));
  const auto loc_off = omnibuf::bench::CreateLocation(
      b, reg_off, dc_off, city_off, loc->rack(), loc->latitude(), loc->longitude());

  const auto* neighbors = p->neighbors();
  const size_t nlen = neighbors ? neighbors->size() : 0;
  scratch.neighbor_offs.resize(nlen);
  for (size_t i = nlen; i-- > 0;) {
    const auto* nb = neighbors->Get(static_cast<flatbuffers::uoffset_t>(i));
    const auto rtr_off = b.CreateString(fb_str_view(nb->router()));
    scratch.neighbor_offs[i] = omnibuf::bench::CreateNeighbor(
        b, nb->peer_asn(), rtr_off, nb->latency_us(), nb->established());
  }
  const auto neigh_vec_off = b.CreateVector(scratch.neighbor_offs);

  const auto* tags = p->tags();
  const size_t tlen = tags ? tags->size() : 0;
  scratch.tag_offs.resize(tlen);
  for (size_t i = tlen; i-- > 0;) {
    scratch.tag_offs[i] = b.CreateString(fb_str_view(tags->Get(static_cast<flatbuffers::uoffset_t>(i))));
  }
  const auto tags_vec_off = b.CreateVector(scratch.tag_offs);

  const auto* prefixes = p->prefixes();
  const auto pref_vec_off =
      prefixes ? b.CreateVector(prefixes->data(), prefixes->size()) : b.CreateVector<uint32_t>({});

  const auto rtr_id_off = b.CreateString(fb_str_view(p->router_id()));
  const auto root = omnibuf::bench::CreatePeerUpdate(
      b, p->asn(), rtr_id_off, p->active(), p->uptime_sec(), p->rssi_dbm(), p->cpu_load(),
      tags_vec_off, pref_vec_off, loc_off, neigh_vec_off, p->sequence());
  b.Finish(root);
  return std::span<const uint8_t>(b.GetBufferPointer(), b.GetSize());
}

}  // namespace omnibuf_bench_fb
