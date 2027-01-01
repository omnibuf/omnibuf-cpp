#include "msgpack_peer.hpp"

#include <bit>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <msgpack.hpp>

namespace omnibuf_bench_msgpack {

struct LocationMsg {
  std::string region;
  std::string datacenter;
  std::string city;
  uint32_t rack = 0;
  float latitude = 0.0f;
  float longitude = 0.0f;

  MSGPACK_DEFINE_MAP(region, datacenter, city, rack, latitude, longitude)
};

struct NeighborMsg {
  uint32_t peer_asn = 0;
  std::string router;
  uint32_t latency_us = 0;
  bool established = false;

  MSGPACK_DEFINE_MAP(peer_asn, router, latency_us, established)
};

struct PeerUpdateMsg {
  uint32_t asn = 0;
  std::string router_id;
  bool active = false;
  uint64_t uptime_sec = 0;
  int32_t rssi_dbm = 0;
  double cpu_load = 0.0;
  std::vector<std::string> tags;
  std::vector<uint32_t> prefixes;
  LocationMsg location;
  std::vector<NeighborMsg> neighbors;
  uint64_t sequence = 0;

  MSGPACK_DEFINE_MAP(asn,
                     router_id,
                     active,
                     uptime_sec,
                     rssi_dbm,
                     cpu_load,
                     tags,
                     prefixes,
                     location,
                     neighbors,
                     sequence)
};

struct PeerHandle {
  PeerUpdateMsg msg;
};

struct CodecScratch {
  CodecScratch() : sbuf(65536) {}
  msgpack::sbuffer sbuf;
  msgpack::zone zone;
  PeerUpdateMsg msg;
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

uint64_t compute_checksum(const PeerUpdateMsg& p) noexcept {
  uint64_t h = 0xcbf29ce484222325ULL;
  h = mix_u64(h, p.asn);
  h = mix_str(h, p.router_id);
  h = mix_u64(h, p.active ? 1ULL : 0ULL);
  h = mix_u64(h, p.uptime_sec);
  h = mix_u64(h, static_cast<uint64_t>(static_cast<int64_t>(p.rssi_dbm)));
  h = mix_u64(h, std::bit_cast<uint64_t>(p.cpu_load));

  h = mix_u64(h, p.tags.size());
  for (const auto& t : p.tags) {
    h = mix_str(h, t);
  }

  h = mix_u64(h, p.prefixes.size());
  for (uint32_t pref : p.prefixes) {
    h = mix_u64(h, pref);
  }

  h = mix_u64(h, 1ULL);
  h = mix_str(h, p.location.region);
  h = mix_str(h, p.location.datacenter);
  h = mix_str(h, p.location.city);
  h = mix_u64(h, p.location.rack);
  h = mix_u64(h, std::bit_cast<uint32_t>(p.location.latitude));
  h = mix_u64(h, std::bit_cast<uint32_t>(p.location.longitude));

  h = mix_u64(h, p.neighbors.size());
  for (const auto& nb : p.neighbors) {
    h = mix_u64(h, nb.peer_asn);
    h = mix_str(h, nb.router);
    h = mix_u64(h, nb.latency_us);
    h = mix_u64(h, nb.established ? 1ULL : 0ULL);
  }

  h = mix_u64(h, p.sequence);
  return h;
}

uint64_t compute_digest(const PeerUpdateMsg& p) noexcept {
  uint64_t d = static_cast<uint64_t>(p.asn) ^ p.router_id.size() ^
               (p.active ? 1ULL : 0ULL) ^ p.uptime_sec ^
               static_cast<uint64_t>(static_cast<int64_t>(p.rssi_dbm)) ^
               std::bit_cast<uint64_t>(p.cpu_load) ^ p.tags.size() ^ p.prefixes.size() ^
               p.neighbors.size() ^ p.sequence;
  d ^= p.location.region.size() ^ p.location.datacenter.size() ^ p.location.city.size() ^
       static_cast<uint64_t>(p.location.rack) ^
       std::bit_cast<uint32_t>(p.location.latitude) ^
       std::bit_cast<uint32_t>(p.location.longitude);
  for (const auto& t : p.tags) {
    d ^= t.size();
  }
  for (uint32_t pref : p.prefixes) {
    d ^= pref;
  }
  for (const auto& nb : p.neighbors) {
    d ^= static_cast<uint64_t>(nb.peer_asn) ^ nb.router.size() ^
         static_cast<uint64_t>(nb.latency_us) ^ (nb.established ? 1ULL : 0ULL);
  }
  return d;
}

PeerUpdateMsg make_sample_data() {
  PeerUpdateMsg p;
  p.asn = 64512;
  p.router_id = "edge-rtr-fra01.core.backbone.net";
  p.active = true;
  p.uptime_sec = 1849203;
  p.rssi_dbm = -62;
  p.cpu_load = 0.42875;
  p.tags = {"tier1", "ebgp", "eu-central", "ixp-de-cix"};
  p.prefixes = {167772160u, 172032000u, 3232235520u, 2886729728u, 134744072u, 134743040u};
  p.location = LocationMsg{
      .region = "eu-central-1",
      .datacenter = "FRA-Equinix-FR5",
      .city = "Frankfurt",
      .rack = 42,
      .latitude = 50.1109f,
      .longitude = 8.6821f,
  };
  p.neighbors = {
      NeighborMsg{3356, "ae0.fra1.level3.net", 850, true},
      NeighborMsg{1299, "ffm-b5-link.telia.net", 920, true},
      NeighborMsg{174, "be2040.ccr41.fra03.atlas.cogentco.com", 1120, true},
      NeighborMsg{2914, "ae-12.r24.frnkge08.de.bb.gin.ntt.net", 980, false},
  };
  p.sequence = 9876543210ULL;
  return p;
}

// Streaming visitor that locates location.city without allocating a DOM or copying strings.
struct CityLookupVisitor : msgpack::null_visitor {
  int depth = 0;
  bool expect_key_at_root = false;
  bool in_location_value = false;
  bool in_location_map = false;
  bool expect_key_in_loc = false;
  bool next_is_city = false;
  bool found = false;
  std::string_view city;

  bool start_map(uint32_t) {
    ++depth;
    if (depth == 1) {
      expect_key_at_root = true;
    } else if (depth == 2 && in_location_value) {
      in_location_map = true;
      expect_key_in_loc = true;
    }
    return true;
  }

  bool start_map_key() {
    if (depth == 1) {
      expect_key_at_root = true;
    } else if (depth == 2 && in_location_map) {
      expect_key_in_loc = true;
    }
    return true;
  }

  bool end_map_key() {
    if (depth == 1) {
      expect_key_at_root = false;
    } else if (depth == 2 && in_location_map) {
      expect_key_in_loc = false;
    }
    return true;
  }

  bool end_map_value() {
    if (depth == 1) {
      in_location_value = false;
    } else if (depth == 2 && in_location_map) {
      next_is_city = false;
    }
    return true;
  }

  bool end_map() {
    if (depth == 2 && in_location_map) {
      in_location_map = false;
    }
    --depth;
    return true;
  }

  bool start_array(uint32_t) {
    ++depth;
    return true;
  }

  bool end_array() {
    --depth;
    return true;
  }

  bool visit_str(const char* v, uint32_t size) {
    const std::string_view sv(v, size);
    if (depth == 1 && expect_key_at_root) {
      in_location_value = (sv == "location");
    } else if (depth == 2 && in_location_map) {
      if (expect_key_in_loc) {
        next_is_city = (sv == "city");
      } else if (next_is_city) {
        city = sv;
        found = true;
        return false;  // Stop parsing early once location.city is found
      }
    }
    return true;
  }
};

}  // namespace

void PeerHandleDeleter::operator()(PeerHandle* p) const noexcept { delete p; }
void CodecScratchDeleter::operator()(CodecScratch* p) const noexcept { delete p; }

PeerHandlePtr make_sample_handle() { return PeerHandlePtr(new PeerHandle{make_sample_data()}); }

PeerHandlePtr make_shifted_handle() {
  PeerUpdateMsg p = make_sample_data();
  p.location.datacenter = std::string(20480, 'd');
  p.neighbors[0].router = std::string(18432, 'n');
  return PeerHandlePtr(new PeerHandle{std::move(p)});
}

PeerHandlePtr make_routing_32_handle() {
  PeerUpdateMsg p = make_sample_data();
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
  msgpack::sbuffer sbuf;
  msgpack::pack(sbuf, handle.msg);
  const auto* ptr = reinterpret_cast<const uint8_t*>(sbuf.data());
  return std::vector<uint8_t>(ptr, ptr + sbuf.size());
}

std::span<const uint8_t> encode_into(CodecScratch& scratch, const PeerHandle& handle) {
  scratch.sbuf.clear();
  msgpack::pack(scratch.sbuf, handle.msg);
  return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(scratch.sbuf.data()),
                                  scratch.sbuf.size());
}

inline std::string_view obj_str_view(const msgpack::object& o) noexcept {
  return std::string_view(o.via.str.ptr, o.via.str.size);
}

bool decode_location_obj(const msgpack::object& o, LocationMsg& out) {
  if (o.type != msgpack::type::MAP) return false;
  const auto* kv = o.via.map.ptr;
  const uint32_t n = o.via.map.size;
  for (uint32_t i = 0; i < n; ++i) {
    if (kv[i].key.type != msgpack::type::STR) return false;
    const auto k = obj_str_view(kv[i].key);
    const auto& v = kv[i].val;
    if (k == "region") {
      out.region.assign(v.via.str.ptr, v.via.str.size);
    } else if (k == "datacenter") {
      out.datacenter.assign(v.via.str.ptr, v.via.str.size);
    } else if (k == "city") {
      out.city.assign(v.via.str.ptr, v.via.str.size);
    } else if (k == "rack") {
      out.rack = static_cast<uint32_t>(v.via.u64);
    } else if (k == "latitude") {
      out.latitude = static_cast<float>(v.via.f64);
    } else if (k == "longitude") {
      out.longitude = static_cast<float>(v.via.f64);
    }
  }
  return true;
}

bool decode_neighbor_obj(const msgpack::object& o, NeighborMsg& out) {
  if (o.type != msgpack::type::MAP) return false;
  const auto* kv = o.via.map.ptr;
  const uint32_t n = o.via.map.size;
  for (uint32_t i = 0; i < n; ++i) {
    if (kv[i].key.type != msgpack::type::STR) return false;
    const auto k = obj_str_view(kv[i].key);
    const auto& v = kv[i].val;
    if (k == "peer_asn") {
      out.peer_asn = static_cast<uint32_t>(v.via.u64);
    } else if (k == "router") {
      out.router.assign(v.via.str.ptr, v.via.str.size);
    } else if (k == "latency_us") {
      out.latency_us = static_cast<uint32_t>(v.via.u64);
    } else if (k == "established") {
      out.established = v.via.boolean;
    }
  }
  return true;
}

bool decode_peer_obj(const msgpack::object& o, PeerUpdateMsg& out) {
  if (o.type != msgpack::type::MAP) return false;
  const auto* kv = o.via.map.ptr;
  const uint32_t n = o.via.map.size;
  for (uint32_t i = 0; i < n; ++i) {
    if (kv[i].key.type != msgpack::type::STR) return false;
    const auto k = obj_str_view(kv[i].key);
    const auto& v = kv[i].val;
    if (k == "asn") {
      out.asn = static_cast<uint32_t>(v.via.u64);
    } else if (k == "router_id") {
      out.router_id.assign(v.via.str.ptr, v.via.str.size);
    } else if (k == "active") {
      out.active = v.via.boolean;
    } else if (k == "uptime_sec") {
      out.uptime_sec = v.via.u64;
    } else if (k == "rssi_dbm") {
      out.rssi_dbm = (v.type == msgpack::type::NEGATIVE_INTEGER)
                         ? static_cast<int32_t>(v.via.i64)
                         : static_cast<int32_t>(v.via.u64);
    } else if (k == "cpu_load") {
      out.cpu_load = v.via.f64;
    } else if (k == "tags") {
      if (v.type != msgpack::type::ARRAY) return false;
      out.tags.resize(v.via.array.size);
      for (uint32_t j = 0; j < v.via.array.size; ++j) {
        const auto& el = v.via.array.ptr[j];
        out.tags[j].assign(el.via.str.ptr, el.via.str.size);
      }
    } else if (k == "prefixes") {
      if (v.type != msgpack::type::ARRAY) return false;
      out.prefixes.resize(v.via.array.size);
      for (uint32_t j = 0; j < v.via.array.size; ++j) {
        out.prefixes[j] = static_cast<uint32_t>(v.via.array.ptr[j].via.u64);
      }
    } else if (k == "location") {
      if (!decode_location_obj(v, out.location)) return false;
    } else if (k == "neighbors") {
      if (v.type != msgpack::type::ARRAY) return false;
      out.neighbors.resize(v.via.array.size);
      for (uint32_t j = 0; j < v.via.array.size; ++j) {
        if (!decode_neighbor_obj(v.via.array.ptr[j], out.neighbors[j])) return false;
      }
    } else if (k == "sequence") {
      out.sequence = v.via.u64;
    }
  }
  return true;
}

bool decode_and_checksum(std::span<const uint8_t> wire, uint64_t& checksum_out) {
  try {
    msgpack::object_handle oh =
        msgpack::unpack(reinterpret_cast<const char*>(wire.data()), wire.size());
    PeerUpdateMsg msg;
    if (!decode_peer_obj(oh.get(), msg)) {
      return false;
    }
    checksum_out = compute_checksum(msg);
    return true;
  } catch (...) {
    return false;
  }
}

bool decode_and_digest(CodecScratch& scratch, std::span<const uint8_t> wire, uint64_t& digest_out) {
  try {
    scratch.zone.clear();
    msgpack::object obj =
        msgpack::unpack(scratch.zone, reinterpret_cast<const char*>(wire.data()), wire.size());
    if (!decode_peer_obj(obj, scratch.msg)) {
      return false;
    }
    digest_out = compute_digest(scratch.msg);
    return true;
  } catch (...) {
    return false;
  }
}

bool lookup_city(std::span<const uint8_t> wire, std::string_view& city_out) {
  CityLookupVisitor visitor;
  msgpack::parse(reinterpret_cast<const char*>(wire.data()), wire.size(), visitor);
  if (!visitor.found) {
    return false;
  }
  city_out = visitor.city;
  return true;
}

std::span<const uint8_t> mutate_sequence(CodecScratch& scratch, std::span<const uint8_t> wire) {
  try {
    scratch.zone.clear();
    msgpack::object obj =
        msgpack::unpack(scratch.zone, reinterpret_cast<const char*>(wire.data()), wire.size());
    if (!decode_peer_obj(obj, scratch.msg) || scratch.msg.location.city != "Frankfurt") {
      return {};
    }
    scratch.msg.sequence += 1ULL;
    scratch.sbuf.clear();
    msgpack::pack(scratch.sbuf, scratch.msg);
    return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(scratch.sbuf.data()),
                                    scratch.sbuf.size());
  } catch (...) {
    return {};
  }
}

std::span<const uint8_t> mutate_embedded_grow(CodecScratch& scratch,
                                              std::span<const uint8_t> wire,
                                              std::string_view grown_dc) {
  try {
    scratch.zone.clear();
    msgpack::object obj =
        msgpack::unpack(scratch.zone, reinterpret_cast<const char*>(wire.data()), wire.size());
    if (!decode_peer_obj(obj, scratch.msg)) {
      return {};
    }
    scratch.msg.location.datacenter.assign(grown_dc.data(), grown_dc.size());
    scratch.sbuf.clear();
    msgpack::pack(scratch.sbuf, scratch.msg);
    return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(scratch.sbuf.data()),
                                    scratch.sbuf.size());
  } catch (...) {
    return {};
  }
}

}  // namespace omnibuf_bench_msgpack
