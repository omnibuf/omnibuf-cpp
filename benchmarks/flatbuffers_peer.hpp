#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace omnibuf_bench_fb {

struct PeerInput;
struct BuilderScratch;

struct PeerInputDeleter {
  void operator()(PeerInput* p) const noexcept;
};
struct BuilderScratchDeleter {
  void operator()(BuilderScratch* p) const noexcept;
};

using PeerInputPtr = std::unique_ptr<PeerInput, PeerInputDeleter>;
using BuilderScratchPtr = std::unique_ptr<BuilderScratch, BuilderScratchDeleter>;

PeerInputPtr make_sample_input();
PeerInputPtr make_shifted_input();
PeerInputPtr make_routing_32_input();
BuilderScratchPtr make_builder_scratch(size_t initial_capacity = 1024);

std::vector<uint8_t> encode_copy(const PeerInput& input);
std::span<const uint8_t> encode_into(BuilderScratch& scratch, const PeerInput& input);
bool decode_and_checksum(std::span<const uint8_t> wire, uint64_t& checksum_out);
bool decode_and_digest(std::span<const uint8_t> wire, uint64_t& digest_out);
bool lookup_city(std::span<const uint8_t> wire, std::string_view& city_out);
std::span<const uint8_t> mutate_sequence(BuilderScratch& scratch, std::span<const uint8_t> wire);
std::span<const uint8_t> mutate_embedded_grow(BuilderScratch& scratch,
                                              std::span<const uint8_t> wire,
                                              std::string_view grown_dc);

}  // namespace omnibuf_bench_fb
