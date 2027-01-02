#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <map>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include "omnibuf/omnibuf.hpp"
#include "test_harness.hpp"

namespace {

template <typename Fn>
bool throws_logic_error(Fn&& fn) {
  try {
    fn();
    return false;
  } catch (const std::logic_error&) {
    return true;
  }
}

template <typename Fn>
bool throws_invalid_argument(Fn&& fn) {
  try {
    fn();
    return false;
  } catch (const std::invalid_argument&) {
    return true;
  }
}

// 1. Encoder scalar, array, map, FastWriter, >16KB backpatching, and error paths.
void test_encoder_all_array_and_map_types() {
  // Vector-backed array encoders
  {
    omnibuf::Encoder enc;
    enc.write_uint(1, 42);
    enc.write_sint(2, -123456789LL);
    enc.write_bool(3, true);
    enc.write_bool(4, false);
    enc.write_fixed32(5, 0xDEADBEEFu);
    enc.write_sfixed32(6, -98765);
    enc.write_float32(7, 3.25f);
    enc.write_fixed64(8, 0x0102030405060708ULL);
    enc.write_sfixed64(9, -123456789012345LL);
    enc.write_float64(10, -2.5);
    EXPECT(enc.try_write_string(11, "hello"));
    EXPECT(!enc.try_write_string(11, std::string_view("\xFF\xFE", 2)));
    EXPECT(throws_invalid_argument([&] { enc.write_string(11, std::string_view("\xC0\xAF", 2)); }));
    const std::vector<uint8_t> raw_bytes = {0x00, 0x01, 0xFE, 0xFF};
    enc.write_bytes(12, raw_bytes);

    std::vector<uint8_t> buf = enc.finish_copy();
    EXPECT(enc.depth() == 0);
    EXPECT(enc.bytes().size() == buf.size());
    EXPECT(enc.vector().size() == buf.size());

    // Append all vector-backed array helpers
    const std::vector<std::vector<uint8_t>> bytes_arr = {{1, 2}, {}, {3, 4, 5}};
    omnibuf::append_tag(buf, 13, omnibuf::WireArray);
    omnibuf::encode_bytes_arr(buf, bytes_arr);

    const std::vector<bool> bool_arr = {true, false, true, true, false};
    omnibuf::append_tag(buf, 14, omnibuf::WireArray);
    omnibuf::encode_bool_arr(buf, bool_arr);

    const std::vector<uint32_t> f32_arr = {1u, 0xFFFFFFFFu};
    omnibuf::append_tag(buf, 15, omnibuf::WireArray);
    omnibuf::encode_fixed32_arr(buf, std::span<const uint32_t>(f32_arr));

    const std::vector<int32_t> sf32_arr = {-1, 0, 12345};
    omnibuf::append_tag(buf, 16, omnibuf::WireArray);
    omnibuf::encode_fixed32_arr(buf, std::span<const int32_t>(sf32_arr), omnibuf::WireSfixed32);

    const std::vector<uint64_t> f64_arr = {0ULL, 0xCAFEBABE12345678ULL};
    omnibuf::append_tag(buf, 17, omnibuf::WireArray);
    omnibuf::encode_fixed64_arr(buf, std::span<const uint64_t>(f64_arr));

    const std::vector<int64_t> sf64_arr = {-9999999999LL, 42LL};
    omnibuf::append_tag(buf, 18, omnibuf::WireArray);
    omnibuf::encode_fixed64_arr(buf, std::span<const int64_t>(sf64_arr), omnibuf::WireSfixed64);

    const std::vector<float> flt_arr = {0.0f, -1.5f, 42.25f};
    omnibuf::append_tag(buf, 19, omnibuf::WireArray);
    omnibuf::encode_float32_arr(buf, flt_arr);

    const std::vector<double> dbl_arr = {0.0, 3.141592653589793, -1e100};
    omnibuf::append_tag(buf, 20, omnibuf::WireArray);
    omnibuf::encode_float64_arr(buf, dbl_arr);

    const std::unordered_map<std::string, uint64_t> umap = {{"b", 2}, {"a", 1}, {"c", 3}};
    omnibuf::append_tag(buf, 21, omnibuf::WireMap);
    omnibuf::encode_map_string_uint(buf, umap, true);

    omnibuf::append_tag(buf, 22, omnibuf::WireMap);
    omnibuf::encode_map_string_uint(buf, umap, false);

    auto val = omnibuf::validate_message_bytes(buf, 0);
    EXPECT_MSG(val.ok(), val.error().c_str());

    auto blind = omnibuf::decode_blind(buf);
    EXPECT_MSG(blind.ok(), blind.error().c_str());
    EXPECT(blind.value().size() == 22);

    // Invalid UTF-8 in encode_map_string_uint (both std::map and std::unordered_map)
    std::vector<uint8_t> bad;
    const std::map<std::string, uint64_t> bad_map = {{std::string("\xFF", 1), 1}};
    EXPECT(throws_invalid_argument([&] { omnibuf::encode_map_string_uint(bad, bad_map); }));
    const std::unordered_map<std::string, uint64_t> bad_umap = {{std::string("\x80", 1), 1}};
    EXPECT(throws_invalid_argument([&] { omnibuf::encode_map_string_uint(bad, bad_umap, true); }));
  }

  // FastWriter array & scalar map overloads (small fast-path + >512B + >16KB paths)
  {
    std::vector<uint8_t> buf;
    omnibuf::FastWriter w(buf);

    // >16KB string array via FastWriter
    std::vector<std::string> big_strings(400, std::string(50, 'x'));
    w.write_tag(1, omnibuf::WireArray);
    omnibuf::encode_string_arr(w, big_strings);

    // >16KB bytes array via FastWriter
    std::vector<std::vector<uint8_t>> big_bytes(400, std::vector<uint8_t>(50, 0xAB));
    w.write_tag(2, omnibuf::WireArray);
    omnibuf::encode_bytes_arr(w, std::span<const std::vector<uint8_t>>(big_bytes));

    // >512B bool array via FastWriter
    std::vector<bool> big_bools(600, true);
    big_bools[300] = false;
    w.write_tag(3, omnibuf::WireArray);
    omnibuf::encode_bool_arr(w, big_bools);

    // >96 elements uint/sint arrays via FastWriter (backpatch path)
    std::vector<uint64_t> many_uints(200, 123456ULL);
    w.write_tag(4, omnibuf::WireArray);
    omnibuf::encode_uint_arr(w, std::span<const uint64_t>(many_uints));

    std::vector<int64_t> many_sints(200, -123456LL);
    w.write_tag(5, omnibuf::WireArray);
    omnibuf::encode_sint_arr(w, std::span<const int64_t>(many_sints));

    // >16KB fixed32/fixed64/float32/float64 arrays via FastWriter
    std::vector<uint32_t> big_f32(5000, 0x12345678u);
    w.write_tag(6, omnibuf::WireArray);
    omnibuf::encode_fixed32_arr(w, std::span<const uint32_t>(big_f32));

    std::vector<uint64_t> big_f64(2500, 0x1122334455667788ULL);
    w.write_tag(7, omnibuf::WireArray);
    omnibuf::encode_fixed64_arr(w, std::span<const uint64_t>(big_f64));

    std::vector<float> big_flt(5000, 1.5f);
    w.write_tag(8, omnibuf::WireArray);
    omnibuf::encode_float32_arr(w, big_flt);

    std::vector<double> big_dbl(2500, -2.25);
    w.write_tag(9, omnibuf::WireArray);
    omnibuf::encode_float64_arr(w, big_dbl);

    // >16KB scalar map via FastWriter
    std::map<std::string, uint64_t> big_map;
    for (int i = 0; i < 400; ++i) {
      big_map["key_" + std::to_string(i) + "_" + std::string(40, 'k')] = static_cast<uint64_t>(i);
    }
    w.write_tag(10, omnibuf::WireMap);
    omnibuf::encode_map_string_uint(w, big_map);

    w.finish();

    auto val = omnibuf::validate_message_bytes(buf, 0);
    EXPECT_MSG(val.ok(), val.error().c_str());

    // Invalid UTF-8 in FastWriter try_encode_string_arr (both <=512B and >512B paths)
    std::vector<uint8_t> err_buf;
    omnibuf::FastWriter ew(err_buf);
    const std::vector<std::string> bad_small = {"ok", std::string("\xFF", 1)};
    EXPECT(omnibuf::try_encode_string_arr(ew, std::span<const std::string>(bad_small)) != nullptr);

    std::vector<std::string> bad_large(30, std::string(30, 'a'));
    bad_large.push_back(std::string("\xFE", 1));
    EXPECT(omnibuf::try_encode_string_arr(ew, std::span<const std::string>(bad_large)) != nullptr);
    ew.finish();
  }
}

void test_encoder_stack_errors_and_large_backpatch() {
  omnibuf::Encoder enc;
  // Underflow
  EXPECT(throws_logic_error([&] { enc.end_container(); }));
  EXPECT(throws_logic_error([&] { enc.end_submsg_arr(); }));
  EXPECT(throws_logic_error([&] { enc.begin_submsg_elem(); }));

  // Mismatched container / submsg_arr close
  enc.begin_submsg(1);
  EXPECT(enc.depth() == 1);
  EXPECT(throws_logic_error([&] { enc.end_submsg_arr(); }));
  EXPECT(throws_logic_error([&] { enc.begin_submsg_elem(); }));
  EXPECT(throws_logic_error([&] { (void)enc.finish_copy(); }));
  enc.end_submsg();
  EXPECT(enc.depth() == 0);

  enc.begin_submsg_arr(2);
  EXPECT(throws_logic_error([&] { enc.end_container(); }));
  enc.begin_submsg_elem();
  enc.write_uint(1, 7);
  enc.end_submsg_elem();
  enc.end_submsg_arr();

  // >16KB submsg backpatch (2B -> 4B container length shift)
  enc.begin_submsg(3);
  const std::string big_payload(20000, 'Z');
  enc.write_string(1, big_payload);
  enc.end_submsg();

  auto packet = std::move(enc).finish();
  auto val = omnibuf::validate_message_bytes(packet, 0);
  EXPECT_MSG(val.ok(), val.error().c_str());

  // Overflow stack (> kInlineStackSize) + reset()
  omnibuf::Encoder deep;
  constexpr size_t kDeep = omnibuf::Encoder::kInlineStackSize + 4;
  for (size_t i = 0; i < kDeep; ++i) {
    deep.begin_submsg(1);
  }
  EXPECT(deep.depth() == kDeep);
  for (size_t i = 0; i < kDeep; ++i) {
    deep.end_submsg();
  }
  EXPECT(deep.depth() == 0);
  deep.reset();
  EXPECT(deep.bytes().empty());
  EXPECT(deep.depth() == 0);
}

// 2. Malformed varints, bools, UTF-8, and depth/size/element limits.
void test_malformed_wire_varints_bools_utf8_and_limits() {
  // Truncated varints (empty, 2B, 3B, 4B, 9B)
  {
    const auto [v0, n0] = omnibuf::decode_varint({});
    EXPECT(v0 == 0 && n0 == 0);
  }
  {
    const uint8_t trunc2[] = {0x02};  // 2B prefix (low 2 bits == 10), missing 2nd byte
    const auto [v, n] = omnibuf::decode_varint(trunc2);
    EXPECT(v == 0 && n == 0);
  }
  {
    const uint8_t trunc3[] = {0x04, 0x00};  // 3B prefix (low 3 bits == 100), missing 3rd byte
    const auto [v, n] = omnibuf::decode_varint(trunc3);
    EXPECT(v == 0 && n == 0);
  }
  {
    const uint8_t trunc4[] = {0x08, 0x00, 0x00};  // 4B prefix (low 4 bits == 1000)
    const auto [v, n] = omnibuf::decode_varint(trunc4);
    EXPECT(v == 0 && n == 0);
  }
  {
    const uint8_t trunc9[] = {0x00, 1, 2, 3, 4, 5, 6, 7};  // 9B prefix (0x00), only 8 bytes total
    const auto [v, n] = omnibuf::decode_varint(trunc9);
    EXPECT(v == 0 && n == 0);
  }

  // Malformed bool array element (value 0x02 != 0 and != 1)
  {
    std::vector<uint8_t> pkt;
    omnibuf::append_tag(pkt, 1, omnibuf::WireArray);
    // Container body: elem_wt=WireBoolFalse(2), count=2, elems=[1, 2] -> body_len=4
    omnibuf::append_varint(pkt, 4);
    pkt.push_back(omnibuf::WireBoolFalse);
    omnibuf::append_varint(pkt, 2);
    pkt.push_back(1);
    pkt.push_back(2);  // invalid bool byte
    auto res = omnibuf::validate_message_bytes(pkt, 0);
    EXPECT(!res.ok());
    auto bres = omnibuf::decode_blind(pkt);
    EXPECT(!bres.ok());
  }

  // Malformed UTF-8 in WireString (overlong, surrogate, >U+10FFFF, truncated)
  const std::vector<std::string> bad_utf8 = {
      std::string("\xC0\xAF", 2),          // overlong '/'
      std::string("\xED\xA0\x80", 3),      // UTF-16 high surrogate U+D800
      std::string("\xF4\x90\x80\x80", 4),  // > U+10FFFF
      std::string("\xE2\x82", 2),          // truncated 3-byte sequence
  };
  for (const auto& s : bad_utf8) {
    std::vector<uint8_t> pkt;
    omnibuf::append_tag(pkt, 1, omnibuf::WireString);
    omnibuf::append_varint(pkt, s.size());
    pkt.insert(pkt.end(), s.begin(), s.end());
    EXPECT(!omnibuf::validate_message_bytes(pkt, 0).ok());
    EXPECT(!omnibuf::decode_blind(pkt).ok());
  }

  // DecodeOptions limits: max_message_bytes, max_depth, max_total_elements
  {
    omnibuf::Encoder enc;
    enc.begin_submsg(1);
    enc.begin_submsg(1);
    enc.write_uint(1, 99);
    enc.end_submsg();
    enc.end_submsg();
    auto pkt = std::move(enc).finish();

    omnibuf::DecodeOptions tiny_bytes;
    tiny_bytes.max_message_bytes = 2;
    omnibuf::DecodeState st_bytes{tiny_bytes, 0};
    EXPECT(!omnibuf::validate_message_bytes(pkt, 0, st_bytes).ok());

    omnibuf::DecodeOptions shallow;
    shallow.max_depth = 1;
    omnibuf::DecodeState st_depth{shallow, 0};
    EXPECT(!omnibuf::validate_message_bytes(pkt, 0, st_depth).ok());
    EXPECT(!omnibuf::decode_blind(pkt, shallow).ok());
  }
}

// 3. Field #0 SchemaMeta encoding, merging, and validation error paths.
void test_field0_schema_meta_merge_and_errors() {
  // Pure merge_schema_meta + merge_schema_meta_in_place
  auto a = std::make_shared<omnibuf::SchemaMeta>();
  a->type_name = "pkg.Root";
  a->fields[1] = "id";
  auto a_child = std::make_shared<omnibuf::SchemaMeta>();
  a_child->fields[1] = "x";
  a->children[2] = a_child;

  auto b = std::make_shared<omnibuf::SchemaMeta>();
  b->fields[2] = "child";
  auto b_child = std::make_shared<omnibuf::SchemaMeta>();
  b_child->type_name = "pkg.Child";
  b_child->fields[2] = "y";
  b->children[2] = b_child;

  auto merged = omnibuf::merge_schema_meta(a, b);
  EXPECT(merged->type_name == "pkg.Root");
  EXPECT(merged->fields[1] == "id");
  EXPECT(merged->fields[2] == "child");
  EXPECT(merged->children[2]->type_name == "pkg.Child");
  EXPECT(merged->children[2]->fields[1] == "x");
  EXPECT(merged->children[2]->fields[2] == "y");

  // merge_schema_meta_in_place edge cases: null dst, null next, self-merge
  std::shared_ptr<omnibuf::SchemaMeta> dst;
  omnibuf::merge_schema_meta_in_place(dst, nullptr);
  EXPECT(!dst);
  omnibuf::merge_schema_meta_in_place(dst, merged);
  EXPECT(dst == merged);
  omnibuf::merge_schema_meta_in_place(dst, dst);
  EXPECT(dst->fields.size() == 2);

  // Cyclic SchemaMeta rejected by encode / try_append, and dst rolled back on failure
  auto cyc = std::make_shared<omnibuf::SchemaMeta>();
  cyc->type_name = "pkg.Cycle";
  cyc->children[1] = cyc;
  std::vector<uint8_t> prefixed = {0xAA, 0xBB};
  auto cyc_res = omnibuf::try_append_field0_schema_meta(prefixed, *cyc);
  EXPECT(!cyc_res.ok());
  EXPECT(prefixed.size() == 2 && prefixed[0] == 0xAA && prefixed[1] == 0xBB);

  // Break cycle so shared_ptr doesn't leak under ASan
  cyc->children.clear();

  // Invalid UTF-8 and out-of-range field numbers in SchemaMeta
  omnibuf::SchemaMeta bad_type;
  bad_type.type_name = std::string("\xFF", 1);
  EXPECT(!omnibuf::try_append_field0_schema_meta(prefixed, bad_type).ok());

  omnibuf::SchemaMeta bad_fnum;
  bad_fnum.fields[0] = "zero";
  EXPECT(!omnibuf::try_append_field0_schema_meta(prefixed, bad_fnum).ok());

  omnibuf::SchemaMeta bad_child_fnum;
  bad_child_fnum.children[omnibuf::MAX_FIELD_NUMBER + 1] = std::make_shared<omnibuf::SchemaMeta>();
  EXPECT(!omnibuf::try_append_field0_schema_meta(prefixed, bad_child_fnum).ok());

  // Malformed Field #0 wire payloads
  // (a) Field #0 with non-WireSubMsg wire type (e.g., WireUint)
  {
    std::vector<uint8_t> pkt;
    omnibuf::append_tag(pkt, 0, omnibuf::WireUint);
    omnibuf::append_varint(pkt, 1);
    EXPECT(!omnibuf::validate_message_bytes(pkt, 0).ok());
    EXPECT(!omnibuf::read_field0_schema_meta(pkt).has_value());
  }
  // (b) SchemaMeta field #1 with wrong wire type (WireUint instead of WireString)
  {
    omnibuf::Encoder inner;
    inner.write_uint(1, 123);
    auto body = std::move(inner).finish();
    EXPECT(!omnibuf::decode_schema_meta(body).ok());
    EXPECT(!omnibuf::validate_field0_slice(body, 1, *(std::make_unique<omnibuf::DecodeState>())).ok());
  }
  // (c) SchemaMeta with nested field #0 inside SchemaMeta
  {
    std::vector<uint8_t> body;
    omnibuf::append_tag(body, 0, omnibuf::WireSubMsg);
    omnibuf::append_varint(body, 0);
    EXPECT(!omnibuf::decode_schema_meta(body).ok());
  }
  // (d) Valid unknown field inside SchemaMeta is skipped cleanly
  {
    omnibuf::Encoder inner;
    inner.write_string(1, "pkg.Ext");
    inner.write_uint(99, 777);
    auto body = std::move(inner).finish();
    auto dec = omnibuf::decode_schema_meta(body);
    EXPECT_MSG(dec.ok(), dec.error().c_str());
    EXPECT(dec.value()->type_name == "pkg.Ext");
  }
  // (e) read_field0_schema_meta returns nullopt when no Field #0 is present
  {
    omnibuf::Encoder enc;
    enc.write_uint(1, 42);
    auto pkt = std::move(enc).finish();
    EXPECT(!omnibuf::read_field0_schema_meta(pkt).has_value());
  }
}

// 4. Blind JSON, base64, non-finite float rejection, and nested container shape checks.
void test_blind_json_base64_and_shapes() {
  // base64 round-trip for lengths 0, 1, 2, 3, 4 + whitespace + error cases
  for (size_t len = 0; len <= 4; ++len) {
    std::vector<uint8_t> raw(len);
    for (size_t i = 0; i < len; ++i) raw[i] = static_cast<uint8_t>(0xA0 + i * 17);
    const std::string b64 = omnibuf::base64_encode(raw);
    auto dec = omnibuf::base64_decode(" \t" + b64 + "\r\n");
    EXPECT_MSG(dec.ok(), dec.error().c_str());
    EXPECT(dec.value() == raw);
  }
  EXPECT(!omnibuf::base64_decode("abc").ok());       // invalid length
  EXPECT(!omnibuf::base64_decode("ab!d").ok());      // invalid char
  EXPECT(!omnibuf::base64_decode("ab=c").ok());      // bad padding

  // JSON escaping + special floats (-0.0, small scientific, large scientific)
  omnibuf::BlindObject obj;
  obj["esc"] = std::string("\"\\\b\f\n\r\t\x01");
  obj["neg_zero"] = -0.0;
  obj["tiny"] = 1.25e-7;
  obj["huge"] = 1.5e21;
  obj["nullv"] = omnibuf::BlindValue{};
  auto json_res = omnibuf::stringify_blind_json(obj);
  EXPECT_MSG(json_res.ok(), json_res.error().c_str());
  EXPECT(json_res.value().find("\\\"\\\\\\b\\f\\n\\r\\t\\u0001") != std::string::npos);
  EXPECT(json_res.value().find("\"neg_zero\":-0") != std::string::npos);
  EXPECT(json_res.value().find("\"tiny\":1.25e-7") != std::string::npos);
  EXPECT(json_res.value().find("\"huge\":1.5e+21") != std::string::npos);
  EXPECT(json_res.value().find("\"nullv\":null") != std::string::npos);

  // Non-finite floats rejected
  omnibuf::BlindObject nan_obj;
  nan_obj["x"] = std::numeric_limits<double>::quiet_NaN();
  EXPECT(!omnibuf::stringify_blind_json(nan_obj).ok());

  omnibuf::BlindObject inf_obj;
  inf_obj["x"] = std::numeric_limits<float>::infinity();
  EXPECT(!omnibuf::stringify_blind_json(inf_obj).ok());

  // Inconsistent nested WireArray shapes rejected by decode_blind
  // Outer WireArray of WireArray with elem 0 = WireArray<WireUint> and elem 1 = WireArray<WireString>
  {
    std::vector<uint8_t> inner0;
    omnibuf::encode_uint_arr(inner0, std::span<const uint64_t>({1, 2}));
    std::vector<uint8_t> inner1;
    const std::vector<std::string> strs = {"a"};
    omnibuf::encode_string_arr(inner1, strs);

    std::vector<uint8_t> pkt;
    omnibuf::append_tag(pkt, 1, omnibuf::WireArray);
    const size_t len_pos = pkt.size();
    pkt.push_back(0);
    pkt.push_back(0);
    pkt.push_back(omnibuf::WireArray);
    omnibuf::append_varint(pkt, 2);
    pkt.insert(pkt.end(), inner0.begin(), inner0.end());
    pkt.insert(pkt.end(), inner1.begin(), inner1.end());
    omnibuf::backpatch_container_len(pkt, len_pos);

    EXPECT(!omnibuf::decode_blind(pkt).ok());
  }
}

// 5. Opaque splice_fields / try_splice_fields multi-word dirty mask, span backing, and errors.
void test_splice_fields_multiword_and_errors() {
  omnibuf::Encoder enc;
  enc.write_uint(1, 10);
  enc.write_uint(70, 700);
  enc.write_string(71, "keep");
  const auto raw = std::move(enc).finish();

  // Multi-word dirty_words (field #70 is in word 1, bit 6)
  const uint64_t dirty_words[2] = {0ULL, 1ULL << (70 - 64)};
  auto spliced = omnibuf::try_splice_fields(
      std::vector<uint8_t>{}, raw, std::span<const uint64_t>(dirty_words), 71,
      [](std::vector<uint8_t>& out, uint16_t fnum) {
        if (fnum == 70) {
          omnibuf::append_tag(out, 70, omnibuf::WireUint);
          omnibuf::append_varint(out, 999);
        }
      });
  EXPECT_MSG(spliced.ok(), spliced.error().c_str());

  auto blind = omnibuf::decode_blind(spliced.value());
  EXPECT_MSG(blind.ok(), blind.error().c_str());
  EXPECT(std::get<uint64_t>(blind.value().at("field_1").v) == 10ULL);
  EXPECT(std::get<uint64_t>(blind.value().at("field_70").v) == 999ULL);
  EXPECT(std::get<std::string>(blind.value().at("field_71").v) == "keep");

  // Span-backed try_splice_fields
  std::vector<uint8_t> backing = {0xCC, 0xDD};
  auto span_res = omnibuf::try_splice_fields(
      std::span<uint8_t>(backing), backing.size(), raw, 1ULL << 1, 63,
      [](std::vector<uint8_t>& out, uint16_t fnum) {
        if (fnum == 1) {
          omnibuf::append_tag(out, 1, omnibuf::WireUint);
          omnibuf::append_varint(out, 20);
        }
      });
  EXPECT_MSG(span_res.ok(), span_res.error().c_str());
  EXPECT(span_res.value().size() >= 2 && span_res.value()[0] == 0xCC && span_res.value()[1] == 0xDD);

  // try_splice_fields_into rejects corrupt tag and corrupt Field #0
  {
    const std::vector<uint8_t> bad_tag = {0x02};  // truncated 2B varint
    std::vector<uint8_t> dst;
    auto err = omnibuf::try_splice_fields_into(dst, bad_tag, 0ULL, 63,
                                               [](std::vector<uint8_t>&, uint16_t) {});
    EXPECT(!err.ok());
  }
  {
    std::vector<uint8_t> bad_f0;
    omnibuf::append_tag(bad_f0, 0, omnibuf::WireUint);  // invalid Field #0 wire type
    omnibuf::append_varint(bad_f0, 1);
    std::vector<uint8_t> dst;
    auto err = omnibuf::try_splice_fields_into(dst, bad_f0, 0ULL, 63,
                                               [](std::vector<uint8_t>&, uint16_t) {});
    EXPECT(!err.ok());
  }
}

}  // namespace

int main() {
  RUN_CASE(test_encoder_all_array_and_map_types);
  RUN_CASE(test_encoder_stack_errors_and_large_backpatch);
  RUN_CASE(test_malformed_wire_varints_bools_utf8_and_limits);
  RUN_CASE(test_field0_schema_meta_merge_and_errors);
  RUN_CASE(test_blind_json_base64_and_shapes);
  RUN_CASE(test_splice_fields_multiword_and_errors);

  std::printf("Summary: %d passed, %d failed\n", omnibuf_test::g_passed, omnibuf_test::g_failed);
  return omnibuf_test::g_failed == 0 ? 0 : 1;
}
