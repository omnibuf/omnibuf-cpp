#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace omnibuf_bench_capnp {

struct PeerInput;
struct EncodeScratch;

struct PeerInputDeleter {
  void operator()(PeerInput* p) const noexcept;
};
struct EncodeScratchDeleter {
  void operator()(EncodeScratch* p) const noexcept;
};

using PeerInputPtr = std::unique_ptr<PeerInput, PeerInputDeleter>;
using EncodeScratchPtr = std::unique_ptr<EncodeScratch, EncodeScratchDeleter>;

PeerInputPtr make_sample_input();
PeerInputPtr make_shifted_input();
PeerInputPtr make_routing_32_input();
EncodeScratchPtr make_encode_scratch(size_t scratch_words = 8192);

std::vector<uint8_t> encode_copy(const PeerInput& input);
std::span<const uint8_t> encode_into(EncodeScratch& scratch, const PeerInput& input);
bool decode_and_checksum(std::span<const uint8_t> wire, uint64_t& checksum_out);
bool decode_and_digest(std::span<const uint8_t> wire, uint64_t& digest_out);
bool lookup_city(std::span<const uint8_t> wire, std::string_view& city_out);
std::span<const uint8_t> mutate_sequence(EncodeScratch& scratch, std::span<const uint8_t> wire);
std::span<const uint8_t> mutate_embedded_grow(EncodeScratch& scratch,
                                              std::span<const uint8_t> wire,
                                              std::string_view grown_dc);

}  // namespace omnibuf_bench_capnp
