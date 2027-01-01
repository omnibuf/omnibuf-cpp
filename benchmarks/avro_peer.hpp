#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace omnibuf_bench_avro {

struct PeerHandle;
struct CodecScratch;

struct PeerHandleDeleter {
  void operator()(PeerHandle* p) const noexcept;
};
struct CodecScratchDeleter {
  void operator()(CodecScratch* p) const noexcept;
};

using PeerHandlePtr = std::unique_ptr<PeerHandle, PeerHandleDeleter>;
using CodecScratchPtr = std::unique_ptr<CodecScratch, CodecScratchDeleter>;

PeerHandlePtr make_sample_handle();
PeerHandlePtr make_shifted_handle();
PeerHandlePtr make_routing_32_handle();
CodecScratchPtr make_scratch();

std::vector<uint8_t> encode_copy(const PeerHandle& handle);
std::span<const uint8_t> encode_into(CodecScratch& scratch, const PeerHandle& handle);
bool decode_and_checksum(std::span<const uint8_t> wire, uint64_t& checksum_out);
bool decode_and_digest(CodecScratch& scratch, std::span<const uint8_t> wire, uint64_t& digest_out);
bool lookup_city(CodecScratch& scratch, std::span<const uint8_t> wire, std::string& city_out);
std::span<const uint8_t> mutate_sequence(CodecScratch& scratch, std::span<const uint8_t> wire);
std::span<const uint8_t> mutate_embedded_grow(CodecScratch& scratch,
                                              std::span<const uint8_t> wire,
                                              std::string_view grown_dc);

}  // namespace omnibuf_bench_avro
